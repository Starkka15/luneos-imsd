/*
 * ofono-binder-plugin extension for luneos-imsd
 *
 * For phones whose modem does no IMS: VoLTE/VoWiFi calls are handled by
 * luneos-imsd on the host, and this extension shows them to oFono as the
 * modem's own IMS calls, so the phone app treats them like any cellular
 * call. Enabled in binder.conf with "extPlugin = imsd".
 *
 * IMS counts as registered (and dials go here) only while luneos-imsd is
 * registered with voice; otherwise oFono uses the modem's CS calls. The
 * registration's technology is imsd's bearer: IWLAN over the ePDG,
 * CELLULAR over the LTE IMS PDN.
 *
 * SMS go over IMS too while it is registered, if luneos-imsd runs with
 * --sms; where it cannot take one, oFono sends it over CS instead.
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include <binder_ext_call_impl.h>
#include <binder_ext_ims_impl.h>
#include <binder_ext_plugin_impl.h>
#include <binder_ext_slot_impl.h>
#include <binder_ext_sms_impl.h>

#include <gio/gio.h>
#include <string.h>

#include <ofono/log.h>
#include <ofono/plugin.h>
#include <ofono/version.h>

#define IMSD_NAME "org.webosports.Ims"
#define IMSD_PATH "/org/webosports/Ims"
#define IMSD_REG "org.webosports.Ims.Registration"
#define IMSD_CALLS "org.webosports.Ims.Calls"
#define IMSD_SMS "org.webosports.Ims.Sms"
#define CALL_TIMEOUT_MS 30000

static const char imsd_plugin_name[] = "imsd";

/* ======================================================= the connection */

/* One object follows luneos-imsd and serves both the IMS and the call
 * interfaces of the slot. */
typedef struct imsd_link {
    GDBusConnection *bus;
    guint watch;
    guint sub_props, sub_calls_changed, sub_disc, sub_ring, sub_remote_held, sub_sms_in,
          sub_sms_report;
    gboolean present;
    gboolean registered;
    gboolean voice;
    gboolean cellular;                  /* imsd's Bearer is "cellular" */
    gboolean resync;                    /* technology shown as unknown, briefly */
    GPtrArray *calls;                   /* BinderExtCallInfo*, NULL-terminated */
    GObject *ims;                       /* ImsdIms, not referenced */
    GObject *call;                      /* ImsdCall, not referenced */
    GObject *sms;                       /* ImsdSms, not referenced */
    GQueue sms_in;                      /* imsd's tokens of messages oFono has */
    GHashTable *sms_reports;            /* TP-MR => token of a status report */
} ImsdLink;

/* every call to imsd goes through here (a test listens in) */
static void imsd_bus_call_real(GDBusConnection *bus, const char *iface, const char *method,
                               GVariant *args, const GVariantType *reply,
                               GCancellable *cancel, GAsyncReadyCallback cb, gpointer data)
{
    g_dbus_connection_call(bus, IMSD_NAME, IMSD_PATH, iface, method, args, reply,
                           G_DBUS_CALL_FLAGS_NONE, CALL_TIMEOUT_MS, cancel, cb, data);
}

static void (*imsd_bus_call)(GDBusConnection *bus, const char *iface, const char *method,
                             GVariant *args, const GVariantType *reply,
                             GCancellable *cancel, GAsyncReadyCallback cb,
                             gpointer data) = imsd_bus_call_real;

static void imsd_ims_changed(GObject *ims);
static void imsd_call_changed(GObject *call);
static void imsd_call_disconnected(GObject *call, guint id, BINDER_EXT_CALL_DISCONNECT_REASON r);
static void imsd_call_ring(GObject *call);
static void imsd_call_remote_held(GObject *call, const ImsdLink *link, guint id,
                                  gboolean held);
static void imsd_sms_incoming(GObject *sms, const guint8 *pdu, gsize len);
static void imsd_sms_report(GObject *sms, const guint8 *pdu, gsize len, guint msg_ref);

static void imsd_info_free(gpointer p)
{
    BinderExtCallInfo *ci = p;

    if (!ci)
        return;
    g_free((char *)ci->number);
    g_free((char *)ci->name);
    g_free(ci);
}

static BINDER_EXT_CALL_STATE imsd_state(const char *s)
{
    if (!g_strcmp0(s, "active"))
        return BINDER_EXT_CALL_STATE_ACTIVE;
    if (!g_strcmp0(s, "held"))
        return BINDER_EXT_CALL_STATE_HOLDING;
    if (!g_strcmp0(s, "dialing"))
        return BINDER_EXT_CALL_STATE_DIALING;
    if (!g_strcmp0(s, "alerting"))
        return BINDER_EXT_CALL_STATE_ALERTING;
    if (!g_strcmp0(s, "incoming"))
        return BINDER_EXT_CALL_STATE_INCOMING;
    if (!g_strcmp0(s, "waiting"))
        return BINDER_EXT_CALL_STATE_WAITING;
    return BINDER_EXT_CALL_STATE_INVALID;
}

static void imsd_link_set_calls(ImsdLink *link, GVariant *list)
{
    GVariantIter it;
    guint id;
    const char *state, *number, *name;
    gboolean incoming, mpty;

    g_ptr_array_set_size(link->calls, 0);
    if (list) {
        g_variant_iter_init(&it, list);
        while (g_variant_iter_next(&it, "(u&sb&s&sb)", &id, &state, &incoming,
                                   &number, &name, &mpty)) {
            BinderExtCallInfo *ci = g_new0(BinderExtCallInfo, 1);

            ci->call_id = id;
            ci->type = BINDER_EXT_CALL_TYPE_VOICE;
            ci->state = imsd_state(state);
            /* No BINDER_EXT_CALL_FLAG_MPTY for a conference's parties:
             * ofono-binder-plugin hides MPTY calls from oFono, which then
             * takes them as ended, and oFono keeps its own multiparty
             * list from the calls active or held when CreateMultiparty
             * completes. The parties stay plain live calls. */
            (void)mpty;
            ci->flags = BINDER_EXT_CALL_FLAG_IMS |
                        (incoming ? BINDER_EXT_CALL_FLAG_INCOMING : 0);
            ci->toa = number[0] == '+' ? BINDER_EXT_TOA_INTERNATIONAL
                                       : BINDER_EXT_TOA_LOCAL;
            /* oFono wants the number without the plus for international */
            ci->number = g_strdup(number[0] == '+' ? number + 1 : number);
            ci->name = g_strdup(name);
            g_ptr_array_add(link->calls, ci);
        }
    }
    g_ptr_array_add(link->calls, NULL);
}

