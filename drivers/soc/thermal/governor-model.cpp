// SPDX-License-Identifier: BSD-2-Clause-Patent
// Load-sequence model of the Sm8750Thermal CPU governor, built and run on the host:
//   c++ -std=c++17 -O2 -Wall -Wextra -I drivers/soc/thermal drivers/soc/thermal/governor-model.cpp -o governor-model
//   ./governor-model
// Eight cores in two shared-clock domains (cores 0-5, cores 6-7); a priority scheduler in the manner
// of the AMP one: a thread takes an idle recommended core, else preempts a lower priority there, else
// spills to an idle core of the other cluster when it may, else waits, and an idle core takes the
// best waiting thread; processor_info's 10 ms tick accounting ("core", 100 ms timer) vs event-driven
// csw schedutil (rate-limited by hardware switching delay, 100 ms idle fallback) and fixed max ("max").
// The level tables are representative SM8750 tables; the driver reads the real ones from SCMI.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
#include "Governor.h"

using namespace sm8750thermal;

namespace {
constexpr uint64_t kTicksPerUs = 192;   // timestamps in 1/192 us here; only ratios matter
constexpr uint64_t kStep = 10 * kTicksPerUs, kSample = 100000 * kTicksPerUs, kTick = 10000 * kTicksPerUs;
constexpr unsigned kCores = 8;
constexpr unsigned domainOf(unsigned core) { return core < 6 ? 0 : 1; }
constexpr uint32_t kTable[2][16] = {
  {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600,
   1996800, 2227200, 2400000, 2745600, 2918400, 3072000, 3321600, 3532800},
  {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600,
   2745600, 2841600, 3072000, 3321600, 3532800, 3801600, 4089600, 4320000}};

enum class Policy { core, task, max };
const char *policyName(Policy p) { return p == Policy::core ? "core" : p == Policy::task ? "sched" : "max"; }

struct Thread {
  const char *name;
  int prio;
  std::vector<unsigned> cores;   // recommended
  std::vector<unsigned> spill;   // used only when idle
  double periodMs = 0, workMcycles = 0, phaseMs = 0;   // periodic: work released every period
  double startMs = 0, stopMs = 1e9;                    // spinning: always runnable in [start, stop)
  // state
  double left = 0, done = 0;
  uint64_t nextRelease = 0;
  bool runnable = false, offThisStep = false;
  int core = -1, last = -1;
  governor::ThreadLoad load{};
  bool periodic() const { return periodMs > 0; }
};

Thread spin(const char *name, int prio, std::vector<unsigned> cores, std::vector<unsigned> spill,
            double start = 0, double stop = 1e9)
{
  Thread t{name, prio, cores, spill};
  t.startMs = start; t.stopMs = stop;
  return t;
}
// work given as milliseconds at 4.32 GHz
Thread periodic(const char *name, int prio, std::vector<unsigned> cores, std::vector<unsigned> spill,
                double period, double workMs, double phase = 0)
{
  Thread t{name, prio, cores, spill};
  t.periodMs = period; t.workMcycles = workMs * 4.32; t.phaseMs = phase;
  return t;
}

const std::vector<unsigned> kP = {6, 7}, kE = {0, 1, 2, 3, 4, 5}, kNone = {};

struct Result {
  double avgMhz[2]{}, topFraction[2]{}, lowFraction[2]{};
  std::vector<double> mcyclesPerSec;   // per thread
  std::vector<unsigned> levels[2];     // per 100 ms sample, after warm-up included
  double backlogMcycles = 0;
  std::vector<std::pair<uint64_t, unsigned>> trace[2];   // level transitions (now, level)
};

Result run(std::vector<Thread> threads, Policy policy, double seconds)
{
  scmi::Domain dom[2]{};
  uint64_t domainMask[2]{};
  for (unsigned c = 0; c < kCores; ++c) domainMask[domainOf(c)] |= uint64_t(1) << c;
  governor::SchedutilDomain sched[2]{};
  for (unsigned d = 0; d < 2; ++d) {
    dom[d].count = 16;
    dom[d].canSet = true;
    for (unsigned i = 0; i < 16; ++i) {
      dom[d].levels[i].khz = kTable[d][i];
      dom[d].levels[i].key = i;
    }
    sched[d].upRateLimitAbs = uint64_t(governor::upRateLimitUs(dom[d])) * kTicksPerUs;
    sched[d].downRateLimitAbs = uint64_t(governor::downRateLimitUs(dom[d])) * kTicksPerUs;
    sched[d].nextLevel = policy == Policy::max ? 15u : 0u;
    sched[d].maxLevel = 15u;
  }
  uint32_t level[2] = {policy == Policy::max ? 15u : 0u, policy == Policy::max ? 15u : 0u};
  governor::Tracker tracker;
  tracker.halfLife = 32000 * kTicksPerUs;
  tracker.base = 0;
  int running[kCores];
  for (auto &r : running) r = -1;
  uint64_t busy[kCores]{}, idle[kCores]{}, prevBusy[kCores]{}, prevIdle[kCores]{};
  bool prevValid = false;
  for (auto &t : threads) t.nextRelease = uint64_t(t.phaseMs * 1000) * kTicksPerUs;
  Result result;
  auto switchLevel = [&](unsigned d, uint64_t now, unsigned target) -> int {
    const scmi::FastChannel fc{&level[d]};  // The model's firmware keys equal their OPP indices.
    const int applied = sched[d].commitFast(fc, dom[d], target, [now] { return now; });
    if (applied >= 0) result.trace[d].push_back({now, level[d]});
    return applied;
  };
  double khzTime[2]{};
  unsigned counted = 0, top[2]{}, low[2]{};
  const uint64_t end = uint64_t(seconds * 1e6) * kTicksPerUs, warm = 1000000 * kTicksPerUs;

  for (uint64_t now = kStep; now <= end; now += kStep) {
    const double ms = double(now) / kTicksPerUs / 1000;
    for (auto &t : threads) {
      t.offThisStep = false;
      if (t.periodic()) {
        while (now >= t.nextRelease) {
          t.left += t.workMcycles;
          t.nextRelease += uint64_t(t.periodMs * 1000) * kTicksPerUs;
        }
        t.runnable = t.left > 0;
      } else {
        t.runnable = ms >= t.startMs && ms < t.stopMs;
      }
    }
    int next[kCores];
    memcpy(next, running, sizeof(next));
    for (unsigned c = 0; c < kCores; ++c)
      if (next[c] >= 0 && !threads[next[c]].runnable) next[c] = -1;
    // Highest priority first: an idle allowed core (the last one if it is idle), else preempt a lower one.
    for (bool changed = true; changed;) {
      changed = false;
      int pick = -1;
      for (unsigned i = 0; i < threads.size(); ++i) {
        auto &t = threads[i];
        bool placed = false;
        for (unsigned c = 0; c < kCores; ++c) placed |= next[c] == int(i);
        if (!t.runnable || placed || t.offThisStep) continue;
        if (pick < 0 || t.prio > threads[pick].prio) pick = int(i);
      }
      if (pick < 0) break;
      auto &t = threads[pick];
      int where = -1;
      if (t.last >= 0 && next[t.last] < 0)
        for (unsigned c : t.cores) if (int(c) == t.last) where = t.last;
      for (unsigned c : t.cores) if (where < 0 && next[c] < 0) where = int(c);
      if (where < 0) {
        int victim = -1;
        for (unsigned c : t.cores)
          if (threads[next[c]].prio < t.prio && (victim < 0 || threads[next[c]].prio < threads[next[victim]].prio)) victim = int(c);
        if (victim >= 0) { threads[next[victim]].offThisStep = true; where = victim; }
      }
      for (unsigned c : t.spill) if (where < 0 && next[c] < 0) where = int(c);
      if (where >= 0) { next[where] = pick; changed = true; }
      else t.offThisStep = true;   // waits; reconsidered next step
    }
    for (unsigned c = 0; c < kCores; ++c) {
      if (next[c] == running[c]) continue;
      Thread *off = running[c] >= 0 ? &threads[running[c]] : nullptr;
      Thread *on = next[c] >= 0 ? &threads[next[c]] : nullptr;
      const unsigned d = domainOf(c);
      const uint32_t curKhz = dom[d].levels[level[d]].khz;
      const uint32_t maxKhz = dom[d].levels[15].khz;
      tracker.contextSwitch(c, now, off ? &off->load : nullptr, on ? &on->load : nullptr, curKhz, maxKhz);
      if (off) off->core = -1;
      if (on) { on->core = int(c); on->last = int(c); }
      running[c] = next[c];
      if (policy == Policy::task && sched[d].shouldUpdate(now)) {
        const uint32_t reqKhz = tracker.domainDemandKhz(domainMask[d], now, curKhz, maxKhz);
        unsigned target = scmi::slowestAtLeast(dom[d], reqKhz);
        const uint32_t curTarget = sched[d].nextLevel;
        const uint32_t idleNow = tracker.idleCount(c);
        if (target < curTarget && sched[d].shouldHoldFreq(c, idleNow)) {
          target = curTarget;
        }
        target = sched[d].clampLevel(target);
        if (target == curTarget) {
          sched[d].recordIdle(c, idleNow);
        } else if (switchLevel(d, now, target) >= 0) {
          sched[d].recordIdle(c, idleNow);
        }
      }
    }
    for (unsigned c = 0; c < kCores; ++c) {
      if (running[c] < 0) { idle[c] += kStep; continue; }
      busy[c] += kStep;
      auto &t = threads[running[c]];
      const double mcycles = kTable[domainOf(c)][level[domainOf(c)]] / 1000.0 * (double(kStep) / kTicksPerUs) / 1e6;
      t.done += mcycles;
      if (t.periodic()) t.left -= mcycles;
    }
    for (unsigned d = 0; d < 2; ++d) khzTime[d] += kTable[d][level[d]] * double(kStep);
    if (now % kSample) continue;

    unsigned windowBusy[2]{};
    for (unsigned c = 0; c < kCores; ++c) {
      // processor_info: whole 10 ms ticks of each state (baseline "core" policy)
      const uint64_t b = busy[c] / kTick, i = idle[c] / kTick;
      const uint64_t db = b - prevBusy[c], di = i - prevIdle[c];
      prevBusy[c] = b; prevIdle[c] = i;
      const unsigned load = prevValid && db + di ? unsigned(db * 1000 / (db + di)) : 1000;
      if (load > windowBusy[domainOf(c)]) windowBusy[domainOf(c)] = load;
    }
    prevValid = true;
    for (unsigned d = 0; d < 2; ++d) {
      if (policy == Policy::core) {
        level[d] = governor::loadLevel(dom[d], level[d], windowBusy[d]);
      } else if (policy == Policy::task) {
        // 100 ms fallback handles quiescent idle decay when no csw arrives.
        const uint32_t curKhz = dom[d].levels[level[d]].khz;
        const uint32_t reqKhz = tracker.domainDemandKhz(domainMask[d], now, curKhz, dom[d].levels[15].khz);
        const unsigned liveTarget = scmi::slowestAtLeast(dom[d], reqKhz);
        switchLevel(d, now, liveTarget);
      }
      result.levels[d].push_back(level[d]);
      if (now > warm) { top[d] += level[d] == 15; low[d] += level[d] <= 2; }
    }
    if (now > warm) ++counted;
  }
  for (unsigned d = 0; d < 2; ++d) {
    result.avgMhz[d] = khzTime[d] / double(end) / 1000;
    result.topFraction[d] = double(top[d]) / counted;
    result.lowFraction[d] = double(low[d]) / counted;
  }
  for (auto &t : threads) {
    result.mcyclesPerSec.push_back(t.done / seconds);
    if (t.periodic()) result.backlogMcycles += t.left;
  }
  return result;
}

int failures = 0;
void check(bool ok, const char *what)
{
  printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
  failures += !ok;
}

struct Runs { Result core, task, max; };
Runs scenario(const char *title, const std::vector<Thread> &threads, double seconds, unsigned shown)
{
  printf("\n%s\n", title);
  Runs runs{run(threads, Policy::core, seconds), run(threads, Policy::task, seconds), run(threads, Policy::max, seconds)};
  for (auto [policy, r] : {std::pair{Policy::core, &runs.core}, {Policy::task, &runs.task}, {Policy::max, &runs.max}}) {
    printf("  %-5s domain0 %4.0f MHz (top %3.0f%%, low %3.0f%%)  domain1 %4.0f MHz (top %3.0f%%, low %3.0f%%)",
           policyName(policy), r->avgMhz[0], 100 * r->topFraction[0], 100 * r->lowFraction[0],
           r->avgMhz[1], 100 * r->topFraction[1], 100 * r->lowFraction[1]);
    for (unsigned i = 0; i < shown; ++i) printf("  %s %.0f Mc/s", threads[i].name, r->mcyclesPerSec[i]);
    printf("\n");
  }
  return runs;
}

double sum(const std::vector<double> &v) { double s = 0; for (double x : v) s += x; return s; }

// The desktop's own work, as in the measurement: compositor frames on the fast cores, light daemons on the others.
std::vector<Thread> desktop()
{
  return {periodic("compositor", 79, kP, kE, 1000.0 / 120, 1.5),
          periodic("render", 79, kP, kE, 1000.0 / 120, 0.5, 1.2),
          periodic("workloop", 80, kP, kE, 100, 0.3, 0.5),
          periodic("daemon", 31, kE, kP, 3, 0.1)};
}
}  // namespace

