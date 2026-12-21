// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/common/include/Sm8750CdspContract.h"

static uint32_t make_scalars(uint32_t method, uint32_t in_bufs, uint32_t out_bufs)
{
    return ((method & 0x1fu) << 24) | ((in_bufs & 0xffu) << 16) | ((out_bufs & 0xffu) << 8);
}

/* Qualcomm remote_dsp_attributes indices (0-indexed; index 0 is host-filled DOMAIN_SUPPORT). */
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
    printf("cdsp stage=%d error=%d slave=%#x glink=%u version=%u ready_ms=%u firmware_kib=%u "
           "smmu_bank=%u iova=%#x+%#x sessions=%u dma_bufs=%u span=%#llx text=%s\n",
           s->stage, s->error, s->slave_bits, s->glink_up, s->glink_version, s->ready_ms,
           s->cdsp_kib, s->smmu_bank, s->iova_base, s->iova_bytes, s->active_sessions,
           s->dma_buffers, (unsigned long long)s->cdsp_span, s->text[0] ? s->text : "-");
}

static int run_info(io_connect_t conn, int verbose)
{
    Sm8750CdspDspInfo info;
    memset(&info, 0, sizeof info);
    size_t sz = sizeof info;
    kern_return_t kr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_GET_DSP_INFO, NULL, 0, &info, &sz);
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

/* End-to-end zero-copy userland <-> APPS SMMU stage-1 <-> Hexagon CDSP DMA round-trip:
 * allocates a 64 KiB DMA buffer, maps it into userspace via IOConnectMapMemory64,
 * writes the GET_DSP_INFO input length into page 0, invokes handle 2 (DSP utilities)
 * with both in and out buffers backed directly by the DMA buffer, verifies the DSP wrote
 * ARCH_VER and VTCM_PAGE into page 1, unmaps, frees, and releases the session. */
