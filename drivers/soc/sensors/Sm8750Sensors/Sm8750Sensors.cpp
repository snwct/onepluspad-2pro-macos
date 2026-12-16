// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Sm8750Sensors: the ADSP sensor hub of piano (SSC in msm/adsp/sensor_pd) for macOS 27, native at EL1, as a client of Sm8750Power's
// running DSP through package/include/Sm8750AdspContract.h (charging.md §9). Design, facts, ladder: docs/drivers/sensors.md. Never
// starts, stops or restarts the DSP, never votes a rail; requests follow DSP readiness (SensorsGuard.h, sensors.md §7).
//   sm8750-sensors=1  survey, read only: Sm8750Power's health (the DSP, the charger domain, the link) through the guard; the FastRPC
//                    channel registered (Sm8750Power answers the DSP's open, the state Linux keeps from boot; nothing is sent on it);
//                    a QRTR port following service 400 (no traffic); the sensor pack read from the ESP and checked; the apps SMMU's
//                    entries of the sensors PD's streams planned (loads only); the arena address checked, not mapped.
//   sm8750-sensors=2  + the FastRPC reverse file service (SensorsRpc.c): the arena mapped, the streams through a bypass bank, attach to
//                    the sensors PD, the listener, every DSP file call answered from the pack in memory, writes declined; the guard's
//                    tokens before the attach, its strikes after, its decline mode once off; between the attach and the listening a
//                    deadline and, at any stop, the session released first (sensors.md §7 rule 7: the PD is never left waiting).
//   sm8750-sensors=3  + the SNS client (SensorsClient.c): SUID lookups and attributes, the sensor list published; no stream.
//   sm8750-sensors=4  + the streams (SensorsStream.c, sensors.md §5c): the ambient light on change and the accelerometer at 10 Hz,
//                    each on a QRTR port (a QMI client) of its own, only while a consumer needs it (the light: native
//                    IOHIDEventService clients, the display on, the lid open; the accelerometer: sm8750-rotated, the display on, the
//                    cover detached); sm8750-sensors-lux, -edge, -seq published; joins the power tree: a system sleep
//                    disables both first (a port closed if the hub does not answer in time); an explicit disable ends them.
// Other arguments: sm8750-sensors-delay=S, -settle=S (0; optional diagnostic delay), -rpc-pa=ADDR (the arena; default the sensors' slice of the CDSP carveout,
// Sm8750DspMemory.h; 0: no file service), -bank=N (3),
// -smmu=0 (leave the SMMU alone), -nopack=1 (level 2 without a pack: every open fails, the paths are logged), -channel=0 (level 1
// does not register the channel), -log=0..2 (1), -rpc-frame=N (1: the file service's framing, SensorsRpc.h's SSR_FRAME_* bits: 1 Linux's
// metadata page with every invoke, 2 Linux's ctx numbering, 4 a thread id of its own; 0 PaganiSensors' framing, the 2026-11-14 control),
// -rpc-ladder=0 (an init2 answered with an error is not tried with the next framing), -rpc-deadline=S (15: the attach -> listening at
// most, then the session is released; 5..45); level 4: -als=0|1 (1: publish the native IOHIDEventService and stream while open; 0:
// never), -rotate=0|1|2 (1: follow sm8750-rotate; 2: always; 0: never), -accel-hz=N (10), -accel-batch=MS (0), -axes=a.. (a+y+x+z).
// Without sm8750-sensors the driver declines in probe() and maps nothing.
// Properties on the Sm8750Sensors service (stable; sensors.md §5 lists them with their units).
//
// Ambient light reference: DylanVanAssche/libssc 0cf77b93b55752da34dca2dcecc06fca8665184b
// (src/libssc-sensor-light.c): SSC "ambient_light" QMI 0x190 event 1025 reports calibrated
// illuminance in lux as an IEEE-754 float in data[0].
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/hidevent/IOHIDEventService.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <Sm8750ObserveSysctl.h>
#include "SensorsFaultObserve.h"
#include <libkern/zlib.h>
#include <machine/machine_routines.h>
#include <Sm8750AdspContract.h>
#include <Sm8750PowerContract.h>
extern "C" {
#include "FatVolume.h"
#include "SensorsAddon.h"
#include "SensorsClient.h"
#include "SensorsGuard.h"
#include "SensorsHealth.h"
#include "SensorsLoad.h"
#include "SensorsPolicy.h"
#include "SensorsRpc.h"
#include "SensorsStream.h"
#include "SensorsText.h"
// NativeUfs (package/NativeUfs): GPT lookup by name and 4096-byte block reads of any LUN, read only.
extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
extern unsigned long gPhysBase, gPhysSize;
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t sm8750_sensors_stage = 0;
}
#include "SmmuStream.h"
#include <Sm8750SmmuLock.h>

class Sm8750AlsService : public IOHIDEventService {
  OSDeclareDefaultStructors(Sm8750AlsService)
  IOWorkLoop *workLoop_ = nullptr;
  OSString *transport_ = nullptr;
  OSString *manufacturer_ = nullptr;
  OSString *product_ = nullptr;
  OSArray *usagePairs_ = nullptr;
  uint32_t lux_ = 0;
  bool hasSample_ = false;

  static IOReturn publishAction(OSObject *owner, void *arg0, void *, void *, void *);
  static IOReturn clearAction(OSObject *owner, void *, void *, void *, void *);
  static IOReturn copyAction(OSObject *owner, void *arg0, void *, void *, void *);
  IOHIDEvent *copyCurrentEvent();

 protected:
  void free() override;
  bool handleStart(IOService *provider) override;
  OSString *getTransport() override;
  OSString *getManufacturer() override;
  OSString *getProduct() override;
  OSArray *getDeviceUsagePairs() override;
  UInt32 getPrimaryUsagePage() override;
  UInt32 getPrimaryUsage() override;
  IOHIDEvent *copyMatchingEvent(OSDictionary *matching) override;

 public:
  bool configure(const char *vendor, const char *product);
  IOWorkLoop *getWorkLoop() const override;
  IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching = nullptr, IOOptionBits options = 0) override;
  void publishReading(uint32_t lux);
  void clearReading();
};

