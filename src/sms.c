/*
 * SMS over IP (TS 24.341): short messages in SIP MESSAGE requests
 *
 * Sending: an SMS-SUBMIT goes out as RP-DATA in a MESSAGE to the service
 * centre (5.3.1.2). The network answers the MESSAGE (202) and later sends
 * a MESSAGE of its own with RP-ACK or RP-ERROR for it, matched on the
 * RP-Message Reference. The TP-Message Reference of the SMS-SUBMIT is
 * ours to choose; it is what a status report names later.
 *
 * Receiving: a MESSAGE with RP-DATA carries an SMS-DELIVER or an
 * SMS-STATUS-REPORT (5.3.2). It is answered 200 at once, handed up with a
 * token, and the RP-ACK (or RP-ERROR) for it goes back in a MESSAGE of
 * our own once the token is acknowledged, to the identity the network
 * asserted for the sender (5.3.2.4).
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <osipparser2/osip_message.h>
#include <osipparser2/osip_parser.h>
#include <string.h>

#define SMS_CONTENT_TYPE "application/vnd.3gpp.sms"
#define RP_ACK_TIMEOUT_MS 40000      /* TR1M, TS 24.011 10: 35 to 45 s */
#define RP_CAUSE_PROTOCOL_ERROR 111   /* unspecified, TS 24.011 8.2.5.4 */
#define RP_CAUSE_MEMORY_EXCEEDED 22
#define TP_MTI_MASK 0x03
#define TP_MTI_SUBMIT 0x01
#define TP_MTI_STATUS_REPORT 0x02     /* from the SC */

typedef struct {
    ImsSms *sms;
    guint8 rp_mr;
    guint8 tp_mr;
    char *call_id;                    /* of our MESSAGE */
    guint timeout;
    ImsSmsSentFunc done;
    gpointer user_data;
} Outgoing;

typedef struct {
    guint token;
    guint8 rp_mr;
    char *sc_uri;                     /* where the RP-ACK goes */
    char *call_id;                    /* of its MESSAGE: our answer's In-Reply-To */
} Incoming;

struct _ImsSms {
    ImsReg *reg;
    ImsRegSipFunc next;               /* the handler before us (calls) */
    gpointer next_data;
    ImsSmsPduFunc incoming;
    ImsSmsPduFunc report;
    gpointer data;
    char *psi;                        /* the SC's PSI, if configured */
    guint timeout_ms;
    guint8 rp_mr;
    guint8 tp_mr;
    guint last_token;
    GList *out;                       /* Outgoing */
    GList *in;                        /* Incoming, waiting for their ack */
};

static char *hdr(osip_message_t *msg, const char *name)
{
    osip_header_t *h = NULL;

    if (osip_message_header_get_byname(msg, name, 0, &h) < 0 || !h || !h->hvalue)
        return NULL;
    return g_strdup(h->hvalue);
}

static char *call_id_of(osip_message_t *msg)
{
    char *s = NULL, *r;

    if (!msg->call_id || osip_call_id_to_str(msg->call_id, &s) != 0)
        return NULL;
    r = g_strdup(s);
    osip_free(s);
    return r;
}

static gboolean is_sms(osip_message_t *msg)
{
    osip_content_type_t *ct = msg->content_type;

    return ct && ct->type && ct->subtype && !g_ascii_strcasecmp(ct->type, "application") &&
           !g_ascii_strcasecmp(ct->subtype, "vnd.3gpp.sms");
}

/* the URI inside a name-addr: "<sip:x>;tag=y" or "Name <tel:+1>" or a bare one */
static char *uri_of(const char *na)
{
    const char *lt, *gt;

    if (!na)
        return NULL;
    lt = strchr(na, '<');
    gt = lt ? strchr(lt, '>') : NULL;
    if (lt && gt)
        return g_strndup(lt + 1, (gsize)(gt - lt - 1));
    return g_strstrip(g_strdup(na));
}

/* ------------------------------------------------------------ sending */

