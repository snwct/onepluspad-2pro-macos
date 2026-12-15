// SPDX-License-Identifier: BSD-2-Clause-Patent
// sm8750-wifi-supplicant: the user-space side of Sm8750Wifi's 802.1X port (docs/drivers/wifi.md section 13.7): the WPA2-Personal
// key handshake of a station joining the owner's own network, as IEEE 802.11-2020 section 12.7 describes it, over the kernel
// control socket org.erhai.driver.Sm8750Wifi.8021x (package/Sm8750Wifi/Sm8750WifiNet.h is the whole contract).
//
//   sm8750-wifi-supplicant [--profile FILE] [--once]   run as root (a LaunchDaemon); FILE defaults to the root-only join profile
//   sm8750-wifi-supplicant --self-test                 the crypto against published vectors and a full exchange against a model
//
// What it does: reads the join profile (ssid=, security=wpa2-psk|wpa3-sae, psk=) from a root:wheel mode-600 file in a
// mode-700 root directory (or receives an ephemeral menu profile over the 802.1X socket), connects to the port and waits.
// For WPA3-SAE (AKM 00-0F-AC:8, group 19 H&P and H2E), runs the pre-association Dragonfly Commit/Confirm exchange over
// AUTH_TX/AUTH_RX and derives the PMK and PMKID. On LINK state 1, runs the four-way handshake (AKM 2 PSK/HMAC-SHA1-128,
// AKM 6 PSK-SHA256/AES-128-CMAC, AKM 8 SAE/AES-128-CMAC), verifies AP RSNE and RSNXE against the beacon, installs PTK,
// GTK, and IGTK (PMF/802.11w), and opens the port (AUTHORIZE). Group rekeys (group message 1) install new GTK/IGTK keys.
// A wrong MIC on message 3 after three tries, or no message 1 within 10 s, ends the association (LEAVE).
// Crypto: CommonCrypto (PBKDF2-HMAC-SHA1, HMAC-SHA1/SHA256, AES-128-ECB for CMAC, AES key wrap) and SaeP256.h/SaeCrypto.h.
//
// Logged (syslog, facility daemon, and stderr): states, message numbers, lengths and results only; never the network's name,
// a passphrase, a key, a nonce or an address.
#include <CommonCrypto/CommonCrypto.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <CommonCrypto/CommonSymmetricKeywrap.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/kern_control.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sys_domain.h>
#include <sys/time.h>
#include <syslog.h>
#include <unistd.h>

#include "../../../drivers/soc/wifi/Sm8750Wifi/Sm8750WifiNet.h"
#include "EnterpriseState.h"
#include "SaeCrypto.h"

#define DEFAULT_PROFILE "/private/var/db/sm8750-wifi/profile"

static bool gSyslog;

static void say(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  char line[512];
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  fprintf(stderr, "sm8750-wifi-supplicant: %s\n", line);
  if (gSyslog) syslog(LOG_NOTICE, "%s", line);
}

static void wipe(void *p, size_t n)
{
  volatile uint8_t *v = p;
  while (n--) *v++ = 0;
}

// ---------------------------------------------------------------------------------------------------------- the crypto
// PRF-n of IEEE 802.11 12.7.1.2: HMAC-SHA1(K, A || 0 || B || i) for i = 0, 1, ... concatenated, the first `len` bytes.
static void prf_sha1(const uint8_t *key, size_t key_len, const char *label, const uint8_t *data, size_t data_len, uint8_t *out,
                     size_t len)
{
  size_t label_len = strlen(label), done = 0;
  uint8_t buf[256];
  for (uint8_t i = 0; done < len; i++) {
    size_t n = 0;
    memcpy(buf + n, label, label_len); n += label_len;
    buf[n++] = 0;
    memcpy(buf + n, data, data_len); n += data_len;
    buf[n++] = i;
    uint8_t digest[CC_SHA1_DIGEST_LENGTH];
    CCHmac(kCCHmacAlgSHA1, key, key_len, buf, n, digest);
    size_t take = len - done < sizeof digest ? len - done : sizeof digest;
    memcpy(out + done, digest, take);
    done += take;
    wipe(digest, sizeof digest);
  }
  wipe(buf, sizeof buf);
}

static int pmk_from_passphrase(const char *passphrase, const uint8_t *ssid, size_t ssid_len, uint8_t pmk[32])
{
  return CCKeyDerivationPBKDF(kCCPBKDF2, passphrase, strlen(passphrase), ssid, ssid_len, kCCPRFHmacAlgSHA1, 4096, pmk, 32) ==
                 kCCSuccess ? 0 : -1;
}

// AES key unwrap (RFC 3394) with the KEK; 0 on success (the integrity check passed).
static int aes_unwrap(const uint8_t *kek, size_t kek_len, const uint8_t *wrapped, size_t wrapped_len, uint8_t *out,
                      size_t *out_len)
{
  if (wrapped_len < 24 || wrapped_len % 8) return -1;
  size_t n = CCSymmetricUnwrappedSize(kCCWRAPAES, wrapped_len);
  if (n > *out_len) return -1;
  size_t got = n;
  if (CCSymmetricKeyUnwrap(kCCWRAPAES, CCrfc3394_iv, CCrfc3394_ivLen, kek, kek_len, wrapped, wrapped_len, out, &got) != kCCSuccess)
    return -1;
  *out_len = got;
  return 0;
}

static int aes_wrap(const uint8_t *kek, size_t kek_len, const uint8_t *plain, size_t plain_len, uint8_t *out, size_t *out_len)
{
  size_t n = CCSymmetricWrappedSize(kCCWRAPAES, plain_len);
  if (n > *out_len) return -1;
  size_t got = n;
  if (CCSymmetricKeyWrap(kCCWRAPAES, CCrfc3394_iv, CCrfc3394_ivLen, kek, kek_len, plain, plain_len, out, &got) != kCCSuccess)
    return -1;
  *out_len = got;
  return 0;
}

// ------------------------------------------------------------------------------------------------ EAPOL-Key frames
// The 802.1X header (version, type 3 = Key, body length; 4 bytes) and the EAPOL-Key body of IEEE 802.11 12.7.2: descriptor
// type (2 = RSN), key information (big endian), key length, replay counter (8), nonce (32), IV (16), RSC (8), reserved (8),
// MIC (16 for the HMAC-SHA1 descriptor), key data length (2), key data.
enum { K_DESC = 4, K_INFO = 5, K_LEN = 7, K_REPLAY = 9, K_NONCE = 17, K_IV = 49, K_RSC = 65, K_MIC = 81, K_DATALEN = 97,
       K_DATA = 99 };
enum { KI_VERSION = 0x0007, KI_PAIRWISE = 0x0008, KI_INSTALL = 0x0040, KI_ACK = 0x0080, KI_MIC = 0x0100, KI_SECURE = 0x0200,
       KI_ERROR = 0x0400, KI_REQUEST = 0x0800, KI_ENCRYPTED = 0x1000 };

static bool ct_memeq(const uint8_t *a, const uint8_t *b, size_t n)
{
  uint8_t diff = 0;
  for (size_t i = 0; i < n; i++) diff |= (uint8_t)(a[i] ^ b[i]);
  return diff == 0;
}

// IEEE 802.11-2020 §12.7.1.7.2 KDF-Hash-Length with HMAC-SHA256:
//   HMAC-SHA256(K, LE16(i) || label || context || LE16(length_bits)) for i = 1, 2, ...
static void kdf_sha256(const uint8_t *key, size_t key_len, const char *label, const uint8_t *context, size_t context_len,
                       uint8_t *out, size_t out_len)
{
  size_t label_len = strlen(label), done = 0;
  uint16_t bits = (uint16_t)(out_len * 8);
  uint8_t buf[256];
  for (uint16_t i = 1; done < out_len; i++) {
    size_t n = 0;
    buf[n++] = (uint8_t)(i & 0xff); buf[n++] = (uint8_t)(i >> 8);
    memcpy(buf + n, label, label_len); n += label_len;
    if (context_len) { memcpy(buf + n, context, context_len); n += context_len; }
    buf[n++] = (uint8_t)(bits & 0xff); buf[n++] = (uint8_t)(bits >> 8);
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CCHmac(kCCHmacAlgSHA256, key, key_len, buf, n, digest);
    size_t take = out_len - done < sizeof digest ? out_len - done : sizeof digest;
    memcpy(out + done, digest, take);
    done += take;
    wipe(digest, sizeof digest);
  }
  wipe(buf, sizeof buf);
}

static void aes128_ecb_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
  size_t moved = 0;
  CCCrypt(kCCEncrypt, kCCAlgorithmAES128, kCCOptionECBMode, key, 16, NULL, in, 16, out, 16, &moved);
}

// RFC 4493 §2.3 subkey doubling in GF(2^128) with Rb = 0x87.
static void cmac_subkey_dbl(const uint8_t in[16], uint8_t out[16])
{
  uint8_t carry = 0;
  for (int i = 15; i >= 0; i--) {
    uint8_t next = (uint8_t)(in[i] >> 7);
    out[i] = (uint8_t)((in[i] << 1) | carry);
    carry = next;
  }
  if (carry) out[15] ^= 0x87;
}

// RFC 4493 §2.4 AES-128-CMAC (used for IEEE 802.11-2020 §12.7.2 AKM 6 / AKM 8 EAPOL-Key MIC).
static void aes_cmac_128(const uint8_t key[16], const uint8_t *msg, size_t len, uint8_t mac[16])
{
  uint8_t zero[16] = {0}, l[16], k1[16], k2[16], x[16] = {0}, y[16], last[16];
  aes128_ecb_block(key, zero, l);
  cmac_subkey_dbl(l, k1);
  cmac_subkey_dbl(k1, k2);
  size_t nblocks = (len + 15) / 16;
  bool complete = (len > 0) && (len % 16 == 0);
  if (nblocks == 0) nblocks = 1;
  for (size_t i = 0; i + 1 < nblocks; i++) {
    for (int j = 0; j < 16; j++) y[j] = x[j] ^ msg[i * 16 + (size_t)j];
    aes128_ecb_block(key, y, x);
  }
  size_t rem_off = (nblocks - 1) * 16;
  if (complete) {
    for (int j = 0; j < 16; j++) last[j] = msg[rem_off + (size_t)j] ^ k1[j];
  } else {
    size_t rem = len - rem_off;
    memset(last, 0, sizeof last);
    if (rem) memcpy(last, msg + rem_off, rem);
    last[rem] = 0x80;
    for (int j = 0; j < 16; j++) last[j] ^= k2[j];
  }
  for (int j = 0; j < 16; j++) y[j] = x[j] ^ last[j];
  aes128_ecb_block(key, y, mac);
  wipe(l, sizeof l); wipe(k1, sizeof k1); wipe(k2, sizeof k2);
  wipe(x, sizeof x); wipe(y, sizeof y); wipe(last, sizeof last);
}

static void cc_hmac_sha256(const uint8_t *k, size_t kl, const uint8_t *d, size_t dl, uint8_t out[32])
{
  CCHmac(kCCHmacAlgSHA256, k, kl, d, dl, out);
}

static void cc_rand_bytes(uint8_t *out, size_t n)
{
  arc4random_buf(out, n);
}

static const struct sae_ops gSaeOps = { .hmac_sha256 = cc_hmac_sha256, .rand_bytes = cc_rand_bytes };

static uint16_t key_desc_version(uint8_t akm)
{
  return ent_key_desc_version(akm);
}

static bool akm_uses_sha256(uint8_t akm)
{
  return ent_akm_uses_sha256(akm);
}

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

static void mic_of(uint8_t akm, const uint8_t kck[16], const uint8_t *frame, size_t len, uint8_t mic[16])
{
  uint8_t copy[SM8750_WIFI_8021X_EAPOL_MAX];
  memcpy(copy, frame, len);
  memset(copy + K_MIC, 0, 16);
  if (akm_uses_sha256(akm)) {
    aes_cmac_128(kck, copy, len, mic);
  } else {
    uint8_t digest[CC_SHA1_DIGEST_LENGTH];
    CCHmac(kCCHmacAlgSHA1, kck, 16, copy, len, digest);
    memcpy(mic, digest, 16);
    wipe(digest, sizeof digest);
  }
  wipe(copy, len);
}

