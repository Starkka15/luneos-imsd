/*
 * SMS over IP: the relay layer (rp.c), and the MESSAGEs that carry it
 * (sms.c) against a fake registration
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <osipparser2/osip_parser.h>
#include <string.h>

/* ------------------------------------------------------------- fakes */

struct _ImsReg { int unused; };

static struct _ImsReg fake_reg;
static ImsRegSipFunc sip_cb;
static gpointer sip_data;
static gboolean sms_tag;
static gboolean registered = TRUE;
static GPtrArray *sent;           /* GBytes: requests and responses, in order */
static GString *events;

const char *ims_reg_vip(ImsReg *r) { (void)r; return "10.0.0.2"; }
guint16 ims_reg_port_us(ImsReg *r) { (void)r; return 5060; }
const char *ims_reg_domain(ImsReg *r) { (void)r; return "ims.example.org"; }
char *ims_reg_pani(ImsReg *r) { (void)r; return g_strdup("IEEE-802.11"); }
const char *ims_reg_public_uri(ImsReg *r) { (void)r; return "sip:me@ims.example.org"; }
char *ims_reg_route(ImsReg *r) { (void)r; return g_strdup("<sip:10.0.0.1:5060;lr>"); }
char *ims_reg_sec_agree_headers(ImsReg *r) { (void)r; return g_strdup(""); }
ImsRegState ims_reg_state(ImsReg *r)
{
    (void)r;
    return registered ? IMS_REG_REGISTERED : IMS_REG_IDLE;
}
void ims_reg_set_sms(ImsReg *r, gboolean on) { (void)r; sms_tag = on; }

/* what was there before: the calls module, here a recorder */
static void next_handler(ImsReg *r, void *m, ImsTpKind kind, const char *peer,
                         guint16 pport, guint16 lport, gpointer data)
{
    osip_message_t *msg = m;

    (void)r; (void)kind; (void)peer; (void)pport; (void)lport;
    g_assert_true(data == &fake_reg);
    g_string_append_printf(events, "next:%s ", MSG_IS_REQUEST(msg) ? msg->sip_method : "response");
}

ImsRegSipFunc ims_reg_sip_handler(ImsReg *r, gpointer *data)
{
    (void)r;
    *data = sip_data;
    return sip_cb;
}

void ims_reg_set_sip_handler(ImsReg *r, ImsRegSipFunc cb, gpointer data)
{
    (void)r;
    sip_cb = cb;
    sip_data = data;
}

gboolean ims_reg_send_len(ImsReg *r, const char *msg, gsize len, GError **error)
{
    (void)r;
    if (!registered) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED, "not registered");
        return FALSE;
    }
    g_ptr_array_add(sent, g_bytes_new(msg, len));
    return TRUE;
}

gboolean ims_reg_reply(ImsReg *r, ImsTpKind kind, const char *peer, guint16 pport,
                       guint16 lport, const char *msg, GError **error)
{
    (void)r; (void)kind; (void)peer; (void)pport; (void)lport; (void)error;
    g_ptr_array_add(sent, g_bytes_new(msg, strlen(msg)));
    return TRUE;
}

static void assert_bytes(GBytes *b, const guint8 *want, gsize want_len)
{
    gsize len = 0;
    const guint8 *d = g_bytes_get_data(b, &len);

    g_assert_cmpmem(d, len, want, want_len);
}

