/*
 * The SIM through oFono: identities and AKA on the USIM
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <string.h>

#define OFONO "org.ofono"

static GVariant *props(GDBusConnection *bus, const char *path,
                       const char *iface, GError **error)
{
    GVariant *r = g_dbus_connection_call_sync(bus, OFONO, path, iface,
                                              "GetProperties", NULL,
                                              G_VARIANT_TYPE("(a{sv})"),
                                              G_DBUS_CALL_FLAGS_NONE, 10000,
                                              NULL, error);
    GVariant *d;

    if (!r)
        return NULL;
    d = g_variant_get_child_value(r, 0);
    g_variant_unref(r);
    return d;
}

static char *dict_str(GVariant *dict, const char *key)
{
    const char *s = NULL;

    if (dict && g_variant_lookup(dict, key, "&s", &s) && s && *s)
        return g_strdup(s);
    return NULL;
}

/* A powered modem's SIM that oFono has read, as luneos-vowifi picks it, so
 * both use the same SIM. The modem need not be online: in airplane mode
 * the radio is off but the SIM still answers, and EAP-AKA through oFono
 * worked that way on the Galaxy A3 (2015). */
static gboolean sim_ready(GDBusConnection *bus, const char *path)
{
    GVariant *sp = props(bus, path, "org.ofono.SimManager", NULL);
    gboolean present = FALSE, ready;
    char *imsi, *mcc, *mnc;

    if (!sp)
        return FALSE;
    if (!g_variant_lookup(sp, "Present", "b", &present))
        present = FALSE;
    imsi = dict_str(sp, "SubscriberIdentity");
    mcc = dict_str(sp, "MobileCountryCode");
    mnc = dict_str(sp, "MobileNetworkCode");
    ready = present && imsi && mcc && mnc;
    g_free(imsi);
    g_free(mcc);
    g_free(mnc);
    g_variant_unref(sp);
    return ready;
}

static char *first_modem(GDBusConnection *bus, GError **error)
{
    GVariant *r = g_dbus_connection_call_sync(bus, OFONO, "/", "org.ofono.Manager",
                                              "GetModems", NULL,
                                              G_VARIANT_TYPE("(a(oa{sv}))"),
                                              G_DBUS_CALL_FLAGS_NONE, 10000,
                                              NULL, error);
    GVariantIter *it;
    const char *path;
    GVariant *mp;
    char *found = NULL;

    if (!r)
        return NULL;
    g_variant_get(r, "(a(oa{sv}))", &it);
    /* iter_next: iter_loop leaks the last value when the loop stops early */
    while (!found && g_variant_iter_next(it, "(&o@a{sv})", &path, &mp)) {
        gboolean powered = FALSE;

        if (g_variant_lookup(mp, "Powered", "b", &powered) && powered &&
            sim_ready(bus, path))
            found = g_strdup(path);
        g_variant_unref(mp);
    }
    g_variant_iter_free(it);
    g_variant_unref(r);
    if (!found)
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                    "no powered modem with a ready SIM");
    return found;
}

ImsSim *ims_sim_read(GDBusConnection *bus, const char *modem, GError **error)
{
    ImsSim *sim = g_new0(ImsSim, 1);
    GVariant *sp, *mp, *apps;
    GVariantIter *it;
    const char *path;
    GVariant *ap;

    sim->modem = modem ? g_strdup(modem) : first_modem(bus, error);
    if (!sim->modem)
        goto fail;
    sp = props(bus, sim->modem, "org.ofono.SimManager", error);
    if (!sp)
        goto fail;
    sim->imsi = dict_str(sp, "SubscriberIdentity");
    sim->mcc = dict_str(sp, "MobileCountryCode");
    sim->mnc = dict_str(sp, "MobileNetworkCode");
    g_variant_unref(sp);
    if (!sim->imsi || !sim->mcc || !sim->mnc) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "SIM not ready");
        goto fail;
    }
    mp = props(bus, sim->modem, "org.ofono.Modem", NULL);
    sim->imei = dict_str(mp, "Serial");
    if (mp)
        g_variant_unref(mp);

    apps = g_dbus_connection_call_sync(bus, OFONO, sim->modem,
                                       "org.ofono.SimAuthentication",
                                       "GetApplications", NULL,
                                       G_VARIANT_TYPE("(a{oa{sv}})"),
                                       G_DBUS_CALL_FLAGS_NONE, 10000, NULL,
                                       error);
    if (!apps)
        goto fail;
    g_variant_get(apps, "(a{oa{sv}})", &it);
    while (!sim->usim && g_variant_iter_next(it, "{&o@a{sv}}", &path, &ap)) {
        const char *type = NULL;

        if (g_variant_lookup(ap, "Type", "&s", &type) && !g_strcmp0(type, "Umts"))
            sim->usim = g_strdup(path);
        g_variant_unref(ap);
    }
    g_variant_iter_free(it);
    g_variant_unref(apps);
    if (!sim->usim) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                    "no USIM application");
        goto fail;
    }
    ims_redact_add(sim->imsi);
    ims_redact_add(sim->imei);
    if (sim->imei && strlen(sim->imei) >= 14) {
        char dashed[16];

        g_snprintf(dashed, sizeof(dashed), "%.8s-%.6s", sim->imei, sim->imei + 8);
        ims_redact_add(dashed);
    }
    return sim;

