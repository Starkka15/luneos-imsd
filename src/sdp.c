/*
 * SDP for IMS voice (TS 26.114): AMR-WB and AMR with telephone-event for
 * DTMF
 *
 * We offer the octet-aligned payload format, the one GStreamer's
 * rtpamrpay/rtpamrdepay handle, and prefer it in an offer. A
 * bandwidth-efficient-only offer is accepted too: media.c converts it at
 * the UDP boundary (amr.c).
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <stdlib.h>
#include <string.h>

#define PT_AMRWB 97
#define PT_AMR 98
#define PT_DTMF_WB 100
#define PT_DTMF_NB 101

void ims_sdp_media_clear(ImsSdpMedia *m)
{
    g_free(m->addr);
    g_free(m->codec);
    g_free(m->fmtp);
    memset(m, 0, sizeof(*m));
}

/* our address: IPv4, or IPv6 on an IPv6-only IMS PDN (RFC 4566 5.2, 5.7) */
static void sdp_head(GString *s, const char *vip, guint64 id, guint ver)
{
    const char *type = ims_addr_family(vip) == AF_INET6 ? "IP6" : "IP4";

    g_string_append_printf(s, "v=0\r\no=- %" G_GUINT64_FORMAT " %u IN %s %s\r\n"
                              "s=-\r\nc=IN %s %s\r\nt=0 0\r\n",
                           id, ver, type, vip, type, vip);
}

char *ims_sdp_offer(const char *vip, guint16 port, guint64 id, guint ver)
{
    GString *s = g_string_new(NULL);

    sdp_head(s, vip, id, ver);
    g_string_append_printf(s,
        "m=audio %u RTP/AVP %d %d %d %d\r\n"
        "b=AS:41\r\n"
        "a=rtpmap:%d AMR-WB/16000/1\r\n"
        "a=fmtp:%d octet-align=1;mode-change-capability=2;max-red=0\r\n"
        "a=rtpmap:%d AMR/8000/1\r\n"
        "a=fmtp:%d octet-align=1;mode-change-capability=2;max-red=0\r\n"
        "a=rtpmap:%d telephone-event/16000\r\n"
        "a=fmtp:%d 0-15\r\n"
        "a=rtpmap:%d telephone-event/8000\r\n"
        "a=fmtp:%d 0-15\r\n"
        "a=ptime:20\r\na=maxptime:240\r\na=sendrecv\r\n",
        port, PT_AMRWB, PT_AMR, PT_DTMF_WB, PT_DTMF_NB,
        PT_AMRWB, PT_AMRWB, PT_AMR, PT_AMR, PT_DTMF_WB, PT_DTMF_WB,
        PT_DTMF_NB, PT_DTMF_NB);
    return g_string_free(s, FALSE);
}

static const char *direction(gboolean send, gboolean recv)
{
    return send ? (recv ? "sendrecv" : "sendonly") : (recv ? "recvonly" : "inactive");
}

/* the one codec agreed on, in the direction given */
static char *sdp_one(const char *vip, guint16 port, const ImsSdpMedia *m,
                     guint64 id, guint ver, gboolean send, gboolean recv)
{
    GString *s = g_string_new(NULL);

    sdp_head(s, vip, id, ver);
    if (m->dtmf_pt >= 0)
        g_string_append_printf(s, "m=audio %u RTP/AVP %d %d\r\n", port, m->pt,
                               m->dtmf_pt);
    else
        g_string_append_printf(s, "m=audio %u RTP/AVP %d\r\n", port, m->pt);
    g_string_append_printf(s, "a=rtpmap:%d %s/%u/1\r\n", m->pt, m->codec, m->clock);
    /* the remote's parameters, which carry its octet-align (absent: 0) */
    if (m->fmtp)
        g_string_append_printf(s, "a=fmtp:%d %s\r\n", m->pt, m->fmtp);
    else if (m->octet_align)
        g_string_append_printf(s, "a=fmtp:%d octet-align=1\r\n", m->pt);
    if (m->dtmf_pt >= 0)
        g_string_append_printf(s, "a=rtpmap:%d telephone-event/%u\r\na=fmtp:%d 0-15\r\n",
                               m->dtmf_pt, m->clock, m->dtmf_pt);
    g_string_append_printf(s, "a=ptime:20\r\na=maxptime:240\r\na=%s\r\n",
                           direction(send, recv));
    return g_string_free(s, FALSE);
}