/* TS 24.011 8.2.5.1: length, TON/NPI, BCD with an F filler */
static void test_rp_address(void)
{
    static const guint8 intl[] = { 0x07, 0x91, 0x13, 0x56, 0x04, 0x00, 0x00, 0xf0 };
    static const guint8 even[] = { 0x03, 0x81, 0x21, 0x43 };
    g_autoptr(GBytes) a = ims_rp_address("+31654000000", NULL);
    g_autoptr(GBytes) b = ims_rp_address("1234", NULL);
    g_autofree char *back = NULL, *back2 = NULL;

    assert_bytes(a, intl, sizeof(intl));
    assert_bytes(b, even, sizeof(even));
    back = ims_rp_address_str(intl, sizeof(intl));
    g_assert_cmpstr(back, ==, "+31654000000");
    back2 = ims_rp_address_str(even, sizeof(even));
    g_assert_cmpstr(back2, ==, "1234");
    g_assert_null(ims_rp_address("", NULL));
    g_assert_null(ims_rp_address(NULL, NULL));
    g_assert_null(ims_rp_address("+31x", NULL));
    g_assert_null(ims_rp_address("+123456789012345678901", NULL));
    /* a length that does not match is no address */
    g_assert_null(ims_rp_address_str(intl, sizeof(intl) - 1));
    /* a filler that is not the last nibble */
    {
        static const guint8 badfill[] = { 0x03, 0x91, 0xf1, 0x21 };

        g_assert_null(ims_rp_address_str(badfill, sizeof(badfill)));
    }
}

/* RP-DATA from the MS: MTI 0, MR, empty RP-OA, RP-DA the SC, RP-UD */
/* oFono's SC address in each form RILs give it */
static void test_rp_sc_number(void)
{
    static const struct { const char *in, *out; } t[] = {
        { "+31654000000", "+31654000000" },
        { " 0654000000 ", "0654000000" },
        { "\"31654000000\",145", "+31654000000" },
        { "\"+31654000000\",145", "+31654000000" },
        { "\"31654000000\" , 145", "+31654000000" },
        { "\"0654000000\",129", "0654000000" },
        { "\"31654000000\"", "31654000000" },
        { "\"31654000000\",", "31654000000" },
    };

    for (gsize i = 0; i < G_N_ELEMENTS(t); i++) {
        g_autofree char *n = ims_rp_sc_number(t[i].in);

        g_assert_cmpstr(n, ==, t[i].out);
    }
    g_assert_null(ims_rp_sc_number("\"31654000000"));
    g_assert_null(ims_rp_sc_number(NULL));
}

static void test_rp_data_ms(void)
{
    static const guint8 tpdu[] = { 0x01, 0x05, 0x0b, 0x91, 0x13, 0x26, 0x11, 0x11, 0x11,
                                   0xf1, 0x00, 0x00, 0x01, 0x31 };
    guint8 want[3 + 8 + 1 + sizeof(tpdu)] = { 0x00, 0x2a, 0x00,
        0x07, 0x91, 0x13, 0x56, 0x04, 0x00, 0x00, 0xf0, sizeof(tpdu) };
    g_autoptr(GBytes) m = NULL;
    guint8 big[233] = { 0 };

    memcpy(want + 12, tpdu, sizeof(tpdu));
    m = ims_rp_data_ms(0x2a, "+31654000000", tpdu, sizeof(tpdu), NULL);
    assert_bytes(m, want, sizeof(want));
    g_assert_null(ims_rp_data_ms(1, "", tpdu, sizeof(tpdu), NULL));
    g_assert_null(ims_rp_data_ms(1, "+316", tpdu, 0, NULL));
    g_assert_null(ims_rp_data_ms(1, "+316", big, sizeof(big), NULL));
}

static void test_rp_ack_error_ms(void)
{
    static const guint8 ack[] = { 0x02, 0x07, 0x41, 0x02, 0x00, 0x00 };
    static const guint8 err[] = { 0x04, 0x07, 0x01, 0x6f };
    g_autoptr(GBytes) a = ims_rp_ack_ms(7);
    g_autoptr(GBytes) e = ims_rp_error_ms(7, 111);

    assert_bytes(a, ack, sizeof(ack));
    assert_bytes(e, err, sizeof(err));
    /* RP-Cause is 7 bits; the top one is the extension flag, never set */
    {
        g_autoptr(GBytes) e2 = ims_rp_error_ms(7, 0x80 | 111);

        assert_bytes(e2, err, sizeof(err));
    }
}

