/*
 * The SIM through oFono (ofono.c) against a fake oFono on a private bus:
 * which modem is used
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <string.h>

/* ------------------------------------------------------- the fake oFono */

typedef struct {
    const char *path;
    gboolean powered;
    gboolean online;
    gboolean present;
    const char *imsi;              /* NULL: not read yet */
    const char *mcc;               /* NULL: not read yet */
    const char *mnc;               /* NULL: not read yet */
} FakeModem;

#define MAX_MODEMS 2

static GMutex lock;                /* the modems: the fake runs in its own thread */
static FakeModem modems[MAX_MODEMS];
static int n_modems;

static GThread *fake_thread;
static GMainLoop *fake_loop;
static GDBusConnection *fake_conn;
static GTestDBus *test_bus;
static gboolean fake_ready;
static GCond ready_cond;

static const char fake_xml[] =
    "<node>"
    " <interface name='org.ofono.Manager'>"
    "  <method name='GetModems'><arg type='a(oa{sv})' direction='out'/></method>"
    " </interface>"
    " <interface name='org.ofono.Modem'>"
    "  <method name='GetProperties'><arg type='a{sv}' direction='out'/></method>"
    " </interface>"
    " <interface name='org.ofono.SimManager'>"
    "  <method name='GetProperties'><arg type='a{sv}' direction='out'/></method>"
    " </interface>"
    " <interface name='org.ofono.SimAuthentication'>"
    "  <method name='GetApplications'><arg type='a{oa{sv}}' direction='out'/></method>"
    " </interface>"
    "</node>";

static const FakeModem *modem_at(const char *path)
{
    for (int i = 0; i < n_modems; i++)
        if (!g_strcmp0(modems[i].path, path))
            return &modems[i];
    return NULL;
}

static GVariant *get_modems(void)
{
    GVariantBuilder b;

    g_variant_builder_init(&b, G_VARIANT_TYPE("a(oa{sv})"));
    for (int i = 0; i < n_modems; i++) {
        GVariantBuilder p;

        g_variant_builder_init(&p, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&p, "{sv}", "Powered", g_variant_new_boolean(modems[i].powered));
        g_variant_builder_add(&p, "{sv}", "Online", g_variant_new_boolean(modems[i].online));
        g_variant_builder_add(&b, "(o@a{sv})", modems[i].path, g_variant_builder_end(&p));
    }
    return g_variant_new("(a(oa{sv}))", &b);
}

static GVariant *sim_props(const FakeModem *m)
{
    GVariantBuilder p;

    g_variant_builder_init(&p, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&p, "{sv}", "Present", g_variant_new_boolean(m->present));
    /* as told, even what oFono would not say, so each check is seen */
    if (m->imsi)
        g_variant_builder_add(&p, "{sv}", "SubscriberIdentity", g_variant_new_string(m->imsi));
    if (m->mcc)
        g_variant_builder_add(&p, "{sv}", "MobileCountryCode", g_variant_new_string(m->mcc));
    if (m->mnc)
        g_variant_builder_add(&p, "{sv}", "MobileNetworkCode", g_variant_new_string(m->mnc));
    return g_variant_new("(a{sv})", &p);
}

static GVariant *modem_props(void)
{
    GVariantBuilder p;

    g_variant_builder_init(&p, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&p, "{sv}", "Serial", g_variant_new_string("356938035643809"));
    return g_variant_new("(a{sv})", &p);
}

static GVariant *applications(const char *path)
{
    GVariantBuilder b, p;
    g_autofree char *app = g_strdup_printf("%s/usim", path);

    g_variant_builder_init(&b, G_VARIANT_TYPE("a{oa{sv}}"));
    g_variant_builder_init(&p, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&p, "{sv}", "Type", g_variant_new_string("Umts"));
    g_variant_builder_add(&b, "{o@a{sv}}", app, g_variant_builder_end(&p));
    return g_variant_new("(a{oa{sv}})", &b);
}