static char *build_message(ImsSms *sms, const char *ruri, const char *call_id,
                           const char *in_reply_to, GBytes *body, gsize *len)
{
    ImsReg *reg = sms->reg;
    g_autofree char *branch = ims_random_token(8), *tag = ims_random_token(6);
    g_autofree char *route = ims_reg_route(reg), *sec = ims_reg_sec_agree_headers(reg);
    gsize blen = 0;
    const guint8 *b = g_bytes_get_data(body, &blen);
    GString *m = g_string_new(NULL);
    g_autofree char *host = ims_sip_host(ims_reg_vip(reg));

    g_string_append_printf(m, "MESSAGE %s SIP/2.0\r\n", ruri);
    g_string_append_printf(m, "Via: SIP/2.0/TCP %s:%u;branch=z9hG4bK%s;rport\r\n",
                           host, ims_reg_port_us(reg), branch);
    g_string_append(m, "Max-Forwards: 70\r\n");
    if (route)
        g_string_append_printf(m, "Route: %s\r\n", route);
    g_string_append_printf(m, "From: <%s>;tag=%s\r\nTo: <%s>\r\nCall-ID: %s\r\n"
                              "CSeq: 1 MESSAGE\r\n",
                           ims_reg_public_uri(reg), tag, ruri, call_id);
    g_string_append_printf(m, "P-Preferred-Identity: <%s>\r\n", ims_reg_public_uri(reg));
    {
        g_autofree char *pani = ims_reg_pani(reg);

        g_string_append_printf(m, "P-Access-Network-Info: %s\r\n", pani);
    }
    /* TS 24.341 5.3.2.5: an RP-ACK/RP-ERROR names the MESSAGE it answers;
     * without it the SC takes it as a new transfer (RP-Cause 98) */
    if (in_reply_to)
        g_string_append_printf(m, "In-Reply-To: %s\r\n", in_reply_to);
    g_string_append(m, "Request-Disposition: no-fork\r\n");
    g_string_append(m, sec);
    g_string_append(m, "User-Agent: luneos-imsd/" IMSD_VERSION "\r\n");
    g_string_append_printf(m, "Content-Type: " SMS_CONTENT_TYPE "\r\n"
                              "Content-Length: %zu\r\n\r\n", blen);
    g_string_append_len(m, (const char *)b, (gssize)blen);
    *len = m->len;
    return g_string_free(m, FALSE);
}

static gboolean send_message(ImsSms *sms, const char *ruri, const char *in_reply_to,
                             GBytes *body, char **call_id_out, GError **error)
{
    g_autofree char *cid = ims_random_token(12);
    g_autofree char *call_id = g_strdup_printf("%s@%s", cid, ims_reg_vip(sms->reg));
    gsize len = 0;
    g_autofree char *msg = build_message(sms, ruri, call_id, in_reply_to, body, &len);

    if (!ims_reg_send_len(sms->reg, msg, len, error))
        return FALSE;
    if (call_id_out)
        *call_id_out = g_steal_pointer(&call_id);
    return TRUE;
}

static void out_free(Outgoing *o)
{
    if (o->timeout)
        g_source_remove(o->timeout);
    g_free(o->call_id);
    g_free(o);
}

static void out_finish(Outgoing *o, ImsSmsResult result, int cause)
{
    ImsSms *sms = o->sms;

    sms->out = g_list_remove(sms->out, o);
    g_message("sms: RP-MR %u %s (%d)", o->rp_mr,
              result == IMS_SMS_SENT ? "delivered to the SC" : "failed", result);
    if (cause >= 0)
        g_message("sms: RP-Cause %d", cause);
    if (o->done)
        o->done(sms, result, o->tp_mr, o->user_data);
    out_free(o);
}

static gboolean out_timeout(gpointer data)
{
    Outgoing *o = data;

    o->timeout = 0;
    out_finish(o, IMS_SMS_TIMEOUT, -1);
    return G_SOURCE_REMOVE;
}

/* the SC's URI: its PSI if we have one, else its number as a SIP URI
 * (the tel URI's SIP form, RFC 3261 19.1.6) */
