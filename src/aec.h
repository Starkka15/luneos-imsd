/*
 * Acoustic echo cancellation for the call media, through
 * webrtc-audio-processing's AudioProcessing (as the WhatsApp calls in
 * purple-combined do). The phone's own earpiece or speaker is picked up by
 * its mic; without this the far end hears itself, and the network's echo
 * suppressors then cut the speech up.
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef IMSD_AEC_H
#define IMSD_AEC_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ImsAec ImsAec;

typedef enum {
    IMS_AEC_OFF,
    IMS_AEC_FULL,    /* AEC3: finds the echo delay itself */
} ImsAecMode;

/* The mode from a name: "off", or anything else (NULL too) for full.
 * The mobile canceller (AECM) is not offered: against the simulated echo
 * in tests/test-aec.c it took out 0.1 dB, AEC3 18.6 dB (A3 2015, armv7). */
ImsAecMode ims_aec_mode_from_string(const char *s);
/* 8000 or 16000 Hz mono; NULL for another rate, IMS_AEC_OFF, or no
 * canceller built in. delay_ms: the play-to-mic delay hint. */
ImsAec *ims_aec_new(ImsAecMode mode, int rate, int delay_ms);
/* What is played (the far end's voice), any number of samples. */
void ims_aec_far(ImsAec *a, const int16_t *s, size_t n);
/* The same, starting at play time pts_ns (UINT64_MAX: unknown). The
 * speaker plays a gap in the times as silence, and the reference gets that
 * silence too (up to a second), or from then on it runs ahead of the echo
 * by the gap. */
void ims_aec_far_at(ImsAec *a, uint64_t pts_ns, const int16_t *s, size_t n);
/* The mic, any number of samples, cancelled in place. The output lags the
 * input by one 10 ms block (whole blocks are what the canceller takes). */
void ims_aec_near(ImsAec *a, int16_t *s, size_t n);
/* The canceller's echo return loss enhancement (dB) and the echo delay it
 * found (ms), each -1 when it has none yet; FALSE with no canceller. */
int ims_aec_stats(ImsAec *a, double *erle_db, int *delay_ms);
void ims_aec_free(ImsAec *a);

#ifdef __cplusplus
}
#endif

#endif
