/*
 * /run/luneos-vowifi/ims.env, written by luneos-vowifi's updown hook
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
    g_free(env);
}

gboolean ims_env_equal(const ImsEnv *a, const ImsEnv *b)
{
    if (!a || !b)
        return a == b;
    if (g_strcmp0(a->vip, b->vip) || g_strcmp0(a->local, b->local) ||
        g_strcmp0(a->epdg, b->epdg) || a->reqid != b->reqid ||
        a->n_pcscf != b->n_pcscf)
        return FALSE;
    for (int i = 0; i < a->n_pcscf; i++)
        if (g_strcmp0(a->pcscf[i], b->pcscf[i]))
            return FALSE;
    return TRUE;
}
