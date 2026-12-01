/*
 * The oFono extension (ofono/imsd_plugin.c) without a bus: what it tells
 * ofono-binder-plugin as imsd's registration properties change
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "../ofono/imsd_plugin.c"

/* oFono's log, which the extension calls */
void ofono_debug(const char *format, ...) { (void)format; }
void ofono_warn(const char *format, ...) { (void)format; }
void ofono_error(const char *format, ...) { (void)format; }
void ofono_info(const char *format, ...) { (void)format; }

static int state_signals;

static void on_state(BinderExtIms *ext, void *user_data)
{
    (void)ext; (void)user_data;
    state_signals++;
}

/* the calls the extension makes to imsd, as "Method(args) " */
static GString *bus_calls;
static int fake_bus;

static void fake_bus_call(GDBusConnection *bus, const char *iface, const char *method,
                          GVariant *args, const GVariantType *reply, GCancellable *cancel,
                          GAsyncReadyCallback cb, gpointer data)
{
    g_autofree char *a = NULL;

    (void)iface; (void)reply; (void)cancel; (void)cb; (void)data;
    g_assert_true(bus == (GDBusConnection *)&fake_bus);
    g_variant_ref_sink(args);
    a = g_variant_print(args, FALSE);
    g_string_append_printf(bus_calls, "%s%s ", method, a);
    g_variant_unref(args);
}

typedef struct {
    ImsdLink *link;
    BinderExtIms *ims;
    BinderExtSms *sms;
    gulong handler;
} Fixture;

static void setup(Fixture *f)
{
    memset(f, 0, sizeof(*f));
    f->link = imsd_link_alloc();
    f->link->present = TRUE;
    f->link->bus = (GDBusConnection *)&fake_bus;
    f->ims = g_object_new(imsd_ims_get_type(), NULL);
    IMSD_IMS(f->ims)->link = f->link;
    f->link->ims = G_OBJECT(f->ims);
    f->sms = g_object_new(imsd_sms_get_type(), NULL);
    IMSD_SMS_OBJ(f->sms)->link = f->link;
    f->link->sms = G_OBJECT(f->sms);
    f->handler = binder_ext_ims_add_state_handler(f->ims, on_state, NULL);
    state_signals = 0;
    imsd_bus_call = fake_bus_call;
    bus_calls = g_string_new(NULL);
}

static void teardown(Fixture *f)
{
    binder_ext_ims_remove_handler(f->ims, f->handler);
    g_object_unref(f->ims);
    g_object_unref(f->sms);
    f->link->bus = NULL;
    imsd_link_free(f->link);
    g_string_free(bus_calls, TRUE);
}

/* PropertiesChanged / GetAll as imsd sends them; bearer NULL leaves it out */
static void props(Fixture *f, const char *state, gboolean voice, const char *bearer)
{
    GVariantBuilder b;
    GVariant *v;

    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "State", g_variant_new_string(state));
    g_variant_builder_add(&b, "{sv}", "Voice", g_variant_new_boolean(voice));
    if (bearer)
        g_variant_builder_add(&b, "{sv}", "Bearer", g_variant_new_string(bearer));
    v = g_variant_ref_sink(g_variant_builder_end(&b));
    imsd_link_update_reg(f->link, v);
    g_variant_unref(v);
}

static BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY tech(Fixture *f)
{
    return binder_ext_ims_get_registration_technology(f->ims);
}

/* over the ePDG: IWLAN, once registered for voice */
static void test_tech_iwlan(void)
{
    Fixture f;

    setup(&f);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_UNKNOWN);
    props(&f, "registering", TRUE, "iwlan");
    g_assert_cmpint(state_signals, ==, 0);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_UNKNOWN);
    props(&f, "registered", TRUE, "iwlan");
    g_assert_cmpint(state_signals, ==, 1);
    g_assert_cmpint(binder_ext_ims_get_state(f.ims), ==, BINDER_EXT_IMS_STATE_REGISTERED);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_IWLAN);
    /* the same again is no change */
    props(&f, "registered", TRUE, "iwlan");
    g_assert_cmpint(state_signals, ==, 1);
    props(&f, "idle", TRUE, "iwlan");
    g_assert_cmpint(state_signals, ==, 2);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_UNKNOWN);
    teardown(&f);
}

