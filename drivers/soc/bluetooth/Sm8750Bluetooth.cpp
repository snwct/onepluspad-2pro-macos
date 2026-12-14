// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Sm8750Bluetooth: the WCN7860's Bluetooth side (QUP2 SE6 "UART14" at 0x898000 as a 4-wire UART to the chip, BT_EN on GPIO 3 of
// the pm8550ve "f" PMIC at SPMI SID 5, the PMU's six rails shared with the Wi-Fi driver). Facts and their sources: BtHw.h.
// sm8750-bt=N (nonzero) runs it: a read-only survey of the clocks, pins, SE6, SMMU stream and BT_EN; then power (the PMU lock,
// the shared rails, BT_EN high), the UART (QUP2 votes, SE6 at 115200 8N1 with RTS/CTS, the pins to qup2_se6) and the controller
// (QcaCodec.h: the rampatch and NVM from the tablet's own bluetooth_a, 3.2 Mbit/s, the unit's address), and publishes the POSIX H4
// endpoint that the unmodified BlueTool and bluetoothd use. The first failure leaves everything safe (BtBringup.h safeOff); system
// sleep takes the radio down the same way and the wake brings it back.
// The host's LE Set Event Mask gets LE Data Length Change and LE PHY Update Complete ORed in: bluetoothd's type-zero mask lacks
// both, and its LE link-ready state machine waits for them.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#if __has_include(<new>)
#include <new>
#else
// The kernel has no <new>: XNU's own forward declaration (libkern/c++/safe_allocation.h).
void *operator new(size_t, void *) noexcept;
#endif
#include <Sm8750PowerContract.h>
#define SM8750_WCN_RAILS_KERNEL
#include <Sm8750WcnRails.h>
#include "BtBringup.h"
#include "Address.h"
#include "qbt_transport.h"
#include <sys/errno.h>
#include "BtFirmware.h"
#include "BtRpmh.h"
#include "ErhaiBtHciShim.h"
#include "ErhaiBtUartIrq.h"
#include "GeniUart.h"
#include "HciH4.h"
#include "QcaCodec.h"
#include "SpmiObserver.h"

using namespace sm8750bt;
using sm8750power::Window;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t sm8750_bt_stage = 0;
}

namespace {

struct Args {
  bool enabled;
  uint32_t delay;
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
  gArgs.enabled = bootArg("sm8750-bt", 0) != 0;
  // The Wi-Fi driver reads the same PMIC peripherals over the observer channel without the PMU lock: start after it.
  gArgs.delay = bootArg("sm8750-wifi", 0) >= 1 ? 2 : 0;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[erhai_log::kFormatBufSize];
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (n < 0) line[0] = '\0';
  erhai_log::logLine("Sm8750Bluetooth: ", line);
}

void stage(int32_t value, const char *what)
{
  sm8750_bt_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// Explicit ldr/str, as the other piano kexts.
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// Level 1: GeniUart.h decides which addresses are loaded (host-tested); a page is mapped the first time one of its words is loaded.
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 32;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

uint32_t load(uint64_t pa)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return 0xffffffffu;
  }
  ++gLoads;
  return rd32(va + uintptr_t(pa & 0xfff));
}

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

// ------------------------------------------------------------------------------------------------------------------- SPMI
// The observer channel (reads, SpmiObserver.h) for level 1 and the rails; BT_EN's owner channel (writes) from level 2, mapped only for
// an APID owned by EE 0 and used only for BT_EN's five registers.
struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
Region gCore, gCnfg, gObsv, gChnl;
unsigned gSpmiReads, gPmicWrites, gPmicRefused;

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}
uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
// The observer channel's command word: the read request itself (SpmiObserver.h). No PMIC register is written this way.
void ioWr(void *, Window w, uint32_t offset, uint32_t value)
{
  ++gSpmiReads;
  wr32(windowBase(w) + offset, value);
}
void ioDelay(void *, unsigned us) { IODelay(us); }
const sm8750power::Io gIo = {nullptr, ioRd, ioWr, ioDelay};
sm8750power::Arbiter gArbiter;

bool mapSpmi()
{
  using namespace sm8750power;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes))
    return false;
  if (!gArbiter.v7) gArbiter = spmiArbiter(gIo);
  return gArbiter.v7;
}

struct BtEn {
  bool mapped = false, v7 = false, found = false, read = false;
  int apid = -1;
  uint32_t owner = 0, version = 0, count = 0;
  uint8_t type = 0, subtype = 0, status1 = 0, rtSts = 0;
  uint8_t regs40[7] = {};   // MODE_CTL, DIG_VIN, DIG_PULL, DIG_IN, DIG_OUT_SOURCE, DIG_OUT, EN_CTL
  const char *why = "";
};
BtEn gBtEn;

BtEn readBtEn()
{
  using namespace sm8750power;
  BtEn b;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    b.why = "the arbiter windows do not map";
    return b;
  }
  b.mapped = true;
  const Arbiter a = spmiArbiter(gIo);
  gArbiter = a;
  b.version = a.version;
  b.count = a.count;
  b.v7 = a.v7;
  if (!a.v7) {
    b.why = "not the v7 arbiter layout";
    return b;
  }
  const Apid id = spmiFindApid(gIo, a, kBtEnPpid);
  b.apid = id.apid;
  b.owner = id.owner;
  if (id.apid < 0) {
    b.why = "PPID 0x58a is not in the arbiter's map";
    return b;
  }
  b.found = true;
  uint8_t two[2] = {};
  if (spmiRead(gIo, id.apid, kPgType, two, 2) != ReadResult::ok || spmiRead(gIo, id.apid, kPgStatus1, &b.status1, 1) != ReadResult::ok ||
      spmiRead(gIo, id.apid, kPgRtSts, &b.rtSts, 1) != ReadResult::ok || spmiRead(gIo, id.apid, kPgMode, b.regs40, 7) != ReadResult::ok) {
    b.why = "an observer read failed";
    return b;
  }
  b.type = two[0];
  b.subtype = two[1];
  b.read = true;
  return b;
}

// ------------------------------------------------------------------------------------------------------------- the report
const char *onOff(bool on) { return on ? "on" : "off"; }

void reportClocks(const Clocks &c)
{
  note("GCC QUP2 vote 0x52010 %08x: core %u s-ahb %u m-ahb %u core2x %u s6 %u", c.vote, (c.vote & kVoteCore) != 0,
       (c.vote & kVoteSAhb) != 0, (c.vote & kVoteMAhb) != 0, (c.vote & kVoteCore2x) != 0, (c.vote & kVoteS6) != 0);
  note("GCC branches: m-ahb %08x (%s) s-ahb %08x (%s) core %08x (%s) core2x %08x (%s) s6 %08x (%s): SE6 %s", c.cbcr[kBrMAhb],
       onOff(c.on[kBrMAhb]), c.cbcr[kBrSAhb], onOff(c.on[kBrSAhb]), c.cbcr[kBrCore], onOff(c.on[kBrCore]), c.cbcr[kBrCore2x],
       onOff(c.on[kBrCore2x]), c.cbcr[kBrS6], onOff(c.on[kBrS6]),
       c.seOn ? "clocked (its registers are read)" : "NOT clocked (its registers are not read)");
  note("GCC s6 rcg cmd %08x (%s) cfg %08x m %08x n %08x d %08x: source %u, %u Hz", c.rcgCmd, (c.rcgCmd >> 31) ? "root off" : "root on",
       c.rcgCfg, c.rcgM, c.rcgN, c.rcgD, (c.rcgCfg >> 8) & 7u, c.rcgHz);
  if (!c.dfs) {
    note("GCC s6 DFS off (cmd_dfsr %08x): the clock select chooses from the RCG table (7.3728 .. 128 MHz)", c.dfsCmd);
    return;
  }
  note("GCC s6 DFS on, level %u: %u %u %u %u %u %u %u %u Hz", c.dfsLevel, c.dfsHz[0], c.dfsHz[1], c.dfsHz[2], c.dfsHz[3], c.dfsHz[4],
       c.dfsHz[5], c.dfsHz[6], c.dfsHz[7]);
}

void reportPins(const Pins &p)
{
  for (unsigned i = 0; i < kPinCount; ++i) {
    const PinDecode d = decodePin(p.pin[i].cfg, p.pin[i].io);
    note("pin gpio%u %s: cfg %08x io %08x: function %u pull %s %u mA output %s, in %u out %u%s", kPins[i].gpio, kPins[i].name,
         p.pin[i].cfg, p.pin[i].io, d.function, pullName(d.pull), d.driveMa, d.outputEnable ? "enabled" : "disabled", d.in, d.out,
         pinAsDt(kPins[i], d) ? " (as the DT's state)" : " (not the DT's state)");
  }
}