namespace {

// ------------------------------------------------------------------------------------------------------------ arguments, time
struct Args {
  uint32_t level, delay, settle, bank, smmu, nopack, channel, log;
  uint64_t rpcPa;
  uint32_t rpcFrame, rpcLadder, rpcDeadline;   // the file service's framing, its ladder, the attach -> listening deadline (s)
  // level 4 (sensors.md §5c), and the consumers' own arguments it follows
  uint32_t als, rotate, accelHz, accelBatch, accelCover, conditionTrace;
  uint32_t rotateAgent, rotateTest;
  char axesText[32];
  SfxAxes axes;
  int axesGiven, axesOk;
};
Args gArgs;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.level = bootArg("sm8750-sensors", 0);
  if (gArgs.level > 4) gArgs.level = 4;
  gArgs.delay = bootArg("sm8750-sensors-delay", 0);
  if (gArgs.delay > 600) gArgs.delay = 600;
  gArgs.settle = bootArg("sm8750-sensors-settle", 0);
  if (gArgs.settle > 600) gArgs.settle = 600;
  gArgs.bank = bootArg("sm8750-sensors-bank", PS_CONTEXT_BANK);
  gArgs.smmu = bootArg("sm8750-sensors-smmu", 1);
  gArgs.nopack = bootArg("sm8750-sensors-nopack", 0);
  gArgs.channel = bootArg("sm8750-sensors-channel", 1);
  gArgs.log = bootArg("sm8750-sensors-log", 1);
  if (gArgs.log > 2) gArgs.log = 2;
  uint64_t pa = 0;
  if (!PE_parse_boot_argn("sm8750-sensors-rpc-pa", &pa, sizeof pa)) pa = PS_ARENA_DEFAULT;   // 0 given: no arena
  gArgs.rpcPa = pa;
  gArgs.rpcFrame = bootArg("sm8750-sensors-rpc-frame", SSR_FRAME_DEFAULT) & 7u;
  gArgs.rpcLadder = bootArg("sm8750-sensors-rpc-ladder", 1) ? 1 : 0;
  gArgs.rpcDeadline = bootArg("sm8750-sensors-rpc-deadline", SSR_DEADLINE_MS / 1000);
  if (gArgs.rpcDeadline < 5) gArgs.rpcDeadline = 5;
  if (gArgs.rpcDeadline > 45) gArgs.rpcDeadline = 45;   // the sensor PD's watchdog fired 59 s after an attach left unserved
  gArgs.als = bootArg("sm8750-sensors-als", 1) ? 1 : 0;
  gArgs.rotate = bootArg("sm8750-sensors-rotate", 1);
  gArgs.accelCover = bootArg("sm8750-sensors-accel-cover", 0) == 1 && gArgs.rotate >= 2;
  gArgs.accelHz = bootArg("sm8750-sensors-accel-hz", SS_ACCEL_HZ);
  if (gArgs.accelHz < 1 || gArgs.accelHz > 100) gArgs.accelHz = SS_ACCEL_HZ;
  gArgs.accelBatch = bootArg("sm8750-sensors-accel-batch", 0);
  if (gArgs.accelBatch > 1000) gArgs.accelBatch = 1000;
  gArgs.conditionTrace = bootArg("sm8750-sensors-condition-trace", 0);
  gArgs.rotateAgent = bootArg("sm8750-rotate", 0);          // sm8750-rotated exits at 0
  gArgs.rotateTest = bootArg("sm8750-rotate-test", 0);      // 1: the agent takes its edges from a preference, not from here
  SfxAxes gyro, mag;
  sfx_axes_identity(&gArgs.axes);
  sfx_axes_identity(&gyro);
  sfx_axes_identity(&mag);
  gArgs.axesGiven = PE_parse_boot_arg_str("sm8750-sensors-axes", gArgs.axesText, sizeof gArgs.axesText);
  if (!gArgs.axesGiven) strlcpy(gArgs.axesText, PS_ACCEL_AXES, sizeof gArgs.axesText);
  gArgs.axesOk = sfx_axes_parse(gArgs.axesText, &gArgs.axes, &gyro, &mag) == 0;
  if (!gArgs.axesOk) {
    sfx_axes_identity(&gArgs.axes);
    sfx_axes_parse(PS_ACCEL_AXES, &gArgs.axes, &gyro, &mag);
  }
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("Sm8750Sensors: ", fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  sm8750_sensors_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// Events of a thread: bits set by any thread (also Sm8750Power's DSP thread: no lock, only an atomic or and a wakeup), waited on
// with a deadline (Sm8750Adsp's pattern).
volatile uint32_t gMainEvents, gRpcEvents;
enum : uint32_t { kEvChannel = 1, kEvResponse = 2, kEvSns = 4, kEvPacket = 8, kEvPack = 16, kEvPower = 32, kEvConditions = 64 };

void wake(volatile uint32_t *events, uint32_t bits)
{
  __atomic_fetch_or(events, bits, __ATOMIC_ACQ_REL);
  thread_wakeup((event_t)events);
}

uint32_t waitEvents(volatile uint32_t *events, uint32_t ms)
{
  uint64_t deadline;
  clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
  for (;;) {
    uint32_t bits = __atomic_exchange_n(events, 0, __ATOMIC_ACQ_REL);
    if (bits) return bits;
    const uint64_t now = mach_absolute_time();
    if (now >= deadline) return 0;
    uint64_t left = 0;
    absolutetime_to_nanoseconds(deadline - now, &left);
    assert_wait_timeout((event_t)events, THREAD_UNINT, uint32_t(left / 1000000) + 1, kMillisecondScale);
    bits = __atomic_exchange_n(events, 0, __ATOMIC_ACQ_REL);
    if (bits) {clear_wait(current_thread(), THREAD_AWAKENED); return bits;}
    thread_block(THREAD_CONTINUE_NULL);
  }
}

// ------------------------------------------------------------------------------------------------------------ the guard
IOLock *gGuardLock;
SgGuard gGuard;

int guardState()
{
  IOLockLock(gGuardLock);
  const int s = gGuard.state;
  IOLockUnlock(gGuardLock);
  return s;
}
int guardMayRequest()
{
  IOLockLock(gGuardLock);
  const int ok = sg_may_request(&gGuard, nowMs());
  IOLockUnlock(gGuardLock);
  return ok;
}
void guardResult(int ok)
{
  IOLockLock(gGuardLock);
  sg_result(&gGuard, ok, nowMs());
  IOLockUnlock(gGuardLock);
}
int guardAdmit()
{
  IOLockLock(gGuardLock);
  sg_file_call(&gGuard, nowMs());
  const int serve = sg_serve_files(&gGuard);
  IOLockUnlock(gGuardLock);
  return serve;
}

// ------------------------------------------------------------------------------------------------------------ MMIO, the SMMU
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

constexpr uint64_t kSmmu = PS_SMMU_BASE, kSmmuBytes = PS_SMMU_BYTES;   // the apps SMMU (arm-smmu-500), as Sm8750Wifi's WifiHw.h
IOMemoryMap *gSmmuMap;
uintptr_t gSmmuVa;
uint32_t smmuRead(uint32_t off) { return rd32(gSmmuVa + off); }

bool mapSmmu()
{
  if (gSmmuVa) return true;
  IODeviceMemory *m = IODeviceMemory::withRange(kSmmu, kSmmuBytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return false;
  gSmmuMap = map;
  gSmmuVa = uintptr_t(map->getVirtualAddress());
  return true;
}

// The sensors PD's stream ids for the context bank: compute-cb@3's 0x1003 (mask 0x80) and 0x1043 (mask 0x20) as exact ids, the first
// required (Pagani's planner does the same for its bank 4).
void streamsOf(uint32_t bank, uint16_t out[4])
{
  const uint16_t base = uint16_t(PS_STREAM_A + bank - PS_CONTEXT_BANK);
  const uint16_t second = uint16_t(PS_STREAM_B + bank - PS_CONTEXT_BANK);
  out[0] = base;
  out[1] = uint16_t(base | PS_STREAM_A_MASK);
  out[2] = second;
  out[3] = uint16_t(second | PS_STREAM_B_MASK);
}

// Read request uses only the existing permanent mapping. It never calls mapSmmu/applySmmu.
int sysctlFaults(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  return sm8750observe::readOnly(req, [](sm8750observe::Text &t) {
    t.add("sens-trace2 version=1 export=smmu start_ms=%llu mapped=%u\n", (unsigned long long)nowMs(), gSmmuVa != 0);
    if (!gSmmuVa) t.add("status=unmapped\n");
    else {uint16_t sids[4]; streamsOf(gArgs.bank, sids); sensorsobserve::faults(t, smmuRead, kSmmuBytes, sids);}
    t.add("end_ms=%llu truncated=%u\n", (unsigned long long)nowMs(), t.truncated);
  });
}
void registerFaultObserve()
{
  static struct sysctl_oid oid;
  sm8750observe::registerReadOnly(oid, "sm8750_sensors_faults", 0, sysctlFaults);
}

char gSmmuText[200] = "not read";

// Level 1: the plan only (every access a load).
void surveySmmu()
{
  if (!mapSmmu()) {strlcpy(gSmmuText, "cannot map the apps SMMU", sizeof gSmmuText); return;}
  uint16_t sids[4];
  streamsOf(gArgs.bank, sids);
  size_t n = 0;
  gSmmuText[0] = 0;
  for (unsigned i = 0; i < 4 && n < sizeof gSmmuText - 1; ++i) {
    const sm8750sensors::SmmuPlan p = sm8750sensors::planSmmuStream(sids[i], kSmmuBytes, smmuRead);
    note("SMMU stream %#x: %s slot %u (smr %08x s2cr %08x) bank %u%s%s%s", sids[i], p.reuse ? "existing entry" : "free", p.slot,
         p.smr, p.s2cr, p.bank, p.keep ? ", already bypasses" : "", p.error ? ": " : "", p.error ? p.error : "");
    n += size_t(snprintf(gSmmuText + n, sizeof gSmmuText - n, "%s%#x %s", i ? ", " : "", sids[i],
                         p.error ? p.error : p.keep ? "bypass already" : p.reuse ? "entry to redirect" : "free"));
  }
}

// Level 2 (the file service's prepare, just before the first attach): the streams through bypass banks.
int applySmmu()
{
  if (!gArgs.smmu) {note("SMMU: left alone (sm8750-sensors-smmu=0): the streams must bypass already"); return 0;}
  if (!mapSmmu()) return -12;
  Sm8750AppsSmmuGuard guard(0x53454e31u);
  if (!guard.held) return -16;
  uint16_t sids[4];
  streamsOf(gArgs.bank, sids);
  int required = -19;
  size_t n = 0;
  for (unsigned i = 0; i < 4; ++i) {
    const sm8750sensors::SmmuPlan p = sm8750sensors::planSmmuStream(sids[i], kSmmuBytes, smmuRead);
    const uint64_t deadline = nowMs() + 100;
    const char *failure = sm8750sensors::applySmmuStream(p, sids[i], smmuRead, [](uint32_t off, uint32_t v) { wr32(gSmmuVa + off, v); dsb(); },
                                                         [deadline] { return nowMs() >= deadline; });
    note("SMMU stream %#x: %s (slot %u bank %u)", sids[i], failure ? failure : p.keep ? "left as it was" : "bypass set", p.slot, p.bank);
    if (n < sizeof gSmmuText - 1)
      n += size_t(snprintf(gSmmuText + n, sizeof gSmmuText - n, "%s%#x %s", i ? ", " : "", sids[i], failure ? failure : p.keep ? "kept" : "bypass"));
    if (n > sizeof gSmmuText - 1) n = sizeof gSmmuText - 1;
    if (!i) required = failure ? -16 : 0;
  }
  return required;
}

// ------------------------------------------------------------------------------------------------------------ the pack (the ESP)
struct Partition {
  uint32_t lun;
  uint64_t first;
  uint64_t cached;
  uint8_t block[4096];
};

int partitionRead(void *context, uint64_t offset, void *to, size_t length)
{
  Partition *p = static_cast<Partition *>(context);
  uint8_t *out = static_cast<uint8_t *>(to);
  while (length) {
    const uint64_t lba = offset / 4096;
    const size_t within = size_t(offset % 4096);
    if (!within && length >= 4096) {
      const uint32_t n = length / 4096 > 256 ? 256 : uint32_t(length / 4096);
      if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) return -1;
      out += size_t(n) * 4096;
      offset += uint64_t(n) * 4096;
      length -= size_t(n) * 4096;
      continue;
    }
    if (p->cached != lba) {
      p->cached = ~0ull;
      if (!native_ufs_part_read(p->lun, p->first + lba, 1, p->block)) return -1;
      p->cached = lba;
    }
    const size_t take = 4096 - within < length ? 4096 - within : length;
    memcpy(out, p->block + within, take);
    out += take;
    offset += take;
    length -= take;
  }
  return 0;
}

uint8_t *gPack;
uint32_t gPackBytes, gPackBits;
volatile int32_t gPackState = -1;   // -1 not yet, else SL_*
char gPackText[160] = "not read";

void packOk(const SspPack &table, const char *from)
{
  snprintf(gPackText, sizeof gPackText, "ok: %u entries, %u bytes;%s%s%s%s; from %s", table.count, gPackBytes,
           gPackBits & SL_HAS_REG_CONFIG ? " sns_reg_config" : " NO sns_reg_config", gPackBits & SL_HAS_JSON_LIST ? " json.lst" : " NO json.lst",
           gPackBits & SL_HAS_REGISTRY ? " registry" : " NO registry (stock defaults)", gPackBits & SL_HAS_SOC0 ? " soc0" : " NO soc0", from);
}

// libkern's zlib takes its allocations from the caller: IOMallocData with the size in front.
voidpf zAlloc(voidpf, uInt items, uInt size)
{
  const uint64_t bytes = uint64_t(items) * size;
  if (!bytes || bytes > (16u << 20)) return Z_NULL;
  uint64_t *p = static_cast<uint64_t *>(IOMallocData(size_t(bytes) + 16));
  if (!p) return Z_NULL;
  p[0] = bytes + 16;
  return p + 2;
}
void zFree(voidpf, voidpf address)
{
  if (!address) return;
  uint64_t *p = static_cast<uint64_t *>(address) - 2;
  IOFreeData(p, size_t(p[0]));
}

// One addon entry's zlib stream into out: exactly its size, and the stream's end (tests/addon.c does the same with the host's zlib).
int inflateEntry(const SaEntry &e, uint8_t *out)
{
  z_stream z;
  bzero(&z, sizeof z);
  z.zalloc = zAlloc;
  z.zfree = zFree;
  z.next_in = const_cast<Bytef *>(e.data);
  z.avail_in = uInt(e.compressed);
  z.next_out = out;
  z.avail_out = uInt(e.size);
  if (inflateInit(&z) != Z_OK) return -1;
  const int rc = inflate(&z, Z_FINISH);
  const bool ok = rc == Z_STREAM_END && z.total_out == e.size;
  inflateEnd(&z);
  return ok ? 0 : -1;
}

// The pack a RAM test image carries (SensorsAddon.h; build-ram-images.py's SM8750_SENSOR_PACK): DarwinBoot's addon slot, read where the
// loader put it (the kernel's static memory, as NativeRamBlock reads its RAMDisk). -1 when this boot has none (then the ESP's), else
// SL_* (a carried pack that does not check is not replaced by the ESP's: the test image is wrong, and says so).
int loadPackFromAddon()
{
  IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
  OSData *range = map ? OSDynamicCast(OSData, map->getProperty("GpuAddon")) : nullptr;
  uint64_t pa = 0, bytes = 0;
  if (range && range->getLength() == 16) {
    memcpy(&pa, range->getBytesNoCopy(), 8);
    memcpy(&bytes, static_cast<const uint8_t *>(range->getBytesNoCopy()) + 8, 8);
  }
  OSSafeReleaseNULL(map);
  if (!bytes) return -1;
  if (bytes > SA_MAX_BYTES || pa < gPhysBase || pa - gPhysBase > gPhysSize || bytes > gPhysSize - (pa - gPhysBase)) {
    snprintf(gPackText, sizeof gPackText, "the RAM image's addon (%#llx + %#llx) is outside the kernel's memory", (unsigned long long)pa,
             (unsigned long long)bytes);
    return SL_INVALID;
  }
  const uint8_t *blob = reinterpret_cast<const uint8_t *>(ml_static_ptovirt(vm_offset_t(pa)));
  SaEntry e;
  const int found = blob ? sa_find(blob, bytes, SA_PACK_PATH, &e) : SA_INVALID;
  if (found == SA_NOT_FOUND) {
    note("pack: the RAM image's addon (%llu bytes) carries no %s: the ESP's is read", (unsigned long long)bytes, SA_PACK_PATH);
    return -1;
  }
  if (found != SA_OK) {
    snprintf(gPackText, sizeof gPackText, "the RAM image's addon: %s", sa_error_name(found));
    return SL_INVALID;
  }
  if (e.size > SL_MAX_BYTES || e.size < SSP_HEADER) {
    snprintf(gPackText, sizeof gPackText, "%s (the RAM image's, %llu bytes)", sl_error_name(e.size > SL_MAX_BYTES ? SL_TOO_BIG : SL_INVALID),
             (unsigned long long)e.size);
    return e.size > SL_MAX_BYTES ? SL_TOO_BIG : SL_INVALID;
  }
  uint8_t *buf = static_cast<uint8_t *>(IOMallocData(size_t(e.size)));
  if (!buf) return SL_READ;
  SspPack table;
  const int rc = inflateEntry(e, buf) ? SL_INVALID : sl_check(buf, uint32_t(e.size), &table);
  if (rc != SL_OK) {
    IOFreeData(buf, size_t(e.size));
    snprintf(gPackText, sizeof gPackText, "%s (the RAM image's %s)", sl_error_name(rc), SA_PACK_PATH);
    return rc;
  }
  gPack = buf;
  gPackBytes = uint32_t(e.size);
  gPackBits = sl_contents(&table);
  packOk(table, "the RAM image");
  return SL_OK;
}

void loadPack()
{
  const int carried = loadPackFromAddon();
  if (carried >= 0) {
    note("pack: %s", gPackText);
    __atomic_store_n(&gPackState, carried, __ATOMIC_RELEASE);
    wake(&gRpcEvents, kEvPack);
    return;
  }
  uint32_t lun = 0;
  uint64_t first = 0, blocks = 0;
  // NativeUfs matches the same root device at a higher probe score and starts first, so its bring-up is decided by now.
  if (!native_ufs_part_find(SL_PARTITION, &lun, &first, &blocks)) {
    strlcpy(gPackText, "no ESP partition (\"" SL_PARTITION "\" not in the UFS partition tables, or the UFS host is down)", sizeof gPackText);
    note("pack: %s", gPackText);
    __atomic_store_n(&gPackState, SL_NOT_FOUND, __ATOMIC_RELEASE);
    wake(&gRpcEvents, kEvPack);
    return;
  }
  Partition *part = IOMallocType(Partition);
  FatVolume *volume = IOMallocType(FatVolume);
  int rc = SL_READ;
  if (part && volume) {
    part->lun = lun;
    part->first = first;
    part->cached = ~0ull;
    FatFile f;
    if (fat_mount(volume, blocks * 4096, partitionRead, part)) {
      rc = SL_NOT_FAT;
    } else if (fat_open(volume, SL_PATH, &f) || f.directory) {
      rc = SL_NOT_FOUND;
    } else if (f.size > SL_MAX_BYTES || f.size < SSP_HEADER) {
      rc = f.size > SL_MAX_BYTES ? SL_TOO_BIG : SL_INVALID;
    } else if (!(gPack = static_cast<uint8_t *>(IOMallocData(f.size)))) {
      rc = SL_READ;
    } else {
      SspPack table;
      uint32_t size = 0;
      rc = sl_load(volume, SL_PATH, gPack, f.size, &size, &table);
      if (rc == SL_OK) {
        gPackBytes = size;
        gPackBits = sl_contents(&table);
        packOk(table, "the ESP");
      } else {
        IOFreeData(gPack, f.size);
        gPack = nullptr;
      }
    }
  }
  if (part) IOFreeType(part, Partition);
  if (volume) IOFreeType(volume, FatVolume);
  if (rc != SL_OK) snprintf(gPackText, sizeof gPackText, "%s (%s on the ESP)", sl_error_name(rc), SL_PATH);
  note("pack: %s", gPackText);
  __atomic_store_n(&gPackState, rc, __ATOMIC_RELEASE);
  wake(&gRpcEvents, kEvPack);
}

// ------------------------------------------------------------------------------------------------------------ the file service
SsrCore *gCore;
Sm8750AdspChannel *gChannel;
IOMemoryMap *gArenaMap;
uint8_t *gArena, *gBounce, *gShadow;   // gShadow: the DSP's calls served in normal memory (SensorsRpc.h, SSR_SHADOW_BYTES)
volatile uint32_t gChannelUp, gChannelUps;
char gArenaText[200] = "none (sm8750-sensors-rpc-pa=0)";

void channelState(void *, int up)   // Sm8750Power's DSP thread: record and wake only
{
  __atomic_store_n(&gChannelUp, up ? 1u : 0u, __ATOMIC_RELEASE);
  if (up) __atomic_fetch_add(&gChannelUps, 1u, __ATOMIC_ACQ_REL);
  if (gCore) ssr_core_channel(gCore, up);
  wake(&gRpcEvents, kEvChannel);
  wake(&gMainEvents, kEvChannel);
}
void channelReceive(void *, const uint8_t *data, uint32_t length)
{
  if (gCore) ssr_core_receive(gCore, data, length);
  wake(&gRpcEvents, kEvResponse);
}

uint64_t opNow(void *) {return nowMs();}
int opSend(void *, const uint8_t *message, uint32_t length) {return sm8750_adsp_send(gChannel, message, length) ? -1 : 0;}
void opWait(void *, uint32_t ms) {waitEvents(&gRpcEvents, ms ? ms : 1);}
void opTrace(void *, const char *line) {note("rpc:%s%s", line[0] == ' ' ? "" : " ", line);}
void opPublish(void *) {dsb();}
int opPrepare(void *) {return applySmmu();}
int opPackSize(void *, uint64_t *size)
{
  const int32_t state = __atomic_load_n(&gPackState, __ATOMIC_ACQUIRE);
  if (state < 0) return SsrPackNotYet;
  *size = state == SL_OK ? gPackBytes : 0;
  return state == SL_OK ? SsrPackOk : state == SL_NOT_FOUND ? SsrPackAbsent : SsrPackError;
}
int opPackRead(void *, uint64_t offset, void *to, uint32_t length)
{
  if (!gPack || offset > gPackBytes || length > gPackBytes - offset) return -1;
  memcpy(to, gPack + offset, length);   // to: SensorsRpc's bounce buffer (normal memory)
  return 0;
}
void *opAlloc(void *, uint32_t bytes) {return IOMallocData(bytes);}
int opAdmit(void *) {return guardAdmit();}
// Session identity belongs to the RPC thread, not to the guard's next generation.
uint32_t gRpcLink, gRpcCharger;
bool gRpcIdentity;
int opTellable(void *)
{
  Sm8750AdspHealth h;
  sm8750_adsp_health(&h);
  return gRpcIdentity && h.version == SM8750_ADSP_HEALTH_VERSION && h.dsp_up && !h.fatal &&
         h.charger_pd == SG_CHARGER_UP && h.link_generation == gRpcLink && h.charger_generation == gRpcCharger;
}
const SsrOps kRpcOps = {nullptr, opNow, opSend, opWait, opTrace, opPublish, opPrepare, opPackSize, opPackRead, opAlloc, opAdmit,
                        opTellable};

// The arena: checked against the known owners of low DRAM and XNU's window, mapped write-combined, zeroed with 8-byte stores. The mapping
// takes an alignment fault for an unaligned access on the tablet (s1b, 2026-11-14), as device memory does: SensorsRpc.c touches it only
// through SensorsArena.h's aligned or byte accesses and serves the DSP's calls in normal memory (gShadow).
bool mapArena()
{
  const uint64_t pa = gArgs.rpcPa, bytes = SSR_ARENA_BYTES;
  const char *why = nullptr;
  if (!pa) return false;
  if (ps_arena_check(pa, bytes, &why) == 0 && pa < uint64_t(gPhysBase) + gPhysSize && pa + bytes > uint64_t(gPhysBase)) why = "XNU's memory";
  if (why) {
    snprintf(gArenaText, sizeof gArenaText, "%#llx + %#llx refused: %s", (unsigned long long)pa, (unsigned long long)bytes, why);
    return false;
  }
  const char *which = pa == PS_ARENA_DEFAULT ? "the default, the CDSP carveout's sensors slice" : "named by sm8750-sensors-rpc-pa";
  if (gArgs.level < 2) {
    snprintf(gArenaText, sizeof gArenaText, "%#llx + %#llx (%s) acceptable, not mapped at level 1", (unsigned long long)pa,
             (unsigned long long)bytes, which);
    return false;
  }
  IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
  gArenaMap = m ? m->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
  if (m) m->release();
  gBounce = static_cast<uint8_t *>(IOMallocData(SSR_BOUNCE));
  gShadow = static_cast<uint8_t *>(IOMallocData(SSR_SHADOW_BYTES));
  if (!gArenaMap || !gBounce || !gShadow) {
    snprintf(gArenaText, sizeof gArenaText, "%#llx + %#llx: cannot map", (unsigned long long)pa, (unsigned long long)bytes);
    return false;
  }
  gArena = reinterpret_cast<uint8_t *>(gArenaMap->getVirtualAddress());
  volatile uint64_t *z = reinterpret_cast<volatile uint64_t *>(gArena);
  for (uint64_t i = 0; i < bytes / 8; ++i) z[i] = 0;
  dsb();
  snprintf(gArenaText, sizeof gArenaText, "%#llx + %#llx (%s) mapped write-combined", (unsigned long long)pa, (unsigned long long)bytes,
           which);
  return true;
}

// ------------------------------------------------------------------------------------------------------------ the SNS ports
// Port 0 (gPort) carries the level-3 list; at level 4 each stream has a port of its own (a QMI client of its own at the hub). Every
// packet goes through one ring to the main thread, tagged with its port's source.
int gPort = -1;
struct Packet {
  uint32_t length, source;   // source: 0 the list, 1 + SS_LIGHT / SS_ACCEL
  uint8_t data[2048];
};
constexpr unsigned kRing = 32;
struct Ring {
  volatile uint32_t head, tail, dropped;   // head: the DSP thread's, tail: the main thread's
  Packet slot[kRing];
};
Ring *gRing;
const uint32_t kSources[1 + SS_STREAMS] = {0, 1 + SS_LIGHT, 1 + SS_ACCEL};

void snsServer(void *, int, uint32_t, uint32_t, uint32_t) { wake(&gMainEvents, kEvSns); }
void snsReceive(void *context, uint32_t, uint32_t, const uint8_t *data, uint32_t length)   // the DSP thread: copy and wake
{
  if (!gRing || length > sizeof gRing->slot[0].data) return;
  const uint32_t head = __atomic_load_n(&gRing->head, __ATOMIC_RELAXED), tail = __atomic_load_n(&gRing->tail, __ATOMIC_ACQUIRE);
  if (head - tail >= kRing) {__atomic_fetch_add(&gRing->dropped, 1u, __ATOMIC_RELAXED); return;}
  Packet &p = gRing->slot[head % kRing];
  memcpy(p.data, data, length);
  p.length = length;
  p.source = context ? *static_cast<const uint32_t *>(context) : 0;
  __atomic_store_n(&gRing->head, head + 1, __ATOMIC_RELEASE);
  wake(&gMainEvents, kEvPacket);
}
const Sm8750QrtrClient kSnsClient = {snsServer, snsReceive};

Sm8750QrtrServer gSns;
ScClient *gClient;
volatile int gTypesDirty;
unsigned gSnsLines;

uint64_t scNow(void *) {return nowMs();}
int scSend(void *, const uint8_t *data, uint32_t length)
{
  if (!gSns.up) return -1;
  return sm8750_qrtr_send(gPort, gSns.node, gSns.port, data, length) ? -1 : 0;
}
int scMayRequest(void *) {return guardMayRequest();}
void scResult(void *, int ok) {guardResult(ok);}
void scTrace(void *, const char *line)
{
  if (gArgs.log >= 2 || gSnsLines++ < 80) note("%s", line);
}
void scChanged(void *) {gTypesDirty = 1;}
const ScOps kScOps = {nullptr, scNow, scSend, scMayRequest, scResult, scTrace, scChanged};

// ------------------------------------------------------------------------------------------------------------ level 4: the streams
SsEngine *gEngine;
int gStreamPort[SS_STREAMS] = {-1, -1};
Sm8750QrtrServer gStreamServer[SS_STREAMS];
IOService *gSelf;
Sm8750AlsService *gAlsService;
bool gAlsFailed;

void stopAlsService()
{
  if (!gAlsService) return;
  gAlsService->clearReading();
  gAlsService->terminate();
  OSSafeReleaseNULL(gAlsService);
}

void syncAlsService()
{
  if (gArgs.als == 0 || gEngine->off) {
    stopAlsService();
    return;
  }
  if (gAlsService || gAlsFailed || !gEngine->ch[SS_LIGHT].found) return;
  const ScSensor &s = gClient->sensor[SC_LIGHT];
  const char *vendor = s.attr == SC_ATTR_READ && s.attrs.vendor[0] ? s.attrs.vendor : "Qualcomm";
  const char *product = s.attr == SC_ATTR_READ && s.attrs.name[0] ? s.attrs.name : "Ambient Light Sensor";
  Sm8750AlsService *als = OSTypeAlloc(Sm8750AlsService);
  if (!als || !als->configure(vendor, product) || !als->attach(gSelf)) {
    OSSafeReleaseNULL(als);
    gAlsFailed = true;
    note("light: failed to configure native IOHIDEventService");
    return;
  }
  if (!als->start(gSelf)) {
    als->detach(gSelf);
    OSSafeReleaseNULL(als);
    gAlsFailed = true;
    note("light: failed to start native IOHIDEventService");
    return;
  }
  gAlsService = als;
  note("light: native IOHIDEventService ready (vendor=%s product=%s)", vendor, product);
}

// A stream's own port, following service 400 like the list's; the engine starts the stream afresh on it.
void openStreamPort(int stream)
{
  gStreamServer[stream] = Sm8750QrtrServer{};
  gStreamPort[stream] = sm8750_qrtr_open(PS_QMI_SNS, SM8750_QRTR_ANY, &kSnsClient, const_cast<uint32_t *>(&kSources[1 + stream]));
  note("%s: QRTR port %d for service %#x (its own QMI client)", ss_stream_name(stream), gStreamPort[stream], PS_QMI_SNS);
  if (gStreamPort[stream] >= 0) ss_port_opened(gEngine, stream);
}

uint64_t ssNow(void *) {return nowMs();}
int ssSend(void *, int stream, const uint8_t *data, uint32_t length)
{
  const Sm8750QrtrServer &s = gStreamServer[stream];
  if (gStreamPort[stream] < 0 || !s.up) return -1;
  return sm8750_qrtr_send(gStreamPort[stream], s.node, s.port, data, length) ? -1 : 0;
}
void ssTrace(void *, const char *line) {note("%s", line);}   // the engine limits its own lines
void ssPublish(void *, const SsOutputs *o)
{
  const bool valid = o->light_valid && !o->light_fault;
  // the values first, the sequence last: a consumer that sees the new sequence reads the new values
  gSelf->setProperty("sm8750-sensors-lux", uint64_t(o->lux), 32);
  gSelf->setProperty("sm8750-sensors-edge", ps_edge_name(o->edge));
  gSelf->setProperty("sm8750-sensors-light-valid", bool(o->light_valid));
  gSelf->setProperty("sm8750-sensors-light-fault", bool(o->light_fault));
  gSelf->setProperty("sm8750-sensors-light-session", uint64_t(o->light_session), 32);
  if (OSDictionary *d = OSDictionary::withCapacity(5)) {
    const char *keys[] = {"lux", "session", "seq"};
    const uint64_t values[] = {o->lux, o->light_session, o->seq};
    for (unsigned i = 0; i < 3u; ++i) {
      if (OSNumber *n = OSNumber::withNumber(values[i], 64)) { d->setObject(keys[i], n); n->release(); }
    }
    d->setObject("valid", o->light_valid ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("fault", o->light_fault ? kOSBooleanTrue : kOSBooleanFalse);
    gSelf->setProperty("sm8750-sensors-light", d);
    d->release();
  }
  if (gAlsService && (o->changed & (SS_OUT_LIGHT_STATE | SS_OUT_LUX))) {
    if (valid) gAlsService->publishReading(o->lux);
    else gAlsService->clearReading();
  }
  gSelf->setProperty("sm8750-sensors-seq", o->seq, 64);
  if (o->changed & SS_OUT_EDGE) gSelf->messageClients(kIOMessageServicePropertyChange);   // sm8750-rotated's interest notification
}
void ssClosePort(void *, int stream)
{
  if (gStreamPort[stream] < 0) return;
  sm8750_qrtr_close(gStreamPort[stream]);   // DEL_CLIENT: the hub drops this client's requests
  note("%s: QRTR port %d closed", ss_stream_name(stream), gStreamPort[stream]);
  gStreamPort[stream] = -1;
  gStreamServer[stream] = Sm8750QrtrServer{};
}

// The services whose properties are the streams' conditions, found by class:
// looked up every 2 s for 2 minutes, then every 30 s; retained once found. Their property-change messages (NativeGopDisplay's
// sm8750-display-power, ErhaiKeyboard's cover) wake the main thread at once; the properties are read on each of its passes.
struct Watched {
  const char *cls;
  IOService *service;
  uint64_t next;
  unsigned lookups;
  IONotifier *interest;
};
Watched gDisplay = {"NativeGopDisplay", nullptr, 0, 0, nullptr}, gKeyboard = {"ErhaiKeyboard", nullptr, 0, 0, nullptr};

// Runs in the sender's context (NativeGopDisplay's gated power change, ErhaiKeyboard's thread): only wakes the main thread.
IOReturn conditionChanged(void *, void *, UInt32 type, IOService *, void *, vm_size_t)
{
  if (type == kIOMessageServicePropertyChange) wake(&gMainEvents, kEvConditions);
  return kIOReturnSuccess;
}

IOService *watched(Watched &w, uint64_t now)
{
  if (w.service || now < w.next) return w.service;
  w.next = now + (++w.lookups < 60 ? 2000 : 30000);
  OSDictionary *matching = IOService::serviceMatching(w.cls);
  w.service = matching ? IOService::copyMatchingService(matching) : nullptr;
  OSSafeReleaseNULL(matching);
  if (!w.service) {
    IOService *provider = gSelf->getProvider();
    OSIterator *it = provider ? provider->getChildIterator(gIOServicePlane) : nullptr;
    while (OSObject *o = it ? it->getNextObject() : nullptr)
      if (o->metaCast(w.cls) && (w.service = OSDynamicCast(IOService, o))) {
        w.service->retain();
        break;
      }
    OSSafeReleaseNULL(it);
  }
  if (w.service) {
    w.interest = w.service->registerInterest(gIOGeneralInterest, conditionChanged, nullptr, nullptr);
    note("streams: found %s (its properties are conditions of the streams%s)", w.cls, w.interest ? ", its changes wake the thread" : "");
  }
  return w.service;
}

// A number or boolean property of a watched service: its value, or fallback when absent.
int64_t property(IOService *s, const char *key, int64_t fallback)
{
  OSObject *o = s ? s->copyProperty(key) : nullptr;
  int64_t v = fallback;
  if (OSNumber *n = OSDynamicCast(OSNumber, o)) v = int64_t(n->unsigned64BitValue());
  else if (OSBoolean *b = OSDynamicCast(OSBoolean, o)) v = b->isTrue() ? 1 : 0;
  OSSafeReleaseNULL(o);
  return v;
}

const char *gLightWhy = "?", *gAccelWhy = "?";

SsConditions readConditions(uint64_t now)
{
  SsConditions c;
  IOService *display = watched(gDisplay, now), *keyboard = watched(gKeyboard, now);
  c.display = int(property(display, "sm8750-display-power", -1));   // unknown (not yet published) counts as on
  c.lid = -1;   // ErhaiKeyboard reports attachment; display power gates the light stream.
  c.attached = property(keyboard, "CoverConnected", 0) == 1;
  if (!gArgs.als) {
    c.light_consumer = 0;
    gLightWhy = "sm8750-sensors-als=0";
  } else if (gAlsService && gAlsService->isOpen()) {
    c.light_consumer = 1;
    gLightWhy = "IOHIDEventService client";
  } else {
    c.light_consumer = 0;
    gLightWhy = gAlsService ? "no HID client" : "no ALS service yet";
  }
  // The accelerometer: sm8750-rotated reads the edge (sm8750-rotate>=1) unless it tests with its own edges (sm8750-rotate-test=1).
  c.accel_consumer = gArgs.rotate >= 2 || (gArgs.rotate == 1 && gArgs.rotateAgent >= 1 && gArgs.rotateTest != 1);
  c.accel_with_cover = gArgs.accelCover;
  gAccelWhy = gArgs.rotate == 0 ? "sm8750-sensors-rotate=0" : gArgs.rotate >= 2 ? "sm8750-sensors-rotate=2"
              : c.accel_consumer ? "sm8750-rotated" : "no rotation agent (sm8750-rotate=0 or sm8750-rotate-test=1)";
  static int lastDisplay = -2, lastLid = -2, lastAttached = -2, lastWanted = -1;
  const int wanted = ss_accel_wanted(&c);
  if (gArgs.conditionTrace && (c.display != lastDisplay || c.lid != lastLid || c.attached != lastAttached || wanted != lastWanted)) {
    note("conditions: display=%d lid=%d attached=%d consumer=%d accel=%s (%s) bench-cover=%d", c.display, c.lid, c.attached,
         c.accel_consumer, wanted ? "wanted" : "off", wanted ? "display on/cover permitted" : ss_accel_blocker(&c),
         c.accel_with_cover);
    lastDisplay = c.display; lastLid = c.lid; lastAttached = c.attached; lastWanted = wanted;
  }
  return c;
}

const SsOps kSsOps = {nullptr, ssNow, ssSend, scMayRequest, scResult, ssTrace, ssPublish, ssClosePort};

// The power contract (Sm8750PowerContract.h): kOff asks the thread to disable the streams and acknowledge (at most kSleepWaitMs, then
// the ports of streams not off are closed); kOn lets them start again.
volatile uint32_t gAsleep, gAckDue;
constexpr uint32_t kSleepWaitMs = 800;
// Retry released sessions with backoff; an unconfirmed release waits for a new channel.
void fileServiceStopped()
{
  static const char *const releases[] = {"no release needed", "released", "release refused", "release not answered", "release withheld"};
  const SsrStatus &s = gCore->status;
  const int r = s.release >= 0 && s.release <= SSR_RELEASE_WITHHELD ? s.release : 0;
  note("file service stopped: stage %d error %d frame %s inits %u: %s", s.stage, s.error, ssr_frame_name(s.frame), s.inits, releases[r]);
  guardResult(0);
  wake(&gMainEvents, kEvChannel);

}

struct StatusCache {
  bool valid;
  bool engineValid;
  char dsp[200];
  uint64_t state, reason, channelUp, channelUps;
  char sns[200];
  char pack[160];
  char smmu[200];
  char arena[200];
  char rpc[300];
  uint64_t lightRaw, lightSampleValid, lightStatus, lightValidSamples, lightInvalidSamples;
  uint64_t lightSampleMs, lightValidMs, lightConsumer;
  char streams[SS_STREAMS][320];
};
StatusCache gStatusCache;

}  // namespace

OSDefineMetaClassAndStructors(Sm8750AlsService, IOHIDEventService)

bool Sm8750AlsService::configure(const char *vendor, const char *product)
{
  if (!init()) return false;
  workLoop_ = IOWorkLoop::workLoop();
  transport_ = OSString::withCString("SSC");
  manufacturer_ = OSString::withCString(vendor);
  product_ = OSString::withCString(product);
  OSDictionary *pair = OSDictionary::withCapacity(2);
  OSNumber *page = OSNumber::withNumber(65280ull, 32);
  OSNumber *usage = OSNumber::withNumber(4ull, 32);
  if (pair && page && usage &&
      pair->setObject("DeviceUsagePage", page) &&
      pair->setObject("DeviceUsage", usage)) {
    const OSObject *entry = pair;
    usagePairs_ = OSArray::withObjects(&entry, 1, 1);
  }
  OSSafeReleaseNULL(usage);
  OSSafeReleaseNULL(page);
  OSSafeReleaseNULL(pair);
  return workLoop_ && transport_ && manufacturer_ && product_ && usagePairs_;
}

void Sm8750AlsService::free()
{
  OSSafeReleaseNULL(usagePairs_);
  OSSafeReleaseNULL(product_);
  OSSafeReleaseNULL(manufacturer_);
  OSSafeReleaseNULL(transport_);
  OSSafeReleaseNULL(workLoop_);
  IOHIDEventService::free();
}

IOWorkLoop *Sm8750AlsService::getWorkLoop() const { return workLoop_; }
OSString *Sm8750AlsService::getTransport() { return transport_; }
OSString *Sm8750AlsService::getManufacturer() { return manufacturer_; }
OSString *Sm8750AlsService::getProduct() { return product_; }
OSArray *Sm8750AlsService::getDeviceUsagePairs() { return usagePairs_; }
UInt32 Sm8750AlsService::getPrimaryUsagePage() { return 65280u; }
UInt32 Sm8750AlsService::getPrimaryUsage() { return 4u; }

bool Sm8750AlsService::handleStart(IOService *provider)
{
  if (!IOHIDEventService::handleStart(provider)) return false;
  setProperty("HIDServiceSupport", kOSBooleanTrue);
  setProperty("Built-In", kOSBooleanTrue);
  return true;
}

IOReturn Sm8750AlsService::copyAction(OSObject *owner, void *arg0, void *, void *, void *)
{
  auto *self = static_cast<Sm8750AlsService *>(owner);
  auto **out = static_cast<IOHIDEvent **>(arg0);
  *out = self->hasSample_ ? IOHIDEvent::ambientLightSensorEvent(mach_absolute_time(), self->lux_) : nullptr;
  return kIOReturnSuccess;
}

IOHIDEvent *Sm8750AlsService::copyCurrentEvent()
{
  IOHIDEvent *ev = nullptr;
  workLoop_->runAction(&Sm8750AlsService::copyAction, this, &ev);
  return ev;
}

IOHIDEvent *Sm8750AlsService::copyEvent(IOHIDEventType type, IOHIDEvent *, IOOptionBits)
{
  return type == kIOHIDEventTypeAmbientLightSensor ? copyCurrentEvent() : nullptr;
}

IOHIDEvent *Sm8750AlsService::copyMatchingEvent(OSDictionary *)
{
  return copyCurrentEvent();
}

IOReturn Sm8750AlsService::publishAction(OSObject *owner, void *arg0, void *, void *, void *)
{
  auto *self = static_cast<Sm8750AlsService *>(owner);
  if (self->isInactive()) return kIOReturnOffline;
  const uint32_t lux = uint32_t(uintptr_t(arg0));
  self->lux_ = lux;
  self->hasSample_ = true;
  self->setProperty("CurrentLuxValue", uint64_t(lux), 32);
  if (IOHIDEvent *ev = IOHIDEvent::ambientLightSensorEvent(mach_absolute_time(), lux)) {
    self->dispatchEvent(ev, 0);
    ev->release();
  }
  return kIOReturnSuccess;
}

void Sm8750AlsService::publishReading(uint32_t lux)
{
  workLoop_->runAction(&Sm8750AlsService::publishAction, this, reinterpret_cast<void *>(uintptr_t(lux)));
}

IOReturn Sm8750AlsService::clearAction(OSObject *owner, void *, void *, void *, void *)
{
  auto *self = static_cast<Sm8750AlsService *>(owner);
  if (self->hasSample_) {
    self->hasSample_ = false;
    self->removeProperty("CurrentLuxValue");
  }
  return kIOReturnSuccess;
}

void Sm8750AlsService::clearReading()
{
  workLoop_->runAction(&Sm8750AlsService::clearAction, this);
}

// ------------------------------------------------------------------------------------------------------------ the service
class Sm8750Sensors : public IOService {
  OSDeclareDefaultStructors(Sm8750Sensors)
  void run();
  void runRpc();
  uint32_t runStreams(uint64_t now, int state, int reason, const Sm8750AdspHealth &h);
  void publishTypes();
  void publishStatus(const SgDsp &d, const Sm8750AdspHealth &h);
  static void mainThread(void *self, wait_result_t);
  static void rpcThread(void *self, wait_result_t);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(Sm8750Sensors, IOService)

IOService *Sm8750Sensors::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750Sensors::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: sm8750-sensors=%u delay=%u settle=%u bank=%u smmu=%u rpc-pa=%#llx nopack=%u channel=%u log=%u", gArgs.level,
       gArgs.delay, gArgs.settle, gArgs.bank, gArgs.smmu, (unsigned long long)gArgs.rpcPa, gArgs.nopack, gArgs.channel, gArgs.log);
  note("a client of ErhaiAdsp's DSP (Sm8750AdspContract.h): it never starts, stops or restarts the DSP");
  if (gArgs.level >= 2)
    note("file service: rpc-frame=%u (%s) ladder=%u deadline=%u s: a session that is not listening by then is released", gArgs.rpcFrame,
         ssr_frame_name(gArgs.rpcFrame), gArgs.rpcLadder, gArgs.rpcDeadline);
  if (gArgs.level >= 4)
    note("level 4: als=%u rotate=%u accel-hz=%u accel-batch=%u axes=%s%s; follows sm8750-rotate=%u sm8750-rotate-test=%u",
         gArgs.als, gArgs.rotate, gArgs.accelHz, gArgs.accelBatch, gArgs.axesText,
         gArgs.axesOk ? "" : " (not a map: the default " PS_ACCEL_AXES ")", gArgs.rotateAgent, gArgs.rotateTest);
  if (gArgs.level >= 4 && gArgs.accelCover)
    note("accel: bench acquisition with the cover allowed (sm8750-sensors-accel-cover=1); display, sleep and guard still gate it");
  if (gArgs.level == 4) registerFaultObserve();
  gSelf = this;
  setProperty("sm8750-sensors", gArgs.level, 32);
  registerService();   // consumers (sm8750-rotated) find the service by matching
  gGuardLock = IOLockAlloc();
  gCore = static_cast<SsrCore *>(IOMallocZeroData(sizeof(SsrCore)));
  gRing = static_cast<Ring *>(IOMallocZeroData(sizeof(Ring)));
  if (!gGuardLock || !gCore || !gRing || gArgs.bank < 3 || gArgs.bank > 8) {
    stage(-1, gArgs.bank < 3 || gArgs.bank > 8 ? "sm8750-sensors-bank must be 3..8 (the devicetree's compute banks)" : "no memory");
    return true;
  }
  SgConfig gc;
  sg_defaults(&gc);
  gc.settle_ms = gArgs.settle * 1000u;
  sg_init(&gGuard, &gc);
  // The arena first (level 2 only), then the core with its final configuration, then the channel: an open the DSP made already is
  // answered at the registration, and its state must find the core ready.
  const bool arena = mapArena();
  const SsrConfig cfg = {gArena, gArgs.rpcPa, SSR_ARENA_BYTES, gBounce, 1 /* Linux's first client id */, gArgs.bank, gArgs.log,
                         gArgs.rpcFrame ? gArgs.rpcFrame : SSR_FRAME_PAG, gArgs.rpcLadder ? 0u : 1u, gArgs.rpcDeadline * 1000u, gShadow};
  ssr_core_init(gCore, &kRpcOps, &cfg);
  if (gArgs.channel || gArgs.level >= 2) {
    static const Sm8750AdspClient client = {channelState, channelReceive};
    gChannel = sm8750_adsp_channel(PS_GLINK_CHANNEL, 512, 16, 0 /* the DSP opens it */, &client, this);
    note("channel %s: %s", PS_GLINK_CHANNEL, gChannel ? "registered (the DSP's open is answered by ErhaiAdsp)" : "NOT registered (taken or no slot)");
  }
  gPort = sm8750_qrtr_open(PS_QMI_SNS, SM8750_QRTR_ANY, &kSnsClient, const_cast<uint32_t *>(&kSources[0]));
  note("QRTR port for service %#x: %d", PS_QMI_SNS, gPort);
  if (gArgs.level >= 3) {
    gClient = static_cast<ScClient *>(IOMallocZeroData(sizeof(ScClient)));
    if (gClient) sc_init(gClient, &kScOps);
  }
  if (gArgs.level >= 4 && gClient && (gEngine = static_cast<SsEngine *>(IOMallocZeroData(sizeof(SsEngine))))) {
    SsConfig sc;
    ss_defaults(&sc);
    sc.accel_hz = gArgs.accelHz;
    sc.accel_batch_ms = gArgs.accelBatch;
    sc.axes = gArgs.axes;
    ss_init(gEngine, &kSsOps, &sc);
    for (int i = 0; i < SS_STREAMS; ++i) openStreamPort(i);
    setProperty("sm8750-sensors-edge", ps_edge_name(PS_EDGE_NONE));   // the level-4 interface from the start (sensors.md §5)
    setProperty("sm8750-sensors-seq", 0ull, 64);
  } else if (gArgs.level >= 4) {
    note("level 4: no memory for the streams");
  }
  thread_t t = nullptr;
  if (kernel_thread_start(&Sm8750Sensors::mainThread, this, &t) != KERN_SUCCESS) {stage(-1, "no thread"); return true;}
  thread_deallocate(t);
  if (gArgs.level >= 2) {
    if (!arena) {
      note("level %u: no file service: the arena: %s", gArgs.level, gArenaText);
    } else if (gChannel) {
      thread_t r = nullptr;
      if (kernel_thread_start(&Sm8750Sensors::rpcThread, this, &r) == KERN_SUCCESS) thread_deallocate(r);
      else note("no file service thread");
    }
  }
  return true;
}

void Sm8750Sensors::mainThread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-sensors");
  static_cast<Sm8750Sensors *>(self)->run();
}

