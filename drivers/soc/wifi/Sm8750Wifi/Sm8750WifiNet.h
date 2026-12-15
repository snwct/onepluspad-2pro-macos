/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Sm8750Wifi's network boundary (level 8, docs/drivers/wifi.md section 13.7): the two interfaces through which frames and keys
 * cross between Sm8750Wifi (the kext that owns the chip and its data path) and the rest of macOS. C, no other header than
 * <stdint.h>, so that user space includes the same file the kexts do.
 *
 *   1. In the kernel, Sm8750Wifi <-> Sm8750WifiEthernet (en0): 802.3 frames both ways and the link's state. Sm8750WifiEthernet
 *      links against Sm8750Wifi (a library dependency) and calls the three functions below.
 *   2. Kernel <-> user space, the 802.1X port: a kernel control socket (PF_SYSTEM / SYSPROTO_CONTROL, root only, one client at
 *      a time) over which the four-way handshake runs in user space. EAPOL frames come up on it (never on en0), EAPOL frames go
 *      down on it, and the keys the handshake derives are installed and the port opened (authorized) through it.
 *
 * What never crosses either: the network's name, the passphrase and the PMK (user space has them: it wrote the join profile);
 * the kext logs lengths and states only, never an address, a frame's bytes or a key.
 *
 * All multi-byte fields are little-endian (the tablet's own order). Every structure is packed and has a fixed size; a message
 * is the header and then exactly the structure its type names (EAPOL messages: the header, a small fixed part, the PDU).
 */
#ifndef SM8750_WIFI_NET_H
#define SM8750_WIFI_NET_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================ 1. Sm8750Wifi <-> Sm8750WifiEthernet (in the kernel)
 * Frames are Ethernet II as en0 carries them: destination, source, type, payload; 14 to SM8750_WIFI_NET_FRAME_MAX bytes, no
 * FCS. The station's frames must carry the station's own address as their source (the firmware drops others): en0 takes the
 * address Sm8750Wifi publishes as the registry property sm8750-wifi-mac, and the link callback passes it again.
 *
 * Received frames: every frame of the associated access point except EAPOL (type 0x888e, which goes to the 802.1X port) is
 * given to `input`, on Sm8750Wifi's own thread, only while the link is up; `flush` submits the queued batch at the end of a
 * poll or before an EAPOL handoff. The frame lives only during `input` (copy it). `csum_valid` carries SM8750_WIFI_CSUM_*
 * bits verified by hardware.
 * Sent frames: sm8750_wifi_net_send / sm8750_wifi_net_send_mbuf copy the frame into Sm8750Wifi's queue and return at once; the
 * queue is drained by Sm8750Wifi's thread. Only while the link is up (after the authorization): ENETDOWN otherwise.
 * The link: `link(ctx, SM8750_WIFI_LINK_DATA, mac, rate_mbps)` when the port is authorized (open networks: right after
 * the association; WPA2/WPA3/Enterprise: when the 802.1X client sends SM8750_WIFI_8021X_AUTHORIZE),
 * `link(ctx, SM8750_WIFI_LINK_EAP, mac, 0)` during an enterprise association before authorization (opens en0's TX queue
 * for PF_NDRV EAPOL-EAP frames only, keeping IFF_RUNNING and kIONetworkLinkActive clear), and
 * `link(ctx, SM8750_WIFI_LINK_DOWN, mac, 0)` when the association ends. */
#define SM8750_WIFI_NET_VERSION 3u
#define SM8750_WIFI_NET_FRAME_MAX 1600u
#define SM8750_WIFI_NET_QUEUE_SLOTS 512u

enum {
  SM8750_WIFI_LINK_DOWN = 0,
  SM8750_WIFI_LINK_DATA = 1,
  SM8750_WIFI_LINK_EAP = 2
};

/* Hardware TCP/IP checksum offload flags shared across the kext boundary (RX verified / TX requested). */
#define SM8750_WIFI_CSUM_IP4  (1u << 0)
#define SM8750_WIFI_CSUM_TCP4 (1u << 1)
#define SM8750_WIFI_CSUM_UDP4 (1u << 2)
#define SM8750_WIFI_CSUM_TCP6 (1u << 3)
#define SM8750_WIFI_CSUM_UDP6 (1u << 4)
#define SM8750_WIFI_CSUM_MASK \
  (SM8750_WIFI_CSUM_IP4 | SM8750_WIFI_CSUM_TCP4 | SM8750_WIFI_CSUM_UDP4 | SM8750_WIFI_CSUM_TCP6 | SM8750_WIFI_CSUM_UDP6)

struct sm8750_wifi_net_client {
  uint32_t version;                                                                      /* SM8750_WIFI_NET_VERSION */
  void *ctx;                                                                             /* given back to callbacks */
  void (*input)(void *ctx, const uint8_t *frame, uint32_t length, uint32_t csum_valid);  /* a received frame */
  void (*flush)(void *ctx);                                                              /* submit queued input frames */
  void (*link)(void *ctx, int state, const uint8_t *mac, uint32_t rate_mbps);            /* SM8750_WIFI_LINK_*, MAC (6 B), rate */
};

/* 0, or EBUSY (a client is attached already), EINVAL (a field missing, another version). The client is called as soon as
 * this returns (the link callback first, with the state at that moment). */
int sm8750_wifi_net_attach(const struct sm8750_wifi_net_client *client);
/* Queue-aware clients receive these calls under the same detach barrier as input/link. */
enum sm8750_wifi_queue_action { SM8750_WIFI_TX_RESUME, SM8750_WIFI_TX_DROP_COUNT };
typedef uint32_t (*sm8750_wifi_queue_handler)(void *ctx, enum sm8750_wifi_queue_action action);
int sm8750_wifi_net_attach_queue(const struct sm8750_wifi_net_client *client, sm8750_wifi_queue_handler handler);
struct __mbuf;
/* Copies the mbuf without consuming it. EAGAIN lets IOBasicOutputQueue retain and retry it. */
int sm8750_wifi_net_send_mbuf(void *ctx, struct __mbuf *packet, uint32_t length, int can_retry, uint32_t csum_flags);
/* Returns when no callback of the client runs and none will start. Never call it from inside a callback. */
void sm8750_wifi_net_detach(void *ctx);
/* 0 queued, ENETDOWN (no link), ENOBUFS (the queue is full: the frame is dropped), EMSGSIZE (shorter than 14 bytes or longer
 * than SM8750_WIFI_NET_FRAME_MAX). Any thread, never blocks for long (a short lock). */
int sm8750_wifi_net_send(const uint8_t *frame, uint32_t length);

/* ============================================================================== 2. the 802.1X port (kernel <-> user space)
 * The socket:  int s = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
 *              struct ctl_info info = {0}; strlcpy(info.ctl_name, SM8750_WIFI_8021X_CONTROL, sizeof info.ctl_name);
 *              ioctl(s, CTLIOCGINFO, &info);
 *              struct sockaddr_ctl sc = {sizeof sc, AF_SYSTEM, AF_SYS_CONTROL, info.ctl_id, 0};
 *              connect(s, (struct sockaddr *)&sc, sizeof sc);
 * Root only (the control is privileged). One client at a time: a second connect fails with EBUSY. The control exists only
 * with sm8750-wifi=8 (or higher); while level 8 has not reached the join the socket connects and simply hears nothing yet.
 * Each send() is one message and each recv() returns one message (datagrams; give recv a buffer of SM8750_WIFI_8021X_MSG_MAX).
 *
 * The exchange for WPA2-PSK (the four-way handshake and the group key, IEEE 802.11 section 12.7):
 *   kext -> client  LINK          on connect, and again at every change: state ASSOCIATED, the generation, both addresses,
 *                                 both RSN elements (what the handshake's MIC and its checks need)
 *   kext -> client  EAPOL_RX      message 1 (and 3) of the handshake from the access point
 *   client -> kext  EAPOL_TX      message 2 (and 4): the kext adds the Ethernet header (to the access point, from the station)
 *   client -> kext  KEY           the pairwise key (TK) once message 3 checked out; then the group key (GTK, its index and RSC)
 *   kext -> client  RESULT        for each KEY: the firmware's completion (status 0 is success)
 *   client -> kext  AUTHORIZE     the port opens: data frames flow and en0's link comes up
 *   kext -> client  LINK          state AUTHORIZED
 * Open networks need none of it: the kext authorizes by itself and the client only sees LINK messages.
 * Every request names the generation of the LINK message it answers; a request of an older association is refused (ESTALE),
 * so a slow client can never install a key into the next association.
 *
 * Order rules the firmware imposes (the kext enforces them): the pairwise key before the group key (a group key that comes
 * first is held and installed right after the pairwise key's completion); EAPOL_TX only while the state is ASSOCIATED or
 * AUTHORIZED; KEY and AUTHORIZE only while ASSOCIATED or AUTHORIZED. */
#define SM8750_WIFI_8021X_CONTROL "org.erhai.driver.Sm8750Wifi.8021x"
#define SM8750_WIFI_8021X_VERSION 1u
#define SM8750_WIFI_8021X_MSG_MAX 2048u
#define SM8750_WIFI_8021X_EAPOL_MAX 1500u   /* an EAPOL PDU, from its version byte on */
#define SM8750_WIFI_POST_JOIN_DISCONNECT_GRACE_MS 500u

struct sm8750_wifi_8021x_hdr {
  uint16_t type;     /* SM8750_WIFI_8021X_* below */
  uint16_t length;   /* the whole message, this header included */
  uint32_t seq;      /* client -> kext: the client's own number, given back in the RESULT; kext -> client: a counter */
} __attribute__((packed));

enum {
  /* kext -> client */
  SM8750_WIFI_8021X_LINK = 1,        /* struct sm8750_wifi_8021x_link */
  SM8750_WIFI_8021X_EAPOL_RX = 2,    /* struct sm8750_wifi_8021x_eapol, then the PDU */
  SM8750_WIFI_8021X_RESULT = 3,      /* struct sm8750_wifi_8021x_result */
  SM8750_WIFI_8021X_PROFILE = 4,     /* struct sm8750_wifi_8021x_profile; ephemeral menu credential */
  SM8750_WIFI_8021X_AUTH_RX = 5,     /* struct sm8750_wifi_8021x_auth: AP SAE auth frame payload */
  SM8750_WIFI_8021X_PMK = 6,         /* struct sm8750_wifi_8021x_pmk: native enterprise PMK from SET 3 */
  /* client -> kext */
  SM8750_WIFI_8021X_EAPOL_TX = 16,   /* struct sm8750_wifi_8021x_eapol (src ignored), then the PDU */
  SM8750_WIFI_8021X_KEY = 17,        /* struct sm8750_wifi_8021x_key */
  SM8750_WIFI_8021X_AUTHORIZE = 18,  /* struct sm8750_wifi_8021x_request */
  SM8750_WIFI_8021X_LINK_QUERY = 19, /* struct sm8750_wifi_8021x_request (generation ignored): a LINK message comes back */
  SM8750_WIFI_8021X_LEAVE = 20,      /* struct sm8750_wifi_8021x_request: the client gives up (a wrong passphrase, say): the
                                       kext deauthenticates and the association ends (the LINK message says so) */
  SM8750_WIFI_8021X_AUTH_TX = 21     /* struct sm8750_wifi_8021x_auth: STA SAE commit/confirm or confirm verdict */
};

#define SM8750_WIFI_8021X_AUTH_COMMIT_BYTES 98u   /* group id 2 + scalar 32 + element 64 */
#define SM8750_WIFI_8021X_AUTH_CONFIRM_BYTES 34u  /* send-confirm 2 + confirm 32 */
#define SM8750_WIFI_8021X_AUTH_PAYLOAD_MAX SM8750_WIFI_8021X_AUTH_COMMIT_BYTES
#define SM8750_WIFI_8021X_AUTH_PMKID_BYTES 16u
#define SM8750_WIFI_8021X_AUTH_TX_COMMIT 1u
#define SM8750_WIFI_8021X_AUTH_TX_CONFIRM 2u
#define SM8750_WIFI_SAE_H2E_STATUS 126u  /* commit only */
#define SM8750_WIFI_RSNXE_ID 244u
#define SM8750_WIFI_RSNXE_H2E 0x20u
#define SM8750_WIFI_8021X_AUTH_TX_VERIFIED 3u  /* local verdict, no frame, status or payload */
#define SM8750_WIFI_8021X_AUTH_TX_MISMATCH 4u  /* local confirm MIC mismatch, no frame, status or payload */

struct sm8750_wifi_8021x_auth {
  uint32_t generation;
  uint16_t transaction;   /* 1 commit, 2 confirm, 3/4 local confirm verdicts */
  uint16_t payload_len;   /* commit: 98, confirm: 34, local verdicts: 0 */
  uint16_t status;        /* frame status (0 H&P / confirm, 126 H2E commit) */
  uint8_t pmkid_len;      /* AUTH_TX only: 0 or 16 */
  uint8_t reserved;
  uint8_t payload[SM8750_WIFI_8021X_AUTH_PAYLOAD_MAX];
  uint8_t pmkid[SM8750_WIFI_8021X_AUTH_PMKID_BYTES];
} __attribute__((packed));

/* A menu SET 20 has no root-only file for the supplicant to read.  The kext sends
 * this short-lived profile over the privileged control socket before LINK/EAPOL;
 * it is never logged or written to disk. */
struct sm8750_wifi_8021x_profile {
  uint32_t version;
  uint32_t generation;
  uint8_t security;                /* 0 open, 1 WPA2-PSK, 2 WPA3-SAE */
  uint8_t ssid_len;
  uint8_t psk_len;                 /* 0, 8..63 passphrase, or 64 hex PMK */
  uint8_t reserved;
  uint8_t ssid[32];
  uint8_t psk[64];
} __attribute__((packed));
static const uint32_t SM8750_WIFI_8021X_PROFILE_VERSION = 1u;

#define SM8750_WIFI_8021X_PMK_VERSION 1u
#define SM8750_WIFI_8021X_PMK_BYTES 32u

/* Native macOS eapolclient delivers the 64-byte EAP MSK through Apple80211 SET 3;
 * Sm8750Wifi pushes its first 32 bytes (IEEE 802.11 PMK, RFC 5247 section 1.2)
 * over the privileged control socket for the active enterprise generation and
 * wipes its kernel copy immediately. */
struct sm8750_wifi_8021x_pmk {
  uint32_t version;                  /* SM8750_WIFI_8021X_PMK_VERSION */
  uint32_t generation;               /* LINK generation this PMK belongs to */
  uint8_t pmk[SM8750_WIFI_8021X_PMK_BYTES];
} __attribute__((packed));

enum {
  SM8750_WIFI_8021X_STATE_IDLE = 0,        /* no association (yet, or any more) */
  SM8750_WIFI_8021X_STATE_ASSOCIATED = 1,  /* associated, the port closed: the handshake's turn */
  SM8750_WIFI_8021X_STATE_AUTHORIZED = 2   /* the port is open */
};

/* The BSD link is usable for DHCP only after the 802.1X port is authorized.
 * Keep this predicate beside the wire contract so the Ethernet personality and
 * host tests share the same gate. */
static inline int sm8750_wifi_net_link_is_up(uint32_t state)
{
  return state == SM8750_WIFI_8021X_STATE_AUTHORIZED;
}

static inline int sm8750_wifi_post_join_disconnect_grace(uint64_t now_ms, uint64_t authorized_ms)
{
  return authorized_ms != 0 && now_ms < authorized_ms + SM8750_WIFI_POST_JOIN_DISCONNECT_GRACE_MS;
}

/* What the client needs of the association. ap_rsn / own_rsn are whole elements (identifier 48, length, body) as the access
 * point's beacon or probe response carried its own and as the association request carried ours; 0 bytes for an open network.
 * ciphers and AKM are the 00-0F-AC suite types (4 CCMP-128, 2 TKIP; AKM 2 PSK). */
struct sm8750_wifi_8021x_link {
  uint32_t version;        /* SM8750_WIFI_8021X_VERSION */
  uint32_t state;          /* SM8750_WIFI_8021X_STATE_* */
  uint32_t generation;     /* one more for each association; requests must carry it */
  uint8_t own[6];          /* the station's address (the supplicant's SPA) */
  uint8_t bssid[6];        /* the access point's (the authenticator's AA) */
  uint16_t aid;
  uint16_t freq;           /* MHz */
  uint8_t security;        /* 0 open, 1 WPA2-PSK, 2 WPA3-SAE, 3 WPA2-Enterprise, 4 WPA2-Enterprise-SHA256 */
  uint8_t pairwise;        /* the pairwise cipher's suite type */
  uint8_t group;           /* the group cipher's suite type */
  uint8_t akm;             /* the key management suite type */
  uint8_t ap_rsn_len;      /* bytes used in ap_rsn */
  uint8_t own_rsn_len;     /* bytes used in own_rsn */
  uint16_t reason;         /* state IDLE after an association: why it ended (the 802.11 reason, or 0 for the firmware's own) */
  uint8_t ap_rsn[64];
  uint8_t own_rsn[64];
} __attribute__((packed));

/* EAPOL_RX: the access point's address and the PDU's length, then the PDU (802.1X header first: version, type, body length).
 * EAPOL_TX: the same, the address ignored (the frame always goes to the associated access point). */
struct sm8750_wifi_8021x_eapol {
  uint32_t generation;
  uint8_t peer[6];
  uint16_t pdu_len;
} __attribute__((packed));

/* KEY: one key. Pairwise (`group` 0): index 0, the TK of the PTK (16 bytes for CCMP-128). Group (`group` 1): the GTK's index
 * (1-3) from the KDE, its bytes (16 for CCMP-128; 32 for TKIP: exactly as the GTK KDE carries them, the key, then the
 * authenticator's transmit Michael key, then its receive one; the kext puts them in the station's order for the firmware),
 * and its receive sequence counter (the RSC of message 3, the low 6 bytes used). The kext copies the bytes into the firmware's
 * command and wipes every copy of its own as soon as the command is sent. */
struct sm8750_wifi_8021x_key {
  uint32_t generation;
  uint8_t group;           /* 0 pairwise, 1 group */
  uint8_t index;
  uint8_t cipher;          /* the suite type: 4 CCMP-128 (pairwise and group), 2 TKIP (group only) */
  uint8_t key_len;         /* bytes used in key */
  uint64_t rsc;
  uint8_t key[32];
} __attribute__((packed));

struct sm8750_wifi_8021x_request {
  uint32_t generation;
  uint16_t reason;         /* LEAVE: the 802.11 reason the deauthentication carries (e.g. 15, the handshake timed out) */
  uint16_t reserved;
} __attribute__((packed));

/* RESULT: the answer to the request whose seq it carries. status 0 done, or an errno: ESTALE (another generation), ENOTCONN
 * (no association), EINVAL (a field out of range), EBUSY (a request of the same kind is still running), EIO (the firmware
 * refused: detail is its status), ETIMEDOUT (the firmware did not answer within 2 s). */
struct sm8750_wifi_8021x_result {
  uint16_t request;        /* the request's type */
  int16_t status;
  uint32_t detail;
  uint32_t generation;
} __attribute__((packed));

#ifdef __cplusplus
}
#endif

#endif /* SM8750_WIFI_NET_H */
