/*
 * Call handling (call.c) against a fake registration and fake media: what
 * goes out on the wire, what the call's state does, and when the media
 * pipeline is started
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <osipparser2/osip_parser.h>
#include <string.h>

/* ------------------------------------------------------------- fakes */

struct _ImsReg { int unused; };
struct _ImsMedia { int unused; };

static struct _ImsReg fake_reg;
static struct _ImsMedia fake_media;
static ImsRegSipFunc sip_cb;
static gpointer sip_data;
static GPtrArray *sent;           /* requests and responses, in order */
static GString *events;           /* "state:<s> " and "media-start " in order */
static guint media_starts;
static guint media_stops;

const char *ims_reg_vip(ImsReg *r) { (void)r; return "10.0.0.2"; }
guint16 ims_reg_port_us(ImsReg *r) { (void)r; return 5060; }
const char *ims_reg_domain(ImsReg *r) { (void)r; return "ims.example.org"; }
const char *ims_reg_public_uri(ImsReg *r) { (void)r; return "sip:me@ims.example.org"; }
char *ims_reg_contact(ImsReg *r) { (void)r; return g_strdup("<sip:me@10.0.0.2:5060>"); }
char *ims_reg_route(ImsReg *r) { (void)r; return g_strdup("<sip:10.0.0.1:5060;lr>"); }
char *ims_reg_sec_agree_headers(ImsReg *r) { (void)r; return g_strdup(""); }
ImsRegState ims_reg_state(ImsReg *r) { (void)r; return IMS_REG_REGISTERED; }
gboolean ims_reg_voice(ImsReg *r) { (void)r; return TRUE; }

void ims_reg_set_sip_handler(ImsReg *r, ImsRegSipFunc cb, gpointer data)
{
    (void)r;
    sip_cb = cb;
    sip_data = data;
}

gboolean ims_reg_send(ImsReg *r, const char *msg, GError **error)
{
    (void)r; (void)error;
    g_ptr_array_add(sent, g_strdup(msg));
    return TRUE;
}

gboolean ims_reg_reply(ImsReg *r, ImsTpKind kind, const char *peer, guint16 pport,
                       guint16 lport, const char *msg, GError **error)
{
    (void)r; (void)kind; (void)peer; (void)pport; (void)lport; (void)error;
    g_ptr_array_add(sent, g_strdup(msg));
    return TRUE;
}

ImsMedia *ims_media_new(const char *vip, GError **error)
{
    (void)vip; (void)error;
    return &fake_media;
}

guint16 ims_media_port(ImsMedia *m) { (void)m; return 40000; }

gboolean ims_media_start(ImsMedia *m, const ImsSdpMedia *remote, GError **error)
{
    (void)m; (void)remote; (void)error;
    media_starts++;
    g_string_append(events, "media-start ");
    return TRUE;
}

gboolean ims_media_dtmf(ImsMedia *m, char key, gboolean start)
{
    (void)m; (void)key; (void)start;
    return TRUE;
}

void ims_media_stop(ImsMedia *m)
{
    (void)m;
    media_stops++;
    g_string_append(events, "media-stop ");
}
void ims_media_free(ImsMedia *m) { (void)m; }
void ims_audiod_report(const char *lines_json) { (void)lines_json; }

/* --------------------------------------------------------- the calls */

static void changed(ImsCalls *calls, gpointer data)
{
    GVariant *list = ims_calls_list(calls);
    GVariantIter it;
    guint id;
    const char *state, *number, *name;
    gboolean incoming;

    (void)data;
    g_variant_iter_init(&it, list);
    while (g_variant_iter_next(&it, "(u&sb&s&s)", &id, &state, &incoming, &number, &name))
        g_string_append_printf(events, "state:%s ", state);
    g_variant_unref(g_variant_ref_sink(list));
}

static ImsCalls *setup(void)
{
    sent = g_ptr_array_new_with_free_func(g_free);
    events = g_string_new(NULL);
    media_starts = 0;
    media_stops = 0;
    return ims_calls_new(&fake_reg, changed, NULL, NULL, NULL);
}

static void teardown(ImsCalls *calls)
{
    ims_calls_free(calls);
    g_ptr_array_free(sent, TRUE);
    g_string_free(events, TRUE);
}

/* hand a SIP message to the call module as the transport would */
static void feed(const char *text)
{
    osip_message_t *msg = NULL;

    g_assert_cmpint(osip_message_init(&msg), ==, 0);
    g_assert_cmpint(osip_message_parse(msg, text, strlen(text)), ==, 0);
    sip_cb(&fake_reg, msg, IMS_TP_TCP, "10.0.0.1", 5060, 5060, sip_data);
    osip_message_free(msg);
}

static const char *last_sent(void)
{
    g_assert_cmpuint(sent->len, >, 0);
    return g_ptr_array_index(sent, sent->len - 1);
}

