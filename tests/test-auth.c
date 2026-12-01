/*
 * Tests for the pure helpers: digest, challenge, sec-agree, ims.env, framing
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <string.h>

static void test_digest_rfc2617(void)
{
    /* RFC 2617 section 3.5 */
    const char *pw = "Circle Of Life";
    g_autofree char *r = ims_digest_response("Mufasa", "testrealm@host.com",
                                             (const guint8 *)pw, strlen(pw),
                                             "GET", "/dir/index.html",
                                             "dcd98b7102dd2f0e8b11d0f600bfb0c093",
                                             "00000001", "0a4f113b", TRUE);

    g_assert_cmpstr(r, ==, "6629fae49393a05397450978507c4ef1");
}

static void test_digest_binary_password(void)
{
    /* RES is an octet string and may contain NUL and high bytes: the hash
     * must cover all of it, not stop at the first NUL */
    const guint8 a[4] = { 0x00, 0xff, 0x10, 0x00 };
    const guint8 b[4] = { 0x00, 0xff, 0x10, 0x01 };
    g_autofree char *ra = ims_digest_response("u", "r", a, 4, "REGISTER",
                                              "sip:x", "n", "00000001", "c", TRUE);
    g_autofree char *rb = ims_digest_response("u", "r", b, 4, "REGISTER",
                                              "sip:x", "n", "00000001", "c", TRUE);
    g_autofree char *rnone = ims_digest_response("u", "r", NULL, 0, "REGISTER",
                                                 "sip:x", "n", "00000001", "c", TRUE);

    g_assert_cmpstr(ra, !=, rb);
    g_assert_cmpstr(ra, !=, rnone);
    g_assert_cmpuint(strlen(ra), ==, 32);
}

static void test_challenge(void)
{
    ImsChallenge c;

    g_assert_true(ims_challenge_parse(
        "Digest realm=\"ims.vodafone.nl\",nonce=\"QUJDREVGR0g=\","
        "algorithm=AKAv1-MD5,qop=\"auth\"", &c));
    g_assert_cmpstr(c.realm, ==, "ims.vodafone.nl");
    g_assert_cmpstr(c.nonce, ==, "QUJDREVGR0g=");
    g_assert_cmpstr(c.algorithm, ==, "AKAv1-MD5");
    g_assert_true(c.qop_auth);
    g_assert_null(c.opaque);
    ims_challenge_clear(&c);

    g_assert_true(ims_challenge_parse(
        "Digest   nonce=\"x\", realm=\"r\", qop=\"auth-int,auth\", opaque=\"o\"", &c));
    g_assert_true(c.qop_auth);
    g_assert_cmpstr(c.opaque, ==, "o");
    ims_challenge_clear(&c);

    g_assert_false(ims_challenge_parse("Basic realm=\"r\"", &c));
    g_assert_false(ims_challenge_parse("Digest realm=\"r\"", &c));
    g_assert_false(ims_challenge_parse("Digestrealm=\"r\",nonce=\"n\"", &c));
}

static void test_authorization(void)
{
    ImsChallenge c = { 0 };
    g_autofree char *a = NULL, *b = NULL;

    c.realm = g_strdup("r");
    c.nonce = g_strdup("n");
    c.algorithm = g_strdup("AKAv1-MD5");
    c.qop_auth = TRUE;
    a = ims_digest_authorization(&c, "imsi@d", "REGISTER", "sip:d",
                                 (const guint8 *)"\x01\x02\x03\x04", 4, 1,
                                 "abc", NULL);
    g_assert_nonnull(strstr(a, "username=\"imsi@d\""));
    g_assert_nonnull(strstr(a, "qop=auth,nc=00000001,cnonce=\"abc\""));
    g_assert_nonnull(strstr(a, "algorithm=AKAv1-MD5"));
    g_assert_null(strstr(a, "auts="));
    b = ims_digest_authorization(&c, "imsi@d", "REGISTER", "sip:d", NULL, 0, 1,
                                 "abc", "auts=\"AAAA\"");
    g_assert_true(g_str_has_suffix(b, ",auts=\"AAAA\""));
    ims_challenge_clear(&c);
}

