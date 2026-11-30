/*
 * media-loop: run the call media pipeline against a local UDP "far end" and
 * print the RTP that comes out, to check DTMF (RFC 4733) and the voice
 * stream on a device without placing a call.
 *
 *   media-loop [AMR-WB|AMR] [keys] [be]
 *
 * Needs PulseAudio's webcall/voipcall devices, as luneos-imsd does.
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <gio/gio.h>
#include <gst/gst.h>
#include <string.h>

typedef struct {
    GSocket *far;
    int voice_pt, dtmf_pt;
    guint voice, events, ends;
    guint32 last_ts, first_voice_ts;
    gboolean have_voice;
    guint32 ssrc_voice, ssrc_dtmf;
} Loop;

static gboolean far_rx(GSocket *sock, GIOCondition cond, gpointer data)
{
    Loop *l = data;
    guint8 b[2048];
    gssize n;

    (void)cond;
    while ((n = g_socket_receive(sock, (gchar *)b, sizeof(b), NULL, NULL)) >= 12) {
        int pt = b[1] & 0x7f;
        gboolean marker = (b[1] & 0x80) != 0;
        guint16 seq = (guint16)(b[2] << 8 | b[3]);
        guint32 ts = (guint32)b[4] << 24 | (guint32)b[5] << 16 | (guint32)b[6] << 8 | b[7];
        guint32 ssrc = (guint32)b[8] << 24 | (guint32)b[9] << 16 | (guint32)b[10] << 8 | b[11];
        gsize hl = 12 + 4 * (b[0] & 0x0f);

        if (pt == l->voice_pt) {
            l->voice++;
            l->last_ts = ts;
            l->ssrc_voice = ssrc;
            if (!l->have_voice) {
                l->have_voice = TRUE;
                l->first_voice_ts = ts;
            }
        } else if (pt == l->dtmf_pt && (gsize)n >= hl + 4) {
            const guint8 *e = b + hl;
            gboolean end = (e[1] & 0x80) != 0;

            l->events++;
            l->ends += end;
            l->ssrc_dtmf = ssrc;
            g_print("dtmf seq %u ts %u (voice ts %u)%s event %u end %d vol %u dur %u\n",
                    seq, ts, l->last_ts, marker ? " M" : "", e[0], end, e[1] & 0x3f,
                    (guint)(e[2] << 8 | e[3]));
        } else {
            g_print("other pt %d len %zd\n", pt, n);
        }
    }
    return G_SOURCE_CONTINUE;
}

typedef struct {
    ImsMedia *m;
    const char *keys;
    gsize i;
    gboolean down;
    GMainLoop *loop;
} Keys;

static gboolean key_step(gpointer data)
{
    Keys *k = data;

    if (k->down) {
        ims_media_dtmf(k->m, 0, FALSE);
        k->down = FALSE;
        return G_SOURCE_CONTINUE;
    }
    if (!k->keys[k->i]) {
        g_main_loop_quit(k->loop);
        return G_SOURCE_REMOVE;
    }
    g_print("key %c: %s\n", k->keys[k->i],
            ims_media_dtmf(k->m, k->keys[k->i], TRUE) ? "sent" : "REFUSED");
    k->i++;
    k->down = TRUE;
    return G_SOURCE_CONTINUE;
}

static gboolean quit_once(gpointer loop)
{
    g_main_loop_quit(loop);
    return G_SOURCE_REMOVE;
}

int main(int argc, char **argv)
{
    const char *codec = argc > 1 ? argv[1] : "AMR-WB";
    Keys k = { .keys = argc > 2 ? argv[2] : "1234" };
    gboolean be = argc > 3 && !strcmp(argv[3], "be");
    Loop l = { 0 };
    GError *e = NULL;
    GInetAddress *lo;
    GSocketAddress *sa;
    ImsSdpMedia remote = { 0 };
    GSource *src;
    int rc = 0;

    gst_init(&argc, &argv);
    l.far = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_DATAGRAM,
                         G_SOCKET_PROTOCOL_UDP, &e);
    lo = g_inet_address_new_from_string("127.0.0.1");
    sa = g_inet_socket_address_new(lo, 0);
    if (!l.far || !g_socket_bind(l.far, sa, FALSE, &e)) {
        g_printerr("far end: %s\n", e->message);
        return 1;
    }
    g_object_unref(sa);
    sa = g_socket_get_local_address(l.far, NULL);
    g_socket_set_blocking(l.far, FALSE);

    remote.addr = g_strdup("127.0.0.1");
    remote.port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(sa));
    remote.codec = g_strdup(codec);
    remote.clock = !strcmp(codec, "AMR-WB") ? 16000 : 8000;
    remote.pt = l.voice_pt = !strcmp(codec, "AMR-WB") ? 97 : 98;
    remote.dtmf_pt = l.dtmf_pt = !strcmp(codec, "AMR-WB") ? 100 : 101;
    remote.octet_align = !be;
    remote.send = remote.recv = TRUE;
    g_object_unref(sa);

    k.m = ims_media_new("127.0.0.1", &e);
    if (!k.m || !ims_media_start(k.m, &remote, &e)) {
        g_printerr("media: %s\n", e ? e->message : "?");
        return 1;
    }
    k.loop = g_main_loop_new(NULL, FALSE);
    src = g_socket_create_source(l.far, G_IO_IN, NULL);
    g_source_set_callback(src, G_SOURCE_FUNC(far_rx), &l, NULL);
    g_source_attach(src, NULL);
    /* a second of voice first, then each key 200 ms down and 200 ms up */
    g_timeout_add(1000, quit_once, k.loop);
    g_main_loop_run(k.loop);
    g_timeout_add(200, key_step, &k);
    g_main_loop_run(k.loop);
    g_timeout_add(600, quit_once, k.loop);
    g_main_loop_run(k.loop);

    g_print("voice packets %u (ssrc %08x), DTMF packets %u with %u end flags (ssrc %08x)\n",
            l.voice, l.ssrc_voice, l.events, l.ends, l.ssrc_dtmf);
    if (!l.voice || !l.events || l.ends < 3 * strlen(k.keys))
        rc = 2;
    ims_media_free(k.m);
    g_object_unref(lo);
    g_object_unref(l.far);
    ims_sdp_media_clear(&remote);
    return rc;
}
