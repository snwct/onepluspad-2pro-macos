// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano (Xiaomi Pad 8 Pro, SM8750) board glue of the A830 driver. Derived from UniXNU-Pagani_SM8750 package/PaganiGpuBoard.cpp
// (25b1109, BSD-2-Clause-Patent, the OnePlus 13T's board): it fills Adreno830Board from the generated device-tree constants
// (Sm8750GpuInputs.h, tooling/k27/gen-sm8750-gpu-inputs.py) and the embedded firmware, parses the boot arguments and runs
// adreno830_start(). Every hardware action belongs to the driver. Changes against the 13T board:
//  - the boot arguments are sm8750-gpu-* (and sm8750-screenoff, sm8750-diag): the getter maps the driver's pagani-* names, so the driver's
//    knob table stays as upstream ships it;
//  - the level of sm8750-gpu (Sm8750Gpu.cpp) decides the run: 1 stops after S0 whatever sm8750-gpu-stop says (S0 only reads: pins,
//    cmd-db, SMEM socinfo, the speed-bin fuse, the level and vote tables, the GMU image), 2 runs S1..S10 (sm8750-gpu-stop=N stops after
//    S_N) with the diagnostic overlay rows (sm8750-gpu-status=2) unless told otherwise;
//  - the SoC id: piano's boot DT names SoC 639 and the stock DT lists 618 and 639 (the 13T measured 618); the SMEM socinfo value is
//    read first (the same two SMEM ranges S0 reads) and taken when it is one of the DT's SoCs, so S0's identity check stays a check;
//  - started from the native kext's thread (Sm8750Gpu.cpp), not from Stage7Probe; pagani-gpu-async has no meaning here.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <mach/vm_param.h>   // max_mem: the pool's default
#include <string.h>
#include "Adreno830Board.h"
#include "Sm8750SocInfo.h"
#include "erhai/ErhaiGpuInputs.h"
#include "VendorFirmware.h"
#include "Sm8750Gpu.h"