static void fake_method(GDBusConnection *c, const char *sender, const char *path,
                        const char *iface, const char *method, GVariant *params,
                        GDBusMethodInvocation *inv, gpointer data)
{
    const FakeModem *m;
    GVariant *r = NULL;

    (void)c; (void)sender; (void)method; (void)params; (void)data;
    g_mutex_lock(&lock);
    m = modem_at(path);
    if (!g_strcmp0(iface, "org.ofono.Manager"))
        r = get_modems();
    else if (m && !g_strcmp0(iface, "org.ofono.SimManager"))
        r = sim_props(m);
    else if (m && !g_strcmp0(iface, "org.ofono.Modem"))
        r = modem_props();
    else if (m && !g_strcmp0(iface, "org.ofono.SimAuthentication"))
        r = applications(path);
    g_mutex_unlock(&lock);
    if (r)
        g_dbus_method_invocation_return_value(inv, r);
    else
        g_dbus_method_invocation_return_dbus_error(inv, "org.ofono.Error.Failed",
                                                   "no such modem");
}

static const GDBusInterfaceVTable fake_vtable = { fake_method, NULL, NULL, { 0 } };

static gpointer fake_main(gpointer data)
{
    GMainContext *ctx = g_main_context_new();
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(fake_xml, NULL);
    const char *paths[] = { "/", "/ril_0", "/ril_1" };
    GError *error = NULL;
    GVariant *r;

    (void)data;
    g_main_context_push_thread_default(ctx);
    fake_conn = g_dbus_connection_new_for_address_sync(
        g_test_dbus_get_bus_address(test_bus),
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);
    g_assert_no_error(error);
    for (gsize i = 0; i < G_N_ELEMENTS(paths); i++)
        for (int j = 0; info->interfaces[j]; j++) {
            /* the Manager is on /, the rest on the modems */
            if ((i == 0) != (j == 0))
                continue;
            g_dbus_connection_register_object(fake_conn, paths[i], info->interfaces[j],
                                              &fake_vtable, NULL, NULL, &error);
            g_assert_no_error(error);
        }
    g_dbus_node_info_unref(info);
    r = g_dbus_connection_call_sync(fake_conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                    "org.freedesktop.DBus", "RequestName",
                                    g_variant_new("(su)", "org.ofono", 0),
                                    G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE,
                                    -1, NULL, &error);
    g_assert_no_error(error);
    g_variant_unref(r);
    fake_loop = g_main_loop_new(ctx, FALSE);
    g_mutex_lock(&lock);
    fake_ready = TRUE;
    g_cond_signal(&ready_cond);
    g_mutex_unlock(&lock);
    g_main_loop_run(fake_loop);
    g_main_loop_unref(fake_loop);
    g_dbus_connection_close_sync(fake_conn, NULL, NULL);
    g_object_unref(fake_conn);
    g_main_context_pop_thread_default(ctx);
    g_main_context_unref(ctx);
    return NULL;
}

static void set_modems(const FakeModem *m, int n)
{
    g_mutex_lock(&lock);
    memcpy(modems, m, (gsize)n * sizeof(*m));
    n_modems = n;
    g_mutex_unlock(&lock);
}

static GDBusConnection *client(void)
{
    GError *error = NULL;
    GDBusConnection *c = g_dbus_connection_new_for_address_sync(
        g_test_dbus_get_bus_address(test_bus),
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);

    g_assert_no_error(error);
    return c;
}

/* --------------------------------------------------------- modem choice */