void reportSe(const Se &s, const Clocks &c)
{
  if (!s.read) {
    note("SE6: not read (%s)", c.seOn ? "?" : "its clocks are off: level 3 votes them first");
    return;
  }
  const FwRevision fw = decodeFwRevision(s.fwRevision);
  const Fifo tx = decodeFifo(s.hwParam0, s.qupVersion), rx = decodeFifo(s.hwParam1, s.qupVersion);
  note("QUP2 version %08x (%u.%u); SE6 firmware revision %08x: protocol %u (%s) version %u; FIFO interface %s; DMA mode %s",
       s.qupVersion, qupMajor(s.qupVersion), qupMinor(s.qupVersion), s.fwRevision, fw.protocol, protocolName(fw.protocol), fw.version,
       (s.ifDisable & kFifoIfDisable) ? "DISABLED (GSI only)" : "on", (s.dmaMode & kDmaModeOn) ? "SE DMA" : "FIFO");
  note("SE6 FIFOs: tx %u x %u bits, rx %u x %u bits; tx status %08x rx status %08x (%u bytes waiting); watermarks tx %u rx %u rfr %u",
       tx.depth, tx.widthBits, rx.depth, rx.widthBits, s.txFifoStatus, s.rxFifoStatus, rxBytes(decodeRxStatus(s.rxFifoStatus)), s.txWm,
       s.rxWm, s.rxRfrWm);
  const SerClk k = decodeSerClk(s.mClk);
  uint32_t levels[16];
  const unsigned n = clockLevels(c, levels, 16);
  const uint32_t src = (s.clkSel & 7u) < n ? levels[s.clkSel & 7u] : 0;
  note("SE6 clock: m %08x s %08x (%s, divider %u), select %u (%u Hz): %u baud at %u samples a bit", s.mClk, s.sClk,
       k.enabled ? "enabled" : "disabled", k.divider, s.clkSel & 7u, src, seBaud(s, src), sampling(s.qupVersion));
  note("SE6 UART: tx trans %08x (parity %s, CTS %s) rx trans %08x word %u/%u stop %u parity %08x/%08x stale %u loopback %08x "
       "io macro %08x manual rfr %08x (%s)",
       s.txTrans, (s.txTrans & kUartTxParityEn) ? "on" : "off", (s.txTrans & kUartCtsMask) ? "ignored" : "honoured", s.rxTrans,
       s.txWordLen, s.rxWordLen, s.txStopBits, s.txParity, s.rxParity, s.rxStale, s.loopback, s.ioMacro, s.manualRfr,
       (s.manualRfr & kRfrManual) ? ((s.manualRfr & kRfrNotReady) ? "RFR held not ready" : "RFR held ready") : "RFR by the engine");
  note("SE6 state: status %08x (main %s, secondary %s) m cmd %08x irq %08x/%08x, s cmd %08x irq %08x/%08x, ios %08x (rx line %u, "
       "cts %s), se irq en %08x, gsi %08x, dma tx %08x rx %08x (rx len %u), cgc %08x output %08x force %08x",
       s.status, (s.status & kMCmdActive) ? "busy" : "idle", (s.status & kSCmdActive) ? "busy" : "idle", s.mCmd0, s.mIrqStatus,
       s.mIrqEn, s.sCmd0, s.sIrqStatus, s.sIrqEn, s.ios, (s.ios & kIosRx) != 0, (s.ios & kIosCts) ? "high (deasserted)" : "low (asserted)",
       s.seIrqEn, s.gsiEventEn, s.dmaTxIrq, s.dmaRxIrq, s.dmaRxLenIn, s.cgc, s.outputCtrl, s.forceDefault);
}

void reportSmmu(const SmmuStream &m)
{
  if (m.error) {
    note("SMMU: %s (idr0 %08x idr1 %08x)", m.error, m.idr0, m.idr1);
    return;
  }
  note("SMMU idr0 %08x idr1 %08x: %u stream-match groups, %u banks, %u pages", m.idr0, m.idr1, m.groups, m.banks, m.pages);
  if (!m.count) {
    note("SMMU stream 0x%03x: no stream-match entry (SE DMA needs one; FIFO mode does not)", kStreamQup2);
    return;
  }
  for (unsigned i = 0; i < m.count; ++i) {
    const SmmuMatch &x = m.found[i];
    const uint32_t type = (x.s2cr >> 16) & 3u;
    note("SMMU stream 0x%03x: group %u smr %08x s2cr %08x: %s", kStreamQup2, x.group, x.smr, x.s2cr,
         type == 1 ? "bypass" : type == 2 ? "fault" : (x.sctlr & 1u) ? "translate (bank with translation on)" : "translate (bank with translation off)");
  }
}

void reportBtEn(const BtEn &b)
{
  if (!b.read) {
    note("BT_EN (pm8550ve-f gpio3, PPID 0x%03x): not read (%s; arbiter %08x, %u APIDs, APID %d)", kBtEnPpid, b.why, b.version, b.count,
         b.apid);
    return;
  }
  const uint8_t mode = b.regs40[0], out = b.regs40[4], en = b.regs40[6];
  const bool lvmv = pgLvMv(b.subtype);
  note("BT_EN (pm8550ve-f gpio3, PPID 0x%03x): APID %d owner EE %u (%s); type %02x subtype %02x (%s) status1 %02x rt_sts %02x",
       kBtEnPpid, b.apid, b.owner, b.owner == 0 ? "the apps processor: level 2 can drive it" : "NOT the apps processor", b.type, b.subtype,
       b.type != kPgTypeGpio ? "not a GPIO" : lvmv ? "LV/MV" : "older GPIO kind", b.status1, b.rtSts);
  note("BT_EN mode %02x (%s) vin %02x pull %02x (%s) dig_in %02x out_src %02x (level %u, function %u) dig_out %02x en %02x (%s)", mode,
       (mode & 3u) == 0 ? "input" : (mode & 3u) == 1 ? "output" : (mode & 3u) == 2 ? "input+output" : "analog", b.regs40[1], b.regs40[2],
       (b.regs40[2] & 7u) == kPgPullNone ? "none" : (b.regs40[2] & 7u) == 4 ? "down" : "up", b.regs40[3], out, (out & kPgOutLevel) != 0,
       out & 0xfu, b.regs40[5], en, (en & kPgEnabled) ? "enabled" : "disabled");
}

// BT_EN's driven level: an enabled LV/MV output's DIG_OUT_SOURCE_CTL bit 7 (-1: not known).
int btEnLevel(const BtEn &b)
{
  if (!b.read || b.type != kPgTypeGpio || !pgLvMv(b.subtype)) return -1;
  if (!(b.regs40[6] & kPgEnabled)) return 0;
  if ((b.regs40[0] & 3u) == 0) return -1;
  return (b.regs40[4] & kPgOutLevel) ? 1 : 0;
}

// The protocol code, linked into this kext, on canned data (no hardware): the request's bytes, a version reply, the file names.
H4Decoder gDecoder;   // a 1 KiB buffer: a global, constant-initialised, not on the kernel stack
bool codecSelfCheck(char *line, size_t size)
{
  uint8_t f[8];
  const size_t n = cmdEdl(f, sizeof f, kEdlVersion);
  const uint8_t reply[] = {kH4Event, 0x0e, 18, 0x01, 0x00, 0xfc, 0x00, 0x19, 0x00, 0x13, 0x00, 0x00, 0x00, 0x01, 0x00,
                           0x00, 0x02, 0x00, 0x02, 0x21, 0x40};
  H4Decoder &dec = gDecoder;
  dec.reset();
  CommandComplete cc;
  QcaVersion v;
  bool ok = false;
  dec.feed(reply, sizeof reply, [&](uint8_t type, const uint8_t *p, size_t len) {
    if (p && type == kH4Event) ok = parseCommandComplete(p, len, cc) && parseVersion(cc, v);
  });
  char fw[24], nvm[24];
  ok = ok && n == 5 && v.romCode == kStockRom && rampatchName(fw, sizeof fw, v.romCode) && nvmName(nvm, sizeof nvm, v.romCode, 0x2e);
  snprintf(line, size, "version request %02x %02x %02x %02x %02x, a canned reply decoded (rom 0x%02x, %s, %s): %s", f[0], f[1], f[2],
           f[3], f[4], v.romCode, ok ? fw : "-", ok ? nvm : "-", ok ? "ok" : "FAILED");
  return ok;
}

// ================================================================================== levels 2 and up: the windows and the writes
// Each block one window (level 1's page-at-a-time loads stay for the survey). hwRead/hwWrite refuse an offset outside the window.
struct WindowMap {
  const char *name;
  IOMemoryMap *map;
  uintptr_t va;
};
WindowMap gWin[kWinCount] = {{"gcc", nullptr, 0}, {"tlmm", nullptr, 0}, {"se6", nullptr, 0}, {"qup2", nullptr, 0}};

bool mapWindows()
{
  for (unsigned i = 0; i < kWinCount; ++i) {
    if (gWin[i].va) continue;
    IODeviceMemory *m = IODeviceMemory::withRange(kWinBase[i], kWinBytes[i]);
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!map) {
      note("cannot map the %s window (%#llx + %#llx)", gWin[i].name, (unsigned long long)kWinBase[i], (unsigned long long)kWinBytes[i]);
      return false;
    }
    gWin[i].map = map;
    gWin[i].va = uintptr_t(map->getVirtualAddress());
  }
  return true;
}

// Every write kind is logged once with what it is; a repeat of the same kind is counted. The TX FIFO's words are never logged
// (they carry level 4's traffic, the unit's address among it).
unsigned gWrites, gBadAccess;
const char *gSeen[96];
unsigned gSeenCount, gSeenRepeats[96];