void Sm8750Sensors::rpcThread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-sensors-rpc");
  static_cast<Sm8750Sensors *>(self)->runRpc();
}

void Sm8750Sensors::publishStatus(const SgDsp &d, const Sm8750AdspHealth &h)
{
  StatusCache &prev = gStatusCache;
  const int force = !prev.valid;
  char line[200];
  snprintf(line, sizeof line, "stage %d up %u fatal %u/%u link %u charger_pd %#x gen %u%s%s", h.stage, h.dsp_up, h.fatal,
           h.fatal_reports, h.link_generation, h.charger_pd, h.charger_generation, h.crash[0] ? " crash: " : "", h.crash);
  if (snt_cache_str(prev.dsp, sizeof prev.dsp, line, force)) setProperty("sm8750-sensors-dsp", line);
  IOLockLock(gGuardLock);
  const int state = gGuard.state, reason = gGuard.reason;
  IOLockUnlock(gGuardLock);
  if (snt_cache_u64(&prev.state, uint64_t(uint32_t(state)), force)) setProperty("sm8750-sensors-guard", sg_state_name(state));
  if (snt_cache_u64(&prev.reason, uint64_t(uint32_t(reason)), force)) setProperty("sm8750-sensors-guard-reason", sg_reason_name(reason));
  const uint32_t channelUp = __atomic_load_n(&gChannelUp, __ATOMIC_ACQUIRE);
  if (snt_cache_u64(&prev.channelUp, uint64_t(channelUp), force)) setProperty("sm8750-sensors-channel", uint64_t(channelUp), 32);
  const uint32_t channelUps = __atomic_load_n(&gChannelUps, __ATOMIC_ACQUIRE);
  if (snt_cache_u64(&prev.channelUps, uint64_t(channelUps), force)) setProperty("sm8750-sensors-channel-ups", uint64_t(channelUps), 32);
  if (gSns.up) snprintf(line, sizeof line, "node %u port %u instance %#x (generation %u)", gSns.node, gSns.port, gSns.instance, gSns.generation);
  else snprintf(line, sizeof line, "not announced (generation %u)", gSns.generation);
  if (snt_cache_str(prev.sns, sizeof prev.sns, line, force)) setProperty("sm8750-sensors-sns", line);
  if (snt_cache_str(prev.pack, sizeof prev.pack, gPackText, force)) setProperty("sm8750-sensors-pack", gPackText);
  if (snt_cache_str(prev.smmu, sizeof prev.smmu, gSmmuText, force)) setProperty("sm8750-sensors-smmu", gSmmuText);
  if (snt_cache_str(prev.arena, sizeof prev.arena, gArenaText, force)) setProperty("sm8750-sensors-arena", gArenaText);
  const SsrStatus &s = gCore->status;   // a snapshot for a line: a torn counter does no harm
  static const char *const releases[] = {"none", "done", "refused", "unanswered", "withheld"};
  char rpc[300];
  snprintf(rpc, sizeof rpc, "stage %d error %d attaches %u frame %s inits %u release %s calls %u opens %u missing %u reads %u refused %u "
           "declined %u bytes %llu%s%s", s.stage, s.error, s.attaches, ssr_frame_name(s.frame), s.inits,
           s.release >= 0 && s.release <= SSR_RELEASE_WITHHELD ? releases[s.release] : "?", s.calls, s.opens, s.missing, s.reads,
           s.refused, s.declined, (unsigned long long)s.bytes, s.note[0] ? " first missing " : "", s.note);
  if (snt_cache_str(prev.rpc, sizeof prev.rpc, rpc, force)) setProperty("sm8750-sensors-rpc", rpc);
  prev.valid = true;
  if (gEngine) {
    const int eforce = !prev.engineValid;
    const SsLight &l = gEngine->light;
    if (snt_cache_u64(&prev.lightRaw, uint64_t(l.raw_bits), eforce)) setProperty("sm8750-sensors-light-raw", uint64_t(l.raw_bits), 32);
    if (snt_cache_u64(&prev.lightSampleValid, uint64_t(l.sample_valid != 0), eforce))
      setProperty("sm8750-sensors-light-sample-valid", bool(l.sample_valid));
    const uint64_t lightStatus = uint64_t(gEngine->ch[SS_LIGHT].sample_status);
    if (snt_cache_u64(&prev.lightStatus, lightStatus, eforce)) setProperty("sm8750-sensors-light-status", lightStatus, 64);
    if (snt_cache_u64(&prev.lightValidSamples, uint64_t(l.samples), eforce))
      setProperty("sm8750-sensors-light-valid-samples", uint64_t(l.samples), 32);
    if (snt_cache_u64(&prev.lightInvalidSamples, uint64_t(l.invalid), eforce))
      setProperty("sm8750-sensors-light-invalid-samples", uint64_t(l.invalid), 32);
    if (snt_cache_u64(&prev.lightSampleMs, l.sample_ms, eforce)) setProperty("sm8750-sensors-light-sample-ms", l.sample_ms, 64);
    if (snt_cache_u64(&prev.lightValidMs, l.valid_ms, eforce)) setProperty("sm8750-sensors-light-valid-ms", l.valid_ms, 64);
    if (snt_cache_u64(&prev.lightConsumer, uint64_t(gEngine->cond.light_consumer != 0), eforce))
      setProperty("sm8750-sensors-light-consumer", bool(gEngine->cond.light_consumer));
    char streamText[SS_STREAMS][320];
    bool streamsChanged = eforce != 0;
    for (int i = 0; i < SS_STREAMS; ++i) {
      ss_status(gEngine, i, streamText[i], sizeof streamText[i]);
      strlcat(streamText[i], "; consumer: ", sizeof streamText[i]);
      strlcat(streamText[i], i == SS_LIGHT ? gLightWhy : gAccelWhy, sizeof streamText[i]);
      if (!streamsChanged && strcmp(prev.streams[i], streamText[i]) != 0) streamsChanged = true;
    }
    if (streamsChanged) {
      bool ok = false;
      if (OSDictionary *streams = OSDictionary::withCapacity(SS_STREAMS)) {
        ok = true;
        for (int i = 0; i < SS_STREAMS; ++i) {
          OSString *v = OSString::withCString(streamText[i]);
          if (!v || !streams->setObject(ss_stream_name(i), v)) {
            ok = false;
            if (v) v->release();
            break;
          }
          v->release();
        }
        if (ok) setProperty("sm8750-sensors-streams", streams);
        streams->release();
      }
      if (!ok) {
        // Retry on the next tick without advancing prev.streams or prev.engineValid on OOM.
        prev.engineValid = false;
        return;
      }
      for (int i = 0; i < SS_STREAMS; ++i)
        snt_cache_str(prev.streams[i], sizeof prev.streams[i], streamText[i], 1);
    }
    prev.engineValid = true;
  }
  (void)d;
}

