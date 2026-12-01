/*
 * The IMS IPsec SAs to the P-CSCF (TS 33.203 7.1), over XFRM netlink
 *
 * Four transport-mode ESP SAs between our address and the P-CSCF. Over
 * the ePDG the traffic already runs inside its tunnel, and Linux builds an
 * outbound bundle from a single policy, so every policy there carries two
 * templates: the transport SA to the P-CSCF, then the tunnel SA to the
 * ePDG (by its reqid). Inbound, the kernel checks the decapsulated path
 * against the same two templates. Over the LTE IMS PDN (no tunnel reqid)
 * a policy has the transport template alone.
 *
 * Our address and the P-CSCF's are IPv4 or IPv6, as the bearer gives
 * (Odido's IMS PDN is IPv6 only); the ePDG tunnel's outer ones are
 * whatever the tunnel is.
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#include "imsd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/netlink.h>
#include <linux/xfrm.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define IMS_POLICY_PRIORITY 1000
#define NL_BUF 2048

typedef struct {
    struct nlmsghdr *nh;
    gsize cap;
} NlMsg;

static void nl_attr(NlMsg *m, unsigned short type, const void *data, gsize len)
{
    struct nlattr *a = (struct nlattr *)((char *)m->nh + NLMSG_ALIGN(m->nh->nlmsg_len));
    gsize alen = NLA_HDRLEN + len;

    g_assert(NLMSG_ALIGN(m->nh->nlmsg_len) + NLA_ALIGN(alen) <= m->cap);
    a->nla_type = type;
    a->nla_len = (unsigned short)alen;
    if (len)
        memcpy((char *)a + NLA_HDRLEN, data, len);
    m->nh->nlmsg_len = (__u32)(NLMSG_ALIGN(m->nh->nlmsg_len) + NLA_ALIGN(alen));
}

static int nl_send(struct nlmsghdr *nh, GError **error)
{
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_XFRM);
    struct sockaddr_nl sa = { .nl_family = AF_NETLINK };
    char buf[NL_BUF] __attribute__((aligned(NLMSG_ALIGNTO * 2)));
    ssize_t n;
    int ret = -EIO;

    if (fd < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "netlink: %s", g_strerror(errno));
        return -errno;
    }
    nh->nlmsg_flags |= NLM_F_REQUEST | NLM_F_ACK;
    nh->nlmsg_seq = g_random_int();
    if (sendto(fd, nh, nh->nlmsg_len, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        ret = -errno;
        goto out;
    }
    n = recv(fd, buf, sizeof(buf), 0);
    if (n < 0) {
        ret = -errno;
        goto out;
    }
    for (struct nlmsghdr *r = (struct nlmsghdr *)buf; NLMSG_OK(r, (unsigned int)n);
         r = NLMSG_NEXT(r, n)) {
        if (r->nlmsg_type == NLMSG_ERROR) {
            struct nlmsgerr *e = NLMSG_DATA(r);

            ret = e->error;
            break;
        }
    }
out:
    close(fd);
    if (ret < 0)
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(-ret),
                    "xfrm: %s", g_strerror(-ret));
    return ret;
}

static ImsXfrmSender sender = nl_send;

void ims_xfrm_set_sender(ImsXfrmSender send)
{
    sender = send ? send : nl_send;
}

static int nl_talk(struct nlmsghdr *nh, GError **error)
{
    return sender(nh, error);
}

/* the address, and its family (0 if it is none) */
static int addr(const char *s, xfrm_address_t *a)
{
    int fam = ims_addr_family(s);

    memset(a, 0, sizeof(*a));
    if (fam == AF_INET)
        inet_pton(AF_INET, s, &a->a4);
    else if (fam == AF_INET6)
        inet_pton(AF_INET6, s, a->a6);
    return fam;
}

static void selector(struct xfrm_selector *sel, const char *src, guint16 sport,
                     const char *dst, guint16 dport, guint8 proto)
{
    memset(sel, 0, sizeof(*sel));
    sel->family = (guint16)addr(src, &sel->saddr);
    addr(dst, &sel->daddr);
    sel->prefixlen_s = sel->prefixlen_d = sel->family == AF_INET6 ? 128 : 32;
    sel->proto = proto;
    if (sport) {
        sel->sport = htons(sport);
        sel->sport_mask = 0xffff;
    }
    if (dport) {
        sel->dport = htons(dport);
        sel->dport_mask = 0xffff;
    }
}

static void lifetime_inf(struct xfrm_lifetime_cfg *l)
{
    l->soft_byte_limit = XFRM_INF;
    l->hard_byte_limit = XFRM_INF;
    l->soft_packet_limit = XFRM_INF;
    l->hard_packet_limit = XFRM_INF;
}