/* over the LTE IMS PDN: CELLULAR; a switch while registered is signalled */
static void test_tech_cellular_and_switch(void)
{
    Fixture f;

    setup(&f);
    props(&f, "registered", TRUE, "cellular");
    g_assert_cmpint(state_signals, ==, 1);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_CELLULAR);
    props(&f, "registered", TRUE, "iwlan");
    g_assert_cmpint(state_signals, ==, 2);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_IWLAN);
    props(&f, "registered", TRUE, "cellular");
    g_assert_cmpint(state_signals, ==, 3);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_CELLULAR);
    teardown(&f);
}

/* registered without voice is not registered for oFono: no technology */
static void test_tech_needs_voice(void)
{
    Fixture f;

    setup(&f);
    props(&f, "registered", FALSE, "cellular");
    g_assert_cmpint(state_signals, ==, 0);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_UNKNOWN);
    teardown(&f);
}

/* an imsd without the Bearer property only has the ePDG */
static void test_tech_no_bearer_is_iwlan(void)
{
    Fixture f;

    setup(&f);
    props(&f, "registered", TRUE, NULL);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_IWLAN);
    teardown(&f);
}

/* imsd going away ends the registration and forgets the bearer */
static void test_tech_imsd_gone(void)
{
    Fixture f;

    setup(&f);
    props(&f, "registered", TRUE, "cellular");
    imsd_vanished(NULL, IMSD_NAME, f.link);
    g_assert_cmpint(state_signals, ==, 2);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_UNKNOWN);
    f.link->present = TRUE;
    props(&f, "registered", TRUE, NULL);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_IWLAN);
    teardown(&f);
}

/* ---------------------------------------------------------------- SMS */

static GString *sms_seen;

static void on_incoming(BinderExtSms *ext, const void *pdu, guint len, void *data)
{
    (void)ext; (void)data;
    g_string_append_printf(sms_seen, "in:%u:%02x ", len, ((const guint8 *)pdu)[len - 1]);
}

static void on_report(BinderExtSms *ext, const void *pdu, guint len, guint mr, void *data)
{
    (void)ext; (void)data; (void)pdu;
    g_string_append_printf(sms_seen, "report:%u:%u ", len, mr);
}

/* SC 07 91 13 56 04 00 00 f0, then the TPDU */
static const guint8 deliver1[] = { 0x07, 0x91, 0x13, 0x56, 0x04, 0x00, 0x00, 0xf0,
                                   0x04, 0x00, 0x00, 0x00, 0x01 };
static const guint8 deliver2[] = { 0x00, 0x04, 0x00, 0x00, 0x00, 0x02 };
static const guint8 report[] = { 0x00, 0x06, 0x2a, 0x00 };

/* messages are acknowledged in order, reports by TP-MR, each to imsd
 * with its token */