void Sm8750Sensors::publishTypes()
{
  if (!gClient) return;
  OSDictionary *dict = OSDictionary::withCapacity(SC_TYPES);
  if (!dict) return;
  for (unsigned i = 0; i < SC_TYPES; ++i) {
    const ScSensor &s = gClient->sensor[i];
    char line[160];
    if (!gClient->up) snprintf(line, sizeof line, "service not announced");
    else if (s.lookup != SC_LOOKUP_ANSWERED) snprintf(line, sizeof line, "pending");
    else if (s.lookup_gave_up) snprintf(line, sizeof line, "no answer");
    else if (!s.found) snprintf(line, sizeof line, "none");
    else if (s.attr != SC_ATTR_READ) snprintf(line, sizeof line, "found %u%s, attributes %s", s.found, s.more ? "+" : "",
                                              s.attr == SC_ATTR_GAVE_UP ? "not read" : "pending");
    else {
      const SscAttrs &a = s.attrs;
      const int32_t low = a.rate_count ? sfx_milli(a.rates[0]) / 1000 : 0, high = a.rate_count ? sfx_milli(a.rates[a.rate_count - 1]) / 1000 : 0;
      snprintf(line, sizeof line, "found %u%s: %s (%s), available %d, %s, rates %d-%d Hz", s.found, s.more ? "+" : "", a.name, a.vendor,
               a.available, a.stream_type == SSC_STREAM_ON_CHANGE ? "on change" : a.stream_type == SSC_STREAM_STREAMING ? "streaming" : "other",
               low, high);
    }
    if (OSString *v = OSString::withCString(line)) {
      dict->setObject(sc_type_name[i], v);
      v->release();
    }
  }
  setProperty("sm8750-sensors-types", dict);
  dict->release();
}