/* RP-DATA from the network: the SC in RP-OA, as oFono's PDU starts */
static void test_rp_parse_data_n(void)
{
    static const guint8 m[] = { 0x01, 0x33, 0x07, 0x91, 0x13, 0x56, 0x04, 0x00, 0x00, 0xf0,
                                0x00, 0x03, 0x04, 0x0b, 0x91 };
    static const guint8 oa[] = { 0x07, 0x91, 0x13, 0x56, 0x04, 0x00, 0x00, 0xf0 };
    static const guint8 ud[] = { 0x04, 0x0b, 0x91 };
    ImsRp rp;

    g_assert_true(ims_rp_parse(m, sizeof(m), &rp, NULL));
    g_assert_cmpint(rp.type, ==, IMS_RP_DATA_N);
    g_assert_cmpuint(rp.mr, ==, 0x33);
    g_assert_cmpint(rp.cause, ==, -1);
    assert_bytes(rp.oa, oa, sizeof(oa));
    assert_bytes(rp.ud, ud, sizeof(ud));
    ims_rp_clear(&rp);
    /* cut short anywhere: refused, nothing left over */
    for (gsize n = 0; n < sizeof(m); n++) {
        g_assert_false(ims_rp_parse(m, n, &rp, NULL));
        g_assert_null(rp.oa);
        g_assert_null(rp.ud);
    }
}

static void test_rp_parse_ack_error_n(void)
{
    static const guint8 ack[] = { 0x03, 0x09 };
    static const guint8 ack_ud[] = { 0x03, 0x09, 0x41, 0x02, 0x01, 0x00 };
    static const guint8 err[] = { 0x05, 0x09, 0x01, 0x95 };   /* ext bit, cause 21 */
    static const guint8 err_short[] = { 0x05, 0x09, 0x00 };
    static const guint8 rep[] = { 0x01, 0x00 };
    ImsRp rp;

    g_assert_true(ims_rp_parse(ack, sizeof(ack), &rp, NULL));
    g_assert_cmpint(rp.type, ==, IMS_RP_ACK_N);
    g_assert_cmpuint(rp.mr, ==, 9);
    g_assert_null(rp.ud);
    ims_rp_clear(&rp);
    g_assert_true(ims_rp_parse(ack_ud, sizeof(ack_ud), &rp, NULL));
    assert_bytes(rp.ud, rep, sizeof(rep));
    ims_rp_clear(&rp);
    g_assert_true(ims_rp_parse(err, sizeof(err), &rp, NULL));
    g_assert_cmpint(rp.type, ==, IMS_RP_ERROR_N);
    g_assert_cmpint(rp.cause, ==, 21);
    ims_rp_clear(&rp);
    g_assert_false(ims_rp_parse(err_short, sizeof(err_short), &rp, NULL));
}

/* ------------------------------------------------------ over SIP */

static guint last_token;
static int sent_ok = -1;
static int sent_mr = -1;

static void on_pdu(ImsSms *sms, guint token, const guint8 *pdu, gsize len, gpointer data,
                   const char *what)
{
    (void)sms; (void)data;
    last_token = token;
    g_string_append_printf(events, "%s:%u:", what, token);
    for (gsize i = 0; i < len; i++)
        g_string_append_printf(events, "%02x", pdu[i]);
    g_string_append_c(events, ' ');
}

static void on_incoming(ImsSms *sms, guint token, const guint8 *pdu, gsize len, gpointer data)
{
    on_pdu(sms, token, pdu, len, data, "in");
}

static void on_report(ImsSms *sms, guint token, const guint8 *pdu, gsize len, gpointer data)
{
    on_pdu(sms, token, pdu, len, data, "report");
}

static void on_sent(ImsSms *sms, ImsSmsResult result, guint8 tp_mr, gpointer data)
{
    (void)sms;
    g_assert_true(data == &sent_ok);
    sent_ok = (int)result;
    sent_mr = tp_mr;
}

static ImsSms *setup(void)
{
    sent = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
    events = g_string_new(NULL);
    registered = TRUE;
    sent_ok = sent_mr = -1;
    last_token = 0;
    sip_cb = next_handler;
    sip_data = &fake_reg;
    return ims_sms_new(&fake_reg, on_incoming, on_report, NULL);
}

