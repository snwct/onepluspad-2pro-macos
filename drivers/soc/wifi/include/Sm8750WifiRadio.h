// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sibling kernel boundary between Sm8750Wifi (WCN7860 radio/WMI/DP owner), Sm8750Wifi80211 (en0),
// and Sm8750AirLink (native IO80211Controller + IO80211AWDLProtocol for awdl0).
//
// Locking contract (matches Sm8750WifiNet.h):
//   - Callers never hold Sm8750WifiNet's gNetCallLock when calling into this header.
//   - sm8750_wifi_awdl_detach() and sm8750_wifi_airlink_unregister_create() wait for any in-flight
//     callback to exit (callers must never invoke detach/unregister from inside a callback).
//   - All hardware MMIO / WMI / HTT / TCL operations execute exclusively on Sm8750Wifi's ladder
//     thread; control and TX functions enqueue bounded mailbox requests and wake the ladder.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SM8750_WIFI_AWDL_VERSION 1u
#define SM8750_WIFI_AWDL_MAX_ACTION 2048u
#define SM8750_WIFI_AWDL_MAX_TEMPLATE 2048u
#define SM8750_WIFI_AWDL_MAX_PAYLOAD 1500u
// The PSF period an AWDL master keeps, in TU (OWL, seemoo-lab/owl src/state.c PSF_INTERVAL_MASTER_TU): the afPeriod of our
// Synchronization Parameters TLV and the interval the sync template is sent at.
#define SM8750_WIFI_AWDL_PSF_INTERVAL_TU 110u

struct sm8750_wifi_awdl_config {
  uint32_t enabled;            // 0 = tear down AWDL VDEV deterministically, 1 = bring up / update
  uint32_t master_channel;     // Primary social/master channel (e.g. 6, 44, 149)
  uint32_t secondary_channel;  // Secondary channel (0 if unused)
  uint32_t sync_enabled;       // AWDL sync enabled (IOC 117)
  uint32_t presence_mode;      // AWDL presence mode (IOC 136)
  uint8_t self_mac[6];         // Randomized local AWDL MAC (setMacAddress / VIRTUAL_IF_CREATE)
  uint8_t bssid[6];            // AWDL BSSID (default 00:25:00:ff:94:73)
  uint8_t bw_mhz;              // 20, 40, or 80
  uint8_t chanseq_awdl_slots;  // Slots in IOC 128 chanSeq on AWDL operating channel (0 = unset)
  uint8_t chanseq_total_slots; // Total slots in IOC 128 chanSeq (1..32, 0 = unset)
  uint8_t chanseq_slot_aws;    // AWs per chanSeq slot: (step_count+1)*(duplicate_count+1) (0 = unset)
  uint32_t chanseq_op_mask;    // Bit i = 1 iff chanSeq slot i is on AWDL operating channel
};

struct sm8750_wifi_awdl_rx_action {
  uint32_t freq_mhz;
  int32_t rssi_dbm;
  uint32_t rate_kbps;
  uint32_t tsf_delta;
  uint64_t rx_tsf;
  uint64_t host_ts_us;
  uint8_t has_hw_tsf;
  uint8_t channel;
  uint8_t _pad[2];
};

struct sm8750_wifi_awdl_rx_data {
  uint8_t dst_mac[6];
  uint8_t src_mac[6];
  uint16_t awdl_seq;
  uint16_t ether_type;
  uint64_t ppdu_ts;
  uint8_t stripped_rfc1042;
  uint8_t decap_format;
  uint8_t _pad[6];
};

struct sm8750_wifi_awdl_stats {
  uint32_t vdev_up;
  uint32_t vdev_type;
  uint32_t freq_mhz;
  uint32_t peers_active;
  uint32_t hw_tsf_seen;
  uint32_t vdev_restarts;
  uint32_t teardowns;
  uint32_t last_start_status;
  uint32_t tx_action_ok;
  uint32_t tx_action_err;
  uint32_t tx_action_timeout;
  uint32_t last_tx_act_status;
  uint32_t rx_action;
  uint32_t tx_data_ok;
  uint32_t tx_data_drop;
  uint32_t tx_data_tqm_ok;
  uint32_t tx_data_tqm_err;
  uint32_t tx_data_fw_rel;
  uint32_t last_tx_data_reason;
  uint32_t rx_data;
  uint32_t rx_rfc1042_stripped;
  uint64_t last_rx_tsf;
  uint64_t last_ppdu_ts;
};

struct sm8750_wifi_awdl_ops {
  uint32_t version;
  void (*radio_state)(void *ctx, int ready, const uint8_t sta_mac[6]);
  void (*rx_action)(void *ctx, const struct sm8750_wifi_awdl_rx_action *meta, const uint8_t *frame, uint32_t length);
  void (*rx_data)(void *ctx, const struct sm8750_wifi_awdl_rx_data *meta, const uint8_t *payload, uint32_t length);
  void (*channel_changed)(void *ctx, uint32_t freq_mhz, uint8_t channel, uint8_t bw_mhz);
  void (*peer_state)(void *ctx, const uint8_t mac[6], int active);
};

// VIRTUAL_IF_CREATE (IOC 94) handoff between Sm8750Wifi80211 (en0) and Sm8750AirLinkController.
// parent is the BSD name of the interface that took the request.
typedef int (*sm8750_wifi_airlink_create_fn)(void *ctx, const char *parent, const uint8_t mac[6], uint32_t role);
int sm8750_wifi_airlink_register_create(sm8750_wifi_airlink_create_fn fn, void *ctx);
void sm8750_wifi_airlink_unregister_create(void *ctx);
int sm8750_wifi_airlink_available(void);
int sm8750_wifi_airlink_request_create(const char *parent, const uint8_t mac[6], uint32_t role);

struct sm8750_wifi_sta_state {
  uint8_t associated;  // 1 when en0 STA VDEV is up and associated
  uint8_t channel;     // 802.11 channel number (e.g. 36, 149, 6), 0 if unassociated
  uint8_t bw_mhz;      // 20, 40, 80, or 160
  uint8_t ht40_above;  // 1 when 40 MHz secondary channel is above primary
  uint8_t bssid[6];
  uint8_t _pad[2];
};

// AWDL radio bridge implemented by Sm8750Wifi and consumed by Sm8750AirLink.
int sm8750_wifi_awdl_attach(const struct sm8750_wifi_awdl_ops *ops, void *ctx);
void sm8750_wifi_awdl_detach(void *ctx);
int sm8750_wifi_awdl_configure(const struct sm8750_wifi_awdl_config *cfg);
int sm8750_wifi_awdl_set_sync_template(const uint8_t *frame, uint32_t length, uint32_t interval_ms);
int sm8750_wifi_awdl_set_mif_template(const uint8_t *frame, uint32_t length, uint32_t interval_ms);
int sm8750_wifi_awdl_add_peer(const uint8_t mac[6], uint32_t flags);
int sm8750_wifi_awdl_send_action(const uint8_t *frame, uint32_t length, uint32_t freq_mhz);
int sm8750_wifi_awdl_send_data(const uint8_t dst_mac[6], uint16_t ether_type, const uint8_t *payload, uint32_t length);
void sm8750_wifi_awdl_get_country(char cc[4]);
int sm8750_wifi_awdl_get_sta_state(struct sm8750_wifi_sta_state *out);

#ifdef __cplusplus
}
#endif