/* a header's value from a message we sent */
static char *sent_header(const char *msg, const char *name)
{
    g_autofree char *key = g_strdup_printf("\r\n%s: ", name);
    const char *p = strstr(msg, key), *e;

    g_assert_nonnull(p);
    p += strlen(key);
    e = strstr(p, "\r\n");
    return g_strndup(p, e - p);
}

static char *sdp(guint16 port, const char *dir)
{
    return g_strdup_printf("v=0\r\no=- 1 1 IN IP4 10.9.9.9\r\ns=-\r\nc=IN IP4 10.9.9.9\r\n"
                           "t=0 0\r\nm=audio %u RTP/AVP 97 100\r\n"
                           "a=rtpmap:97 AMR-WB/16000\r\na=fmtp:97 octet-align=1\r\n"
                           "a=rtpmap:100 telephone-event/16000\r\na=%s\r\n", port, dir);
}

/* a response to our INVITE, from the far end's dialog (To-tag "far") */
static char *invite_response(const char *invite, int code, const char *reason,
                             const char *extra, const char *body)
{
    g_autofree char *via = sent_header(invite, "Via");
    g_autofree char *from = sent_header(invite, "From");
    g_autofree char *to = sent_header(invite, "To");
    g_autofree char *cid = sent_header(invite, "Call-ID");
    g_autofree char *cseq = sent_header(invite, "CSeq");

    return g_strdup_printf("SIP/2.0 %d %s\r\nVia: %s\r\nFrom: %s\r\nTo: %s;tag=far\r\n"
                           "Call-ID: %s\r\nCSeq: %s\r\n"
                           "Contact: <sip:far@10.0.0.1:5060>\r\n%s"
                           "%s"
                           "Content-Length: %zu\r\n\r\n%s",
                           code, reason, via, from, to, cid, cseq, extra ? extra : "",
                           body ? "Content-Type: application/sdp\r\n" : "",
                           body ? strlen(body) : 0, body ? body : "");
}

/* a final response to a request we sent inside a dialog: To as it was */
static char *response_to(const char *req, int code, const char *reason, const char *body)
{
    g_autofree char *via = sent_header(req, "Via");
    g_autofree char *from = sent_header(req, "From");
    g_autofree char *to = sent_header(req, "To");
    g_autofree char *cid = sent_header(req, "Call-ID");
    g_autofree char *cseq = sent_header(req, "CSeq");

    return g_strdup_printf("SIP/2.0 %d %s\r\nVia: %s\r\nFrom: %s\r\nTo: %s\r\n"
                           "Call-ID: %s\r\nCSeq: %s\r\n"
                           "Contact: <sip:far@10.0.0.1:5060>\r\n"
                           "%s"
                           "Content-Length: %zu\r\n\r\n%s",
                           code, reason, via, from, to, cid, cseq,
                           body ? "Content-Type: application/sdp\r\n" : "",
                           body ? strlen(body) : 0, body ? body : "");
}

/* an outgoing call through early media (a reliable 183) to its 200 OK */
static void dial_to_answer(ImsCalls *calls, guint16 early_port, guint16 answer_port)
{
    g_autofree char *invite = NULL, *early = NULL, *ok = NULL;
    g_autofree char *s183 = sdp(early_port, "sendrecv"), *s200 = sdp(answer_port, "sendrecv");

    g_assert_cmpuint(ims_calls_dial(calls, "+31600000000", NULL), ==, 1);
    invite = g_strdup(last_sent());
    g_assert_true(g_str_has_prefix(invite, "INVITE tel:+31600000000 "));

    early = invite_response(invite, 183, "Session Progress",
                            "Require: 100rel\r\nRSeq: 1\r\n", s183);
    feed(early);
    g_assert_cmpuint(media_starts, ==, 1);          /* early media */
    g_assert_true(g_str_has_prefix(last_sent(), "PRACK "));

    ok = invite_response(invite, 200, "OK", NULL, s200);
    feed(ok);
    g_assert_true(g_str_has_prefix(last_sent(), "ACK "));
}

/* The answer's SDP is the early media's: the pipeline keeps running. A
 * restart dropped over a second of audio at every answer. */
static void test_early_media_runs_on(void)
{
    ImsCalls *calls = setup();

    dial_to_answer(calls, 30000, 30000);
    g_assert_cmpuint(media_starts, ==, 1);
    g_assert_nonnull(strstr(events->str, "state:active"));
    teardown(calls);
}

/* The answer moved the media: restarted, and only after the call is
 * reported active, so its start time is the answer's. */
static void test_answer_reported_before_media(void)
{
    ImsCalls *calls = setup();
    const char *active, *restart;

    dial_to_answer(calls, 30000, 30002);
    g_assert_cmpuint(media_starts, ==, 2);
    active = strstr(events->str, "state:active");
    g_assert_nonnull(active);
    restart = strstr(strstr(events->str, "media-start") + 1, "media-start");
    g_assert_nonnull(restart);
    g_assert_true(active < restart);
    teardown(calls);
}