static void test_sms_acks(void)
{
    Fixture f;
    gulong h1, h2;

    setup(&f);
    sms_seen = g_string_new(NULL);
    h1 = binder_ext_sms_add_incoming_handler(f.sms, on_incoming, NULL);
    h2 = binder_ext_sms_add_report_handler(f.sms, on_report, NULL);
    imsd_link_sms_in(f.link, FALSE, 5, deliver1, sizeof(deliver1));
    imsd_link_sms_in(f.link, TRUE, 6, report, sizeof(report));
    imsd_link_sms_in(f.link, FALSE, 7, deliver2, sizeof(deliver2));
    g_assert_cmpstr(sms_seen->str, ==, "in:13:01 report:4:42 in:6:02 ");
    g_assert_cmpstr(bus_calls->str, ==, "");
    binder_ext_sms_ack_report(f.sms, 41, TRUE);         /* not one we have */
    binder_ext_sms_ack_incoming(f.sms, TRUE);
    binder_ext_sms_ack_report(f.sms, 42, FALSE);
    binder_ext_sms_ack_incoming(f.sms, FALSE);
    binder_ext_sms_ack_incoming(f.sms, TRUE);           /* none left */
    binder_ext_sms_ack_report(f.sms, 42, TRUE);
    g_assert_cmpstr(bus_calls->str, ==,
                    "AckSms(5, true) AckSms(6, false) AckSms(7, false) ");
    binder_ext_sms_remove_handler(f.sms, h1);
    binder_ext_sms_remove_handler(f.sms, h2);
    g_string_free(sms_seen, TRUE);
    teardown(&f);
}

/* no TPDU: refused at once; imsd gone: its tokens forgotten */
static void test_sms_dropped(void)
{
    Fixture f;
    static const guint8 sca_only[] = { 0x01, 0x91 };

    setup(&f);
    imsd_link_sms_in(f.link, FALSE, 3, sca_only, sizeof(sca_only));
    g_assert_cmpstr(bus_calls->str, ==, "AckSms(3, false) ");
    imsd_link_sms_in(f.link, FALSE, 4, deliver2, sizeof(deliver2));
    imsd_link_sms_in(f.link, TRUE, 5, report, sizeof(report));
    imsd_vanished(NULL, IMSD_NAME, f.link);
    f.link->present = TRUE;
    binder_ext_sms_ack_incoming(f.sms, TRUE);
    binder_ext_sms_ack_report(f.sms, 42, TRUE);
    g_assert_cmpstr(bus_calls->str, ==, "AckSms(3, false) ");
    teardown(&f);
}

/* a second report for a TP-MR whose first went unanswered: that one is
 * let go (acknowledged) */
static void test_sms_report_replaced(void)
{
    Fixture f;

    setup(&f);
    imsd_link_sms_in(f.link, TRUE, 8, report, sizeof(report));
    imsd_link_sms_in(f.link, TRUE, 9, report, sizeof(report));
    g_assert_cmpstr(bus_calls->str, ==, "AckSms(8, true) ");
    binder_ext_sms_ack_report(f.sms, 42, FALSE);
    g_assert_cmpstr(bus_calls->str, ==, "AckSms(8, true) AckSms(9, false) ");
    teardown(&f);
}

static void destroyed(void *data)
{
    (*(int *)data)++;
}

/* sent to imsd with the SC decoded; cancelled before the answer */
static void test_sms_send(void)
{
    Fixture f;
    static const guint8 tpdu[] = { 0x01, 0x00, 0x00 };
    int destroys = 0;
    guint id;

    setup(&f);
    id = binder_ext_sms_send(f.sms, "\x07\x91\x13\x56\x14\x11\x11\xf1", tpdu, sizeof(tpdu),
                             0, BINDER_EXT_SMS_SEND_NO_FLAGS, NULL, destroyed, &destroys);
    g_assert_cmpuint(id, !=, 0);
    g_assert_cmpstr(bus_calls->str, ==, "SendSms('+31654111111', [0x01, 0x00, 0x00]) ");
    /* the request is the extension's until imsd answers; drop it here */
    g_assert_true(g_hash_table_remove(IMSD_SMS_OBJ(f.sms)->requests, GUINT_TO_POINTER(id)));
    g_assert_cmpint(destroys, ==, 1);
    /* imsd not there: not taken, binder_sms goes over CS */
    f.link->present = FALSE;
    g_assert_cmpuint(binder_ext_sms_send(f.sms, NULL, tpdu, sizeof(tpdu), 0,
                                         BINDER_EXT_SMS_SEND_NO_FLAGS, NULL, NULL, NULL),
                     ==, 0);
    teardown(&f);
}

