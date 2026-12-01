/*
 * The LTE IMS PDN, through oFono
 *
 * imsd uses the modem's context of type "ims" (adding one with the IMS APN
 * if there is none) and activates it while the modem is attached on LTE.
 * Once it is active with an IPv4 address, its interface is set up here
 * (netcfg.c) and the environment handed up; when it goes, or LTE does,
 * that is handed up too. oFono is read again every few seconds and
 * whenever it signals a change, so a missed signal costs no more than a
 * few seconds.
 *
 * The P-CSCF comes from the context's settings when oFono publishes one
 * there (ProxyCSCF), else from configuration.
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <string.h>

#define OFONO "org.ofono"
#define POLL_S 5
#define CALL_MS 10000

struct _ImsPdn {
    GDBusConnection *bus;
    char *modem;                      /* as given, or found */
    gboolean modem_given;
    char *apn;
    char **pcscf;
    ImsPdnFunc changed;
    ImsPdnCellFunc cell_changed;
    gpointer data;
    GCancellable *cancel;
    guint poll;
    guint sub;
    gboolean busy, again;
    gboolean added;                   /* AddContext tried */
    /* this round */
    gboolean on_lte;
    gboolean attached;
    ImsCell cell;
    ImsEnv *env;                      /* handed up, interface set up */
};

static void refresh(ImsPdn *pdn);

static void set_env(ImsPdn *pdn, ImsEnv *env)
{
    GError *e = NULL;

    if (ims_env_equal(pdn->env, env)) {
        ims_env_free(env);
        return;
    }
    if (pdn->env) {
        g_message("IMS PDN %s down", pdn->env->iface);
        ims_netcfg_down(pdn->env);
        ims_env_free(pdn->env);
        pdn->env = NULL;
    }
    if (env && !ims_netcfg_up(env, &e)) {
        g_warning("IMS PDN %s: %s", env->iface, e->message);
        g_error_free(e);
        ims_netcfg_down(env);
        ims_env_free(env);
        env = NULL;
    }
    pdn->env = env;
    if (env)
        g_message("IMS PDN up on %s, %d P-CSCF(s)", env->iface, env->n_pcscf);
    pdn->changed(pdn, env, pdn->data);
}

static void round_done(ImsPdn *pdn)
{
    pdn->busy = FALSE;
    if (pdn->again) {
        pdn->again = FALSE;
        refresh(pdn);
    }
}

/* the reply, or NULL; *gone when cancelled, and then the ImsPdn may be
 * freed already */
static GVariant *finish(GObject *src, GAsyncResult *res, const char *what, gboolean *gone)
{
    GError *e = NULL;
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);

    *gone = g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    if (e) {
        if (!*gone)
            g_debug("pdn: %s: %s", what, e->message);
        g_error_free(e);
    }
    return v;
}

static void call(ImsPdn *pdn, const char *path, const char *iface, const char *method,
                 GVariant *args, const char *reply, GAsyncReadyCallback cb)
{
    g_dbus_connection_call(pdn->bus, OFONO, path, iface, method, args,
                           reply ? G_VARIANT_TYPE(reply) : NULL, G_DBUS_CALL_FLAGS_NONE,
                           CALL_MS, pdn->cancel, cb, pdn);
}

static void set_done(GObject *src, GAsyncResult *res, gpointer data)
{
    gboolean gone;
    GVariant *v = finish(src, res, "SetProperty", &gone);

    (void)data;
    if (v)
        g_variant_unref(v);
}

static void added(GObject *src, GAsyncResult *res, gpointer data)
{
    ImsPdn *pdn = data;
    gboolean gone;
    GVariant *v = finish(src, res, "AddContext", &gone);
    const char *path;

    if (!v)
        return;                         /* cancelled, or oFono refused */
    g_variant_get(v, "(&o)", &path);
    g_message("added an IMS context, APN %s", pdn->apn);
    call(pdn, path, "org.ofono.ConnectionContext", "SetProperty",
         g_variant_new("(sv)", "AccessPointName", g_variant_new_string(pdn->apn)), NULL,
         set_done);
    g_variant_unref(v);
}

static void got_contexts(GObject *src, GAsyncResult *res, gpointer data)
{
    ImsPdn *pdn = data;
    gboolean gone;
    GVariant *v = finish(src, res, "GetContexts", &gone);
    g_autoptr(GVariant) list = v ? g_variant_get_child_value(v, 0) : NULL;
    g_autofree char *path = NULL;
    gboolean active = FALSE;
    GVariant *settings = NULL;
    GError *e = NULL;
    ImsEnv *env = NULL;

    if (gone)
        return;
    if (v)
        g_variant_unref(v);
    if (!ims_pdn_find(list, &path, &active, &settings)) {
        if (list && !pdn->added) {
            pdn->added = TRUE;
            call(pdn, pdn->modem, "org.ofono.ConnectionManager", "AddContext",
                 g_variant_new("(s)", "ims"), "(o)", added);
        }
    } else if (!active && pdn->attached && pdn->on_lte) {
        g_message("activating the IMS context");
        call(pdn, path, "org.ofono.ConnectionContext", "SetProperty",
             g_variant_new("(sv)", "Active", g_variant_new_boolean(TRUE)), NULL,
             set_done);
    } else if (active && pdn->on_lte) {
        env = ims_env_from_pdn(settings, (const char *const *)pdn->pcscf, &e);
        if (!env) {
            g_message("IMS PDN not usable: %s", e->message);
            g_error_free(e);
        }
    }
    if (settings)
        g_variant_unref(settings);
    set_env(pdn, env);
    round_done(pdn);
}