/* an incoming call, answered */
static void incoming_answered(ImsCalls *calls)
{
    g_autofree char *offer = sdp(30000, "sendrecv");
    g_autofree char *invite = g_strdup_printf(
        "INVITE sip:me@10.0.0.2:5060 SIP/2.0\r\n"
        "Via: SIP/2.0/TCP 10.0.0.1:5060;branch=z9hG4bKin1\r\n"
        "From: <sip:+31611111111@ims.example.org>;tag=far\r\n"
        "To: <sip:me@ims.example.org>\r\nCall-ID: in1@far\r\nCSeq: 1 INVITE\r\n"
        "Contact: <sip:far@10.0.0.1:5060>\r\nContent-Type: application/sdp\r\n"
        "Content-Length: %zu\r\n\r\n%s", strlen(offer), offer);

    feed(invite);
    g_assert_nonnull(strstr(events->str, "state:incoming"));
    g_assert_cmpuint(media_starts, ==, 0);
    g_assert_true(ims_calls_answer(calls, 1, NULL));
    g_assert_true(g_str_has_prefix(last_sent(), "SIP/2.0 200 "));
    feed("ACK sip:me@10.0.0.2:5060 SIP/2.0\r\n"
         "Via: SIP/2.0/TCP 10.0.0.1:5060;branch=z9hG4bKin2\r\n"
         "From: <sip:+31611111111@ims.example.org>;tag=far\r\n"
         "To: <sip:me@ims.example.org>;tag=x\r\nCall-ID: in1@far\r\nCSeq: 1 ACK\r\n"
         "Content-Length: 0\r\n\r\n");
}

static void test_incoming_answer_reported_before_media(void)
{
    ImsCalls *calls = setup();
    const char *active;

    incoming_answered(calls);
    g_assert_cmpuint(media_starts, ==, 1);
    active = strstr(events->str, "state:active");
    g_assert_nonnull(active);
    g_assert_true(active < strstr(events->str, "media-start"));
    teardown(calls);
}

/* the far end holds the call: a re-INVITE with sendonly is answered
 * recvonly (RFC 3264 6.1), and the unchanged media keeps running */
static void test_remote_hold_answered_recvonly(void)
{
    ImsCalls *calls = setup();
    g_autofree char *held = sdp(30000, "sendonly");
    g_autofree char *reinvite = g_strdup_printf(
        "INVITE sip:me@10.0.0.2:5060 SIP/2.0\r\n"
        "Via: SIP/2.0/TCP 10.0.0.1:5060;branch=z9hG4bKin3\r\n"
        "From: <sip:+31611111111@ims.example.org>;tag=far\r\n"
        "To: <sip:me@ims.example.org>;tag=x\r\nCall-ID: in1@far\r\nCSeq: 2 INVITE\r\n"
        "Contact: <sip:far@10.0.0.1:5060>\r\nContent-Type: application/sdp\r\n"
        "Content-Length: %zu\r\n\r\n%s", strlen(held), held);

    incoming_answered(calls);
    feed(reinvite);
    g_assert_true(g_str_has_prefix(last_sent(), "SIP/2.0 200 "));
    g_assert_nonnull(strstr(last_sent(), "a=recvonly\r\n"));
    g_assert_null(strstr(last_sent(), "a=sendrecv"));
    g_assert_cmpuint(media_starts, ==, 1);
    teardown(calls);
}

/* ------------------------------------------------------------- hold */

static int done_ok = -1;           /* -1: not called; else the result */

static void op_done(ImsCalls *calls, gboolean ok, gpointer data)
{
    (void)calls; (void)data;
    done_ok = ok;
}

/* a re-INVITE from the far end in the incoming call's dialog */
static char *far_reinvite(guint cseq, const char *dir)
{
    g_autofree char *body = sdp(30000, dir);

    return g_strdup_printf(
        "INVITE sip:me@10.0.0.2:5060 SIP/2.0\r\n"
        "Via: SIP/2.0/TCP 10.0.0.1:5060;branch=z9hG4bKre%u\r\n"
        "From: <sip:+31611111111@ims.example.org>;tag=far\r\n"
        "To: <sip:me@ims.example.org>;tag=x\r\nCall-ID: in1@far\r\nCSeq: %u INVITE\r\n"
        "Contact: <sip:far@10.0.0.1:5060>\r\nContent-Type: application/sdp\r\n"
        "Content-Length: %zu\r\n\r\n%s", cseq, cseq, strlen(body), body);
}

/* hold: a re-INVITE in the dialog with sendonly; the 2xx is ACKed with the
 * re-INVITE's CSeq, the call is held and its media stopped. Resume:
 * sendrecv, active again, media started again. */