fail:
    ims_sim_free(sim);
    return NULL;
}

void ims_sim_free(ImsSim *sim)
{
    if (!sim)
        return;
    g_free(sim->modem);
    g_free(sim->imsi);
    g_free(sim->mcc);
    g_free(sim->mnc);
    g_free(sim->imei);
    g_free(sim->usim);
    g_free(sim);
}

typedef struct {
    ImsAkaFunc done;
    gpointer user_data;
} AkaCall;

static gboolean copy_bytes(GVariant *v, guint8 *out, gsize want_min,
                           gsize max, gsize *len)
{
    gsize n = 0;
    const guint8 *d = g_variant_get_fixed_array(v, &n, 1);

    if (n < want_min || n > max)
        return FALSE;
    memcpy(out, d, n);
    if (len)
        *len = n;
    return TRUE;
}

static void aka_done(GObject *src, GAsyncResult *res, gpointer data)
{
    AkaCall *call = data;
    GError *error = NULL;
    GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &error);
    ImsAka aka;

    memset(&aka, 0, sizeof(aka));
    aka.result = IMS_AKA_FAILED;
    if (!r) {
        aka.error = g_strdup(error->message);
        g_error_free(error);
    } else {
        GVariantIter *it;
        const char *key;
        GVariant *val;
        guint have = 0;

        g_variant_get(r, "(a{say})", &it);
        while (g_variant_iter_loop(it, "{&s@ay}", &key, &val)) {
            if (!strcmp(key, "RES") && copy_bytes(val, aka.res, 4, 16, &aka.res_len))
                have |= 1;
            else if (!strcmp(key, "CK") && copy_bytes(val, aka.ck, 16, 16, NULL))
                have |= 2;
            else if (!strcmp(key, "IK") && copy_bytes(val, aka.ik, 16, 16, NULL))
                have |= 4;
            else if (!strcmp(key, "AUTS") && copy_bytes(val, aka.auts, 14, 14, NULL))
                have |= 8;
        }
        g_variant_iter_free(it);
        g_variant_unref(r);
        if ((have & 7) == 7)
            aka.result = IMS_AKA_OK;
        else if (have & 8)
            aka.result = IMS_AKA_SYNC_FAILURE;
        else
            aka.error = g_strdup("UmtsAuthenticate returned no RES/CK/IK or AUTS");
    }
    call->done(&aka, call->user_data);
    g_free(aka.error);
    memset(&aka, 0, sizeof(aka));
    g_free(call);
}

void ims_sim_aka(GDBusConnection *bus, const ImsSim *sim,
                 const guint8 rand[16], const guint8 autn[16],
                 ImsAkaFunc done, gpointer user_data)
{
    AkaCall *call = g_new0(AkaCall, 1);
    GVariant *args = g_variant_new("(@ay@ay)",
        g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, rand, 16, 1),
        g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, autn, 16, 1));

    call->done = done;
    call->user_data = user_data;
    g_dbus_connection_call(bus, OFONO, sim->usim, "org.ofono.USimApplication",
                           "UmtsAuthenticate", args, G_VARIANT_TYPE("(a{say})"),
                           G_DBUS_CALL_FLAGS_NONE, 30000, NULL, aka_done, call);
}