uint32_t hwRead(void *, unsigned win, uint32_t off)
{
  if (win >= kWinCount || !gWin[win].va || (off & 3) || off + 4 > kWinBytes[win]) {
    ++gBadAccess;
    return 0xffffffffu;
  }
  return rd32(gWin[win].va + off);
}

void hwWrite(void *, unsigned win, uint32_t off, uint32_t value, const char *what)
{
  if (win >= kWinCount || !gWin[win].va || (off & 3) || off + 4 > kWinBytes[win]) {
    ++gBadAccess;
    note("refused a write outside the %s window: +%#x (%s)", win < kWinCount ? gWin[win].name : "?", off, what);
    return;
  }
  wr32(gWin[win].va + off, value);
  dsb();
  ++gWrites;
  for (unsigned i = 0; i < gSeenCount; ++i)
    if (gSeen[i] == what) {
      ++gSeenRepeats[i];
      return;
    }
  if (gSeenCount < 96) {
    gSeen[gSeenCount] = what;
    gSeenRepeats[gSeenCount++] = 0;
  }
  if (win == kWinSe && off == kTxFifo) note("write se6+%#x: %s (values not logged)", off, what);
  else note("write %s+%#x = %08x: %s", gWin[win].name, off, value, what);
}

unsigned gWritesBefore, gKindsBefore;
void writeSummary(const char *level)
{
  char line[360];
  size_t n = 0;
  for (unsigned i = gKindsBefore; i < gSeenCount && n + 48 < sizeof line; ++i)
    if (gSeenRepeats[i]) n += size_t(snprintf(line + n, sizeof line - n, "%s%s x%u", n ? ", " : "", gSeen[i], gSeenRepeats[i] + 1));
  note("%s: %u writes (%u kinds, %u refused accesses in all)%s%s", level, gWrites - gWritesBefore, gSeenCount - gKindsBefore,
       gBadAccess, n ? "; repeated: " : "", n ? line : "");
  gWritesBefore = gWrites;
  gKindsBefore = gSeenCount;
}

void hwUdelay(void *, unsigned us) { IODelay(us); }
void hwMsleep(void *, unsigned ms) { IOSleep(ms); }
uint64_t hwNow(void *) { return nowUs(); }
void hwStep(void *, int step, const char *what)
{
  sm8750_bt_stage = step;
  note("step %d: %s", step, what);
}

// ---- Sm8750Gpu's lock words (Sm8750Rpmh.h, Sm8750GpuPower.c; Sm8750Gpu is listed before this kext and named as a library in
// Sm8750Bluetooth.json, so the KC linker resolves both to A830's single copy, as for Sm8750Wifi, ErhaiTouch, ErhaiKeyboard).
extern "C" {
extern volatile uint32_t sm8750_gcc_vote_owner;
extern volatile uint32_t sm8750_rpmh_drv2_owner;
struct sm8750_rpmh_cmd { uint32_t addr; uint32_t data; uint32_t wait; };
int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);
}
constexpr uint32_t kTag = Sm8750WcnTagBt;   // "BTH1" in every lock word
constexpr unsigned kLockStepUs = 10;

bool lockAcquire(volatile uint32_t *word, uint32_t *waits, unsigned steps)
{
  for (uint32_t n = 0;; ++n) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(word, &expected, kTag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      *waits = n;
      return true;
    }
    if (n >= steps) {
      *waits = n;
      return false;
    }
    IODelay(kLockStepUs);
  }
}
void lockRelease(volatile uint32_t *word)
{
  uint32_t expected = kTag;
  __atomic_compare_exchange_n(word, &expected, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

// The QUP2 vote word is read-modify-written under A830's lock word (ErhaiTouch's protocol: 10 us steps, at most 50 ms; a holder that
// keeps it longer is reported and the update goes ahead, as bits are only ever set by it, and withdrawn only when they were ours).
bool gVoteLocked;
int hwVoteLock(void *, int take)
{
  if (!take) {
    if (gVoteLocked) lockRelease(&sm8750_gcc_vote_owner);
    gVoteLocked = false;
    return 0;
  }
  uint32_t waits = 0;
  gVoteLocked = lockAcquire(&sm8750_gcc_vote_owner, &waits, 5000);
  if (!gVoteLocked)
    note("GCC vote lock held by %#x for 50 ms: the vote word is updated anyway", __atomic_load_n(&sm8750_gcc_vote_owner, __ATOMIC_ACQUIRE));
  else if (waits)
    note("GCC vote lock taken after %u waits of %u us", waits, kLockStepUs);
  return 0;
}

// ---- the rails: cmd-db for the six resources, one VRM transaction on apps DRV-2 under the DRV-2 lock (BtRpmh.h), the regulators over
// the observer channel. Wrapped by the shared helper (Sm8750WcnRails.h), whose words are Sm8750Gpu's.
uint32_t gRailAddress[SM8750_WCN_VOTED_RAILS];
bool gCmdDbRead;

bool readCmdDb()
{
  if (gCmdDbRead) return true;
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
  IODeviceMemory *m = copy ? IODeviceMemory::withRange(kCmdDb, kCmdDbBytes) : nullptr;
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) {
    if (copy) IOFreeData(copy, kCmdDbBytes);
    note("cmd-db: cannot map %#llx or allocate its copy", (unsigned long long)kCmdDb);
    return false;
  }
  const uintptr_t va = uintptr_t(map->getVirtualAddress());
  for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
    const uint32_t w = rd32(va + i);
    memcpy(copy + i, &w, 4);
  }
  map->release();
  char line[300];
  size_t n = 0;
  bool all = true;
  for (unsigned i = 0; i < SM8750_WCN_VOTED_RAILS && n < sizeof line; ++i) {
    const char *name = sm8750_wcn_rail_table[i].cmd_db;
    const int rc = sm8750_rpmh::cmdDbFind(copy, kCmdDbBytes, name, &gRailAddress[i]);
    if (rc) gRailAddress[i] = 0;
    all = all && !rc;
    n += size_t(rc ? snprintf(line + n, sizeof line - n, "%s%s none (%d)", i ? ", " : "", name, rc)
                   : snprintf(line + n, sizeof line - n, "%s%s %#x", i ? ", " : "", name, gRailAddress[i]));
  }
  IOFreeData(copy, kCmdDbBytes);
  note("cmd-db: %s", line);
  gCmdDbRead = true;
  return all;
}

int wcnVrm(void *, const char *resource, const Sm8750WcnVrmCmd *cmds, unsigned count)
{
  for (unsigned i = 0; i < count; ++i) {
    if (cmds[i].reg != Sm8750WcnVrmVoltage && cmds[i].reg != Sm8750WcnVrmEnable && cmds[i].reg != Sm8750WcnVrmMode) return -22;
    if (cmds[i].reg == Sm8750WcnVrmEnable && cmds[i].value != 1) {
      note("VRM %s: cannot withdraw a shared DRV enable vote", resource);
      return -45;
    }
  }
  uint32_t base = 0;
  for (unsigned i = 0; i < SM8750_WCN_VOTED_RAILS; ++i)
    if (!strncmp(sm8750_wcn_rail_table[i].cmd_db, resource, 8)) base = gRailAddress[i];
  if (!base || !count || count > 3) {
    note("rsc: %s: no RPMh resource of that name (or invalid count %u), nothing sent", resource, count);
    return -19;
  }
  struct sm8750_rpmh_cmd batch[3];
  for (unsigned i = 0; i < count; ++i) batch[i] = {base + cmds[i].reg, cmds[i].value, 1u};
  const int kr = sm8750_rpmh_write_batch(0u, batch, count);
  const int rc = kr == 0 ? 0 : kr == 6 ? -16 : kr == 49 ? -60 : -5;
  note("rsc: %s (%#x): %u commands via sm8750_rpmh_write_batch %s (kr %d)", resource, base, count,
       rc == 0 ? "completed" : rc == -16 ? "NOT sent (busy)" : "NOT completed", kr);
  return rc;
}

int wcnPmic(void *, uint16_t ppid, uint8_t *status, uint8_t *enable, uint8_t *mode, uint16_t *millivolts)
{
  using namespace sm8750power;
  if (!mapSpmi()) return -19;
  const Apid found = spmiFindApid(gIo, gArbiter, ppid);
  if (found.apid < 0) return -19;
  uint8_t regs[7] = {};
  if (spmiRead(gIo, found.apid, 0x08, status, 1) != ReadResult::ok) return -5;
  if (spmiRead(gIo, found.apid, 0x40, regs, 7) != ReadResult::ok) return -5;
  *millivolts = uint16_t(uint16_t(regs[0]) | uint16_t(regs[1]) << 8);
  *mode = regs[5];
  *enable = regs[6];
  return 0;
}

int wcnPmicType(void *, uint16_t ppid, uint8_t *type)
{
  using namespace sm8750power;
  if (!mapSpmi()) return -19;
  const Apid found = spmiFindApid(gIo, gArbiter, ppid);
  if (found.apid < 0) return -19;
  return spmiRead(gIo, found.apid, 0x04, type, 1) == ReadResult::ok ? 0 : -5;
}

SM8750_WCN_KERNEL_RAILS(gWcn, Sm8750WcnTagBt, "Sm8750Bluetooth", wcnVrm, wcnPmic, wcnPmicType);