static void test_hold_and_resume(void)
{
    ImsCalls *calls = setup();
    g_autofree char *reinvite = NULL, *ok = NULL, *resume = NULL, *ok2 = NULL;
    g_autofree char *cseq = NULL, *ackcseq = NULL;
    g_autofree char *far_recvonly = sdp(30000, "recvonly"), *far_sendrecv = sdp(30000, "sendrecv");

    incoming_answered(calls);
    g_assert_cmpuint(media_starts, ==, 1);
    done_ok = -1;
    g_assert_true(ims_calls_hold(calls, 1, TRUE, op_done, NULL, NULL));
    reinvite = g_strdup(last_sent());
    g_assert_true(g_str_has_prefix(reinvite, "INVITE sip:far@10.0.0.1:5060 SIP/2.0\r\n"));
    g_assert_nonnull(strstr(reinvite, "a=sendonly\r\n"));
    g_assert_nonnull(strstr(reinvite, "\r\nTo: <sip:+31611111111@ims.example.org>;tag=far\r\n"));
    cseq = sent_header(reinvite, "CSeq");
    g_assert_cmpstr(cseq, ==, "1 INVITE");
    /* nothing changes before the answer */
    g_assert_cmpint(done_ok, ==, -1);
    g_assert_cmpuint(media_stops, ==, 0);
    /* a second request on the call meanwhile is refused */
    g_assert_false(ims_calls_hold(calls, 1, TRUE, NULL, NULL, NULL));

    ok = response_to(reinvite, 200, "OK", far_recvonly);
    feed(ok);
    g_assert_true(g_str_has_prefix(last_sent(), "ACK sip:far@10.0.0.1:5060 "));
    ackcseq = sent_header(last_sent(), "CSeq");
    g_assert_cmpstr(ackcseq, ==, "1 ACK");
    g_assert_cmpint(done_ok, ==, 1);
    g_assert_cmpuint(media_stops, ==, 1);
    g_assert_nonnull(strstr(events->str, "state:held"));
    /* DTMF needs an active call */
    g_assert_false(ims_calls_send_tones(calls, "1", NULL));

    done_ok = -1;
    g_assert_true(ims_calls_hold(calls, 1, FALSE, op_done, NULL, NULL));
    resume = g_strdup(last_sent());
    g_assert_nonnull(strstr(resume, "a=sendrecv\r\n"));
    g_clear_pointer(&cseq, g_free);
    cseq = sent_header(resume, "CSeq");
    g_assert_cmpstr(cseq, ==, "2 INVITE");
    ok2 = response_to(resume, 200, "OK", far_sendrecv);
    feed(ok2);
    g_assert_cmpint(done_ok, ==, 1);
    g_assert_cmpuint(media_starts, ==, 2);
    g_assert_true(g_str_has_suffix(events->str, "state:active media-start "));
    teardown(calls);
}

/* the far end refuses the hold: the failure is ACKed in the re-INVITE's
 * transaction (same branch), the call stays active, the request fails */
static void test_hold_refused(void)
{
    ImsCalls *calls = setup();
    g_autofree char *reinvite = NULL, *fail = NULL, *via = NULL, *ackvia = NULL;

    incoming_answered(calls);
    done_ok = -1;
    g_assert_true(ims_calls_hold(calls, 1, TRUE, op_done, NULL, NULL));
    reinvite = g_strdup(last_sent());
    fail = response_to(reinvite, 488, "Not Acceptable Here", NULL);
    feed(fail);
    g_assert_true(g_str_has_prefix(last_sent(), "ACK "));
    via = sent_header(reinvite, "Via");
    ackvia = sent_header(last_sent(), "Via");
    g_assert_cmpstr(via, ==, ackvia);
    g_assert_cmpint(done_ok, ==, 0);
    g_assert_cmpuint(media_stops, ==, 0);
    g_assert_null(strstr(events->str, "state:held"));
    /* and the call can be held again */
    g_assert_true(ims_calls_hold(calls, 1, TRUE, NULL, NULL, NULL));
    teardown(calls);
}

/* 481 to the re-INVITE: the dialog is gone, so is the call */
static void test_hold_481_ends_call(void)
{
    ImsCalls *calls = setup();
    g_autofree char *reinvite = NULL, *fail = NULL;

    incoming_answered(calls);
    done_ok = -1;
    g_assert_true(ims_calls_hold(calls, 1, TRUE, op_done, NULL, NULL));
    reinvite = g_strdup(last_sent());
    fail = response_to(reinvite, 481, "Call/Transaction Does Not Exist", NULL);
    feed(fail);
    g_assert_cmpint(done_ok, ==, 0);
    {
        GVariant *list = ims_calls_list(calls);

        g_assert_cmpuint(g_variant_n_children(list), ==, 0);
        g_variant_unref(g_variant_ref_sink(list));
    }
    teardown(calls);
}