static int run_dma_invoke_test(io_connect_t conn, int quiet)
{
    Sm8750CdspSessionInitReq init_req;
    Sm8750CdspSessionInitResp init_resp;
    memset(&init_req, 0, sizeof init_req);
    memset(&init_resp, 0, sizeof init_resp);
    init_req.mode = SM8750_CDSP_SESSION_ROOT_PD;
    size_t sz = sizeof init_resp;
    kern_return_t kr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_SESSION_INIT, &init_req, sizeof init_req, &init_resp, &sz);
    if (kr != KERN_SUCCESS || init_resp.remote_retval != 0) {
        fprintf(stderr, "erhai-npu: dma_invoke session_init failed kr=%#x retval=%d\n", kr, init_resp.remote_retval);
        return 1;
    }

    Sm8750CdspDmaAllocReq areq = {65536u, 0u};
    Sm8750CdspDmaAllocResp aresp;
    memset(&aresp, 0, sizeof aresp);
    sz = sizeof aresp;
    kr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_DMA_ALLOC, &areq, sizeof areq, &aresp, &sz);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "erhai-npu: DMA_ALLOC failed: %#x\n", kr);
        IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_SESSION_RELEASE, NULL, 0, NULL, NULL);
        return 1;
    }

    mach_vm_address_t addr = 0;
    mach_vm_size_t map_sz = 0;
    kr = IOConnectMapMemory64(conn, aresp.buf_id, mach_task_self(), &addr, &map_sz, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "erhai-npu: IOConnectMapMemory64 failed: %#x\n", kr);
        Sm8750CdspDmaFreeReq freq = {aresp.buf_id};
        IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_DMA_FREE, &freq, sizeof freq, NULL, NULL);
        IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_SESSION_RELEASE, NULL, 0, NULL, NULL);
        return 1;
    }

    volatile uint32_t *words = (volatile uint32_t *)(uintptr_t)addr;
    words[0] = SM8750_CDSP_MAX_DSP_ATTRS - 1u; /* page 0: cap_len = 255 */
    for (uint32_t i = 0; i < 256u; ++i) words[1024u + i] = 0xdeadbeefu; /* page 1: out buffer sentinel */

    Sm8750CdspInvokeReq *req = calloc(1, sizeof *req);
    Sm8750CdspInvokeResp *resp = calloc(1, sizeof *resp);
    int rc = 1;
    if (req && resp) {
        req->handle = 2u; /* FASTRPC_DSP_UTILITIES_HANDLE */
        req->sc = make_scalars(0u, 1u, 1u);
        req->arg_count = 2u;
        req->args[0].kind = SM8750_CDSP_ARG_DMA_BUF;
        req->args[0].buf_id = aresp.buf_id;
        req->args[0].offset = 0u;
        req->args[0].length = 4u;
        req->args[1].kind = SM8750_CDSP_ARG_DMA_BUF;
        req->args[1].buf_id = aresp.buf_id;
        req->args[1].offset = 4096u;
        req->args[1].length = (SM8750_CDSP_MAX_DSP_ATTRS - 1u) * 4u;
        sz = sizeof *resp;
        kr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_INVOKE, req, sizeof *req, resp, &sz);
        /* out[0] corresponds to attrs[1..255], so attrs[6] (ARCH_VER) is at words[1024 + 5],
         * attrs[4] (VTCM_PAGE) is at words[1024 + 3], attrs[3] (HVX_128B) is at words[1024 + 2]. */
        const uint32_t unsigned_pd = words[1024u + 0u];
        const uint32_t hvx128 = words[1024u + 2u];
        const uint32_t vtcm = words[1024u + 3u];
        const uint32_t arch = words[1024u + 5u];
        const int ok = (kr == KERN_SUCCESS && resp->remote_retval == 0 && arch != 0 && arch != 0xdeadbeefu && vtcm != 0);
        if (!quiet || !ok) {
            printf("dma_invoke buf_id=%u iova=%#llx bus=%#llx mapped=%llu kr=%#x retval=%d "
                   "dma_arch=%#x dma_vtcm=%u dma_hvx128=%u dma_unsigned_pd=%u\n",
                   aresp.buf_id, (unsigned long long)aresp.iova, (unsigned long long)aresp.bus_addr,
                   (unsigned long long)map_sz, kr, resp->remote_retval, arch, vtcm, hvx128, unsigned_pd);
        }
        rc = ok ? 0 : 1;
    }
    free(req);
    free(resp);

    IOConnectUnmapMemory64(conn, aresp.buf_id, mach_task_self(), addr);
    Sm8750CdspDmaFreeReq freq = {aresp.buf_id};
    kern_return_t fkr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_DMA_FREE, &freq, sizeof freq, NULL, NULL);
    int32_t rel_ret = 0;
    size_t rel_sz = sizeof rel_ret;
    kern_return_t rkr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_SESSION_RELEASE, NULL, 0, &rel_ret, &rel_sz);
    if (fkr != KERN_SUCCESS || rkr != KERN_SUCCESS || rel_ret != 0) {
        fprintf(stderr, "erhai-npu: cleanup failed free_kr=%#x rel_kr=%#x rel_ret=%d\n", fkr, rkr, rel_ret);
        rc = 1;
    }
    return rc;
}