namespace {
Adreno830Board board;
unsigned runLevel;

static_assert(SM8750_GPU_IRQ_SMMU_CB_COUNT == 4 && SM8750_GPU_DDR_KBPS_COUNT <= 255 && SM8750_GPU_CNOC_LEVELS_COUNT == 2 &&
                  SM8750_GPU_GMU_KHZ_COUNT == 2 && SM8750_GPU_GMU_VLVL_COUNT == 2 && SM8750_GPU_BIN_COUNT == Adreno830BinCount &&
                  SM8750_GPU_WINDOW_LLCC_COUNT == Adreno830LlccWindows,
              "generated table sizes match Adreno830Board");
static_assert(SM8750_GPU_BIN0_COUNT <= Adreno830LevelMax && SM8750_GPU_BIN1_COUNT <= Adreno830LevelMax &&
                  SM8750_GPU_BIN2_COUNT <= Adreno830LevelMax && SM8750_GPU_BIN3_COUNT <= Adreno830LevelMax &&
                  SM8750_GPU_BIN4_COUNT <= Adreno830LevelMax && SM8750_GPU_BIN5_COUNT <= Adreno830LevelMax &&
                  SM8750_GPU_COMMON_LEVEL_COUNT <= SM8750_GPU_BIN0_COUNT,
              "power-level bins fit the driver's tables");
const uint32_t ddrKbps[] = SM8750_GPU_DDR_KBPS;
const Adreno830Level bin0[] = SM8750_GPU_BIN0_LEVELS, bin1[] = SM8750_GPU_BIN1_LEVELS, bin2[] = SM8750_GPU_BIN2_LEVELS,
                     bin3[] = SM8750_GPU_BIN3_LEVELS, bin4[] = SM8750_GPU_BIN4_LEVELS, bin5[] = SM8750_GPU_BIN5_LEVELS;
const Adreno830Level *const binLevels[Adreno830BinCount] = {bin0, bin1, bin2, bin3, bin4, bin5};
const uint8_t binCounts[Adreno830BinCount] = {SM8750_GPU_BIN0_COUNT, SM8750_GPU_BIN1_COUNT, SM8750_GPU_BIN2_COUNT,
                                              SM8750_GPU_BIN3_COUNT, SM8750_GPU_BIN4_COUNT, SM8750_GPU_BIN5_COUNT};
const uint32_t socIds[] = SM8750_GPU_SOC_IDS;

void fillBoard(Adreno830Board *b)
{
  *b = {};
  b->magic = Adreno830BoardMagic;
  b->version = Adreno830BoardVersion;
  b->gpu = SM8750_GPU_WINDOW_GPU;
  b->rscc = SM8750_GPU_WINDOW_RSCC;
  b->cx_dbgc = SM8750_GPU_WINDOW_CX_DBGC;
  b->cx_misc = SM8750_GPU_WINDOW_CX_MISC;
  b->gmu = SM8750_GPU_WINDOW_GMU;
  b->gmu_ao = SM8750_GPU_WINDOW_GMU_AO;
  b->gpucc = SM8750_GPU_WINDOW_GPUCC;
  b->gcc = SM8750_GPU_WINDOW_GCC;
  b->smmu = SM8750_GPU_WINDOW_SMMU;
  b->cmd_db = SM8750_GPU_WINDOW_CMD_DB;
  b->smem = SM8750_GPU_WINDOW_SMEM;
  b->zap = SM8750_GPU_WINDOW_ZAP;
  b->qfprom = SM8750_GPU_WINDOW_QFPROM;
  b->rsc_drv2 = SM8750_GPU_WINDOW_RSC_DRV2;
  b->aoss_msgram = SM8750_GPU_WINDOW_AOSS_MSGRAM;
  b->ipcc = SM8750_GPU_WINDOW_IPCC;
  b->tsens_tm = SM8750_GPU_WINDOW_TSENS_TM;
  const Adreno830Window llcc[] = SM8750_GPU_WINDOW_LLCC;
  for (unsigned i = 0; i < Adreno830LlccWindows; ++i) b->llcc[i] = llcc[i];
  b->chip_id = SM8750_GPU_CHIP_ID;
  b->soc_id = SM8750_GPU_SOC_ID;   // replaced by the SMEM value when that is one of the DT's SoCs (startBoard)
  b->irq_gpu = SM8750_GPU_IRQ_GPU;
  b->irq_cx_host = SM8750_GPU_IRQ_CX_HOST;
  b->irq_hfi = SM8750_GPU_IRQ_HFI;
  b->irq_gmu = SM8750_GPU_IRQ_GMU;
  b->irq_smmu_global = SM8750_GPU_IRQ_SMMU_GLOBAL;
  const uint32_t banks[] = SM8750_GPU_IRQ_SMMU_CB;
  for (unsigned i = 0; i < 4; ++i) b->irq_smmu_cb[i] = banks[i];
  b->irq_scm_waitq = SM8750_GPU_IRQ_SCM_WAITQ;
  b->sid_gpu = SM8750_GPU_SID_GPU;
  b->sid_lpac = SM8750_GPU_SID_LPAC;
  b->sid_gmu = SM8750_GPU_SID_GMU;
  // Context policy of the driver's ARCHITECTURE 4.5.4 (as the 13T): GPU on CB0 through stream-match slot 0 (LPAC slot 3), GMU on CB2
  // through slot 1; the driver moves to the next free slot when a preferred one is taken.
  b->slot_gpu = 0;
  b->slot_lpac = 3;
  b->slot_gmu = 1;
  b->cb_gpu = 0;
  b->cb_gmu = 2;
  b->smmu_actlr = SM8750_GPU_SMMU_ACTLR_DT;
  b->pool_mib = sm8750_a830_pool_default(max_mem);   // the 13T's 512 MiB was 95 % used by the login screen alone (Sm8750Gpu.h)
  b->qfprom_speedbin_offset = SM8750_GPU_QFPROM_SPEEDBIN_OFFSET;
  b->speedbin_bits = SM8750_GPU_SPEEDBIN_BITS;
  const uint32_t speed[] = SM8750_GPU_BIN_SPEED, skuCount[] = SM8750_GPU_BIN_SKU_COUNT, sku[][Adreno830BinSkus] = SM8750_GPU_BIN_SKU,
                 initial[] = SM8750_GPU_BIN_INITIAL;
  for (unsigned i = 0; i < Adreno830BinCount; ++i) {
    b->levels[i] = binLevels[i];
    b->level_count[i] = binCounts[i];
    b->initial_level[i] = uint8_t(initial[i]);
    b->bin_speed[i] = speed[i];
    b->bin_sku_count[i] = skuCount[i];
    for (unsigned k = 0; k < Adreno830BinSkus; ++k) b->bin_sku[i][k] = sku[i][k];
  }
  b->common_level_count = SM8750_GPU_COMMON_LEVEL_COUNT;
  b->ddr_kbps = ddrKbps;
  b->ddr_levels = uint8_t(SM8750_GPU_DDR_KBPS_COUNT);
  const uint32_t cnoc[] = SM8750_GPU_CNOC_LEVELS, gmuKhz[] = SM8750_GPU_GMU_KHZ, gmuVlvl[] = SM8750_GPU_GMU_VLVL;
  for (unsigned i = 0; i < 2; ++i) {
    b->cnoc_levels[i] = cnoc[i];
    b->gmu_khz[i] = gmuKhz[i];
    b->gmu_vlvl[i] = gmuVlvl[i];
  }
  b->ubwc_mode = SM8750_GPU_UBWC_MODE;
  b->min_access_length = SM8750_GPU_MIN_ACCESS_LENGTH;
  b->highest_bank_bit = 16;   // Gen8 constant (the driver's ARCHITECTURE 3.2 D, 4.14.3), not a DT value
  b->gmu_fw = gpuFirmware[0];
  b->sqe_fw = gpuFirmware[1];
  b->aqe_fw = gpuFirmware[2];
  b->zap_fw = gpuFirmware[3];
}

// The driver's names (Adreno830KnobTable) are "pagani-gpu-*", "pagani-screenoff", "pagani-diag": piano's are the same with "sm8750-".
bool bootArgument(void *, const char *name, uint32_t *value)
{
  char piano[48];
  if (!strncmp(name, "pagani-", 7)) {
    snprintf(piano, sizeof piano, "sm8750-%s", name + 7);
    name = piano;
  }
  if (runLevel < 2 && !strcmp(name, "sm8750-gpu-stop")) {   // sm8750-gpu=1: S0 only, whatever was asked
    *value = 0;
    return true;
  }
  if (PE_parse_boot_argn(name, value, sizeof *value)) {
    // sm8750-gpu-trace=3 is the board's synchronous printing (Sm8750Gpu.cpp); the driver's trace counts runs as with 1.
    if (!strcmp(name, "sm8750-gpu-trace") && *value == 3) *value = 1;
    return true;
  }
  if (!strcmp(name, "sm8750-gpu-trace")) {
    *value = 0;
    return true;
  }
  if (!strcmp(name, "sm8750-gpu-speedbin") || !strcmp(name, "sm8750-gpu-acd") || !strcmp(name, "sm8750-gpu-irq") ||
      !strcmp(name, "sm8750-gpu-llcc")) {
    *value = 1;   // Fuse-selected OPPs, AOSS/GMU ACD handshake, interrupt-driven fences, early-boot GPU/GPUHTW LLCC.
    return true;
  }
  if (!strcmp(name, "sm8750-gpu-ifpc")) {
    *value = 1;   // GMU inter-frame power collapse (GX collapse across idle gaps).
    return true;
  }
  if (runLevel >= 2 && !strcmp(name, "sm8750-gpu-status")) {
    *value = 0;   // Faults and transitions have their own log; rows are opt-in diagnostics.
    return true;
  }
  return false;
}

// SMEM socinfo through a mapping of the board's SMEM window (the two ranges Sm8750SocInfoRead touches, as S0 does).
int socRead(void *context, uint32_t offset, uint32_t *value)
{
  const Adreno830Window smem = SM8750_GPU_WINDOW_SMEM;
  if ((offset & 3) || uint64_t(offset) + 4 > smem.bytes) return 1;
  *value = *reinterpret_cast<volatile const uint32_t *>(static_cast<volatile uint8_t *>(context) + offset);
  return 0;
}

uint32_t measuredSocId(uint32_t *found)
{
  *found = 0;
  const Adreno830Window smem = SM8750_GPU_WINDOW_SMEM;
  IODeviceMemory *memory = IODeviceMemory::withRange(smem.phys, smem.bytes);
  IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (memory) memory->release();
  if (!map) return SM8750_GPU_SOC_ID;
  Sm8750SocInfoIo io = {reinterpret_cast<void *>(map->getVirtualAddress()), socRead};
  Sm8750SocInfo info = {};
  const Sm8750SocInfoStatus status = Sm8750SocInfoRead(&io, &info);
  map->release();
  if (status != Sm8750SocInfoOk) return SM8750_GPU_SOC_ID;
  *found = info.id;
  for (uint32_t id : socIds)
    if (info.id == id) return id;
  return SM8750_GPU_SOC_ID;
}
}  // namespace