/* the far end offers while our hold is in flight: 491 (RFC 3261 14.2) */
static void test_hold_glare(void)
{
    ImsCalls *calls = setup();
    g_autofree char *re = far_reinvite(2, "sendrecv");

    incoming_answered(calls);
    g_assert_true(ims_calls_hold(calls, 1, TRUE, NULL, NULL, NULL));
    feed(re);
    g_assert_true(g_str_has_prefix(last_sent(), "SIP/2.0 491 "));
    teardown(calls);
}

/* held by us, the far end re-offers sendrecv: our answer keeps it held
 * (sendonly) and starts no media */
static void test_far_reinvite_while_held(void)
{
    ImsCalls *calls = setup();
    g_autofree char *reinvite = NULL, *ok = NULL, *re = far_reinvite(2, "sendrecv");
    g_autofree char *far_recvonly = sdp(30000, "recvonly");

    incoming_answered(calls);
    g_assert_true(ims_calls_hold(calls, 1, TRUE, NULL, NULL, NULL));
    reinvite = g_strdup(last_sent());
    ok = response_to(reinvite, 200, "OK", far_recvonly);
    feed(ok);
    feed(re);
    g_assert_true(g_str_has_prefix(last_sent(), "SIP/2.0 200 "));
    g_assert_nonnull(strstr(last_sent(), "a=sendonly\r\n"));
    g_assert_cmpuint(media_starts, ==, 1);
    teardown(calls);
}

/* the 2xx to a re-INVITE sent again: ACKed again, nothing else happens */
static void test_reinvite_2xx_retransmission(void)
{
    ImsCalls *calls = setup();
    g_autofree char *reinvite = NULL, *ok = NULL;
    g_autofree char *far_recvonly = sdp(30000, "recvonly");
    guint n;

    incoming_answered(calls);
    done_ok = -1;
    g_assert_true(ims_calls_hold(calls, 1, TRUE, op_done, NULL, NULL));
    reinvite = g_strdup(last_sent());
    ok = response_to(reinvite, 200, "OK", far_recvonly);
    feed(ok);
    n = sent->len;
    done_ok = -1;
    feed(ok);
    g_assert_cmpuint(sent->len, ==, n + 1);
    g_assert_true(g_str_has_prefix(last_sent(), "ACK "));
    g_assert_cmpint(done_ok, ==, -1);
    g_assert_cmpuint(media_stops, ==, 1);
    teardown(calls);
}

/* the call ends while a hold is in flight: the request fails */
static void test_hold_fails_when_call_ends(void)
{
    ImsCalls *calls = setup();

    incoming_answered(calls);
    done_ok = -1;
    g_assert_true(ims_calls_hold(calls, 1, TRUE, op_done, NULL, NULL));
    feed("BYE sip:me@10.0.0.2:5060 SIP/2.0\r\n"
         "Via: SIP/2.0/TCP 10.0.0.1:5060;branch=z9hG4bKbye\r\n"
         "From: <sip:+31611111111@ims.example.org>;tag=far\r\n"
         "To: <sip:me@ims.example.org>;tag=x\r\nCall-ID: in1@far\r\nCSeq: 3 BYE\r\n"
         "Content-Length: 0\r\n\r\n");
    g_assert_cmpint(done_ok, ==, 0);
    teardown(calls);
}

/* ------------------------------------------------- two calls, swap */

/* a second incoming call, from another number in its own dialog */
static char *second_invite(const char *call_id, const char *number)
{
    g_autofree char *offer = sdp(31000, "sendrecv");

    return g_strdup_printf(
        "INVITE sip:me@10.0.0.2:5060 SIP/2.0\r\n"
        "Via: SIP/2.0/TCP 10.0.0.1:5060;branch=z9hG4bK%s\r\n"
        "From: <sip:%s@ims.example.org>;tag=far2\r\n"
        "To: <sip:me@ims.example.org>\r\nCall-ID: %s\r\nCSeq: 1 INVITE\r\n"
        "Contact: <sip:far2@10.0.0.1:5060>\r\nContent-Type: application/sdp\r\n"
        "Content-Length: %zu\r\n\r\n%s", call_id, number, call_id, strlen(offer), offer);
}

static const char *state_of(ImsCalls *calls, guint want)
{
    static char state[16];
    GVariant *list = ims_calls_list(calls);
    GVariantIter it;
    guint id;
    const char *st, *number, *name;
    gboolean incoming;

    state[0] = '\0';
    g_variant_iter_init(&it, list);
    while (g_variant_iter_next(&it, "(u&sb&s&s)", &id, &st, &incoming, &number, &name))
        if (id == want)
            g_strlcpy(state, st, sizeof(state));
    g_variant_unref(g_variant_ref_sink(list));
    return state;
}

