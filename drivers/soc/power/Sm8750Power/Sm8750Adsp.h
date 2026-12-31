/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* piano's audio DSP (ADSP, LPASS), which runs the charger firmware (Sm8750Adsp.cpp): Sm8750Power's own side. What other kexts may use
 * (the GLINK channels, the QRTR client ports, the health call) is package/include/Sm8750AdspContract.h, included here. */
#ifndef SM8750_ADSP_H
#define SM8750_ADSP_H
#include <stddef.h>
#include <stdint.h>
#include "Sm8750AdspContract.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Sm8750Power's own sends on a channel it shares with clients (the router's): refused while fewer than keep_free queue slots would stay
 * free (the clients' share; Sm8750Power's own packets use keep_free 0). */
int sm8750_adsp_send_keep(Sm8750AdspChannel *channel, const void *data, uint32_t length, uint32_t keep_free);
/* True on Sm8750Power's DSP thread (where every callback runs). */
int sm8750_adsp_on_thread(void);
/* A callback into a client took this long (Sm8750Qrtr.c's dispatch reports its own): counted, the first few logged. */
void sm8750_adsp_slow_callback(const char *who, uint32_t ms);
/* Wakes the DSP thread (a client's open wants its server events). */
void sm8750_adsp_wake(void);
/* Milliseconds since boot (mach_absolute_time). */
uint64_t sm8750_adsp_now_ms(void);
/* True once IPCC SPI 229 is attached and ready to dispatch remoteproc doorbells. */
int sm8750_adsp_ipcc_ready(void);

/* In a thread of its own, loads the DSP's images from modem_a and starts it (PAS), then GLINK and the IPC router's service locator.
 * Returns at once; sm8750_adsp_health has the stage. */
void sm8750_adsp_start(void);

const char *sm8750_adsp_stage_name(int stage);

/* The bring-up steps, in order. Each image has five: metadata, init_image, mem_setup (only a relocatable image), segments,
 * auth_and_reset. */
enum Sm8750AdspStage {
    Sm8750AdspMapped = 1, Sm8750AdspSurveyed = 2, Sm8750AdspFirmware = 3, Sm8750AdspSmp2p = 4, Sm8750AdspDoorbells = 5,
    Sm8750AdspLoadState = 6, Sm8750AdspRails = 7,
    Sm8750AdspDtbMeta = 8, Sm8750AdspDtbInit = 9, Sm8750AdspDtbSetup = 10, Sm8750AdspDtbLoad = 11, Sm8750AdspDtbAuth = 12,
    Sm8750AdspMeta = 13, Sm8750AdspInit = 14, Sm8750AdspSetup = 15, Sm8750AdspLoad = 16, Sm8750AdspAuth = 17,
    Sm8750AdspReady = 18, Sm8750AdspGlink = 19, Sm8750AdspChannelUp = 20,
};

/* The IPC router's link and service locator (Sm8750Qrtr.c): registered before the DSP starts. The charger domain's state
 * (sm8750_qrtr_charger_pd, in the contract) comes from the DSP's service registry (Servreg.h). */
void sm8750_qrtr_start(void);
/* On the DSP thread at every pass: delivers the server changes an open asked for. */
void sm8750_qrtr_poll(void);
/* The router's link has the DSP's hello. */
int sm8750_qrtr_link_up(void);

/* The images of the device's own firmware partition, by name (Sm8750AdspFirmware.c). */
int sm8750_fw_open(const char *name, void **image, uint64_t *size);
int sm8750_fw_read(void *image, uint64_t offset, void *to, size_t length);
void sm8750_fw_close(void *image);

#ifdef __cplusplus
}
#endif
#endif