static gboolean add_sa(ImsSaSet *set, const char *src, const char *dst,
                       guint32 spi, guint32 reqid, GError **error)
{
    char buf[NL_BUF] __attribute__((aligned(NLMSG_ALIGNTO * 2)));
    NlMsg m = { (struct nlmsghdr *)buf, sizeof(buf) };
    struct xfrm_usersa_info *sa;
    struct {
        struct xfrm_algo_auth a;
        char key[20];
    } auth;
    struct {
        struct xfrm_algo a;
        char key[16];
    } enc;
    gboolean sha1 = !g_strcmp0(set->alg, "hmac-sha-1-96");
    gboolean aes = !g_strcmp0(set->ealg, "aes-cbc");

    memset(buf, 0, sizeof(buf));
    m.nh->nlmsg_len = NLMSG_LENGTH(sizeof(*sa));
    m.nh->nlmsg_type = XFRM_MSG_NEWSA;
    m.nh->nlmsg_flags = NLM_F_CREATE | NLM_F_EXCL;
    sa = NLMSG_DATA(m.nh);
    selector(&sa->sel, src, 0, dst, 0, 0);
    addr(dst, &sa->id.daddr);
    sa->id.spi = htonl(spi);
    sa->id.proto = IPPROTO_ESP;
    sa->family = (guint16)addr(src, &sa->saddr);
    lifetime_inf(&sa->lft);
    sa->reqid = reqid;
    sa->mode = XFRM_MODE_TRANSPORT;

    /* TS 33.203 Annex I: HMAC-SHA-1-96 keyed with IK extended by 32 zero bits */
    memset(&auth, 0, sizeof(auth));
    g_strlcpy(auth.a.alg_name, sha1 ? "hmac(sha1)" : "hmac(md5)",
              sizeof(auth.a.alg_name));
    memcpy(auth.key, set->ik, 16);
    auth.a.alg_key_len = sha1 ? 160 : 128;
    auth.a.alg_trunc_len = 96;
    nl_attr(&m, XFRMA_ALG_AUTH_TRUNC, &auth,
            sizeof(auth.a) + (sha1 ? 20 : 16));

    memset(&enc, 0, sizeof(enc));
    if (aes) {
        g_strlcpy(enc.a.alg_name, "cbc(aes)", sizeof(enc.a.alg_name));
        memcpy(enc.key, set->ck, 16);
        enc.a.alg_key_len = 128;
        nl_attr(&m, XFRMA_ALG_CRYPT, &enc, sizeof(enc.a) + 16);
    } else {
        g_strlcpy(enc.a.alg_name, "ecb(cipher_null)", sizeof(enc.a.alg_name));
        enc.a.alg_key_len = 0;
        nl_attr(&m, XFRMA_ALG_CRYPT, &enc, sizeof(enc.a));
    }
    memset(&auth, 0, sizeof(auth));
    memset(&enc, 0, sizeof(enc));
    if (nl_talk(m.nh, error) < 0) {
        memset(buf, 0, sizeof(buf));
        return FALSE;
    }
    memset(buf, 0, sizeof(buf));
    return TRUE;
}

static void del_sa(const char *dst, guint32 spi)
{
    char buf[NL_BUF] __attribute__((aligned(NLMSG_ALIGNTO * 2)));
    struct nlmsghdr *nh = (struct nlmsghdr *)buf;
    struct xfrm_usersa_id *id;

    memset(buf, 0, sizeof(buf));
    nh->nlmsg_len = NLMSG_LENGTH(sizeof(*id));
    nh->nlmsg_type = XFRM_MSG_DELSA;
    id = NLMSG_DATA(nh);
    id->family = (guint16)addr(dst, &id->daddr);
    id->spi = htonl(spi);
    id->proto = IPPROTO_ESP;
    nl_talk(nh, NULL);
}

static void tmpl(struct xfrm_user_tmpl *t, const char *src, const char *dst,
                 guint8 mode, guint32 reqid)
{
    memset(t, 0, sizeof(*t));
    addr(dst, &t->id.daddr);
    t->id.proto = IPPROTO_ESP;
    t->family = (guint16)addr(src, &t->saddr);
    t->reqid = reqid;
    t->mode = mode;
    t->aalgos = ~0u;
    t->ealgos = ~0u;
    t->calgos = ~0u;
}