void Sm8750Sensors::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  stage(1, "survey: health, the channel, the SNS service, the SMMU entries (loads only), the pack");
  surveySmmu();
  note("arena: %s", gArenaText);
  loadPack();
  stage(2, gArgs.level >= 2 ? "survey done; the file service waits for the guard" : "survey done (level 1: nothing else runs)");
  Sm8750AdspHealth last;
  bzero(&last, sizeof last);
  int lastState = -1;
  uint64_t published = 0;
  bool first = true;
  uint32_t waitMs = gClient ? 250 : 1000;
  if (gEngine) {   // joined once this loop runs, so that a sleep's kOff always finds the thread that acknowledges it
    const IOReturn r = sm8750power::join(this);
    note("streams: joined the power tree (%#x): a system sleep disables them first", r);
  }
  for (;;) {
    waitEvents(&gMainEvents, waitMs);
    const uint64_t t = nowMs();
    Sm8750AdspHealth h;
    sm8750_adsp_health(&h);
    const SgDsp d = sensors_dsp_of(&h);
    IOLockLock(gGuardLock);
    const bool generationChanged = gGuard.started &&
        (d.link_generation != gGuard.link0 || d.charger_ups != gGuard.charger_ups0);
    const int state = sg_observe(&gGuard, &d, t), reason = gGuard.reason;
    IOLockUnlock(gGuardLock);
    if (first || h.stage != last.stage || h.dsp_up != last.dsp_up || h.fatal != last.fatal || h.fatal_reports != last.fatal_reports ||
        h.link_generation != last.link_generation || h.charger_pd != last.charger_pd || h.charger_generation != last.charger_generation ||
        strncmp(h.crash, last.crash, sizeof h.crash)) {
      note("dsp: stage %d up %u fatal %u/%u link %u charger_pd %#x gen %u%s%s%s", h.stage, h.dsp_up, h.fatal, h.fatal_reports,
           h.link_generation, h.charger_pd, h.charger_generation, h.crash[0] ? " crash: " : "", h.crash,
           h.crash[0] && sg_crash_is_sensors(h.crash) ? " (the sensor framework)" : "");
      last = h;
    }
    if (state != lastState) {
      note("guard: %s%s%s", sg_state_name(state), state == SG_OFF ? ": " : "", state == SG_OFF ? sg_reason_name(reason) : "");

      lastState = state;
    }
    if (generationChanged || (state == SG_WAIT && reason != SG_REASON_NONE)) {
      if (gClient) sc_service(gClient, 0, gSns.generation);
      gSns.up = 0;
      for (int i = 0; gEngine && i < SS_STREAMS; ++i) {
        ss_service(gEngine, i, 0, gStreamServer[i].generation);
        gStreamServer[i].up = 0;
      }
    }
    Sm8750QrtrServer s;
    if (state != SG_WAIT && gPort >= 0 && !sm8750_qrtr_server(gPort, &s) && (s.generation != gSns.generation || s.up != gSns.up)) {
      gSns = s;
      note("SNS service %#x: %s node %u port %u instance %#x (generation %u)", PS_QMI_SNS, s.up ? "announced at" : "not announced,", s.node,
           s.port, s.instance, s.generation);
      if (gClient) sc_service(gClient, s.up, s.generation);
    }
    if (gClient) {
      while (gRing->tail != __atomic_load_n(&gRing->head, __ATOMIC_ACQUIRE)) {
        const Packet &p = gRing->slot[gRing->tail % kRing];
        if (!p.source) sc_receive(gClient, p.data, p.length);
        else if (gEngine && p.source <= SS_STREAMS) ss_receive(gEngine, int(p.source) - 1, p.data, p.length);
        __atomic_store_n(&gRing->tail, gRing->tail + 1, __ATOMIC_RELEASE);
      }
      if (state == SG_RUN || state == SG_BACKOFF) sc_tick(gClient);
      if (gTypesDirty) {
        gTypesDirty = 0;
        publishTypes();
        if (sc_settled(gClient)) note("sensor list settled (sm8750-sensors-types)");
      }
    }
    if (gEngine) waitMs = runStreams(t, state, reason, h);
    if (first || t - published >= 1000) {
      publishStatus(d, h);
      published = t;
    }
    first = false;
  }
}