static void test_sec_vodafone(void)
{
    /* as received from Vodafone NL's P-CSCF, 2026-11-30 */
    GArray *m = ims_sec_parse(
        "ipsec-3gpp;q=0.5;alg=hmac-sha-1-96;prot=esp;mod=trans;ealg=aes-cbc;"
        "spi-c=1947385147;spi-s=1558190275;port-c=5064;port-s=5063");
    ImsSecMech *x;

    g_assert_cmpuint(m->len, ==, 1);
    x = &g_array_index(m, ImsSecMech, 0);
    g_assert_cmpstr(x->alg, ==, "hmac-sha-1-96");
    g_assert_cmpstr(x->ealg, ==, "aes-cbc");
    g_assert_cmpuint(x->spi_c, ==, 1947385147u);
    g_assert_cmpuint(x->spi_s, ==, 1558190275u);
    g_assert_cmpuint(x->port_c, ==, 5064);
    g_assert_cmpuint(x->port_s, ==, 5063);
    g_assert_cmpfloat_with_epsilon(x->q, 0.5, 1e-9);
    g_assert_true(ims_sec_supported(x));
    g_array_free(m, TRUE);
}

static void test_sec_list(void)
{
    GArray *m = ims_sec_parse(
        "digest;q=0.1, ipsec-3gpp;alg=hmac-md5-96;spi-c=1;spi-s=2;port-c=3;port-s=4,"
        " ipsec-3gpp;alg=hmac-sha-1-96;ealg=des-ede3-cbc;spi-c=5;spi-s=6;port-c=7;port-s=8,"
        " ipsec-3gpp;alg=hmac-sha-1-96;spi-c=9;spi-s=10;port-c=0;port-s=8,"
        " ipsec-3gpp;alg=hmac-sha-1-96;spi-c=99999999999;spi-s=1;port-c=1;port-s=2");
    ImsSecMech *a, *b;

    /* port-c=0 and an SPI over 32 bits are dropped */
    g_assert_cmpuint(m->len, ==, 2);
    a = &g_array_index(m, ImsSecMech, 0);
    b = &g_array_index(m, ImsSecMech, 1);
    g_assert_cmpstr(a->ealg, ==, "null");    /* absent ealg is NULL */
    g_assert_true(ims_sec_supported(a));
    g_assert_cmpstr(b->ealg, ==, "des-ede3-cbc");
    g_assert_false(ims_sec_supported(b));
    g_array_free(m, TRUE);

    m = ims_sec_parse("");
    g_assert_cmpuint(m->len, ==, 0);
    g_array_free(m, TRUE);
}

static void test_env(void)
{
    GError *e = NULL;
    ImsEnv *env = ims_env_parse(
        "VOWIFI_REQID=1\nVOWIFI_UNIQUEID=3\nVOWIFI_LOCAL=192.168.1.234\n"
        "VOWIFI_EPDG=109.39.144.148\nVOWIFI_UDP_ENC=4500\n"
        "VOWIFI_VIP4_1=10.205.215.209\nVOWIFI_PCSCF4_1=10.36.184.19\n"
        "VOWIFI_PCSCF4_2=10.36.170.147\nVOWIFI_PCSCF6_1=::10.36.184.19\n", &e);
    ImsEnv *same, *bad;

    g_assert_no_error(e);
    g_assert_nonnull(env);
    g_assert_cmpstr(env->vip, ==, "10.205.215.209");
    g_assert_cmpint(env->n_pcscf, ==, 2);
    g_assert_cmpstr(env->pcscf[1], ==, "10.36.170.147");
    g_assert_cmpuint(env->reqid, ==, 1);
    same = ims_env_parse("VOWIFI_REQID=1\nVOWIFI_LOCAL=192.168.1.234\n"
                         "VOWIFI_EPDG=109.39.144.148\nVOWIFI_VIP4_1=10.205.215.209\n"
                         "VOWIFI_PCSCF4_1=10.36.184.19\nVOWIFI_PCSCF4_2=10.36.170.147\n",
                         NULL);
    g_assert_true(ims_env_equal(env, same));
    g_assert_false(ims_env_equal(env, NULL));
    bad = ims_env_parse("VOWIFI_REQID=1\nVOWIFI_VIP4_1=10.0.0.1\n", &e);
    g_assert_null(bad);
    g_assert_error(e, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&e);
    g_assert_cmpint(env->bearer, ==, IMS_BEARER_EPDG);
    ims_env_free(env);
    ims_env_free(same);
}