/* binder_sms's raw SC address: whole, or imsd finds it */
static void test_sms_smsc(void)
{
    static const struct { const char *raw, *want; } t[] = {
        { "\x07\x91\x13\x56\x14\x11\x11\xf1", "+31654111111" },
        { "\x03\x81\x21\x43", "1234" },
        { "\x07\x91\x13\x56", "" },                 /* cut at a 0x00 */
        { "\x03\x81\x2a\x43", "" },                 /* not BCD */
        { "\x03\x81\xf1\x43", "" },                 /* filler not last */
        { "\x01\x91", "" },
        { NULL, "" },
    };

    for (gsize i = 0; i < G_N_ELEMENTS(t); i++) {
        g_autofree char *s = imsd_sms_smsc(t[i].raw);

        g_assert_cmpstr(s, ==, t[i].want);
    }
}

/* imsd's errors: CS for what IMS could not do, final when the SC said no */
/* oFono's IMS registration is SMS capable only through the IMS interface's
 * flags; without SMS there, binder_sms never uses the SMS extension */
static void test_ims_flags(void)
{
    Fixture f;

    setup(&f);
    g_assert_cmpint(binder_ext_ims_get_interface_flags(f.ims) &
                    BINDER_EXT_IMS_INTERFACE_FLAG_VOICE_SUPPORT, !=, 0);
    g_assert_cmpint(binder_ext_ims_get_interface_flags(f.ims) &
                    BINDER_EXT_IMS_INTERFACE_FLAG_SMS_SUPPORT, !=, 0);
    g_assert_cmpint(binder_ext_sms_get_interface_flags(f.sms) &
                    BINDER_EXT_SMS_INTERFACE_FLAG_IMS_SUPPORT, !=, 0);
    teardown(&f);
}

static void test_sms_result(void)
{
    static const struct { GQuark d; int code; BINDER_EXT_SMS_SEND_RESULT want; } t[] = {
        { 0, 0, BINDER_EXT_SMS_SEND_RESULT_ERROR_NO_SERVICE },
        { 0, G_IO_ERROR_FAILED, BINDER_EXT_SMS_SEND_RESULT_ERROR_NO_RETRY },
        { 0, G_IO_ERROR_TIMED_OUT, BINDER_EXT_SMS_SEND_RESULT_ERROR_NETWORK_TIMEOUT },
        { 0, G_IO_ERROR_NOT_SUPPORTED, BINDER_EXT_SMS_SEND_RESULT_RETRY },
        { 0, G_IO_ERROR_NOT_CONNECTED, BINDER_EXT_SMS_SEND_RESULT_ERROR_NO_SERVICE },
    };

    g_assert_cmpint(imsd_sms_result(NULL), ==, BINDER_EXT_SMS_SEND_RESULT_OK);
    for (gsize i = 0; i < G_N_ELEMENTS(t); i++) {
        GError *e = i ? g_error_new_literal(G_IO_ERROR, t[i].code, "x")
                      : g_error_new_literal(G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "x");

        g_assert_cmpint(imsd_sms_result(e), ==, t[i].want);
        g_error_free(e);
    }
}

/* --------------------------------------------------- oFono restart */

/* ofono-binder-plugin's two halves, as 1.1.42 has them: binder_ims_reg
 * reads the extension when it is made and then keeps what it read,
 * passing on only what changes; binder_ims (oFono's IMS atom) gets
 * Registered from registration_status() when it starts, but the
 * technology only from such a change, and then asks to register. */
typedef struct {
    gboolean registered;                /* binder_ims_reg's */
    BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY tech;
    gboolean atom_up;
    gboolean atom_registered;           /* oFono's IMS Registered */
    BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY atom_tech;  /* ... RegistrationTechnology */
    int unregistered;                   /* times Registered went false */
    gboolean done;
} FakeImsReg;