static void teardown(ImsSms *sms)
{
    ims_sms_free(sms);
    /* the handler before is back, and the tag gone */
    g_assert_true(sip_cb == next_handler);
    g_assert_false(sms_tag);
    g_ptr_array_free(sent, TRUE);
    g_string_free(events, TRUE);
}

/* the text of what we sent, up to the body */
static char *sent_head(guint i)
{
    gsize len = 0;
    const char *d = g_bytes_get_data(g_ptr_array_index(sent, i), &len);
    const char *end = g_strstr_len(d, (gssize)len, "\r\n\r\n");

    g_assert_nonnull(end);
    return g_strndup(d, (gsize)(end - d) + 4);
}

static GBytes *sent_body(guint i)
{
    gsize len = 0;
    const char *d = g_bytes_get_data(g_ptr_array_index(sent, i), &len);
    const char *end = g_strstr_len(d, (gssize)len, "\r\n\r\n");

    return g_bytes_new(end + 4, len - (gsize)(end + 4 - d));
}

static char *header_of(const char *head, const char *name)
{
    g_autofree char *key = g_strdup_printf("\r\n%s: ", name);
    const char *p = strstr(head, key), *e;

    if (!p)
        return NULL;
    p += strlen(key);
    e = strstr(p, "\r\n");
    return g_strndup(p, (gsize)(e - p));
}

/* a SIP message with a binary body, parsed as the transport hands it up */
static void feed_len(const char *head, const guint8 *body, gsize blen)
{
    GByteArray *a = g_byte_array_new();
    g_autofree char *cl = g_strdup_printf("Content-Length: %zu\r\n\r\n", blen);
    osip_message_t *msg = NULL;
    guint8 nul = 0;

    g_byte_array_append(a, (const guint8 *)head, (guint)strlen(head));
    g_byte_array_append(a, (const guint8 *)cl, (guint)strlen(cl));
    if (blen)
        g_byte_array_append(a, body, (guint)blen);
    g_byte_array_append(a, &nul, 1);
    g_assert_cmpint(osip_message_init(&msg), ==, 0);
    g_assert_cmpint(osip_message_parse(msg, (const char *)a->data, a->len - 1), ==, 0);
    sip_cb(&fake_reg, msg, IMS_TP_TCP, "10.0.0.1", 5060, 5060, sip_data);
    osip_message_free(msg);
    g_byte_array_free(a, TRUE);
}

/* the network's MESSAGE carrying an RP message */
static void network_message(const char *pai, const guint8 *rp, gsize len)
{
    g_autofree char *head = g_strdup_printf(
        "MESSAGE sip:me@10.0.0.2:5060 SIP/2.0\r\n"
        "Via: SIP/2.0/TCP 10.0.0.1:5060;branch=z9hG4bKsc1\r\n"
        "From: <sip:+31654000000@ims.example.org>;tag=sc\r\n"
        "To: <sip:me@ims.example.org>\r\nCall-ID: sc1@net\r\nCSeq: 7 MESSAGE\r\n"
        "%s%s%s"
        "Content-Type: application/vnd.3gpp.sms\r\n",
        pai ? "P-Asserted-Identity: " : "", pai ? pai : "", pai ? "\r\n" : "");

    feed_len(head, rp, len);
}

static void response_to(guint i, int code)
{
    g_autofree char *head = sent_head(i);
    g_autofree char *via = header_of(head, "Via"), *from = header_of(head, "From");
    g_autofree char *to = header_of(head, "To"), *cid = header_of(head, "Call-ID");
    g_autofree char *resp = g_strdup_printf("SIP/2.0 %d Whatever\r\nVia: %s\r\nFrom: %s\r\n"
                                            "To: %s;tag=n\r\nCall-ID: %s\r\nCSeq: 1 MESSAGE\r\n",
                                            code, via, from, to, cid);

    feed_len(resp, NULL, 0);
}

