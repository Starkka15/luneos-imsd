/*
 * SMS over IP: the relay layer (rp.c)
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <string.h>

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

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/rp/address", test_rp_address);
    g_test_add_func("/rp/data-ms", test_rp_data_ms);
    g_test_add_func("/rp/ack-error-ms", test_rp_ack_error_ms);
    g_test_add_func("/rp/parse-data-n", test_rp_parse_data_n);
    g_test_add_func("/rp/parse-ack-error-n", test_rp_parse_ack_error_n);
    return g_test_run();
}