static void ims_reg_read(BinderExtIms *ext, void *user_data)
{
    FakeImsReg *r = user_data;
    gboolean reg = binder_ext_ims_get_state(ext) == BINDER_EXT_IMS_STATE_REGISTERED;
    BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY tech = reg ?
        binder_ext_ims_get_registration_technology(ext) :
        BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_UNKNOWN;
    gboolean changed = reg != r->registered || tech != r->tech;

    r->registered = reg;
    r->tech = tech;
    if (changed && r->atom_up) {        /* binder_ims_notify() */
        if (r->atom_registered && !reg)
            r->unregistered++;
        r->atom_registered = reg;
        r->atom_tech = reg ? tech : BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_UNKNOWN;
    }
}

static void ims_registered(BinderExtIms *ext, BINDER_EXT_IMS_RESULT result, void *user_data)
{
    (void)ext;
    g_assert_cmpint(result, ==, BINDER_EXT_IMS_RESULT_OK);
    ((FakeImsReg *)user_data)->done = TRUE;
}

/* oFono restarted while imsd is registered over Wi-Fi: the atom shows
 * iwlan, and Registered never goes false on the way */
static void test_tech_after_ofono_restart(void)
{
    Fixture f;
    FakeImsReg r = { 0 };
    gulong h;

    setup(&f);
    props(&f, "registered", TRUE, "iwlan");     /* imsd's GetAll */
    ims_reg_read(f.ims, &r);                     /* binder_ims_reg_new() */
    h = binder_ext_ims_add_state_handler(f.ims, ims_reg_read, &r);
    r.atom_up = TRUE;                            /* binder_ims_start() */
    r.atom_registered = r.registered;            /* registration_status() */
    g_assert_cmpint(r.atom_tech, ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_UNKNOWN);
    g_assert_cmpuint(binder_ext_ims_set_registration(f.ims, BINDER_EXT_IMS_REGISTRATION_ON,
                                                     ims_registered, NULL, &r), !=, 0);
    while (!r.done)
        g_main_context_iteration(NULL, TRUE);
    g_assert_true(r.atom_registered);
    g_assert_cmpint(r.atom_tech, ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_IWLAN);
    g_assert_cmpint(r.unregistered, ==, 0);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_IWLAN);

    /* not registered: nothing to announce, and OFF is no resync */
    props(&f, "idle", TRUE, "iwlan");
    r.done = FALSE;
    state_signals = 0;
    binder_ext_ims_set_registration(f.ims, BINDER_EXT_IMS_REGISTRATION_ON, ims_registered,
                                    NULL, &r);
    while (!r.done)
        g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(state_signals, ==, 0);
    props(&f, "registered", TRUE, "cellular");
    state_signals = 0;
    r.done = FALSE;
    binder_ext_ims_set_registration(f.ims, BINDER_EXT_IMS_REGISTRATION_OFF, ims_registered,
                                    NULL, &r);
    while (!r.done)
        g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(state_signals, ==, 0);
    g_assert_cmpint(r.atom_tech, ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_CELLULAR);
    binder_ext_ims_remove_handler(f.ims, h);
    teardown(&f);
}

/* ---------------------------------------------------- conference */

/* oFono's side of the calls, as ofono-binder-plugin and oFono's voicecall
 * atom treat them: binder_voicecall_ext_calls_changed() leaves out every
 * MPTY-flagged call, oFono takes a call that leaves the list as ended, and
 * multiparty_create_callback() builds the multiparty call from the calls
 * active or held when CreateMultiparty completes ("size is less than 2
 * panic!" with fewer) */
typedef struct {
    guint seen[8];                      /* the ids oFono has */
    guint n_seen;
    int ended;                          /* calls gone without a hangup */
    int mpty_size;                      /* after a successful CreateMultiparty */
    gboolean panic;
} FakeOfono;