/* An answer goes the way the offer allows (RFC 3264 6.1): sendonly is
 * answered recvonly, inactive inactive. hold: we hold the call ourselves,
 * so we take nothing in whatever the offer says. */
char *ims_sdp_answer(const char *vip, guint16 port, const ImsSdpMedia *m,
                     guint64 id, guint ver, gboolean hold)
{
    return sdp_one(vip, port, m, id, ver, m->send, m->recv && !hold);
}

/* A new offer in a dialog (RFC 3264 8.4, TS 24.610 4.5.2.1): the codec in
 * use, sendonly to hold or sendrecv to resume, and never sending to a
 * remote that holds us itself (inactive / recvonly then). */
char *ims_sdp_reoffer(const char *vip, guint16 port, const ImsSdpMedia *m,
                      guint64 id, guint ver, gboolean hold, gboolean remote_hold)
{
    return sdp_one(vip, port, m, id, ver, !remote_hold, !hold);
}

typedef struct {
    int pt;
    char *name;
    guint clock;
    char *fmtp;
} Fmt;

static void fmt_free(gpointer p)
{
    Fmt *f = p;

    g_free(f->name);
    g_free(f->fmtp);
    g_free(f);
}

static Fmt *fmt_get(GPtrArray *fmts, int pt)
{
    for (guint i = 0; i < fmts->len; i++) {
        Fmt *f = g_ptr_array_index(fmts, i);

        if (f->pt == pt)
            return f;
    }
    return NULL;
}

/* octet-align=1 among the fmtp parameters (absent means 0) */
static gboolean octet_aligned(const char *fmtp)
{
    g_auto(GStrv) params = NULL;

    if (!fmtp)
        return FALSE;
    params = g_strsplit(fmtp, ";", -1);
    for (char **p = params; *p; p++) {
        char *kv = g_strstrip(*p);

        if (!g_ascii_strncasecmp(kv, "octet-align", 11)) {
            const char *eq = strchr(kv, '=');

            return eq && atoi(eq + 1) == 1;
        }
    }
    return FALSE;
}

static gboolean parse_pt(const char *s, int *pt)
{
    char *end = NULL;
    long v = strtol(s, &end, 10);

    if (end == s || v < 0 || v > 127)
        return FALSE;
    *pt = (int)v;
    return TRUE;
}