// An outgoing EAPOL-Key frame (version 2 of 802.1X); returns its length.
static uint8_t gEapolVersion = 2;   // the 802.1X version our frames carry: the access point's own (from its message 1)

static size_t build_key(uint8_t akm, uint8_t *f, uint16_t info, const uint8_t replay[8], const uint8_t *nonce,
                        const uint8_t *data, uint16_t data_len, const uint8_t kck[16])
{
  size_t len = K_DATA + data_len;
  memset(f, 0, len);
  f[0] = gEapolVersion; f[1] = 3; put_be16(f + 2, (uint16_t)(len - 4));
  f[K_DESC] = 2;
  put_be16(f + K_INFO, info);
  memcpy(f + K_REPLAY, replay, 8);
  if (nonce) memcpy(f + K_NONCE, nonce, 32);
  put_be16(f + K_DATALEN, data_len);
  if (data_len) memcpy(f + K_DATA, data, data_len);
  if (info & KI_MIC) mic_of(akm, kck, f, len, f + K_MIC);
  return len;
}

struct parsed_keys {
  bool have_gtk, have_igtk;
  uint8_t gtk[32], gtk_index;
  size_t gtk_len;
  uint8_t igtk[16], igtk_index;
  uint64_t igtk_ipn;
};

static uint64_t le48_of(const uint8_t *p)
{
  uint64_t v = 0;
  for (int i = 5; i >= 0; i--) v = v << 8 | p[i];
  return v;
}

// Locate a specific 802.11 TLV element inside a concatenated IE buffer (e.g. RSNE optionally followed by RSNXE).
static bool find_ie(const uint8_t *buf, size_t len, uint8_t target_id, const uint8_t **elem, size_t *elem_len)
{
  for (size_t i = 0; i + 2 <= len;) {
    uint8_t id = buf[i], elen = buf[i + 1];
    if (i + 2 + elen > len) return false;
    if (id == target_id) { *elem = buf + i; *elem_len = 2 + (size_t)elen; return true; }
    i += 2 + (size_t)elen;
  }
  return false;
}

static bool ap_rsn_has_h2e(const uint8_t *buf, size_t len)
{
  const uint8_t *rsnxe = NULL;
  size_t rsnxe_len = 0;
  return find_ie(buf, len, SM8750_WIFI_RSNXE_ID, &rsnxe, &rsnxe_len) && rsnxe_len >= 3 &&
         (rsnxe[2] & SM8750_WIFI_RSNXE_H2E) != 0;
}

// Decrypted Key Data parser: verifies the AP's RSNE (and RSNXE when advertised in beacon/LINK) and extracts GTK
// (00-0F-AC type 1) and optional IGTK (00-0F-AC type 9: IEEE 802.11-2020 Table 12-9, key ID 4/5 + 6-byte IPN + 16-byte key).
static int parse_key_data(const uint8_t *d, size_t n, const uint8_t *ap_rsn, size_t ap_rsn_len, bool want_rsn,
                          struct parsed_keys *out)
{
  memset(out, 0, sizeof *out);
  const uint8_t *exp_rsn = NULL, *exp_rsnxe = NULL;
  size_t exp_rsn_len = 0, exp_rsnxe_len = 0;
  if (want_rsn) {
    if (!find_ie(ap_rsn, ap_rsn_len, 48, &exp_rsn, &exp_rsn_len)) return -2;
    find_ie(ap_rsn, ap_rsn_len, SM8750_WIFI_RSNXE_ID, &exp_rsnxe, &exp_rsnxe_len);
  }
  bool rsn_ok = !want_rsn, rsnxe_ok = !want_rsn || exp_rsnxe == NULL;
  for (size_t i = 0; i + 2 <= n;) {
    uint8_t id = d[i], len = d[i + 1];
    if (id == 0xdd && len == 0) break;                    // padding
    if (i + 2 + len > n) return -1;
    if (id == 48 && want_rsn) rsn_ok = (size_t)len + 2 == exp_rsn_len && memcmp(d + i, exp_rsn, exp_rsn_len) == 0;
    if (id == SM8750_WIFI_RSNXE_ID && want_rsn && exp_rsnxe)
      rsnxe_ok = (size_t)len + 2 == exp_rsnxe_len && memcmp(d + i, exp_rsnxe, exp_rsnxe_len) == 0;
    if (id == 0xdd && len >= 6 && d[i + 2] == 0x00 && d[i + 3] == 0x0f && d[i + 4] == 0xac) {
      if (d[i + 5] == 1) {
        size_t gl = (size_t)len - 6;
        if (gl < 16 || gl > 32) return -1;
        out->gtk_index = d[i + 6] & 3;
        memcpy(out->gtk, d + i + 8, gl);
        out->gtk_len = gl;
        out->have_gtk = true;
      } else if (d[i + 5] == 9 && len == 28) {            // IGTK KDE: 4 OUI+type + 2 KeyID + 6 IPN + 16 IGTK
        uint16_t kid = (uint16_t)(d[i + 6] | (uint16_t)d[i + 7] << 8);
        if (kid != 4 && kid != 5) return -1;
        out->igtk_index = (uint8_t)kid;
        out->igtk_ipn = le48_of(d + i + 8);
        memcpy(out->igtk, d + i + 14, 16);
        out->have_igtk = true;
      }
    }
    i += 2 + (size_t)len;
  }
  if (!rsn_ok || !rsnxe_ok) return -2;
  return (out->have_gtk || (!want_rsn && out->have_igtk)) ? 0 : -3;
}

// ------------------------------------------------------------------------------------------------------- the exchange
struct handshake {
  uint32_t generation;
  int state;                        // 0 waiting for message 1, 1 message 2 sent, 2 done (keys handed over)
  uint8_t aa[6], spa[6], anonce[32], snonce[32], replay[8];
  bool replay_seen;
  uint8_t ptk[48];                  // active PTK: KCK 16, KEK 16, TK 16 (CCMP-128)
  uint8_t next_ptk[48];             // candidate PTK derived on M1, committed to ptk only after M3 verifies
  bool have_next_ptk;
  uint8_t ap_rsn[64], own_rsn[64];
  size_t ap_rsn_len, own_rsn_len;
  uint8_t pairwise, group, akm;
  int bad_mic;
};

// Sends one message to the kext (header + body + optional tail); returns 0 or -errno.
typedef int (*send_fn)(void *ctx, uint16_t type, const void *body, size_t body_len, const void *tail, size_t tail_len);

static int send_eapol(send_fn send, void *ctx, const struct handshake *h, const uint8_t *frame, size_t len)
{
  struct sm8750_wifi_8021x_eapol e = { .generation = h->generation, .pdu_len = (uint16_t)len };
  return send(ctx, SM8750_WIFI_8021X_EAPOL_TX, &e, sizeof e, frame, len);
}

static int send_key(send_fn send, void *ctx, const struct handshake *h, int group, uint8_t index, uint8_t cipher,
                    const uint8_t *key, uint8_t key_len, uint64_t rsc)
{
  struct sm8750_wifi_8021x_key k = { .generation = h->generation, .group = (uint8_t)group, .index = index, .cipher = cipher,
                                    .key_len = key_len, .rsc = rsc };
  memcpy(k.key, key, key_len);
  int rc = send(ctx, SM8750_WIFI_8021X_KEY, &k, sizeof k, NULL, 0);
  wipe(&k, sizeof k);
  return rc;
}

static int send_request(send_fn send, void *ctx, uint16_t type, uint32_t generation, uint16_t reason)
{
  struct sm8750_wifi_8021x_request r = { .generation = generation, .reason = reason };
  return send(ctx, type, &r, sizeof r, NULL, 0);
}

static int send_auth(send_fn send, void *ctx, uint32_t generation, uint16_t tx, uint16_t status,
                     const uint8_t *payload, uint16_t payload_len, const uint8_t *pmkid, uint8_t pmkid_len)
{
  struct sm8750_wifi_8021x_auth a = { .generation = generation, .transaction = tx, .payload_len = payload_len,
                                      .status = status, .pmkid_len = pmkid_len };
  if (payload && payload_len) memcpy(a.payload, payload, payload_len);
  if (pmkid && pmkid_len) memcpy(a.pmkid, pmkid, pmkid_len);
  int rc = send(ctx, SM8750_WIFI_8021X_AUTH_TX, &a, sizeof a, NULL, 0);
  wipe(&a, sizeof a);
  return rc;
}

static void derive_ptk_into(const uint8_t pmk[32], const struct handshake *h, uint8_t out_ptk[48])
{
  uint8_t data[76];
  bool aa_first = memcmp(h->aa, h->spa, 6) < 0;
  memcpy(data, aa_first ? h->aa : h->spa, 6);
  memcpy(data + 6, aa_first ? h->spa : h->aa, 6);
  bool an_first = memcmp(h->anonce, h->snonce, 32) < 0;
  memcpy(data + 12, an_first ? h->anonce : h->snonce, 32);
  memcpy(data + 44, an_first ? h->snonce : h->anonce, 32);
  if (akm_uses_sha256(h->akm))
    kdf_sha256(pmk, 32, "Pairwise key expansion", data, sizeof data, out_ptk, 48);
  else
    prf_sha1(pmk, 32, "Pairwise key expansion", data, sizeof data, out_ptk, 48);
  wipe(data, sizeof data);
}

static void derive_ptk(const uint8_t pmk[32], struct handshake *h)
{
  derive_ptk_into(pmk, h, h->ptk);
}

// IEEE 802.11-2020 §12.7.1.3 PMKID = Truncate-128(HMAC-Hash(PMK, "PMK Name" || AA || SPA)).
static void pmkid_of(uint8_t akm, const uint8_t pmk[32], const uint8_t aa[6], const uint8_t spa[6], uint8_t out[16])
{
  uint8_t input[8 + 6 + 6];
  memcpy(input, "PMK Name", 8);
  memcpy(input + 8, aa, 6);
  memcpy(input + 14, spa, 6);
  uint8_t digest[CC_SHA256_DIGEST_LENGTH];
  if (akm_uses_sha256(akm))
    CCHmac(kCCHmacAlgSHA256, pmk, 32, input, sizeof input, digest);
  else
    CCHmac(kCCHmacAlgSHA1, pmk, 32, input, sizeof input, digest);
  memcpy(out, digest, 16);
  wipe(digest, sizeof digest);
  wipe(input, sizeof input);
}

static uint64_t le64_of(const uint8_t *p)
{
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) v = v << 8 | p[i];
  return v;
}