static void ofono_calls_changed(BinderExtCall *ext, void *user_data)
{
    FakeOfono *o = user_data;
    const BinderExtCallInfo *const *ci = binder_ext_call_get_calls(ext);
    guint now[8], n = 0;

    for (; *ci; ci++)
        if (!((*ci)->flags & BINDER_EXT_CALL_FLAG_MPTY) && n < G_N_ELEMENTS(now))
            now[n++] = (*ci)->call_id;
    for (guint i = 0; i < o->n_seen; i++) {
        gboolean still = FALSE;

        for (guint j = 0; j < n; j++)
            still |= now[j] == o->seen[i];
        if (!still)
            o->ended++;
    }
    memcpy(o->seen, now, n * sizeof(now[0]));
    o->n_seen = n;
}

static void ofono_multiparty_created(FakeOfono *o, BinderExtCall *ext,
                                     BINDER_EXT_CALL_RESULT result)
{
    const BinderExtCallInfo *const *ci = binder_ext_call_get_calls(ext);
    int n = 0;

    if (result != BINDER_EXT_CALL_RESULT_OK)
        return;                         /* oFono fails the D-Bus call */
    for (; *ci; ci++)
        if (!((*ci)->flags & BINDER_EXT_CALL_FLAG_MPTY) &&
            ((*ci)->state == BINDER_EXT_CALL_STATE_ACTIVE ||
             (*ci)->state == BINDER_EXT_CALL_STATE_HOLDING))
            n++;
    o->mpty_size = n;
    o->panic = n < 2;
}

/* imsd's CallsChanged: ids 1 and 2, "state,mpty" each */
static void imsd_calls(ImsdLink *link, const char *s1, gboolean m1, const char *s2,
                       gboolean m2)
{
    GVariant *v = g_variant_ref_sink(g_variant_new_parsed(
        "[(uint32 1, %s, false, '+31611111111', '', %b),"
        " (uint32 2, %s, false, '+31622222222', '', %b)]", s1, m1, s2, m2));

    imsd_link_set_calls(link, v);
    g_variant_unref(v);
    imsd_call_changed(link->call);
}

/* the A3 merge on Vodafone NL: a party joins while the other is still
 * held, then both, then imsd answers Conference */
static void test_conference_parties_stay_calls(void)
{
    Fixture f;
    FakeOfono o = { 0 };
    BinderExtCall *call;
    gulong h;

    setup(&f);
    call = g_object_new(imsd_call_get_type(), NULL);
    IMSD_CALL(call)->link = f.link;
    f.link->call = G_OBJECT(call);
    h = binder_ext_call_add_calls_changed_handler(call, ofono_calls_changed, &o);
    imsd_calls(f.link, "held", FALSE, "active", FALSE);
    g_assert_cmpuint(o.n_seen, ==, 2);
    imsd_calls(f.link, "held", FALSE, "held", FALSE);         /* call 2 held */
    imsd_calls(f.link, "active", TRUE, "held", FALSE);        /* call 1 joining */
    g_assert_cmpint(o.ended, ==, 0);
    imsd_calls(f.link, "active", TRUE, "active", TRUE);       /* both in */
    g_assert_cmpint(o.ended, ==, 0);
    g_assert_cmpuint(o.n_seen, ==, 2);
    ofono_multiparty_created(&o, call, imsd_call_result(f.link, TRUE, TRUE));
    g_assert_false(o.panic);
    g_assert_cmpint(o.mpty_size, ==, 2);
    /* the conference held: both parties held, still there */
    imsd_calls(f.link, "held", TRUE, "held", TRUE);
    g_assert_cmpint(o.ended, ==, 0);
    binder_ext_call_remove_handler(call, h);
    f.link->call = NULL;
    g_object_unref(call);
    teardown(&f);
}

/* imsd says merged, but only one call is up: oFono gets a failure, not a
 * multiparty call of one */