gboolean ims_sdp_parse(const char *sdp, ImsSdpMedia *out, GError **error)
{
    g_auto(GStrv) lines = g_strsplit(sdp, "\n", -1);
    g_autoptr(GPtrArray) fmts = g_ptr_array_new_with_free_func(fmt_free);
    g_autofree char *session_c = NULL, *media_c = NULL;
    g_autoptr(GArray) order = g_array_new(FALSE, FALSE, sizeof(int));
    gboolean in_audio = FALSE, seen_audio = FALSE, seen_media = FALSE;
    long port = -1;
    /* RFC 4566 6: a session-level direction is the default for a media
     * section without its own (the A3's peer held calls that way) */
    const char *session_dir = NULL, *media_dir = NULL, *dir;

    memset(out, 0, sizeof(*out));
    out->dtmf_pt = -1;
    for (char **l = lines; *l; l++) {
        char *line = g_strchomp(*l);

        if (strlen(line) < 2 || line[1] != '=')
            continue;
        if (line[0] == 'm') {
            in_audio = FALSE;
            seen_media = TRUE;
            if (!seen_audio && g_str_has_prefix(line, "m=audio ")) {
                g_auto(GStrv) f = g_strsplit(line + 8, " ", -1);
                int n = (int)g_strv_length(f);

                seen_audio = in_audio = TRUE;
                port = n > 0 ? strtol(f[0], NULL, 10) : -1;
                for (int i = 2; i < n; i++) {
                    int pt;

                    if (parse_pt(f[i], &pt))
                        g_array_append_val(order, pt);
                }
            }
            continue;
        }
        if (line[0] == 'c') {
            /* c=IN IP4 <addr>, c=IN IP6 <addr>: the type the address is */
            g_auto(GStrv) f = g_strsplit(line + 2, " ", -1);
            int fam = g_strv_length(f) >= 3 && !g_strcmp0(f[0], "IN") ?
                      ims_addr_family(f[2]) : 0;

            if ((fam == AF_INET && !g_strcmp0(f[1], "IP4")) ||
                (fam == AF_INET6 && !g_strcmp0(f[1], "IP6"))) {
                if (in_audio) {
                    g_free(media_c);
                    media_c = g_strdup(f[2]);
                } else if (!seen_audio) {
                    g_free(session_c);
                    session_c = g_strdup(f[2]);
                }
            }
            continue;
        }
        if (line[0] != 'a' || (!in_audio && seen_audio))
            continue;
        if (!strcmp(line, "a=sendonly") || !strcmp(line, "a=recvonly") ||
            !strcmp(line, "a=inactive") || !strcmp(line, "a=sendrecv")) {
            if (in_audio)
                media_dir = line + 2;
            else if (!seen_media)
                session_dir = line + 2;
        }
        if (in_audio && g_str_has_prefix(line, "a=rtpmap:")) {
            int pt;
            char *sp = strchr(line, ' ');

            if (sp && parse_pt(line + 9, &pt)) {
                g_auto(GStrv) enc = g_strsplit(sp + 1, "/", 3);
                Fmt *f = fmt_get(fmts, pt);

                if (!f) {
                    f = g_new0(Fmt, 1);
                    f->pt = pt;
                    g_ptr_array_add(fmts, f);
                }
                g_free(f->name);
                f->name = g_strdup(enc[0]);
                f->clock = enc[0] && enc[1] ? (guint)strtoul(enc[1], NULL, 10) : 0;
            }
        } else if (in_audio && g_str_has_prefix(line, "a=fmtp:")) {
            int pt;
            char *sp = strchr(line, ' ');

            if (sp && parse_pt(line + 7, &pt)) {
                Fmt *f = fmt_get(fmts, pt);

                if (!f) {
                    f = g_new0(Fmt, 1);
                    f->pt = pt;
                    g_ptr_array_add(fmts, f);
                }
                g_free(f->fmtp);
                f->fmtp = g_strdup(g_strstrip(sp + 1));
            }
        }
    }
    if (!seen_audio || port <= 0 || port > 65535) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "no audio stream");
        return FALSE;
    }
    /* the first AMR-WB or AMR in the remote's order of preference, an
     * octet-aligned one if there is any: that needs no conversion */
    for (int pass = 0; pass < 2 && !out->codec; pass++) {
        for (guint i = 0; i < order->len && !out->codec; i++) {
            Fmt *f = fmt_get(fmts, g_array_index(order, int, i));
            gboolean oa;

            if (!f || !f->name)
                continue;
            if (!(!g_ascii_strcasecmp(f->name, "AMR-WB") && f->clock == 16000) &&
                !(!g_ascii_strcasecmp(f->name, "AMR") && f->clock == 8000))
                continue;
            oa = octet_aligned(f->fmtp);
            if (oa != (pass == 0))
                continue;
            out->pt = f->pt;
            out->codec = g_ascii_strup(f->name, -1);
            out->clock = f->clock;
            out->octet_align = oa;
            out->fmtp = g_strdup(f->fmtp);
        }
    }
    if (!out->codec) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                    "no AMR-WB or AMR offered");
        return FALSE;
    }
    /* telephone-event at the codec's clock rate */
    for (guint i = 0; i < order->len; i++) {
        Fmt *f = fmt_get(fmts, g_array_index(order, int, i));

        if (f && f->name && !g_ascii_strcasecmp(f->name, "telephone-event") &&
            f->clock == out->clock) {
            out->dtmf_pt = f->pt;
            break;
        }
    }
    out->addr = g_strdup(media_c ? media_c : session_c);
    if (!out->addr) {
        ims_sdp_media_clear(out);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "no connection address");
        return FALSE;
    }
    out->port = (guint16)port;
    dir = media_dir ? media_dir : session_dir ? session_dir : "sendrecv";
    /* from our side: the remote's recvonly is our send, its sendonly our receive */
    out->send = strcmp(dir, "sendonly") && strcmp(dir, "inactive");
    out->recv = strcmp(dir, "recvonly") && strcmp(dir, "inactive");
    return TRUE;
}