int main()
{
  {
    printf("decay against 2^(-dt/halfLife)\n");
    const uint64_t half = 32000 * kTicksPerUs;
    double worst = 0;
    for (uint64_t dt = 0; dt < 40 * half; dt = dt * 5 / 4 + 7) {
      const double exact = std::exp2(-double(dt) / double(half));
      const double got = double(governor::remains(dt, half)) / double(governor::kOneFrac);
      const double error = std::fabs(got - exact);
      if (error > worst) worst = error;
    }
    printf("  largest absolute error %.2e\n", worst);
    // Steps of 1/32768 half-life: at most half a step, ln 2 / 65536, off.
    check(worst < 1.1e-5, "decay matches the exponential to half a step");
  }
  {
    scmi::Domain d{};
    d.count = 16;
    check(governor::rateLimitUs(d) == 1500u, "rateLimitUs defaults to 1.5x CPUFREQ_DEFAULT_TRANSITION_LATENCY_NS (1500 us)");
    d.levels[15].latencyUs = 30;
    check(governor::rateLimitUs(d) == 45u, "rateLimitUs derives 1.5x SM8750 30 us latency (45 us)");
    d.levels[15].latencyUs = 800;
    check(governor::rateLimitUs(d) == 1200u, "rateLimitUs derives 1.5x domain max-OPP latency");
    d.rateLimitUs = 2000;
    check(governor::rateLimitUs(d) == 2000u, "rateLimitUs honors firmware SCMI rate_limit_us");
    check(governor::rateLimitUs(d, 45u) == 45u, "rateLimitUs prefers fastchannel rate_limit when nonzero");
  }
  {
    governor::SchedutilDomain sd{};
    sd.upRateLimitAbs = 100;
    sd.downRateLimitAbs = 100;
    sd.maxLevel = 6;
    scmi::Domain dom{};
    dom.count = 16;
    uint32_t reg = 0;
    const scmi::FastChannel fc{&reg};
    check(sd.commitFast(fc, dom, 15, [] { return 1000; }) == 6,
          "SchedutilDomain: commitFast clamps target by maxLevel");
    check(sd.commitFast(fc, dom, 4, [] { return 1010; }, governor::FastRequest::Clamp) == 4,
          "SchedutilDomain: force=true overrides rate limit for thermal/cap clamp");
  }
  {
    // Mock SCMI channel testing PERF_DESCRIBE_FASTCHANNEL (0xB), QUIRK_PERF_FC_FORCE,
    // fastLevelSet/fastLevelGet, doorbell widths (8/32/64-bit), and unsupported FC rejection.
    struct MockScmi {
      uint32_t shmem[scmi::kShmemBytes / 4]{};
      bool hasFastAttr = true;
      bool levelSetSupported = true;
      bool levelGetAttrBit = false;   // Qualcomm firmware omits bit 0 on LEVEL_GET -> QUIRK_PERF_FC_FORCE
      uint32_t chanSize = 4;
      uint32_t dbAttr = 1u | (2u << 1);   // doorbell supported, width=4 bytes
      uint64_t setChanAddr = 0x17b50000ULL, getChanAddr = 0x17b50100ULL, dbAddr = 0x17831000ULL;
      uint64_t dbSet = 0x10ULL, dbPreserve = 0x0fULL;
    } mock;
    mock.shmem[scmi::kChanStatus / 4] = scmi::kStatusFree;
    scmi::Channel ch{};
    ch.io = {
      &mock,
      [](void *ctx, uint32_t off) { return static_cast<MockScmi *>(ctx)->shmem[off / 4]; },
      [](void *ctx, uint32_t off, uint32_t val) { static_cast<MockScmi *>(ctx)->shmem[off / 4] = val; },
      [](void *ctx) {
        auto *m = static_cast<MockScmi *>(ctx);
        const auto h = scmi::decodeHeader(m->shmem[scmi::kHeader / 4]);
        const uint32_t *in = m->shmem + scmi::kPayload / 4;
        const uint32_t in0 = in[0], in1 = in[1];
        uint32_t *out = m->shmem + scmi::kPayload / 4;
        uint32_t words = 1;
        out[0] = 0;
        if (h.message == scmi::kMessageAttributes) {
          const uint32_t msgId = in0;
          if (msgId == scmi::kLevelSet) out[1] = m->levelSetSupported ? scmi::kMsgFastChannel : 0u;
          else if (msgId == scmi::kLevelGet) out[1] = m->levelGetAttrBit ? scmi::kMsgFastChannel : 0u;
          else out[1] = 0u;
          words = 2;
        } else if (h.message == scmi::kDescribeFastchannel) {
          const uint32_t msgId = in1;
          if (msgId == scmi::kLevelSet && m->hasFastAttr && m->levelSetSupported) {
            out[1] = m->dbAttr;
            out[2] = 45;
            out[3] = uint32_t(m->setChanAddr);
            out[4] = uint32_t(m->setChanAddr >> 32);
            out[5] = m->chanSize;
            out[6] = uint32_t(m->dbAddr);
            out[7] = uint32_t(m->dbAddr >> 32);
            out[8] = uint32_t(m->dbSet);
            out[9] = uint32_t(m->dbSet >> 32);
            out[10] = uint32_t(m->dbPreserve);
            out[11] = uint32_t(m->dbPreserve >> 32);
            words = 12;
          } else if (msgId == scmi::kLevelGet && m->hasFastAttr) {
            out[1] = 0;
            out[2] = 0;
            out[3] = uint32_t(m->getChanAddr);
            out[4] = uint32_t(m->getChanAddr >> 32);
            out[5] = m->chanSize;
            words = 6;
          } else {
            out[0] = uint32_t(-1);
          }
        }
        m->shmem[scmi::kLength / 4] = 4 + 4 * words;
        m->shmem[scmi::kChanStatus / 4] = scmi::kStatusFree;
      },
      [](void *) -> uint64_t { return 0; },
      [](void *, uint32_t) {},
    };
    scmi::Domain dom{};
    dom.attributes = scmi::kDomSetLevel | scmi::kDomFastChannel;
    dom.canSet = true;
    dom.count = 4;
    for (unsigned i = 0; i < 4; ++i) {
      dom.levels[i] = {100u + i * 10u, 100u + i * 10u, 1000000u + i * 500000u, 30u};
    }

    scmi::DomainFastChannels fcs{};
    scmi::describeDomainFastChannels(ch, dom, 0, fcs);
    check(fcs.setStatus == 0 && fcs.set.valid && fcs.set.chanAddr == mock.setChanAddr &&
          fcs.set.rateLimitUs == 45 && fcs.set.hasDoorbell && fcs.set.dbWidth == 4 &&
          fcs.set.dbAddr == mock.dbAddr && fcs.set.dbSet == 0x10ULL && fcs.set.dbPreserve == 0x0fULL,
          "SCMI fastchannel: PERF_DESCRIBE_FASTCHANNEL parses LEVEL_SET and doorbell");
    check(fcs.getStatus == 0 && fcs.get.valid && fcs.get.chanAddr == mock.getChanAddr && !fcs.get.hasDoorbell,
          "SCMI fastchannel: QUIRK_PERF_FC_FORCE probes LEVEL_GET despite missing msg attr bit");

    volatile uint32_t setReg = 0, getReg = 120, db32 = 0xa5;
    scmi::FastChannel fcSet{&setReg, &db32, fcs.set.dbWidth, fcs.set.dbSet, fcs.set.dbPreserve, fcs.set.rateLimitUs};
    scmi::FastChannel fcGet{&getReg, nullptr, 0, 0, 0, 0};
    check(scmi::fastLevelSet(fcSet, dom, 2) && setReg == 120 && db32 == ((0xa5u & 0x0fu) | 0x10u),
          "SCMI fastchannel: fastLevelSet writes key and rings 32-bit RMW doorbell");
    int idx = -1;
    check(scmi::fastLevelGet(fcGet, dom, idx) && idx == 2,
          "SCMI fastchannel: fastLevelGet maps register key to level index");

    volatile uint8_t db8 = 0x55;
    scmi::FastChannel fc8{&setReg, &db8, 1, 0x04, 0, 0};
    check(scmi::fastLevelSet(fc8, dom, 3) && setReg == 130 && db8 == 0x04,
          "SCMI fastchannel: 8-bit doorbell without preserve writes set mask directly");
    volatile uint64_t db64 = 0x1234000000000005ULL;
    scmi::FastChannel fc64{&setReg, &db64, 8, 0x1000000000ULL, 0x000000000000000fULL, 0};
    check(scmi::fastLevelSet(fc64, dom, 1) && setReg == 110 && db64 == 0x1000000005ULL,
          "SCMI fastchannel: 64-bit doorbell preserves masked bits");

    mock.chanSize = 8;
    scmi::DomainFastChannels badSize{};
    scmi::describeDomainFastChannels(ch, dom, 0, badSize);
    check(!badSize.set.valid && badSize.setStatus == -2,
          "SCMI fastchannel: rejects mismatched channel size");

    dom.attributes &= ~scmi::kDomFastChannel;
    scmi::DomainFastChannels noAttr{};
    scmi::describeDomainFastChannels(ch, dom, 0, noAttr);
    check(!noAttr.set.valid && !noAttr.get.valid,
          "SCMI fastchannel: skips probe when domain lacks fastchannel attribute");
  }
  {
    auto threads = std::vector<Thread>{spin("bench", 20, kP, kNone)};
    for (auto &t : desktop()) threads.push_back(t);
    auto r = scenario("single thread moving between the two fast cores", threads, 10, 1);
    check(r.core.topFraction[1] < 0.5, "core estimator: domain 1 leaves the top level (the measured regression)");
    check(r.task.topFraction[1] >= 0.95, "schedutil: domain 1 at the top level in >=95% of samples");
    check(r.task.mcyclesPerSec[0] >= 0.98 * r.max.mcyclesPerSec[0], "schedutil: thread within 2% of the fastest level");
  }
  {
    std::vector<Thread> threads;
    for (unsigned i = 0; i < 8; ++i) threads.push_back(spin("spin", 20, kP, kE));
    for (auto &t : desktop()) threads.push_back(t);
    auto r = scenario("eight spinning threads", threads, 10, 0);
    const double core = sum(r.core.mcyclesPerSec), task = sum(r.task.mcyclesPerSec), max = sum(r.max.mcyclesPerSec);
    printf("  total  core %.0f  sched %.0f  max %.0f Mc/s\n", core, task, max);
    check(r.task.topFraction[0] >= 0.95 && r.task.topFraction[1] >= 0.95, "schedutil: both domains at the top level");
    check(task >= 0.99 * core && task >= 0.98 * max, "schedutil: total throughput kept");
  }
  {
    std::vector<Thread> threads = {periodic("compositor", 79, kP, kE, 1000.0 / 60, 0.2),
                                   periodic("workloop", 80, kP, kE, 100, 0.3, 0.5),
                                   periodic("daemon", 31, kE, kP, 3, 0.1),
                                   periodic("timer", 31, kE, kP, 50, 0.05, 7)};
    auto r = scenario("idle desktop", threads, 10, 0);
    check(r.task.lowFraction[0] >= 0.9 && r.task.lowFraction[1] >= 0.9, "schedutil: both domains in the lowest three levels");
    check(r.task.avgMhz[0] <= r.core.avgMhz[0] * 1.1 + 50 && r.task.avgMhz[1] <= r.core.avgMhz[1] * 1.1 + 50,
          "schedutil: no higher idle clock than the core estimator");
  }
  {
    std::vector<Thread> threads = {spin("burst", 31, kP, kE, 2000, 2300), spin("blip", 31, kP, kE, 4000, 4030),
                                   periodic("compositor", 79, kP, kE, 1000.0 / 60, 0.2),
                                   periodic("daemon", 31, kE, kP, 3, 0.1)};
    auto r = scenario("short bursts: 300 ms at 2.0 s, 30 ms at 4.0 s", threads, 6, 2);
    const auto &l = r.task.levels[1];
    // sample k covers (k*100, (k+1)*100] ms; index 20 ends at 2.1 s
    check(l[20] == 15 || l[21] == 15, "schedutil: top level within two samples of the burst");
    bool back = true;
    for (unsigned k = 25; k < 39; ++k) back &= l[k] <= 2;
    for (unsigned k = 42; k < 59; ++k) back &= l[k] <= 2;
    check(back, "schedutil: back in the lowest three levels within three samples after each burst");
    unsigned coreRise = 0, taskRise = 0;
    for (unsigned k = 19; k < 23; ++k) { coreRise += r.core.levels[1][k]; taskRise += l[k]; }
    check(taskRise >= coreRise, "schedutil: rises no later than the core estimator");
  }
  {
    std::vector<Thread> threads = {periodic("half6", 31, {6}, kNone, 4, 2), periodic("half7", 31, {7}, kNone, 4, 2, 2)};
    auto r = scenario("two half-busy threads, one per fast core", threads, 10, 0);
    check(r.task.topFraction[1] <= 0.1, "schedutil: does not add the two threads into a saturated domain");
    check(r.task.backlogMcycles <= 2 * 2 * 4.32, "schedutil: both threads keep up with their work");
  }
  {
    // Idle desktop interrupted by a burst after >2 s of idle: an established worker wakes at t = 2500 ms
    // and reaches max OPP within one rate-limit period (1500 us), while idle low-level fraction stays unchanged.
    std::vector<Thread> idleRef = {periodic("compositor", 79, kP, kE, 1000.0 / 60, 0.2),
                                   periodic("workloop", 80, kP, kE, 100, 0.3, 0.5),
                                   periodic("daemon", 31, kE, kP, 3, 0.1),
                                   periodic("timer", 31, kE, kP, 50, 0.05, 7)};
    auto pureIdleCore = run(idleRef, Policy::core, 5);
    auto pureIdleSched = run(idleRef, Policy::task, 5);

    std::vector<Thread> threads = idleRef;
    threads.insert(threads.begin(), periodic("worker", 31, kP, kNone, 2400.0, 150.0, 100.0));
    auto r = scenario("idle followed by a burst at 2.5 s (csw event-driven response)", threads, 4.5, 1);
    const uint64_t burstStart = uint64_t(2500 * 1000) * kTicksPerUs;
    const uint64_t rateLimitTicks = 1500 * kTicksPerUs;
    uint64_t reachedAt = 0;
    unsigned idleSamples = 0, idleLow = 0;
    for (unsigned k = 5; k < 24; ++k) {
      ++idleSamples;
      idleLow += r.task.levels[1][k] <= 2;
    }
    for (const auto &ev : r.task.trace[1]) {
      if (ev.first >= burstStart && ev.second == 15) {
        reachedAt = ev.first;
        break;
      }
    }
    const double latencyUs = reachedAt ? double(reachedAt - burstStart) / kTicksPerUs : 1e9;
    printf("  burst at 2500.0 ms -> OPP 15 reached in %.0f us (limit 1500 us); idle-gap low %u/%u, pure idle %.0f%% vs %.0f%%\n",
           latencyUs, idleLow, idleSamples, 100 * pureIdleSched.lowFraction[1], 100 * pureIdleCore.lowFraction[1]);
    check(idleLow == idleSamples, "schedutil: 100% low-level residency throughout the idle gap before the burst");
    check(reachedAt && reachedAt - burstStart <= rateLimitTicks,
          "schedutil: post-idle burst reaches required OPP within one rate-limit period (<= 1500 us)");
    check(pureIdleSched.lowFraction[0] >= pureIdleCore.lowFraction[0] &&
              pureIdleSched.lowFraction[1] >= pureIdleCore.lowFraction[1],
          "schedutil: idle low-level fraction unchanged vs core estimator");
  }
  {
    // Sub-5ms interactive handoff burst followed by a short 100-200 us idle gap + wake, then a
    // light wake after the 5 ms downRateLimitAbs window: must hold OPP across the micro-idle gap
    // (respecting 5 ms downRateLimitAbs) and drop cleanly to OPP 0 once 5 ms elapses (savedIdle
    // not prematurely overwritten during the rate-limited idle).
    std::vector<Thread> threads = {periodic("uiA", 31, {0}, kNone, 500.0, 0.02, 210.0),
                                   periodic("uiB", 32, {0}, kNone, 500.0, 0.02, 210.1),
                                   periodic("uiC", 33, {0}, kNone, 500.0, 0.02, 210.2),
                                   periodic("uiWake", 34, {0}, kNone, 500.0, 0.02, 210.5),
                                   periodic("bg", 30, {0}, kNone, 500.0, 0.05, 216.0)};
    auto r = scenario("short handoff burst: hold across micro-idle, drop cleanly after 5 ms", threads, 2.0, 0);
    const uint64_t burstBegin = uint64_t(1210000ULL) * kTicksPerUs;
    const uint64_t downLimit = uint64_t(governor::kDownRateLimitUs) * kTicksPerUs;
    const uint64_t maxDropLatency = uint64_t(10000ULL) * kTicksPerUs;
    uint64_t roseAt = 0, droppedAt = 0;
    for (const auto &ev : r.task.trace[0]) {
      if (ev.first >= burstBegin && ev.second >= 7 && !roseAt) roseAt = ev.first;
      if (roseAt && ev.first > roseAt && ev.second == 0) {
        droppedAt = ev.first;
        break;
      }
    }
    check(roseAt != 0 && droppedAt != 0 &&
              droppedAt - roseAt >= downLimit && droppedAt - roseAt <= maxDropLatency,
          "schedutil: respects 5 ms downRateLimit across micro-idle and drops cleanly to OPP 0 once elapsed");
  }
  printf("\n%s\n", failures ? "FAILED" : "all checks passed");
  return failures != 0;
}