/*
 * luneos-imsd - userspace IMS client for modems that do no IMS
 *
 * Copyright (C) 2026 Herman van Hazendonk <github.com@herrie.org>
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef IMSD_H
#define IMSD_H

#include <glib.h>
#include <gio/gio.h>
#include <stdint.h>
#include <netinet/in.h>

#define IMSD_MAX_PCSCF 4

/* What luneos-vowifi publishes in /run/luneos-vowifi/ims.env */
typedef struct {
    char *vip;                      /* inner IPv4 address, bound by every socket */
    char *pcscf[IMSD_MAX_PCSCF];
    int n_pcscf;
    char *local;                    /* outer (Wi-Fi) address */
    char *epdg;                     /* ePDG outer address */
    guint32 reqid;                  /* the tunnel CHILD_SA's reqid */
} ImsEnv;

ImsEnv *ims_env_load(const char *path, GError **error);
void ims_env_free(ImsEnv *env);
gboolean ims_env_equal(const ImsEnv *a, const ImsEnv *b);
/* Parse the KEY=VALUE text itself (exposed for the tests) */
ImsEnv *ims_env_parse(const char *text, GError **error);

/* The SIM, from oFono */
typedef struct {
    char *modem;
    char *imsi;
    char *mcc;
    char *mnc;
    char *imei;
    char *usim;                     /* USimApplication object path */
} ImsSim;

ImsSim *ims_sim_read(GDBusConnection *bus, const char *modem, GError **error);
void ims_sim_free(ImsSim *sim);

typedef enum {
    IMS_AKA_OK,
    IMS_AKA_SYNC_FAILURE,           /* auts is set */
    IMS_AKA_FAILED
} ImsAkaResult;

typedef struct {
    ImsAkaResult result;
    guint8 res[16];
    gsize res_len;
    guint8 ck[16];
    guint8 ik[16];
    guint8 auts[14];
    char *error;
} ImsAka;

typedef void (*ImsAkaFunc)(const ImsAka *aka, gpointer user_data);
void ims_sim_aka(GDBusConnection *bus, const ImsSim *sim,
                 const guint8 rand[16], const guint8 autn[16],
                 ImsAkaFunc done, gpointer user_data);

/* Identities derived from the USIM (TS 23.003 13.3, 13.4B) */
char *ims_home_domain(const ImsSim *sim);
char *ims_impi(const ImsSim *sim);
char *ims_temp_impu(const ImsSim *sim);
char *ims_instance_urn(const ImsSim *sim);  /* NULL without an IMEI */

/* Digest (RFC 2617 / 3310 AKAv1-MD5) */
typedef struct {
    char *realm;
    char *nonce;
    char *algorithm;
    char *opaque;
    gboolean qop_auth;
} ImsChallenge;

gboolean ims_challenge_parse(const char *www_authenticate, ImsChallenge *out);
void ims_challenge_clear(ImsChallenge *c);
/* returns the Authorization header value; password is the raw RES (or empty
 * for a resync), extra is appended as is (e.g. auts="...") or NULL */
char *ims_digest_authorization(const ImsChallenge *c, const char *username,
                               const char *method, const char *uri,
                               const guint8 *password, gsize password_len,
                               guint32 nc, const char *cnonce,
                               const char *extra);
/* the bare response hash, exposed for the tests */
char *ims_digest_response(const char *username, const char *realm,
                          const guint8 *password, gsize password_len,
                          const char *method, const char *uri,
                          const char *nonce, const char *nc,
                          const char *cnonce, gboolean qop_auth);

/* sec-agree (RFC 3329, TS 33.203) */
typedef struct {
    char *alg;
    char *ealg;
    guint32 spi_c;
    guint32 spi_s;
    guint16 port_c;
    guint16 port_s;
    double q;
} ImsSecMech;

