/*
 * Acoustic echo cancellation for the call media: see aec.h.
 *
 * The far-end and near-end samples come from different GStreamer streaming
 * threads; AudioProcessing locks its render and capture sides itself. The
 * FIFOs here belong each to one side and need no lock.
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "aec.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>

#ifdef HAVE_WEBRTC_APM
#include <modules/audio_processing/include/audio_processing.h>
#endif

extern "C" ImsAecMode ims_aec_mode_from_string(const char *s)
{
    if (s && !strcmp(s, "off"))
        return IMS_AEC_OFF;
    return IMS_AEC_FULL;
}

#ifdef HAVE_WEBRTC_APM

struct ImsAec {
    rtc::scoped_refptr<webrtc::AudioProcessing> apm;
    webrtc::StreamConfig sc;
    size_t blk;
    int rate;
    int delay_ms;
    uint64_t far_next;  /* play time where the reference has got to */
    std::vector<int16_t> far;       /* < blk samples waiting */
    std::vector<int16_t> near_in;   /* < blk samples waiting */
    std::deque<int16_t> near_out;   /* processed, not yet handed back */

    explicit ImsAec(int r) : sc(r, 1), blk((size_t)r / 100), rate(r), delay_ms(0), far_next(UINT64_MAX) {}
};

extern "C" ImsAec *ims_aec_new(ImsAecMode mode, int rate, int delay_ms)
{
    if (mode == IMS_AEC_OFF || (rate != 8000 && rate != 16000))
        return nullptr;
    rtc::scoped_refptr<webrtc::AudioProcessing> apm = webrtc::AudioProcessingBuilder().Create();
    if (!apm)
        return nullptr;
    webrtc::AudioProcessing::Config cfg;
    cfg.echo_canceller.enabled = true;
    cfg.echo_canceller.mobile_mode = false;
    cfg.high_pass_filter.enabled = true;
    apm->ApplyConfig(cfg);

    ImsAec *a = new ImsAec(rate);
    a->apm = apm;
    a->delay_ms = delay_ms;
    /* one block of silence first: the output lags by a block */
    a->near_out.assign(a->blk, 0);
    return a;
}

extern "C" void ims_aec_far(ImsAec *a, const int16_t *s, size_t n)
{
    if (!a)
        return;
    a->far.insert(a->far.end(), s, s + n);
    size_t off = 0;
    int16_t scratch[160];
    for (; off + a->blk <= a->far.size(); off += a->blk)
        a->apm->ProcessReverseStream(a->far.data() + off, a->sc, a->sc, scratch);
    a->far.erase(a->far.begin(), a->far.begin() + (std::ptrdiff_t)off);
}

extern "C" void ims_aec_far_at(ImsAec *a, uint64_t pts_ns, const int16_t *s, size_t n)
{
    static const int16_t zeros[160] = { 0 };
    const uint64_t ns = 1000000000u;

    if (!a)
        return;
    if (pts_ns != UINT64_MAX && a->far_next != UINT64_MAX && pts_ns > a->far_next) {
        uint64_t gap = std::min<uint64_t>((pts_ns - a->far_next) * (uint64_t)a->rate / ns,
                                          (uint64_t)a->rate);
        while (gap) {
            size_t k = (size_t)std::min<uint64_t>(gap, 160);
            ims_aec_far(a, zeros, k);
            gap -= k;
        }
    }
    if (pts_ns != UINT64_MAX)
        a->far_next = pts_ns + (uint64_t)n * ns / (uint64_t)a->rate;
    ims_aec_far(a, s, n);
}

extern "C" void ims_aec_near(ImsAec *a, int16_t *s, size_t n)
{
    if (!a)
        return;
    a->near_in.insert(a->near_in.end(), s, s + n);
    size_t off = 0;
    for (; off + a->blk <= a->near_in.size(); off += a->blk) {
        int16_t *b = a->near_in.data() + off;
        a->apm->set_stream_delay_ms(a->delay_ms);
        a->apm->ProcessStream(b, a->sc, a->sc, b);
        a->near_out.insert(a->near_out.end(), b, b + a->blk);
    }
    a->near_in.erase(a->near_in.begin(), a->near_in.begin() + (std::ptrdiff_t)off);
    /* blk - (what waits in near_in) + n >= n samples are ready, see aec.h */
    for (size_t i = 0; i < n; i++) {
        s[i] = a->near_out.front();
        a->near_out.pop_front();
    }
}

extern "C" int ims_aec_stats(ImsAec *a, double *erle_db, int *delay_ms)
{
    if (!a)
        return 0;
    webrtc::AudioProcessingStats st = a->apm->GetStatistics();
    *erle_db = st.echo_return_loss_enhancement ? *st.echo_return_loss_enhancement : -1;
    *delay_ms = st.delay_ms ? *st.delay_ms : -1;
    return 1;
}

extern "C" void ims_aec_free(ImsAec *a)
{
    delete a;
}

#else /* no canceller built in */

extern "C" ImsAec *ims_aec_new(ImsAecMode, int, int) { return nullptr; }
extern "C" void ims_aec_far(ImsAec *, const int16_t *, size_t) {}
extern "C" void ims_aec_far_at(ImsAec *, uint64_t, const int16_t *, size_t) {}
extern "C" void ims_aec_near(ImsAec *, int16_t *, size_t) {}
extern "C" int ims_aec_stats(ImsAec *, double *, int *) { return 0; }
extern "C" void ims_aec_free(ImsAec *) {}

#endif