// Level 4, on the main thread after the list: the guard's word, the ports, the list's sensors, the conditions, a sleep under way, then
// the engine's tick. Returns how long the thread may wait: 250 ms while the display is on or a stream is busy (the conditions are
// polled), 1 s at rest with the display off, shorter when the engine has a deadline, 20 ms while a sleep waits for the disables.
uint32_t Sm8750Sensors::runStreams(uint64_t t, int state, int reason, const Sm8750AdspHealth &h)
{
  static bool closedAfterStrike;
  static uint32_t engineAsleep;
  static uint64_t sleepSince, reopenAt;
  const uint32_t asleep = __atomic_load_n(&gAsleep, __ATOMIC_ACQUIRE);
  if (state == SG_OFF && !gEngine->off) ss_off(gEngine);
  if (gEngine->off) {
    stopAlsService();
    // The ports that carried a request are closed (the hub forgets their streams) only while the DSP may still be told: the strike
    // was ours or the charger's restart, the DSP is up without a fatal sign and the charger domain up again.
    const bool tellable = reason == SG_REASON_ERRORS || reason == SG_REASON_FILE_STORM || reason == SG_REASON_DISABLED ||
                          reason == SG_REASON_CHARGER || reason == SG_REASON_FILES;
    if (!closedAfterStrike && tellable && h.version == SM8750_ADSP_HEALTH_VERSION && h.dsp_up && !h.fatal && h.charger_pd == SG_CHARGER_UP) {
      ss_close_all(gEngine);
      closedAfterStrike = true;
    }
    if (__atomic_exchange_n(&gAckDue, 0u, __ATOMIC_ACQ_REL)) acknowledgeSetPowerState();
    return 1000;
  }
  // A port the engine closed (a sleep's wait ran out, a new default sensor) is opened again, never during a sleep.
  for (int i = 0; i < SS_STREAMS; ++i) {
    if (gStreamPort[i] < 0 && !asleep && t >= reopenAt) {
      openStreamPort(i);
      if (gStreamPort[i] < 0) reopenAt = t + 5000;
    }
    Sm8750QrtrServer s;
    if (state != SG_WAIT && gStreamPort[i] >= 0 && !sm8750_qrtr_server(gStreamPort[i], &s) &&
        (s.generation != gStreamServer[i].generation || s.up != gStreamServer[i].up)) {
      gStreamServer[i] = s;
      ss_service(gEngine, i, s.up, s.generation);
    }
  }
  ss_from_list(gEngine, gClient);
  const SsConditions c = readConditions(t);
  ss_conditions(gEngine, &c);
  if (asleep != engineAsleep) {
    engineAsleep = asleep;
    sleepSince = t;
    ss_sleep(gEngine, int(asleep));
    note("streams: %s", asleep ? "system sleep: disabling them" : "awake");
  }
  ss_tick(gEngine);
  syncAlsService();
  if (asleep && __atomic_load_n(&gAckDue, __ATOMIC_ACQUIRE)) {
    const bool idle = ss_idle(gEngine) != 0;
    if (!idle && t - sleepSince < kSleepWaitMs) return 20;
    // Not off in time: their ports are closed (the hub drops a gone client's requests).
    if (!idle) ss_force_off(gEngine);
    note("streams: ready for the sleep after %llu ms%s", (unsigned long long)(t - sleepSince), idle ? "" : " (ports closed)");
    __atomic_store_n(&gAckDue, 0u, __ATOMIC_RELEASE);
    acknowledgeSetPowerState();
  }
  uint32_t wait = c.display != 0 || !ss_idle(gEngine) || !sc_settled(gClient) ? 250 : 1000;
  const uint64_t due = ss_deadline(gEngine);
  if (due && due <= t) wait = 10;
  else if (due && due - t < wait) wait = due - t < 10 ? 10 : uint32_t(due - t);
  return wait;
}