static const guint8 submit[] = { 0x01, 0x00, 0x0b, 0x91, 0x13, 0x26, 0x11, 0x11, 0x11, 0xf1,
                                 0x00, 0x00, 0x01, 0x31 };

/* sent: a MESSAGE to the SC with RP-DATA, our TP-MR in it; 202, then the
 * SC's RP-ACK in a MESSAGE of its own */
static void test_sms_send(void)
{
    ImsSms *sms = setup();
    g_autofree char *head = NULL, *ct = NULL, *cl = NULL;
    g_autoptr(GBytes) body = NULL;
    const guint8 *b;
    gsize blen = 0;
    guint8 rp_mr, tp_mr, ack[2] = { 0x03, 0 };

    g_assert_true(sms_tag);
    g_assert_true(ims_sms_send(sms, "+31654000000", submit, sizeof(submit), on_sent,
                               &sent_ok, NULL));
    g_assert_cmpuint(sent->len, ==, 1);
    head = sent_head(0);
    g_assert_true(g_str_has_prefix(head,
                  "MESSAGE sip:+31654000000@ims.example.org;user=phone SIP/2.0\r\n"));
    g_assert_nonnull(strstr(head, "\r\nRoute: <sip:10.0.0.1:5060;lr>\r\n"));
    g_assert_nonnull(strstr(head, "\r\nFrom: <sip:me@ims.example.org>;tag="));
    g_assert_nonnull(strstr(head, "\r\nTo: <sip:+31654000000@ims.example.org;user=phone>\r\n"));
    g_assert_nonnull(strstr(head, "\r\nCSeq: 1 MESSAGE\r\n"));
    g_assert_nonnull(strstr(head, "\r\nRequest-Disposition: no-fork\r\n"));
    ct = header_of(head, "Content-Type");
    g_assert_cmpstr(ct, ==, "application/vnd.3gpp.sms");
    body = sent_body(0);
    b = g_bytes_get_data(body, &blen);
    cl = header_of(head, "Content-Length");
    g_assert_cmpuint(g_ascii_strtoull(cl, NULL, 10), ==, blen);
    /* RP-DATA MS->N: MR, no RP-OA, the SC, then the SMS-SUBMIT */
    g_assert_cmpuint(blen, ==, 3 + 8 + 1 + sizeof(submit));
    g_assert_cmpuint(b[0], ==, 0x00);
    rp_mr = b[1];
    g_assert_cmpuint(b[2], ==, 0x00);
    g_assert_cmpuint(b[3], ==, 7);
    g_assert_cmpuint(b[11], ==, sizeof(submit));
    tp_mr = b[13];
    g_assert_cmpmem(b + 14, blen - 14, submit + 2, sizeof(submit) - 2);
    response_to(0, 202);
    g_assert_cmpint(sent_ok, ==, -1);
    /* an RP-ACK for another MR is not ours */
    ack[1] = (guint8)(rp_mr + 1);
    network_message("<sip:+31654000000@ims.example.org>", ack, sizeof(ack));
    g_assert_cmpint(sent_ok, ==, -1);
    ack[1] = rp_mr;
    network_message("<sip:+31654000000@ims.example.org>", ack, sizeof(ack));
    g_assert_cmpint(sent_ok, ==, IMS_SMS_SENT);
    g_assert_cmpint(sent_mr, ==, tp_mr);
    /* each network MESSAGE answered 200 */
    {
        g_autofree char *h = sent_head(sent->len - 1);

        g_assert_true(g_str_has_prefix(h, "SIP/2.0 200 "));
    }
    /* the next one gets the next references */
    sent_ok = -1;
    g_assert_true(ims_sms_send(sms, "+31654000000", submit, sizeof(submit), on_sent,
                               &sent_ok, NULL));
    {
        g_autoptr(GBytes) b2 = sent_body(sent->len - 1);
        const guint8 *d = g_bytes_get_data(b2, NULL);

        g_assert_cmpuint(d[1], ==, (guint8)(rp_mr + 1));
        g_assert_cmpuint(d[13], ==, (guint8)(tp_mr + 1));
    }
    teardown(sms);
    /* freed with one in flight: no callback */
    g_assert_cmpint(sent_ok, ==, -1);
}

