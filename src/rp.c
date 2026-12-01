/*
 * The SMS relay layer (TS 24.011 7.3, 8.2) that SMS over IP carries in its
 * SIP MESSAGEs (TS 24.341 7.3): RP-DATA, RP-ACK and RP-ERROR, both ways
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <stdlib.h>
#include <string.h>

#define RP_UD_IEI 0x41                 /* RP-User Data in RP-ACK / RP-ERROR */
#define ADDR_MAX_DIGITS 20             /* 8.2.5.1: up to 11 octets */

/* The SC address as oFono's MessageManager gives it: "+316...", digits, or,
 * from RILs that hand up the AT form, +CSCA's "<number>",<type> (TS 27.005
 * 3.3.1; type 145 is international). Returns "+digits" or the digits as given. */
char *ims_rp_sc_number(const char *raw)
{
    const char *p, *q;
    char *num, *end = NULL;
    long type;

    if (!raw)
        return NULL;
    while (g_ascii_isspace(*raw))
        raw++;
    if (*raw != '"')
        return g_strstrip(g_strdup(raw));
    p = raw + 1;
    q = strchr(p, '"');
    if (!q)
        return NULL;
    num = g_strndup(p, (gsize)(q - p));
    for (q++; g_ascii_isspace(*q); q++)
        ;
    if (*q == ',') {
        type = strtol(q + 1, &end, 10);
        if (type == 145 && end != q + 1 && num[0] != '+') {
            char *intl = g_strconcat("+", num, NULL);

            g_free(num);
            num = intl;
        }
    }
    return num;
}

GBytes *ims_rp_address(const char *number, GError **error)
{
    GByteArray *a = g_byte_array_new();
    gboolean intl = number && number[0] == '+';
    const char *p = number ? number + intl : NULL;
    guint8 head[2] = { 0, intl ? 0x91 : 0x81 };  /* ext, TON/NPI E.164 */
    gsize n = p ? strlen(p) : 0;

    if (!n || n > ADDR_MAX_DIGITS) {
        g_byte_array_free(a, TRUE);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "no SC address, or too long");
        return NULL;
    }
    g_byte_array_append(a, head, 2);
    for (gsize i = 0; i < n; i += 2) {
        guint8 lo, hi;

        if (!g_ascii_isdigit(p[i]) || (i + 1 < n && !g_ascii_isdigit(p[i + 1]))) {
            g_byte_array_free(a, TRUE);
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "SC address is not digits");
            return NULL;
        }
        lo = (guint8)(p[i] - '0');
        hi = i + 1 < n ? (guint8)(p[i + 1] - '0') : 0x0f;
        head[0] = (guint8)(hi << 4 | lo);
        g_byte_array_append(a, head, 1);
    }
    a->data[0] = (guint8)(a->len - 1);  /* octets after the length */
    return g_byte_array_free_to_bytes(a);
}

char *ims_rp_address_str(const guint8 *addr, gsize len)
{
    GString *s;

    if (len < 2 || addr[0] != len - 1)
        return NULL;
    s = g_string_new((addr[1] & 0x70) == 0x10 ? "+" : "");
    for (gsize i = 2; i < len; i++) {
        for (int half = 0; half < 2; half++) {
            guint8 d = half ? addr[i] >> 4 : addr[i] & 0x0f;

            if (d == 0x0f && half && i == len - 1)
                break;                  /* the filler */
            if (d > 9) {
                g_string_free(s, TRUE);
                return NULL;
            }
            g_string_append_c(s, (char)('0' + d));
        }
    }
    return g_string_free(s, FALSE);
}

