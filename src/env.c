/*
 * Where the registration runs: /run/luneos-vowifi/ims.env, written by
 * luneos-vowifi's updown hook for the ePDG tunnel, or the settings of
 * oFono's IMS context for the LTE IMS PDN
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <arpa/inet.h>
#include <string.h>

static gboolean is_ipv4(const char *s)
{
    struct in_addr a;

    return s && inet_pton(AF_INET, s, &a) == 1;
}

ImsEnv *ims_env_parse(const char *text, GError **error)
{
    ImsEnv *env = g_new0(ImsEnv, 1);
    char **lines = g_strsplit(text, "\n", -1);

    for (char **l = lines; *l; l++) {
        char *eq = strchr(*l, '=');
        const char *k, *v;

        if (!eq)
            continue;
        *eq = '\0';
        k = g_strstrip(*l);
        v = g_strstrip(eq + 1);
        if (!strcmp(k, "VOWIFI_VIP4_1") && !env->vip) {
            env->vip = g_strdup(v);
        } else if (g_str_has_prefix(k, "VOWIFI_PCSCF4_")) {
            if (env->n_pcscf < IMSD_MAX_PCSCF && is_ipv4(v))
                env->pcscf[env->n_pcscf++] = g_strdup(v);
        } else if (!strcmp(k, "VOWIFI_LOCAL")) {
            g_free(env->local);
            env->local = g_strdup(v);
        } else if (!strcmp(k, "VOWIFI_EPDG")) {
            g_free(env->epdg);
            env->epdg = g_strdup(v);
        } else if (!strcmp(k, "VOWIFI_REQID")) {
            guint64 r;

            if (g_ascii_string_to_unsigned(v, 10, 1, G_MAXUINT32, &r, NULL))
                env->reqid = (guint32)r;
        }
    }
    g_strfreev(lines);

    if (!is_ipv4(env->vip) || !env->n_pcscf || !is_ipv4(env->local) ||
        !is_ipv4(env->epdg) || !env->reqid) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                    "ims.env lacks an IPv4 inner address, P-CSCF, outer "
                    "addresses or reqid");
        ims_env_free(env);
        return NULL;
    }
    return env;
}

ImsEnv *ims_env_load(const char *path, GError **error)
{
    char *text = NULL;
    ImsEnv *env;

    if (!g_file_get_contents(path, &text, NULL, error))
        return NULL;
    env = ims_env_parse(text, error);
    g_free(text);
    return env;
}

void ims_env_free(ImsEnv *env)
{
    if (!env)
        return;
    g_free(env->vip);
    for (int i = 0; i < env->n_pcscf; i++)
        g_free(env->pcscf[i]);
    g_free(env->local);
    g_free(env->epdg);
    g_free(env->iface);
    g_free(env->gateway);
    g_free(env);
}

ImsEnv *ims_env_copy(const ImsEnv *env)
{
    ImsEnv *c = g_new0(ImsEnv, 1);

    c->bearer = env->bearer;
    c->vip = g_strdup(env->vip);
    for (int i = 0; i < env->n_pcscf; i++)
        c->pcscf[i] = g_strdup(env->pcscf[i]);
    c->n_pcscf = env->n_pcscf;
    c->local = g_strdup(env->local);
    c->epdg = g_strdup(env->epdg);
    c->reqid = env->reqid;
    c->iface = g_strdup(env->iface);
    c->gateway = g_strdup(env->gateway);
    c->prefix = env->prefix;
    return c;
}

static guint netmask_prefix(const char *mask)
{
    struct in_addr a;
    guint32 m;
    guint n = 0;

    if (!mask || inet_pton(AF_INET, mask, &a) != 1)
        return 32;
    m = ntohl(a.s_addr);
    while (m & 0x80000000u) {
        n++;
        m <<= 1;
    }
    return m ? 32 : n;                  /* not contiguous: a host */
}

ImsEnv *ims_env_from_pdn(GVariant *settings, const char *const *pcscf, GError **error)
{
    ImsEnv *env = g_new0(ImsEnv, 1);
    const char *iface = NULL, *addr = NULL, *method = NULL, *gw = NULL, *mask = NULL;
    g_autofree const char **proxies = NULL;
    const char *const *list;

    env->bearer = IMS_BEARER_LTE;
    if (settings) {
        g_variant_lookup(settings, "Interface", "&s", &iface);
        g_variant_lookup(settings, "Method", "&s", &method);
        g_variant_lookup(settings, "Address", "&s", &addr);
        g_variant_lookup(settings, "Gateway", "&s", &gw);
        g_variant_lookup(settings, "Netmask", "&s", &mask);
        g_variant_lookup(settings, "ProxyCSCF", "^a&s", &proxies);
    }
    list = proxies && proxies[0] ? (const char *const *)proxies : pcscf;
    for (; list && *list && env->n_pcscf < IMSD_MAX_PCSCF; list++)
        if (is_ipv4(*list))
            env->pcscf[env->n_pcscf++] = g_strdup(*list);
    if (!iface || !*iface || g_strcmp0(method, "static") || !is_ipv4(addr)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                    "the IMS PDN has no IPv4 address (IPv6 is not handled yet)");
        ims_env_free(env);
        return NULL;
    }
    if (!env->n_pcscf) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                    "no P-CSCF for the IMS PDN");
        ims_env_free(env);
        return NULL;
    }
    env->iface = g_strdup(iface);
    env->vip = g_strdup(addr);
    env->gateway = is_ipv4(gw) ? g_strdup(gw) : NULL;
    env->prefix = netmask_prefix(mask);
    return env;
}