/* what oFono is told: registered for voice and over which bearer */
static BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY imsd_link_technology(ImsdLink *link)
{
    if (!link->present || !link->registered || !link->voice || link->resync)
        return BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_UNKNOWN;
    return link->cellular ? BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_CELLULAR
                          : BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_IWLAN;
}

static void imsd_link_update_reg(ImsdLink *link, GVariant *props)
{
    GVariantIter it;
    const char *key;
    GVariant *v;
    BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY old = imsd_link_technology(link);

    g_variant_iter_init(&it, props);
    while (g_variant_iter_next(&it, "{&sv}", &key, &v)) {
        if (!strcmp(key, "State"))
            link->registered = !g_strcmp0(g_variant_get_string(v, NULL), "registered");
        else if (!strcmp(key, "Voice"))
            link->voice = g_variant_get_boolean(v);
        else if (!strcmp(key, "Bearer"))
            link->cellular = !g_strcmp0(g_variant_get_string(v, NULL), "cellular");
        g_variant_unref(v);
    }
    /* the state signal: binder_ims_reg reads the state and the technology */
    if (old != imsd_link_technology(link)) {
        DBG("imsd %s", link->registered && link->voice ?
            (link->cellular ? "registered for voice over LTE" :
                              "registered for voice over Wi-Fi") :
            "not registered for voice");
        if (link->ims)
            imsd_ims_changed(link->ims);
    }
}

static void imsd_got_props(GObject *src, GAsyncResult *res, gpointer data)
{
    ImsdLink *link = data;
    GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);

    if (r) {
        GVariant *props = g_variant_get_child_value(r, 0);

        imsd_link_update_reg(link, props);
        g_variant_unref(props);
        g_variant_unref(r);
    }
}

static void imsd_got_calls(GObject *src, GAsyncResult *res, gpointer data)
{
    ImsdLink *link = data;
    GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);

    if (r) {
        GVariant *list = g_variant_get_child_value(r, 0);

        imsd_link_set_calls(link, list);
        g_variant_unref(list);
        g_variant_unref(r);
        if (link->call)
            imsd_call_changed(link->call);
    }
}

/* the acknowledgement, which nobody waits for */
static void imsd_sms_acked(GObject *src, GAsyncResult *res, gpointer data)
{
    GError *e = NULL;
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);

    (void)data;
    if (v)
        g_variant_unref(v);
    if (e) {
        ofono_warn("imsd: SMS acknowledgement: %s", e->message);
        g_error_free(e);
    }
}

static void imsd_link_sms_ack(ImsdLink *link, guint token, gboolean ok)
{
    if (link->bus && link->present)
        imsd_bus_call(link->bus, IMSD_SMS, "AckSms", g_variant_new("(ub)", token, ok),
                      NULL, NULL, imsd_sms_acked, NULL);
}

/* a message or status report from imsd: oFono acknowledges messages in
 * the order they came (ack_incoming), reports by their TP-MR */
static void imsd_link_sms_in(ImsdLink *link, gboolean report, guint token,
                             const guint8 *pdu, gsize len)
{
    gsize sca = len ? (gsize)pdu[0] + 1 : 0;

    if (!link->sms || len < sca + 2) {
        /* nobody to take it, or no TPDU: refused, the SC tries again */
        ofono_warn("imsd: SMS %s dropped", report ? "status report" : "message");
        imsd_link_sms_ack(link, token, FALSE);
        return;
    }
    if (report) {
        guint mr = pdu[sca + 1];       /* TP-MR, after the first octet */
        guint old = GPOINTER_TO_UINT(g_hash_table_lookup(link->sms_reports,
                                                         GUINT_TO_POINTER(mr)));

        if (old)                        /* never answered: let it go */
            imsd_link_sms_ack(link, old, TRUE);
        g_hash_table_insert(link->sms_reports, GUINT_TO_POINTER(mr), GUINT_TO_POINTER(token));
        imsd_sms_report(link->sms, pdu, len, mr);
    } else {
        g_queue_push_tail(&link->sms_in, GUINT_TO_POINTER(token));
        imsd_sms_incoming(link->sms, pdu, len);
    }
}

static void imsd_signal(GDBusConnection *c, const char *sender, const char *path,
                        const char *iface, const char *signal, GVariant *params,
                        gpointer data)
{
    ImsdLink *link = data;

    (void)c; (void)sender; (void)path;
    if (!strcmp(iface, "org.freedesktop.DBus.Properties")) {
        const char *which;
        GVariant *changed = NULL;

        g_variant_get(params, "(&s@a{sv}@as)", &which, &changed, NULL);
        if (!strcmp(which, IMSD_REG))
            imsd_link_update_reg(link, changed);
        g_variant_unref(changed);
    } else if (!strcmp(signal, "CallsChanged")) {
        GVariant *list = g_variant_get_child_value(params, 0);

        imsd_link_set_calls(link, list);
        g_variant_unref(list);
        if (link->call)
            imsd_call_changed(link->call);
    } else if (!strcmp(signal, "Disconnected")) {
        guint id;
        const char *why;

        g_variant_get(params, "(u&s)", &id, &why);
        if (link->call)
            imsd_call_disconnected(link->call, id,
                !strcmp(why, "local") ? BINDER_EXT_CALL_DISCONNECT_LOCAL :
                !strcmp(why, "remote") ? BINDER_EXT_CALL_DISCONNECT_REMOTE :
                BINDER_EXT_CALL_DISCONNECT_ERROR);
    } else if (!strcmp(signal, "Ring")) {
        if (link->call)
            imsd_call_ring(link->call);
    } else if (!strcmp(signal, "RemoteHeld")) {
        guint id;
        gboolean held;

        g_variant_get(params, "(ub)", &id, &held);
        if (link->call)
            imsd_call_remote_held(link->call, link, id, held);
    } else if (!strcmp(signal, "IncomingSms") || !strcmp(signal, "StatusReport")) {
        guint token;
        GVariant *v = NULL;
        gsize len = 0;
        const guint8 *pdu;

        g_variant_get(params, "(u@ay)", &token, &v);
        pdu = g_variant_get_fixed_array(v, &len, 1);
        imsd_link_sms_in(link, !strcmp(signal, "StatusReport"), token, pdu, len);
        g_variant_unref(v);
    }
}

