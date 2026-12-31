// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/common/include/Sm8750CdspContract.h"

static const char *attr_name(uint32_t id)
{
    switch (id) {
    case 1: return "UNSIGNED_PD_SUPPORT";
    case 2: return "HVX_SUPPORT_64B";
    case 3: return "HVX_SUPPORT_128B";
    case 4: return "VTCM_PAGE";
    case 5: return "VTCM_COUNT";
    case 6: return "ARCH_VER";
    case 7: return "HMX_SUPPORT_DEPTH";
    case 8: return "HMX_SUPPORT_SPATIAL";
    case 9: return "ASYNC_FASTRPC_SUPPORT";
    case 10: return "STATUS_NOTIFICATION_SUPPORT";
    case 128: return "EXT_CAP_DOMAIN";
    default: return NULL;
    }
}

static void print_status(const Sm8750CdspStatus *s)
{
    printf("cdsp running=%u suspended=%u faulted=%u stage=%d error=%d gen=%u starts=%u stops=%u clients=%u "
           "slave=%#x glink=%u version=%u ready_ms=%u firmware_kib=%u smmu_bank=%u iova=%#x+%#x "
           "sessions=%u dma_bufs=%u pending_descriptors=%u inflight=%u orphaned=%u late_resp=%u fatal=%u span=%#llx text=%s\n",
           s->running, s->suspended, s->faulted, s->stage, s->error, s->generation, s->start_count,
           s->stop_count, s->active_clients, s->slave_bits, s->glink_up, s->glink_version, s->ready_ms,
           s->cdsp_kib, s->smmu_bank, s->iova_base, s->iova_bytes, s->active_sessions, s->dma_buffers, s->pending_descriptors,
           s->inflight_invokes, s->orphaned_invokes, s->late_responses, s->fatal_count,
           (unsigned long long)s->cdsp_span, s->text[0] ? s->text : "-");
}

static int open_npu(uint32_t client_type, io_connect_t *conn_out)
{
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Sm8750Npu"));
    if (!service) { fprintf(stderr, "erhai-npu: no Sm8750Npu service\n"); return 2; }
    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), client_type, &conn);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "erhai-npu: IOServiceOpen(type=%u) failed: %#x\n", client_type, kr); return 1; }
    *conn_out = conn;
    return 0;
}

static int fetch_status(io_connect_t conn, Sm8750CdspStatus *status)
{
    memset(status, 0, sizeof *status);
    size_t size = sizeof *status;
    kern_return_t kr = IOConnectCallStructMethod(conn, SM8750_NPU_SEL_STATUS, NULL, 0, status, &size);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "erhai-npu: status failed: %#x\n", kr);
        return 1;
    }
    return 0;
}

static int run_info(io_connect_t conn, int verbose)
{
    Sm8750CdspDspInfo info;
    memset(&info, 0, sizeof info);
    size_t sz = sizeof info;
    kern_return_t kr = IOConnectCallStructMethod(conn, SM8750_NPU_SEL_GET_DSP_INFO, NULL, 0, &info, &sz);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "erhai-npu: GET_DSP_INFO failed: %#x\n", kr);
        return 1;
    }
    printf("dsp_info retval=%d count=%u arch=%#x (v%x) unsigned_pd=%u hvx128=%u vtcm_bytes=%u (%u MiB) vtcm_count=%u async=%u status_notif=%u\n",
           info.remote_retval, info.count, info.attrs[6], info.attrs[6] & 0xffu,
           info.attrs[1], info.attrs[3], info.attrs[4], info.attrs[4] >> 20,
           info.attrs[5], info.attrs[9], info.attrs[10]);
    if (verbose && info.remote_retval == 0) {
        for (uint32_t i = 1; i < info.count && i < SM8750_CDSP_MAX_DSP_ATTRS; ++i) {
            const char *name = attr_name(i);
            if (name || info.attrs[i])
                printf("  attr[%3u] %-28s = %u (%#x)\n", i, name ? name : "", info.attrs[i], info.attrs[i]);
        }
    }
    return info.remote_retval == 0 ? 0 : 1;
}