static void got_cm(GObject *src, GAsyncResult *res, gpointer data)
{
    ImsPdn *pdn = data;
    gboolean gone;
    GVariant *v = finish(src, res, "ConnectionManager", &gone);
    g_autoptr(GVariant) props = v ? g_variant_get_child_value(v, 0) : NULL;

    if (gone)
        return;
    if (v)
        g_variant_unref(v);
    pdn->attached = FALSE;
    if (props)
        g_variant_lookup(props, "Attached", "b", &pdn->attached);
    call(pdn, pdn->modem, "org.ofono.ConnectionManager", "GetContexts", NULL,
         "(a(oa{sv}))", got_contexts);
}

static void got_netreg(GObject *src, GAsyncResult *res, gpointer data)
{
    ImsPdn *pdn = data;
    gboolean gone;
    GVariant *v = finish(src, res, "NetworkRegistration", &gone);
    g_autoptr(GVariant) props = v ? g_variant_get_child_value(v, 0) : NULL;
    ImsCell cell;
    gboolean lte;

    if (gone)
        return;
    if (v)
        g_variant_unref(v);
    lte = ims_cell_from_netreg(props, &cell);
    if (lte != pdn->on_lte || (lte && memcmp(&cell, &pdn->cell, sizeof(cell)))) {
        pdn->on_lte = lte;
        pdn->cell = cell;
        if (pdn->cell_changed)
            pdn->cell_changed(pdn, lte ? &pdn->cell : NULL, pdn->data);
    }
    call(pdn, pdn->modem, "org.ofono.ConnectionManager", "GetProperties", NULL,
         "(a{sv})", got_cm);
}

static void got_modems(GObject *src, GAsyncResult *res, gpointer data)
{
    ImsPdn *pdn = data;
    gboolean gone;
    GVariant *v = finish(src, res, "GetModems", &gone);
    GVariantIter *it = NULL;
    const char *path;
    GVariant *props;

    if (gone)
        return;
    if (v) {
        g_variant_get(v, "(a(oa{sv}))", &it);
        while (!pdn->modem && g_variant_iter_next(it, "(&o@a{sv})", &path, &props)) {
            gboolean online = FALSE;

            g_variant_lookup(props, "Online", "b", &online);
            if (online)
                pdn->modem = g_strdup(path);
            g_variant_unref(props);
        }
        g_variant_iter_free(it);
        g_variant_unref(v);
    }
    if (!pdn->modem) {
        set_env(pdn, NULL);
        round_done(pdn);
        return;
    }
    call(pdn, pdn->modem, "org.ofono.NetworkRegistration", "GetProperties", NULL,
         "(a{sv})", got_netreg);
}

static void refresh(ImsPdn *pdn)
{
    if (pdn->busy) {
        pdn->again = TRUE;
        return;
    }
    pdn->busy = TRUE;
    if (!pdn->modem)
        call(pdn, "/", "org.ofono.Manager", "GetModems", NULL, "(a(oa{sv}))", got_modems);
    else
        call(pdn, pdn->modem, "org.ofono.NetworkRegistration", "GetProperties", NULL,
             "(a{sv})", got_netreg);
}

static gboolean poll_cb(gpointer data)
{
    ImsPdn *pdn = data;

    /* a modem we found may have gone; look again */
    if (!pdn->modem_given && !pdn->busy && !pdn->env)
        g_clear_pointer(&pdn->modem, g_free);
    refresh(pdn);
    return G_SOURCE_CONTINUE;
}

static void on_signal(GDBusConnection *c, const char *sender, const char *path,
                      const char *iface, const char *signal, GVariant *params,
                      gpointer data)
{
    ImsPdn *pdn = data;

    (void)c; (void)sender; (void)signal; (void)params;
    if (pdn->modem && !g_str_has_prefix(path, pdn->modem))
        return;
    if (!g_strcmp0(iface, "org.ofono.ConnectionContext") ||
        !g_strcmp0(iface, "org.ofono.ConnectionManager") ||
        !g_strcmp0(iface, "org.ofono.NetworkRegistration"))
        refresh(pdn);
}

ImsPdn *ims_pdn_new(GDBusConnection *bus, const char *modem, const char *apn,
                    const char *const *pcscf, ImsPdnFunc changed,
                    ImsPdnCellFunc cell_changed, gpointer data)
{
    ImsPdn *pdn = g_new0(ImsPdn, 1);

    pdn->bus = g_object_ref(bus);
    pdn->modem = g_strdup(modem);
    pdn->modem_given = modem != NULL;
    pdn->apn = g_strdup(apn && *apn ? apn : "ims");
    pdn->pcscf = g_strdupv((char **)pcscf);
    pdn->changed = changed;
    pdn->cell_changed = cell_changed;
    pdn->data = data;
    pdn->cancel = g_cancellable_new();
    pdn->sub = g_dbus_connection_signal_subscribe(bus, OFONO, NULL, "PropertyChanged",
                                                  NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                                  on_signal, pdn, NULL);
    pdn->poll = g_timeout_add_seconds(POLL_S, poll_cb, pdn);
    refresh(pdn);
    return pdn;
}

/* the interface is put back; the context is left as it is */
void ims_pdn_free(ImsPdn *pdn)
{
    if (!pdn)
        return;
    g_cancellable_cancel(pdn->cancel);
    g_source_remove(pdn->poll);
    g_dbus_connection_signal_unsubscribe(pdn->bus, pdn->sub);
    if (pdn->env) {
        ims_netcfg_down(pdn->env);
        ims_env_free(pdn->env);
    }
    g_object_unref(pdn->cancel);
    g_object_unref(pdn->bus);
    g_free(pdn->modem);
    g_free(pdn->apn);
    g_strfreev(pdn->pcscf);
    g_free(pdn);
}