static void test_conference_needs_two_up(void)
{
    Fixture f;
    GVariant *v;

    setup(&f);
    v = g_variant_ref_sink(g_variant_new_parsed(
        "[(uint32 1, 'active', false, '+31611111111', '', true)]"));
    imsd_link_set_calls(f.link, v);
    g_variant_unref(v);
    g_assert_cmpint(imsd_call_result(f.link, TRUE, TRUE), ==, BINDER_EXT_CALL_RESULT_ERROR);
    /* other requests and a failed reply are as they were */
    g_assert_cmpint(imsd_call_result(f.link, FALSE, TRUE), ==, BINDER_EXT_CALL_RESULT_OK);
    g_assert_cmpint(imsd_call_result(f.link, TRUE, FALSE), ==, BINDER_EXT_CALL_RESULT_ERROR);
    v = g_variant_ref_sink(g_variant_new_parsed(
        "[(uint32 1, 'active', false, '', '', true), (uint32 2, 'held', false, '', '', false)]"));
    imsd_link_set_calls(f.link, v);
    g_variant_unref(v);
    g_assert_cmpint(imsd_call_result(f.link, TRUE, TRUE), ==, BINDER_EXT_CALL_RESULT_OK);
    teardown(&f);
}

/* -------------------------------------------------------- remote hold */

/* what ofono-binder-plugin's binder_voicecall_ext_supp_svc_notification()
 * and oFono make of it: MT code 2/3 to ofono_voicecall_ssn_mt_notify()
 * with the call id the extension gives (call interface version 2, else
 * 0); oFono's voicecall_select() takes the call with that id, and with id
 * 0 only a single call */
#define SSN_IDS 8
#if BINDER_EXT_CALL_INTERFACE_VERSION >= 2
#define SSN_CALL_ID(ext, ssn) binder_ext_call_get_ssn_call_id(ext, ssn)
#else
#define SSN_CALL_ID(ext, ssn) 0u
#endif
typedef struct {
    GString *log;                       /* "<code>/<index>/<toa>/<number> " */
    gboolean remote_held[SSN_IDS];      /* oFono's RemoteHeld, by call id */
} FakeSsn;

static void ofono_ssn(BinderExtCall *ext, const BinderExtCallSuppSvcNotify *ssn,
                      void *user_data)
{
    FakeSsn *o = user_data;
    const BinderExtCallInfo *const *ci = binder_ext_call_get_calls(ext);
    const guint id = SSN_CALL_ID(ext, ssn);
    guint n = 0, only = 0;

    g_assert_true(ssn->mt);
    g_string_append_printf(o->log, "%d/%d/%d/%s ", ssn->code, ssn->index,
                           (int)ssn->type, ssn->number ? ssn->number : "-");
    for (; *ci; ci++) {
        if (id && (*ci)->call_id == id)
            only = id;
        else if (!id)
            only = (*ci)->call_id;
        n++;
    }
    if ((id || n == 1) && only && only < SSN_IDS &&
        (ssn->code == 2 || ssn->code == 3))
        o->remote_held[only] = ssn->code == 2;
}

static void remote_held(ImsdLink *link, guint id, gboolean held)
{
    GVariant *p = g_variant_ref_sink(g_variant_new("(ub)", id, held));

    imsd_signal(NULL, IMSD_NAME, IMSD_PATH, IMSD_CALLS, "RemoteHeld", p, link);
    g_variant_unref(p);
}