static guint8 rp_mr_of_last(void)
{
    g_autoptr(GBytes) b = sent_body(sent->len - 1);

    return ((const guint8 *)g_bytes_get_data(b, NULL))[1];
}

/* the SC as some RILs give it, in +CSCA's form: the same MESSAGE */
static void test_sms_send_csca(void)
{
    ImsSms *sms = setup();
    g_autofree char *head = NULL;
    g_autoptr(GBytes) body = NULL;
    const guint8 *b;
    static const guint8 sc[] = { 0x07, 0x91, 0x13, 0x56, 0x04, 0x00, 0x00, 0xf0 };

    g_assert_true(ims_sms_send(sms, "\"31654000000\",145", submit, sizeof(submit),
                               NULL, NULL, NULL));
    head = sent_head(0);
    g_assert_true(g_str_has_prefix(head,
                  "MESSAGE sip:+31654000000@ims.example.org;user=phone SIP/2.0\r\n"));
    g_assert_null(strstr(head, "\r\nIn-Reply-To: "));
    body = sent_body(0);
    b = g_bytes_get_data(body, NULL);
    g_assert_cmpmem(b + 3, sizeof(sc), sc, sizeof(sc));
    teardown(sms);
}

/* the MESSAGE refused, or the SC's RP-ERROR: failed */
static void test_sms_send_fails(void)
{
    ImsSms *sms = setup();
    guint8 err[4] = { 0x05, 0, 0x01, 0x2a };

    g_assert_true(ims_sms_send(sms, "+31654000000", submit, sizeof(submit), on_sent,
                               &sent_ok, NULL));
    response_to(0, 403);
    g_assert_cmpint(sent_ok, ==, IMS_SMS_SIP_REFUSED);
    sent_ok = -1;
    g_assert_true(ims_sms_send(sms, "+31654000000", submit, sizeof(submit), on_sent,
                               &sent_ok, NULL));
    err[1] = rp_mr_of_last();
    response_to(sent->len - 1, 202);
    network_message(NULL, err, sizeof(err));
    g_assert_cmpint(sent_ok, ==, IMS_SMS_RP_ERROR);
    /* and the registration going: what is in flight fails */
    sent_ok = -1;
    g_assert_true(ims_sms_send(sms, "+31654000000", submit, sizeof(submit), on_sent,
                               &sent_ok, NULL));
    ims_sms_drop_all(sms);
    g_assert_cmpint(sent_ok, ==, IMS_SMS_DROPPED);
    teardown(sms);
}

/* no RP-ACK in time */
static void test_sms_send_timeout(void)
{
    ImsSms *sms = setup();

    ims_sms_set_timeout(sms, 10);
    g_assert_true(ims_sms_send(sms, "+31654000000", submit, sizeof(submit), on_sent,
                               &sent_ok, NULL));
    response_to(0, 202);
    while (sent_ok == -1)
        g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(sent_ok, ==, IMS_SMS_TIMEOUT);
    teardown(sms);
}

static void test_sms_send_refused_here(void)
{
    ImsSms *sms = setup();
    static const guint8 deliver[] = { 0x00, 0x00 };

    /* not an SMS-SUBMIT */
    g_assert_false(ims_sms_send(sms, "+31654000000", deliver, sizeof(deliver), on_sent,
                                &sent_ok, NULL));
    g_assert_false(ims_sms_send(sms, "+31654000000", submit, 1, on_sent, &sent_ok, NULL));
    /* no SC */
    g_assert_false(ims_sms_send(sms, "", submit, sizeof(submit), on_sent, &sent_ok, NULL));
    registered = FALSE;
    g_assert_false(ims_sms_send(sms, "+31654000000", submit, sizeof(submit), on_sent,
                                &sent_ok, NULL));
    g_assert_cmpuint(sent->len, ==, 0);
    g_assert_cmpint(sent_ok, ==, -1);
    teardown(sms);
}

