/*
 * SIP transport on our IMS address: the tunnel's inner one (IPv4) or the
 * LTE IMS PDN's (IPv4 or IPv6)
 *
 * UDP sockets on the protected client and server ports, a TCP client from
 * the client port (to the P-CSCF's server port), and a TCP listener on the
 * server port for requests the P-CSCF sends to us over TCP.
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#define _GNU_SOURCE                    /* accept4 */
#include "imsd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAX_STREAM (256 * 1024)

typedef struct {
    ImsTransport *tp;
    int fd;
    guint watch;
    GByteArray *buf;
    char *peer;
    guint16 peer_port;
    guint16 local_port;
    gboolean outgoing;
} Stream;

struct _ImsTransport {
    char *addr;
    guint16 port_c, port_s;
    int udp_c, udp_s, tcp_listen;
    guint w_udp_c, w_udp_s, w_listen;
    GList *streams;
    ImsTpRecvFunc recv;
    gpointer user_data;
};

static void stream_free(Stream *s)
{
    if (s->watch)
        g_source_remove(s->watch);
    if (s->fd >= 0)
        close(s->fd);
    g_byte_array_free(s->buf, TRUE);
    g_free(s->peer);
    g_free(s);
}

static void stream_drop(Stream *s)
{
    s->tp->streams = g_list_remove(s->tp->streams, s);
    s->watch = 0;          /* the source is being removed by returning FALSE */
    stream_free(s);
}

static gboolean stream_in(int fd, GIOCondition cond, gpointer data)
{
    Stream *s = data;
    char chunk[8192];
    ssize_t n;
    gsize len;

    if (cond & (G_IO_HUP | G_IO_ERR)) {
        g_debug("TCP %s:%u closed", s->peer, s->peer_port);
        stream_drop(s);
        return G_SOURCE_REMOVE;
    }
    n = recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return G_SOURCE_CONTINUE;
        stream_drop(s);
        return G_SOURCE_REMOVE;
    }
    g_byte_array_append(s->buf, (const guint8 *)chunk, (guint)n);
    if (s->buf->len > MAX_STREAM) {
        g_warning("TCP %s:%u: no complete SIP message in %u bytes, dropping",
                  s->peer, s->peer_port, s->buf->len);
        stream_drop(s);
        return G_SOURCE_REMOVE;
    }
    while ((len = ims_sip_frame_length((const char *)s->buf->data, s->buf->len))) {
        /* NUL-terminated copy for the parser, all of it: a body (an SMS)
         * may hold NULs, and the parser is given len */
        char *msg = g_malloc(len + 1);

        memcpy(msg, s->buf->data, len);
        msg[len] = '\0';
        g_byte_array_remove_range(s->buf, 0, (guint)len);
        s->tp->recv(s->tp, msg, len, IMS_TP_TCP, s->peer, s->peer_port,
                    s->local_port, s->tp->user_data);
        g_free(msg);
    }
    /* keep-alive CRLFs between messages (RFC 5626) */
    while (s->buf->len >= 2 && s->buf->data[0] == '\r' && s->buf->data[1] == '\n')
        g_byte_array_remove_range(s->buf, 0, 2);
    return G_SOURCE_CONTINUE;
}

static Stream *stream_add(ImsTransport *tp, int fd, const char *peer,
                          guint16 pport, guint16 lport, gboolean outgoing)
{
    Stream *s = g_new0(Stream, 1);

    s->tp = tp;
    s->fd = fd;
    s->buf = g_byte_array_new();
    s->peer = g_strdup(peer);
    s->peer_port = pport;
    s->local_port = lport;
    s->outgoing = outgoing;
    s->watch = g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR, stream_in, s);
    tp->streams = g_list_prepend(tp->streams, s);
    return s;
}