int hwPmuLock(void *, int take) { return sm8750_wcn_pmu_lock(&gWcn.rails, take); }
int hwRailsGet(void *)
{
  gWcn.rails.blind = 0;   // shared rail changes require a valid PMIC reading
  if (!readCmdDb()) note("rails: not every resource is known; the helper refuses what it cannot vote");
  return sm8750_wcn_rails_get(&gWcn.rails, SM8750_WCN_BT);
}
// An unpatched Sm8750Wifi votes the rails without the helper and is no owner in its word: while
// sm8750-wifi>=2 runs in this boot, nothing is withdrawn.
unsigned hwRailsPut(void *, bool release)
{
  const bool wifiAlone = bootArg("sm8750-wifi", 0) >= 2 && !(sm8750_wcn_rails_owners(&gWcn.rails) & SM8750_WCN_WLAN);
  return sm8750_wcn_rails_put(&gWcn.rails, SM8750_WCN_BT | (release && !wifiAlone ? unsigned(SM8750_WCN_RELEASE) : 0u));
}

// ---- BT_EN over SPMI: the observer channel for reads, its owner channel (EE 0 only) for the five registers of BtHw.h.
int hwBtEnInfo(void *, BtEnInfo *out)
{
  if (!gBtEn.read) gBtEn = readBtEn();
  if (!gBtEn.found) return -19;
  out->apid = gBtEn.apid;
  out->owner = gBtEn.owner;
  out->type = gBtEn.type;
  out->subtype = gBtEn.subtype;
  return gBtEn.read ? 0 : -5;
}

int hwPmicRead(void *, uint8_t reg, uint8_t *value, unsigned bytes)
{
  using namespace sm8750power;
  if (!gBtEn.found || !mapSpmi()) return -19;
  return spmiRead(gIo, gBtEn.apid, reg, value, bytes) == ReadResult::ok ? 0 : -5;
}

int hwPmicWrite(void *, uint8_t reg, uint8_t value)
{
  const bool allowed = reg == kPgMode || reg == kPgVin || reg == kPgPull || reg == kPgOutSrc || reg == kPgEn;
  if (!allowed || !gBtEn.found || gBtEn.owner != 0) {
    ++gPmicRefused;
    note("pmic: refused a write of BT_EN register %#04x (%s)", reg, !allowed ? "not one of its five" : "not owned by EE 0");
    return -13;
  }
  if (!mapRegion(gChnl, kSpmiChnls + uint64_t(kChnlStride) * uint32_t(gBtEn.apid), kChnlBytes)) return -14;
  // The transaction is Sm8750Spmi.h's, under the SPMI lock every kext shares (mapped above: nothing inside the hold maps or logs).
  const uintptr_t va = gChnl.va;
  uint32_t st = 0;
  const sm8750spmi::Result r = sm8750spmi::write([va](uint32_t off) { return rd32(va + off); },
                                               [va](uint32_t off, uint32_t v) {
                                                 wr32(va + off, v);
                                                 if (off == sm8750spmi::kCmd) dsb();
                                               },
                                               [](unsigned us) { IODelay(us); }, reg, &value, 1, &st);
  ++gPmicWrites;
  const bool ok = r == sm8750spmi::Result::ok;
  note("pmic write BT_EN %#04x = %02x: status %08x (%s)", reg, value, st, ok ? "done" : (st & 1u) ? "FAILED/denied" : "timed out");
  return ok ? 0 : -5;
}

volatile bool gAbort;
bool hwCancelled(void *) { return __atomic_load_n(&gAbort, __ATOMIC_ACQUIRE); }

const Hw gHw = {nullptr, hwRead, hwWrite, hwUdelay, hwMsleep, hwNow, hwVoteLock, hwPmuLock, hwRailsGet, hwRailsPut,
                hwBtEnInfo, hwPmicRead, hwPmicWrite, hwCancelled, hwStep};

// ---- level 4's files: the partition opened once, a file read whole into memory once (the rampatch is 227 KiB) and sent from there.
struct FwCache {
  char name[24];
  uint8_t *data;
  uint32_t bytes;
};
FwCache gFw;

void fwDrop()
{
  if (gFw.data) IOFreeData(gFw.data, gFw.bytes);
  gFw = {};
}
int fwSize(void *, const char *name, uint32_t *bytes)
{
  const int rc = sm8750_bt_firmware_stat(name, bytes);
  note("firmware: %s %s", name, rc ? "not on the partition" : "found");
  return rc;
}
int fwRead(void *, const char *name, uint32_t offset, uint8_t *to, uint32_t n)
{
  if (strncmp(gFw.name, name, sizeof gFw.name)) {
    fwDrop();
    uint32_t bytes = 0;
    if (sm8750_bt_firmware_stat(name, &bytes) || !bytes || bytes > kFirmwareMaxBytes) return Sm8750BtFwRange;
    uint8_t *data = static_cast<uint8_t *>(IOMallocData(bytes));
    if (!data) return Sm8750BtFwNoMemory;
    const uint64_t t0 = nowUs();
    if (sm8750_bt_firmware_read(name, 0, data, bytes)) {
      IOFreeData(data, bytes);
      return Sm8750BtFwReadError;
    }
    gFw.data = data;
    gFw.bytes = bytes;
    strlcpy(gFw.name, name, sizeof gFw.name);
    note("firmware: image/%s, %u bytes, read in %llu ms (held in memory while it is sent)", name, bytes,
         (unsigned long long)((nowUs() - t0) / 1000));
  }
  if (uint64_t(offset) + n > gFw.bytes) return Sm8750BtFwRange;
  memcpy(to, gFw.data + offset, n);
  return 0;
}
const FwIo gFwIo = {nullptr, fwSize, fwRead};

// ---- the unit's address: /arm-io/sm8750-bt bt-address in the locally built ADT (private; never logged).
uint8_t gAddress[6];
bool readAddress()
{
  IORegistryEntry *e = IORegistryEntry::fromPath(kAddressNode, gIODTPlane);
  OSData *d = e ? OSDynamicCast(OSData, e->getProperty(kAddressProperty)) : nullptr;
  const bool copied = d && d->getLength() == 6;
  if (copied) memcpy(gAddress, d->getBytesNoCopy(), 6);
  if (e) e->release();
  if (copied && addressValid(gAddress)) return true;
  e = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  d = e ? OSDynamicCast(OSData, e->getProperty("unique-chip-id")) : nullptr;
  const bool ok = d && deriveAddress(static_cast<const uint8_t *>(d->getBytesNoCopy()), d->getLength(), gAddress);
  if (e) e->release();
  return ok;
}

Bringup gB;   // the port's buffers (3 KiB): a global, not on the kernel stack
uint8_t gNvm[kNvmMaxBytes];

Options bringupOptions(unsigned level, bool haveAddress)
{
  Options o;
  o.level = level;
  o.release = false;   // APPS DRV-2 shares rail votes with consumers outside the WCN PMU
  o.setup.operBaud = kOperBaud;
  o.setup.peri = true;
  o.setup.resetFirst = true;
  o.setup.ibs = 0;     // in-band sleep is no byte protocol the Apple H4 client speaks
  o.setup.deepSleep = 0;
  o.setup.address = haveAddress ? gAddress : nullptr;
  return o;
}

// ------------------------------------------------------------------------------------------------------ the levels' reports
void reportPower(const PowerState &s)
{
  const Sm8750WcnRails &w = gWcn.rails;
  if (w.step == Sm8750WcnStepVerify && !w.error) {
    note("rails: up already (state %#x): every rail read back enabled, nothing sent", sm8750_wcn_rails_owners(&w));
  } else {
    for (unsigned i = 0; i < SM8750_WCN_RAIL_COUNT; ++i) {
      const Sm8750WcnRail &t = sm8750_wcn_rail_table[i];
      const Sm8750WcnRailRecord &r = w.rail[i];
      if (!t.order) {
        note("rail %s %s (%s) ppid %03x: %u mV en %02x -> %u mV en %02x; never voted", t.supply, t.regulator, t.cmd_db, r.ppid,
             r.millivolts, r.enable, r.millivolts_after, r.enable_after);
        continue;
      }
      note("rail %s %s (%s) ppid %03x: before %s %u mV mode %02x en %02x -> sent mode 7%s%s -> after %s %u mV en %02x (rc %d)%s",
           t.supply, t.regulator, t.cmd_db, r.ppid, r.read ? "read" : "unread", r.millivolts, r.mode, r.enable,
           r.voted ? ", voltage" : " (voltage kept)", r.sent_enable ? ", enable" : "", r.read_after ? "read" : "unread",
           r.millivolts_after, r.enable_after, r.rc, r.added ? " (enabled by this vote)" : "");
    }
  }
  note("rails: step %d error %d (%s); state %#x, PMU lock %#x; %u lock waits, max %u ms", w.step, w.error,
       w.error == Sm8750WcnRailRead ? "a rail could not be read" : w.error == Sm8750WcnRailVote ? "a vote was refused"
       : w.error == Sm8750WcnRailDropped ? "a rail came back lower" : w.error == Sm8750WcnBusy ? "the PMU lock stayed held" : "ok",
       sm8750_wcn_load(&sm8750_wcn_rails_state), sm8750_wcn_load(&sm8750_wcn_pmu_owner), w.contended, w.max_wait_ms);
  if (s.bten.apid >= 0)
    note("BT_EN APID %d owner EE %u type %02x subtype %02x: before mode %02x vin %02x pull %02x out_src %02x en %02x (%s%s) -> "
         "out_src %02x en %02x; %u PMIC writes%s",
         s.bten.apid, s.bten.owner, s.bten.type, s.bten.subtype, s.regs[0], s.regs[1], s.regs[2], s.regs[4], s.regs[6],
         s.configured ? "the DT's state" : "not the DT's state", s.wasHigh ? ", found high: low 100 ms first" : "", s.after[4],
         s.after[6], s.pmicWrites, s.failedReg ? ", one did not read back" : "");
  if (s.failedReg) note("BT_EN: register %#04x written %02x, read %02x", s.failedReg, s.failedWant, s.failedRead);
  if (!s.error)
    note("level 2: done: rails up (state %#x), BT_EN %s, WLAN_EN out %u (not ours)", sm8750_wcn_load(&sm8750_wcn_rails_state),
         s.high ? "high" : "low", (s.wlanEnIo >> 1) & 1u);
}