gboolean ims_feature_on(gboolean by_default, gboolean on, gboolean off)
{
    if (off)
        return FALSE;
    return on || by_default;
}

gboolean ims_cell_from_netreg(GVariant *props, ImsCell *cell)
{
    const char *status = NULL, *tech = NULL, *mcc = NULL, *mnc = NULL;
    guint16 tac = 0;
    guint32 eci = 0;

    memset(cell, 0, sizeof(*cell));
    if (!props)
        return FALSE;
    g_variant_lookup(props, "Status", "&s", &status);
    g_variant_lookup(props, "Technology", "&s", &tech);
    g_variant_lookup(props, "MobileCountryCode", "&s", &mcc);
    g_variant_lookup(props, "MobileNetworkCode", "&s", &mnc);
    if ((g_strcmp0(status, "registered") && g_strcmp0(status, "roaming")) ||
        g_strcmp0(tech, "lte") || !mcc || strlen(mcc) != 3 || !mnc ||
        strlen(mnc) < 2 || strlen(mnc) > 3 ||
        !g_variant_lookup(props, "LocationAreaCode", "q", &tac) ||
        !g_variant_lookup(props, "CellId", "u", &eci))
        return FALSE;
    memcpy(cell->mcc, mcc, 4);
    g_strlcpy(cell->mnc, mnc, sizeof(cell->mnc));
    cell->tac = tac;
    cell->eci = eci;
    return TRUE;
}

gboolean ims_pdn_find(GVariant *contexts, char **path, gboolean *active,
                      GVariant **settings)
{
    GVariantIter it;
    const char *p;
    GVariant *props;

    *path = NULL;
    *active = FALSE;
    *settings = NULL;
    if (!contexts)
        return FALSE;
    g_variant_iter_init(&it, contexts);
    while (g_variant_iter_next(&it, "(&o@a{sv})", &p, &props)) {
        const char *type = NULL;

        g_variant_lookup(props, "Type", "&s", &type);
        if (!g_strcmp0(type, "ims")) {
            *path = g_strdup(p);
            g_variant_lookup(props, "Active", "b", active);
            *settings = g_variant_lookup_value(props, "Settings", G_VARIANT_TYPE("a{sv}"));
            g_variant_unref(props);
            return TRUE;
        }
        g_variant_unref(props);
    }
    return FALSE;
}

const ImsEnv *ims_bearer_choose(const ImsEnv *epdg, const ImsEnv *lte, gboolean prefer_lte)
{
    if (prefer_lte)
        return lte ? lte : epdg;
    return epdg ? epdg : lte;
}

char *ims_pani(ImsBearer bearer, const ImsCell *cell)
{
    if (bearer != IMS_BEARER_LTE)
        return g_strdup("IEEE-802.11");
    /* FDD: oFono does not say, and FDD is what LTE is in Europe */
    if (!cell || !cell->mcc[0] || !cell->mnc[0])
        return g_strdup("3GPP-E-UTRAN-FDD");
    return g_strdup_printf("3GPP-E-UTRAN-FDD; utran-cell-id-3gpp=%s%s%04X%07X",
                           cell->mcc, cell->mnc, cell->tac & 0xffff,
                           cell->eci & 0xfffffff);
}

gboolean ims_env_equal(const ImsEnv *a, const ImsEnv *b)
{
    if (!a || !b)
        return a == b;
    if (a->bearer != b->bearer || g_strcmp0(a->vip, b->vip) ||
        g_strcmp0(a->local, b->local) || g_strcmp0(a->epdg, b->epdg) ||
        a->reqid != b->reqid || g_strcmp0(a->iface, b->iface) ||
        g_strcmp0(a->gateway, b->gateway) || a->prefix != b->prefix ||
        a->n_pcscf != b->n_pcscf)
        return FALSE;
    for (int i = 0; i < a->n_pcscf; i++)
        if (g_strcmp0(a->pcscf[i], b->pcscf[i]))
            return FALSE;
    return TRUE;
}
