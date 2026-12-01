/*
 * The LTE IMS PDN's interface, set up by hand
 *
 * oFono hands over the IMS context's settings and leaves the interface
 * alone, and connman only sets up internet contexts. So imsd does it:
 * the link up, the PDN's address on it, and a routing table of its own
 * for traffic from that address (a rule from the address, a default
 * route in the table out of the interface), so IMS goes over the PDN
 * whatever the main default route is.
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/fib_rules.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define NL_BUF 512

typedef struct {
    struct nlmsghdr *nh;
    gsize size;
} Msg;

static gboolean start(Msg *m, guint8 *buf, gsize size, guint16 type, guint16 flags,
                      const void *hdr, gsize hdr_len)
{
    if (size < NLMSG_SPACE(hdr_len))
        return FALSE;
    memset(buf, 0, size);
    m->nh = (struct nlmsghdr *)(void *)buf;
    m->size = size;
    m->nh->nlmsg_len = (guint32)NLMSG_LENGTH(hdr_len);
    m->nh->nlmsg_type = type;
    m->nh->nlmsg_flags = (guint16)(NLM_F_REQUEST | NLM_F_ACK | flags);
    memcpy(NLMSG_DATA(m->nh), hdr, hdr_len);
    return TRUE;
}

static gboolean attr(Msg *m, guint16 type, const void *data, gsize len)
{
    gsize at = NLMSG_ALIGN(m->nh->nlmsg_len);
    struct rtattr *a;

    if (at + RTA_SPACE(len) > m->size)
        return FALSE;
    a = (struct rtattr *)(void *)((guint8 *)m->nh + at);
    a->rta_type = type;
    a->rta_len = (unsigned short)RTA_LENGTH(len);
    memcpy(RTA_DATA(a), data, len);
    m->nh->nlmsg_len = (guint32)(at + RTA_SPACE(len));
    return TRUE;
}

static gboolean attr_u32(Msg *m, guint16 type, guint32 v)
{
    return attr(m, type, &v, sizeof(v));
}

static gboolean attr_ip4(Msg *m, guint16 type, const char *addr)
{
    struct in_addr a;

    return addr && inet_pton(AF_INET, addr, &a) == 1 && attr(m, type, &a, sizeof(a));
}

gsize ims_rtnl_link_up(guint8 *buf, gsize size, int ifindex)
{
    struct ifinfomsg h = { .ifi_family = AF_UNSPEC, .ifi_index = ifindex,
                           .ifi_flags = IFF_UP, .ifi_change = IFF_UP };
    Msg m;

    return start(&m, buf, size, RTM_NEWLINK, 0, &h, sizeof(h)) ? m.nh->nlmsg_len : 0;
}

gsize ims_rtnl_addr(guint8 *buf, gsize size, gboolean add, int ifindex, const char *addr,
                    guint prefix)
{
    struct ifaddrmsg h = { .ifa_family = AF_INET, .ifa_prefixlen = (guint8)prefix,
                           .ifa_scope = RT_SCOPE_UNIVERSE, .ifa_index = (guint32)ifindex };
    Msg m;

    if (prefix > 32 ||
        !start(&m, buf, size, add ? RTM_NEWADDR : RTM_DELADDR,
               add ? NLM_F_CREATE | NLM_F_REPLACE : 0, &h, sizeof(h)) ||
        !attr_ip4(&m, IFA_LOCAL, addr) || !attr_ip4(&m, IFA_ADDRESS, addr))
        return 0;
    return m.nh->nlmsg_len;
}

gsize ims_rtnl_rule(guint8 *buf, gsize size, gboolean add, const char *from, guint32 table,
                    guint32 priority)
{
    struct fib_rule_hdr h = { .family = AF_INET, .src_len = 32, .action = FR_ACT_TO_TBL };
    Msg m;

    if (!start(&m, buf, size, add ? RTM_NEWRULE : RTM_DELRULE,
               add ? NLM_F_CREATE | NLM_F_EXCL : 0, &h, sizeof(h)) ||
        !attr_ip4(&m, FRA_SRC, from) || !attr_u32(&m, FRA_TABLE, table) ||
        !attr_u32(&m, FRA_PRIORITY, priority))
        return 0;
    return m.nh->nlmsg_len;
}

gsize ims_rtnl_default_route(guint8 *buf, gsize size, gboolean add, int ifindex,
                             const char *gateway, const char *src, guint32 table)
{
    struct rtmsg h = { .rtm_family = AF_INET, .rtm_table = RT_TABLE_UNSPEC,
                       .rtm_protocol = RTPROT_STATIC, .rtm_type = RTN_UNICAST,
                       .rtm_scope = gateway ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK };
    Msg m;

    if (!start(&m, buf, size, add ? RTM_NEWROUTE : RTM_DELROUTE,
               add ? NLM_F_CREATE | NLM_F_REPLACE : 0, &h, sizeof(h)) ||
        !attr_u32(&m, RTA_TABLE, table) || !attr_u32(&m, RTA_OIF, (guint32)ifindex) ||
        !attr_ip4(&m, RTA_PREFSRC, src) ||
        (gateway && !attr_ip4(&m, RTA_GATEWAY, gateway)))
        return 0;
    return m.nh->nlmsg_len;
}

/* send one request and read its ack; ok_errno is taken as success */
static gboolean talk(const guint8 *msg, gsize len, int ok_errno, GError **error)
{
    struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
    guint8 buf[NL_BUF] __attribute__((aligned(NLMSG_ALIGNTO)));
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    ssize_t n;
    int err = 0;

    if (fd < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "rtnetlink: %s",
                    g_strerror(errno));
        return FALSE;
    }
    if (sendto(fd, msg, len, 0, (struct sockaddr *)&kernel, sizeof(kernel)) < 0) {
        err = errno;
    } else if ((n = recv(fd, buf, sizeof(buf), 0)) < (ssize_t)NLMSG_LENGTH(sizeof(struct nlmsgerr))) {
        err = n < 0 ? errno : EPROTO;
    } else {
        const struct nlmsghdr *h = (const struct nlmsghdr *)(const void *)buf;

        if (h->nlmsg_type == NLMSG_ERROR)
            err = -((const struct nlmsgerr *)NLMSG_DATA(h))->error;
    }
    close(fd);
    if (err && err != ok_errno) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(err), "rtnetlink: %s",
                    g_strerror(err));
        return FALSE;
    }
    return TRUE;
}