static void imsd_appeared(GDBusConnection *c, const char *name, const char *owner,
                          gpointer data)
{
    ImsdLink *link = data;

    (void)name; (void)owner;
    DBG("%s", "luneos-imsd is up");
    link->present = TRUE;
    g_dbus_connection_call(c, IMSD_NAME, IMSD_PATH, "org.freedesktop.DBus.Properties",
                           "GetAll", g_variant_new("(s)", IMSD_REG),
                           G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, -1,
                           NULL, imsd_got_props, link);
    g_dbus_connection_call(c, IMSD_NAME, IMSD_PATH, IMSD_CALLS, "GetCalls", NULL,
                           G_VARIANT_TYPE("(a(usbssb))"), G_DBUS_CALL_FLAGS_NONE, -1,
                           NULL, imsd_got_calls, link);
}

static void imsd_vanished(GDBusConnection *c, const char *name, gpointer data)
{
    ImsdLink *link = data;
    gboolean had_calls = link->calls->len > 1;

    (void)c; (void)name;
    if (!link->present)
        return;
    DBG("%s", "luneos-imsd is gone");
    link->present = FALSE;
    link->registered = link->voice = link->cellular = FALSE;
    /* its tokens went with it */
    g_queue_clear(&link->sms_in);
    g_hash_table_remove_all(link->sms_reports);
    if (link->ims)
        imsd_ims_changed(link->ims);
    if (had_calls) {
        for (guint i = 0; i + 1 < link->calls->len; i++) {
            BinderExtCallInfo *ci = g_ptr_array_index(link->calls, i);

            if (link->call)
                imsd_call_disconnected(link->call, ci->call_id,
                                       BINDER_EXT_CALL_DISCONNECT_ERROR);
        }
        imsd_link_set_calls(link, NULL);
        if (link->call)
            imsd_call_changed(link->call);
    }
}

/* a link with no bus yet */
static ImsdLink *imsd_link_alloc(void)
{
    ImsdLink *link = g_new0(ImsdLink, 1);

    link->calls = g_ptr_array_new_with_free_func(imsd_info_free);
    g_ptr_array_add(link->calls, NULL);
    g_queue_init(&link->sms_in);
    link->sms_reports = g_hash_table_new(g_direct_hash, g_direct_equal);
    return link;
}

static ImsdLink *imsd_link_new(void)
{
    ImsdLink *link = imsd_link_alloc();
    GError *e = NULL;

    link->bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &e);
    if (!link->bus) {
        ofono_error("imsd: system bus: %s", e->message);
        g_error_free(e);
        return link;
    }
    link->sub_props = g_dbus_connection_signal_subscribe(link->bus, IMSD_NAME,
        "org.freedesktop.DBus.Properties", "PropertiesChanged", IMSD_PATH, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, imsd_signal, link, NULL);
    link->sub_calls_changed = g_dbus_connection_signal_subscribe(link->bus, IMSD_NAME,
        IMSD_CALLS, "CallsChanged", IMSD_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        imsd_signal, link, NULL);
    link->sub_disc = g_dbus_connection_signal_subscribe(link->bus, IMSD_NAME,
        IMSD_CALLS, "Disconnected", IMSD_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        imsd_signal, link, NULL);
    link->sub_sms_in = g_dbus_connection_signal_subscribe(link->bus, IMSD_NAME,
        IMSD_SMS, "IncomingSms", IMSD_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        imsd_signal, link, NULL);
    link->sub_sms_report = g_dbus_connection_signal_subscribe(link->bus, IMSD_NAME,
        IMSD_SMS, "StatusReport", IMSD_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        imsd_signal, link, NULL);
    link->sub_ring = g_dbus_connection_signal_subscribe(link->bus, IMSD_NAME,
        IMSD_CALLS, "Ring", IMSD_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        imsd_signal, link, NULL);
    link->sub_remote_held = g_dbus_connection_signal_subscribe(link->bus, IMSD_NAME,
        IMSD_CALLS, "RemoteHeld", IMSD_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        imsd_signal, link, NULL);
    link->watch = g_bus_watch_name_on_connection(link->bus, IMSD_NAME,
        G_BUS_NAME_WATCHER_FLAGS_NONE, imsd_appeared, imsd_vanished, link, NULL);
    return link;
}

static void imsd_link_free(ImsdLink *link)
{
    if (link->bus) {
        g_bus_unwatch_name(link->watch);
        g_dbus_connection_signal_unsubscribe(link->bus, link->sub_props);
        g_dbus_connection_signal_unsubscribe(link->bus, link->sub_calls_changed);
        g_dbus_connection_signal_unsubscribe(link->bus, link->sub_disc);
        g_dbus_connection_signal_unsubscribe(link->bus, link->sub_ring);
        g_dbus_connection_signal_unsubscribe(link->bus, link->sub_remote_held);
        g_dbus_connection_signal_unsubscribe(link->bus, link->sub_sms_in);
        g_dbus_connection_signal_unsubscribe(link->bus, link->sub_sms_report);
        g_object_unref(link->bus);
    }
    g_ptr_array_free(link->calls, TRUE);
    g_queue_clear(&link->sms_in);
    g_hash_table_destroy(link->sms_reports);
    g_free(link);
}

/* ============================================================== IMS */

typedef GObjectClass ImsdImsClass;
typedef struct imsd_ims {
    GObject parent;
    ImsdLink *link;
} ImsdIms;

static void imsd_ims_iface_init(BinderExtImsInterface *iface);
GType imsd_ims_get_type(void) G_GNUC_INTERNAL;
G_DEFINE_TYPE_WITH_CODE(ImsdIms, imsd_ims, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(BINDER_EXT_TYPE_IMS, imsd_ims_iface_init))
#define IMSD_IMS(obj) G_TYPE_CHECK_INSTANCE_CAST(obj, imsd_ims_get_type(), ImsdIms)

enum { IMS_SIGNAL_STATE, IMS_SIGNAL_COUNT };
static guint imsd_ims_signals[IMS_SIGNAL_COUNT];

static void imsd_ims_changed(GObject *ims)
{
    g_signal_emit(ims, imsd_ims_signals[IMS_SIGNAL_STATE], 0);
}

static BINDER_EXT_IMS_STATE imsd_ims_get_state(BinderExtIms *ext)
{
    ImsdLink *link = IMSD_IMS(ext)->link;

    if (!link->present)
        return BINDER_EXT_IMS_STATE_NOT_REGISTERED;
    return link->registered && link->voice ? BINDER_EXT_IMS_STATE_REGISTERED
                                           : BINDER_EXT_IMS_STATE_NOT_REGISTERED;
}

static BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY
imsd_ims_get_registration_technology(BinderExtIms *ext)
{
    return imsd_link_technology(IMSD_IMS(ext)->link);
}

typedef struct {
    BinderExtIms *ext;
    BINDER_EXT_IMS_REGISTRATION registration;
    BinderExtImsResultFunc complete;
    GDestroyNotify destroy;
    void *user_data;
} ImsdImsDone;