void reportUart(const UartState &u, const Port &p)
{
  note("level 3: GCC QUP2 votes %08x -> %08x (added %08x); branches m-ahb %08x s-ahb %08x core %08x core2x %08x s6 %08x after %u polls",
       u.voteBefore, u.voteAfter, u.added, u.cbcr[kBrMAhb], u.cbcr[kBrSAhb], u.cbcr[kBrCore], u.cbcr[kBrCore2x], u.cbcr[kBrS6],
       u.branchPolls);
  if (u.step == -kStepClocks) return;
  const FwRevision fw = decodeFwRevision(u.fwRevision);
  note("level 3: QUP2 version %08x; SE6 firmware %08x (protocol %u: %s); FIFO interface %s; FIFOs tx %u rx %u words of %u bits",
       u.qupVersion, u.fwRevision, fw.protocol, protocolName(fw.protocol), (u.ifDisable & kFifoIfDisable) ? "OFF" : "on", u.tx.depth,
       u.rx.depth, u.tx.widthBits);
  if (u.step == -kStepSeCheck) return;
  if (u.dfs)
    note("level 3: SE6 source: DFS on (cmd_dfsr %08x), level %u (%u Hz); the RCG is not written", u.dfsCmd, u.clock.level,
         u.clock.sourceHz);
  else
    note("level 3: SE6 source: RCG %u Hz -> %u Hz (cfg %08x -> %08x, update after %u polls)", u.rcgHzBefore, u.clock.sourceHz,
         u.rcgCfgBefore, u.rcgCfgAfter, u.rcgPolls);
  note("level 3: serial clock %u Hz / %u / %u = %u baud (%d ppm); %u set-up writes", u.clock.sourceHz, u.clock.divider,
       u.clock.sampling, u.clock.baud, u.clock.errorPpm, u.planWrites);
  if (u.pinsMuxed || u.step == kStepPins)
    note("level 3: pins gpio24 %08x gpio25 %08x gpio26 %08x gpio27 %08x; IOS %08x (rx line %u, cts %s); %u bytes drained", u.pinCfg[0],
         u.pinCfg[1], u.pinCfg[2], u.pinCfg[3], u.ios, (u.ios & kIosRx) != 0, (u.ios & kIosCts) ? "high: the controller is not ready"
                                                                                                 : "low: the controller is ready",
         u.drained);
  if (!u.error) note("level 3: done: UART at %u baud 8N1, RTS/CTS, polled FIFO (tx %u, rx %u words)", p.baud, p.txDepth, p.rxDepth);
}

void reportSetup(const SetupResult &r, const Port &p, bool haveAddress)
{
  note("level 4: version product %08x patch %04x rom %04x soc %08x (rom code 0x%02x); first reset %s", r.version.product,
       r.version.patch, r.version.rom, r.version.soc, r.version.romCode,
       r.reset0 == kSetupOk ? (r.reset0Status ? "answered with an error status" : "answered")
                                                         : setupErrorName(r.reset0));
  if (r.step < 0 && -r.step <= kStepVersion) return;
  note("level 4: %u bit/s%s; rampatch %s (%u bytes, %u segments, %s mode %u); board id %04x%s; NVM %s (%u bytes, %u segments, %u tags, "
       "hci %02x -> %02x, baud %02x -> %02x, sleep %02x -> %02x); %u acknowledgements, %u other events",
       r.baud, r.versionAtSpeed.soc ? " (the version read again there)" : "", r.rampatch, r.rampatchPlan.bytes, r.rampatchPlan.segments,
       r.rampatchPlan.kind == FwKind::elf ? "ELF" : "TLV", r.rampatchPlan.mode, r.boardId, r.boardIdRead ? "" : " (not read)",
       r.nvm[0] ? r.nvm : "-", r.nvmPlan.bytes, r.nvmPlan.segments, r.nvmInfo.tags, r.nvmInfo.hciBefore, r.nvmInfo.hciAfter,
       r.nvmInfo.baudBefore, r.nvmInfo.baudAfter, r.nvmInfo.sleepBefore, r.nvmInfo.sleepAfter, r.acks, r.unmatched);
  if (r.build[0]) note("level 4: build \"%s\"", r.build);
  if (r.addressRead)
    note("level 4: address: the controller started with %s; %s", r.addressIsNvmDefault ? "its NVM's default" : "another address",
         !haveAddress ? "no private address in this ADT (/arm-io/sm8750-bt): it stays (a host stack would see it unconfigured)"
         : r.addressSet ? (r.addressRewritten ? "the unit's own set and read back, lost by the reset, written again"
                                              : r.addressKept ? "the unit's own set and read back, kept over the reset"
                                                              : "the unit's own set and read back")
                        : "the unit's own NOT set");
  if (r.step == kStepLocalVersion && !r.error)
    note("level 4: HCI %u revision %04x, LMP %u subversion %04x, manufacturer %04x (%s)", r.local.hci, r.local.hciRevision, r.local.lmp,
         r.local.lmpSubversion, r.local.manufacturer, r.local.manufacturer == kManufacturerQualcomm ? "Qualcomm" : "NOT Qualcomm");
  note("uart: %llu bytes sent, %llu received, %u TX timeouts, %u cancels, %u aborts, %u IBS bytes, %u packets dropped", p.txBytes,
       p.rxBytes, p.txTimeouts, p.cancels, p.aborts, p.ibs, p.droppedPackets);
  if (r.error)
    note("level 4: FAILED at step %d (%s; last opcode %04x status %02x hardware error %02x)", -r.step, setupErrorName(r.error),
         r.lastOpcode, r.lastStatus, r.hardwareError);
  else if (!r.error)
    note("level 4: done: the controller is set up at %u bit/s and idle (no host stack yet)",
         r.baud);
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class Sm8750Bluetooth : public IOService {
  OSDeclareDefaultStructors(Sm8750Bluetooth)
  void run();
  void survey();
  void levels();
  bool publishRadio();
  void transportResult();
  void pump();
  void linkEvent(const uint8_t *event, size_t bytes);
  static void transportWake(void *);
  static int transportPower(void *, bool);
  static void thread(void *self, wait_result_t);
  IOLock *fLock = nullptr;
  bool fWant = false, fSuspended = false, fUartSuspended = false, fJoined = false;
  unsigned fRuns = 0;
  bool fTransport = false, fPowerRequest = false;
  int fBootError = EAGAIN;
  IOService *fRadio = nullptr;
  uint64_t fNextStats = 0;
  uint64_t fTxPackets = 0, fRxPackets = 0, fCompletions = 0, fLeReports = 0, fShimRxDelivered = 0;
  // The LE link's events (bt-lemask1): connections (LE [Enhanced] Connection Complete), Data Length Change, PHY Update Complete,
  // Disconnection Complete; the first few are logged with status/handle/reason only (never an address).
  uint64_t fLeConnections = 0, fLeLengthChanges = 0, fLePhyUpdates = 0, fDisconnections = 0, fLinkEventsLogged = 0;
  H4Decoder fRxDecoder;
  ErhaiBtHciShim *fShim = nullptr;
  ErhaiBtUartIrq fUartIrq;
  bool fSessionActive = false;
  size_t fObserved = 0;

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  void systemWillShutdown(IOOptionBits specifier) override;
  void quiesce(const char *why);
  void tearDownRadio(int err);
};

OSDefineMetaClassAndStructors(Sm8750Bluetooth, IOService)

IOService *Sm8750Bluetooth::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.enabled || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750Bluetooth::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: delay=%u (WCN7860 Bluetooth on QUP2 SE6 %#llx \"UART14\", SPI %u, BT_EN PPID 0x%03x)", gArgs.delay,
       (unsigned long long)kSe6, kSpiUart14, kBtEnPpid);
  fLock = IOLockAlloc();
  if (!fLock || !fUartIrq.init(fLock, &fWant)) {
    stage(-1, "no lock");
    return true;
  }
  {
    void *shimMem = IOMallocZeroData(sizeof(ErhaiBtHciShim));
    if (!shimMem) {
      stage(-1, "no HCI shim buffer");
      return true;
    }
    fShim = ::new (shimMem) ErhaiBtHciShim();
    fShim->resetController();
    if (!publishRadio()) {
      stage(-500, "bt-path1: no valid address or bluetooth service; the H4 endpoint stays absent");
      return true;
    }
    const qbt_transport_ops ops = {this, transportWake, transportPower};
    const int error = qbt_transport_init(&ops);
    if (error) {
      note("bt-path1: transport initialization failed (%d)", error);
      return true;
    }
    fTransport = true;
    publishResource("Sm8750BluetoothStack", this);
    note("bt-path1: bluetooth service published, address present, POSIX H4 endpoint requested at 3200000");
  }
  fJoined = sm8750power::join(this) == kIOReturnSuccess;   // kOff takes the radio down before a sleep
  thread_t t = nullptr;
  if (kernel_thread_start(&Sm8750Bluetooth::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    fBootError = ENOMEM;
    if (fTransport) transportResult();
    return true;
  }
  thread_deallocate(t);
  return true;
}

void Sm8750Bluetooth::stop(IOService *provider)
{
  fUartIrq.destroy();
  if (fTransport) qbt_transport_unregister_sysctls();
  if (fShim) {
    fShim->~ErhaiBtHciShim();
    IOFreeData(fShim, sizeof(ErhaiBtHciShim));
    fShim = nullptr;
  }
  IOService::stop(provider);
}

void Sm8750Bluetooth::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-bt");
  static_cast<Sm8750Bluetooth *>(self)->run();
}