static char *sc_uri(ImsSms *sms, const char *smsc)
{
    if (sms->psi)
        return g_strdup(sms->psi);
    return g_strdup_printf("sip:%s@%s;user=phone", smsc, ims_reg_domain(sms->reg));
}

gboolean ims_sms_send(ImsSms *sms, const char *smsc, const guint8 *tpdu, gsize len,
                    ImsSmsSentFunc done, gpointer user_data, GError **error)
{
    g_autofree guint8 *submit = NULL;
    g_autofree char *ruri = NULL;
    g_autofree char *sc = ims_rp_sc_number(smsc);
    g_autoptr(GBytes) rp = NULL;
    Outgoing *o;

    if (ims_reg_state(sms->reg) != IMS_REG_REGISTERED) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED, "IMS is not registered");
        return FALSE;
    }
    if (len < 2 || (tpdu[0] & TP_MTI_MASK) != TP_MTI_SUBMIT) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "not an SMS-SUBMIT");
        return FALSE;
    }
    /* TP-MR, TS 23.040 9.2.3.6: ours, one more for each message */
    submit = g_memdup2(tpdu, len);
    submit[1] = sms->tp_mr++;
    rp = ims_rp_data_ms(sms->rp_mr, sc, submit, len, error);
    if (!rp)
        return FALSE;
    ruri = sc_uri(sms, sc);
    o = g_new0(Outgoing, 1);
    o->sms = sms;
    o->rp_mr = sms->rp_mr;
    o->tp_mr = submit[1];
    o->done = done;
    o->user_data = user_data;
    if (!send_message(sms, ruri, NULL, rp, &o->call_id, error)) {
        out_free(o);
        return FALSE;
    }
    sms->rp_mr++;
    o->timeout = g_timeout_add(sms->timeout_ms, out_timeout, o);
    sms->out = g_list_append(sms->out, o);
    g_message("sms: sending, RP-MR %u TP-MR %u", o->rp_mr, o->tp_mr);
    return TRUE;
}

static Outgoing *out_by_call_id(ImsSms *sms, const char *call_id)
{
    for (GList *l = sms->out; l; l = l->next) {
        Outgoing *o = l->data;

        if (!g_strcmp0(o->call_id, call_id))
            return o;
    }
    return NULL;
}

static Outgoing *out_by_mr(ImsSms *sms, guint8 mr)
{
    for (GList *l = sms->out; l; l = l->next) {
        Outgoing *o = l->data;

        if (o->rp_mr == mr)
            return o;
    }
    return NULL;
}

/* ---------------------------------------------------------- receiving */

static void respond(ImsSms *sms, osip_message_t *req, int code, ImsTpKind kind,
                    const char *peer, guint16 pport, guint16 lport)
{
    GString *m = g_string_new(NULL);
    char *s = NULL;
    GError *e = NULL;

    g_string_append_printf(m, "SIP/2.0 %d %s\r\n", code, osip_message_get_reason(code));
    for (int i = 0; ; i++) {
        osip_via_t *v = NULL;

        if (osip_message_get_via(req, i, &v) != 0 || !v)
            break;
        if (osip_via_to_str(v, &s) == 0) {
            g_string_append_printf(m, "Via: %s\r\n", s);
            osip_free(s);
        }
    }
    if (req->from && osip_from_to_str(req->from, &s) == 0) {
        g_string_append_printf(m, "From: %s\r\n", s);
        osip_free(s);
    }
    if (req->to && osip_to_to_str(req->to, &s) == 0) {
        osip_generic_param_t *tag = NULL;

        if (osip_to_get_tag(req->to, &tag) != 0) {
            g_autofree char *t = ims_random_token(6);

            g_string_append_printf(m, "To: %s;tag=%s\r\n", s, t);
        } else {
            g_string_append_printf(m, "To: %s\r\n", s);
        }
        osip_free(s);
    }
    if (req->call_id && osip_call_id_to_str(req->call_id, &s) == 0) {
        g_string_append_printf(m, "Call-ID: %s\r\n", s);
        osip_free(s);
    }
    if (req->cseq)
        g_string_append_printf(m, "CSeq: %s %s\r\n", req->cseq->number, req->cseq->method);
    g_string_append(m, "User-Agent: luneos-imsd/" IMSD_VERSION "\r\nContent-Length: 0\r\n\r\n");
    if (!ims_reg_reply(sms->reg, kind, peer, pport, lport, m->str, &e)) {
        g_warning("sms: responding %d: %s", code, e->message);
        g_error_free(e);
    }
    g_string_free(m, TRUE);
}