/* oFono's IMS atom asks to register once it is up (binder_ims_start).
 * binder_ims passes the registration technology on to it only when
 * binder_ims_reg sees the technology change, and binder_ims_reg read it
 * when it was made, before the atom: with imsd registered already (oFono
 * restarted), the atom kept "unknown" and a Wi-Fi call showed as VoLTE.
 * The technology is announced as unknown and then as it is, so it changes
 * once the atom is there; the registration itself stays as it is. */
static void imsd_ims_resync(GObject *ims, ImsdLink *link)
{
    if (imsd_link_technology(link) == BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_UNKNOWN)
        return;
    link->resync = TRUE;
    imsd_ims_changed(ims);
    link->resync = FALSE;
    imsd_ims_changed(ims);
}

static gboolean imsd_ims_complete(gpointer data)
{
    ImsdImsDone *d = data;

    if (d->complete)
        d->complete(d->ext, BINDER_EXT_IMS_RESULT_OK, d->user_data);
    if (d->registration == BINDER_EXT_IMS_REGISTRATION_ON && IMSD_IMS(d->ext)->link)
        imsd_ims_resync(G_OBJECT(d->ext), IMSD_IMS(d->ext)->link);
    return G_SOURCE_REMOVE;
}

/* the source's destroy notify: after completion or on cancel */
static void imsd_ims_done_free(gpointer data)
{
    ImsdImsDone *d = data;

    if (d->destroy)
        d->destroy(d->user_data);
    g_object_unref(d->ext);
    g_free(d);
}

/* luneos-imsd registers whenever its tunnel is up; the switch is a no-op */
static guint imsd_ims_set_registration(BinderExtIms *ext,
                                       BINDER_EXT_IMS_REGISTRATION registration,
                                       BinderExtImsResultFunc complete,
                                       GDestroyNotify destroy, void *user_data)
{
    ImsdImsDone *d = g_new0(ImsdImsDone, 1);

    d->ext = g_object_ref(ext);
    d->registration = registration;
    d->complete = complete;
    d->destroy = destroy;
    d->user_data = user_data;
    return g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, imsd_ims_complete, d,
                           imsd_ims_done_free);
}

static void imsd_ims_cancel(BinderExtIms *ext, guint id)
{
    (void)ext;
    /* an idle source not run yet: removing it frees it without completing */
    if (id)
        g_source_remove(id);
}

static gulong imsd_ims_add_state_handler(BinderExtIms *ext, BinderExtImsFunc handler,
                                         void *user_data)
{
    return G_LIKELY(handler) ? g_signal_connect(ext, "imsd-ims-state",
                                                G_CALLBACK(handler), user_data) : 0;
}

static void imsd_ims_remove_handler(BinderExtIms *ext, gulong id)
{
    if (G_LIKELY(id))
        g_signal_handler_disconnect(ext, id);
}

static void imsd_ims_iface_init(BinderExtImsInterface *iface)
{
    /* binder_ims_reg takes oFono's IMS capabilities from these flags, and
     * binder_sms sends over the SMS extension only when SMS is among them */
    iface->flags |= BINDER_EXT_IMS_INTERFACE_FLAG_VOICE_SUPPORT |
                    BINDER_EXT_IMS_INTERFACE_FLAG_SMS_SUPPORT;
    iface->version = BINDER_EXT_IMS_INTERFACE_VERSION;
    iface->get_state = imsd_ims_get_state;
    iface->get_registration_technology = imsd_ims_get_registration_technology;
    iface->set_registration = imsd_ims_set_registration;
    iface->cancel = imsd_ims_cancel;
    iface->add_state_handler = imsd_ims_add_state_handler;
    iface->remove_handler = imsd_ims_remove_handler;
}

static void imsd_ims_init(ImsdIms *self)
{
    (void)self;
}

static void imsd_ims_class_init(ImsdImsClass *klass)
{
    imsd_ims_signals[IMS_SIGNAL_STATE] = g_signal_new("imsd-ims-state",
        G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL,
        G_TYPE_NONE, 0);
}

/* ============================================================ calls */

typedef GObjectClass ImsdCallClass;
typedef struct imsd_call {
    GObject parent;
    ImsdLink *link;
    GHashTable *requests;               /* id => ImsdCallReq */
    guint last_id;
} ImsdCall;

static void imsd_call_iface_init(BinderExtCallInterface *iface);
GType imsd_call_get_type(void) G_GNUC_INTERNAL;
G_DEFINE_TYPE_WITH_CODE(ImsdCall, imsd_call, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(BINDER_EXT_TYPE_CALL, imsd_call_iface_init))
#define IMSD_CALL(obj) G_TYPE_CHECK_INSTANCE_CAST(obj, imsd_call_get_type(), ImsdCall)

enum {
    CALL_SIGNAL_CHANGED,
    CALL_SIGNAL_DISCONNECTED,
    CALL_SIGNAL_RING,
    CALL_SIGNAL_SSN,
    CALL_SIGNAL_COUNT
};
static guint imsd_call_signals[CALL_SIGNAL_COUNT];

static void imsd_call_changed(GObject *call)
{
    g_signal_emit(call, imsd_call_signals[CALL_SIGNAL_CHANGED], 0);
}

static void imsd_call_disconnected(GObject *call, guint id,
                                   BINDER_EXT_CALL_DISCONNECT_REASON reason)
{
    g_signal_emit(call, imsd_call_signals[CALL_SIGNAL_DISCONNECTED], 0, id, reason);
}

static void imsd_call_ring(GObject *call)
{
    g_signal_emit(call, imsd_call_signals[CALL_SIGNAL_RING], 0);
}

/* The far end held or resumed call id: a supplementary service
 * notification, MT code 2 (held) or 3 (retrieved), which
 * ofono-binder-plugin hands to ofono_voicecall_ssn_mt_notify() and oFono
 * shows as the call's RemoteHeld. call_id (call interface version 2) names
 * the call, our ids are oFono's; the plugin passes it to oFono, which
 * finds the call among several. Built against version 1 there is no
 * call_id, the plugin passes 0, and oFono applies it only while it has a
 * single call. A call imsd no longer lists is not reported: with id 0
 * oFono would put it on whatever call it has. */
