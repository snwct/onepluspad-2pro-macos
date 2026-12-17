// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Independent scripted firmware peer: asynchronous commands, reordered PSC/FBD packets, ownership and fault injection.
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cstring>
#include <vector>
#include <string>
#include <memory>
#include <algorithm>
#include <CommonCrypto/CommonDigest.h>
#include "VideoSession.h"
#include "VideoZeroCopy.h"
#include "VideoArena.h"
#include "vt/Sm8750VideoVTContract.h"
using namespace sm8750video;
using namespace sm8750video::session;
static unsigned failures = 0;
#define CHECK(x)                                                                                                                           \
  do {                                                                                                                                     \
    if (!(x)) {                                                                                                                            \
      std::printf("FAIL line %u: %s\n", __LINE__, #x);                                                                                     \
      ++failures;                                                                                                                          \
    }                                                                                                                                      \
  } while (0)
struct TestHw {
  uint64_t clock = 0;
  std::string log;
  void barrier() {}
  void stage(int, const char *) {}
  void sleepMs(unsigned n) { clock += uint64_t(n) * 1000; }
  uint64_t nowUs() { return clock; }
  void note(const char *fmt, ...)
  {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    log += "Sm8750Video: ";
    log += b;
    log += '\n';
    if (std::getenv("VIDEO_SESSION_ECHO"))
      std::printf("Sm8750Video: %s\n", b);
  }
  void hashActive(const volatile uint8_t *base, char hash[65])
  {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    activeRows(base, [&](const uint8_t *p, unsigned n) { CC_SHA256_Update(&ctx, p, n); });
    uint8_t h[32];
    CC_SHA256_Final(h, &ctx);
    hexDigest(h, hash);
  }
};
struct TestOps {
  bool fault = false, watchdog = false;
  uint32_t rd(uint64_t pa) { return pa == kIris + kWrapperIntrStatus ? (watchdog ? 8 : 0) : (fault && (pa & 4095) == vsmmu::kFsr ? 2 : 0); }
};
struct Peer {
  TestHw hw;
  TestOps ops;
  vsmmu::Plan plan;
  hfi::Mem mem;
  hfi::Ids ids;
  uint32_t tx[hfi::kBufferWords] = {}, rx[hfi::kBufferWords] = {};
  struct {
    volatile uint8_t *arena = nullptr;
  } dma;
  hfi::Router router;
  struct {
    uint32_t fsr = 0;
  } rep;
  unsigned watchdogSamples = 0, watchdogSeen = 0, rxEvents = 0;
  unsigned n = 4, inputCount = 0, dpbs = 0, partial = 0, releaseCount = 0, stops = 0, closes = 0, hostErrors = 0;
  uint32_t activeSid = 0;
  uint64_t expectedToken = kTimestamp;
  std::vector<uint8_t> expectedInput = std::vector<uint8_t>(kAccessUnit, kAccessUnit + sizeof kAccessUnit);
  bool dropPsc = false, badPixels = false, badPsc = false, badRelease = false, dropClose = false, dropStop = false, dropLast = false,
       dropDrainAck = false;
  bool wrongTimestamp = false, wrongIova = false, corrupt = false, sessionError = false, readonly = false, late = false,
       systemError = false;
  bool opened = false, input = false, raw = false, resumed = false;
  bool allowExtRaw = false;
  bool hevc = false;
  uint32_t depth = 8, firmwareMinimum = 4, hevcPicture = 1, expectedInputCap = kInputBytes;
  unsigned expectedReleases = 5;
  bool generalArena = false;
  CodecGeometry hg;
  std::vector<std::vector<uint32_t>> properties, subscriptions;
  std::vector<uint32_t> uc;
  std::vector<uint8_t> arena;
  std::vector<std::vector<uint32_t>> raws, pendingReleases;
  std::vector<uint32_t> traceTypes, comvSizes, comvCounts, headers, packets;
  Peer() : uc(kUcBytes / 4), arena(kAvcArenaBytes, 0)
  {
    mem.uc = uc.data();
    dma.arena = arena.data();
    hfi::initQueues(mem);
    plan.bank = 3;
    plan.pages = 128;
  }
  static std::vector<uint32_t> packet(uint32_t type, uint32_t flags, uint32_t port, uint32_t payload, const std::vector<uint32_t> &v = {})
  {
    std::vector<uint32_t> p = {uint32_t(32 + 4 * v.size()), type, flags, payload, port, 0xeeee, 0, 0};
    p.insert(p.end(), v.begin(), v.end());
    return p;
  }
  void reply(std::vector<std::vector<uint32_t>> packets, uint32_t sid = 0)
  {
    std::vector<uint32_t> b = {32, sid ? sid : activeSid, 0xdddd, 0, 0, 0, 0, uint32_t(packets.size())};
    for (const auto &p : packets)
      b.insert(b.end(), p.begin(), p.end());
    b[0] = uint32_t(4 * b.size());
    CHECK(hfi::write(mem, hfi::kMsgq, b.data(), b[0], [] {}) == 0);
  }
  void packetTrace(const char *, unsigned, const uint32_t *, unsigned) {}
  void drainDebug() {}
  int send(unsigned bytes, const char *)
  {
    // Exercise the real ring, including wrap. The peer consumes it before responding, like the firmware owner.
    CHECK(hfi::write(mem, hfi::kCmdq, tx, bytes, [] {}) == 0);
    uint32_t data[hfi::kBufferWords], size = 0;
    CHECK(hfi::read(mem, hfi::kCmdq, data, sizeof data, &size, [] {}) == 0);
    CHECK(size == bytes);
    CHECK(data[7] == 1 && data[0] == bytes);
    const uint32_t *p = data + 8;
    const uint32_t type = p[1], flags = p[2], port = p[4], payload = p[3];
    headers.push_back(data[2]);
    packets.push_back(p[5]);
    traceTypes.push_back(type);
    if (type == 0x01000003) {
      CHECK(!data[1] && port == 0 && flags == 3 && payload == 1 && p[8] != 0);
      activeSid = p[8];
      opened = true;
      return 0;
    }
    CHECK(opened && data[1] == activeSid);
    if (type == 0x01000005) {
      CHECK(flags == 3 && payload == 0);
      if (port == 1)
        input = true;
      else
        raw = true;
      return 0;
    }
    if (type == 0x01000008) {
      if (allowExtRaw && p[8] == 0x01000007) return 0;
      CHECK(port == 1 && flags == 3 && payload == 1 && p[8] == 0x0100000c && releaseCount == expectedReleases);
      resumed = true;
      for (const auto &b : pendingReleases)
        reply({packet(0x01000009, 0, 1, 5, b)});
      pendingReleases.clear();
      return 0;
    }
    if (type == 0x03000193)
      comvCounts.push_back(p[8]);
    if (type == 0x01000009) {
      CHECK(payload == 5 && p[0] == 96);
      std::vector<uint32_t> b(p + 8, p + 24);
      const uint32_t bt = b[0];
      CHECK((b[10] & 0x200) != 0 && b[3] == 0 && b[4] == 0 && b[6] == 0);
      const bool extOk = allowExtRaw && bt == 2 && b[2] >= vsmmu::kZeroCopyBase && uint64_t(b[2]) + b[5] <= vsmmu::kZeroCopyEnd;
      CHECK(extOk || (b[2] >= kArenaBase && uint64_t(b[2]) + b[5] <= kArenaBase + ((hevc || generalArena) ? kArenaBytes : 64*1024*1024)));
      if (b[10] & 1) {
        CHECK(flags == 3);
        ++releaseCount;
        b[10] = badRelease ? 0 : 1;
        pendingReleases.push_back(b);
        return 0;
      }
      CHECK(flags == 1);
      if (bt == 10)
        comvSizes.push_back(b[5]);
      if (bt == 5) {
        if (!generalArena && !hevc) CHECK(b[5] == 196608);
        ++partial;
      }
      if (bt == 6) {
        CHECK(raw && resumed && b[5] == (hevc ? hg.dpb : 155648));
        ++dpbs;
      }
      if (bt == 2) {
        CHECK(raw && resumed && b[5] == ((hevc || generalArena) ? hg.raw : 147456) && b[7] == 0);
        raws.push_back(b);
        if(!allowExtRaw && hevc && raws.size()==(firmwareMinimum < 4u ? firmwareMinimum : 4u)) {
          b[7]=(hevcPicture&0x40)?0:hg.raw;b[8]=uint32_t(expectedToken);b[9]=uint32_t(expectedToken>>32);b[10]=0;
          reply({packet(0x01000009,0,2,5,b),packet(0x03000162,0,2,1,{hevcPicture})});
        }
      }
      if (bt == 1) {
        CHECK(input && (allowExtRaw || !raw) && b[5] == expectedInputCap && b[7] == expectedInput.size() && b[8] == uint32_t(expectedToken) && b[9] == uint32_t(expectedToken >> 32));
        CHECK(std::memcmp(arena.data() + b[2] - kArenaBase, expectedInput.data(), expectedInput.size()) == 0);
        ++inputCount;
        b[7] = 0;
        b[8] = b[9] = 0; // input completion metadata is not an echoed-timestamp contract; RAW is correlated strictly
        reply({packet(type, 0, 1, 5, b)});
        if (!dropPsc && !raw && hevc)
          reply({packet(0x0100000c,0,1,0),packet(0x03000103,0,1,1,{(hg.width<<16)|hg.height}),
            packet(0x03000105,0,1,13,{0,0}),packet(0x0300010f,0,1,1,{(depth<<16)|depth}),
            packet(0x03000124,0,1,1,{firmwareMinimum}),packet(0x03000107,0,1,9,{depth==10?2u:0u}),
            packet(0x03000108,0,1,9,{4}),packet(kHevcTier,0,1,9,{0}),packet(0x03000155,0,1,10,{0x14000003})});
        else if (!dropPsc && !raw)
          reply({packet(0x0100000c, 0, 1, 0), packet(0x03000103, 0, 1, 1, {badPsc ? 0x01400100u : 0x014000f0u}),
                 packet(0x03000105, 0, 1, 13, {0, 0}), packet(0x0300010f, 0, 1, 1, {0x00080008}), packet(0x03000120, 0, 1, 1, {1}),
                 packet(0x03000124, 0, 1, 1, {n}), packet(0x03000128, 0, 1, 1, {2}), packet(0x03000107, 0, 1, 1, {0}),
                 packet(0x03000108, 0, 1, 1, {4}), packet(0x03000155, 0, 1, 1, {0x14000003})});
      }
      return 0;
    }
    if (type == 0x01000007) {
      if (allowExtRaw) return 0;
      CHECK(port == 1 && flags == 7 && raw && resumed && inputCount == 1 && dpbs == n && raws.size() == (n < 2 ? 2 : n));
      if (!dropDrainAck)
        reply({packet(type, 1, 1, 0)});
      auto b = raws.back();
      b[7] = 147456;
      b[8] = wrongTimestamp ? 42 : uint32_t(expectedToken);
      b[9] = uint32_t(expectedToken >> 32);
      b[10] = readonly ? 0x10 : 0;
      uint8_t *base = arena.data() + b[2] - kArenaBase;
      for (unsigned y = 0; y < 240; ++y)
        for (unsigned x = 0; x < 320; ++x)
          base[y * 384 + x] = 64;
      for (unsigned y = 0; y < 120; ++y)
        for (unsigned x = 0; x < 320; x += 2) {
          base[98304 + y * 384 + x] = 96;
          base[98304 + y * 384 + x + 1] = 160;
        }
      if (badPixels)
        base[0] = 0;
      if (wrongIova)
        b[2] += 4096;
      std::vector<std::vector<uint32_t>> ps = {packet(0x01000009, 0, 2, 5, b), packet(0x03000162, 0, 2, 1, {1})};
      if (corrupt)
        ps.push_back(packet(0x06000002, 2, 2, 0));
      if (sessionError)
        ps.push_back(packet(0x04000001, 4, 0, 0));
      if (systemError)
        ps.push_back(packet(0x05000001, 8, 0, 0));
      reply(ps);
      if (!dropLast) {
        b = raws.front();
        b[10] = 0x10000000;
        reply({packet(0x01000009, 0, 2, 5, b)});
      }
      return 0;
    }
    if (type == 0x01000006) {
      CHECK(flags == 7);
      ++stops;
      if (!dropStop)
        reply({packet(type, 1, port, 0)});
      return 0;
    }
    if (type == 0x01000004) {
      CHECK(flags == 7 && !port);
      ++closes;
      if (!dropClose) {
        reply({packet(type, 1, 0, 0)});
        if (late)
          reply({packet(0x03000162, 0, 2, 1, {1})});
      }
      return 0;
    }
    // Verify every payload category of the pinned property/subscription contract independently of the implementation's builder.
    if (type == 0x0100000b) {
      CHECK(flags == 3 && payload == 11 && (p[8] == 1 || p[8] == 2));
      subscriptions.emplace_back(p+8,p+p[0]/4);
    } else {
      CHECK(type > 0x03000000 && type < 0x03ffffff && flags == 0);
      properties.push_back({type,port,payload,p[8],p[0]>=40?p[9]:0});
    }
    return 0;
  }
};
static void layoutTests()
{
  Layout l;
  CHECK(l.init());
  CHECK(l.used == 141 && l.bytes == 56623104 && l.bytes < kArenaBytes);
  CHECK(scratchBytes(1, 4) == 172544 && scratchBytes(1, 64) == 2753024);
  std::vector<uint64_t> words(vsmmu::kMaxSessionTablePages * 512), pages(kArenaPages), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < pages.size(); ++i)
    pages[i] = 0x900000000ull + uint64_t((i * 7907) % kArenaPages) * 4096;
  for (unsigned i = 0; i < uc.size(); ++i)
    uc[i] = 0x8d0000000ull + uint64_t(i) * 4096;
  vsmmu::Tables t{words.data(), 0x8e0000000ull, vsmmu::kMaxSessionTablePages};
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), 0x8e1000000ull));
  CHECK(buildArena(t, l, pages.data()));
  for (unsigned i = 0; i < l.used; ++i) {
    const auto &b = l.buf[i];
    CHECK(vsmmu::walk(t, b.iova() + b.capacity - 1) == pages[(b.off + b.capacity - 1) / 4096] + ((b.capacity - 1) & 4095));
    CHECK(vsmmu::walk(t, b.iova() + ((b.capacity + 16383) & ~16383u)) == 0);
  }
  CHECK(vsmmu::walk(t, kArenaBase - 1) == 0x8e1000fffull);
  CHECK(vsmmu::walk(t, kArenaBase + kArenaBytes) == 0);
  auto original = pages[0];
  pages[0] = 1;
  CHECK(!buildArena(t, l, pages.data()));
  pages[0] = original;
  // Capacity, geometry and count boundaries fail before any DMA use.
  Psc p;
  CHECK(p.supported());
  p.n = 0;
  CHECK(!p.supported());
  p.n = 65;
  CHECK(!p.supported());
  p.n = 64;
  CHECK(p.supported());
  p.crop[1] = 1;
  CHECK(!p.supported());
}
static void happy(unsigned n)
{
  Peer p;
  p.n = n;
  p.readonly = true;
  Layout l;
  CHECK(l.init());
  l.cpu=p.arena.data();SelfTest<Peer> s(p,l);
  CHECK(s.run() == 0);
  CHECK(!s.r.error && !s.r.close && s.r.closed && s.r.checksum && s.r.decoded == 1);
  CHECK(s.r.etb == 1 && s.r.ebd == 1 && s.r.psc == 1 && s.r.releases == 5 && s.r.last && s.r.drainAck);
  CHECK(p.partial == 2 && p.dpbs == n && p.inputCount == 1 && p.stops == 2 && p.closes == 1 && p.hw.clock < 5000000);
  CHECK(p.comvCounts == std::vector<uint32_t>({4, n}));
  CHECK(p.comvSizes == std::vector<uint32_t>({172544, 43008 * n + 512}));
  CHECK(l.find(Raw, n < 2 ? 1 : n - 1)->readonly);
  CHECK(l.find(Bin, 0)->released && l.find(Bin, 1)->queued);
  CHECK(l.find(Bin, 0)->iova() != l.find(Bin, 1)->iova());
  for (unsigned i = 0; i < p.headers.size(); ++i) {
    CHECK(p.headers[i] == i);
    CHECK(p.packets[i] == i);
  }
}
static void negative(unsigned kind)
{
  Peer p;
  Layout l;
  CHECK(l.init());
  switch (kind) {
  case 0:
    p.dropPsc = true;
    break;
  case 1:
    p.badPixels = true;
    break;
  case 2:
    p.n = 65;
    break;
  case 3:
    p.badPsc = true;
    break;
  case 4:
    p.badRelease = true;
    break;
  case 5:
    p.dropClose = true;
    break;
  case 6:
    p.dropStop = true;
    break;
  case 7:
    p.dropLast = true;
    break;
  case 8:
    p.wrongTimestamp = true;
    break;
  case 9:
    p.wrongIova = true;
    break;
  case 10:
    p.corrupt = true;
    break;
  case 11:
    p.sessionError = true;
    break;
  case 12:
    p.ops.fault = true;
    break;
  case 13:
    p.ops.watchdog = true;
    break;
  case 14:
    p.late = true;
    break;
  case 15:
    p.systemError = true;
    break;
  case 16:
    p.dropDrainAck = true;
    break;
  }
  l.cpu=p.arena.data();SelfTest<Peer> s(p,l);
  CHECK(s.run() != 0);
  CHECK(s.r.error && p.hw.clock <= 8000000);
  CHECK(!s.r.checksum || kind == 5 || kind == 6 || kind == 7 || kind == 14 || kind == 16);
  // Failure never frees a buffer/arena, even after an unacknowledged STOP/CLOSE. Only ownership flags change on RELEASE_DONE.
  CHECK(p.dma.arena == p.arena.data());
  CHECK(l.find(Bitstream, 0)->capacity == 7077888);
  CHECK(p.hw.log.find("V4 PSC-raw resolution ") != std::string::npos);
  if (kind == 11)
    CHECK(s.r.errorType == 0x04000001);
  if (kind == 15)
    CHECK(s.r.error == kErrSysError);
  if (kind == 4)
    CHECK(l.find(Bin, 0)->pendingRelease && !l.find(Bin, 0)->released);
  if (kind == 5)
    CHECK(!s.r.closed && s.r.close != 0);
}
static void malformed()
{
  Peer p;
  Layout l;
  CHECK(l.init());
  l.cpu=p.arena.data();SelfTest<Peer> s(p,l);
  s.deadline = 100000;
  auto pkt = Peer::packet(0x03000162, 0, 2, 1, {1});
  std::vector<uint32_t> b = {68, kSessionId, 0, 0, 0, 0, 0, 1};
  b.insert(b.end(), pkt.begin(), pkt.end());
  CHECK(s.validate(b.data(), 68));
  for (unsigned i = 0; i < 68; ++i)
    CHECK(!s.validate(b.data(), i));
  auto bad = b;
  bad[7] = 0;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[8] = 35;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[11] = 13;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[12] = 3;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[1] = 42;
  CHECK(s.receive(bad.data(), 68) != 0);
  // Wrong bank/offset/session, duplicate buffer return and unsanctioned release cannot mutate a live entry.
  Peer q;
  l.cpu=q.arena.data();SelfTest<Peer> u(q,l);
  u.deadline = 100000;
  u.rawStarted = true;
  auto &raw = *l.find(Raw, 0);
  raw.queued = true;
  std::vector<uint32_t> v = {2, 0, raw.iova(), 0, 0, 147456, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0};
  auto bp = Peer::packet(0x01000009, 0, 2, 5, v);
  std::vector<uint32_t> bb = {128, kSessionId, 0, 0, 0, 0, 0, 1};
  bb.insert(bb.end(), bp.begin(), bp.end());
  CHECK(u.receive(bb.data(), 128) != 0 && !raw.released);
}
static void nativeTests()
{
  // Unlike the fixed V4 fixture, the native worker consumes a copied, normalized
  // external AU and correlates both words of an arbitrary caller token. Holding
  // the descriptor does not STOP/CLOSE or change any DMA ownership flags.
  for (uint64_t token : {0x1020304050607080ull, 0x55ull}) {
    Peer p; p.n = 9;
    uint8_t sample[252], normalized[287];
    vtwire::put32(sample, 248); memcpy(sample + 4, kAccessUnit + 38, 248);
    CHECK(vtcontract::normalize(sample, sizeof sample, normalized, sizeof normalized) == sizeof normalized);
    p.expectedInput.assign(normalized, normalized + sizeof normalized); p.expectedToken = token;
    Layout l; CHECK(l.init()); l.cpu=p.arena.data();SelfTest<Peer> tx(p,l);
    CHECK(tx.nativeInput(0x56351234, normalized, sizeof normalized, token));
    CHECK(tx.transaction() == 0 && tx.r.decoded == 1 && tx.r.drainAck && tx.r.last);
    CHECK(p.activeSid == 0x56351234 && p.stops == 0 && p.closes == 0);
    CHECK(tx.r.rawIndex < 9 && tx.r.rawBytes == kRawBytes);
    CHECK(!tx.nativeInput(0x56350002, normalized, sizeof normalized, token + 1));
    CHECK(tx.shutdown() == 0 && p.closes == 1 && p.stops == 2);
    CHECK(p.dma.arena == p.arena.data()); // only the PAS/domain owner may free it
  }
}
// Sessions share one message queue: whichever session pumps hands every other session its own messages; an error in one
// message ends only the session it names, a message for no open session is dropped, and a system error ends every session.
static void routingTests()
{
  Peer p;
  Layout la, lb;
  CHECK(la.init() && lb.init());
  la.cpu = p.arena.data();
  lb.cpu = p.arena.data();
  SelfTest<Peer> a(p, la), b(p, lb);
  a.streaming = b.streaming = true;
  a.sessionId = 0x56360001;
  b.sessionId = 0x56360002;
  CHECK(p.router.add(a.sessionId, &a, &SelfTest<Peer>::routed) && p.router.add(b.sessionId, &b, &SelfTest<Peer>::routed));
  a.deadline = b.deadline = UINT64_MAX;
  // A session error for b, read by a's pump, ends b only: b closes by STOP/CLOSE (sessionRecoverable), a goes on.
  p.reply({Peer::packet(Stop, 4, 1, 0)}, b.sessionId);
  p.reply({Peer::packet(Stop, 4, 1, 0)}, 0x56360003);
  CHECK(a.pump() == 0 && !a.r.error && b.r.error == kErrHfi && !b.coreFatal);
  CHECK(p.router.delivered == 1 && p.router.dropped == 1);
  CHECK(b.sessionRecoverable() && a.sessionRecoverable());
  CHECK(b.pump() == kErrHfi && b.pump() == 0 && a.pump() == 0);
  // Either session's pump serves the other.
  p.reply({Peer::packet(Stop, 4, 1, 0)}, a.sessionId);
  CHECK(b.pump() == 0 && p.router.delivered == 2);
  CHECK(a.r.error == kErrHfi && a.pump() == kErrHfi && a.pump() == 0);
  // A session's route ends with it; its late messages are dropped.
  {
    SelfTest<Peer> c(p, lb);
    c.sessionId = 0x56360004;
    CHECK(p.router.add(c.sessionId, &c, &SelfTest<Peer>::routed));
  }
  p.reply({Peer::packet(Stop, 4, 1, 0)}, 0x56360004);
  CHECK(a.pump() == 0 && p.router.dropped == 2 && p.router.delivered == 2);
  // At most one route per session the core admits.
  std::vector<std::unique_ptr<SelfTest<Peer>>> more;
  for (unsigned i = 2; i < vload::kMaxSessions; ++i) {
    more.emplace_back(new SelfTest<Peer>(p, lb));
    CHECK(p.router.add(0x56360100 + i, more.back().get(), &SelfTest<Peer>::routed));
  }
  SelfTest<Peer> extra(p, lb);
  CHECK(!p.router.add(0x56360200, &extra, &SelfTest<Peer>::routed));
  // A system error, read by whichever session pumps, ends every session.
  std::vector<uint32_t> sys = {64, 0, 0xdddd, 0, 0, 0, 0, 1};
  const auto error = Peer::packet(0x05000001, 8, 0, 0);
  sys.insert(sys.end(), error.begin(), error.end());
  CHECK(hfi::write(p.mem, hfi::kMsgq, sys.data(), sys[0], [] {}) == 0);
  CHECK(a.pump() == kErrSysError && a.coreFatal && p.router.fatal == kErrSysError);
  CHECK(b.pump() == kErrSysError && b.coreFatal);
  CHECK(!a.sessionRecoverable() && !b.sessionRecoverable());
}
static void generalGeometryTests() {
  Peer p;Layout layout;CHECK(layout.initCodec(caps::CodecId::Avc,1920,1088,8));layout.cpu=p.arena.data();SelfTest<Peer> tx(p,layout);
  tx.streaming=true;tx.activeWidth=1920;tx.activeHeight=1080;
  tx.expectedProfile=4;tx.expectedLevel=11;
  tx.psc.resolution=0x07800440;tx.psc.crop[0]=0;tx.psc.crop[1]=8;
  tx.psc.returned=0x2a;
  tx.psc.poc=tx.expectedPoc;tx.psc.profile=4;tx.psc.level=11;tx.psc.n=16;
  CHECK(tx.pscSupported());
  tx.psc.returned=0x0a;CHECK(!tx.pscSupported());tx.psc.returned=0x2a;
  tx.psc.n=17;CHECK(!tx.pscSupported());tx.psc.n=16;
  tx.psc.crop[1]=7;CHECK(!tx.pscSupported());tx.psc.crop[1]=10;CHECK(!tx.pscSupported());
  tx.psc.crop[1]=8;CHECK(tx.adoptPscGeometry());
  tx.psc.resolution=0x07800438;tx.psc.crop[1]=0;
  CHECK(tx.pscSupported() && tx.adoptPscGeometry());
  CHECK(layout.geo.stride==1920 && layout.geo.scanlines==1088 && layout.rawBytes()==3133440);
  CHECK(layout.find(Raw,3)->size==3133440 && layout.find(Dpb,15)->size==3153920);
  std::vector<uint64_t> words(vsmmu::kMaxSessionTablePages*512),pages(kArenaPages),uc(vsmmu::kUcPages);
  for(unsigned i=0;i<pages.size();++i)pages[i]=0x900000000ull+4096ull*i;
  for(unsigned i=0;i<uc.size();++i)uc[i]=0x8d0000000ull+4096ull*i;
  vsmmu::Tables tables{words.data(),0x8e0000000ull,vsmmu::kMaxSessionTablePages};
  CHECK(vsmmu::build(tables,uc.data(),unsigned(uc.size()),0x8e1000000ull));
  CHECK(buildArena(tables,layout,pages.data()));
  // Exercise the newly added L3 tables beyond the old 64 MiB aperture.
  const auto *last=layout.find(Dpb,15);CHECK(last && last->off>64*1024*1024);
  CHECK(vsmmu::walk(tables,last->iova()+last->capacity-1)==pages[(last->off+last->capacity-1)/4096]+((last->capacity-1)&4095));
  CHECK(!vsmmu::walk(tables,last->iova()+((last->capacity+16383)&~16383u)));
  CHECK(!vsmmu::walk(tables,kArenaBase+kArenaBytes));
  // refs=16 H.264 stream (minDpb=16) reserves 20 DPB slots so firmware PSC N=18 passes cleanly.
  {
    Peer p16;Layout l16;CHECK(l16.initCodec(caps::CodecId::Avc,1920,1088,8,16));
    l16.cpu=p16.arena.data();SelfTest<Peer> tx16(p16,l16);
    tx16.streaming=true;tx16.activeWidth=1920;tx16.activeHeight=1080;
    tx16.expectedProfile=4;tx16.expectedLevel=15;
    tx16.psc.resolution=0x07800440;tx16.psc.crop[0]=0;tx16.psc.crop[1]=8;
    tx16.psc.returned=0x2a;tx16.psc.poc=0;tx16.psc.profile=4;tx16.psc.level=15;tx16.psc.n=18;
    CHECK(tx16.pscSupported() && tx16.dpbQueueCount()==18 && tx16.rawQueueCount()==4);
    tx16.psc.n=21;CHECK(!tx16.pscSupported());
  }
}
static void hevcProtocolTests() {
  // The independent peer returns HEVC-only PSC fields and firmware N, then an
  // owned RAW without DRAIN. It is a protocol test, not firmware decode proof.
  for(uint32_t depth : {8u,10u})for(uint32_t kind : {1u,0x10u,0x20u,0x40u}) {
    Peer p;p.hevc=true;p.depth=depth;p.hevcPicture=kind;p.firmwareMinimum=6;
    CHECK(p.hg.configure(caps::CodecId::Hevc,320,256,depth));
    Layout layout;CHECK(layout.initCodec(caps::CodecId::Hevc,320,256,depth));p.expectedInputCap=layout.inputBytes();layout.cpu=p.arena.data();SelfTest<Peer> tx(p,layout);
    for(unsigned i=0;i<layout.rawCount;++i) {
      const auto &raw=*layout.find(Raw,i);
      std::fill(p.arena.begin()+raw.off,p.arena.begin()+raw.off+raw.capacity,0x5c);
    }
    tx.streaming=true;tx.activeWidth=320;tx.activeHeight=256;tx.expectedDepth=depth;
    tx.expectedProfile=depth==10?2:0;tx.expectedLevel=4;tx.expectedTier=0;
    tx.psc.resolution=0x01400100;tx.psc.depth=(depth<<16)|depth;tx.psc.profile=tx.expectedProfile;
    tx.psc.level=4;tx.psc.tier=0;tx.initialPsc=tx.psc;
    tx.sessionId=0x5635abcd;tx.checkGolden=false;tx.accessUnit=nullptr;tx.accessUnitBytes=0;
    CHECK(tx.prepareInput()==0 && p.inputCount==0 && !p.raw && tx.ledger.pending==0);
    p.hw.clock+=10000000;
    CHECK(tx.pump()==0 && tx.deadline==UINT64_MAX);
    CHECK(tx.nativeInput(0x5635abcd,kAccessUnit,sizeof kAccessUnit,kTimestamp));
    CHECK(tx.transaction()==0 && tx.pump()==0);
    bool pristine=true;
    for(unsigned i=0;i<layout.rawCount;++i) {
      const auto &raw=*layout.find(Raw,i);
      for(unsigned j=0;j<raw.capacity;++j)pristine&=p.arena[raw.off+j]==0x5c;
    }
    CHECK(pristine); // this peer returns FBD metadata without writing pixels
    CHECK(tx.psc.n==6 && tx.psc.returned==0x7ae && tx.r.psc==1 && tx.r.decoded==1);
    CHECK(p.partial==2 && p.releaseCount==5 && p.dpbs==6 && p.raws.size()==4);
    CHECK(p.comvCounts==std::vector<uint32_t>({4,6}));
    SelfTest<Peer>::OutputFrame output;CHECK(tx.popOutput(output));
    CHECK(output.token==kTimestamp && output.bytes==((kind&0x40)?0:p.hg.raw));
    CHECK(tx.releaseOutput(output.index,output.token)==0);
    bool codec=false,format=false,stride=false,tier=false;
    for(const auto &v:p.properties) {
      if(v[0]==0x03000100)codec=v[3]==3 && v[2]==9;
      if(v[0]==0x03000101)format=v[3]==(depth==10?3u:1u);
      if(v[0]==0x03000104)stride=v[3]==((p.hg.stride/(depth==10?2:1))<<16|p.hg.scanlines);
      if(v[0]==kHevcTier)tier=true;
      CHECK(v[0]!=0x03000120 && v[0]!=0x03000128);
    }
    CHECK(codec&&format&&stride&&tier);
    for(const auto &v:p.subscriptions)for(unsigned i=1;i<v.size();++i)CHECK(v[i]!=0x03000120 && v[i]!=0x03000128);
    CHECK(tx.shutdown()==0 && tx.r.stopRaw && tx.r.stopInput && tx.r.closed);
  }
  // A 4K10 returned PSC may shrink coded2176 to2160 only if all capacities
  // still fit. Only buffer/format-sizing fields (resolution, crop, depth, N)
  // are required; profile/level/tier are adopted like Linux iris.
  Peer p;Layout layout;CHECK(layout.initCodec(caps::CodecId::Hevc,3840,2176,10));layout.cpu=p.arena.data();SelfTest<Peer> tx(p,layout);
  tx.streaming=true;tx.activeWidth=3840;tx.activeHeight=2160;tx.expectedDepth=10;tx.expectedProfile=2;tx.expectedLevel=11;tx.expectedTier=1;
  tx.psc.resolution=(3840u<<16)|2160;tx.psc.depth=0x000a000a;tx.psc.profile=2;tx.psc.level=11;tx.psc.tier=1;tx.psc.n=layout.maxN();tx.psc.returned=0x7ae;
  CHECK(tx.pscSupported());
  for(unsigned bit:{1u,3u,5u}) {tx.psc.returned^=1u<<bit;CHECK(!tx.pscSupported());tx.psc.returned^=1u<<bit;}
  for(unsigned bit:{2u,7u,8u,10u}) {tx.psc.returned^=1u<<bit;CHECK(tx.pscSupported());tx.psc.returned^=1u<<bit;}
  tx.psc.n=layout.maxN()+1;CHECK(!tx.pscSupported());tx.psc.n=layout.maxN();
  tx.psc.depth=0x00080008;CHECK(!tx.pscSupported());tx.psc.depth=0x000a000a;
  tx.psc.tier=0;CHECK(tx.pscSupported());tx.psc.tier=1;
  CHECK(tx.adoptPscGeometry() && tx.rawPixelStride()==3840 && tx.rawStride()==7680 && layout.rawBytes()==25067520);
  // Rejected PSC still preserves both crop words and the full returned mask
  // before the first-error line; this is the evidence needed on the first boot.
  Peer bad;Layout small;CHECK(small.initCodec(caps::CodecId::Hevc,320,256,8));small.cpu=bad.arena.data();SelfTest<Peer> rejected(bad,small);
  rejected.streaming=true;rejected.activeWidth=320;rejected.activeHeight=256;
  rejected.r.stage=FirstPsc;rejected.deadline=UINT64_MAX;
  bad.reply({Peer::packet(Settings,0,1,0),Peer::packet(0x03000103,0,1,1,{0x01400100}),
    Peer::packet(0x03000105,0,1,13,{0,2}),Peer::packet(0x0300010f,0,1,1,{0x00080008}),
    Peer::packet(0x03000124,0,1,1,{6}),Peer::packet(0x03000107,0,1,9,{0}),
    Peer::packet(0x03000108,0,1,9,{4}),Peer::packet(kHevcTier,0,1,9,{0})},rejected.sessionId);
  CHECK(rejected.pump()==kErrHfi && rejected.r.psc==0);
  const auto observed=bad.hw.log.find("V11 PSC observed codec 2 port 1 returned 000005ae res 01400100 crop 00000000/00000002 depth 00080008 N 6 profile 0 level 4 tier 0");
  CHECK(observed!=std::string::npos && observed<bad.hw.log.find("V4 first-error"));
}
static void vp9AndAv1SessionTests() {
  // 1. VP9: verify HFI codec ID 5, STAGE_2 for iris_res_is_less_than(...,1280,720)==false (even 1280x540),
  //    PARTIAL queued, 16 DPB / 4 RAW, NOSHOW FBD drops+requeues RAW keeping caller token, and EBD NO_OUTPUT.
  {
    Peer p; p.generalArena = true; p.expectedReleases = 3;
    Layout layout; CHECK(layout.initCodec(caps::CodecId::Vp9, 1280, 540, 8));
    p.hg = layout.geo;
    layout.cpu=p.arena.data();SelfTest<Peer> tx(p,layout);
    tx.streaming = true; tx.activeWidth = 1280; tx.activeHeight = 540; tx.expectedDepth = 8;
    tx.expectedProfile = 0; tx.expectedLevel = 8; tx.checkGolden = false;
    tx.psc.resolution = (1280u << 16) | 540u; tx.psc.depth = 0x00080008; tx.psc.n = 9;
    tx.psc.crop[0] = 0; tx.psc.crop[1] = 0; tx.initialPsc = tx.psc;
    CHECK(tx.prepareInput() == 0);
    bool seenCodec5 = false, seenStage2 = false, seenNoOutputSub = false, seenColor = false;
    bool seenDefaultRes = false;
    uint32_t prePscLineSize = 0;
    for (const auto &v : p.properties) {
      if (v[0] == 0x03000100) { CHECK(v[3] == hfi::kHfiCodecDecodeVp9); seenCodec5 = true; }
      if (v[0] == 0x03000103) { CHECK(v[3] == ((kDefaultWidth << 16) | kDefaultHeight)); seenDefaultRes = true; }
      if (v[0] == 0x0300010a) { CHECK(v[3] == 2); seenStage2 = true; }
      if (v[0] == 0x03000155) seenColor = true;
      CHECK(v[0] != 0x03000193 && v[0] != 0x03000120 && v[0] != 0x03000128 && v[0] != kHevcTier);
    }
    for (const auto &v : p.subscriptions)
      if (v.size() >= 2 && v[0] == 2 && v[1] == hfi::kHfiPropNoOutput) seenNoOutputSub = true;
    CHECK(seenCodec5 && seenDefaultRes && seenStage2 && !seenColor && seenNoOutputSub);
    CHECK(layout.find(Line, 0));
    CodecGeometry defVp9; CHECK(defVp9.configure(caps::CodecId::Vp9, kDefaultWidth, kDefaultHeight, 8));
    prePscLineSize = layout.find(Line, 0)->size;
    CHECK(prePscLineSize == defVp9.line);
    CHECK(layout.find(Partial, 0) && layout.find(Partial, 0)->queued && layout.find(Partial, 0)->size == defVp9.partial);

    // Whole VP9 superframe [altref+show] with caller token: altref triggers NOSHOW FBD which re-queues
    // RAW and keeps token in ledger; subsequent shown FBD delivers picture cleanly.
    p.raw = p.resumed = true;
    tx.r.stage = Output; tx.psc = tx.initialPsc; tx.rawStarted = true;
    auto *bRaw = layout.find(Raw, 0); bRaw->queued = true;
    const uint64_t sfTok = 88888;
    CHECK(tx.ledger.accept(sfTok) && tx.ledger.submit(sfTok, 0));
    std::vector<uint32_t> noshowBuf = {Raw, 0, bRaw->iova(), 0, 0, bRaw->size, 0, 0, uint32_t(sfTok), uint32_t(sfTok >> 32), 0, 0, 0, 0, 0, 0};
    p.reply({Peer::packet(0x01000009, 0, 2, 5, noshowBuf), Peer::packet(0x03000162, 0, 2, 1, {hfi::kHfiPictureNoshow})}, tx.sessionId);
    CHECK(tx.pump() == 0 && bRaw->queued && tx.outputCount == 0 && tx.ledger.find(sfTok));
    auto shownBuf = noshowBuf; shownBuf[7] = layout.rawBytes(); bRaw->queued = true;
    p.reply({Peer::packet(0x01000009, 0, 2, 5, shownBuf), Peer::packet(0x03000162, 0, 2, 1, {2})}, tx.sessionId);
    CHECK(tx.pump() == 0 && tx.outputCount == 1);
    SelfTest<Peer>::OutputFrame out;
    CHECK(tx.popOutput(out) && out.token == sfTok && out.index == 0 && out.bytes == layout.rawBytes());
    CHECK(tx.releaseOutput(out.index, out.token) == 0);

    // Standalone HFI_PROP_NO_OUTPUT on EBD still emits index ~0u noOutput cleanly.
    const uint64_t visTok = 77777;
    CHECK(tx.ledger.accept(visTok) && tx.ledger.submit(visTok, 1));
    auto *bIn = layout.find(Bitstream, 1); bIn->queued = true;
    std::vector<uint32_t> ebdBuf = {Bitstream, 1, bIn->iova(), 0, 0, bIn->size, 0, 0, uint32_t(visTok), uint32_t(visTok >> 32), 0, 0, 0, 0, 0, 0};
    p.reply({Peer::packet(hfi::kHfiPropNoOutput, 0, 1, 0), Peer::packet(0x01000009, 0, 1, 5, ebdBuf)}, tx.sessionId);
    CHECK(tx.pump() == 0);
    CHECK(tx.popOutput(out) && out.token == visTok && out.index == ~0u && out.bytes == 0);
    CHECK(tx.ledger.retire(visTok));
  }
  // 1b. VP9 4K PSC from run-d49 (codec 3 port 1 returned 000001ae res 0f000870 crop 0/0 depth 00080008 N 11)
  //     and VP9 1080p PSC with omitted CROP_OFFSETS (returned 000001aa) when coded 1920x1088 -> active 1920x1080.
  {
    Peer p; p.generalArena = true;
    Layout layout; CHECK(layout.initCodec(caps::CodecId::Vp9, 3840, 2160, 8, 9));
    layout.cpu=p.arena.data();SelfTest<Peer> tx(p,layout);
    tx.streaming = true; tx.activeWidth = 3840; tx.activeHeight = 2160; tx.expectedDepth = 8;
    tx.expectedProfile = 0; tx.expectedLevel = 8; tx.expectedTier = 0; tx.checkGolden = false;
    tx.r.stage = FirstPsc; tx.deadline = UINT64_MAX;
    p.reply({Peer::packet(Settings, 0, 1, 0),
             Peer::packet(0x03000103, 0, 1, 1, {0x0f000870u}),
             Peer::packet(0x03000105, 0, 1, 13, {0u, 0u}),
             Peer::packet(0x0300010f, 0, 1, 1, {0x00080008u}),
             Peer::packet(0x03000124, 0, 1, 1, {11u}),
             Peer::packet(0x03000107, 0, 1, 9, {0u}),
             Peer::packet(0x03000108, 0, 1, 9, {8u})}, tx.sessionId);
    CHECK(tx.pump() == 0 && tx.r.psc == 1);
    CHECK(tx.psc.returned == 0x000001aeu && tx.psc.n == 11u);
    CHECK(tx.adoptPscGeometry() && tx.dpbQueueCount() == 11u && tx.rawQueueCount() == 4u);

    Peer p1080; p1080.generalArena = true;
    Layout l1080; CHECK(l1080.initCodec(caps::CodecId::Vp9, 1920, 1088, 8, 9));
    l1080.cpu=p1080.arena.data();SelfTest<Peer> tx1080(p1080,l1080);
    tx1080.streaming = true; tx1080.activeWidth = 1920; tx1080.activeHeight = 1080; tx1080.expectedDepth = 8;
    tx1080.expectedProfile = 0; tx1080.expectedLevel = 6; tx1080.expectedTier = 0; tx1080.checkGolden = false;
    tx1080.initialPsc.crop[0] = 0; tx1080.initialPsc.crop[1] = 8; // stale coded-height padding from prepare
    tx1080.r.stage = FirstPsc; tx1080.deadline = UINT64_MAX;
    p1080.reply({Peer::packet(Settings, 0, 1, 0),
                 Peer::packet(0x03000103, 0, 1, 1, {(1920u << 16) | 1080u}),
                 Peer::packet(0x0300010f, 0, 1, 1, {0x00080008u}),
                 Peer::packet(0x03000124, 0, 1, 1, {11u}),
                 Peer::packet(0x03000107, 0, 1, 9, {0u}),
                 Peer::packet(0x03000108, 0, 1, 9, {6u})}, tx1080.sessionId);
    CHECK(tx1080.pump() == 0 && tx1080.r.psc == 1);
    CHECK(tx1080.psc.returned == 0x000001aau && tx1080.psc.crop[0] == 0u && tx1080.psc.crop[1] == 0u);
    CHECK(tx1080.adoptPscGeometry() && tx1080.dpbQueueCount() == 11u && tx1080.rawQueueCount() == 4u);
  }
  // 2. AV1: verify HFI codec ID 7, STAGE_1 for <1280x720, DRAP & OP_POINT props, WORST_* output sub, 11 DPB / 4 RAW, PARTIAL buf,
  //    post-PSC COMV uses fw_min_count (psc.n), and AV1 NOSHOW FBD shares the exact VP9 drop/requeue rule.
  {
    Peer p; p.generalArena = true; p.expectedReleases = 4;
    Layout layout; CHECK(layout.initCodec(caps::CodecId::Av1, 640, 480, 10));
    p.hg = layout.geo;
    layout.cpu=p.arena.data();SelfTest<Peer> tx(p,layout);
    tx.streaming = true; tx.activeWidth = 640; tx.activeHeight = 480; tx.expectedDepth = 10;
    tx.expectedProfile = 0; tx.expectedLevel = 8; tx.expectedTier = 0; tx.checkGolden = false;
    tx.psc.resolution = (640u << 16) | 480u; tx.psc.depth = 0x000a000a; tx.psc.n = 11; tx.initialPsc = tx.psc;
    CHECK(tx.prepareInput() == 0);
    bool seenCodec7 = false, seenStage1 = false, seenDrap = false, seenOpPoint = false, seenDefaultRes = false;
    for (const auto &v : p.properties) {
      if (v[0] == 0x03000100) { CHECK(v[3] == hfi::kHfiCodecDecodeAv1); seenCodec7 = true; }
      if (v[0] == 0x03000103) { CHECK(v[3] == ((kDefaultWidth << 16) | kDefaultHeight)); seenDefaultRes = true; }
      if (v[0] == 0x0300010a) { CHECK(v[3] == 1); seenStage1 = true; }
      if (v[0] == hfi::kHfiPropAv1DrapConfig) { CHECK(v[3] == 0); seenDrap = true; }
      if (v[0] == hfi::kHfiPropAv1OpPoint) { CHECK(v[3] == 0); seenOpPoint = true; }
    }
    CHECK(seenCodec7 && seenDefaultRes && seenStage1 && seenDrap && seenOpPoint);
    CodecGeometry defAv1; CHECK(defAv1.configure(caps::CodecId::Av1, kDefaultWidth, kDefaultHeight, 10));
    CHECK(layout.find(Partial, 0) && layout.find(Partial, 0)->queued && layout.find(Partial, 0)->size == defAv1.partial);
    CHECK(layout.find(Comv, 0) && layout.find(Comv, 0)->queued && layout.find(Comv, 0)->size == defAv1.scratchBytes(1, 11));
    CHECK(!layout.find(NonComv, 0));
    CHECK(tx.dpbQueueCount() == 11 && tx.rawQueueCount() == 4);

    // AV1 NOSHOW FBD during Output drops RAW + retains token until shown frame.
    p.raw = p.resumed = true;
    tx.r.stage = Output; tx.rawStarted = true;
    auto *bRaw = layout.find(Raw, 0); bRaw->queued = true;
    const uint64_t av1Tok = 99999;
    CHECK(tx.ledger.accept(av1Tok) && tx.ledger.submit(av1Tok, 0));
    std::vector<uint32_t> noshowBuf = {Raw, 0, bRaw->iova(), 0, 0, bRaw->size, 0, 0, uint32_t(av1Tok), uint32_t(av1Tok >> 32), 0, 0, 0, 0, 0, 0};
    p.reply({Peer::packet(0x01000009, 0, 2, 5, noshowBuf), Peer::packet(0x03000162, 0, 2, 1, {hfi::kHfiPictureNoshow})}, tx.sessionId);
    CHECK(tx.pump() == 0 && bRaw->queued && tx.outputCount == 0 && tx.ledger.find(av1Tok));
    // Streaming non-LAST empty RAW without NOSHOW recycles RAW and preserves pending token.
    auto emptyBuf = noshowBuf; emptyBuf[8] = 0; emptyBuf[9] = 0;
    p.reply({Peer::packet(0x01000009, 0, 2, 5, emptyBuf), Peer::packet(0x03000162, 0, 2, 1, {0})}, tx.sessionId);
    CHECK(tx.pump() == 0 && bRaw->queued && tx.outputCount == 0 && tx.ledger.find(av1Tok));
    auto shownBuf = noshowBuf; shownBuf[7] = layout.rawBytes(); bRaw->queued = true;
    p.reply({Peer::packet(0x01000009, 0, 2, 5, shownBuf), Peer::packet(0x03000162, 0, 2, 1, {1})}, tx.sessionId);
    CHECK(tx.pump() == 0 && tx.outputCount == 1);
    SelfTest<Peer>::OutputFrame out;
    CHECK(tx.popOutput(out) && out.token == av1Tok && out.index == 0);
    CHECK(tx.releaseOutput(out.index, out.token) == 0 && tx.ledger.ebd(0));

    // AV1 hidden-frame-only TU (kFlagNoShow) retires cleanly as null-image output on NOSHOW or empty RAW.
    for (uint32_t picKind : {hfi::kHfiPictureNoshow, 0u}) {
      const uint64_t hiddenTok = 100001 + picKind;
      CHECK(tx.ledger.accept(hiddenTok, 1u | stream::kFlagNoShow) && tx.ledger.submit(hiddenTok, 0));
      bRaw->queued = true;
      std::vector<uint32_t> hiddenBuf = {Raw, 0, bRaw->iova(), 0, 0, bRaw->size, 0, 0, uint32_t(hiddenTok), uint32_t(hiddenTok >> 32), 0, 0, 0, 0, 0, 0};
      p.reply({Peer::packet(0x01000009, 0, 2, 5, hiddenBuf), Peer::packet(0x03000162, 0, 2, 1, {picKind})}, tx.sessionId);
      CHECK(tx.pump() == 0 && tx.outputCount == 1);
      CHECK(tx.popOutput(out) && out.token == hiddenTok && out.index == 0 && out.bytes == 0);
      CHECK(tx.releaseOutput(out.index, out.token) == 0 && tx.ledger.ebd(0) && !tx.ledger.find(hiddenTok));
    }

    // AV1 HFI_PICTURE_S (0x80) and show_existing_frame (picture == 0 with full RAW) both complete cleanly.
    for (uint32_t picKind : {hfi::kHfiPictureS, 0u}) {
      const uint64_t picTok = 200001 + picKind;
      CHECK(tx.ledger.accept(picTok) && tx.ledger.submit(picTok, 0));
      bRaw->queued = true;
      std::vector<uint32_t> fullBuf = {Raw, 0, bRaw->iova(), 0, 0, bRaw->size, 0, layout.rawBytes(), uint32_t(picTok), uint32_t(picTok >> 32), 0, 0, 0, 0, 0, 0};
      p.reply({Peer::packet(0x01000009, 0, 2, 5, fullBuf), Peer::packet(0x03000162, 0, 2, 1, {picKind})}, tx.sessionId);
      CHECK(tx.pump() == 0 && tx.outputCount == 1);
      CHECK(tx.popOutput(out) && out.token == picTok && out.index == 0 && out.bytes == layout.rawBytes());
      CHECK(tx.releaseOutput(out.index, out.token) == 0 && tx.ledger.ebd(0));
    }
  }
}
static void hevcSPictureAndEmptyRawTests() {
  Peer p; p.hevc = true; p.depth = 8; p.hevcPicture = hfi::kHfiPictureS; p.firmwareMinimum = 4;
  CHECK(p.hg.configure(caps::CodecId::Hevc, 320, 256, 8));
  Layout layout; CHECK(layout.initCodec(caps::CodecId::Hevc, 320, 256, 8));
  p.expectedInputCap = layout.inputBytes();
  layout.cpu=p.arena.data();SelfTest<Peer> tx(p,layout);
  tx.streaming = true; tx.activeWidth = 320; tx.activeHeight = 256; tx.expectedDepth = 8;
  tx.expectedProfile = 0; tx.expectedLevel = 4; tx.expectedTier = 0;
  tx.psc.resolution = 0x01400100; tx.psc.depth = 0x00080008; tx.psc.profile = 0;
  tx.psc.level = 4; tx.psc.tier = 0; tx.initialPsc = tx.psc;
  tx.sessionId = 0x5635abcd; tx.checkGolden = false; tx.accessUnit = nullptr; tx.accessUnitBytes = 0;
  CHECK(tx.prepareInput() == 0 && tx.nativeInput(0x5635abcd, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  CHECK(tx.transaction() == 0 && tx.pump() == 0);
  SelfTest<Peer>::OutputFrame out;
  CHECK(tx.popOutput(out) && out.token == kTimestamp && out.bytes == p.hg.raw);
  CHECK(tx.releaseOutput(out.index, out.token) == 0);
  // Non-LAST empty RAW without NOSHOW recycles RAW on HEVC as well.
  auto *bRaw = layout.find(Raw, 0); bRaw->queued = true;
  std::vector<uint32_t> emptyBuf = {Raw, 0, bRaw->iova(), 0, 0, bRaw->size, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  p.reply({Peer::packet(0x01000009, 0, 2, 5, emptyBuf), Peer::packet(0x03000162, 0, 2, 1, {0})}, tx.sessionId);
  CHECK(tx.pump() == 0 && bRaw->queued && tx.outputCount == 0);
  CHECK(tx.shutdown() == 0);
}
static void zeroCopySessionRoutingTests() {
  Peer p; p.hevc = true; p.depth = 8; p.hevcPicture = 1; p.firmwareMinimum = 4; p.expectedReleases = 5; p.allowExtRaw = true;
  p.expectedToken = 100;
  p.expectedInput.assign(kAccessUnit, kAccessUnit + sizeof kAccessUnit);
  CHECK(p.hg.configure(caps::CodecId::Hevc, 320, 256, 8));
  Layout layout; CHECK(layout.initCodec(caps::CodecId::Hevc, 320, 256, 8));
  p.expectedInputCap = layout.inputBytes();
  layout.cpu=p.arena.data();SelfTest<Peer> tx(p,layout);
  tx.streaming = true; tx.initialRawCount = 2;
  tx.activeWidth = 320; tx.activeHeight = 256; tx.expectedDepth = 8;
  tx.expectedProfile = 0; tx.expectedLevel = 4; tx.expectedTier = 0;
  tx.psc.resolution = 0x01400100; tx.psc.depth = 0x00080008; tx.psc.profile = 0;
  tx.psc.level = 4; tx.psc.tier = 0; tx.initialPsc = tx.psc;
  tx.sessionId = 0x5635cafe; tx.checkGolden = false;
  CHECK(tx.prepareInput() == 0);
  CHECK(tx.nativeInput(0x5635cafe, kAccessUnit, sizeof kAccessUnit, 100));
  CHECK(tx.transaction() == 0);
  CHECK(p.raws.size() == 2 && tx.findFreeRaw() == 2);
  // Deliver warmup frame 0 and release without requeue -> 1 arena RAW in VPU, slot 0 free.
  auto *b0 = layout.find(Raw, 0);
  std::vector<uint32_t> fbd0 = {Raw, 0, b0->iova(), 0, 0, b0->size, 0, layout.rawBytes(), 100, 0, 0, 0, 0, 0, 0, 0};
  p.reply({Peer::packet(0x01000009, 0, 2, 5, fbd0), Peer::packet(0x03000162, 0, 2, 1, {1})}, tx.sessionId);
  CHECK(tx.pump() == 0);
  SelfTest<Peer>::OutputFrame out;
  CHECK(tx.popOutput(out) && out.index == 0 && out.zeroCopySlot == -1);
  CHECK(tx.releaseOutput(out.index, out.token, 0, -1, false) == 0 && !b0->queued);
  CHECK(tx.findFreeRaw() == 0);

  // Requeue slot 0 with L1[1] external IOVA/slot and verify FBD propagates zeroCopySlot, then Drain+Resume clears extIova.
  const uint32_t zcIova = vsmmu::kZeroCopyBase;
  CHECK(tx.requeueRaw(0, zcIova, 3) == 0 && b0->queued && b0->iova() == zcIova && b0->extSlot == 3);
  CHECK(tx.ledger.accept(200) && tx.ledger.submit(200, 0));
  std::vector<uint32_t> zcFbd = {Raw, 0, zcIova, 0, 0, b0->size, 0, layout.rawBytes(), 200, 0, 0, 0, 0, 0, 0, 0};
  p.reply({Peer::packet(0x01000009, 0, 2, 5, zcFbd), Peer::packet(0x03000162, 0, 2, 1, {1})}, tx.sessionId);
  CHECK(tx.pump() == 0);
  CHECK(tx.popOutput(out) && out.token == 200 && out.index == 0 && out.zeroCopySlot == 3);
  CHECK(tx.releaseOutput(out.index, out.token, 0, -1, false) == 0 && !b0->queued && b0->iova() == kArenaBase + b0->off);

  // Drain + Resume must never re-queue stale external IOVAs.
  auto *b1 = layout.find(Raw, 1);
  CHECK(tx.ledger.accept(300) && tx.ledger.submit(300, 1));
  std::vector<uint32_t> fbd1 = {Raw, 1, b1->iova(), 0, 0, b1->size, 0, layout.rawBytes(), 300, 0, 0, 0, 0, 0, 0, 0};
  p.reply({Peer::packet(0x01000009, 0, 2, 5, fbd1), Peer::packet(0x03000162, 0, 2, 1, {1})}, tx.sessionId);
  CHECK(tx.pump() == 0 && tx.popOutput(out) && tx.releaseOutput(out.index, out.token, 0, -1, false) == 0);
  CHECK(tx.ledger.ebd(0) && tx.ledger.ebd(1));
  CHECK(tx.beginDrain() == 0);
  p.reply({Peer::packet(0x01000007, 1, 1, 0), Peer::packet(0x06000006, 0, 1, 0)}, tx.sessionId);
  CHECK(tx.pump() == 0 && tx.drainStatus() == 1);
  CHECK(tx.requeueRaw(0, zcIova, 3) == 0); // drainAck && last skips buffer() while leaving extIova set until Resume clears it
  p.expectedToken = 400;
  CHECK(tx.streamSubmit(kAccessUnit, sizeof kAccessUnit, 400) == 0);
  for (unsigned i = 0; i < tx.rawQueueCount(); ++i) {
    const auto *br = layout.find(Raw, i);
    CHECK(br->queued && br->extIova == 0 && br->extSlot == -1 && br->iova() == kArenaBase + br->off);
  }
  CHECK(tx.pump() == 0 && tx.ledger.inputsEmpty());
  CHECK(tx.shutdown() == 0);
}
static void directZeroWarmupTests() {
  Peer p; p.hevc = true; p.depth = 8; p.hevcPicture = 1; p.firmwareMinimum = 4; p.expectedReleases = 5; p.allowExtRaw = true;
  p.expectedToken = 100;
  p.expectedInput.assign(kAccessUnit, kAccessUnit + sizeof kAccessUnit);
  CHECK(p.hg.configure(caps::CodecId::Hevc, 320, 256, 8));
  Layout layout; CHECK(layout.initCodec(caps::CodecId::Hevc, 320, 256, 8));
  p.expectedInputCap = layout.inputBytes();
  layout.cpu=p.arena.data();SelfTest<Peer> tx(p,layout);
  tx.streaming = true; tx.initialRawCount = 0;
  tx.activeWidth = 320; tx.activeHeight = 256; tx.expectedDepth = 8;
  tx.expectedProfile = 0; tx.expectedLevel = 4; tx.expectedTier = 0;
  tx.psc.resolution = 0x01400100; tx.psc.depth = 0x00080008; tx.psc.profile = 0;
  tx.psc.level = 4; tx.psc.tier = 0; tx.initialPsc = tx.psc;
  tx.sessionId = 0x5635d001; tx.checkGolden = false;
  CHECK(tx.prepareInput() == 0);
  CHECK(tx.nativeInput(0x5635d001, kAccessUnit, sizeof kAccessUnit, 100));
  CHECK(tx.transaction() == 0);
  // Zero-warmup: nothing queued at Port 2 Start; slot 0 is immediately free for direct bind.
  CHECK(p.raws.empty() && tx.findFreeRaw() == 0);
  auto *b0 = layout.find(Raw, 0);
  const uint32_t zcIova1 = vsmmu::kZeroCopyBase;
  CHECK(tx.requeueRaw(0, zcIova1, 1) == 0 && p.raws.size() == 1 && b0->queued && b0->iova() == zcIova1 && b0->extSlot == 1);

  // NOSHOW on external RAW keeps the same external IOVA/slot when re-queued, then visible FBD delivers it.
  std::vector<uint32_t> noshow = {Raw, 0, zcIova1, 0, 0, b0->size, 0, 0, 100, 0, 0, 0, 0, 0, 0, 0};
  p.reply({Peer::packet(0x01000009, 0, 2, 5, noshow), Peer::packet(0x03000162, 0, 2, 1, {0x40})}, tx.sessionId);
  CHECK(tx.pump() == 0);
  SelfTest<Peer>::OutputFrame out;
  CHECK(tx.popOutput(out) && out.token == 100 && out.bytes == 0 && out.zeroCopySlot == 1);
  CHECK(tx.releaseOutput(out.index, out.token, zcIova1, 1, true) == 0 && b0->queued && b0->iova() == zcIova1 && b0->extSlot == 1);

  CHECK(tx.ledger.accept(200) && tx.ledger.submit(200, 1));
  std::vector<uint32_t> fbd1 = {Raw, 0, zcIova1, 0, 0, b0->size, 0, layout.rawBytes(), 200, 0, 0, 0, 0, 0, 0, 0};
  p.reply({Peer::packet(0x01000009, 0, 2, 5, fbd1), Peer::packet(0x03000162, 0, 2, 1, {1})}, tx.sessionId);
  CHECK(tx.pump() == 0 && tx.popOutput(out) && out.token == 200 && out.bytes == layout.rawBytes() && out.zeroCopySlot == 1);
  CHECK(tx.releaseOutput(out.index, out.token, 0, -1, false) == 0 && !b0->queued && b0->extSlot == -1);
  CHECK(tx.ledger.ebd(1));

  // Per-frame arena fallback does not lock out subsequent frames from zero-copy.
  CHECK(tx.requeueRaw(0, 0, -1) == 0 && b0->queued && b0->iova() == kArenaBase + b0->off && b0->extSlot == -1);
  CHECK(tx.ledger.accept(300) && tx.ledger.submit(300, 0));
  std::vector<uint32_t> fbdArena = {Raw, 0, b0->iova(), 0, 0, b0->size, 0, layout.rawBytes(), 300, 0, 0, 0, 0, 0, 0, 0};
  p.reply({Peer::packet(0x01000009, 0, 2, 5, fbdArena), Peer::packet(0x03000162, 0, 2, 1, {1})}, tx.sessionId);
  CHECK(tx.pump() == 0 && tx.popOutput(out) && out.token == 300 && out.zeroCopySlot == -1);
  CHECK(tx.releaseOutput(out.index, out.token, 0, -1, false) == 0);
  const uint32_t zcIova2 = vsmmu::kZeroCopyBase + ((layout.rawBytes() + 4095u) & ~4095u);
  CHECK(tx.requeueRaw(0, zcIova2, 2) == 0 && b0->queued && b0->iova() == zcIova2 && b0->extSlot == 2);

  // Drain + Resume with initialRawCount=0 clears stale extIova and leaves RAW slots unqueued until bound.
  CHECK(tx.ledger.accept(400) && tx.ledger.submit(400, 1));
  std::vector<uint32_t> fbd2 = {Raw, 0, zcIova2, 0, 0, b0->size, 0, layout.rawBytes(), 400, 0, 0, 0, 0, 0, 0, 0};
  p.reply({Peer::packet(0x01000009, 0, 2, 5, fbd2), Peer::packet(0x03000162, 0, 2, 1, {1})}, tx.sessionId);
  CHECK(tx.pump() == 0 && tx.popOutput(out) && tx.releaseOutput(out.index, out.token, 0, -1, false) == 0);
  CHECK(tx.ledger.ebd(0) && tx.ledger.ebd(1));
  CHECK(tx.beginDrain() == 0);
  p.reply({Peer::packet(0x01000007, 1, 1, 0), Peer::packet(0x06000006, 0, 1, 0)}, tx.sessionId);
  CHECK(tx.pump() == 0 && tx.drainStatus() == 1);
  CHECK(tx.requeueRaw(0, zcIova2, 2) == 0);
  p.expectedToken = 500;
  CHECK(tx.streamSubmit(kAccessUnit, sizeof kAccessUnit, 500) == 0);
  CHECK(!b0->queued && b0->extIova == 0 && b0->extSlot == -1 && tx.findFreeRaw() == 0);
  CHECK(tx.requeueRaw(0, zcIova1, 3) == 0 && b0->queued && b0->iova() == zcIova1 && b0->extSlot == 3);
  CHECK(tx.pump() == 0 && tx.ledger.inputsEmpty());
  CHECK(tx.shutdown() == 0);
}
static void zeroCopyUnbackedRawSafetyTests()
{
  // When layout.zeroCopyRaw is true, RAW slots have capacity=0 (no linear arena backing):
  // - transaction() queues 0 arena RAW buffers even if initialRawCount is non-zero;
  // - requeueRaw(idx, 0, -1) fails closed with kErrHfi instead of pointing VPU at arena offset 0;
  // - requeueRaw(idx, extIova, extSlot) succeeds with an L1[1] IOVA (direct IOSurface or lazy fallback);
  // - requeueRawWithFallback & releaseOutputWithFallback guard drain/cleanup/error and roll back on failure.
  Peer p;
  p.hevc = true;
  p.depth = 10;
  p.hevcPicture = 1;
  p.firmwareMinimum = 6;
  p.expectedReleases = 5;
  p.allowExtRaw = true;
  p.expectedToken = 100;
  p.expectedInput.assign(kAccessUnit, kAccessUnit + sizeof kAccessUnit);
  CHECK(p.hg.configure(caps::CodecId::Hevc, 320, 256, 10));
  Layout layout;
  CHECK(layout.initCodec(caps::CodecId::Hevc, 320, 256, 10, 6, true));
  CHECK(layout.zeroCopyRaw && layout.rawCount == 4u);
  CHECK(layout.find(Raw, 0)->capacity == 0 && layout.find(Raw, 0)->size == layout.rawBytes());
  p.expectedInputCap = layout.inputBytes();
  layout.cpu = p.arena.data();
  SelfTest<Peer> tx(p, layout);
  tx.streaming = true;
  tx.checkGolden = false;
  tx.initialRawCount = 4; // must still queue 0 linear RAW buffers when zeroCopyRaw is true
  tx.expectedDepth = 10;
  tx.expectedProfile = 2;
  tx.expectedLevel = 4;
  tx.expectedTier = 0;
  tx.activeWidth = 320;
  tx.activeHeight = 256;
  tx.psc.depth = 0x000a000au;
  tx.psc.resolution = (320u << 16) | 256u;
  tx.psc.profile = 2;
  tx.psc.level = 4;
  tx.psc.tier = 0;
  tx.initialPsc = tx.psc;
  tx.sessionId = 0x5635d002;
  CHECK(tx.prepareInput() == 0);
  CHECK(tx.nativeInput(tx.sessionId, kAccessUnit, sizeof kAccessUnit, 100));
  CHECK(tx.transaction() == 0);
  CHECK(p.raws.empty());
  CHECK(tx.findFreeRaw() == 0);

  // External L1[1] bind (caller IOSurface or lazy fallback RAW) succeeds and completes cleanly.
  const uint32_t zcIova = vsmmu::kZeroCopyBase;
  Buffer *b0 = layout.find(Raw, 0);
  CHECK(tx.requeueRaw(0, zcIova, 0) == 0 && b0->queued && b0->iova() == zcIova && b0->extSlot == 0);
  std::vector<uint32_t> fbd = {Raw, 0, zcIova, 0, 0, b0->size, 0, layout.rawBytes(), 100, 0, 0, 0, 0, 0, 0, 0};
  p.reply({Peer::packet(0x01000009, 0, 2, 5, fbd), Peer::packet(0x03000162, 0, 2, 1, {1})}, tx.sessionId);
  SelfTest<Peer>::OutputFrame out;
  CHECK(tx.pump() == 0 && tx.popOutput(out) && out.token == 100 && out.zeroCopySlot == 0);
  CHECK(tx.releaseOutput(out.index, out.token, 0, -1, false) == 0 && !b0->queued);

  // Queueing an unbacked RAW buffer without an external L1[1] IOVA MUST fail closed (kErrHfi).
  CHECK(tx.requeueRaw(0, 0, -1) == kErrHfi && !b0->queued);
  tx.r.error = 0;

  // Verify zerocopy::requeueRawWithFallback & releaseOutputWithFallback prevent extSlots inFlight leaks
  // and spurious fallback allocation across drain (drainAck && last), cleanup, error, and failed calls.
  const uint32_t bindBytes = (layout.rawBytes() + 4095u) & ~4095u;
  zerocopy::Slots extSlots;
  CHECK(extSlots.configure(bindBytes));
  uint32_t fbIova = 0;
  int fbSlot = -1;
  unsigned fbAllocCalls = 0, nextFbTag = 0, releaseCalls = 0;
  auto bindDummy = [&](const void *tag, uint32_t *outIova) -> int {
    zerocopy::Reserve r = extSlots.planBind(tag, bindBytes);
    CHECK(r.status == zerocopy::ReserveStatus::Free && r.slot >= 0);
    extSlots.commit(unsigned(r.slot), tag, 0, bindBytes, bindBytes / 4096u,
                    const_cast<void *>(tag));
    if (outIova) *outIova = extSlots.entries[r.slot].iova;
    return r.slot;
  };
  auto ensureFb = [&](uint32_t *outIova, int *outSlot) -> int {
    ++fbAllocCalls;
    ++nextFbTag;
    const void *tag = reinterpret_cast<const void *>(0xfeed0000ull + nextFbTag);
    int s = bindDummy(tag, outIova);
    *outSlot = s;
    fbIova = *outIova;
    fbSlot = s;
    return 0;
  };
  auto releaseInFlight = [&](int slot) {
    ++releaseCalls;
    CHECK(slot >= 0 && extSlots.releaseInFlight(unsigned(slot)));
  };

  // 1. Drain complete (drainAck && last): requeueRawWithFallback must NOT allocate fallback, and must
  //    release any caller-bound direct zero-copy inFlight slot since requeueRaw skips buffer().
  tx.r.drainAck = tx.r.last = true;
  fbAllocCalls = releaseCalls = 0;
  CHECK(zerocopy::requeueRawWithFallback(tx, layout, Raw, 0, 0, -1, fbIova, fbSlot, ensureFb, releaseInFlight) == 0);
  CHECK(fbAllocCalls == 0 && !extSlots.anyInFlight() && !b0->queued && fbSlot == -1);
  uint32_t dirIova = 0;
  const int dirSlot = bindDummy(reinterpret_cast<const void *>(0x1001), &dirIova);
  CHECK(extSlots.anyInFlight());
  CHECK(zerocopy::requeueRawWithFallback(tx, layout, Raw, 0, dirIova, dirSlot, fbIova, fbSlot, ensureFb, releaseInFlight) == 0);
  CHECK(fbAllocCalls == 0 && releaseCalls == 1 && !extSlots.anyInFlight() && !b0->queued && b0->extSlot == -1);

  // 2. Drain complete (drainAck && last): releaseOutputWithFallback with requeue=true must NOT allocate fallback
  //    and must release oldSlot (and distinct nextSlot) exactly once, never double-releasing oldSlot == nextSlot.
  tx.r.drainAck = tx.r.last = false;
  uint32_t liveIova = 0;
  const int liveSlot = bindDummy(reinterpret_cast<const void *>(0x1002), &liveIova);
  CHECK(tx.requeueRaw(0, liveIova, liveSlot) == 0 && b0->queued);
  CHECK(tx.ledger.accept(200) && tx.ledger.submit(200, 0) && tx.ledger.picture(200, 0) && tx.ledger.ebd(0));
  b0->queued = false;
  tx.r.drainAck = tx.r.last = true;
  fbAllocCalls = releaseCalls = 0;
  CHECK(zerocopy::releaseOutputWithFallback(tx, layout, Raw, 0, 200, liveSlot, false, liveIova, liveSlot, true,
                                            fbIova, fbSlot, ensureFb, releaseInFlight) == 0);
  CHECK(fbAllocCalls == 0 && releaseCalls == 1 && !extSlots.anyInFlight() && !b0->queued);

  // Distinct oldSlot + nextSlot during drainAck && last: both released cleanly.
  tx.r.drainAck = tx.r.last = false;
  uint32_t sA = 0, sB = 0;
  const int slotA = bindDummy(reinterpret_cast<const void *>(0x1003), &sA);
  CHECK(tx.requeueRaw(0, sA, slotA) == 0 && b0->queued);
  CHECK(tx.ledger.accept(201) && tx.ledger.submit(201, 0) && tx.ledger.picture(201, 0) && tx.ledger.ebd(0));
  b0->queued = false;
  const int slotB = bindDummy(reinterpret_cast<const void *>(0x1004), &sB);
  tx.r.drainAck = tx.r.last = true;
  fbAllocCalls = releaseCalls = 0;
  CHECK(zerocopy::releaseOutputWithFallback(tx, layout, Raw, 0, 201, slotA, false, sB, slotB, true,
                                            fbIova, fbSlot, ensureFb, releaseInFlight) == 0);
  CHECK(fbAllocCalls == 0 && releaseCalls == 2 && !extSlots.anyInFlight() && !b0->queued);

  // 3. Failed requeueRaw (already queued) & failed releaseOutput (invalid token): rolls back fallback + inFlight.
  tx.r.drainAck = tx.r.last = false;
  uint32_t busyIova = 0;
  const int busySlot = bindDummy(reinterpret_cast<const void *>(0x1005), &busyIova);
  CHECK(tx.requeueRaw(0, busyIova, busySlot) == 0 && b0->queued);
  fbAllocCalls = releaseCalls = 0;
  CHECK(zerocopy::requeueRawWithFallback(tx, layout, Raw, 0, 0, -1, fbIova, fbSlot, ensureFb, releaseInFlight) == kErrHfi);
  CHECK(fbAllocCalls == 1 && releaseCalls == 1 && fbIova == 0 && fbSlot == -1);
  CHECK(extSlots.releaseInFlight(unsigned(busySlot)));
  b0->queued = false;
  tx.r.error = 0;

  // Failed releaseOutput (invalid token 9999) with fallback allocation: rolls back fallback + inFlight cleanly.
  fbAllocCalls = releaseCalls = 0;
  CHECK(zerocopy::releaseOutputWithFallback(tx, layout, Raw, 0, 9999, -1, false, 0, -1, true,
                                            fbIova, fbSlot, ensureFb, releaseInFlight) == kErrHfi);
  CHECK(fbAllocCalls == 1 && releaseCalls == 1 && fbIova == 0 && fbSlot == -1 && !extSlots.anyInFlight());
  tx.r.error = 0;

  // 4. cleanup == true and r.error != 0: zero fallback allocation, caller inFlight slot released cleanly.
  tx.cleanup = true;
  uint32_t clIova = 0;
  const int clSlot = bindDummy(reinterpret_cast<const void *>(0x1006), &clIova);
  fbAllocCalls = releaseCalls = 0;
  CHECK(zerocopy::requeueRawWithFallback(tx, layout, Raw, 0, clIova, clSlot, fbIova, fbSlot, ensureFb, releaseInFlight) == 0);
  CHECK(fbAllocCalls == 0 && releaseCalls == 1 && !extSlots.anyInFlight());
  tx.cleanup = false;

  tx.r.error = kErrHfi;
  uint32_t errIova = 0;
  const int errSlot = bindDummy(reinterpret_cast<const void *>(0x1007), &errIova);
  fbAllocCalls = releaseCalls = 0;
  CHECK(zerocopy::requeueRawWithFallback(tx, layout, Raw, 0, errIova, errSlot, fbIova, fbSlot, ensureFb, releaseInFlight) == 0);
  CHECK(fbAllocCalls == 0 && releaseCalls == 1 && !extSlots.anyInFlight());
  tx.r.error = 0;

  // 5. Fallback reuse on releaseOutputWithFallback (wasFallback && oldSlot == fbSlot): zero re-allocation.
  fbAllocCalls = releaseCalls = 0;
  CHECK(zerocopy::requeueRawWithFallback(tx, layout, Raw, 0, 0, -1, fbIova, fbSlot, ensureFb, releaseInFlight) == 0);
  CHECK(fbAllocCalls == 1 && b0->queued && b0->extSlot == fbSlot && fbSlot >= 0);
  const int reusedSlot = fbSlot;
  CHECK(tx.ledger.accept(202) && tx.ledger.submit(202, 0) && tx.ledger.picture(202, 0) && tx.ledger.ebd(0));
  b0->queued = false;
  CHECK(zerocopy::releaseOutputWithFallback(tx, layout, Raw, 0, 202, reusedSlot, true, 0, -1, true,
                                            fbIova, fbSlot, ensureFb, releaseInFlight) == 0);
  CHECK(fbAllocCalls == 1 && releaseCalls == 0 && b0->queued && b0->extSlot == reusedSlot);
  CHECK(extSlots.releaseInFlight(unsigned(reusedSlot)));
  b0->queued = false;

  // 6. cleanup == true while b0->queued is already true: caller's newly bound extSlot must still be released.
  b0->queued = true;
  tx.cleanup = true;
  uint32_t qIova = 0;
  const int qSlot = bindDummy(reinterpret_cast<const void *>(0x1008), &qIova);
  fbAllocCalls = releaseCalls = 0;
  CHECK(zerocopy::requeueRawWithFallback(tx, layout, Raw, 0, qIova, qSlot, fbIova, fbSlot, ensureFb, releaseInFlight) == 0);
  CHECK(fbAllocCalls == 0 && releaseCalls == 1 && !extSlots.anyInFlight() && b0->queued);
  tx.cleanup = false;
  b0->queued = false;

  // 7. Saturated 1-slot window where ensureFallback evicts/reuses oldSlot's exact slot index (0)
  //    and tx.releaseOutput() fails: freshly bound fallback slot 0 must be released (no inFlight leak).
  {
    zerocopy::Slots oneSlot;
    CHECK(oneSlot.configure(bindBytes, vsmmu::kZeroCopyBase, bindBytes) && oneSlot.window.count == 1u);
    const void *origTag = reinterpret_cast<const void *>(0x2001);
    const void *fbTag = reinterpret_cast<const void *>(0x2002);
    auto r0 = oneSlot.planBind(origTag, bindBytes);
    CHECK(r0.status == zerocopy::ReserveStatus::Free && r0.slot == 0);
    oneSlot.commit(0, origTag, 0, bindBytes, bindBytes / 4096u, const_cast<void *>(origTag));
    uint32_t oneFbIova = 0;
    int oneFbSlot = -1;
    unsigned oneRelCalls = 0;
    auto oneEnsureFb = [&](uint32_t *outIova, int *outSlot) -> int {
      auto r = oneSlot.planBind(fbTag, bindBytes);
      CHECK(r.status == zerocopy::ReserveStatus::Evict && r.slot == 0);
      oneSlot.clearSlot(0);
      oneSlot.commit(0, fbTag, 0, bindBytes, bindBytes / 4096u, const_cast<void *>(fbTag));
      oneFbIova = oneSlot.entries[0].iova;
      oneFbSlot = 0;
      *outIova = oneFbIova;
      *outSlot = 0;
      return 0;
    };
    auto oneRelease = [&](int slot) {
      ++oneRelCalls;
      CHECK(slot == 0 && oneSlot.releaseInFlight(0));
    };
    CHECK(zerocopy::releaseOutputWithFallback(tx, layout, Raw, 0, 9998, 0, false, 0, -1, true,
                                              oneFbIova, oneFbSlot, oneEnsureFb, oneRelease) == kErrHfi);
    CHECK(oneRelCalls == 2 && !oneSlot.anyInFlight() && oneFbIova == 0 && oneFbSlot == -1);
    tx.r.error = 0;
  }

  CHECK(tx.shutdown() == 0);
}
int main()
{
  hevcProtocolTests();
  hevcSPictureAndEmptyRawTests();
  zeroCopySessionRoutingTests();
  routingTests();
  directZeroWarmupTests();
  zeroCopyUnbackedRawSafetyTests();
  generalGeometryTests();
  vp9AndAv1SessionTests();
  nativeTests();
  layoutTests();
  for (unsigned n : {1u, 4u, 7u, 64u})
    happy(n);
  for (unsigned i = 0; i < 17; ++i)
    negative(i);
  malformed();
  std::printf("V4 host: %s (scripted firmware, never hardware evidence)\n", failures ? "FAIL" : "PASS");
  return failures ? 1 : 0;
}