static gboolean udp_in(int fd, GIOCondition cond, gpointer data)
{
    ImsTransport *tp = data;
    char buf[65536];
    struct sockaddr_storage from;
    socklen_t fl = sizeof(from);
    ssize_t n;
    g_autofree char *peer = NULL;
    guint16 pport;

    (void)cond;
    memset(&from, 0, sizeof(from));
    n = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &fl);
    if (n <= 0 || !(peer = ims_addr_from_sockaddr(&from, &pport)))
        return G_SOURCE_CONTINUE;
    buf[n] = '\0';
    tp->recv(tp, buf, (gsize)n, IMS_TP_UDP, peer, pport,
             fd == tp->udp_c ? tp->port_c : tp->port_s, tp->user_data);
    return G_SOURCE_CONTINUE;
}

static gboolean listen_in(int fd, GIOCondition cond, gpointer data)
{
    ImsTransport *tp = data;
    struct sockaddr_storage from;
    socklen_t fl = sizeof(from);
    int c;
    g_autofree char *peer = NULL;
    guint16 pport;

    (void)cond;
    memset(&from, 0, sizeof(from));
    c = accept4(fd, (struct sockaddr *)&from, &fl, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (c < 0)
        return G_SOURCE_CONTINUE;
    if (!(peer = ims_addr_from_sockaddr(&from, &pport))) {
        close(c);
        return G_SOURCE_CONTINUE;
    }
    stream_add(tp, c, peer, pport, tp->port_s, FALSE);
    return G_SOURCE_CONTINUE;
}

static int bound_socket(const char *addr, guint16 port, int type, GError **error)
{
    struct sockaddr_storage sa;
    socklen_t sl;
    int fd = -1;
    int one = 1;

    if (!ims_addr_to_sockaddr(addr, port, &sa, &sl)) {
        errno = EINVAL;
        goto err;
    }
    fd = socket(sa.ss_family, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        goto err;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (sa.ss_family == AF_INET6)
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
    if (bind(fd, (struct sockaddr *)&sa, sl) < 0)
        goto err;
    return fd;
err:
    g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                "socket %s:%u: %s", addr, port, g_strerror(errno));
    if (fd >= 0)
        close(fd);
    return -1;
}

ImsTransport *ims_transport_new(const char *addr, guint16 port_c,
                                guint16 port_s, ImsTpRecvFunc recv,
                                gpointer user_data, GError **error)
{
    ImsTransport *tp = g_new0(ImsTransport, 1);

    tp->addr = g_strdup(addr);
    tp->port_c = port_c;
    tp->port_s = port_s;
    tp->recv = recv;
    tp->user_data = user_data;
    tp->udp_c = tp->udp_s = tp->tcp_listen = -1;
    if ((tp->udp_c = bound_socket(addr, port_c, SOCK_DGRAM, error)) < 0 ||
        (tp->udp_s = bound_socket(addr, port_s, SOCK_DGRAM, error)) < 0 ||
        (tp->tcp_listen = bound_socket(addr, port_s, SOCK_STREAM, error)) < 0) {
        ims_transport_free(tp);
        return NULL;
    }
    if (listen(tp->tcp_listen, 4) < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "listen: %s", g_strerror(errno));
        ims_transport_free(tp);
        return NULL;
    }
    tp->w_udp_c = g_unix_fd_add(tp->udp_c, G_IO_IN, udp_in, tp);
    tp->w_udp_s = g_unix_fd_add(tp->udp_s, G_IO_IN, udp_in, tp);
    tp->w_listen = g_unix_fd_add(tp->tcp_listen, G_IO_IN, listen_in, tp);
    return tp;
}

void ims_transport_free(ImsTransport *tp)
{
    if (!tp)
        return;
    g_list_free_full(tp->streams, (GDestroyNotify)stream_free);
    if (tp->w_udp_c)
        g_source_remove(tp->w_udp_c);
    if (tp->w_udp_s)
        g_source_remove(tp->w_udp_s);
    if (tp->w_listen)
        g_source_remove(tp->w_listen);
    if (tp->udp_c >= 0)
        close(tp->udp_c);
    if (tp->udp_s >= 0)
        close(tp->udp_s);
    if (tp->tcp_listen >= 0)
        close(tp->tcp_listen);
    g_free(tp->addr);
    g_free(tp);
}