static void imsd_call_remote_held(GObject *call, const ImsdLink *link, guint id,
                                  gboolean held)
{
    for (guint i = 0; i + 1 < link->calls->len; i++) {
        const BinderExtCallInfo *ci = g_ptr_array_index(link->calls, i);
        BinderExtCallSuppSvcNotify ssn = {
            .mt = TRUE,
            .code = held ? 2 : 3,      /* TS 27.007 +CSSU */
            .index = 0,                /* no closed user group */
#if BINDER_EXT_CALL_INTERFACE_VERSION >= 2
            .call_id = id,
#endif
        };

        if (ci->call_id != id)
            continue;
        ssn.type = ci->toa;
        ssn.number = ci->number;
        g_signal_emit(call, imsd_call_signals[CALL_SIGNAL_SSN], 0, &ssn);
        return;
    }
    ofono_warn("imsd: remote hold of unknown call %u dropped", id);
}

typedef struct {
    ImsdCall *self;
    guint id;
    gboolean conference;               /* CreateMultiparty */
    GCancellable *cancel;
    BinderExtCallResultFunc complete;
    GDestroyNotify destroy;
    void *user_data;
} ImsdCallReq;

static void imsd_call_req_free(gpointer p)
{
    ImsdCallReq *r = p;

    if (r->destroy)
        r->destroy(r->user_data);
    g_object_unref(r->cancel);
    g_free(r);
}

/* the calls oFono would put in a multiparty call: active or held */
static guint imsd_link_calls_up(const ImsdLink *link)
{
    guint n = 0;

    for (guint i = 0; i + 1 < link->calls->len; i++) {
        const BinderExtCallInfo *ci = g_ptr_array_index(link->calls, i);

        if (ci->state == BINDER_EXT_CALL_STATE_ACTIVE ||
            ci->state == BINDER_EXT_CALL_STATE_HOLDING)
            n++;
    }
    return n;
}

/* what a request's reply means to oFono. A conference only succeeds with
 * two calls up: oFono builds its multiparty call from them, and with fewer
 * it logs "size is less than 2 panic!" and goes on with a broken list. */
static BINDER_EXT_CALL_RESULT imsd_call_result(const ImsdLink *link, gboolean conference,
                                               gboolean ok)
{
    if (ok && conference && imsd_link_calls_up(link) < 2) {
        ofono_warn("imsd: conference merged, but %u call(s) up; failing it",
                   imsd_link_calls_up(link));
        ok = FALSE;
    }
    return ok ? BINDER_EXT_CALL_RESULT_OK : BINDER_EXT_CALL_RESULT_ERROR;
}

static void imsd_call_done(GObject *src, GAsyncResult *res, gpointer data)
{
    ImsdCallReq *r = data;
    GError *e = NULL;
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);

    if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        /* cancelled: the table no longer holds it */
        g_error_free(e);
        imsd_call_req_free(r);
        return;
    }
    if (e) {
        ofono_warn("imsd: %s", e->message);
        g_error_free(e);
    }
    if (v)
        g_variant_unref(v);
    if (r->complete)
        r->complete(BINDER_EXT_CALL(r->self),
                    imsd_call_result(r->self->link, r->conference, v != NULL),
                    r->user_data);
    g_hash_table_remove(r->self->requests, GUINT_TO_POINTER(r->id));
}

static guint imsd_call_request(ImsdCall *self, const char *method, GVariant *args,
                               BinderExtCallResultFunc complete, GDestroyNotify destroy,
                               void *user_data)
{
    ImsdCallReq *r;

    if (!self->link->bus || !self->link->present) {
        if (args)
            g_variant_unref(g_variant_ref_sink(args));
        return 0;
    }
    r = g_new0(ImsdCallReq, 1);
    r->self = self;
    if (!++self->last_id)
        self->last_id = 1;
    r->id = self->last_id;
    r->cancel = g_cancellable_new();
    r->complete = complete;
    r->destroy = destroy;
    r->user_data = user_data;
    /* the table frees the request; a cancelled call frees it itself */
    r->conference = !strcmp(method, "Conference");
    g_hash_table_insert(self->requests, GUINT_TO_POINTER(r->id), r);
    imsd_bus_call(self->link->bus, IMSD_CALLS, method, args, NULL, r->cancel,
                  imsd_call_done, r);
    return r->id;
}

static const BinderExtCallInfo *const *imsd_call_get_calls(BinderExtCall *ext)
{
    return (const BinderExtCallInfo *const *)IMSD_CALL(ext)->link->calls->pdata;
}

static guint imsd_call_dial(BinderExtCall *ext, const char *number, BINDER_EXT_TOA toa,
                            BINDER_EXT_CALL_CLIR clir, BINDER_EXT_CALL_DIAL_FLAGS flags,
                            BinderExtCallResultFunc complete, GDestroyNotify destroy,
                            void *user_data)
{
    g_autofree char *full = (toa == BINDER_EXT_TOA_INTERNATIONAL && number[0] != '+')
                            ? g_strconcat("+", number, NULL) : g_strdup(number);

    (void)clir; (void)flags;
    return imsd_call_request(IMSD_CALL(ext), "Dial", g_variant_new("(s)", full),
                             complete, destroy, user_data);
}

static guint imsd_call_answer(BinderExtCall *ext, BINDER_EXT_CALL_ANSWER_FLAGS flags,
                              BinderExtCallResultFunc complete, GDestroyNotify destroy,
                              void *user_data)
{
    ImsdCall *self = IMSD_CALL(ext);
    const BinderExtCallInfo *const *calls = imsd_call_get_calls(ext);

    (void)flags;
    for (; *calls; calls++)
        if ((*calls)->state == BINDER_EXT_CALL_STATE_INCOMING)
            return imsd_call_request(self, "Answer", g_variant_new("(u)", (*calls)->call_id),
                                     complete, destroy, user_data);
    return 0;
}

static guint imsd_call_hangup(BinderExtCall *ext, guint call_id,
                              BINDER_EXT_CALL_HANGUP_REASON reason,
                              BINDER_EXT_CALL_HANGUP_FLAGS flags,
                              BinderExtCallResultFunc complete, GDestroyNotify destroy,
                              void *user_data)
{
    (void)flags;
    return imsd_call_request(IMSD_CALL(ext), "Hangup",
        g_variant_new("(us)", call_id,
                      reason == BINDER_EXT_CALL_HANGUP_REJECT ? "decline" :
                      reason == BINDER_EXT_CALL_HANGUP_IGNORE ? "busy" : "terminate"),
        complete, destroy, user_data);
}

/* CHLD 2 / CHLD 1: imsd holds (or ends) the active call and takes the
 * waiting or held one, replying once both steps are through */
static guint imsd_call_swap(BinderExtCall *ext, BINDER_EXT_CALL_SWAP_FLAGS swap_flags,
                            BINDER_EXT_CALL_ANSWER_FLAGS answer_flags,
                            BinderExtCallResultFunc complete, GDestroyNotify destroy,
                            void *user_data)
{
    (void)answer_flags;
    return imsd_call_request(IMSD_CALL(ext), "Swap",
        g_variant_new("(b)", (swap_flags & BINDER_EXT_CALL_SWAP_FLAG_HANGUP) != 0),
        complete, destroy, user_data);
}