// The service's name is the actual IOServiceNameMatching contract in 26C5035r.
// Its three wire properties are OSData, not OSNumber or formatted address text.
bool Sm8750Bluetooth::publishRadio()
{
  if (!readAddress()) return false;
  IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  uint32_t encoding = 3, baud = kOperBaud;
  bool ok = node && chosen && node->setProperty("local-mac-address", gAddress, 6) &&
            chosen->setProperty("mac-address-bluetooth0", gAddress, 6);
  if (node) {
    ok = ok && node->setProperty("transport-encoding", &encoding, sizeof encoding) &&
               node->setProperty("transport-speed", &baud, sizeof baud);
    node->release();
  }
  if (chosen) chosen->release();
  if (!ok) return false;
  IOService *radio = new IOService;
  if (!radio) return false;
  if (!radio->init()) { radio->release(); return false; }
  radio->setName("bluetooth");
  ok = radio->setProperty("device_type", "bluetooth") &&
       radio->setProperty("transport-encoding", &encoding, sizeof encoding) &&
       radio->setProperty("transport-speed", &baud, sizeof baud) &&
       radio->setProperty("local-mac-address", gAddress, 6);
  if (!ok || !radio->attach(IOService::getPlatform())) { radio->release(); return false; }
  fRadio = radio;
  radio->registerService();
  return true;
}

void Sm8750Bluetooth::transportWake(void *context)
{
  static_cast<Sm8750Bluetooth *>(context)->fUartIrq.kick();
}

int Sm8750Bluetooth::transportPower(void *context, bool enabled)
{
  Sm8750Bluetooth *self = static_cast<Sm8750Bluetooth *>(context);
  if (!enabled) return ENOTSUP;
  IOLockLock(self->fLock);
  if (self->fSuspended) { IOLockUnlock(self->fLock); return ENETDOWN; }
  // Re-run hardware bring-up when a previous bring-up or runtime TX failure left the controller down.
  if ((!gB.up || self->fBootError) && self->fBootError != EAGAIN) {
    self->fWant = true;
    self->fBootError = EAGAIN;
    if (self->fTransport) qbt_transport_boot_pending();
  } else {
    self->fPowerRequest = true;
  }
  self->fUartIrq.kick();
  IOLockUnlock(self->fLock);
  return 0;
}

namespace {
// The owner retains bytes the tty cannot take. portPoll refuses to pop a FIFO
// snapshot unless it fits here, including when portSend polls RX while waiting.
uint8_t gStream[QBT_TTY_FIFO_BYTES];
}

void Sm8750Bluetooth::transportResult()
{
  if (!fBootError) {
    const bool freshBringup = (gB.port.raw != gStream);
    gB.port.raw = gStream;
    gB.port.rawCap = sizeof gStream;
    // Reset shim/stream state only on a fresh bring-up so a repeated healthy power query keeps live LE handles intact.
    if (freshBringup) {
      gB.port.rawHave = 0;
      fObserved = 0;
      fRxDecoder.reset();
      fShim->resetController();
    }
    uint32_t rb = 0;
    const bool wasAtt = fUartIrq.attached;
    const IOReturn irc = fUartIrq.bindAndAttach(gWin[kWinSe].va, rb);
    if (!wasAtt) note("bt-irq: spi=%u intid=%u rc=%#x readback=%#x", kSpiUart14, kSpiUart14 + 32u, irc, rb);
  } else {
    fUartIrq.mask(true);
  }
  setProperty("sm8750-bt-irq-active", fUartIrq.attached);
  qbt_transport_boot_result(fBootError, gB.setup.build, kOperBaud);
  setProperty("sm8750-bt-host-ready", fBootError == 0);
  note("bt-path1: H4 controller %s error=%d (fixed 3200000, IBS disabled)", fBootError ? "unavailable" : "ready", fBootError);
}

// LE Meta 0x3e: [0x3e][len][subevent][status][handle lo][handle hi]...; Disconnection Complete 0x05: [05][04][status][handle][reason].
void Sm8750Bluetooth::linkEvent(const uint8_t *ev, size_t bytes)
{
  const char *what = nullptr;
  unsigned status = 255, handle = 0xffff, extra = 0;
  if (bytes >= 6 && ev[0] == 0x3e && (ev[2] == 0x01 || ev[2] == 0x0a || ev[2] == 0x29)) {
    ++fLeConnections;
    what = "LE connection complete";
    status = ev[3];
    handle = le16(ev + 4) & 0xfffu;
    extra = bytes >= 7 ? ev[6] : 255;   // role
  } else if (bytes >= 13 && ev[0] == 0x3e && ev[2] == 0x07) {
    ++fLeLengthChanges;
    what = "LE data length change";
    status = 0;
    handle = le16(ev + 3) & 0xfffu;
    extra = le16(ev + 5);   // max TX octets
  } else if (bytes >= 8 && ev[0] == 0x3e && ev[2] == 0x0c) {
    ++fLePhyUpdates;
    what = "LE PHY update complete";
    status = ev[3];
    handle = le16(ev + 4) & 0xfffu;
    extra = ev[6];   // TX PHY
  } else if (bytes >= 6 && ev[0] == 0x05) {
    ++fDisconnections;
    what = "disconnection complete";
    status = ev[2];
    handle = le16(ev + 3) & 0xfffu;
    extra = ev[5];   // reason
  }
  if (what && ++fLinkEventsLogged <= 32)
    note("bt-lemask1: %s status=%02x handle=%03x %s=%u", what, status, handle,
         ev[0] == 0x05 ? "reason" : ev[2] == 0x07 ? "tx-octets" : ev[2] == 0x0c ? "tx-phy" : "role", extra);
}