static int run_dma_invoke_test(io_connect_t conn, int quiet)
{
    Sm8750CdspSessionInitResp init_resp = {0};
    size_t sz = sizeof init_resp;
    kern_return_t kr = IOConnectCallStructMethod(conn, SM8750_NPU_SEL_SESSION_INIT, NULL, 0, &init_resp, &sz);
    if (kr != KERN_SUCCESS || init_resp.remote_retval != 0) {
        fprintf(stderr, "erhai-npu: dma_invoke session_init failed kr=%#x retval=%d\n", kr, init_resp.remote_retval);
        return 1;
    }

    Sm8750CdspDmaAllocReq areq = {65536u};
    Sm8750CdspDmaAllocResp aresp;
    memset(&aresp, 0, sizeof aresp);
    sz = sizeof aresp;
    kr = IOConnectCallStructMethod(conn, SM8750_NPU_SEL_DMA_ALLOC, &areq, sizeof areq, &aresp, &sz);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "erhai-npu: DMA_ALLOC failed: %#x\n", kr);
        IOConnectCallStructMethod(conn, SM8750_NPU_SEL_SESSION_RELEASE, NULL, 0, NULL, NULL);
        return 1;
    }

    if (!aresp.user_va || aresp.size < areq.bytes) return 1;
    volatile uint32_t *words = (volatile uint32_t *)(uintptr_t)aresp.user_va;
    for (uint32_t i = 0; i < 256u; ++i) words[1024u + i] = 0xdeadbeefu;

    Sm8750CdspInvokeReq req = {aresp.buf_id};
    Sm8750CdspInvokeResp resp = {0};
    sz = sizeof resp;
    kr = IOConnectCallStructMethod(conn, SM8750_NPU_SEL_INVOKE, &req, sizeof req, &resp, &sz);
    const uint32_t arch = words[1024u + 5u], vtcm = words[1024u + 3u];
    int rc = kr != KERN_SUCCESS || resp.remote_retval || !arch || arch == 0xdeadbeefu || !vtcm || vtcm == 0xdeadbeefu;
    if (!quiet || rc)
        printf("dma_invoke kr=%#x retval=%d dma_arch=%#x dma_vtcm=%u dma_hvx128=%u dma_unsigned_pd=%u\n",
               kr, resp.remote_retval, arch, vtcm, words[1024u + 2u], words[1024u]);
    Sm8750CdspDmaFreeReq freq = {aresp.buf_id};
    kern_return_t fkr = IOConnectCallStructMethod(conn, SM8750_NPU_SEL_DMA_FREE, &freq, sizeof freq, NULL, NULL);
    int32_t rel_ret = 0;
    size_t rel_sz = sizeof rel_ret;
    kern_return_t rkr = IOConnectCallStructMethod(conn, SM8750_NPU_SEL_SESSION_RELEASE, NULL, 0, &rel_ret, &rel_sz);
    if (fkr != KERN_SUCCESS || rkr != KERN_SUCCESS || rel_ret != 0) {
        fprintf(stderr, "erhai-npu: cleanup failed free_kr=%#x rel_kr=%#x rel_ret=%d\n", fkr, rkr, rel_ret);
        rc = 1;
    }
    return rc;
}

static int run_stress(io_connect_t conn, unsigned iters)
{
    for (unsigned i = 0; i < iters; ++i) {
        if (run_dma_invoke_test(conn, 1) != 0) {
            fprintf(stderr, "erhai-npu: stress failed at iter %u/%u\n", i + 1u, iters);
            return 1;
        }
    }
    Sm8750CdspStatus st;
    if (fetch_status(conn, &st)) return 1;
    const int pass = !st.dma_buffers && !st.pending_descriptors && !st.inflight_invokes && !st.orphaned_invokes && !st.fatal_count;
    printf("stress iters=%u pass=%d sessions=%u dma_bufs=%u inflight=%u orphaned=%u fatal=%u\n",
           iters, pass, st.active_sessions, st.dma_buffers, st.inflight_invokes, st.orphaned_invokes, st.fatal_count);
    return pass ? 0 : 1;
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "status";
    if (strcmp(cmd, "status") && strcmp(cmd, "probe") && strcmp(cmd, "info") &&
        strcmp(cmd, "stress") && strcmp(cmd, "recover")) {
        fprintf(stderr, "usage: %s [status|probe|info|stress [N]|recover 1]\n", argv[0]);
        return 2;
    }

    unsigned long iters = 16;
    if (!strcmp(cmd, "stress") && argc > 2) {
        char *end = NULL;
        iters = strtoul(argv[2], &end, 10);
        if (argc != 3 || !iters || iters > 1000 || *end) return 2;
    } else if (argc > 2 && strcmp(cmd, "recover")) return 2;

    if (!strcmp(cmd, "status")) {
        io_connect_t conn = MACH_PORT_NULL;
        int rc = open_npu(SM8750_NPU_CLIENT_READONLY, &conn);
        if (rc) return rc;
        Sm8750CdspStatus status;
        rc = fetch_status(conn, &status);
        if (!rc) print_status(&status);
        IOServiceClose(conn);
        return rc;
    }

    if (!strcmp(cmd, "recover")) {
        if (argc != 3 || strcmp(argv[2], "1")) return 2;
        io_connect_t conn = MACH_PORT_NULL;
        int rc = open_npu(SM8750_NPU_CLIENT_ACTIVE, &conn);
        if (rc) return rc;
        Sm8750CdspStatus status;
        memset(&status, 0, sizeof status);
        size_t sz = sizeof status;
        kern_return_t kr = IOConnectCallStructMethod(conn, SM8750_NPU_SEL_RECOVER, NULL, 0, &status, &sz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "erhai-npu: recover failed: %#x\n", kr);
            IOServiceClose(conn);
            return 1;
        }
        printf("recover ok\n");
        print_status(&status);
        int probe_rc = run_dma_invoke_test(conn, 0);
        IOServiceClose(conn);
        return probe_rc;
    }

    io_connect_t conn = MACH_PORT_NULL;
    int rc = open_npu(SM8750_NPU_CLIENT_ACTIVE, &conn);
    if (rc) return rc;

    Sm8750CdspStatus status;
    if (fetch_status(conn, &status)) {
        IOServiceClose(conn);
        return 1;
    }
    print_status(&status);

    if (!strcmp(cmd, "probe")) {
        int32_t remote = 0;
        size_t size = sizeof remote;
        kern_return_t kr = IOConnectCallStructMethod(conn, SM8750_NPU_SEL_PROBE, NULL, 0, &remote, &size);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "erhai-npu: FastRPC attach failed: %#x\n", kr);
            rc = 1;
        } else {
            printf("fastrpc attach retval=%d\n", remote);
            if (remote != 0) rc = 1;
        }
        if (run_info(conn, 0) != 0) rc = 1;
        if (run_dma_invoke_test(conn, 0) != 0) rc = 1;
    } else if (!strcmp(cmd, "info")) {
        rc = run_info(conn, 1);
    } else if (!strcmp(cmd, "stress")) {
        rc = run_stress(conn, (unsigned)iters);
    }

    IOServiceClose(conn);
    return rc;
}