static guint imsd_call_conference(BinderExtCall *ext, BINDER_EXT_CALL_CONFERENCE_FLAGS flags,
                                  BinderExtCallResultFunc complete, GDestroyNotify destroy,
                                  void *user_data)
{
    (void)flags;
    return imsd_call_request(IMSD_CALL(ext), "Conference", NULL, complete, destroy,
                             user_data);
}

static guint imsd_call_send_dtmf(BinderExtCall *ext, const char *tones,
                                 BinderExtCallResultFunc complete, GDestroyNotify destroy,
                                 void *user_data)
{
    return imsd_call_request(IMSD_CALL(ext), "SendTones", g_variant_new("(s)", tones),
                             complete, destroy, user_data);
}

static void imsd_call_cancel(BinderExtCall *ext, guint id)
{
    ImsdCall *self = IMSD_CALL(ext);
    ImsdCallReq *r = g_hash_table_lookup(self->requests, GUINT_TO_POINTER(id));

    if (r) {
        /* imsd_call_done frees it when the cancellation comes back */
        g_hash_table_steal(self->requests, GUINT_TO_POINTER(id));
        r->complete = NULL;
        g_cancellable_cancel(r->cancel);
    }
}

static gulong imsd_call_add_handler(BinderExtCall *ext, const char *name, GCallback cb,
                                    void *user_data)
{
    return G_LIKELY(cb) ? g_signal_connect(ext, name, cb, user_data) : 0;
}

static gulong imsd_call_add_calls_changed_handler(BinderExtCall *ext,
    BinderExtCallFunc handler, void *user_data)
{
    return imsd_call_add_handler(ext, "imsd-calls-changed", G_CALLBACK(handler), user_data);
}

static gulong imsd_call_add_disconnect_handler(BinderExtCall *ext,
    BinderExtCallDisconnectFunc handler, void *user_data)
{
    return imsd_call_add_handler(ext, "imsd-call-disconnected", G_CALLBACK(handler),
                                 user_data);
}

static gulong imsd_call_add_ring_handler(BinderExtCall *ext, BinderExtCallFunc handler,
                                         void *user_data)
{
    return imsd_call_add_handler(ext, "imsd-call-ring", G_CALLBACK(handler), user_data);
}

static gulong imsd_call_add_ssn_handler(BinderExtCall *ext,
    BinderExtCallSuppSvcNotifyFunc handler, void *user_data)
{
    return imsd_call_add_handler(ext, "imsd-call-ssn", G_CALLBACK(handler), user_data);
}

static void imsd_call_remove_handler(BinderExtCall *ext, gulong id)
{
    if (G_LIKELY(id))
        g_signal_handler_disconnect(ext, id);
}

static void imsd_call_iface_init(BinderExtCallInterface *iface)
{
    iface->flags |= BINDER_EXT_CALL_INTERFACE_FLAG_IMS_SUPPORT |
                    BINDER_EXT_CALL_INTERFACE_FLAG_IMS_REQUIRED;
    iface->version = BINDER_EXT_CALL_INTERFACE_VERSION;
    iface->get_calls = imsd_call_get_calls;
    iface->dial = imsd_call_dial;
    iface->answer = imsd_call_answer;
    iface->swap = imsd_call_swap;
    iface->conference = imsd_call_conference;
    iface->send_dtmf = imsd_call_send_dtmf;
    iface->hangup = imsd_call_hangup;
    iface->cancel = imsd_call_cancel;
    iface->add_calls_changed_handler = imsd_call_add_calls_changed_handler;
    iface->add_disconnect_handler = imsd_call_add_disconnect_handler;
    iface->add_ring_handler = imsd_call_add_ring_handler;
    iface->add_ssn_handler = imsd_call_add_ssn_handler;
    iface->remove_handler = imsd_call_remove_handler;
}

static void imsd_call_init(ImsdCall *self)
{
    self->requests = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
                                           imsd_call_req_free);
}

static void imsd_call_finalize(GObject *object)
{
    ImsdCall *self = IMSD_CALL(object);
    GHashTableIter it;
    gpointer v;

    /* in flight: cancel, and let the callbacks free them */
    g_hash_table_iter_init(&it, self->requests);
    while (g_hash_table_iter_next(&it, NULL, &v)) {
        ImsdCallReq *r = v;

        g_hash_table_iter_steal(&it);
        r->complete = NULL;
        g_cancellable_cancel(r->cancel);
    }
    g_hash_table_destroy(self->requests);
    G_OBJECT_CLASS(imsd_call_parent_class)->finalize(object);
}

