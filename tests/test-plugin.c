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

typedef struct {
    ImsdLink link;
    BinderExtIms *ims;
    gulong handler;
} Fixture;

static void setup(Fixture *f)
{
    memset(f, 0, sizeof(*f));
    f->link.calls = g_ptr_array_new_with_free_func(imsd_info_free);
    g_ptr_array_add(f->link.calls, NULL);
    f->link.present = TRUE;
    f->ims = g_object_new(imsd_ims_get_type(), NULL);
    IMSD_IMS(f->ims)->link = &f->link;
    f->link.ims = G_OBJECT(f->ims);
    f->handler = binder_ext_ims_add_state_handler(f->ims, on_state, NULL);
    state_signals = 0;
}

static void teardown(Fixture *f)
{
    binder_ext_ims_remove_handler(f->ims, f->handler);
    g_object_unref(f->ims);
    g_ptr_array_free(f->link.calls, TRUE);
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
    imsd_link_update_reg(&f->link, v);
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
    imsd_vanished(NULL, IMSD_NAME, &f.link);
    g_assert_cmpint(state_signals, ==, 2);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_UNKNOWN);
    f.link.present = TRUE;
    props(&f, "registered", TRUE, NULL);
    g_assert_cmpint(tech(&f), ==, BINDER_EXT_IMS_REGISTRATION_TECHNOLOGY_IWLAN);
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
    return g_test_run();
}