/* a configured PSI is the Request-URI */
static void test_sms_send_psi(void)
{
    ImsSms *sms = setup();
    g_autofree char *head = NULL;

    ims_sms_set_psi(sms, "sip:sc@ims.example.org");
    g_assert_true(ims_sms_send(sms, "+31654000000", submit, sizeof(submit), NULL, NULL,
                               NULL));
    head = sent_head(0);
    g_assert_true(g_str_has_prefix(head, "MESSAGE sip:sc@ims.example.org SIP/2.0\r\n"));
    teardown(sms);
}

/* RP-DATA N->MS: the SC address and the SMS-DELIVER (with NULs in it)
 * handed up; acknowledged with RP-ACK to the asserted identity */
static const guint8 rp_deliver[] = { 0x01, 0x42, 0x07, 0x91, 0x13, 0x56, 0x04, 0x00, 0x00, 0xf0,
                                     0x00, 0x06, 0x04, 0x00, 0x00, 0x00, 0x01, 0x31 };

static void test_sms_receive(void)
{
    ImsSms *sms = setup();
    g_autofree char *head = NULL, *resp = NULL;
    g_autoptr(GBytes) body = NULL;
    static const guint8 rp_ack[] = { 0x02, 0x42, 0x41, 0x02, 0x00, 0x00 };
    gsize blen = 0;
    const guint8 *b;

    network_message("\"SC\" <tel:+31654000000>", rp_deliver, sizeof(rp_deliver));
    resp = sent_head(0);
    g_assert_true(g_str_has_prefix(resp, "SIP/2.0 200 "));
    g_assert_nonnull(strstr(resp, "\r\nCall-ID: sc1@net\r\n"));
    g_assert_nonnull(strstr(resp, "\r\nTo: <sip:me@ims.example.org>;tag="));
    g_assert_cmpstr(events->str, ==, "in:1:07911356040000f0040000000131 ");
    g_assert_true(ims_sms_ack(sms, last_token, TRUE, NULL));
    g_assert_cmpuint(sent->len, ==, 2);
    head = sent_head(1);
    g_assert_true(g_str_has_prefix(head, "MESSAGE tel:+31654000000 SIP/2.0\r\n"));
    /* names the MESSAGE it answers (TS 24.341 5.3.2.5) */
    g_assert_nonnull(strstr(head, "\r\nIn-Reply-To: sc1@net\r\n"));
    body = sent_body(1);
    b = g_bytes_get_data(body, &blen);
    g_assert_cmpmem(b, blen, rp_ack, sizeof(rp_ack));
    /* once only */
    g_assert_false(ims_sms_ack(sms, last_token, TRUE, NULL));
    g_assert_false(ims_sms_ack(sms, 99, TRUE, NULL));
    teardown(sms);
}

/* refused: RP-ERROR; with no asserted identity, to From */
static void test_sms_receive_refused(void)
{
    ImsSms *sms = setup();
    g_autofree char *head = NULL;
    g_autoptr(GBytes) body = NULL;
    static const guint8 rp_err[] = { 0x04, 0x42, 0x01, 22 };
    gsize blen = 0;
    const guint8 *b;

    network_message(NULL, rp_deliver, sizeof(rp_deliver));
    g_assert_true(ims_sms_ack(sms, last_token, FALSE, NULL));
    head = sent_head(1);
    g_assert_true(g_str_has_prefix(head,
                  "MESSAGE sip:+31654000000@ims.example.org SIP/2.0\r\n"));
    g_assert_nonnull(strstr(head, "\r\nIn-Reply-To: sc1@net\r\n"));
    body = sent_body(1);
    b = g_bytes_get_data(body, &blen);
    g_assert_cmpmem(b, blen, rp_err, sizeof(rp_err));
    teardown(sms);
}