static void imsd_call_class_init(ImsdCallClass *klass)
{
    GType type = G_TYPE_FROM_CLASS(klass);

    G_OBJECT_CLASS(klass)->finalize = imsd_call_finalize;
    imsd_call_signals[CALL_SIGNAL_CHANGED] = g_signal_new("imsd-calls-changed", type,
        G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    imsd_call_signals[CALL_SIGNAL_DISCONNECTED] = g_signal_new("imsd-call-disconnected",
        type, G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
        G_TYPE_UINT, G_TYPE_INT);
    imsd_call_signals[CALL_SIGNAL_RING] = g_signal_new("imsd-call-ring", type,
        G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    imsd_call_signals[CALL_SIGNAL_SSN] = g_signal_new("imsd-call-ssn", type,
        G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_POINTER);
}

/* ============================================================== SMS */

typedef GObjectClass ImsdSmsClass;
typedef struct imsd_sms {
    GObject parent;
    ImsdLink *link;
    GHashTable *requests;               /* id => ImsdSmsReq */
    guint last_id;
} ImsdSms;

static void imsd_sms_iface_init(BinderExtSmsInterface *iface);
GType imsd_sms_get_type(void) G_GNUC_INTERNAL;
G_DEFINE_TYPE_WITH_CODE(ImsdSms, imsd_sms, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(BINDER_EXT_TYPE_SMS, imsd_sms_iface_init))
#define IMSD_SMS_OBJ(obj) G_TYPE_CHECK_INSTANCE_CAST(obj, imsd_sms_get_type(), ImsdSms)

enum { SMS_SIGNAL_INCOMING, SMS_SIGNAL_REPORT, SMS_SIGNAL_COUNT };
static guint imsd_sms_signals[SMS_SIGNAL_COUNT];

static void imsd_sms_incoming(GObject *sms, const guint8 *pdu, gsize len)
{
    g_signal_emit(sms, imsd_sms_signals[SMS_SIGNAL_INCOMING], 0, pdu, (guint)len);
}

static void imsd_sms_report(GObject *sms, const guint8 *pdu, gsize len, guint msg_ref)
{
    g_signal_emit(sms, imsd_sms_signals[SMS_SIGNAL_REPORT], 0, pdu, (guint)len, msg_ref);
}

/* binder_sms hands the SC address as its raw octets (length, TOA, BCD)
 * in a string, cut at the first 0x00; whole, it becomes "+E.164" or the
 * digits, else "" and imsd asks oFono for the SC */
static char *imsd_sms_smsc(const char *raw)
{
    gsize n = raw ? strlen(raw) : 0;
    const guint8 *a = (const guint8 *)raw;
    GString *s;

    if (n < 3 || a[0] != n - 1)
        return g_strdup("");
    s = g_string_new((a[1] & 0x70) == 0x10 ? "+" : "");
    for (gsize i = 2; i < n; i++) {
        for (int half = 0; half < 2; half++) {
            guint8 d = half ? a[i] >> 4 : a[i] & 0x0f;

            if (d == 0x0f && half && i == n - 1)
                break;
            if (d > 9) {
                g_string_free(s, TRUE);
                return g_strdup("");
            }
            g_string_append_c(s, (char)('0' + d));
        }
    }
    return g_string_free(s, FALSE);
}

/* imsd's answer as binder_sms takes it: CS where IMS could not */
static BINDER_EXT_SMS_SEND_RESULT imsd_sms_result(const GError *e)
{
    if (!e)
        return BINDER_EXT_SMS_SEND_RESULT_OK;
    if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_FAILED))
        return BINDER_EXT_SMS_SEND_RESULT_ERROR_NO_RETRY;      /* the SC said no */
    if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_TIMED_OUT))
        return BINDER_EXT_SMS_SEND_RESULT_ERROR_NETWORK_TIMEOUT;
    if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))
        return BINDER_EXT_SMS_SEND_RESULT_RETRY;               /* over CS */
    /* not registered, no --sms, imsd gone */
    return BINDER_EXT_SMS_SEND_RESULT_ERROR_NO_SERVICE;
}

typedef struct {
    ImsdSms *self;
    guint id;
    GCancellable *cancel;
    BinderExtSmsSendFunc complete;
    GDestroyNotify destroy;
    void *user_data;
} ImsdSmsReq;

static void imsd_sms_req_free(gpointer p)
{
    ImsdSmsReq *r = p;

    if (r->destroy)
        r->destroy(r->user_data);
    g_object_unref(r->cancel);
    g_free(r);
}

static void imsd_sms_sent(GObject *src, GAsyncResult *res, gpointer data)
{
    ImsdSmsReq *r = data;
    GError *e = NULL;
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
    guint8 mr = 0;

    if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_error_free(e);
        imsd_sms_req_free(r);
        return;
    }
    if (v) {
        g_variant_get(v, "(y)", &mr);
        g_variant_unref(v);
    }
    if (e)
        ofono_info("imsd: SMS not sent over IMS: %s", e->message);
    if (r->complete)
        r->complete(BINDER_EXT_SMS(r->self), imsd_sms_result(e), mr, r->user_data);
    if (e)
        g_error_free(e);
    g_hash_table_remove(r->self->requests, GUINT_TO_POINTER(r->id));
}

static guint imsd_sms_send(BinderExtSms *ext, const char *smsc, const void *pdu,
                           gsize pdu_len, guint msg_ref, BINDER_EXT_SMS_SEND_FLAGS flags,
                           BinderExtSmsSendFunc complete, GDestroyNotify destroy,
                           void *user_data)
{
    ImsdSms *self = IMSD_SMS_OBJ(ext);
    g_autofree char *sc = imsd_sms_smsc(smsc);
    ImsdSmsReq *r;

    (void)msg_ref; (void)flags;         /* imsd sets the TP-MR */
    if (!self->link->bus || !self->link->present)
        return 0;
    r = g_new0(ImsdSmsReq, 1);
    r->self = self;
    if (!++self->last_id)
        self->last_id = 1;
    r->id = self->last_id;
    r->cancel = g_cancellable_new();
    r->complete = complete;
    r->destroy = destroy;
    r->user_data = user_data;
    g_hash_table_insert(self->requests, GUINT_TO_POINTER(r->id), r);
    imsd_bus_call(self->link->bus, IMSD_SMS, "SendSms",
                  g_variant_new("(s@ay)", sc,
                                g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, pdu,
                                                          pdu_len, 1)),
                  G_VARIANT_TYPE("(y)"), r->cancel, imsd_sms_sent, r);
    return r->id;
}

static void imsd_sms_cancel(BinderExtSms *ext, guint id)
{
    ImsdSms *self = IMSD_SMS_OBJ(ext);
    ImsdSmsReq *r = g_hash_table_lookup(self->requests, GUINT_TO_POINTER(id));

    if (r) {
        g_hash_table_steal(self->requests, GUINT_TO_POINTER(id));
        r->complete = NULL;
        g_cancellable_cancel(r->cancel);
    }
}

static void imsd_sms_ack_incoming(BinderExtSms *ext, gboolean ok)
{
    ImsdLink *link = IMSD_SMS_OBJ(ext)->link;
    guint token = GPOINTER_TO_UINT(g_queue_pop_head(&link->sms_in));

    if (token)
        imsd_link_sms_ack(link, token, ok);
}

static void imsd_sms_ack_report(BinderExtSms *ext, guint msg_ref, gboolean ok)
{
    ImsdLink *link = IMSD_SMS_OBJ(ext)->link;
    gpointer key = GUINT_TO_POINTER(msg_ref & 0xff);
    guint token = GPOINTER_TO_UINT(g_hash_table_lookup(link->sms_reports, key));

    if (token) {
        g_hash_table_remove(link->sms_reports, key);
        imsd_link_sms_ack(link, token, ok);
    }
}

static gulong imsd_sms_add_report_handler(BinderExtSms *ext, BinderExtSmsReportFunc h,
                                          void *user_data)
{
    return G_LIKELY(h) ? g_signal_connect(ext, "imsd-sms-report", G_CALLBACK(h),
                                          user_data) : 0;
}

static gulong imsd_sms_add_incoming_handler(BinderExtSms *ext, BinderExtSmsIncomingFunc h,
                                            void *user_data)
{
    return G_LIKELY(h) ? g_signal_connect(ext, "imsd-sms-incoming", G_CALLBACK(h),
                                          user_data) : 0;
}