// One received EAPOL frame; returns 1 when the keys went to the kext (the caller then authorizes), 0 otherwise, <0 to leave.
static int on_eapol(const uint8_t pmk[32], struct handshake *h, const uint8_t *f, size_t len, send_fn send, void *ctx)
{
  if (len < K_DATA || f[1] != 3 || f[K_DESC] != 2) { say("an EAPOL frame of %zu bytes that is not an RSN key frame: ignored", len); return 0; }
  uint16_t info = be16(f + K_INFO), data_len = be16(f + K_DATALEN), ver = key_desc_version(h->akm);
  if ((size_t)K_DATA + data_len > len || (info & KI_VERSION) != ver) {
    say("a key frame of %zu bytes with key data %u or descriptor version %u (expected %u): ignored",
        len, data_len, info & KI_VERSION, ver);
    return 0;
  }
  if (h->replay_seen && memcmp(f + K_REPLAY, h->replay, 8) <= 0 && (info & KI_MIC)) { say("a key frame with an old replay counter: ignored"); return 0; }
  uint8_t out[SM8750_WIFI_8021X_EAPOL_MAX];
  if ((info & KI_PAIRWISE) && (info & KI_ACK) && !(info & KI_MIC)) {                       // message 1
    gEapolVersion = (f[0] == 1 || f[0] == 2) ? f[0] : 2;
    memcpy(h->anonce, f + K_NONCE, 32);
    arc4random_buf(h->snonce, 32);
    derive_ptk_into(pmk, h, h->next_ptk);
    h->have_next_ptk = true;
    // Never advance or rewind h->replay from an unauthenticated M1; echo f + K_REPLAY in M2
    // and update h->replay only on MIC-verified M3 and Group M1 frames.
    size_t n = build_key(h->akm, out, (uint16_t)(ver | KI_PAIRWISE | KI_MIC), f + K_REPLAY, h->snonce, h->own_rsn,
                         (uint16_t)h->own_rsn_len, h->next_ptk);
    int rc = send_eapol(send, ctx, h, out, n);
    say("four-way message 1 (%zu bytes) answered with message 2 (%zu bytes): %d", len, n, rc);
    if (h->state == 0) h->state = 1;
    return 0;
  }
  if ((info & KI_PAIRWISE) && (info & KI_ACK) && (info & KI_MIC) && (info & KI_INSTALL)) {  // message 3
    if (!h->have_next_ptk && h->state != 1) { say("four-way message 3 before message 1: ignored"); return 0; }
    const uint8_t *cand = h->have_next_ptk ? h->next_ptk : h->ptk;
    const uint8_t *cand_kck = cand, *cand_kek = cand + 16, *cand_tk = cand + 32;
    uint8_t mic[16];
    mic_of(h->akm, cand_kck, f, len, mic);
    if (!ct_memeq(mic, f + K_MIC, 16)) {
      say("four-way message 3: the MIC does not match (a wrong passphrase?): ignored");
      return ++h->bad_mic >= 3 ? -1 : 0;
    }
    memcpy(h->replay, f + K_REPLAY, 8);
    h->replay_seen = true;
    uint8_t plain[256];
    size_t plain_len = sizeof plain;
    struct parsed_keys pk;
    if (!(info & KI_ENCRYPTED) || aes_unwrap(cand_kek, 16, f + K_DATA, data_len, plain, &plain_len) != 0) {
      say("four-way message 3: its key data does not unwrap");
      return -1;
    }
    int pr = parse_key_data(plain, plain_len, h->ap_rsn, h->ap_rsn_len, true, &pk);
    wipe(plain, sizeof plain);
    if (pr == -2) { wipe(&pk, sizeof pk); say("four-way message 3: its RSN element differs from the beacon's (a downgrade?): leaving"); return -1; }
    if (pr != 0) { wipe(&pk, sizeof pk); say("four-way message 3: no usable group key in its key data (%d)", pr); return -1; }
    if (akm_uses_sha256(h->akm) && !pk.have_igtk) {
      wipe(&pk, sizeof pk);
      say("four-way message 3: PMF AKM %u missing required IGTK KDE: leaving", h->akm);
      return -1;
    }
    size_t n = build_key(h->akm, out, (uint16_t)(ver | KI_PAIRWISE | KI_MIC | KI_SECURE), h->replay, NULL, NULL, 0, cand_kck);
    int rc = send_eapol(send, ctx, h, out, n);
    say("four-way message 3 (%zu bytes) checked, answered with message 4 (%zu bytes): %d", len, n, rc);
    int r1 = send_key(send, ctx, h, 0, 0, h->pairwise ? h->pairwise : 4, cand_tk, 16, 0);
    int r2 = send_key(send, ctx, h, 1, pk.gtk_index, h->group ? h->group : 4, pk.gtk, (uint8_t)pk.gtk_len, le64_of(f + K_RSC));
    int r3 = 0;
    if (pk.have_igtk) r3 = send_key(send, ctx, h, 1, pk.igtk_index, 7, pk.igtk, 16, pk.igtk_ipn);
    if (pk.have_igtk)
      say("keys handed over: pairwise %d, group (index %u, %zu bytes) %d, igtk (index %u) %d",
          r1, pk.gtk_index, pk.gtk_len, r2, pk.igtk_index, r3);
    else
      say("keys handed over: pairwise %d, group (index %u, %zu bytes) %d", r1, pk.gtk_index, pk.gtk_len, r2);
    wipe(&pk, sizeof pk);
    if (h->have_next_ptk) {
      memcpy(h->ptk, h->next_ptk, sizeof h->ptk);
      wipe(h->next_ptk, sizeof h->next_ptk);
      h->have_next_ptk = false;
    }
    h->state = 2;
    return (r1 == 0 && r2 == 0 && r3 == 0) ? 1 : -1;
  }
  uint8_t *kck = h->ptk, *kek = h->ptk + 16;
  if (!(info & KI_PAIRWISE) && (info & KI_ACK) && (info & KI_MIC)) {                      // group message 1 (a rekey)
    uint8_t mic[16];
    mic_of(h->akm, kck, f, len, mic);
    if (h->state < 2 || !ct_memeq(mic, f + K_MIC, 16)) { say("group message 1: not after the four-way or a wrong MIC: ignored"); return 0; }
    memcpy(h->replay, f + K_REPLAY, 8);
    h->replay_seen = true;
    uint8_t plain[256];
    size_t plain_len = sizeof plain;
    struct parsed_keys pk;
    if (aes_unwrap(kek, 16, f + K_DATA, data_len, plain, &plain_len) != 0 ||
        parse_key_data(plain, plain_len, NULL, 0, false, &pk) != 0) {
      wipe(plain, sizeof plain);
      wipe(&pk, sizeof pk);
      say("group message 1: its key data does not unwrap or carries no group key: ignored");
      return 0;
    }
    wipe(plain, sizeof plain);
    size_t n = build_key(h->akm, out, (uint16_t)(ver | KI_MIC | KI_SECURE), h->replay, NULL, NULL, 0, kck);
    int rc = send_eapol(send, ctx, h, out, n);
    int r2 = pk.have_gtk ? send_key(send, ctx, h, 1, pk.gtk_index, h->group ? h->group : 4, pk.gtk, (uint8_t)pk.gtk_len, le64_of(f + K_RSC)) : 0;
    int r3 = pk.have_igtk ? send_key(send, ctx, h, 1, pk.igtk_index, 7, pk.igtk, 16, pk.igtk_ipn) : 0;
    say("group rekey: message 2 %d, gtk %d (idx %u), igtk %d (idx %u)", rc, r2, pk.gtk_index, r3, pk.igtk_index);
    wipe(&pk, sizeof pk);
    return 0;
  }
  say("a key frame (information 0x%04x, %zu bytes) this side does not expect: ignored", info, len);
  return 0;
}

// ---------------------------------------------------------------------------------------------------------- the profile
struct profile {
  uint8_t ssid[32];
  size_t ssid_len;
  char psk[65];
  size_t psk_len;
  uint8_t security;   // 0 open, 1 WPA2-PSK, 2 WPA3-SAE
};

static bool is_hex_byte(uint8_t c)
{
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool sae_password_valid(const uint8_t *pw, size_t len)
{
  if (len < 8 || len > 64) return false;
  bool all_hex = true;
  for (size_t i = 0; i < len; i++) {
    if (pw[i] < 0x20 || pw[i] == 0x7f) return false;
    all_hex = all_hex && is_hex_byte(pw[i]);
  }
  return !(len == 64 && all_hex);
}

static int read_profile(const char *path, struct profile *p)
{
  memset(p, 0, sizeof *p);
  char dir[1024];
  snprintf(dir, sizeof dir, "%s", path);
  char *slash = strrchr(dir, '/');
  if (!slash) return -1;
  *slash = 0;
  struct stat sd, sf;
  if (lstat(dir, &sd) != 0) { say("no join profile yet (its directory is not there)"); return -1; }
  if (!S_ISDIR(sd.st_mode) || sd.st_uid != 0 || (sd.st_mode & 0077)) { say("the profile's directory is not root-only (mode 700): refused"); return -1; }
  int fd = open(path, O_RDONLY | O_NOFOLLOW);
  if (fd < 0 || fstat(fd, &sf) != 0 || !S_ISREG(sf.st_mode) || sf.st_uid != 0 || (sf.st_mode & 0077) || sf.st_size > 4096) {
    if (fd >= 0) close(fd);
    say("the profile is missing or not a root-only file (mode 600, at most 4 KiB): refused");
    return -1;
  }
  char buf[4097];
  ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n <= 0) return -1;
  if (buf[n - 1] != '\n') {   // a file still being written (writers replace it by a rename): not taken until it is whole
    wipe(buf, sizeof buf);
    say("the profile's last line has no newline (a file still being written?): not taken yet");
    return -1;
  }
  buf[n] = 0;
  for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
    size_t ll = strlen(line);
    if (ll && line[ll - 1] == '\r') line[--ll] = 0;
    if (!strncmp(line, "ssid=", 5)) { p->ssid_len = strlen(line + 5); if (p->ssid_len > 32) p->ssid_len = 0; else memcpy(p->ssid, line + 5, p->ssid_len); }
    else if (!strncmp(line, "psk=", 4)) {
      size_t pl = strlen(line + 4);
      if (pl <= 64) { memcpy(p->psk, line + 4, pl); p->psk[pl] = 0; p->psk_len = pl; }
    } else if (!strncmp(line, "security=", 9)) {
      if (!strcmp(line + 9, "wpa2-psk")) p->security = 1;
      else if (!strcmp(line + 9, "wpa3-sae")) p->security = 2;
      else p->security = 0;
    }
  }
  wipe(buf, sizeof buf);
  if (!p->ssid_len || (p->security != 1 && p->security != 2)) {
    say("the profile lacks a name or WPA2-PSK/WPA3-SAE security");
    wipe(p, sizeof *p);
    return -1;
  }
  if (p->security == 1 && p->psk_len < 8) {
    say("the WPA2-PSK profile lacks a passphrase of 8-64 characters");
    wipe(p, sizeof *p);
    return -1;
  }
  if (p->security == 2 && !sae_password_valid((const uint8_t *)p->psk, p->psk_len)) {
    say("the WPA3-SAE profile carries an invalid passphrase");
    wipe(p, sizeof *p);
    return -1;
  }
  say("profile read: a network name of %zu byte(s), %s, a passphrase of %zu character(s)",
      p->ssid_len, p->security == 2 ? "WPA3-SAE" : "WPA2-PSK", p->psk_len);
  return 0;
}

static int pmk_of_profile(const struct profile *p, uint8_t pmk[32])
{
  size_t pl = p->psk_len;
  if (pl == 64) {                                   // a raw PSK in hex
    for (int i = 0; i < 32; i++) { unsigned v; if (sscanf(p->psk + 2 * i, "%2x", &v) != 1) return -1; pmk[i] = (uint8_t)v; }
    return 0;
  }
  return pmk_from_passphrase(p->psk, p->ssid, p->ssid_len, pmk);
}

// Cached credential from the profile file (reloaded on inode/size/mtime change) or ephemeral menu profile.
struct pmk_state {
  bool have;           // PBKDF2-SHA1 PMK valid (WPA2-PSK / PSK-SHA256)
  bool have_sae;       // raw passphrase + SSID valid (WPA3-SAE)
  uint8_t pmk[32];
  struct profile sae_prof;
  ino_t ino;
  off_t size;
  struct timespec mtime;
};

static bool load_pmk(const char *path, struct pmk_state *ps)
{
  struct stat st;
  bool stamped = lstat(path, &st) == 0;
  if (stamped && (ps->have || ps->have_sae) && st.st_ino == ps->ino && st.st_size == ps->size &&
      st.st_mtimespec.tv_sec == ps->mtime.tv_sec && st.st_mtimespec.tv_nsec == ps->mtime.tv_nsec)
    return true;
  wipe(ps->pmk, sizeof ps->pmk);
  wipe(&ps->sae_prof, sizeof ps->sae_prof);
  ps->have = false;
  ps->have_sae = false;
  struct profile prof;
  if (!stamped || read_profile(path, &prof) != 0) return false;
  if (prof.security == 2) {
    ps->sae_prof = prof;
    ps->have_sae = true;
    wipe(&prof, sizeof prof);
  } else {
    bool ok = pmk_of_profile(&prof, ps->pmk) == 0;
    wipe(&prof, sizeof prof);
    if (!ok) { say("the PMK could not be derived"); wipe(ps->pmk, sizeof ps->pmk); return false; }
    ps->have = true;
  }
  ps->ino = st.st_ino;
  ps->size = st.st_size;
  ps->mtime = st.st_mtimespec;
  return true;
}