/* the hold re-INVITE we just sent, answered */
static void answer_last_reinvite(const char *dir)
{
    g_autofree char *reinvite = g_strdup(last_sent());
    g_autofree char *body = sdp(30000, dir);
    g_autofree char *ok = NULL;

    g_assert_true(g_str_has_prefix(reinvite, "INVITE sip:far"));
    ok = response_to(reinvite, 200, "OK", body);
    feed(ok);
}

/* an INVITE while a call is up waits: 180, state waiting; a third is busy */
static void test_call_waiting(void)
{
    ImsCalls *calls = setup();
    g_autofree char *in2 = second_invite("in2@far", "+31622222222");
    g_autofree char *in3 = second_invite("in3@far", "+31633333333");

    incoming_answered(calls);
    feed(in2);
    g_assert_true(g_str_has_prefix(last_sent(), "SIP/2.0 180 "));
    g_assert_cmpstr(state_of(calls, 2), ==, "waiting");
    g_assert_cmpstr(state_of(calls, 1), ==, "active");
    /* answering it while the first is active is refused */
    g_assert_false(ims_calls_answer(calls, 2, NULL));
    feed(in3);
    g_assert_true(g_str_has_prefix(last_sent(), "SIP/2.0 486 "));
    teardown(calls);
}

/* HoldAndAnswer: the active call is held, then the waiting one answered;
 * the audio moves with it */
static void test_hold_and_answer(void)
{
    ImsCalls *calls = setup();
    g_autofree char *in2 = second_invite("in2@far", "+31622222222");

    incoming_answered(calls);
    feed(in2);
    done_ok = -1;
    g_assert_true(ims_calls_swap(calls, FALSE, op_done, NULL, NULL));
    g_assert_nonnull(strstr(last_sent(), "a=sendonly\r\n"));
    g_assert_cmpint(done_ok, ==, -1);
    answer_last_reinvite("recvonly");
    g_assert_true(g_str_has_prefix(last_sent(), "SIP/2.0 200 "));
    g_assert_nonnull(strstr(last_sent(), "Call-ID: in2@far\r\n"));
    g_assert_cmpint(done_ok, ==, 1);
    g_assert_cmpstr(state_of(calls, 1), ==, "held");
    g_assert_cmpstr(state_of(calls, 2), ==, "active");
    /* each change lists both calls: held + waiting, then held + active */
    g_assert_true(g_str_has_suffix(events->str, "media-stop state:held state:waiting "
                                                "state:held state:active media-start "));
    teardown(calls);
}

/* SwapCalls: active held, held resumed, one after the other */
static void test_swap_active_and_held(void)
{
    ImsCalls *calls = setup();
    g_autofree char *in2 = second_invite("in2@far", "+31622222222");

    incoming_answered(calls);
    feed(in2);
    g_assert_true(ims_calls_swap(calls, FALSE, NULL, NULL, NULL));
    answer_last_reinvite("recvonly");
    feed("ACK sip:me@10.0.0.2:5060 SIP/2.0\r\n"
         "Via: SIP/2.0/TCP 10.0.0.1:5060;branch=z9hG4bKin2a\r\n"
         "From: <sip:+31622222222@ims.example.org>;tag=far2\r\n"
         "To: <sip:me@ims.example.org>;tag=x\r\nCall-ID: in2@far\r\nCSeq: 1 ACK\r\n"
         "Content-Length: 0\r\n\r\n");
    /* call 2 active, call 1 held: swap them back */
    done_ok = -1;
    g_assert_true(ims_calls_swap(calls, FALSE, op_done, NULL, NULL));
    g_assert_nonnull(strstr(last_sent(), "Call-ID: in2@far\r\n"));
    g_assert_nonnull(strstr(last_sent(), "a=sendonly\r\n"));
    answer_last_reinvite("recvonly");
    /* then the resume of call 1 */
    g_assert_nonnull(strstr(last_sent(), "Call-ID: in1@far\r\n"));
    g_assert_nonnull(strstr(last_sent(), "a=sendrecv\r\n"));
    g_assert_cmpint(done_ok, ==, -1);
    answer_last_reinvite("sendrecv");
    g_assert_cmpint(done_ok, ==, 1);
    g_assert_cmpstr(state_of(calls, 1), ==, "active");
    g_assert_cmpstr(state_of(calls, 2), ==, "held");
    teardown(calls);
}

/* ReleaseAndAnswer: the active call ends, the waiting one is answered */
static void test_release_and_answer(void)
{
    ImsCalls *calls = setup();
    g_autofree char *in2 = second_invite("in2@far", "+31622222222");
    gboolean saw_bye = FALSE;

    incoming_answered(calls);
    feed(in2);
    done_ok = -1;
    g_assert_true(ims_calls_swap(calls, TRUE, op_done, NULL, NULL));
    for (guint i = 0; i < sent->len; i++)
        if (g_str_has_prefix(g_ptr_array_index(sent, i), "BYE sip:far@"))
            saw_bye = TRUE;
    g_assert_true(saw_bye);
    g_assert_true(g_str_has_prefix(last_sent(), "SIP/2.0 200 "));
    g_assert_nonnull(strstr(last_sent(), "Call-ID: in2@far\r\n"));
    g_assert_cmpint(done_ok, ==, 1);
    g_assert_cmpstr(state_of(calls, 1), ==, "");
    g_assert_cmpstr(state_of(calls, 2), ==, "active");
    teardown(calls);
}