static int run_remotectl(io_connect_t conn, const char *svc_name)
{
    Sm8750CdspSessionInitReq init_req;
    Sm8750CdspSessionInitResp init_resp;
    memset(&init_req, 0, sizeof init_req);
    memset(&init_resp, 0, sizeof init_resp);
    init_req.mode = SM8750_CDSP_SESSION_ROOT_PD;
    size_t sz = sizeof init_resp;
    kern_return_t kr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_SESSION_INIT, &init_req, sizeof init_req, &init_resp, &sz);
    if (kr != KERN_SUCCESS || init_resp.remote_retval != 0) {
        fprintf(stderr, "erhai-npu: session_init failed kr=%#x retval=%d\n", kr, init_resp.remote_retval);
        return 1;
    }

    Sm8750CdspInvokeReq *req = calloc(1, sizeof *req);
    Sm8750CdspInvokeResp *resp = calloc(1, sizeof *resp);
    if (!req || !resp) { free(req); free(resp); return 1; }

    /* remotectl_open(handle=0, method=0, in=2, out=2):
     * in[0] = { uint32_t name_len, uint32_t dlerr_len }, in[1] = name;
     * out[0] = { uint32_t handle, int32_t dlerr }, out[1] = dlerr_str[128]. */
    const uint32_t name_len = (uint32_t)strlen(svc_name) + 1u;
    const uint32_t dlerr_len = 128u;
    uint32_t prim_in[2] = {name_len, dlerr_len};
    req->handle = 0u;
    req->sc = make_scalars(0u, 2u, 2u);
    req->arg_count = 4u;
    req->args[0].kind = SM8750_CDSP_ARG_INLINE;
    req->args[0].offset = 0u;
    req->args[0].length = sizeof prim_in;
    memcpy(req->data, prim_in, sizeof prim_in);
    req->args[1].kind = SM8750_CDSP_ARG_INLINE;
    req->args[1].offset = 16u;
    req->args[1].length = name_len;
    memcpy(req->data + 16u, svc_name, name_len);
    req->inline_bytes = 16u + name_len;
    req->args[2].kind = SM8750_CDSP_ARG_INLINE;
    req->args[2].length = 8u;
    req->args[3].kind = SM8750_CDSP_ARG_INLINE;
    req->args[3].length = dlerr_len;

    sz = sizeof *resp;
    kr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_INVOKE, req, sizeof *req, resp, &sz);
    uint32_t opened_handle = 0;
    int32_t dlerr = 0;
    char err_txt[129] = "";
    if (kr == KERN_SUCCESS && resp->out_lengths[2] >= 8u) {
        memcpy(&opened_handle, resp->data + resp->out_offsets[2], 4u);
        memcpy(&dlerr, resp->data + resp->out_offsets[2] + 4u, 4u);
        if (resp->out_lengths[3]) {
            uint32_t n = resp->out_lengths[3] < 128u ? resp->out_lengths[3] : 128u;
            memcpy(err_txt, resp->data + resp->out_offsets[3], n);
            err_txt[n] = '\0';
        }
    }
    int open_ret = resp->remote_retval;
    printf("remotectl open(\"%s\") kr=%#x retval=%d handle=%#x dlerr=%d err=\"%s\"\n",
           svc_name, kr, open_ret, opened_handle, dlerr, err_txt);

    int close_ret = 0;
    if (kr == KERN_SUCCESS && open_ret == 0 && opened_handle) {
        /* remotectl_close(handle=0, method=1, in=1, out=2):
         * in[0] = { uint32_t handle, uint32_t dlerr_len };
         * out[0] = { int32_t dlerr }, out[1] = dlerr_str[64]. */
        uint32_t close_in[2] = {opened_handle, 64u};
        memset(req, 0, sizeof *req);
        memset(resp, 0, sizeof *resp);
        req->handle = 0u;
        req->sc = make_scalars(1u, 1u, 2u);
        req->arg_count = 3u;
        req->args[0].kind = SM8750_CDSP_ARG_INLINE;
        req->args[0].offset = 0u;
        req->args[0].length = sizeof close_in;
        memcpy(req->data, close_in, sizeof close_in);
        req->inline_bytes = sizeof close_in;
        req->args[1].kind = SM8750_CDSP_ARG_INLINE;
        req->args[1].length = 4u;
        req->args[2].kind = SM8750_CDSP_ARG_INLINE;
        req->args[2].length = 64u;
        sz = sizeof *resp;
        kern_return_t ckr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_INVOKE, req, sizeof *req, resp, &sz);
        close_ret = resp->remote_retval;
        printf("remotectl close(%#x) kr=%#x retval=%d\n", opened_handle, ckr, close_ret);
    }
    int32_t rel_ret = 0;
    size_t rel_sz = sizeof rel_ret;
    IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_SESSION_RELEASE, NULL, 0, &rel_ret, &rel_sz);
    free(req);
    free(resp);
    return (kr == KERN_SUCCESS && open_ret == 0 && close_ret == 0 && rel_ret == 0) ? 0 : 1;
}