// A menu association has no profile file. The kext sends the validated credential over the privileged 802.1X socket;
// keep it in this process only, with the same length-only logging as the file path.
static bool profile_from_wire(const struct sm8750_wifi_8021x_profile *wire, struct profile *out)
{
  if (!wire || wire->version != SM8750_WIFI_8021X_PROFILE_VERSION || wire->ssid_len < 1 || wire->ssid_len > 32 ||
      wire->psk_len > 64 || wire->security > 2)
    return false;
  if (wire->security == 1 && wire->psk_len != 64 && (wire->psk_len < 8 || wire->psk_len > 63)) return false;
  if (wire->security == 2 && !sae_password_valid(wire->psk, wire->psk_len)) return false;
  if (wire->security == 0 && wire->psk_len != 0) return false;
  memset(out, 0, sizeof *out);
  out->ssid_len = wire->ssid_len;
  memcpy(out->ssid, wire->ssid, out->ssid_len);
  out->security = wire->security;
  out->psk_len = wire->psk_len;
  if (wire->psk_len) memcpy(out->psk, wire->psk, wire->psk_len);
  out->psk[wire->psk_len] = 0;
  return true;
}

static bool set_pmk_profile(const struct profile *prof, struct pmk_state *ps)
{
  wipe(ps->pmk, sizeof ps->pmk);
  wipe(&ps->sae_prof, sizeof ps->sae_prof);
  ps->have = false;
  ps->have_sae = false;
  if (!prof) return false;
  if (prof->security == 2) {
    ps->sae_prof = *prof;
    ps->have_sae = true;
  } else if (prof->security == 1) {
    if (pmk_of_profile(prof, ps->pmk) != 0) return false;
    ps->have = true;
  } else {
    return false;
  }
  ps->ino = 0;
  ps->size = 0;
  memset(&ps->mtime, 0, sizeof ps->mtime);
  return true;
}

static bool start_sae_exchange(struct sae_ctx *sae, const struct handshake *h, const struct profile *cred,
                               send_fn send, void *ctx)
{
  bool h2e = ap_rsn_has_h2e(h->ap_rsn, h->ap_rsn_len);
  uint8_t commit[SM8750_SAE_COMMIT_LEN];
  if (!sae_start_commit(sae, &gSaeOps, h2e, cred->ssid, cred->ssid_len, (const uint8_t *)cred->psk, cred->psk_len,
                        h->spa, h->aa, commit)) {
    say("WPA3-SAE: failed to derive PWE or commit (generation %u)", h->generation);
    return false;
  }
  int rc = send_auth(send, ctx, h->generation, SM8750_WIFI_8021X_AUTH_TX_COMMIT,
                     h2e ? SM8750_WIFI_SAE_H2E_STATUS : 0, commit, sizeof commit, NULL, 0);
  wipe(commit, sizeof commit);
  say("WPA3-SAE (%s): commit sent (generation %u): %d", h2e ? "H2E" : "H&P", h->generation, rc);
  return rc == 0;
}

// Handle one AP SAE auth frame relayed over AUTH_RX; returns 1 when peer confirm verified (sae->pmk ready),
// 0 while exchange continues or on reflected commit, -1 on protocol error or confirm mismatch.
static int on_auth_rx(struct sae_ctx *sae, uint32_t generation, const struct sm8750_wifi_8021x_auth *a,
                      send_fn send, void *ctx)
{
  if (!sae->active) return -1;
  if (a->transaction == SM8750_WIFI_8021X_AUTH_TX_COMMIT) {
    uint16_t want_status = sae->h2e ? SM8750_WIFI_SAE_H2E_STATUS : 0;
    if (a->payload_len != SM8750_SAE_COMMIT_LEN || a->status != want_status) {
      say("WPA3-SAE: bad peer commit (len %u, status %u, want %u)", a->payload_len, a->status, want_status);
      return -1;
    }
    uint8_t confirm[SM8750_SAE_CONFIRM_LEN], pmkid[16];
    int r = sae_process_peer_commit(sae, &gSaeOps, a->payload, confirm, pmkid);
    if (r == 0) { say("WPA3-SAE: reflected peer commit ignored"); return 0; }
    if (r < 0) { say("WPA3-SAE: peer commit rejected (invalid scalar/point)"); return -1; }
    int rc = send_auth(send, ctx, generation, SM8750_WIFI_8021X_AUTH_TX_CONFIRM, 0, confirm, sizeof confirm, pmkid, 16);
    wipe(confirm, sizeof confirm);
    wipe(pmkid, sizeof pmkid);
    say("WPA3-SAE: peer commit processed, confirm + PMKID sent: %d", rc);
    return rc == 0 ? 0 : -1;
  }
  if (a->transaction == SM8750_WIFI_8021X_AUTH_TX_CONFIRM) {
    if (a->payload_len != SM8750_SAE_CONFIRM_LEN || a->status != 0) {
      say("WPA3-SAE: bad peer confirm (len %u, status %u)", a->payload_len, a->status);
      return -1;
    }
    bool ok = sae_verify_peer_confirm(sae, &gSaeOps, a->payload);
    int rc = send_auth(send, ctx, generation, ok ? SM8750_WIFI_8021X_AUTH_TX_VERIFIED : SM8750_WIFI_8021X_AUTH_TX_MISMATCH,
                       0, NULL, 0, NULL, 0);
    say("WPA3-SAE: peer confirm %s (verdict sent: %d)", ok ? "verified" : "MISMATCH", rc);
    return (ok && rc == 0) ? 1 : -1;
  }
  return -1;
}

// --------------------------------------------------------------------------------------------------------- the socket
static int gSock = -1;
static uint32_t gSeq;

static int sock_send(void *ctx, uint16_t type, const void *body, size_t body_len, const void *tail, size_t tail_len)
{
  (void)ctx;
  uint8_t msg[SM8750_WIFI_8021X_MSG_MAX];
  size_t len = sizeof(struct sm8750_wifi_8021x_hdr) + body_len + tail_len;
  if (len > sizeof msg) return -EMSGSIZE;
  struct sm8750_wifi_8021x_hdr hd = { .type = type, .length = (uint16_t)len, .seq = ++gSeq };
  memcpy(msg, &hd, sizeof hd);
  memcpy(msg + sizeof hd, body, body_len);
  if (tail_len) memcpy(msg + sizeof hd + body_len, tail, tail_len);
  ssize_t n = send(gSock, msg, len, 0);
  wipe(msg, sizeof msg);
  return n == (ssize_t)len ? 0 : -errno;
}

static int open_port(void)
{
  int s = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
  if (s < 0) return -errno;
  struct ctl_info info = {0};
  snprintf(info.ctl_name, sizeof info.ctl_name, "%s", SM8750_WIFI_8021X_CONTROL);
  if (ioctl(s, CTLIOCGINFO, &info) != 0) { int e = errno; close(s); return -e; }
  struct sockaddr_ctl addr = { .sc_len = sizeof addr, .sc_family = AF_SYSTEM, .ss_sysaddr = AF_SYS_CONTROL,
                               .sc_id = info.ctl_id, .sc_unit = 0 };
  if (connect(s, (struct sockaddr *)&addr, sizeof addr) != 0) { int e = errno; close(s); return -e; }
  return s;
}

// Open associations (security == 0 in Sm8750WifiNet.h) have no WPA2 four-way handshake.
static bool link_arms_handshake(uint32_t state, uint8_t security)
{
  return state == SM8750_WIFI_8021X_STATE_ASSOCIATED && security != 0;
}