/* Parse Security-Server values (one or several, comma separated) */
GArray *ims_sec_parse(const char *value);         /* of ImsSecMech */
void ims_sec_mech_clear(ImsSecMech *m);
gboolean ims_sec_supported(const ImsSecMech *m);

/* XFRM: the four IMS SAs with their policies, nested in the ePDG tunnel */
typedef struct {
    char *ue;                        /* inner address */
    char *pcscf;
    char *tunnel_local;
    char *tunnel_remote;
    guint32 tunnel_reqid;
    guint16 port_uc, port_us, port_pc, port_ps;
    guint32 spi_uc, spi_us, spi_pc, spi_ps;
    char *alg;
    char *ealg;
    guint8 ik[16];
    guint8 ck[16];
    guint32 reqid_base;
    gboolean installed;
} ImsSaSet;

gboolean ims_xfrm_install(ImsSaSet *set, GError **error);
void ims_xfrm_remove(ImsSaSet *set);
void ims_sa_set_free(ImsSaSet *set);

/* SIP transport: UDP and TCP on the inner address */
typedef struct _ImsTransport ImsTransport;
typedef enum { IMS_TP_UDP, IMS_TP_TCP } ImsTpKind;
typedef void (*ImsTpRecvFunc)(ImsTransport *tp, const char *data, gsize len,
                              ImsTpKind kind, const char *peer_addr,
                              guint16 peer_port, guint16 local_port,
                              gpointer user_data);

ImsTransport *ims_transport_new(const char *addr, guint16 port_c,
                                guint16 port_s, ImsTpRecvFunc recv,
                                gpointer user_data, GError **error);
void ims_transport_free(ImsTransport *tp);
/* UDP from port_c (or from port_s if from_server) */
gboolean ims_transport_send_udp(ImsTransport *tp, gboolean from_server,
                                const char *dst, guint16 dport,
                                const char *data, gsize len, GError **error);
/* TCP from port_c to dst:dport, connecting on first use */
gboolean ims_transport_send_tcp(ImsTransport *tp, const char *dst,
                                guint16 dport, const char *data, gsize len,
                                GError **error);
/* send a response back the way the request came */
gboolean ims_transport_reply(ImsTransport *tp, ImsTpKind kind,
                             const char *peer, guint16 peer_port,
                             guint16 local_port, const char *data, gsize len,
                             GError **error);
guint16 ims_transport_port_c(ImsTransport *tp);
guint16 ims_transport_port_s(ImsTransport *tp);
/* Split complete SIP messages off a TCP stream buffer; exposed for tests.
 * Returns the length of the first complete message or 0. */
gsize ims_sip_frame_length(const char *buf, gsize len);

/* Registration */
typedef enum {
    IMS_REG_IDLE,
    IMS_REG_REGISTERING,
    IMS_REG_REGISTERED,
    IMS_REG_FAILED
} ImsRegState;

const char *ims_reg_state_name(ImsRegState s);

typedef struct _ImsReg ImsReg;
typedef void (*ImsRegStateFunc)(ImsReg *reg, ImsRegState state,
                                gpointer user_data);

ImsReg *ims_reg_new(GDBusConnection *bus, const char *modem,
                    ImsRegStateFunc changed, gpointer user_data);
void ims_reg_free(ImsReg *reg);
void ims_reg_start(ImsReg *reg, const ImsEnv *env);
/* de-register (if registered) and drop the SAs; done() runs when finished */
void ims_reg_stop(ImsReg *reg, GCallback done, gpointer user_data);
ImsRegState ims_reg_state(ImsReg *reg);
const char *const *ims_reg_associated_uris(ImsReg *reg);
const char *ims_reg_pcscf(ImsReg *reg);

/* small helpers */
void ims_random_bytes(void *buf, gsize len);
char *ims_random_token(gsize bytes);
void ims_log_redacted(const char *prefix, const char *text);
void ims_redact_add(const char *secret);

#endif /* IMSD_H */