static GVariant *pdn_settings(const char *method, const char *addr, const char *mask,
                              const char *const *proxies)
{
    GVariantBuilder b;

    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "Interface", g_variant_new_string("rmnet1"));
    if (method)
        g_variant_builder_add(&b, "{sv}", "Method", g_variant_new_string(method));
    if (addr)
        g_variant_builder_add(&b, "{sv}", "Address", g_variant_new_string(addr));
    if (mask)
        g_variant_builder_add(&b, "{sv}", "Netmask", g_variant_new_string(mask));
    g_variant_builder_add(&b, "{sv}", "Gateway", g_variant_new_string("10.1.2.1"));
    if (proxies)
        g_variant_builder_add(&b, "{sv}", "ProxyCSCF", g_variant_new_strv(proxies, -1));
    return g_variant_ref_sink(g_variant_builder_end(&b));
}

/* the LTE IMS PDN from oFono's context settings */
static void test_env_pdn(void)
{
    static const char *const fallback[] = { "10.9.9.9", "fe80::1", NULL };
    static const char *const proxies[] = { "10.8.8.8", "10.8.8.9", NULL };
    GVariant *s = pdn_settings("static", "10.1.2.3", "255.255.255.0", NULL);
    GVariant *s2 = pdn_settings("static", "10.1.2.3", "255.255.255.252", proxies);
    GVariant *dhcp = pdn_settings("dhcp", NULL, NULL, NULL);
    GVariant *odd = pdn_settings("static", "10.1.2.3", "255.0.255.0", NULL);
    GError *e = NULL;
    ImsEnv *env = ims_env_from_pdn(s, fallback, &e), *env2, *copy, *env3;

    g_assert_no_error(e);
    g_assert_cmpint(env->bearer, ==, IMS_BEARER_LTE);
    g_assert_cmpstr(env->iface, ==, "rmnet1");
    g_assert_cmpstr(env->vip, ==, "10.1.2.3");
    g_assert_cmpstr(env->gateway, ==, "10.1.2.1");
    g_assert_cmpuint(env->prefix, ==, 24);
    /* the IPv6 one is skipped: imsd is IPv4 only */
    g_assert_cmpint(env->n_pcscf, ==, 1);
    g_assert_cmpstr(env->pcscf[0], ==, "10.9.9.9");
    g_assert_cmpuint(env->reqid, ==, 0);
    /* the context's own P-CSCFs come first */
    env2 = ims_env_from_pdn(s2, fallback, NULL);
    g_assert_cmpint(env2->n_pcscf, ==, 2);
    g_assert_cmpstr(env2->pcscf[1], ==, "10.8.8.9");
    g_assert_cmpuint(env2->prefix, ==, 30);
    g_assert_false(ims_env_equal(env, env2));
    copy = ims_env_copy(env2);
    g_assert_true(ims_env_equal(copy, env2));
    copy->bearer = IMS_BEARER_EPDG;
    g_assert_false(ims_env_equal(copy, env2));
    /* a mask with holes: taken as a host */
    env3 = ims_env_from_pdn(odd, fallback, NULL);
    g_assert_cmpuint(env3->prefix, ==, 32);
    /* no P-CSCF, no address, no settings */
    g_assert_null(ims_env_from_pdn(s, NULL, &e));
    g_assert_error(e, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error(&e);
    g_assert_null(ims_env_from_pdn(dhcp, fallback, NULL));
    /* an address oFono got by DHCP is not one to configure */
    {
        GVariant *dhcp_addr = pdn_settings("dhcp", "10.1.2.3", NULL, NULL);

        g_assert_null(ims_env_from_pdn(dhcp_addr, fallback, NULL));
        g_variant_unref(dhcp_addr);
    }
    g_assert_null(ims_env_from_pdn(NULL, fallback, NULL));
    ims_env_free(env);
    ims_env_free(env2);
    ims_env_free(env3);
    ims_env_free(copy);
    g_variant_unref(s);
    g_variant_unref(s2);
    g_variant_unref(dhcp);
    g_variant_unref(odd);
}

static void test_pani(void)
{
    ImsCell cell = { "204", "16", 0x1234, 0x0abcdef };
    ImsCell nocell = { "", "", 0, 0 };
    g_autofree char *wifi = ims_pani(IMS_BEARER_EPDG, &cell);
    g_autofree char *lte = ims_pani(IMS_BEARER_LTE, &cell);
    g_autofree char *bare = ims_pani(IMS_BEARER_LTE, NULL);
    g_autofree char *bare2 = ims_pani(IMS_BEARER_LTE, &nocell);
    g_autofree char *wide = NULL;

    g_assert_cmpstr(wifi, ==, "IEEE-802.11");
    /* MCC MNC, TAC in 4 hex digits, ECI in 7 */
    g_assert_cmpstr(lte, ==, "3GPP-E-UTRAN-FDD; utran-cell-id-3gpp=2041612340ABCDEF");
    g_assert_cmpstr(bare, ==, "3GPP-E-UTRAN-FDD");
    g_assert_cmpstr(bare2, ==, "3GPP-E-UTRAN-FDD");
    cell.tac = 0x12345;
    cell.eci = 0x1abcdef0;
    wide = ims_pani(IMS_BEARER_LTE, &cell);
    g_assert_cmpstr(wide, ==, "3GPP-E-UTRAN-FDD; utran-cell-id-3gpp=204162345ABCDEF0");
}

static void test_frame(void)
{
    const char *a = "SIP/2.0 200 OK\r\nCSeq: 1 REGISTER\r\nContent-Length: 0\r\n\r\nSIP/2.0";
    const char *b = "SIP/2.0 200 OK\r\nl: 4\r\n\r\nabcdEXTRA";
    const char *c = "SIP/2.0 200 OK\r\ncontent-length: 10\r\n\r\nabc";
    const char *d = "SIP/2.0 200 OK\r\nContent-Length: 0\r\n";
    const char *e = "SIP/2.0 200 OK\r\nContent-Length: -5\r\n\r\n";

    g_assert_cmpuint(ims_sip_frame_length(a, strlen(a)), ==, strlen(a) - 7);
    g_assert_cmpuint(ims_sip_frame_length(b, strlen(b)), ==, strlen(b) - 5);
    g_assert_cmpuint(ims_sip_frame_length(c, strlen(c)), ==, 0);
    g_assert_cmpuint(ims_sip_frame_length(d, strlen(d)), ==, 0);
    g_assert_cmpuint(ims_sip_frame_length(e, strlen(e)), ==, 0);
}

static void test_identities(void)
{
    ImsSim sim = { 0 };
    g_autofree char *dom = NULL, *impi = NULL, *impu = NULL, *urn = NULL;

    sim.imsi = (char *)"204041234567890";
    sim.mcc = (char *)"204";
    sim.mnc = (char *)"04";
    sim.imei = (char *)"356713012345678";
    dom = ims_home_domain(&sim);
    impi = ims_impi(&sim);
    impu = ims_temp_impu(&sim);
    urn = ims_instance_urn(&sim);
    g_assert_cmpstr(dom, ==, "ims.mnc004.mcc204.3gppnetwork.org");
    g_assert_cmpstr(impi, ==, "204041234567890@ims.mnc004.mcc204.3gppnetwork.org");
    g_assert_cmpstr(impu, ==, "sip:204041234567890@ims.mnc004.mcc204.3gppnetwork.org");
    g_assert_cmpstr(urn, ==, "urn:gsma:imei:35671301-234567-0");
    sim.imei = (char *)"35671";
    g_assert_null(ims_instance_urn(&sim));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/digest/rfc2617", test_digest_rfc2617);
    g_test_add_func("/digest/binary-password", test_digest_binary_password);
    g_test_add_func("/digest/challenge", test_challenge);
    g_test_add_func("/digest/authorization", test_authorization);
    g_test_add_func("/sec/vodafone", test_sec_vodafone);
    g_test_add_func("/sec/list", test_sec_list);
    g_test_add_func("/env/parse", test_env);
    g_test_add_func("/env/pdn", test_env_pdn);
    g_test_add_func("/env/pani", test_pani);
    g_test_add_func("/sip/frame", test_frame);
    g_test_add_func("/ids/derive", test_identities);
    return g_test_run();
}