static int run(const char *profile_path, bool once)
{
  struct pmk_state ps = {0};
  load_pmk(profile_path, &ps);   // a profile already there is ready before the first association; none is no reason to exit
  for (int tries = 0; (gSock = open_port()) < 0; tries++) {
    if (tries % 30 == 0) say("the 802.1X port is not there yet (%s): waiting", strerror(-gSock));
    sleep(2);
  }
  say("connected to the 802.1X port");
  sock_send(NULL, SM8750_WIFI_8021X_LINK_QUERY, &(struct sm8750_wifi_8021x_request){0}, sizeof(struct sm8750_wifi_8021x_request), NULL, 0);
  struct handshake h = {0};
  struct sae_ctx sae = {0};
  struct ent_state ent = {0};
  uint8_t sae_pmk[32] = {0};
  bool sae_pmk_ready = false;
  uint32_t sae_pmk_generation = 0;
  struct profile menu_profile = {0};
  bool menu_profile_valid = false;
  uint32_t menu_profile_generation = 0;
  struct timeval tv = { .tv_sec = 1 };
  setsockopt(gSock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  time_t associated_at = 0;
  uint32_t nopmk_generation = 0;   // the association whose EAPOL frames found no profile (said once)
  for (;;) {
    uint8_t msg[SM8750_WIFI_8021X_MSG_MAX];
    ssize_t n = recv(gSock, msg, sizeof msg, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (h.state == 0 && associated_at && time(NULL) - associated_at > 10) {
        say("no four-way message 1 within 10 s of the association: leaving (reason 15)");
        sock_send(NULL, SM8750_WIFI_8021X_LEAVE, &(struct sm8750_wifi_8021x_request){ .generation = h.generation, .reason = 15 },
                  sizeof(struct sm8750_wifi_8021x_request), NULL, 0);
        associated_at = 0;
      }
      continue;
    }
    if (n <= 0) { say("the port closed (%s)", n < 0 ? strerror(errno) : "end"); break; }
    if ((size_t)n < sizeof(struct sm8750_wifi_8021x_hdr)) continue;
    struct sm8750_wifi_8021x_hdr hd;
    memcpy(&hd, msg, sizeof hd);
    const uint8_t *body = msg + sizeof hd;
    size_t body_len = (size_t)n - sizeof hd;
    if (hd.type == SM8750_WIFI_8021X_PROFILE && body_len == sizeof(struct sm8750_wifi_8021x_profile)) {
      struct sm8750_wifi_8021x_profile wire;
      memcpy(&wire, body, sizeof wire);
      if (profile_from_wire(&wire, &menu_profile)) {
        menu_profile_valid = true;
        menu_profile_generation = wire.generation;
        if (menu_profile_generation == h.generation && menu_profile.security) {
          if (!set_pmk_profile(&menu_profile, &ps)) {
            menu_profile_valid = false;
            say("the menu join profile's key could not be derived (generation %u)", wire.generation);
          } else if (h.akm == 8 && ps.have_sae && !sae.commit_sent && !sae_pmk_ready) {
            start_sae_exchange(&sae, &h, &ps.sae_prof, sock_send, NULL);
          }
        }
      } else {
        say("the menu join profile message was refused (invalid lengths or security kind)");
      }
      wipe(&wire, sizeof wire);
    } else if (hd.type == SM8750_WIFI_8021X_LINK && body_len >= sizeof(struct sm8750_wifi_8021x_link)) {
      struct sm8750_wifi_8021x_link l;
      memcpy(&l, body, sizeof l);
      if (l.state == SM8750_WIFI_8021X_STATE_ASSOCIATED && l.generation != h.generation) {
        wipe(&h, sizeof h);
        sae_ctx_wipe(&sae);
        wipe(sae_pmk, sizeof sae_pmk);
        sae_pmk_ready = false;
        sae_pmk_generation = 0;
        ent_state_reset_for_link(&ent, l.generation);
        h.generation = l.generation;
        memcpy(h.aa, l.bssid, 6);
        memcpy(h.spa, l.own, 6);
        h.ap_rsn_len = l.ap_rsn_len <= 64 ? l.ap_rsn_len : 0;
        h.own_rsn_len = l.own_rsn_len <= 64 ? l.own_rsn_len : 0;
        memcpy(h.ap_rsn, l.ap_rsn, h.ap_rsn_len);
        memcpy(h.own_rsn, l.own_rsn, h.own_rsn_len);
        h.pairwise = l.pairwise; h.group = l.group; h.akm = l.akm;
        if (link_arms_handshake(l.state, l.security)) {
          if (ent_akm_is_enterprise(l.akm)) {
            associated_at = 0;
            say("associated (generation %u, AID %u, %u MHz, pairwise %u, group %u, AKM %u): enterprise 802.1X (waiting for PMK)",
                l.generation, l.aid, l.freq, l.pairwise, l.group, l.akm);
          } else {
            associated_at = (l.akm == 8 && l.aid == 0) ? 0 : time(NULL);
            say("associated (generation %u, AID %u, %u MHz, pairwise %u, group %u, AKM %u): %s",
                l.generation, l.aid, l.freq, l.pairwise, l.group, l.akm,
                (l.akm == 8 && l.aid == 0) ? "WPA3-SAE pre-association" : "the four-way handshake's turn");
            bool cred_ok = false;
            if (menu_profile_valid && menu_profile_generation == l.generation && menu_profile.security) {
              cred_ok = set_pmk_profile(&menu_profile, &ps);
              if (!cred_ok) {
                menu_profile_valid = false;
                say("the menu join profile's key could not be derived (generation %u)", l.generation);
              }
            } else {
              cred_ok = load_pmk(profile_path, &ps);
            }
            if (l.akm == 8) {
              if (cred_ok && ps.have_sae) {
                if (!start_sae_exchange(&sae, &h, &ps.sae_prof, sock_send, NULL)) {
                  send_request(sock_send, NULL, SM8750_WIFI_8021X_LEAVE, h.generation, 15);
                }
              } else {
                say("no usable WPA3-SAE join profile (generation %u)", l.generation);
              }
            } else if (!cred_ok) {
              say("no usable join profile: the four-way handshake cannot run (generation %u)", l.generation);
            }
          }
        } else {
          associated_at = 0;
          say("associated (generation %u, AID %u, %u MHz, open): no four-way handshake", l.generation, l.aid, l.freq);
        }
      } else if (l.state == SM8750_WIFI_8021X_STATE_ASSOCIATED && l.generation == h.generation) {
        // Post-SAE association completion on the same generation: refresh own_rsn (40-byte PMKID RSNE + optional RSNXE)
        // and ap_rsn without wiping the SAE-derived PMK.
        h.ap_rsn_len = l.ap_rsn_len <= 64 ? l.ap_rsn_len : 0;
        h.own_rsn_len = l.own_rsn_len <= 64 ? l.own_rsn_len : 0;
        memcpy(h.ap_rsn, l.ap_rsn, h.ap_rsn_len);
        memcpy(h.own_rsn, l.own_rsn, h.own_rsn_len);
        h.pairwise = l.pairwise; h.group = l.group; h.akm = l.akm;
        if (l.aid != 0 && h.state == 0 &&
            (!ent_akm_is_enterprise(l.akm) || (ent.pmk_ready && ent.pmk_generation == l.generation)))
          associated_at = time(NULL);
        say("link refreshed (generation %u, AID %u, own_rsn %zu bytes, AKM %u)",
            l.generation, l.aid, h.own_rsn_len, l.akm);
      } else if (l.state == SM8750_WIFI_8021X_STATE_AUTHORIZED) {
        if (l.generation != 0 && l.generation != h.generation) {
          // Supplicant reconnected while already authorized: restore link metadata so later
          // in-session Enterprise re-authentication or PTK rekeys can run on this generation.
          wipe(&h, sizeof h);
          sae_ctx_wipe(&sae);
          wipe(sae_pmk, sizeof sae_pmk);
          sae_pmk_ready = false;
          sae_pmk_generation = 0;
          ent_state_reset_for_link(&ent, l.generation);
          h.generation = l.generation;
          h.state = 2;
          memcpy(h.aa, l.bssid, 6);
          memcpy(h.spa, l.own, 6);
          h.ap_rsn_len = l.ap_rsn_len <= 64 ? l.ap_rsn_len : 0;
          h.own_rsn_len = l.own_rsn_len <= 64 ? l.own_rsn_len : 0;
          memcpy(h.ap_rsn, l.ap_rsn, h.ap_rsn_len);
          memcpy(h.own_rsn, l.own_rsn, h.own_rsn_len);
          h.pairwise = l.pairwise; h.group = l.group; h.akm = l.akm;
        }
        associated_at = 0;
        say("the port is open (generation %u)", l.generation);
      } else if (l.state == SM8750_WIFI_8021X_STATE_IDLE) {
        say("not associated (generation %u, reason %u)", l.generation, l.reason);
        wipe(h.ptk, sizeof h.ptk);
        wipe(h.next_ptk, sizeof h.next_ptk);
        h.have_next_ptk = false;
        sae_ctx_wipe(&sae);
        wipe(sae_pmk, sizeof sae_pmk);
        sae_pmk_ready = false;
        sae_pmk_generation = 0;
        ent_state_wipe(&ent);
        h.state = 0; associated_at = 0;
        if (once && h.generation) break;
      }
    } else if (hd.type == SM8750_WIFI_8021X_PMK && body_len == sizeof(struct sm8750_wifi_8021x_pmk)) {
      struct sm8750_wifi_8021x_pmk wire;
      memcpy(&wire, body, sizeof wire);
      if (ent_state_accept_pmk(&ent, h.generation, h.akm, &wire)) {
        h.bad_mic = 0;
        wipe(h.next_ptk, sizeof h.next_ptk);
        h.have_next_ptk = false;
        if (h.state == 0) associated_at = time(NULL);
        say("enterprise PMK received (generation %u, AKM %u)", h.generation, h.akm);
        uint8_t early[SM8750_WIFI_8021X_EAPOL_MAX];
        size_t early_len = 0;
        if (ent_state_take_early_m1(&ent, h.generation, early, sizeof early, &early_len)) {
          say("replaying buffered four-way message 1 (%zu bytes, generation %u)", early_len, h.generation);
          int rc = on_eapol(ent.pmk, &h, early, early_len, sock_send, NULL);
          wipe(early, sizeof early);
          if (rc == 1) {
            int ra = send_request(sock_send, NULL, SM8750_WIFI_8021X_AUTHORIZE, h.generation, 0);
            say("authorize sent: %d", ra);
            associated_at = 0;
          } else if (rc < 0) {
            send_request(sock_send, NULL, SM8750_WIFI_8021X_LEAVE, h.generation, 15);
            say("left the association (generation %u)", h.generation);
            associated_at = 0;
          }
        }
      } else {
        say("enterprise PMK ignored (wire gen %u, link gen %u, AKM %u)", wire.generation, h.generation, h.akm);
      }
      wipe(&wire, sizeof wire);
    } else if (hd.type == SM8750_WIFI_8021X_AUTH_RX && body_len == sizeof(struct sm8750_wifi_8021x_auth)) {
      struct sm8750_wifi_8021x_auth a;
      memcpy(&a, body, sizeof a);
      if (a.generation == h.generation && h.akm == 8) {
        int rc = on_auth_rx(&sae, h.generation, &a, sock_send, NULL);
        if (rc == 1) {
          memcpy(sae_pmk, sae.pmk, sizeof sae_pmk);
          sae_pmk_ready = true;
          sae_pmk_generation = h.generation;
          sae_ctx_wipe(&sae);
        } else if (rc < 0) {
          sae_ctx_wipe(&sae);
          wipe(sae_pmk, sizeof sae_pmk);
          sae_pmk_ready = false;
          sae_pmk_generation = 0;
        }
      }
      wipe(&a, sizeof a);
    } else if (hd.type == SM8750_WIFI_8021X_EAPOL_RX && body_len >= sizeof(struct sm8750_wifi_8021x_eapol)) {
      struct sm8750_wifi_8021x_eapol e;
      memcpy(&e, body, sizeof e);
      if (e.generation != h.generation || sizeof e + e.pdu_len > body_len) {
        wipe(msg, sizeof msg);
        continue;
      }
      const uint8_t *pdu = body + sizeof e;
      const uint8_t *use_pmk = NULL;
      if (h.akm == 8) {
        if (sae_pmk_ready && sae_pmk_generation == h.generation) use_pmk = sae_pmk;
      } else if (ent_akm_is_enterprise(h.akm)) {
        if (ent.pmk_ready && ent.pmk_generation == h.generation) {
          if (ent_is_eapol_m1(pdu, e.pdu_len, h.akm)) {
            uint8_t m1_pmkid[16], expect_pmkid[16];
            if (ent_extract_m1_pmkid(pdu, e.pdu_len, m1_pmkid)) {
              pmkid_of(h.akm, ent.pmk, h.aa, h.spa, expect_pmkid);
              bool match = ct_memeq(m1_pmkid, expect_pmkid, 16);
              wipe(expect_pmkid, sizeof expect_pmkid);
              if (!match && ent_state_buffer_early_m1(&ent, h.generation, h.akm, pdu, e.pdu_len)) {
                say("buffered re-auth message 1 (%u bytes, PMKID differs from cached PMK; waiting for new PMK, generation %u)",
                    e.pdu_len, h.generation);
                wipe(msg, sizeof msg);
                continue;
              }
            } else if (h.state == 2) {
              // On an already-authorized link, an AP omitting PMKID KDE may be starting an EAP re-auth
              // before SM8750_WIFI_8021X_PMK arrives: keep a copy for immediate replay when new PMK arrives
              // (cleared as soon as M3 verifies if this was a same-PMK PTK rekey).
              ent_state_buffer_early_m1(&ent, h.generation, h.akm, pdu, e.pdu_len);
            }
          }
          use_pmk = ent.pmk;
        } else if (ent_state_buffer_early_m1(&ent, h.generation, h.akm, pdu, e.pdu_len)) {
          say("buffered early four-way message 1 (%u bytes, generation %u) while waiting for enterprise PMK",
              e.pdu_len, h.generation);
          wipe(msg, sizeof msg);
          continue;
        }
      } else {
        if (!ps.have && menu_profile_valid && menu_profile_generation == h.generation) set_pmk_profile(&menu_profile, &ps);
        if (!ps.have) load_pmk(profile_path, &ps);
        if (ps.have) use_pmk = ps.pmk;
      }
      if (!use_pmk) {
        if (nopmk_generation != h.generation) {
          say("an EAPOL frame came, but there is no usable PMK: dropped (generation %u)", h.generation);
          nopmk_generation = h.generation;
        }
        wipe(msg, sizeof msg);
        continue;
      }
      int rc = on_eapol(use_pmk, &h, pdu, e.pdu_len, sock_send, NULL);
      if (rc == 1) {
        ent_state_clear_early_m1(&ent);
        int ra = send_request(sock_send, NULL, SM8750_WIFI_8021X_AUTHORIZE, h.generation, 0);
        say("authorize sent: %d", ra);
        associated_at = 0;
      } else if (rc < 0) {
        send_request(sock_send, NULL, SM8750_WIFI_8021X_LEAVE, h.generation, 15);
        say("left the association (generation %u)", h.generation);
        associated_at = 0;
      }
    } else if (hd.type == SM8750_WIFI_8021X_RESULT && body_len >= sizeof(struct sm8750_wifi_8021x_result)) {
      struct sm8750_wifi_8021x_result r;
      memcpy(&r, body, sizeof r);
      if (r.status) say("request %u (seq %u): status %d, detail %u", r.request, hd.seq, r.status, r.detail);
    }
    wipe(msg, sizeof msg);
  }
  sae_ctx_wipe(&sae);
  ent_state_wipe(&ent);
  wipe(sae_pmk, sizeof sae_pmk);
  wipe(&ps, sizeof ps);
  wipe(&menu_profile, sizeof menu_profile);
  wipe(&h, sizeof h);
  return 0;
}

// --------------------------------------------------------------------------------------------------------- self-test
static int gFails;
static void check(bool ok, const char *what) { printf("  %s  %s\n", ok ? "ok  " : "FAIL", what); if (!ok) gFails++; }

static int hexeq(const uint8_t *b, const char *hex)
{
  for (size_t i = 0; hex[2 * i]; i++) { unsigned v; sscanf(hex + 2 * i, "%2x", &v); if (b[i] != v) return 0; }
  return 1;
}

// A model authenticator for the self-test: holds what it sent and what came back.
struct model {
  uint8_t pmk[32], aa[6], spa[6], anonce[32], gtk[16], igtk[16];
  uint8_t last[SM8750_WIFI_8021X_EAPOL_MAX];
  size_t last_len;
  int eapol_tx, keys, key_group_index, igtk_index, auth_tx;
  struct sm8750_wifi_8021x_auth last_auth;
  uint64_t igtk_rsc;
  uint8_t tk[16], gtk_got[16], igtk_got[16];
};

static int model_send(void *ctx, uint16_t type, const void *body, size_t body_len, const void *tail, size_t tail_len)
{
  struct model *m = ctx;
  if (type == SM8750_WIFI_8021X_EAPOL_TX) { memcpy(m->last, tail, tail_len); m->last_len = tail_len; m->eapol_tx++; }
  if (type == SM8750_WIFI_8021X_AUTH_TX && body_len == sizeof m->last_auth) {
    memcpy(&m->last_auth, body, sizeof m->last_auth);
    m->auth_tx++;
  }
  if (type == SM8750_WIFI_8021X_KEY) {
    const struct sm8750_wifi_8021x_key *k = body;
    if (k->group && k->cipher == 7) {
      memcpy(m->igtk_got, k->key, 16);
      m->igtk_index = k->index;
      m->igtk_rsc = k->rsc;
    } else if (k->group) {
      memcpy(m->gtk_got, k->key, 16);
      m->key_group_index = k->index;
    } else {
      memcpy(m->tk, k->key, 16);
    }
    m->keys++;
  }
  return 0;
}

static int self_test(void)
{
  printf("sm8750-wifi-supplicant self-test\n");
  // IEEE 802.11-2020 annex J.4 (PSK mapping): passphrase "password", SSID "IEEE".
  uint8_t pmk[32];
  check(pmk_from_passphrase("password", (const uint8_t *)"IEEE", 4, pmk) == 0 &&
        hexeq(pmk, "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e"), "PBKDF2: the PSK mapping's published vector");
  // RFC 3394 4.1: KEK 000102..0f wraps 00112233..ff.
  uint8_t kek[16], key[16], wrapped[24], back[16];
  for (int i = 0; i < 16; i++) { kek[i] = (uint8_t)i; key[i] = (uint8_t)(0x11 * i); }
  size_t wl = sizeof wrapped, bl = sizeof back;
  check(aes_wrap(kek, 16, key, 16, wrapped, &wl) == 0 && wl == 24 && hexeq(wrapped, "1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5"),
        "AES key wrap: RFC 3394's 128-bit vector");
  check(aes_unwrap(kek, 16, wrapped, 24, back, &bl) == 0 && bl == 16 && !memcmp(back, key, 16), "AES key unwrap gives it back");
  wrapped[3] ^= 1;
  bl = sizeof back;
  check(aes_unwrap(kek, 16, wrapped, 24, back, &bl) != 0, "AES key unwrap refuses a changed block");
  // RFC 4493 §4 AES-128-CMAC official test vectors (0, 16, 40 bytes).
  const uint8_t cmac_key[16] = {
    0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c
  };
  const uint8_t cmac_msg[40] = {
    0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
    0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c, 0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51,
    0x30, 0xc8, 0x1c, 0x46, 0xa3, 0x5c, 0xe4, 0x11
  };
  uint8_t cmac[16];
  aes_cmac_128(cmac_key, cmac_msg, 0, cmac);
  check(hexeq(cmac, "bb1d6929e95937287fa37d129b756746"), "AES-128-CMAC: RFC 4493 empty vector");
  aes_cmac_128(cmac_key, cmac_msg, 16, cmac);
  check(hexeq(cmac, "070a16b46b4d4144f79bdd9dd04a287c"), "AES-128-CMAC: RFC 4493 16-byte vector");
  aes_cmac_128(cmac_key, cmac_msg, 40, cmac);
  check(hexeq(cmac, "dfa66747de9ae63030ca32611497c827"), "AES-128-CMAC: RFC 4493 40-byte vector");

  // A full exchange against the model authenticator (AKM 2 PSK-SHA1).
  struct model m = {0};
  memcpy(m.pmk, pmk, 32);
  for (int i = 0; i < 6; i++) { m.aa[i] = (uint8_t)(0x02 + i); m.spa[i] = (uint8_t)(0x12 + i); }
  arc4random_buf(m.anonce, 32);
  arc4random_buf(m.gtk, 16);
  struct handshake h = {0};
  h.generation = 7;
  memcpy(h.aa, m.aa, 6); memcpy(h.spa, m.spa, 6);
  const uint8_t rsn[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0};
  memcpy(h.ap_rsn, rsn, sizeof rsn); h.ap_rsn_len = sizeof rsn;
  memcpy(h.own_rsn, rsn, sizeof rsn); h.own_rsn_len = sizeof rsn;
  h.pairwise = 4; h.group = 4; h.akm = 2;
  uint8_t f[512], replay[8] = {0, 0, 0, 0, 0, 0, 0, 1}, zero16[16] = {0};
  size_t n = build_key(2, f, 2 | KI_PAIRWISE | KI_ACK, replay, m.anonce, NULL, 0, zero16);
  check(on_eapol(pmk, &h, f, n, model_send, &m) == 0 && m.eapol_tx == 1 && h.state == 1, "message 1 answered with message 2");
  // The model derives the same PTK from message 2's SNonce and checks its MIC.
  struct handshake a = h;
  memcpy(a.snonce, m.last + K_NONCE, 32);
  memcpy(a.anonce, m.anonce, 32);
  derive_ptk(m.pmk, &a);
  uint8_t mic[16];
  mic_of(2, a.ptk, m.last, m.last_len, mic);
  check(!memcmp(mic, m.last + K_MIC, 16) && be16(m.last + K_INFO) == (2 | KI_PAIRWISE | KI_MIC), "message 2's MIC verifies at the authenticator");
  check(be16(m.last + K_DATALEN) == sizeof rsn && !memcmp(m.last + K_DATA, rsn, sizeof rsn), "message 2 carries our RSN element");
  // Message 3: the RSN element and the GTK KDE, wrapped with the KEK, padded to a multiple of 8.
  uint8_t kd[128]; size_t kl = 0;
  memcpy(kd, rsn, sizeof rsn); kl = sizeof rsn;
  kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 1; kd[kl++] = 0;
  memcpy(kd + kl, m.gtk, 16); kl += 16;
  kd[kl++] = 0xdd; while (kl % 8) kd[kl++] = 0;
  uint8_t wk[160]; size_t wkl = sizeof wk;
  check(aes_wrap(a.ptk + 16, 16, kd, kl, wk, &wkl) == 0, "the model wraps message 3's key data");
  replay[7] = 2;
  n = build_key(2, f, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m.anonce, wk, (uint16_t)wkl, a.ptk);
  f[K_RSC] = 5;   // a receive sequence counter of 5
  mic_of(2, a.ptk, f, n, f + K_MIC);
  int r3 = on_eapol(pmk, &h, f, n, model_send, &m);
  check(r3 == 1 && m.eapol_tx == 2 && h.state == 2, "message 3 checked and answered with message 4");
  mic_of(2, a.ptk, m.last, m.last_len, mic);
  check(!memcmp(mic, m.last + K_MIC, 16) && be16(m.last + K_INFO) == (2 | KI_PAIRWISE | KI_MIC | KI_SECURE), "message 4's MIC verifies");
  check(m.keys == 2 && !memcmp(m.tk, a.ptk + 32, 16) && !memcmp(m.gtk_got, m.gtk, 16) && m.key_group_index == 1,
        "the pairwise key and the group key (index 1) handed over");
  // A message 3 with a wrong MIC is refused; a changed RSN element makes the client leave.
  struct handshake h2 = h; h2.state = 1; h2.replay_seen = false; h2.bad_mic = 0;
  replay[7] = 3;
  n = build_key(2, f, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m.anonce, wk, (uint16_t)wkl, a.ptk);
  f[K_MIC] ^= 1;
  check(on_eapol(pmk, &h2, f, n, model_send, &m) == 0 && h2.state == 1, "a message 3 with a wrong MIC is ignored");
  struct handshake h3 = h; h3.state = 1; h3.replay_seen = false; h3.ap_rsn[3] ^= 1;
  n = build_key(2, f, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m.anonce, wk, (uint16_t)wkl, a.ptk);
  check(on_eapol(pmk, &h3, f, n, model_send, &m) < 0, "a message 3 whose RSN element differs from the beacon's makes the client leave");
  // A replayed message 3 (same counter) is ignored.
  replay[7] = 2;
  n = build_key(2, f, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m.anonce, wk, (uint16_t)wkl, a.ptk);
  int before = m.eapol_tx;
  check(on_eapol(pmk, &h, f, n, model_send, &m) == 0 && m.eapol_tx == before, "a replayed message 3 is ignored");
  check(!link_arms_handshake(SM8750_WIFI_8021X_STATE_ASSOCIATED, 0), "an open association does not arm the handshake timeout");
  check(link_arms_handshake(SM8750_WIFI_8021X_STATE_ASSOCIATED, 1), "a WPA2-PSK association arms the handshake timeout");
  check(!link_arms_handshake(SM8750_WIFI_8021X_STATE_AUTHORIZED, 1), "an authorized link does not arm the handshake timeout");
  // Group rekey.
  uint8_t gtk2[16]; arc4random_buf(gtk2, 16);
  kl = 0; kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 2; kd[kl++] = 0;
  memcpy(kd + kl, gtk2, 16); kl += 16;
  wkl = sizeof wk;
  aes_wrap(a.ptk + 16, 16, kd, kl, wk, &wkl);
  replay[7] = 4;
  n = build_key(2, f, 2 | KI_ACK | KI_MIC | KI_SECURE | KI_ENCRYPTED, replay, NULL, wk, (uint16_t)wkl, a.ptk);
  check(on_eapol(pmk, &h, f, n, model_send, &m) == 0 && !memcmp(m.gtk_got, gtk2, 16) && m.key_group_index == 2 &&
        be16(m.last + K_INFO) == (2 | KI_MIC | KI_SECURE), "a group rekey answered with group message 2 and the new key (index 2)");

  // Full AKM 6 (PSK-SHA256 + PMF / IGTK) exchange: key descriptor version 3, KDF-384, AES-128-CMAC MIC, IGTK KDE.
  struct model m6 = {0};
  memcpy(m6.pmk, pmk, 32);
  memcpy(m6.aa, m.aa, 6); memcpy(m6.spa, m.spa, 6);
  arc4random_buf(m6.anonce, 32);
  arc4random_buf(m6.gtk, 16);
  arc4random_buf(m6.igtk, 16);
  struct handshake h6 = {0};
  h6.generation = 8;
  memcpy(h6.aa, m6.aa, 6); memcpy(h6.spa, m6.spa, 6);
  const uint8_t rsn6[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 6, 0xc0, 0};
  memcpy(h6.ap_rsn, rsn6, sizeof rsn6); h6.ap_rsn_len = sizeof rsn6;
  memcpy(h6.own_rsn, rsn6, sizeof rsn6); h6.own_rsn_len = sizeof rsn6;
  h6.pairwise = 4; h6.group = 4; h6.akm = 6;
  replay[7] = 1;
  n = build_key(6, f, 3 | KI_PAIRWISE | KI_ACK, replay, m6.anonce, NULL, 0, zero16);
  check(on_eapol(pmk, &h6, f, n, model_send, &m6) == 0 && m6.eapol_tx == 1 && h6.state == 1, "AKM 6: M1 answered with M2 (ver 3)");
  struct handshake a6 = h6;
  memcpy(a6.snonce, m6.last + K_NONCE, 32);
  memcpy(a6.anonce, m6.anonce, 32);
  derive_ptk(m6.pmk, &a6);
  mic_of(6, a6.ptk, m6.last, m6.last_len, mic);
  check(!memcmp(mic, m6.last + K_MIC, 16) && be16(m6.last + K_INFO) == (3 | KI_PAIRWISE | KI_MIC),
        "AKM 6: M2 AES-128-CMAC MIC verifies");
  // M3 with GTK + IGTK KDE (key_id=4, ipn=7).
  kl = 0;
  memcpy(kd, rsn6, sizeof rsn6); kl = sizeof rsn6;
  kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 1; kd[kl++] = 0;
  memcpy(kd + kl, m6.gtk, 16); kl += 16;
  kd[kl++] = 0xdd; kd[kl++] = 28; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 9;
  kd[kl++] = 4; kd[kl++] = 0; kd[kl++] = 7; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0;
  memcpy(kd + kl, m6.igtk, 16); kl += 16;
  kd[kl++] = 0xdd; while (kl % 8) kd[kl++] = 0;
  wkl = sizeof wk;
  check(aes_wrap(a6.ptk + 16, 16, kd, kl, wk, &wkl) == 0, "AKM 6: M3 key data wraps");
  replay[7] = 2;
  n = build_key(6, f, 3 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m6.anonce, wk, (uint16_t)wkl, a6.ptk);
  check(on_eapol(pmk, &h6, f, n, model_send, &m6) == 1 && m6.keys == 3 && m6.igtk_index == 4 && m6.igtk_rsc == 7 &&
        !memcmp(m6.igtk_got, m6.igtk, 16), "AKM 6: M3 installs PTK, GTK, and IGTK (index 4, IPN 7)");
  // AKM 6 M3 without IGTK must be rejected.
  struct handshake h6_noigtk = h6; h6_noigtk.state = 1; h6_noigtk.replay_seen = false;
  kl = 0;
  memcpy(kd, rsn6, sizeof rsn6); kl = sizeof rsn6;
  kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 1; kd[kl++] = 0;
  memcpy(kd + kl, m6.gtk, 16); kl += 16;
  kd[kl++] = 0xdd; while (kl % 8) kd[kl++] = 0;
  wkl = sizeof wk;
  aes_wrap(a6.ptk + 16, 16, kd, kl, wk, &wkl);
  replay[7] = 3;
  n = build_key(6, f, 3 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m6.anonce, wk, (uint16_t)wkl, a6.ptk);
  check(on_eapol(pmk, &h6_noigtk, f, n, model_send, &m6) < 0, "AKM 6: M3 without IGTK is rejected");

  // Full WPA3-SAE H2E pre-association Commit/Confirm + AKM 8 (key_desc_ver=0) 4-way with RSNE+RSNXE + IGTK.
  struct model m8 = {0};
  memcpy(m8.aa, m.aa, 6); memcpy(m8.spa, m.spa, 6);
  arc4random_buf(m8.anonce, 32);
  arc4random_buf(m8.gtk, 16);
  arc4random_buf(m8.igtk, 16);
  struct handshake h8 = {0};
  h8.generation = 9;
  memcpy(h8.aa, m8.aa, 6); memcpy(h8.spa, m8.spa, 6);
  const uint8_t ap_rsn8[] = {
    48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 8, 0xc0, 0,
    SM8750_WIFI_RSNXE_ID, 1, SM8750_WIFI_RSNXE_H2E
  };
  memcpy(h8.ap_rsn, ap_rsn8, sizeof ap_rsn8); h8.ap_rsn_len = sizeof ap_rsn8;
  memcpy(h8.own_rsn, ap_rsn8, sizeof ap_rsn8); h8.own_rsn_len = sizeof ap_rsn8;
  h8.pairwise = 4; h8.group = 4; h8.akm = 8;
  struct profile sae_prof = {0};
  memcpy(sae_prof.ssid, "test-wpa3", 9); sae_prof.ssid_len = 9;
  memcpy(sae_prof.psk, "correct horse", 13); sae_prof.psk_len = 13;
  sae_prof.security = 2;
  struct sae_ctx sta_sae = {0}, ap_sae = {0};
  check(start_sae_exchange(&sta_sae, &h8, &sae_prof, model_send, &m8) && m8.auth_tx == 1 &&
        m8.last_auth.transaction == SM8750_WIFI_8021X_AUTH_TX_COMMIT &&
        m8.last_auth.status == SM8750_WIFI_SAE_H2E_STATUS, "WPA3-SAE H2E: STA commit sent with status 126");
  uint8_t ap_commit[SM8750_SAE_COMMIT_LEN], ap_confirm[SM8750_SAE_CONFIRM_LEN], ap_pmkid[16];
  check(sae_start_commit(&ap_sae, &gSaeOps, true, sae_prof.ssid, sae_prof.ssid_len,
                         (const uint8_t *)sae_prof.psk, sae_prof.psk_len, h8.aa, h8.spa, ap_commit),
        "WPA3-SAE H2E: model AP commit built");
  check(sae_process_peer_commit(&ap_sae, &gSaeOps, m8.last_auth.payload, ap_confirm, ap_pmkid) == 1,
        "WPA3-SAE H2E: model AP accepts STA commit");
  struct sm8750_wifi_8021x_auth rx_commit = {
    .generation = h8.generation, .transaction = SM8750_WIFI_8021X_AUTH_TX_COMMIT,
    .payload_len = SM8750_SAE_COMMIT_LEN, .status = SM8750_WIFI_SAE_H2E_STATUS
  };
  memcpy(rx_commit.payload, ap_commit, sizeof ap_commit);
  check(on_auth_rx(&sta_sae, h8.generation, &rx_commit, model_send, &m8) == 0 && m8.auth_tx == 2 &&
        m8.last_auth.transaction == SM8750_WIFI_8021X_AUTH_TX_CONFIRM && m8.last_auth.pmkid_len == 16 &&
        !memcmp(m8.last_auth.pmkid, ap_pmkid, 16), "WPA3-SAE H2E: STA confirm + matching PMKID sent");
  check(sae_verify_peer_confirm(&ap_sae, &gSaeOps, m8.last_auth.payload), "WPA3-SAE H2E: model AP verifies STA confirm");
  struct sm8750_wifi_8021x_auth rx_confirm = {
    .generation = h8.generation, .transaction = SM8750_WIFI_8021X_AUTH_TX_CONFIRM,
    .payload_len = SM8750_SAE_CONFIRM_LEN, .status = 0
  };
  memcpy(rx_confirm.payload, ap_confirm, sizeof ap_confirm);
  check(on_auth_rx(&sta_sae, h8.generation, &rx_confirm, model_send, &m8) == 1 && m8.auth_tx == 3 &&
        m8.last_auth.transaction == SM8750_WIFI_8021X_AUTH_TX_VERIFIED && !memcmp(sta_sae.pmk, ap_sae.pmk, 32),
        "WPA3-SAE H2E: STA verifies AP confirm and derives matching PMK");
  // AKM 8 4-way handshake with key_desc_ver = 0 and RSNE+RSNXE in M3.
  memcpy(m8.pmk, ap_sae.pmk, 32);
  replay[7] = 1;
  n = build_key(8, f, 0 | KI_PAIRWISE | KI_ACK, replay, m8.anonce, NULL, 0, zero16);
  check(on_eapol(sta_sae.pmk, &h8, f, n, model_send, &m8) == 0 && m8.eapol_tx == 1 && h8.state == 1,
        "AKM 8: M1 answered with M2 (ver 0)");
  struct handshake a8 = h8;
  memcpy(a8.snonce, m8.last + K_NONCE, 32);
  memcpy(a8.anonce, m8.anonce, 32);
  derive_ptk(m8.pmk, &a8);
  mic_of(8, a8.ptk, m8.last, m8.last_len, mic);
  check(!memcmp(mic, m8.last + K_MIC, 16) && be16(m8.last + K_INFO) == (0 | KI_PAIRWISE | KI_MIC),
        "AKM 8: M2 AES-128-CMAC MIC verifies");
  kl = 0;
  memcpy(kd, ap_rsn8, sizeof ap_rsn8); kl = sizeof ap_rsn8;
  kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 1; kd[kl++] = 0;
  memcpy(kd + kl, m8.gtk, 16); kl += 16;
  kd[kl++] = 0xdd; kd[kl++] = 28; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 9;
  kd[kl++] = 5; kd[kl++] = 0; kd[kl++] = 9; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0;
  memcpy(kd + kl, m8.igtk, 16); kl += 16;
  kd[kl++] = 0xdd; while (kl % 8) kd[kl++] = 0;
  wkl = sizeof wk;
  check(aes_wrap(a8.ptk + 16, 16, kd, kl, wk, &wkl) == 0, "AKM 8: M3 key data wraps");
  replay[7] = 2;
  n = build_key(8, f, 0 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m8.anonce, wk, (uint16_t)wkl, a8.ptk);
  check(on_eapol(sta_sae.pmk, &h8, f, n, model_send, &m8) == 1 && m8.keys == 3 && m8.igtk_index == 5 && m8.igtk_rsc == 9,
        "AKM 8: M3 verifies RSNE+RSNXE and installs PTK, GTK, and IGTK (index 5, IPN 9)");
  // Stripped RSNXE in M3 must be rejected as a downgrade.
  struct handshake h8_strip = h8; h8_strip.state = 1; h8_strip.replay_seen = false;
  kl = 0;
  memcpy(kd, ap_rsn8, 22); kl = 22;   // omit trailing 3-byte RSNXE
  kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 1; kd[kl++] = 0;
  memcpy(kd + kl, m8.gtk, 16); kl += 16;
  kd[kl++] = 0xdd; kd[kl++] = 28; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 9;
  kd[kl++] = 5; kd[kl++] = 0; kd[kl++] = 9; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0;
  memcpy(kd + kl, m8.igtk, 16); kl += 16;
  kd[kl++] = 0xdd; while (kl % 8) kd[kl++] = 0;
  wkl = sizeof wk;
  aes_wrap(a8.ptk + 16, 16, kd, kl, wk, &wkl);
  replay[7] = 3;
  n = build_key(8, f, 0 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m8.anonce, wk, (uint16_t)wkl, a8.ptk);
  check(on_eapol(sta_sae.pmk, &h8_strip, f, n, model_send, &m8) < 0, "AKM 8: M3 with stripped RSNXE is rejected");
  sae_ctx_wipe(&sta_sae);
  sae_ctx_wipe(&ap_sae);

  // Full WPA2-Enterprise (AKM 1: key_desc_ver=2, HMAC-SHA1-128) with PMKID KDE in early M1 + replay + in-session re-auth.
  struct model m1 = {0};
  arc4random_buf(m1.pmk, 32);
  memcpy(m1.aa, m.aa, 6); memcpy(m1.spa, m.spa, 6);
  arc4random_buf(m1.anonce, 32);
  arc4random_buf(m1.gtk, 16);
  struct handshake h1 = {0};
  h1.generation = 10;
  memcpy(h1.aa, m1.aa, 6); memcpy(h1.spa, m1.spa, 6);
  const uint8_t rsn1[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 1, 0, 0};
  memcpy(h1.ap_rsn, rsn1, sizeof rsn1); h1.ap_rsn_len = sizeof rsn1;
  memcpy(h1.own_rsn, rsn1, sizeof rsn1); h1.own_rsn_len = sizeof rsn1;
  h1.pairwise = 4; h1.group = 4; h1.akm = 1;
  uint8_t pmkid_kde[22] = {0xdd, 20, 0x00, 0x0f, 0xac, 4};
  arc4random_buf(pmkid_kde + 6, 16);
  replay[7] = 1;
  n = build_key(1, f, 2 | KI_PAIRWISE | KI_ACK, replay, m1.anonce, pmkid_kde, sizeof pmkid_kde, zero16);
  struct ent_state ent_t = {0};
  ent_state_reset_for_link(&ent_t, h1.generation);
  check(ent_state_buffer_early_m1(&ent_t, h1.generation, h1.akm, f, n),
        "AKM 1: early M1 (with PMKID KDE) buffered before PMK arrives");
  struct sm8750_wifi_8021x_pmk wire_pmk = { .version = SM8750_WIFI_8021X_PMK_VERSION, .generation = h1.generation };
  memcpy(wire_pmk.pmk, m1.pmk, 32);
  check(ent_state_accept_pmk(&ent_t, h1.generation, h1.akm, &wire_pmk), "AKM 1: enterprise PMK accepted");
  uint8_t replayed[SM8750_WIFI_8021X_EAPOL_MAX];
  size_t replayed_len = 0;
  check(ent_state_take_early_m1(&ent_t, h1.generation, replayed, sizeof replayed, &replayed_len) && replayed_len == n,
        "AKM 1: buffered early M1 popped for immediate replay");
  check(on_eapol(ent_t.pmk, &h1, replayed, replayed_len, model_send, &m1) == 0 && m1.eapol_tx == 1 && h1.state == 1,
        "AKM 1: replayed M1 answered with M2 (ver 2)");
  struct handshake a1 = h1;
  memcpy(a1.snonce, m1.last + K_NONCE, 32);
  memcpy(a1.anonce, m1.anonce, 32);
  derive_ptk(m1.pmk, &a1);
  mic_of(1, a1.ptk, m1.last, m1.last_len, mic);
  check(!memcmp(mic, m1.last + K_MIC, 16) && be16(m1.last + K_INFO) == (2 | KI_PAIRWISE | KI_MIC),
        "AKM 1: M2 HMAC-SHA1-128 MIC verifies");
  kl = 0;
  memcpy(kd, rsn1, sizeof rsn1); kl = sizeof rsn1;
  kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 1; kd[kl++] = 0;
  memcpy(kd + kl, m1.gtk, 16); kl += 16;
  kd[kl++] = 0xdd; while (kl % 8) kd[kl++] = 0;
  wkl = sizeof wk;
  check(aes_wrap(a1.ptk + 16, 16, kd, kl, wk, &wkl) == 0, "AKM 1: M3 key data wraps");
  replay[7] = 2;
  n = build_key(1, f, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m1.anonce, wk, (uint16_t)wkl, a1.ptk);
  check(on_eapol(ent_t.pmk, &h1, f, n, model_send, &m1) == 1 && m1.keys == 2 && !memcmp(m1.tk, a1.ptk + 32, 16),
        "AKM 1: M3 installs PTK and GTK");
  // In-session EAP re-authentication on the same generation with a fresh PMK:
  // 1) M1 with new PMKID arrives BEFORE SM8750_WIFI_8021X_PMK: PMKID mismatch against cached PMK is detected
  //    and buffered without sending a bogus M2 or clobbering active h1.ptk (active GTK rekey still works!).
  uint8_t new_pmk[32], got_pmkid[16], old_pmkid[16], new_pmkid[16];
  arc4random_buf(new_pmk, 32);
  arc4random_buf(m1.anonce, 32);
  pmkid_of(1, ent_t.pmk, h1.aa, h1.spa, old_pmkid);
  pmkid_of(1, new_pmk, h1.aa, h1.spa, new_pmkid);
  memcpy(pmkid_kde + 6, new_pmkid, 16);
  replay[7] = 3;
  n = build_key(1, f, 2 | KI_PAIRWISE | KI_ACK, replay, m1.anonce, pmkid_kde, sizeof pmkid_kde, zero16);
  check(ent_extract_m1_pmkid(f, n, got_pmkid) && !ct_memeq(got_pmkid, old_pmkid, 16) && ct_memeq(got_pmkid, new_pmkid, 16),
        "AKM 1: re-auth M1 PMKID mismatch against cached PMK detected");
  check(ent_state_buffer_early_m1(&ent_t, h1.generation, h1.akm, f, n),
        "AKM 1: re-auth M1 buffered ahead of new PMK");
  // Active PTK remains intact while buffered M1 waits -> group rekey under old PTK still succeeds!
  uint8_t gtk_mid[16]; arc4random_buf(gtk_mid, 16);
  kl = 0; kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 2; kd[kl++] = 0;
  memcpy(kd + kl, gtk_mid, 16); kl += 16;
  wkl = sizeof wk;
  check(aes_wrap(a1.ptk + 16, 16, kd, kl, wk, &wkl) == 0, "AKM 1: mid-reauth group rekey wraps under active PTK");
  replay[7] = 4;
  uint8_t gf[256];
  size_t gn = build_key(1, gf, 2 | KI_ACK | KI_MIC | KI_SECURE | KI_ENCRYPTED, replay, NULL, wk, (uint16_t)wkl, a1.ptk);
  check(on_eapol(ent_t.pmk, &h1, gf, gn, model_send, &m1) == 0 && !memcmp(m1.gtk_got, gtk_mid, 16) && m1.key_group_index == 2,
        "AKM 1: active PTK preserved for GTK rekey before new PMK arrives");
  // Now new PMK arrives: replay buffered re-auth M1 -> M2 -> M3 -> rotated PTK/GTK committed!
  memcpy(m1.pmk, new_pmk, 32);
  memcpy(wire_pmk.pmk, new_pmk, 32);
  check(ent_state_accept_pmk(&ent_t, h1.generation, h1.akm, &wire_pmk), "AKM 1: in-session re-auth PMK accepted");
  check(ent_state_take_early_m1(&ent_t, h1.generation, replayed, sizeof replayed, &replayed_len) && replayed_len == n,
        "AKM 1: buffered re-auth M1 popped on new PMK");
  check(on_eapol(ent_t.pmk, &h1, replayed, replayed_len, model_send, &m1) == 0 && h1.have_next_ptk && h1.state == 2,
        "AKM 1: replayed re-auth M1 answered with M2 without clobbering active h1.state/ptk");
  // Replayed M1 (replay=3) must NOT rewind h1.replay behind Group M1 (replay=4).
  int keys_before_replay = m1.keys;
  check(on_eapol(ent_t.pmk, &h1, gf, gn, model_send, &m1) == 0 && m1.keys == keys_before_replay,
        "AKM 1: replayed Group M1 (replay=4) still rejected after replayed M1 (replay=3)");
  a1 = h1;
  memcpy(a1.snonce, m1.last + K_NONCE, 32);
  memcpy(a1.anonce, m1.anonce, 32);
  derive_ptk(m1.pmk, &a1);
  kl = 0;
  memcpy(kd, rsn1, sizeof rsn1); kl = sizeof rsn1;
  kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 1; kd[kl++] = 0;
  memcpy(kd + kl, m1.gtk, 16); kl += 16;
  kd[kl++] = 0xdd; while (kl % 8) kd[kl++] = 0;
  wkl = sizeof wk;
  check(aes_wrap(a1.ptk + 16, 16, kd, kl, wk, &wkl) == 0, "AKM 1: re-auth M3 wraps");
  replay[7] = 5;
  n = build_key(1, f, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m1.anonce, wk, (uint16_t)wkl, a1.ptk);
  check(on_eapol(ent_t.pmk, &h1, f, n, model_send, &m1) == 1 && !h1.have_next_ptk && !memcmp(m1.tk, a1.ptk + 32, 16) &&
        !memcmp(h1.ptk, a1.ptk, 48), "AKM 1: in-session re-auth commits rotated PTK and GTK");
  wipe(new_pmk, sizeof new_pmk);
  ent_state_wipe(&ent_t);

  // Full WPA2-Enterprise-SHA256 / WPA3-Enterprise 128-bit (AKM 5: key_desc_ver=3, AES-128-CMAC, mandatory IGTK).
  struct model m5 = {0};
  arc4random_buf(m5.pmk, 32);
  memcpy(m5.aa, m.aa, 6); memcpy(m5.spa, m.spa, 6);
  arc4random_buf(m5.anonce, 32);
  arc4random_buf(m5.gtk, 16);
  arc4random_buf(m5.igtk, 16);
  struct handshake h5 = {0};
  h5.generation = 11;
  memcpy(h5.aa, m5.aa, 6); memcpy(h5.spa, m5.spa, 6);
  const uint8_t rsn5[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 5, 0xc0, 0};
  memcpy(h5.ap_rsn, rsn5, sizeof rsn5); h5.ap_rsn_len = sizeof rsn5;
  memcpy(h5.own_rsn, rsn5, sizeof rsn5); h5.own_rsn_len = sizeof rsn5;
  h5.pairwise = 4; h5.group = 4; h5.akm = 5;
  replay[7] = 1;
  n = build_key(5, f, 3 | KI_PAIRWISE | KI_ACK, replay, m5.anonce, NULL, 0, zero16);
  check(on_eapol(m5.pmk, &h5, f, n, model_send, &m5) == 0 && m5.eapol_tx == 1 && h5.state == 1,
        "AKM 5: M1 answered with M2 (ver 3)");
  struct handshake a5 = h5;
  memcpy(a5.snonce, m5.last + K_NONCE, 32);
  memcpy(a5.anonce, m5.anonce, 32);
  derive_ptk(m5.pmk, &a5);
  mic_of(5, a5.ptk, m5.last, m5.last_len, mic);
  check(!memcmp(mic, m5.last + K_MIC, 16) && be16(m5.last + K_INFO) == (3 | KI_PAIRWISE | KI_MIC),
        "AKM 5: M2 AES-128-CMAC MIC verifies");
  kl = 0;
  memcpy(kd, rsn5, sizeof rsn5); kl = sizeof rsn5;
  kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 1; kd[kl++] = 0;
  memcpy(kd + kl, m5.gtk, 16); kl += 16;
  kd[kl++] = 0xdd; kd[kl++] = 28; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 9;
  kd[kl++] = 4; kd[kl++] = 0; kd[kl++] = 11; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0;
  memcpy(kd + kl, m5.igtk, 16); kl += 16;
  kd[kl++] = 0xdd; while (kl % 8) kd[kl++] = 0;
  wkl = sizeof wk;
  check(aes_wrap(a5.ptk + 16, 16, kd, kl, wk, &wkl) == 0, "AKM 5: M3 key data wraps");
  replay[7] = 2;
  n = build_key(5, f, 3 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m5.anonce, wk, (uint16_t)wkl, a5.ptk);
  check(on_eapol(m5.pmk, &h5, f, n, model_send, &m5) == 1 && m5.keys == 3 && m5.igtk_index == 4 && m5.igtk_rsc == 11 &&
        !memcmp(m5.igtk_got, m5.igtk, 16), "AKM 5: M3 installs PTK, GTK, and IGTK (index 4, IPN 11)");
  // AKM 5 M3 without IGTK must be rejected.
  struct handshake h5_noigtk = h5; h5_noigtk.state = 1; h5_noigtk.replay_seen = false;
  kl = 0;
  memcpy(kd, rsn5, sizeof rsn5); kl = sizeof rsn5;
  kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 1; kd[kl++] = 0;
  memcpy(kd + kl, m5.gtk, 16); kl += 16;
  kd[kl++] = 0xdd; while (kl % 8) kd[kl++] = 0;
  wkl = sizeof wk;
  aes_wrap(a5.ptk + 16, 16, kd, kl, wk, &wkl);
  replay[7] = 3;
  n = build_key(5, f, 3 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m5.anonce, wk, (uint16_t)wkl, a5.ptk);
  check(on_eapol(m5.pmk, &h5_noigtk, f, n, model_send, &m5) < 0, "AKM 5: M3 without IGTK is rejected");
  wipe(&wire_pmk, sizeof wire_pmk);
  wipe(replayed, sizeof replayed);
  printf("%s: %d failure(s)\n", gFails ? "FAIL" : "PASS", gFails);
  return gFails ? 1 : 0;
}

int main(int argc, char **argv)
{
  const char *profile = DEFAULT_PROFILE;
  bool once = false;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--self-test")) return self_test();
    if (!strcmp(argv[i], "--profile") && i + 1 < argc) profile = argv[++i];
    else if (!strcmp(argv[i], "--once")) once = true;
    else { fprintf(stderr, "usage: sm8750-wifi-supplicant [--profile FILE] [--once] | --self-test\n"); return 64; }
  }
  if (geteuid() != 0) { fprintf(stderr, "sm8750-wifi-supplicant: run as root\n"); return 1; }
  openlog("sm8750-wifi-supplicant", LOG_PID, LOG_DAEMON);
  gSyslog = true;
  return run(profile, once);
}