/* imsd's RemoteHeld becomes MT 2 (held) / 3 (retrieved) for that call */
static void test_remote_hold(void)
{
    Fixture f;
    FakeSsn o = { g_string_new(NULL), { FALSE } };
    BinderExtCall *call;
    GVariant *v;
    gulong h;

    setup(&f);
    v = g_variant_ref_sink(g_variant_new_parsed(
        "[(uint32 1, 'active', false, '+31611111111', '', false)]"));
    imsd_link_set_calls(f.link, v);
    g_variant_unref(v);
    remote_held(f.link, 1, TRUE);       /* no call object yet: nothing */
    call = g_object_new(imsd_call_get_type(), NULL);
    IMSD_CALL(call)->link = f.link;
    f.link->call = G_OBJECT(call);
    h = binder_ext_call_add_ssn_handler(call, ofono_ssn, &o);
    g_assert_cmpuint(h, !=, 0);

    remote_held(f.link, 1, TRUE);
    g_assert_cmpstr(o.log->str, ==, "2/0/145/31611111111 ");
    g_assert_true(o.remote_held[1]);
    remote_held(f.link, 1, FALSE);
    g_assert_cmpstr(o.log->str, ==, "2/0/145/31611111111 3/0/145/31611111111 ");
    g_assert_false(o.remote_held[1]);
    /* a call imsd does not list: dropped, oFono would apply it to call 1 */
    remote_held(f.link, 7, TRUE);
    g_assert_cmpstr(o.log->str, ==, "2/0/145/31611111111 3/0/145/31611111111 ");
    g_assert_false(o.remote_held[1]);
    g_assert_false(o.remote_held[7]);

    /* two calls: the notification names call 2, so oFono (version 2)
     * holds that one and leaves call 1 alone; built against version 1,
     * oFono can't tell and leaves both */
    g_string_truncate(o.log, 0);
    v = g_variant_ref_sink(g_variant_new_parsed(
        "[(uint32 1, 'held', false, '+31611111111', '', false),"
        " (uint32 2, 'active', false, '0612345678', '', false)]"));
    imsd_link_set_calls(f.link, v);
    g_variant_unref(v);
    remote_held(f.link, 2, TRUE);
    g_assert_cmpstr(o.log->str, ==, "2/0/129/0612345678 ");
    g_assert_false(o.remote_held[1]);
#if BINDER_EXT_CALL_INTERFACE_VERSION >= 2
    g_assert_true(o.remote_held[2]);
    remote_held(f.link, 1, TRUE);
    g_assert_true(o.remote_held[1]);
    remote_held(f.link, 2, FALSE);
    g_assert_false(o.remote_held[2]);
    g_assert_true(o.remote_held[1]);
    g_assert_cmpstr(o.log->str, ==, "2/0/129/0612345678 2/0/145/31611111111 "
                    "3/0/129/0612345678 ");
#else
    g_assert_false(o.remote_held[2]);
#endif

    g_string_truncate(o.log, 0);
    binder_ext_call_remove_handler(call, h);
    remote_held(f.link, 2, FALSE);      /* no handler: nothing */
    g_assert_cmpstr(o.log->str, ==, "");
    f.link->call = NULL;
    g_object_unref(call);
    g_string_free(o.log, TRUE);
    teardown(&f);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/plugin/tech-iwlan", test_tech_iwlan);
    g_test_add_func("/plugin/tech-cellular-and-switch", test_tech_cellular_and_switch);
    g_test_add_func("/plugin/tech-needs-voice", test_tech_needs_voice);
    g_test_add_func("/plugin/tech-no-bearer-is-iwlan", test_tech_no_bearer_is_iwlan);
    g_test_add_func("/plugin/tech-imsd-gone", test_tech_imsd_gone);
    g_test_add_func("/plugin/sms-acks", test_sms_acks);
    g_test_add_func("/plugin/sms-dropped", test_sms_dropped);
    g_test_add_func("/plugin/sms-report-replaced", test_sms_report_replaced);
    g_test_add_func("/plugin/sms-send", test_sms_send);
    g_test_add_func("/plugin/sms-smsc", test_sms_smsc);
    g_test_add_func("/plugin/sms-result", test_sms_result);
    g_test_add_func("/plugin/ims-flags", test_ims_flags);
    g_test_add_func("/plugin/conference-parties-stay-calls", test_conference_parties_stay_calls);
    g_test_add_func("/plugin/conference-needs-two-up", test_conference_needs_two_up);
    g_test_add_func("/plugin/remote-hold", test_remote_hold);
    g_test_add_func("/plugin/tech-after-ofono-restart", test_tech_after_ofono_restart);
    return g_test_run();
}
