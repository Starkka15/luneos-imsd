/*
 * Socket addresses from and to text, IPv4 or IPv6
 *
 * The ePDG tunnel's inner address is IPv4; the LTE IMS PDN may give only
 * IPv6 (Odido). The sockets that bind and send go through here, so either
 * works.
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <arpa/inet.h>
#include <string.h>

gboolean ims_addr_to_sockaddr(const char *s, guint16 port, struct sockaddr_storage *ss,
                              socklen_t *len)
{
    memset(ss, 0, sizeof(*ss));
    switch (ims_addr_family(s)) {
    case AF_INET: {
        struct sockaddr_in *sin = (struct sockaddr_in *)(void *)ss;

        sin->sin_family = AF_INET;
        sin->sin_port = htons(port);
        inet_pton(AF_INET, s, &sin->sin_addr);
        *len = sizeof(*sin);
        return TRUE;
    }
    case AF_INET6: {
        struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)(void *)ss;

        sin6->sin6_family = AF_INET6;
        sin6->sin6_port = htons(port);
        inet_pton(AF_INET6, s, &sin6->sin6_addr);
        *len = sizeof(*sin6);
        return TRUE;
    }
    default:
        *len = 0;
        return FALSE;
    }
}

char *ims_addr_from_sockaddr(const struct sockaddr_storage *ss, guint16 *port)
{
    char buf[INET6_ADDRSTRLEN];

    if (ss->ss_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)(const void *)ss;

        if (port)
            *port = ntohs(sin->sin_port);
        return g_strdup(inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)));
    }
    if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)(const void *)ss;

        if (port)
            *port = ntohs(sin6->sin6_port);
        /* an IPv4-mapped peer is the IPv4 address it maps */
        if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr))
            return g_strdup(inet_ntop(AF_INET, &sin6->sin6_addr.s6_addr[12], buf,
                                      sizeof(buf)));
        return g_strdup(inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf)));
    }
    if (port)
        *port = 0;
    return NULL;
}