/* the hold is refused: the waiting call keeps waiting, the swap fails */
static void test_swap_hold_refused(void)
{
    ImsCalls *calls = setup();
    g_autofree char *in2 = second_invite("in2@far", "+31622222222");
    g_autofree char *reinvite = NULL, *fail = NULL;

    incoming_answered(calls);
    feed(in2);
    done_ok = -1;
    g_assert_true(ims_calls_swap(calls, FALSE, op_done, NULL, NULL));
    reinvite = g_strdup(last_sent());
    fail = response_to(reinvite, 488, "Not Acceptable Here", NULL);
    feed(fail);
    g_assert_cmpint(done_ok, ==, 0);
    g_assert_cmpstr(state_of(calls, 1), ==, "active");
    g_assert_cmpstr(state_of(calls, 2), ==, "waiting");
    teardown(calls);
}

/* a dial while a call is active holds it first; the INVITE follows the 2xx */
static void test_dial_holds_active_first(void)
{
    ImsCalls *calls = setup();
    guint n;

    incoming_answered(calls);
    g_assert_cmpuint(ims_calls_dial(calls, "+31633333333", NULL), ==, 2);
    g_assert_nonnull(strstr(last_sent(), "a=sendonly\r\n"));
    g_assert_cmpstr(state_of(calls, 2), ==, "dialing");
    n = sent->len;
    answer_last_reinvite("recvonly");
    g_assert_cmpuint(sent->len, ==, n + 2);         /* the ACK, then the INVITE */
    g_assert_true(g_str_has_prefix(last_sent(), "INVITE tel:+31633333333 "));
    g_assert_cmpstr(state_of(calls, 1), ==, "held");
    /* a third is no room */
    g_assert_cmpuint(ims_calls_dial(calls, "+31644444444", NULL), ==, 0);
    teardown(calls);
}

/* the hold for a dial is refused: the new call ends, its INVITE never goes */
static void test_dial_hold_refused(void)
{
    ImsCalls *calls = setup();
    g_autofree char *reinvite = NULL, *fail = NULL;

    incoming_answered(calls);
    g_assert_cmpuint(ims_calls_dial(calls, "+31633333333", NULL), ==, 2);
    reinvite = g_strdup(last_sent());
    fail = response_to(reinvite, 488, "Not Acceptable Here", NULL);
    feed(fail);
    g_assert_cmpstr(state_of(calls, 2), ==, "");
    g_assert_cmpstr(state_of(calls, 1), ==, "active");
    for (guint i = 0; i < sent->len; i++)
        g_assert_false(g_str_has_prefix(g_ptr_array_index(sent, i), "INVITE tel:"));
    teardown(calls);
}

/* hung up before its INVITE went out: no CANCEL, no INVITE after the hold */
static void test_dial_hangup_before_invite(void)
{
    ImsCalls *calls = setup();

    incoming_answered(calls);
    g_assert_cmpuint(ims_calls_dial(calls, "+31633333333", NULL), ==, 2);
    g_assert_true(ims_calls_hangup(calls, 2, IMS_CALL_HANGUP_TERMINATE, NULL));
    g_assert_cmpstr(state_of(calls, 2), ==, "");
    answer_last_reinvite("recvonly");
    for (guint i = 0; i < sent->len; i++) {
        g_assert_false(g_str_has_prefix(g_ptr_array_index(sent, i), "INVITE tel:"));
        g_assert_false(g_str_has_prefix(g_ptr_array_index(sent, i), "CANCEL "));
    }
    teardown(calls);
}

/* the waiting caller gives up: 487 to its INVITE */
static void test_waiting_cancelled(void)
{
    ImsCalls *calls = setup();
    g_autofree char *in2 = second_invite("in2@far", "+31622222222");

    incoming_answered(calls);
    feed(in2);
    feed("CANCEL sip:me@10.0.0.2:5060 SIP/2.0\r\n"
         "Via: SIP/2.0/TCP 10.0.0.1:5060;branch=z9hG4bKin2@far\r\n"
         "From: <sip:+31622222222@ims.example.org>;tag=far2\r\n"
         "To: <sip:me@ims.example.org>\r\nCall-ID: in2@far\r\nCSeq: 1 CANCEL\r\n"
         "Content-Length: 0\r\n\r\n");
    g_assert_true(g_str_has_prefix(last_sent(), "SIP/2.0 487 "));
    g_assert_cmpstr(state_of(calls, 2), ==, "");
    teardown(calls);
}