static void imsd_sms_remove_handler(BinderExtSms *ext, gulong id)
{
    if (G_LIKELY(id))
        g_signal_handler_disconnect(ext, id);
}

static void imsd_sms_iface_init(BinderExtSmsInterface *iface)
{
    iface->flags |= BINDER_EXT_SMS_INTERFACE_FLAG_IMS_SUPPORT |
                    BINDER_EXT_SMS_INTERFACE_FLAG_IMS_REQUIRED;
    iface->version = BINDER_EXT_SMS_INTERFACE_VERSION;
    iface->send = imsd_sms_send;
    iface->cancel = imsd_sms_cancel;
    iface->ack_report = imsd_sms_ack_report;
    iface->ack_incoming = imsd_sms_ack_incoming;
    iface->add_report_handler = imsd_sms_add_report_handler;
    iface->add_incoming_handler = imsd_sms_add_incoming_handler;
    iface->remove_handler = imsd_sms_remove_handler;
}

static void imsd_sms_init(ImsdSms *self)
{
    self->requests = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
                                           imsd_sms_req_free);
}

static void imsd_sms_finalize(GObject *object)
{
    ImsdSms *self = IMSD_SMS_OBJ(object);
    GHashTableIter it;
    gpointer v;

    /* cancelled ones come back to imsd_sms_sent, which frees them */
    g_hash_table_iter_init(&it, self->requests);
    while (g_hash_table_iter_next(&it, NULL, &v)) {
        ImsdSmsReq *r = v;

        g_hash_table_iter_steal(&it);
        r->complete = NULL;
        g_cancellable_cancel(r->cancel);
    }
    g_hash_table_destroy(self->requests);
    G_OBJECT_CLASS(imsd_sms_parent_class)->finalize(object);
}

static void imsd_sms_class_init(ImsdSmsClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = imsd_sms_finalize;
    imsd_sms_signals[SMS_SIGNAL_INCOMING] = g_signal_new("imsd-sms-incoming",
        G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL,
        G_TYPE_NONE, 2, G_TYPE_POINTER, G_TYPE_UINT);
    imsd_sms_signals[SMS_SIGNAL_REPORT] = g_signal_new("imsd-sms-report",
        G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL,
        G_TYPE_NONE, 3, G_TYPE_POINTER, G_TYPE_UINT, G_TYPE_UINT);
}

/* ============================================================= slot */

typedef BinderExtSlotClass ImsdSlotClass;
typedef struct imsd_slot {
    BinderExtSlot parent;
    ImsdLink *link;
    ImsdIms *ims;
    ImsdCall *call;
    ImsdSms *sms;
} ImsdSlot;

GType imsd_slot_get_type(void) G_GNUC_INTERNAL;
G_DEFINE_TYPE(ImsdSlot, imsd_slot, BINDER_EXT_TYPE_SLOT)
#define IMSD_SLOT(obj) G_TYPE_CHECK_INSTANCE_CAST(obj, imsd_slot_get_type(), ImsdSlot)

static gpointer imsd_slot_get_interface(BinderExtSlot *slot, GType iface)
{
    ImsdSlot *self = IMSD_SLOT(slot);

    if (iface == BINDER_EXT_TYPE_IMS)
        return self->ims;
    if (iface == BINDER_EXT_TYPE_CALL)
        return self->call;
    if (iface == BINDER_EXT_TYPE_SMS)
        return self->sms;
    return BINDER_EXT_SLOT_CLASS(imsd_slot_parent_class)->get_interface(slot, iface);
}

static void imsd_slot_drop(ImsdSlot *self)
{
    if (self->link) {
        self->link->ims = self->link->call = self->link->sms = NULL;
    }
    g_clear_object(&self->ims);
    g_clear_object(&self->call);
    g_clear_object(&self->sms);
    if (self->link) {
        imsd_link_free(self->link);
        self->link = NULL;
    }
}

static void imsd_slot_shutdown(BinderExtSlot *slot)
{
    imsd_slot_drop(IMSD_SLOT(slot));
    BINDER_EXT_SLOT_CLASS(imsd_slot_parent_class)->shutdown(slot);
}

static void imsd_slot_finalize(GObject *object)
{
    imsd_slot_drop(IMSD_SLOT(object));
    G_OBJECT_CLASS(imsd_slot_parent_class)->finalize(object);
}

static void imsd_slot_init(ImsdSlot *self)
{
    self->link = imsd_link_new();
    self->ims = g_object_new(imsd_ims_get_type(), NULL);
    self->ims->link = self->link;
    self->call = g_object_new(imsd_call_get_type(), NULL);
    self->call->link = self->link;
    self->sms = g_object_new(imsd_sms_get_type(), NULL);
    self->sms->link = self->link;
    self->link->ims = G_OBJECT(self->ims);
    self->link->call = G_OBJECT(self->call);
    self->link->sms = G_OBJECT(self->sms);
}

static void imsd_slot_class_init(ImsdSlotClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = imsd_slot_finalize;
    klass->get_interface = imsd_slot_get_interface;
    klass->shutdown = imsd_slot_shutdown;
}

/* =========================================================== plugin */

typedef BinderExtPluginClass ImsdExtClass;
typedef struct imsd_ext {
    BinderExtPlugin parent;
} ImsdExt;

GType imsd_ext_get_type(void) G_GNUC_INTERNAL;
G_DEFINE_TYPE(ImsdExt, imsd_ext, BINDER_EXT_TYPE_PLUGIN)

static BinderExtSlot *imsd_ext_new_slot(BinderExtPlugin *plugin, RadioInstance *radio,
                                        GHashTable *params)
{
    (void)plugin; (void)radio; (void)params;
    return g_object_new(imsd_slot_get_type(), NULL);
}

static void imsd_ext_init(ImsdExt *self)
{
    (void)self;
}

static void imsd_ext_class_init(ImsdExtClass *klass)
{
    klass->plugin_name = imsd_plugin_name;
    klass->new_slot = imsd_ext_new_slot;
}

static int imsd_plugin_init(void)
{
    BinderExtPlugin *ext = g_object_new(imsd_ext_get_type(), NULL);

    DBG("%s", "");
    binder_ext_plugin_register(ext);
    binder_ext_plugin_unref(ext);       /* libofonobinderpluginext keeps a ref */
    return 0;
}

static void imsd_plugin_exit(void)
{
    DBG("%s", "");
    binder_ext_plugin_unregister(imsd_plugin_name);
}

OFONO_PLUGIN_DEFINE(imsd, "ofono-binder-plugin extension for luneos-imsd",
                    OFONO_VERSION, OFONO_PLUGIN_PRIORITY_DEFAULT,
                    imsd_plugin_init, imsd_plugin_exit)