extern "C" IOReturn sm8750_a830_board_start(unsigned level)
{
  static bool started;
  if (__atomic_exchange_n(&started, true, __ATOMIC_ACQ_REL)) return kIOReturnBusy;
  runLevel = level;
  fillBoard(&board);
  uint32_t smemId = 0;
  board.soc_id = measuredSocId(&smemId);
  sm8750_a830_note("board: SMEM socinfo id %u, board soc_id %u (boot DT %u, DT SoCs " SM8750_GPU_SOC_IDS_TEXT ")", smemId, board.soc_id,
                  SM8750_GPU_SOC_ID);
  Adreno830ParseKnobs(&board, bootArgument, nullptr);
  sm8750_a830_note("board: BO pool %u MiB (%s; RAM %llu MiB)", board.pool_mib,
                  (board.flags & Adreno830BoardFlagPool) ? "sm8750-gpu-pool" : "a quarter of the RAM, 512..2048", (unsigned long long)(max_mem >> 20));
  sm8750_a830_note("board: knobs stop=%d status=%u trace=%u irq=%u dcvs=%u va=%u kopt=%#x actlr=%#x pool=%u MiB", int(board.knobs.stop),
                  board.knobs.status, board.knobs.trace, board.knobs.irq, board.knobs.dcvs, board.knobs.va, board.knobs.kopt,
                  board.knobs.actlr, board.pool_mib);
  sm8750_a830_note("board: adreno830_start (S0%s; the trace's lines follow as \"t ...\", printed by the logger thread)",
                  level < 2 ? " only" : board.knobs.stop == Adreno830StopNever ? "..S10" : "..S<sm8750-gpu-stop>");
  const IOReturn result = adreno830_start(&board);
  sm8750_a830_note("board: adreno830_start returned %#x", result);
  return result;
}

extern "C" const Adreno830Board *sm8750_a830_board(void) { return &board; }