void Sm8750Bluetooth::pump()
{
  Port &p = gB.port;
  const bool attached = qbt_transport_active();
  if (attached != fSessionActive) {
    if (!attached) fShim->resetSession();
    fSessionActive = attached;
  }
  auto deliverToTty = [&](const uint8_t *buf, size_t len) -> size_t {
    const size_t n = qbt_transport_receive(buf, uint32_t(len));
    fShimRxDelivered += n;
    return n;
  };
  auto drainShimRx = [&]() {
    if (fShim->rxFramer.pos != 0 || !fShim->rxAvailable()) return;
    (void)fShim->drainRx(deliverToTty);
  };
  auto flush = [&]() {
    (void)fShim->drainHeldRx(deliverToTty);
    drainShimRx();
    if (p.rawHave > fObserved) {
      fRxDecoder.feed(gStream + fObserved, p.rawHave - fObserved, [&](uint8_t type, const uint8_t *packet, size_t bytes) {
        if (!packet) return;
        ++fRxPackets;
        if (type == kH4Event && bytes >= 5 && packet[0] == kEvCommandComplete) {
          ++fCompletions;
          if (fCompletions <= 24)
            note("bt-path1: command complete opcode=%04x status=%02x", le16(packet + 3), bytes > 5 ? packet[5] : 255);
        }
        if (type == kH4Event && bytes >= 3 && packet[0] == 0x3e && (packet[2] == 2 || packet[2] == 0x0d)) ++fLeReports;
        if (type == kH4Event) linkEvent(packet, bytes);
      });
      fObserved = p.rawHave;
    }
    while (p.rawHave && !(fShim->rxFramer.pos == 0 && fShim->rxAvailable())) {
      const size_t taken = fShim->forwardRealRx(gStream, p.rawHave, [](const uint8_t *buf, size_t len) -> size_t {
        return qbt_transport_receive(buf, uint32_t(len));
      });
      if (!taken) break;
      memmove(gStream, gStream + taken, p.rawHave - taken);
      p.rawHave -= taken;
      fObserved -= taken;
      drainShimRx();
    }
  };
  flush();
  (void)portPoll(p);
  flush();
  if (!attached) {
    qbt_transport_finish_close();
  } else {
    size_t budget = QBT_TTY_FIFO_BYTES;
    while (budget > 0) {
      drainShimRx();
      const int action = fShim->pullFrame([&](uint8_t *dst, uint32_t max) -> uint32_t {
        const uint32_t cap = max < budget ? max : uint32_t(budget);
        if (!cap) return 0;
        const uint32_t got = qbt_transport_tx_take(dst, cap);
        budget -= got;
        return got;
      });
      if (!action) break;
      if (action == 2) {
        drainShimRx();
        continue;
      }
      const uint32_t n = uint32_t(fShim->txHave);
      if (fShim->sawLeMaskThisFrame && fShim->leMaskCount <= 16)
        note("bt-lemask1: LE event mask %016llx -> %016llx", (unsigned long long)fShim->lastLeMaskFrom,
             (unsigned long long)fShim->lastLeMaskTo);
      ++fTxPackets;
      // Bounded 1000 ms per-frame GENI UART TX deadline (BtBringup.h portSend).
      const int rc = portSend(p, fShim->txBuf, n, 1000);
      fShim->consumeForwarded();
      if (rc && rc != kBtCancelled) {
        fBootError = EIO;
        note("bt-path1: H4 TX failed (%d); endpoint unavailable", rc);
        fUartIrq.mask(true);
        safeOff(gB, gHw, bringupOptions(4, false));
        gB.port.raw = nullptr;
        gB.port.rawHave = 0;
        fObserved = 0;
        fRxDecoder.reset();
        fShim->resetController();
        fSessionActive = false;
        qbt_transport_power_result(false, EIO, nullptr, kOperBaud);
        qbt_transport_finish_close();
        setProperty("sm8750-bt-host-ready", false);
        return;
      }
      (void)portPoll(p);
      flush();
    }
    if (__atomic_load_n(&qbt_transport_drain_waiters, __ATOMIC_ACQUIRE)) {
      const bool wireIdle = !fShim->txPending() &&
                            !(detail::seRd(p, kGeniStatus) & kMCmdActive) &&
                            !(detail::seRd(p, kTxFifoStatus) & kTxWordsMask);
      if (wireIdle) (void)qbt_transport_wire_idle();
    }
  }
  if (nowUs() >= fNextStats) {
    fNextStats = nowUs() + 5000000;
    setProperty("sm8750-bt-h4-rx-bytes", p.rxBytes, 64);
    setProperty("sm8750-bt-h4-tx-bytes", p.txBytes, 64);
    setProperty("sm8750-bt-h4-completions", fCompletions, 64);
    setProperty("sm8750-bt-h4-le-reports", fLeReports, 64);
    setProperty("sm8750-bt-h4-le-connections", fLeConnections, 64);
    setProperty("sm8750-bt-h4-le-length-changes", fLeLengthChanges, 64);
    setProperty("sm8750-bt-h4-le-phy-updates", fLePhyUpdates, 64);
    setProperty("sm8750-bt-h4-disconnections", fDisconnections, 64);
    setProperty("sm8750-bt-h4-le-masks", fShim->leMaskCount, 64);
    setProperty("sm8750-bt-h4-le-masks-patched", fShim->leMaskPatched, 64);
    setProperty("sm8750-bt-vsc-count", fShim->vscCount, 64);
    setProperty("sm8750-bt-h4-le-pb-fixed", fShim->leAclPbFixed, 64);
    setProperty("sm8750-bt-h4-adv-rand-replayed", fShim->advRandReplayed, 64);
    fUartIrq.publish(this);
    setProperty("sm8750-bt-h4-backpressure", p.backpressurePolls, 64);
    const auto &framing = fRxDecoder.stats();
    setProperty("sm8750-bt-h4-resyncs", framing.resyncs, 64);
    setProperty("sm8750-bt-h4-oversized", framing.oversized, 64);
    setProperty("sm8750-bt-h4-ibs", framing.ibs, 64);
    note("bt-path1: H4 stats rx=%llu tx=%llu packets=%llu/%llu completions=%llu LE-reports=%llu retained=%lu backpressure=%llu TX-timeouts=%u resyncs=%llu oversized=%llu IBS=%llu",
         p.rxBytes, p.txBytes, fRxPackets, fTxPackets, fCompletions, fLeReports, (unsigned long)p.rawHave, p.backpressurePolls, p.txTimeouts,
         framing.resyncs, framing.oversized, framing.ibs);
  }
}

void Sm8750Bluetooth::survey()
{
  char line[300];
  const bool codecOk = codecSelfCheck(line, sizeof line);
  note("codec self check: %s", line);

  stage(1, "GCC: the QUP2 wrapper's and SE6's clocks, the SE6 clock source (read only)");
  const Clocks c = surveyClocks(load, false);
  reportClocks(c);

  stage(2, "TLMM: the UART's pins and the PMU's WLAN_EN (read only)");
  const Pins p = surveyPins(load);
  reportPins(p);

  stage(3, "QUP2 wrapper and SE6 (read only, only when clocked; never the FIFO windows)");
  const Se s = surveySe(c, true, load);
  reportSe(s, c);

  stage(4, "SMMU: the entries of the wrapper's stream 0x423 (read only)");
  const SmmuStream m = surveySmmu(kStreamQup2, [](uint32_t off) { return load(kSmmu + off); });
  reportSmmu(m);

  stage(5, "BT_EN over the SPMI observer channel (observer reads)");
  // The PMU lock keeps the Wi-Fi driver off the same peripheral meanwhile.
  gWcn.rails.bound_ms = 5000;
  const bool held = !sm8750_wcn_pmu_lock(&gWcn.rails, 1);
  gBtEn = readBtEn();
  if (held) sm8750_wcn_pmu_lock(&gWcn.rails, 0);
  gWcn.rails.bound_ms = 0;
  reportBtEn(gBtEn);

  // The summary (one line, also the sm8750-bt-survey property) and what it means for the next levels.
  bool pinsAsDt = true;
  for (unsigned i = kPinCts; i <= kPinRx; ++i) pinsAsDt = pinsAsDt && pinAsDt(kPins[i], decodePin(p.pin[i].cfg, p.pin[i].io));
  const int level = btEnLevel(gBtEn);
  const FwRevision fw = decodeFwRevision(s.fwRevision);
  const PinDecode wlan = decodePin(p.pin[kPinWlanEn].cfg, p.pin[kPinWlanEn].io);
  char summary[240];
  snprintf(summary, sizeof summary, "bt_en %s owner %s | wlan_en %u | se6 %s%s | uart pins %s | smmu 0x423 %s | codec %s",
           level < 0 ? "?" : level ? "high" : "low", gBtEn.read ? (gBtEn.owner == 0 ? "apps" : "other") : "?", wlan.out,
           c.seOn ? "clocked" : "unclocked", s.read ? (fw.protocol == kProtoUart ? " uart" : " NOT-uart") : "", pinsAsDt ? "as dt" : "not as dt",
           m.error ? "?" : !m.count ? "none" : ((m.found[0].s2cr >> 16) & 3u) == 1 ? "bypass" : "translate",
           codecOk ? "ok" : "FAILED");
  setProperty("sm8750-bt-survey", summary);
  note("summary: %s", summary);
  if (s.read && fw.protocol != kProtoUart)
    note("verdict: SE6 does not carry the UART protocol (protocol %u): stop; the boot chain configures SE6 differently than "
         "for Ubuntu", fw.protocol);
  else if (gBtEn.read && gBtEn.owner != 0)
    note("verdict: BT_EN's SPMI peripheral is owned by EE %u, not the apps processor: power-up cannot drive it from here", gBtEn.owner);
  else
    note("verdict: the UART %s; power-up %s", c.seOn ? "finds SE6 clocked already" : "votes SE6's clocks first",
         level == 1 ? "finds BT_EN already high (something powered the Bluetooth side)" : "raises BT_EN after the shared rails");
  stage(6, "the survey is done");
  note("survey: %llu MMIO loads, 0 MMIO stores; %u SPMI observer reads; %u pages mapped, %u map failures", (unsigned long long)gLoads,
       gSpmiReads, gPageCount, gMapFailures);
  {   // the SPMI lock every kext shares (Sm8750Spmi.h): this kext's transactions and waits, and every kext's
    char lockLine[360];
    sm8750spmi::format(lockLine, sizeof lockLine);
    note("%s", lockLine);
  }
  unmapAll();
}