/* an SMS-STATUS-REPORT goes to the report handler */
static void test_sms_status_report(void)
{
    ImsSms *sms = setup();
    static const guint8 rp[] = { 0x01, 0x05, 0x07, 0x91, 0x13, 0x56, 0x04, 0x00, 0x00, 0xf0,
                                 0x00, 0x03, 0x06, 0x2a, 0x00 };

    network_message("<tel:+31654000000>", rp, sizeof(rp));
    g_assert_cmpstr(events->str, ==, "report:1:07911356040000f0062a00 ");
    g_assert_true(ims_sms_ack(sms, last_token, TRUE, NULL));
    teardown(sms);
}

/* what is not ours goes on; a bad body is refused */
static void test_sms_other_traffic(void)
{
    ImsSms *sms = setup();
    static const guint8 junk[] = { 0x01 };
    g_autofree char *r1 = NULL, *r2 = NULL;

    feed_len("INVITE sip:me@10.0.0.2:5060 SIP/2.0\r\n"
             "Via: SIP/2.0/TCP 10.0.0.1:5060;branch=z9hG4bKi\r\n"
             "From: <sip:a@b>;tag=a\r\nTo: <sip:me@b>\r\nCall-ID: i@n\r\nCSeq: 1 INVITE\r\n",
             NULL, 0);
    feed_len("SIP/2.0 200 OK\r\n"
             "Via: SIP/2.0/TCP 10.0.0.2:5060;branch=z9hG4bKx\r\n"
             "From: <sip:me@b>;tag=a\r\nTo: <sip:a@b>;tag=b\r\nCall-ID: x@n\r\nCSeq: 2 BYE\r\n",
             NULL, 0);
    g_assert_cmpstr(events->str, ==, "next:INVITE next:response ");
    g_assert_cmpuint(sent->len, ==, 0);
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "sms: RP message: too short");
    network_message(NULL, junk, sizeof(junk));
    g_test_assert_expected_messages();
    r1 = sent_head(0);
    g_assert_true(g_str_has_prefix(r1, "SIP/2.0 400 "));
    feed_len("MESSAGE sip:me@10.0.0.2:5060 SIP/2.0\r\n"
             "Via: SIP/2.0/TCP 10.0.0.1:5060;branch=z9hG4bKt\r\n"
             "From: <sip:a@b>;tag=a\r\nTo: <sip:me@b>\r\nCall-ID: t@n\r\nCSeq: 1 MESSAGE\r\n"
             "Content-Type: text/plain\r\n", (const guint8 *)"hi", 2);
    r2 = sent_head(1);
    g_assert_true(g_str_has_prefix(r2, "SIP/2.0 415 "));
    g_assert_cmpstr(events->str, ==, "next:INVITE next:response ");
    teardown(sms);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    parser_init();
    g_test_add_func("/rp/address", test_rp_address);
    g_test_add_func("/rp/sc-number", test_rp_sc_number);
    g_test_add_func("/rp/data-ms", test_rp_data_ms);
    g_test_add_func("/rp/ack-error-ms", test_rp_ack_error_ms);
    g_test_add_func("/rp/parse-data-n", test_rp_parse_data_n);
    g_test_add_func("/rp/parse-ack-error-n", test_rp_parse_ack_error_n);
    g_test_add_func("/sms/send", test_sms_send);
    g_test_add_func("/sms/send-fails", test_sms_send_fails);
    g_test_add_func("/sms/send-refused-here", test_sms_send_refused_here);
    g_test_add_func("/sms/send-timeout", test_sms_send_timeout);
    g_test_add_func("/sms/send-psi", test_sms_send_psi);
    g_test_add_func("/sms/send-csca", test_sms_send_csca);
    g_test_add_func("/sms/receive", test_sms_receive);
    g_test_add_func("/sms/receive-refused", test_sms_receive_refused);
    g_test_add_func("/sms/status-report", test_sms_status_report);
    g_test_add_func("/sms/other-traffic", test_sms_other_traffic);
    return g_test_run();
}