static void got_rp_data(ImsSms *sms, osip_message_t *msg, ImsRp *rp)
{
    gsize tl = 0, ol = 0;
    const guint8 *tpdu = g_bytes_get_data(rp->ud, &tl);
    const guint8 *oa = rp->oa ? g_bytes_get_data(rp->oa, &ol) : NULL;
    gboolean report = (tpdu[0] & TP_MTI_MASK) == TP_MTI_STATUS_REPORT;
    ImsSmsPduFunc cb = report ? sms->report : sms->incoming;
    g_autofree guint8 *pdu = g_malloc(1 + ol + tl);
    g_autofree char *pai = hdr(msg, "P-Asserted-Identity");
    Incoming *in = g_new0(Incoming, 1);
    char *from = NULL;

    /* the SC address as oFono's PDU starts, or none */
    if (oa)
        memcpy(pdu, oa, ol);
    else
        pdu[0] = 0, ol = 1;
    memcpy(pdu + ol, tpdu, tl);
    if (!pai && msg->from && osip_from_to_str(msg->from, &from) == 0) {
        pai = g_strdup(from);
        osip_free(from);
    }
    if (!++sms->last_token)
        sms->last_token = 1;
    in->token = sms->last_token;
    in->rp_mr = rp->mr;
    in->sc_uri = uri_of(pai);
    in->call_id = call_id_of(msg);
    sms->in = g_list_append(sms->in, in);
    g_message("sms: %s in, RP-MR %u, token %u", report ? "status report" : "message",
              rp->mr, in->token);
    if (cb)
        cb(sms, in->token, pdu, ol + tl, sms->data);
}

static void got_message(ImsSms *sms, osip_message_t *msg, ImsTpKind kind,
                        const char *peer, guint16 pport, guint16 lport)
{
    osip_body_t *b = NULL;
    ImsRp rp;
    GError *e = NULL;

    if (!is_sms(msg) || osip_message_get_body(msg, 0, &b) != 0 || !b || !b->body) {
        respond(sms, msg, 415, kind, peer, pport, lport);
        return;
    }
    if (!ims_rp_parse((const guint8 *)b->body, b->length, &rp, &e)) {
        g_warning("sms: %s", e->message);
        g_error_free(e);
        respond(sms, msg, 400, kind, peer, pport, lport);
        return;
    }
    respond(sms, msg, 200, kind, peer, pport, lport);
    switch (rp.type) {
    case IMS_RP_DATA_N:
        got_rp_data(sms, msg, &rp);
        break;
    case IMS_RP_ACK_N:
    case IMS_RP_ERROR_N: {
        Outgoing *o = out_by_mr(sms, rp.mr);

        if (o)
            out_finish(o, rp.type == IMS_RP_ACK_N ? IMS_SMS_SENT : IMS_SMS_RP_ERROR,
                       rp.cause);
        else
            g_message("sms: RP-%s for RP-MR %u, not ours",
                      rp.type == IMS_RP_ACK_N ? "ACK" : "ERROR", rp.mr);
        break;
    }
    default:
        g_message("sms: RP message type %d ignored", rp.type);
        break;
    }
    ims_rp_clear(&rp);
}

static void got_response(ImsSms *sms, Outgoing *o, osip_message_t *msg)
{
    int code = msg->status_code;

    (void)sms;
    if (code < 200)
        return;
    if (code < 300) {
        /* accepted: now the RP-ACK */
        return;
    }
    g_message("sms: MESSAGE refused, %d", code);
    out_finish(o, IMS_SMS_SIP_REFUSED, -1);
}