static gboolean policy(ImsSaSet *set, gboolean add, gboolean out,
                       const char *src, guint16 sport, const char *dst,
                       guint16 dport, guint8 proto, guint32 reqid,
                       GError **error)
{
    char buf[NL_BUF] __attribute__((aligned(NLMSG_ALIGNTO * 2)));
    NlMsg m = { (struct nlmsghdr *)buf, sizeof(buf) };

    memset(buf, 0, sizeof(buf));
    if (add) {
        struct xfrm_userpolicy_info *p;
        struct xfrm_user_tmpl t[2];

        m.nh->nlmsg_len = NLMSG_LENGTH(sizeof(*p));
        m.nh->nlmsg_type = XFRM_MSG_NEWPOLICY;
        m.nh->nlmsg_flags = NLM_F_CREATE | NLM_F_EXCL;
        p = NLMSG_DATA(m.nh);
        selector(&p->sel, src, sport, dst, dport, proto);
        lifetime_inf(&p->lft);
        p->priority = IMS_POLICY_PRIORITY;
        p->dir = out ? XFRM_POLICY_OUT : XFRM_POLICY_IN;
        p->action = XFRM_POLICY_ALLOW;
        p->share = XFRM_SHARE_ANY;
        tmpl(&t[0], src, dst, XFRM_MODE_TRANSPORT, reqid);
        if (!set->tunnel_reqid) {
            /* the LTE IMS PDN: no tunnel around it */
            nl_attr(&m, XFRMA_TMPL, t, sizeof(t[0]));
            return nl_talk(m.nh, error) >= 0;
        }
        if (out)
            tmpl(&t[1], set->tunnel_local, set->tunnel_remote,
                 XFRM_MODE_TUNNEL, set->tunnel_reqid);
        else
            tmpl(&t[1], set->tunnel_remote, set->tunnel_local,
                 XFRM_MODE_TUNNEL, set->tunnel_reqid);
        nl_attr(&m, XFRMA_TMPL, t, sizeof(t));
    } else {
        struct xfrm_userpolicy_id *id;

        m.nh->nlmsg_len = NLMSG_LENGTH(sizeof(*id));
        m.nh->nlmsg_type = XFRM_MSG_DELPOLICY;
        id = NLMSG_DATA(m.nh);
        selector(&id->sel, src, sport, dst, dport, proto);
        id->dir = out ? XFRM_POLICY_OUT : XFRM_POLICY_IN;
    }
    return nl_talk(m.nh, error) >= 0;
}

typedef struct {
    gboolean out;
    guint16 sport, dport;
    guint32 spi;
    guint32 reqid_off;
} SaDef;

static void sa_defs(const ImsSaSet *s, SaDef d[4])
{
    /* outbound SPIs are the P-CSCF's, inbound ones ours (TS 33.203 7.1) */
    d[0] = (SaDef){ TRUE, s->port_uc, s->port_ps, s->spi_ps, 1 };
    d[1] = (SaDef){ TRUE, s->port_us, s->port_pc, s->spi_pc, 2 };
    d[2] = (SaDef){ FALSE, s->port_pc, s->port_us, s->spi_us, 3 };
    d[3] = (SaDef){ FALSE, s->port_ps, s->port_uc, s->spi_uc, 4 };
}

static void remove_upto(ImsSaSet *set, int nsa, int npol)
{
    SaDef d[4];
    static const guint8 protos[2] = { IPPROTO_UDP, IPPROTO_TCP };

    sa_defs(set, d);
    for (int i = 0; i < 8 && i < npol; i++) {
        const SaDef *x = &d[i / 2];

        policy(set, FALSE, x->out, x->out ? set->ue : set->pcscf, x->sport,
               x->out ? set->pcscf : set->ue, x->dport, protos[i % 2], 0, NULL);
    }
    for (int i = 0; i < 4 && i < nsa; i++)
        del_sa(d[i].out ? set->pcscf : set->ue, d[i].spi);
}

gboolean ims_xfrm_install(ImsSaSet *set, GError **error)
{
    SaDef d[4];
    static const guint8 protos[2] = { IPPROTO_UDP, IPPROTO_TCP };
    int nsa = 0, npol = 0;
    int fam = ims_addr_family(set->ue);

    if (!fam || ims_addr_family(set->pcscf) != fam) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "xfrm: %s and the P-CSCF %s are not addresses of one family",
                    set->ue ? set->ue : "", set->pcscf ? set->pcscf : "");
        return FALSE;
    }
    if (set->tunnel_reqid && (!ims_addr_family(set->tunnel_local) ||
                              ims_addr_family(set->tunnel_remote) !=
                                  ims_addr_family(set->tunnel_local))) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "xfrm: bad tunnel addresses");
        return FALSE;
    }
    sa_defs(set, d);
    for (; nsa < 4; nsa++) {
        const SaDef *x = &d[nsa];

        if (!add_sa(set, x->out ? set->ue : set->pcscf,
                    x->out ? set->pcscf : set->ue, x->spi,
                    set->reqid_base + x->reqid_off, error))
            goto fail;
    }
    for (; npol < 8; npol++) {
        const SaDef *x = &d[npol / 2];

        if (!policy(set, TRUE, x->out, x->out ? set->ue : set->pcscf, x->sport,
                    x->out ? set->pcscf : set->ue, x->dport, protos[npol % 2],
                    set->reqid_base + x->reqid_off, error))
            goto fail;
    }
    set->installed = TRUE;
    return TRUE;

fail:
    remove_upto(set, nsa, npol);
    return FALSE;
}

void ims_xfrm_remove(ImsSaSet *set)
{
    if (!set || !set->installed)
        return;
    remove_upto(set, 4, 8);
    set->installed = FALSE;
}

void ims_sa_set_free(ImsSaSet *set)
{
    if (!set)
        return;
    ims_xfrm_remove(set);
    g_free(set->ue);
    g_free(set->pcscf);
    g_free(set->tunnel_local);
    g_free(set->tunnel_remote);
    g_free(set->alg);
    g_free(set->ealg);
    memset(set->ik, 0, sizeof(set->ik));
    memset(set->ck, 0, sizeof(set->ck));
    g_free(set);
}