GBytes *ims_rp_data_ms(guint8 mr, const char *smsc, const guint8 *tpdu, gsize tpdu_len,
                       GError **error)
{
    g_autoptr(GBytes) da = ims_rp_address(smsc, error);
    GByteArray *m;
    guint8 head[3] = { IMS_RP_DATA_MS, mr, 0 };  /* RP-OA: empty from the MS */
    guint8 ud_len = (guint8)tpdu_len;

    if (!da)
        return NULL;
    if (!tpdu_len || tpdu_len > 232) { /* 8.2.5.3: RP-UD up to 233 octets */
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "TPDU length %zu",
                    tpdu_len);
        return NULL;
    }
    m = g_byte_array_new();
    g_byte_array_append(m, head, 3);
    g_byte_array_append(m, g_bytes_get_data(da, NULL), (guint)g_bytes_get_size(da));
    g_byte_array_append(m, &ud_len, 1);
    g_byte_array_append(m, tpdu, (guint)tpdu_len);
    return g_byte_array_free_to_bytes(m);
}

GBytes *ims_rp_ack_ms(guint8 mr)
{
    /* RP-UD: an SMS-DELIVER-REPORT, TP-MTI 00, no parameters (TS 23.040 9.2.2.1a) */
    static const guint8 report[] = { RP_UD_IEI, 2, 0x00, 0x00 };
    guint8 m[2 + sizeof(report)] = { IMS_RP_ACK_MS, mr };

    memcpy(m + 2, report, sizeof(report));
    return g_bytes_new(m, sizeof(m));
}

GBytes *ims_rp_error_ms(guint8 mr, guint8 cause)
{
    guint8 m[4] = { IMS_RP_ERROR_MS, mr, 1, (guint8)(cause & 0x7f) };

    return g_bytes_new(m, sizeof(m));
}

/* a length-prefixed element at *pos; NULL if it runs off the end */
static const guint8 *lv(const guint8 *data, gsize len, gsize *pos, gsize *out_len)
{
    gsize l;

    if (*pos >= len)
        return NULL;
    l = data[*pos];
    if (*pos + 1 + l > len)
        return NULL;
    *out_len = l;
    *pos += 1 + l;
    return data + *pos - l;
}

static gboolean bad(GError **error, const char *what)
{
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "RP message: %s", what);
    return FALSE;
}

gboolean ims_rp_parse(const guint8 *data, gsize len, ImsRp *out, GError **error)
{
    gsize pos = 2, l = 0;
    const guint8 *v;

    memset(out, 0, sizeof(*out));
    out->cause = -1;
    if (len < 2)
        return bad(error, "too short");
    out->type = (ImsRpType)(data[0] & 0x07);
    out->mr = data[1];
    switch (out->type) {
    case IMS_RP_DATA_MS:
    case IMS_RP_DATA_N:
        if (!(v = lv(data, len, &pos, &l)))
            return bad(error, "RP-OA");
        if (l)
            out->oa = g_bytes_new(v - 1, l + 1);
        if (!lv(data, len, &pos, &l)) {
            ims_rp_clear(out);
            return bad(error, "RP-DA");
        }
        if (!(v = lv(data, len, &pos, &l)) || !l) {
            ims_rp_clear(out);
            return bad(error, "RP-UD");
        }
        out->ud = g_bytes_new(v, l);
        return TRUE;
    case IMS_RP_ERROR_MS:
    case IMS_RP_ERROR_N:
        if (!(v = lv(data, len, &pos, &l)) || !l)
            return bad(error, "RP-Cause");
        out->cause = v[0] & 0x7f;
        G_GNUC_FALLTHROUGH;             /* an RP-UD may follow */
    case IMS_RP_ACK_MS:
    case IMS_RP_ACK_N:
        if (pos + 1 < len && data[pos] == RP_UD_IEI) {
            pos++;
            if ((v = lv(data, len, &pos, &l)) && l)
                out->ud = g_bytes_new(v, l);
        }
        return TRUE;
    case IMS_RP_SMMA:
        return TRUE;
    }
    return bad(error, "unknown type");
}

void ims_rp_clear(ImsRp *rp)
{
    g_clear_pointer(&rp->oa, g_bytes_unref);
    g_clear_pointer(&rp->ud, g_bytes_unref);
}