#define IMS_RT_TABLE 1771               /* imsd's own; any unused number */
#define IMS_RULE_PRIORITY 1771

gboolean ims_netcfg_up(const ImsEnv *env, GError **error)
{
    guint8 buf[NL_BUF] __attribute__((aligned(NLMSG_ALIGNTO)));
    int idx = env->iface ? (int)if_nametoindex(env->iface) : 0;
    gsize n;

    if (!idx) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no interface %s",
                    env->iface ? env->iface : "");
        return FALSE;
    }
    n = ims_rtnl_link_up(buf, sizeof(buf), idx);
    if (!talk(buf, n, 0, error))
        return FALSE;
    n = ims_rtnl_addr(buf, sizeof(buf), TRUE, idx, env->vip, env->prefix);
    if (!n || !talk(buf, n, 0, error))
        return FALSE;
    n = ims_rtnl_default_route(buf, sizeof(buf), TRUE, idx, env->gateway, env->vip,
                               IMS_RT_TABLE);
    if (!n || !talk(buf, n, 0, error))
        return FALSE;
    n = ims_rtnl_rule(buf, sizeof(buf), TRUE, env->vip, IMS_RT_TABLE, IMS_RULE_PRIORITY);
    return n && talk(buf, n, EEXIST, error);
}

/* undone as far as it goes; the interface itself is oFono's */
void ims_netcfg_down(const ImsEnv *env)
{
    guint8 buf[NL_BUF] __attribute__((aligned(NLMSG_ALIGNTO)));
    int idx = env->iface ? (int)if_nametoindex(env->iface) : 0;
    gsize n;

    n = ims_rtnl_rule(buf, sizeof(buf), FALSE, env->vip, IMS_RT_TABLE, IMS_RULE_PRIORITY);
    if (n)
        talk(buf, n, ENOENT, NULL);
    if (!idx)
        return;                         /* gone with its addresses and routes */
    n = ims_rtnl_default_route(buf, sizeof(buf), FALSE, idx, env->gateway, env->vip,
                               IMS_RT_TABLE);
    if (n)
        talk(buf, n, ESRCH, NULL);
    n = ims_rtnl_addr(buf, sizeof(buf), FALSE, idx, env->vip, env->prefix);
    if (n)
        talk(buf, n, EADDRNOTAVAIL, NULL);
}