static void test_online_modem(void)
{
    const FakeModem m[] = { { "/ril_0", TRUE, TRUE, TRUE, "001010123456789", "001", "01" } };
    GDBusConnection *bus = client();
    GError *error = NULL;
    ImsSim *sim;

    set_modems(m, 1);
    sim = ims_sim_read(bus, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(sim->modem, ==, "/ril_0");
    g_assert_cmpstr(sim->imsi, ==, "001010123456789");
    g_assert_cmpstr(sim->usim, ==, "/ril_0/usim");
    ims_sim_free(sim);
    g_object_unref(bus);
}

/* airplane mode: the radio is off, the SIM still answers */
static void test_airplane_modem(void)
{
    const FakeModem m[] = { { "/ril_0", TRUE, FALSE, TRUE, "001010123456789", "001", "01" } };
    GDBusConnection *bus = client();
    GError *error = NULL;
    ImsSim *sim;

    set_modems(m, 1);
    sim = ims_sim_read(bus, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(sim->modem, ==, "/ril_0");
    g_assert_cmpstr(sim->mnc, ==, "01");
    ims_sim_free(sim);
    g_object_unref(bus);
}

/* the first powered modem with a ready SIM, as luneos-vowifi picks it */
static void test_skips_unusable(void)
{
    const FakeModem off[] = {
        { "/ril_0", FALSE, FALSE, TRUE, "001010123456789", "001", "01" },   /* not powered */
        { "/ril_1", TRUE, FALSE, TRUE, "001010987654321", "001", "01" },
    };
    const FakeModem nosim[] = {
        { "/ril_0", TRUE, TRUE, FALSE, NULL, NULL, NULL },             /* no SIM */
        { "/ril_1", TRUE, FALSE, TRUE, "001010987654321", "001", "01" },
    };
    const FakeModem unread[] = {
        { "/ril_0", TRUE, TRUE, TRUE, NULL, NULL, NULL },              /* SIM not read */
        { "/ril_1", TRUE, TRUE, TRUE, "001010987654321", "001", "01" },
    };
    const FakeModem gone[] = {
        { "/ril_0", TRUE, TRUE, FALSE, "001010123456789", "001", "01" }, /* Present false */
        { "/ril_1", TRUE, TRUE, TRUE, "001010987654321", "001", "01" },
    };
    const FakeModem no_imsi[] = {
        { "/ril_0", TRUE, TRUE, TRUE, NULL, "001", "01" },             /* IMSI not yet */
        { "/ril_1", TRUE, TRUE, TRUE, "001010987654321", "001", "01" },
    };
    const FakeModem no_mcc[] = {
        { "/ril_0", TRUE, TRUE, TRUE, "001010123456789", NULL, "01" },  /* MCC not yet */
        { "/ril_1", TRUE, TRUE, TRUE, "001010987654321", "001", "01" },
    };
    const FakeModem no_mnc[] = {
        { "/ril_0", TRUE, TRUE, TRUE, "001010123456789", "001", NULL }, /* MNC not yet */
        { "/ril_1", TRUE, TRUE, TRUE, "001010987654321", "001", "01" },
    };
    const FakeModem *sets[] = { off, nosim, unread, gone, no_imsi, no_mcc, no_mnc };
    GDBusConnection *bus = client();

    for (gsize i = 0; i < G_N_ELEMENTS(sets); i++) {
        GError *error = NULL;
        ImsSim *sim;

        set_modems(sets[i], 2);
        sim = ims_sim_read(bus, NULL, &error);
        g_assert_no_error(error);
        g_assert_cmpstr(sim->modem, ==, "/ril_1");
        g_assert_cmpstr(sim->imsi, ==, "001010987654321");
        ims_sim_free(sim);
    }
    g_object_unref(bus);
}

static void test_no_usable_modem(void)
{
    const FakeModem m[] = {
        { "/ril_0", FALSE, FALSE, TRUE, "001010123456789", "001", "01" },
        { "/ril_1", TRUE, TRUE, FALSE, NULL, NULL, NULL },
    };
    GDBusConnection *bus = client();
    GError *error = NULL;

    set_modems(m, 2);
    g_assert_null(ims_sim_read(bus, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
    g_assert_cmpstr(error->message, ==, "no powered modem with a ready SIM");
    g_clear_error(&error);

    set_modems(m, 0);
    g_assert_null(ims_sim_read(bus, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
    g_clear_error(&error);
    g_object_unref(bus);
}

int main(int argc, char **argv)
{
    int rc;

    g_test_init(&argc, &argv, NULL);
    test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(test_bus);
    fake_thread = g_thread_new("fake-ofono", fake_main, NULL);
    g_mutex_lock(&lock);
    while (!fake_ready)
        g_cond_wait(&ready_cond, &lock);
    g_mutex_unlock(&lock);

    g_test_add_func("/ofono/online-modem", test_online_modem);
    g_test_add_func("/ofono/airplane-modem", test_airplane_modem);
    g_test_add_func("/ofono/skips-unusable", test_skips_unusable);
    g_test_add_func("/ofono/no-usable-modem", test_no_usable_modem);
    rc = g_test_run();

    g_main_loop_quit(fake_loop);
    g_thread_join(fake_thread);
    g_test_dbus_down(test_bus);
    g_object_unref(test_bus);
    return rc;
}