// One climb of the ladder (at start, and after every wake), under fLock; a pending sleep ends it at once (gAbort).
void Sm8750Bluetooth::levels()
{
  gB.port.raw = nullptr;
  gB.port.rawHave = 0;
  fObserved = 0;
  fRxDecoder.reset();
  fBootError = EIO;
  ++fRuns;
  note("bring-up %u%s", fRuns, fRuns > 1 ? " (after a wake)" : "");
  if (!fTransport) return;
  if (!mapWindows()) {
    stage(-200, "the windows could not be mapped; nothing was written");
    transportResult();
    return;
  }
  const char *partition = nullptr;
  int rc = Sm8750BtFwNotReady;
  for (unsigned i = 0; i < 30 && rc == Sm8750BtFwNotReady && !hwCancelled(nullptr); ++i) {
    rc = sm8750_bt_firmware_open(&partition);
    if (rc == Sm8750BtFwNotReady) IOSleep(1000);
  }
  if (rc) {
    note("no firmware partition (%d: %s)", rc, sm8750_bt_firmware_error(rc));
    stage(-500, "bt-path3: firmware unavailable; no power/UART/controller attempted");
    transportResult();
    return;
  }
  if (!readAddress()) {
    sm8750_bt_firmware_close();
    stage(-500, "bt-path1: controller identity unavailable; bring-up refused");
    transportResult();
    return;
  }
  note("level 4: a private address is in this ADT: it will be set (never logged)");
  const Options o = bringupOptions(4, true);
  stage(200, "level 2: the shared rails and BT_EN");
  rc = powerOn(gB, gHw, o);
  reportPower(gB.power);
  writeSummary("level 2");
  if (rc) {
    stage(gB.power.step, "level 2 stopped here");
    note("level 2: FAILED at step %d (%s): BT_EN low, the rails put; nothing above this level ran", -gB.power.step,
         bringupErrorName(rc));
  }
  if (!rc) {
    stage(300, "level 3: the UART (clocks, source, engine, pins)");
    rc = uartUp(gB, gHw, o);
    reportUart(gB.uart, gB.port);
    writeSummary("level 3");
    if (rc) {
      stage(gB.uart.step, "level 3 stopped here");
      note("level 3: FAILED at step %d (%s): the UART stopped, BT_EN low, clocks and rails back", -gB.uart.step, bringupErrorName(rc));
    }
  }
  if (!rc) {
    stage(400, "level 4: the controller (HCI over the UART)");
    rc = controllerUp(gB, gHw, o, gFwIo, gNvm, sizeof gNvm);
    reportSetup(gB.setup, gB.port, true);
    writeSummary("level 4");
    if (rc) stage(-401, "level 4 stopped before the controller was set up");
  }
  fwDrop();
  sm8750_bt_firmware_close();
  memset(gAddress, 0, sizeof gAddress);
  gB.up = !rc;
  char state[160];
  snprintf(state, sizeof state, "%s step %d%s%s", !rc ? "up" : "FAILED", !rc ? gB.setup.step : sm8750_bt_stage, rc ? " " : "",
           rc ? bringupErrorName(rc) : "");
  setProperty("sm8750-bt-state", state);
  note("state: %s; rails %#x", state, sm8750_wcn_load(&sm8750_wcn_rails_state));
  if (!rc) stage(499, "the controller is up");
  fBootError = !rc && gB.setup.step == kStepLocalVersion ? 0 : EIO;
  if (fBootError) safeOff(gB, gHw, bringupOptions(4, false));
  transportResult();
}

void Sm8750Bluetooth::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  survey();
  IOLockLock(fLock);
  fWant = !fSuspended;
  for (;;) {
    while (fSuspended || (!fWant && !fPowerRequest && (!fTransport || fBootError))) {
      if (fTransport && !qbt_transport_active()) {
        if (fSessionActive) {
          fShim->resetSession();
          fSessionActive = false;
        }
        qbt_transport_finish_close();
      }
      IOLockSleep(fLock, &fWant, THREAD_UNINT);
    }
    if (fWant) {
      fWant = false;
      fPowerRequest = false;
      levels();
    }
    // A BlueTool request on an initialized controller only acknowledges the
    // current result. It never races or repeats firmware download.
    if (fPowerRequest) {
      fPowerRequest = false;
      transportResult();
    }
    bool slept = false, fastYield = false;
    if (fTransport && !fBootError && gB.up && !__atomic_load_n(&gAbort, __ATOMIC_ACQUIRE)) {
      const uint32_t obs = fUartIrq.wake.load();
      const uint64_t rxBefore = gB.port.rxBytes, txBefore = fTxPackets, shimBefore = fShimRxDelivered;
      pump();
      const bool rxPending = (detail::seRd(gB.port, kRxFifoStatus) & kRxWordsMask) != 0;
      const bool drainPending = __atomic_load_n(&qbt_transport_drain_waiters, __ATOMIC_ACQUIRE) != 0;
      const bool attached = qbt_transport_active();
      const bool txWork = attached && fShim->hasTxWork();
      const bool idle = !fWant && !fPowerRequest && !fSuspended && !fBootError &&
                        !__atomic_load_n(&gAbort, __ATOMIC_ACQUIRE) &&
                        !gB.port.rawHave && !qbt_transport_tx_pending() &&
                        !txWork && !fShim->hasDrainableRx() && !drainPending;
      slept = fUartIrq.sleepIfIdle(idle, obs, rxPending);
      const bool rxNow = !slept && !fSuspended && gB.uart.clocked &&
                         (detail::seRd(gB.port, kRxFifoStatus) & kRxWordsMask) != 0;
      // Never put stalled/backpressured shim RX buffers into fastYield: let IOSleep(1) pace retries.
      fastYield = !slept && (gB.port.rxBytes != rxBefore || fTxPackets != txBefore ||
                             fShimRxDelivered != shimBefore || txWork ||
                             fWant || fPowerRequest || fSuspended ||
                             fUartIrq.wake.load() != obs ||
                             (rxNow && gB.port.rawHave < gB.port.rawCap));
    }
    if (!slept) {
      IOLockUnlock(fLock);
      if (!fastYield) IOSleep(1);  // GeniUart.h polled fallback if IRQ unattached, draining TX, or RX-backpressured
      IOLockLock(fLock);
    }
  }
}

void Sm8750Bluetooth::tearDownRadio(int err)
{
  fUartIrq.mask(true);
  safeOff(gB, gHw, bringupOptions(4, false));
  gB.port.raw = nullptr;
  gB.port.rawHave = 0;
  fObserved = 0;
  fRxDecoder.reset();
  fBootError = err;
  fUartSuspended = false;
  setProperty("sm8750-bt-host-ready", false);
  if (fTransport) {
    fShim->resetController();
    fSessionActive = false;
    qbt_transport_power_result(false, err, nullptr, kOperBaud);
    qbt_transport_finish_close();
  }
}

// Off: whatever runs stops at its next poll, then everything this driver holds is let go (BtBringup.h safeOff). Synchronous: the
// engine's cancels, one SPMI write, the vote word and at most six rail transactions.
void Sm8750Bluetooth::quiesce(const char *why)
{
  __atomic_store_n(&gAbort, true, __ATOMIC_RELEASE);
  IOLockLock(fLock);
  const bool wasUp = gB.up;
  tearDownRadio(ENETDOWN);
  fSuspended = true;
  __atomic_store_n(&gAbort, false, __ATOMIC_RELEASE);
  IOLockUnlock(fLock);
  note("%s: the radio is off (%s; BT_EN low, the UART stopped, the clock votes and the rails let go; rails state %#x)", why,
       wasUp ? "it was up" : "it was not up", sm8750_wcn_load(&sm8750_wcn_rails_state));
}

IOReturn Sm8750Bluetooth::setPowerState(unsigned long state, IOService *)
{
  if (!fLock) return sm8750power::kAckNow;
  if (state == sm8750power::kOff) {
    __atomic_store_n(&gAbort, true, __ATOMIC_RELEASE);
    IOLockLock(fLock);
    if (fSuspended) {
      __atomic_store_n(&gAbort, false, __ATOMIC_RELEASE);
      IOLockUnlock(fLock);
      return sm8750power::kAckNow;
    }
    if (sleepMode(fTransport && !fBootError, gB.up, gB.power.high, gB.power.railsHeld, gB.port.baud) == SleepMode::kParkUart) {
      fUartIrq.mask(true);
      const int rc = uartSuspend(gB, gHw);
      if (rc == kBtOk) {
        fSuspended = true;
        fUartSuspended = true;
        __atomic_store_n(&gAbort, false, __ATOMIC_RELEASE);
        const size_t buffered = gB.port.rawHave;
        IOLockUnlock(fLock);
        note("system sleep: UART parked at %u baud (BT_EN high, rails %#x kept, %zu RX bytes buffered)", gB.port.baud,
             sm8750_wcn_load(&sm8750_wcn_rails_state), buffered);
        return sm8750power::kAckNow;
      }
    }
    IOLockUnlock(fLock);
    quiesce("system sleep");
    return sm8750power::kAckNow;
  }
  IOLockLock(fLock);
  if (fSuspended) {
    fSuspended = false;
    if (fUartSuspended) {
      fUartSuspended = false;
      const int rc = uartResume(gB, gHw, bringupOptions(4, false));
      if (rc == kBtOk) {
        uint32_t rb = 0;
        (void)fUartIrq.bindAndAttach(gWin[kWinSe].va, rb);
        fUartIrq.kick();
        const uint32_t ios = gB.uart.ios;
        const uint32_t baud = gB.port.baud;
        IOLockUnlock(fLock);
        note("system wake: UART restored at %u baud (IOS %08x, BT_EN high, rails %#x)", baud, ios,
             sm8750_wcn_load(&sm8750_wcn_rails_state));
        return sm8750power::kAckNow;
      }
      tearDownRadio(EIO);
      IOLockUnlock(fLock);
      note("system wake: UART resume FAILED (%d: %s); radio off", rc, bringupErrorName(rc));
      return sm8750power::kAckNow;
    }
    fWant = true;
    fBootError = EAGAIN;
    if (fTransport) qbt_transport_boot_pending();
    fUartIrq.kick();
    note("wake: the bring-up runs again");
  }
  IOLockUnlock(fLock);
  return sm8750power::kAckNow;
}

void Sm8750Bluetooth::systemWillShutdown(IOOptionBits specifier)
{
  if (fLock) quiesce("shutdown or restart");
  IOService::systemWillShutdown(specifier);
}