static int run_create_pd(io_connect_t conn, const char *elf_path, const char *proc_name)
{
    FILE *f = fopen(elf_path, "rb");
    if (!f) { perror(elf_path); return 1; }
    fseek(f, 0, SEEK_END);
    long flen = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (flen <= 0 || flen > (2 * 1024 * 1024)) {
        fprintf(stderr, "erhai-npu: shell ELF size %ld out of range\n", flen);
        fclose(f);
        return 1;
    }
    Sm8750CdspDmaAllocReq areq = {(uint32_t)flen, 0u};
    Sm8750CdspDmaAllocResp aresp;
    memset(&aresp, 0, sizeof aresp);
    size_t sz = sizeof aresp;
    kern_return_t kr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_DMA_ALLOC, &areq, sizeof areq, &aresp, &sz);
    if (kr != KERN_SUCCESS) { fclose(f); fprintf(stderr, "erhai-npu: DMA_ALLOC failed: %#x\n", kr); return 1; }

    mach_vm_address_t addr = 0;
    mach_vm_size_t map_sz = 0;
    kr = IOConnectMapMemory64(conn, aresp.buf_id, mach_task_self(), &addr, &map_sz, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) { fclose(f); fprintf(stderr, "erhai-npu: map failed: %#x\n", kr); return 1; }
    size_t nread = fread((void *)(uintptr_t)addr, 1, (size_t)flen, f);
    fclose(f);
    IOConnectUnmapMemory64(conn, aresp.buf_id, mach_task_self(), addr);
    if (nread != (size_t)flen) { fprintf(stderr, "erhai-npu: short read\n"); return 1; }

    Sm8750CdspSessionInitReq init_req;
    Sm8750CdspSessionInitResp init_resp;
    memset(&init_req, 0, sizeof init_req);
    memset(&init_resp, 0, sizeof init_resp);
    init_req.mode = SM8750_CDSP_SESSION_USER_PD;
    init_req.file_buf_id = aresp.buf_id;
    init_req.file_len = (uint32_t)flen;
    init_req.attrs = 1u << 3; /* FASTRPC_MODE_UNSIGNED_MODULE */
    snprintf(init_req.name, sizeof init_req.name, "%s", proc_name ? proc_name : "erhai-npu");
    sz = sizeof init_resp;
    kr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_SESSION_INIT, &init_req, sizeof init_req, &init_resp, &sz);
    printf("create_pd(%s, %ld B, unsigned) kr=%#x retval=%d client_id=%u\n",
           elf_path, flen, kr, init_resp.remote_retval, init_resp.client_id);
    int32_t rel_ret = 0;
    size_t rel_sz = sizeof rel_ret;
    IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_SESSION_RELEASE, NULL, 0, &rel_ret, &rel_sz);
    return (kr == KERN_SUCCESS && init_resp.remote_retval == 0) ? 0 : 1;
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
    memset(&st, 0, sizeof st);
    size_t sz = sizeof st;
    kern_return_t kr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_STATUS, NULL, 0, &st, &sz);
    printf("stress iters=%u pass=1 sessions=%u dma_bufs=%u fatal=%u status_kr=%#x\n",
           iters, st.active_sessions, st.dma_buffers, st.fatal_count, kr);
    return (kr == KERN_SUCCESS && st.dma_buffers == 0 && st.fatal_count == 0) ? 0 : 1;
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "status";
    if (strcmp(cmd, "status") && strcmp(cmd, "probe") && strcmp(cmd, "info") &&
        strcmp(cmd, "remotectl") && strcmp(cmd, "create-pd") && strcmp(cmd, "stress")) {
        fprintf(stderr, "usage: %s [status|probe|info|remotectl <name>|stress [N]|create-pd <shell.elf> [name]]\n", argv[0]);
        return 2;
    }
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ErhaiNpu"));
    if (!service) { fprintf(stderr, "erhai-npu: no ErhaiNpu service\n"); return 2; }
    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &conn);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "erhai-npu: IOServiceOpen failed: %#x\n", kr); return 1; }

    Sm8750CdspStatus status;
    memset(&status, 0, sizeof status);
    size_t size = sizeof status;
    kr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_STATUS, NULL, 0, &status, &size);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "erhai-npu: status failed: %#x\n", kr);
        IOServiceClose(conn);
        return 1;
    }
    print_status(&status);

    int rc = 0;
    if (!strcmp(cmd, "probe")) {
        int32_t remote = 0;
        size = sizeof remote;
        kr = IOConnectCallStructMethod(conn, ERHAI_NPU_SEL_PROBE, NULL, 0, &remote, &size);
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
    } else if (!strcmp(cmd, "remotectl")) {
        rc = run_remotectl(conn, argc > 2 ? argv[2] : "adsp_default_listener");
    } else if (!strcmp(cmd, "stress")) {
        unsigned n = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 16u;
        if (!n || n > 1000u) n = 16u;
        rc = run_stress(conn, n);
    } else if (!strcmp(cmd, "create-pd")) {
        if (argc < 3) {
            fprintf(stderr, "usage: %s create-pd <shell.elf> [name]\n", argv[0]);
            rc = 2;
        } else {
            rc = run_create_pd(conn, argv[2], argc > 3 ? argv[3] : NULL);
        }
    }

    IOServiceClose(conn);
    return rc;
}