// The power contract (Sm8750PowerContract.h, docs/power.md §4): kOff is acknowledged by the thread once both streams are disabled (at
// most kSleepWaitMs: then the ports of those not off are closed); kOn lets them start again (fresh sessions: the room's light at once).
IOReturn Sm8750Sensors::setPowerState(unsigned long state, IOService *)
{
  if (!gEngine) return kIOPMAckImplied;
  if (state == sm8750power::kOff) {
    if (__atomic_load_n(&gAsleep, __ATOMIC_ACQUIRE)) return kIOPMAckImplied;
    __atomic_store_n(&gAckDue, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gAsleep, 1u, __ATOMIC_RELEASE);
    wake(&gMainEvents, kEvPower);
    return (kSleepWaitMs + 1200) * 1000;   // microseconds: the thread acknowledges within kSleepWaitMs
  }
  __atomic_store_n(&gAsleep, 0u, __ATOMIC_RELEASE);
  wake(&gMainEvents, kEvPower);
  return kIOPMAckImplied;
}

void Sm8750Sensors::runRpc()
{
  // Level 2: a pack first (or sm8750-sensors-nopack=1), then the guard's word before each bring-up call, its strikes after.
  while (__atomic_load_n(&gPackState, __ATOMIC_ACQUIRE) < 0) waitEvents(&gRpcEvents, 1000);
  if (gPackState != SL_OK && !gArgs.nopack) {
    note("file service: not started without a valid pack (%s); sm8750-sensors-nopack=1 serves an empty one", gPackText);
    return;
  }
  stage(3, "the file service: attach when the guard allows, then serve");
  bool parked = false;
  for (;;) {
    const int state = guardState();
    const bool serving = gCore->status.stage >= SsrStListen;
    // Between the attach and the listening the sensor PD may already wait for us: the bring-up goes on without tokens and ends at the
    // guard's strike or the deadline with the session released (SensorsRpc.c), so no PD thread is left waiting into its watchdog.
    if (ssr_core_bringing_up(gCore)) {
      if (state == SG_OFF || ssr_core_overdue(gCore)) {
        ssr_core_abort(gCore, state == SG_OFF ? "the guard is off before the listening" : "the listener was not up within the deadline");
        fileServiceStopped();
        continue;
      }
      if (state == SG_WAIT) {
        waitEvents(&gRpcEvents, 100);
        continue;
      }
    } else if (!serving) {
      if (state == SG_OFF) {
        if (!parked) {
          IOLockLock(gGuardLock);
          const int reason = gGuard.reason;
          IOLockUnlock(gGuardLock);
          note("file service: not attaching (the guard is off: %s)", sg_reason_name(reason));
        }
        parked = true;
        waitEvents(&gRpcEvents, 60000);
        continue;
      }
      if (state != SG_RUN || (gCore->status.stage >= SsrStPack && !guardMayRequest())) {
        waitEvents(&gRpcEvents, 250);
        continue;
      }
    }
    if (gCore->status.stage < 0) {
      if (state != SG_RUN) { waitEvents(&gRpcEvents, 250); continue; }
      if (!ssr_core_retry(gCore) &&
          __atomic_load_n(&gCore->link_changes, __ATOMIC_ACQUIRE) == gCore->seen_changes) {
        waitEvents(&gRpcEvents, 1000);
        continue;
      }
    }
    if (!gCore->attached) {
      Sm8750AdspHealth h;
      sm8750_adsp_health(&h);
      gRpcIdentity = h.version == SM8750_ADSP_HEALTH_VERSION && h.dsp_up && !h.fatal;
      gRpcLink = h.link_generation;
      gRpcCharger = h.charger_generation;
    }
    const uint32_t attaches = gCore->status.attaches;
    if (!ssr_core_step(gCore)) {
      fileServiceStopped();
      continue;
    }
    if (gCore->status.attaches != attaches) guardResult(gCore->status.stage >= SsrStAttach);
  }
}