/* two calls up, the hold of the active one refused: the held one is not
 * resumed (two calls with the audio) and the swap fails */
static void test_swap_hold_refused_keeps_held(void)
{
    ImsCalls *calls = setup();
    g_autofree char *in2 = second_invite("in2@far", "+31622222222");
    g_autofree char *reinvite = NULL, *fail = NULL;
    guint n;

    incoming_answered(calls);
    feed(in2);
    g_assert_true(ims_calls_swap(calls, FALSE, NULL, NULL, NULL));
    answer_last_reinvite("recvonly");             /* 1 held, 2 active */
    feed("ACK sip:me@10.0.0.2:5060 SIP/2.0\r\n"
         "Via: SIP/2.0/TCP 10.0.0.1:5060;branch=z9hG4bKin2b\r\n"
         "From: <sip:+31622222222@ims.example.org>;tag=far2\r\n"
         "To: <sip:me@ims.example.org>;tag=x\r\nCall-ID: in2@far\r\nCSeq: 1 ACK\r\n"
         "Content-Length: 0\r\n\r\n");
    done_ok = -1;
    g_assert_true(ims_calls_swap(calls, FALSE, op_done, NULL, NULL));
    reinvite = g_strdup(last_sent());
    fail = response_to(reinvite, 488, "Not Acceptable Here", NULL);
    n = sent->len;
    feed(fail);
    g_assert_cmpuint(sent->len, ==, n + 1);         /* the ACK, no resume */
    g_assert_cmpint(done_ok, ==, 0);
    g_assert_cmpstr(state_of(calls, 1), ==, "held");
    g_assert_cmpstr(state_of(calls, 2), ==, "active");
    /* and resuming call 1 by itself is refused while 2 is active */
    g_assert_false(ims_calls_hold(calls, 1, FALSE, NULL, NULL, NULL));
    teardown(calls);
}

/* one call held, another waiting: the swap answers the waiting one */
static void test_swap_held_and_waiting(void)
{
    ImsCalls *calls = setup();
    g_autofree char *in2 = second_invite("in2@far", "+31622222222");

    incoming_answered(calls);
    g_assert_true(ims_calls_hold(calls, 1, TRUE, NULL, NULL, NULL));
    answer_last_reinvite("recvonly");
    feed(in2);
    g_assert_cmpstr(state_of(calls, 2), ==, "waiting");
    done_ok = -1;
    g_assert_true(ims_calls_swap(calls, FALSE, op_done, NULL, NULL));
    g_assert_true(g_str_has_prefix(last_sent(), "SIP/2.0 200 "));
    g_assert_nonnull(strstr(last_sent(), "Call-ID: in2@far\r\n"));
    g_assert_cmpint(done_ok, ==, 1);
    g_assert_cmpstr(state_of(calls, 1), ==, "held");
    g_assert_cmpstr(state_of(calls, 2), ==, "active");
    teardown(calls);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    parser_init();
    g_test_add_func("/call/early-media-runs-on", test_early_media_runs_on);
    g_test_add_func("/call/answer-reported-before-media", test_answer_reported_before_media);
    g_test_add_func("/call/incoming-answer-reported-before-media",
                    test_incoming_answer_reported_before_media);
    g_test_add_func("/call/remote-hold-answered-recvonly", test_remote_hold_answered_recvonly);
    g_test_add_func("/call/hold-and-resume", test_hold_and_resume);
    g_test_add_func("/call/hold-refused", test_hold_refused);
    g_test_add_func("/call/hold-481-ends-call", test_hold_481_ends_call);
    g_test_add_func("/call/hold-glare", test_hold_glare);
    g_test_add_func("/call/far-reinvite-while-held", test_far_reinvite_while_held);
    g_test_add_func("/call/reinvite-2xx-retransmission", test_reinvite_2xx_retransmission);
    g_test_add_func("/call/hold-fails-when-call-ends", test_hold_fails_when_call_ends);
    g_test_add_func("/call/waiting", test_call_waiting);
    g_test_add_func("/call/hold-and-answer", test_hold_and_answer);
    g_test_add_func("/call/swap-active-and-held", test_swap_active_and_held);
    g_test_add_func("/call/release-and-answer", test_release_and_answer);
    g_test_add_func("/call/swap-hold-refused", test_swap_hold_refused);
    g_test_add_func("/call/dial-holds-active-first", test_dial_holds_active_first);
    g_test_add_func("/call/dial-hold-refused", test_dial_hold_refused);
    g_test_add_func("/call/dial-hangup-before-invite", test_dial_hangup_before_invite);
    g_test_add_func("/call/waiting-cancelled", test_waiting_cancelled);
    g_test_add_func("/call/swap-hold-refused-keeps-held", test_swap_hold_refused_keeps_held);
    g_test_add_func("/call/swap-held-and-waiting", test_swap_held_and_waiting);
    return g_test_run();
}
