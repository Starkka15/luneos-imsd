/*
 * The call echo canceller against a simulated echo: the "mic" gets what is
 * played back, delayed and quieter, as a phone's mic picks up its own
 * speaker. Fed in odd chunk sizes, as GStreamer hands buffers over.
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "aec.h"

#include <glib.h>
#include <math.h>
#include <string.h>

#define RATE 16000

static guint32 seed;

static int16_t noise(void)
{
    /* speech-level noise, the same each run */
    seed = seed * 1103515245u + 12345u;
    return (int16_t)((int)((seed >> 16) & 0x7fff) - 0x4000) / 4;
}

static double energy(const int16_t *s, size_t n)
{
    double e = 0;

    for (size_t i = 0; i < n; i++)
        e += (double)s[i] * s[i];
    return e / (double)(n ? n : 1);
}

/* dB of echo taken out over the last two of six seconds */
static double erle(ImsAecMode mode, int delay_ms, int echo_ms)
{
    const size_t total = 6 * RATE, delay = (size_t)echo_ms * RATE / 1000;
    const size_t chunks[] = { 97, 160, 233, 320, 41 };
    int16_t *far = g_new0(int16_t, total), *mic = g_new0(int16_t, total), *in = g_new0(int16_t, total);
    ImsAec *a = ims_aec_new(mode, RATE, delay_ms);
    size_t pos = 0, k = 0;
    double r;

    g_assert_nonnull(a);
    seed = 1;
    for (size_t i = 0; i < total; i++)
        far[i] = noise();
    for (size_t i = 0; i < total; i++)
        in[i] = mic[i] = i >= delay ? far[i - delay] / 2 : 0;
    while (pos < total) {
        size_t n = MIN(chunks[k++ % G_N_ELEMENTS(chunks)], total - pos);

        ims_aec_far(a, far + pos, n);
        ims_aec_near(a, mic + pos, n);
        pos += n;
    }
    {
        double st_erle;
        int st_delay;

        g_assert_true(ims_aec_stats(a, &st_erle, &st_delay));
        g_test_message("canceller says %.1f dB, delay %d ms", st_erle, st_delay);
    }
    ims_aec_free(a);
    r = 10 * log10(energy(in + 4 * RATE, 2 * RATE) / MAX(energy(mic + 4 * RATE, 2 * RATE), 1));
    g_test_message("mode %d hint %d ms echo %d ms: %.1f dB", mode, delay_ms, echo_ms, r);
    g_free(far);
    g_free(mic);
    g_free(in);
    return r;
}

/* As a real call: the far end sends nothing in its silences, which the
 * speaker plays as silence. The reference comes with its play times. */
static double erle_gaps(gboolean timed)
{
    const size_t total = 8 * RATE, delay = 60 * RATE / 1000;
    int16_t *played = g_new0(int16_t, total), *mic = g_new0(int16_t, total), *in = g_new0(int16_t, total);
    ImsAec *a = ims_aec_new(IMS_AEC_FULL, RATE, 0);
    size_t pos;
    double r;

    g_assert_nonnull(a);
    seed = 7;
    /* 20 ms frames: three talk, two silent */
    for (pos = 0; pos < total; pos += 320) {
        gboolean talk = (pos / 320) % 5 < 3;

        for (size_t i = pos; i < pos + 320 && i < total; i++)
            played[i] = talk ? noise() : 0;
    }
    for (size_t i = 0; i < total; i++)
        in[i] = mic[i] = i >= delay ? played[i - delay] / 2 : 0;
    for (pos = 0; pos < total; pos += 320) {
        if ((pos / 320) % 5 < 3) {
            if (timed)
                ims_aec_far_at(a, (uint64_t)pos * 1000000000u / RATE, played + pos, 320);
            else
                ims_aec_far(a, played + pos, 320);
        }
        ims_aec_near(a, mic + pos, 320);
    }
    ims_aec_free(a);
    r = 10 * log10(energy(in + 6 * RATE, 2 * RATE) / MAX(energy(mic + 6 * RATE, 2 * RATE), 1));
    g_test_message("gaps %s: %.1f dB", timed ? "timed" : "untimed", r);
    g_free(played);
    g_free(mic);
    g_free(in);
    return r;
}

static void test_gaps(void)
{
    g_assert_cmpfloat(erle_gaps(TRUE), >, 12.0);
    /* what the gaps did before the play times: the reference ran ahead */
    g_assert_cmpfloat(erle_gaps(FALSE), <, 6.0);
}

static void test_full(void)
{
    /* AEC3 finds the delay itself: no hint */
    g_assert_cmpfloat(erle(IMS_AEC_FULL, 0, 60), >, 12.0);
}

static void test_lag_and_length(void)
{
    /* without far-end audio the mic comes through, one block late */
    ImsAec *a = ims_aec_new(IMS_AEC_FULL, 8000, 0);
    int16_t s[1000];
    double e;

    g_assert_nonnull(a);
    for (size_t i = 0; i < G_N_ELEMENTS(s); i++)
        s[i] = (int16_t)(8000 * sin(2 * G_PI * 1000 * (double)i / 8000));
    ims_aec_near(a, s, 50);
    for (int i = 0; i < 50; i++)
        g_assert_cmpint(s[i], ==, 0);
    ims_aec_near(a, s + 50, G_N_ELEMENTS(s) - 50);
    for (int i = 50; i < 80; i++)
        g_assert_cmpint(s[i], ==, 0);
    e = energy(s + 500, 500);
    g_assert_cmpfloat(e, >, 8000.0 * 8000 / 2 / 4);
    ims_aec_free(a);
}

static void test_refused(void)
{
    g_assert_null(ims_aec_new(IMS_AEC_OFF, RATE, 0));
    g_assert_null(ims_aec_new(IMS_AEC_FULL, 44100, 0));
    /* the probes may run with no canceller */
    ims_aec_far(NULL, NULL, 0);
    ims_aec_far_at(NULL, 0, NULL, 0);
    ims_aec_near(NULL, NULL, 0);
    ims_aec_free(NULL);
    {
        double e;
        int d;

        g_assert_false(ims_aec_stats(NULL, &e, &d));
    }
    g_assert_cmpint(ims_aec_mode_from_string("off"), ==, IMS_AEC_OFF);
    g_assert_cmpint(ims_aec_mode_from_string("mobile"), ==, IMS_AEC_FULL);
    g_assert_cmpint(ims_aec_mode_from_string(NULL), ==, IMS_AEC_FULL);
    g_assert_cmpint(ims_aec_mode_from_string("bogus"), ==, IMS_AEC_FULL);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/aec/refused", test_refused);
    g_test_add_func("/aec/lag-and-length", test_lag_and_length);
    g_test_add_func("/aec/full-cancels", test_full);
    g_test_add_func("/aec/gaps-in-the-far-end", test_gaps);
    return g_test_run();
}