static void sms_sip(ImsReg *reg, void *m, ImsTpKind kind, const char *peer,
                    guint16 pport, guint16 lport, gpointer data)
{
    ImsSms *sms = data;
    osip_message_t *msg = m;

    if (MSG_IS_RESPONSE(msg) && msg->cseq && !g_strcmp0(msg->cseq->method, "MESSAGE")) {
        g_autofree char *cid = call_id_of(msg);
        Outgoing *o = out_by_call_id(sms, cid);

        /* else the answer to an RP-ACK of ours: nothing to do */
        if (o)
            got_response(sms, o, msg);
        else if (msg->status_code >= 300)
            g_message("sms: our RP-ACK was refused, %d", msg->status_code);
        return;
    }
    if (MSG_IS_REQUEST(msg) && !g_strcmp0(msg->sip_method, "MESSAGE")) {
        got_message(sms, msg, kind, peer, pport, lport);
        return;
    }
    if (sms->next)
        sms->next(reg, m, kind, peer, pport, lport, sms->next_data);
}

gboolean ims_sms_ack(ImsSms *sms, guint token, gboolean ok, GError **error)
{
    Incoming *in = NULL;
    g_autoptr(GBytes) rp = NULL;
    gboolean sent;

    for (GList *l = sms->in; l && !in; l = l->next)
        if (((Incoming *)l->data)->token == token)
            in = l->data;
    if (!in) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no message %u", token);
        return FALSE;
    }
    sms->in = g_list_remove(sms->in, in);
    rp = ok ? ims_rp_ack_ms(in->rp_mr) : ims_rp_error_ms(in->rp_mr, RP_CAUSE_MEMORY_EXCEEDED);
    sent = in->sc_uri && send_message(sms, in->sc_uri, in->call_id, rp, NULL, error);
    if (!in->sc_uri)
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "no SC to answer");
    g_free(in->sc_uri);
    g_free(in->call_id);
    g_free(in);
    return sent;
}

/* --------------------------------------------------------------- life */

ImsSms *ims_sms_new(ImsReg *reg, ImsSmsPduFunc incoming, ImsSmsPduFunc report,
                    gpointer data)
{
    ImsSms *sms = g_new0(ImsSms, 1);

    sms->reg = reg;
    sms->incoming = incoming;
    sms->report = report;
    sms->data = data;
    sms->rp_mr = (guint8)g_random_int();
    sms->tp_mr = (guint8)g_random_int();
    sms->timeout_ms = RP_ACK_TIMEOUT_MS;
    sms->next = ims_reg_sip_handler(reg, &sms->next_data);
    ims_reg_set_sip_handler(reg, sms_sip, sms);
    ims_reg_set_sms(reg, TRUE);
    return sms;
}

void ims_sms_set_timeout(ImsSms *sms, guint ms)
{
    sms->timeout_ms = ms;
}

void ims_sms_set_psi(ImsSms *sms, const char *psi)
{
    g_free(sms->psi);
    sms->psi = psi && *psi ? g_strdup(psi) : NULL;
}

/* what is in flight fails; unanswered incoming messages go unanswered,
 * the SC sends them again */
void ims_sms_drop_all(ImsSms *sms)
{
    while (sms->out)
        out_finish(sms->out->data, IMS_SMS_DROPPED, -1);
    while (sms->in) {
        Incoming *in = sms->in->data;

        sms->in = g_list_delete_link(sms->in, sms->in);
        g_free(in->sc_uri);
        g_free(in->call_id);
        g_free(in);
    }
}

void ims_sms_free(ImsSms *sms)
{
    if (!sms)
        return;
    ims_reg_set_sip_handler(sms->reg, sms->next, sms->next_data);
    ims_reg_set_sms(sms->reg, FALSE);
    while (sms->out) {
        Outgoing *o = sms->out->data;

        sms->out = g_list_delete_link(sms->out, sms->out);
        out_free(o);
    }
    ims_sms_drop_all(sms);
    g_free(sms->psi);
    g_free(sms);
}