guint16 ims_transport_port_c(ImsTransport *tp)
{
    return tp->port_c;
}

guint16 ims_transport_port_s(ImsTransport *tp)
{
    return tp->port_s;
}

static gboolean dst_addr(const char *dst, guint16 port, struct sockaddr_storage *sa,
                         socklen_t *sl, GError **error)
{
    if (!ims_addr_to_sockaddr(dst, port, sa, sl)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "bad address %s", dst ? dst : "");
        return FALSE;
    }
    return TRUE;
}

gboolean ims_transport_send_udp(ImsTransport *tp, gboolean from_server,
                                const char *dst, guint16 dport,
                                const char *data, gsize len, GError **error)
{
    struct sockaddr_storage sa;
    socklen_t sl;

    if (!dst_addr(dst, dport, &sa, &sl, error))
        return FALSE;
    if (sendto(from_server ? tp->udp_s : tp->udp_c, data, len, 0,
               (struct sockaddr *)&sa, sl) < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "sendto %s:%u: %s", dst, dport, g_strerror(errno));
        return FALSE;
    }
    return TRUE;
}

static gboolean write_all(int fd, const char *data, gsize len)
{
    while (len) {
        ssize_t n = send(fd, data, len, MSG_NOSIGNAL);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN) {
                /* small SIP messages on a fresh socket: wait briefly */
                g_usleep(2000);
                continue;
            }
            return FALSE;
        }
        data += n;
        len -= (gsize)n;
    }
    return TRUE;
}

gboolean ims_transport_send_tcp(ImsTransport *tp, const char *dst,
                                guint16 dport, const char *data, gsize len,
                                GError **error)
{
    Stream *s = NULL;
    struct sockaddr_storage sa;
    socklen_t sl;

    for (GList *l = tp->streams; l; l = l->next) {
        Stream *x = l->data;

        if (x->outgoing && x->peer_port == dport && ims_sip_host_is(x->peer, dst)) {
            s = x;
            break;
        }
    }
    if (!s) {
        int fd = bound_socket(tp->addr, tp->port_c, SOCK_STREAM, error);
        int fl;

        if (fd < 0)
            return FALSE;
        if (!dst_addr(dst, dport, &sa, &sl, error)) {
            close(fd);
            return FALSE;
        }
        /* a blocking connect: it runs to the P-CSCF over the tunnel */
        fl = fcntl(fd, F_GETFL);
        fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
        {
            struct timeval tv = { .tv_sec = 10 };

            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        }
        if (connect(fd, (struct sockaddr *)&sa, sl) < 0) {
            g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                        "connect %s:%u: %s", dst, dport, g_strerror(errno));
            close(fd);
            return FALSE;
        }
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        s = stream_add(tp, fd, dst, dport, tp->port_c, TRUE);
    }
    if (!write_all(s->fd, data, len)) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "send to %s:%u: %s", dst, dport, g_strerror(errno));
        tp->streams = g_list_remove(tp->streams, s);
        stream_free(s);
        return FALSE;
    }
    return TRUE;
}

gboolean ims_transport_reply(ImsTransport *tp, ImsTpKind kind,
                             const char *peer, guint16 peer_port,
                             guint16 local_port, const char *data, gsize len,
                             GError **error)
{
    if (kind == IMS_TP_UDP)
        return ims_transport_send_udp(tp, local_port == tp->port_s, peer,
                                      peer_port, data, len, error);
    for (GList *l = tp->streams; l; l = l->next) {
        Stream *x = l->data;

        if (x->peer_port == peer_port && x->local_port == local_port &&
            ims_sip_host_is(x->peer, peer)) {
            if (write_all(x->fd, data, len))
                return TRUE;
            break;
        }
    }
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                "no TCP connection to %s:%u", peer, peer_port);
    return FALSE;
}
