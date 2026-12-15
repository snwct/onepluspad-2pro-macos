// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for deferred bitmap persistence (PersistOverlay.h) and
// concurrent direct I/O batch refusal fallback (DirectConcurrent.h):
//   1. Reset before flush (including worst-case cache reordering where cached bitmap
//      blocks reach NAND before data): readback after reopen sees clean seed, never
//      unwritten/stale store blocks or UNMAP zeros.
//   2. Reset during flush (after first SYNCHRONIZE CACHE, before second) and after
//      flush: readback is always consistent and durable after syncDeferred completes.
//   3. Exact flush command ordering (SYNC -> dirty bitmap writes -> SYNC; single SYNC
//      with zero bitmap writes on overwrites) and dirty retention on flush errors.
//   4. Batch async pre-submission refusal (kDirectAsyncRefused) falls back to the
//      synchronous single-stage path without setting storeError (both full refusal at
//      chunk 0 and partial refusal at chunk > 0), while kDirectAsyncIoError and failed
//      async completions do set storeError.
//   5. A reset after any single device command of a random run of writes and flushes, with any subset of the
//      device's volatile cache reaching NAND first: every page reads what it held at the last completed flush or
//      something written to it after that flush, never stale medium contents.
#include "../DirectConcurrent.h"
#include "../PersistOverlay.h"
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr uint64_t kTestPages = 64;
constexpr uint64_t kSeedBytes = kTestPages * 4096;

struct FakeSeed {
  uint64_t bytes = kSeedBytes;
  uint8_t pages[kTestPages][4096];

  FakeSeed ()
  {
    for (uint64_t i = 0; i < kTestPages; ++i) {
      memset (pages[i], static_cast<int> (0x10 + (i & 0x3F)), 4096);
    }
  }

  const uint8_t *find (uint64_t index) const
  {
    return index < kTestPages ? pages[index] : nullptr;
  }
};

// Simulates a UFS LUN with persistent NAND (`nand`) and a volatile write cache (`vcache`).
// Non-FUA writes enter `vcache`; reads see `vcache` over `nand`; `sync()` commits `vcache` to `nand`.
struct VolatileCacheDevice {
  uint64_t totalBlocks = 0;
  uint64_t bitmapBlockCount = 0;
  std::vector<uint8_t> nand;
  std::map<uint64_t, std::vector<uint8_t>> vcache;

  enum class OpKind { Sync, WriteFua, WriteCached };
  struct LogEntry {
    OpKind kind;
    uint64_t block;
    uint32_t count;
  };
  std::vector<LogEntry> log;

  bool failNextSync = false;
  bool failSecondSync = false;
  bool failNextBitmapWrite = false;
  unsigned syncsSinceArm = 0;

  explicit VolatileCacheDevice (uint64_t pages)
  {
    bitmapBlockCount = persist::bitmapBlocks (pages);
    totalBlocks = persist::windowBlocks (pages);
    // Pre-fill NAND page area with stale pre-existing garbage (0xDE) / UNMAP zeros (0x00)
    // to catch any bitmap bit that reaches NAND ahead of its data page.
    nand.assign (static_cast<size_t> (totalBlocks * 4096), 0xDE);
    memset (nand.data (), 0, static_cast<size_t> ((1 + bitmapBlockCount) * 4096));
    // Mark even pages as UNMAP zeros in the store area.
    for (uint64_t i = 0; i < pages; i += 2) {
      const uint64_t blk = persist::pageBlock (pages, i);
      memset (&nand[static_cast<size_t> (blk * 4096)], 0x00, 4096);
    }
  }

  bool read (uint64_t block, uint32_t count, void *dst) const
  {
    if (block + count > totalBlocks) return false;
    auto *out = static_cast<uint8_t *> (dst);
    for (uint32_t k = 0; k < count; ++k) {
      const uint64_t b = block + k;
      auto it = vcache.find (b);
      if (it != vcache.end ()) memcpy (out + k * 4096ULL, it->second.data (), 4096);
      else memcpy (out + k * 4096ULL, &nand[static_cast<size_t> (b * 4096)], 4096);
    }
    return true;
  }

  bool write (uint64_t block, uint32_t count, const void *src, bool fua)
  {
    if (block + count > totalBlocks) return false;
    if (failNextBitmapWrite && block >= 1 && block <= bitmapBlockCount) {
      failNextBitmapWrite = false;
      return false;
    }
    log.push_back ({ fua ? OpKind::WriteFua : OpKind::WriteCached, block, count });
    const auto *in = static_cast<const uint8_t *> (src);
    for (uint32_t k = 0; k < count; ++k) {
      const uint64_t b = block + k;
      if (fua) {
        memcpy (&nand[static_cast<size_t> (b * 4096)], in + k * 4096ULL, 4096);
        vcache.erase (b);
      } else {
        auto &slot = vcache[b];
        slot.assign (in + k * 4096ULL, in + (k + 1) * 4096ULL);
      }
    }
    return true;
  }

  bool sync ()
  {
    ++syncsSinceArm;
    if (failNextSync) {
      failNextSync = false;
      return false;
    }
    if (failSecondSync && syncsSinceArm == 2) {
      failSecondSync = false;
      return false;
    }
    log.push_back ({ OpKind::Sync, 0, 0 });
    for (const auto &kv : vcache) {
      memcpy (&nand[static_cast<size_t> (kv.first * 4096)], kv.second.data (), 4096);
    }
    vcache.clear ();
    return true;
  }

  // Worst-case power-loss / reset reordering: device evicts any cached bitmap blocks to NAND
  // while losing all cached data blocks.
  void resetReorderBitmapFirst ()
  {
    for (const auto &kv : vcache) {
      if (kv.first >= 1 && kv.first <= bitmapBlockCount) {
        memcpy (&nand[static_cast<size_t> (kv.first * 4096)], kv.second.data (), 4096);
      }
    }
    vcache.clear ();
  }

  // Power loss that drops all uncommitted volatile cache.
  void resetDropCache () { vcache.clear (); }
};

struct FuaOps {
  VolatileCacheDevice &dev;
  bool read (uint64_t b, uint32_t n, void *d) { return dev.read (b, n, d); }
  bool write (uint64_t b, uint32_t n, const void *s) { return dev.write (b, n, s, true); }
  bool sync () { return dev.sync (); }
};

struct CachedOps {
  VolatileCacheDevice &dev;
  bool read (uint64_t b, uint32_t n, void *d) { return dev.read (b, n, d); }
  bool write (uint64_t b, uint32_t n, const void *s) { return dev.write (b, n, s, false); }
  bool sync () { return dev.sync (); }
};

struct TestDirectEnv {
  VolatileCacheDevice &dev;
  persist::Overlay &ov;
  std::vector<uint8_t> &ioBuf;
  static constexpr unsigned kStages = 4;
  static constexpr uint32_t kStagePages = 4; // 16 KiB per stage so 64 KiB spans 4 stages
  uint8_t stages[kStages][kStagePages * 4096] = {};
  uint32_t freeMask = (1U << kStages) - 1U;

  TestDirectEnv (VolatileCacheDevice &d, persist::Overlay &o, std::vector<uint8_t> &b)
    : dev (d), ov (o), ioBuf (b) {}

  // Fault injection for batch async submission.
  int refuseAtChunk = -1;     // return kDirectAsyncRefused on this submit call index
  int ioErrorAtChunk = -1;    // return kDirectAsyncIoError on this submit call index
  int failCallbackAt = -1;    // invoke callback with ok=0 on this submit call index
  unsigned asyncCalls = 0;
  unsigned syncReadCalls = 0;
  unsigned syncWriteCalls = 0;

  uint8_t *stageBuf (unsigned idx) { return stages[idx]; }
  uint32_t stagePages (unsigned) { return kStagePages; }
  int tryTakeExtraStage ()
  {
    if (!freeMask) return -1;
    const unsigned idx = static_cast<unsigned> (__builtin_ctz (freeMask));
    freeMask &= ~(1U << idx);
    return static_cast<int> (idx);
  }
  void returnExtraStage (unsigned idx)
  {
    assert (idx < kStages && !(freeMask & (1U << idx)));
    freeMask |= 1U << idx;
  }
  uint64_t readBuf (uint64_t off, void *dst, uint64_t len)
  {
    if (off + len > ioBuf.size ()) return 0;
    memcpy (dst, ioBuf.data () + off, static_cast<size_t> (len));
    return len;
  }
  uint64_t writeBuf (uint64_t off, const void *src, uint64_t len)
  {
    if (off + len > ioBuf.size ()) return 0;
    memcpy (ioBuf.data () + off, src, static_cast<size_t> (len));
    return len;
  }
  bool readSync (uint64_t blk, uint32_t pages, void *dst)
  {
    ++syncReadCalls;
    return dev.read (blk, pages, dst);
  }
  bool writeSync (uint64_t blk, uint32_t pages, const void *src)
  {
    ++syncWriteCalls;
    return dev.write (blk, pages, src, false);
  }
  bool markPresent (uint64_t pageIndex, uint32_t pages)
  {
    return ov.markRangeDirty (pageIndex, pages);
  }
  void accountLoaded (uint32_t) {}
  bool canAsyncBatch () { return true; }
  void lockWait () {}
  void unlockWait () {}
  void sleepWait (void *) { assert (false && "unexpected sleep in synchronous host mock"); }
  void wakeWait (void *) {}
  int submitAsync (bool isWrite, uint64_t blk, uint32_t pages, void *buf,
                   void (*cb) (void *, int, bool), void *ctx)
  {
    const int callIdx = static_cast<int> (asyncCalls++);
    if (callIdx == refuseAtChunk) return kDirectAsyncRefused;
    if (callIdx == ioErrorAtChunk) return kDirectAsyncIoError;
    if (callIdx == failCallbackAt) {
      cb (ctx, 0, false);
      return kDirectAsyncSubmitted;
    }
    const bool ok = isWrite ? dev.write (blk, pages, buf, false) : dev.read (blk, pages, buf);
    cb (ctx, ok ? 1 : 0, false);
    return kDirectAsyncSubmitted;
  }
};

static void readLogicalPage (const FakeSeed &seed, const persist::Overlay &ov, const VolatileCacheDevice &dev,
                             uint64_t pageIndex, uint8_t out[4096])
{
  if (ov.has (pageIndex)) {
    assert (dev.read (persist::pageBlock (ov.pages, pageIndex), 1, out));
  } else {
    memcpy (out, seed.find (pageIndex), 4096);
  }
}

static void testResetBeforeAndAfterFlush ()
{
  FakeSeed seed;
  uint8_t seedHash[32] = {};
  for (unsigned i = 0; i < 32; ++i) seedHash[i] = static_cast<uint8_t> (0xA0 + i);

  VolatileCacheDevice dev (kTestPages);
  FuaOps fua { dev };
  CachedOps cached { dev };

  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kTestPages) * 4096), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kTestPages)), 0);
  persist::Overlay ov;
  ov.setDirtyBitmap (dirty.data ());
  assert (ov.open (fua, kTestPages, seedHash, false, bits.data ()) == persist::Open::Fresh);
  dev.log.clear ();

  // Write pages 2..9 (spanning both even UNMAP-zero and odd stale-0xDE store slots) via
  // concurrent direct write-back (no FUA, deferred bitmap).
  std::vector<uint8_t> writeData (8 * 4096);
  for (unsigned p = 0; p < 8; ++p) memset (&writeData[p * 4096], static_cast<int> (0xC0 + p), 4096);
  TestDirectEnv env { dev, ov, writeData };
  const unsigned primary = static_cast<unsigned> (env.tryTakeExtraStage ());
  bool storeErr = false;
  assert (directDiskIOConcurrent (seed, ov, env, primary, true, 2 * 4096, writeData.size (), &storeErr) == writeData.size ());
  assert (!storeErr);
  env.returnExtraStage (primary);
  assert (env.freeMask == (1U << TestDirectEnv::kStages) - 1U);

  // Before flush:
  //  - Live reads see the newly written data from UFS cache because in-memory bitmap is set.
  //  - NO bitmap block was written to UFS yet!
  assert (ov.hasDirtyBitmap ());
  for (const auto &entry : dev.log) {
    assert (entry.block > dev.bitmapBlockCount);
  }
  uint8_t pageBuf[4096];
  for (unsigned p = 0; p < 8; ++p) {
    assert (ov.has (2 + p));
    readLogicalPage (seed, ov, dev, 2 + p, pageBuf);
    assert (memcmp (pageBuf, &writeData[p * 4096], 4096) == 0);
  }

  // Case 1: Reset BEFORE flush under worst-case bitmap-before-data cache reordering.
  // Because the bitmap block was never sent to UFS before flush, NAND bitmap bits stay 0
  // and reopened overlay reads the clean seed (never 0xDE stale garbage or 0x00 UNMAP zeros).
  {
    VolatileCacheDevice crashed = dev;
    crashed.resetReorderBitmapFirst ();
    FuaOps crashedFua { crashed };
    std::vector<uint8_t> rbits (bits.size (), 0);
    persist::Overlay reopened;
    assert (reopened.open (crashedFua, kTestPages, seedHash, false, rbits.data ()) == persist::Open::Resumed);
    for (unsigned p = 0; p < 8; ++p) {
      assert (!reopened.has (2 + p));
      readLogicalPage (seed, reopened, crashed, 2 + p, pageBuf);
      assert (memcmp (pageBuf, seed.find (2 + p), 4096) == 0);
    }
  }

  // Case 2: Flush (doSynchronizeCache / suspend / shutdown) executes:
  //   SYNCHRONIZE CACHE -> write dirty bitmap block(s) -> SYNCHRONIZE CACHE.
  dev.log.clear ();
  assert (ov.syncDeferred (cached));
  assert (!ov.hasDirtyBitmap ());
  assert (dev.log.size () == 3);
  assert (dev.log[0].kind == VolatileCacheDevice::OpKind::Sync);
  assert (dev.log[1].kind == VolatileCacheDevice::OpKind::WriteCached && dev.log[1].block == 1 && dev.log[1].count == 1);
  assert (dev.log[2].kind == VolatileCacheDevice::OpKind::Sync);

  // Case 3: Reset AFTER flush -> reopened overlay reads exact written data for all 8 pages.
  {
    VolatileCacheDevice rebooted = dev;
    rebooted.resetDropCache ();
    FuaOps rebootFua { rebooted };
    std::vector<uint8_t> rbits (bits.size (), 0);
    persist::Overlay reopened;
    assert (reopened.open (rebootFua, kTestPages, seedHash, false, rbits.data ()) == persist::Open::Resumed);
    assert (reopened.present == 8);
    for (unsigned p = 0; p < 8; ++p) {
      assert (reopened.has (2 + p));
      readLogicalPage (seed, reopened, rebooted, 2 + p, pageBuf);
      assert (memcmp (pageBuf, &writeData[p * 4096], 4096) == 0);
    }
  }

  // Case 4: Overwrite of already-present pages marks no dirty bitmap block -> flush runs a single SYNC.
  std::vector<uint8_t> overwrite (4096, 0x77);
  TestDirectEnv env2 { dev, ov, overwrite };
  const unsigned p2 = static_cast<unsigned> (env2.tryTakeExtraStage ());
  assert (directDiskIOConcurrent (seed, ov, env2, p2, true, 2 * 4096, 4096, &storeErr) == 4096);
  assert (!storeErr);
  env2.returnExtraStage (p2);
  assert (!ov.hasDirtyBitmap ());
  dev.log.clear ();
  assert (ov.syncDeferred (cached));
  assert (dev.log.size () == 1 && dev.log[0].kind == VolatileCacheDevice::OpKind::Sync);

  // Case 5: Reset DURING flush (step 1 SYNC succeeded, bitmap written to cache, step 3 SYNC failed).
  // Both possible power-loss outcomes (bitmap reached NAND vs dropped) are consistent because
  // step 1 SYNC already committed the data page to NAND before the bitmap write was issued.
  std::vector<uint8_t> page12 (4096, 0xE5);
  TestDirectEnv env3 { dev, ov, page12 };
  const unsigned p3 = static_cast<unsigned> (env3.tryTakeExtraStage ());
  assert (directDiskIOConcurrent (seed, ov, env3, p3, true, 12 * 4096, 4096, &storeErr) == 4096);
  assert (!storeErr);
  env3.returnExtraStage (p3);
  assert (ov.hasDirtyBitmap ());

  // Step 1 sync failure must not write any bitmap block and must preserve dirty state.
  dev.log.clear ();
  dev.failNextSync = true;
  assert (!ov.syncDeferred (cached));
  assert (dev.log.empty ());
  assert (ov.hasDirtyBitmap ());

  // Step 3 sync failure after step 1 sync + step 2 cached bitmap write preserves dirty state
  // while NAND is safe regardless of whether the cached bitmap block hits NAND.
  dev.log.clear ();
  dev.syncsSinceArm = 0;
  dev.failSecondSync = true;
  assert (!ov.syncDeferred (cached));
  assert (ov.hasDirtyBitmap ());
  assert (dev.log.size () == 2);
  assert (dev.log[0].kind == VolatileCacheDevice::OpKind::Sync);
  assert (dev.log[1].kind == VolatileCacheDevice::OpKind::WriteCached && dev.log[1].block == 1);

  {
    // Subcase 5a: cached bitmap block reached NAND before reset -> page 12 reads new data 0xE5.
    VolatileCacheDevice hitNand = dev;
    hitNand.resetReorderBitmapFirst ();
    FuaOps f { hitNand };
    std::vector<uint8_t> rbits (bits.size (), 0);
    persist::Overlay reopened;
    assert (reopened.open (f, kTestPages, seedHash, false, rbits.data ()) == persist::Open::Resumed);
    assert (reopened.has (12));
    readLogicalPage (seed, reopened, hitNand, 12, pageBuf);
    assert (memcmp (pageBuf, page12.data (), 4096) == 0);
  }
  {
    // Subcase 5b: cached bitmap block dropped before reset -> page 12 reads clean seed.
    VolatileCacheDevice dropped = dev;
    dropped.resetDropCache ();
    FuaOps f { dropped };
    std::vector<uint8_t> rbits (bits.size (), 0);
    persist::Overlay reopened;
    assert (reopened.open (f, kTestPages, seedHash, false, rbits.data ()) == persist::Open::Resumed);
    assert (!reopened.has (12));
    readLogicalPage (seed, reopened, dropped, 12, pageBuf);
    assert (memcmp (pageBuf, seed.find (12), 4096) == 0);
  }

  // Subsequent flush succeeds and clears dirty state.
  assert (ov.syncDeferred (cached));
  assert (!ov.hasDirtyBitmap ());
}

static void testBatchRefusalFallbackVsIoError ()
{
  FakeSeed seed;
  uint8_t seedHash[32] = {};
  for (unsigned i = 0; i < 32; ++i) seedHash[i] = static_cast<uint8_t> (0x50 + i);

  VolatileCacheDevice dev (kTestPages);
  FuaOps fua { dev };
  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kTestPages) * 4096), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kTestPages)), 0);
  persist::Overlay ov;
  ov.setDirtyBitmap (dirty.data ());
  assert (ov.open (fua, kTestPages, seedHash, false, bits.data ()) == persist::Open::Fresh);

  // 16 pages = 64 KiB -> 4 stages of 4 pages each (triggers multi-chunk async batch).
  std::vector<uint8_t> wbuf (16 * 4096);
  for (unsigned p = 0; p < 16; ++p) memset (&wbuf[p * 4096], static_cast<int> (0x80 + p), 4096);

  // Case 1: Full batch write refusal at chunk 0 -> falls back to sync path, zero storeError.
  {
    TestDirectEnv env { dev, ov, wbuf };
    env.refuseAtChunk = 0;
    const unsigned primary = static_cast<unsigned> (env.tryTakeExtraStage ());
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (seed, ov, env, primary, true, 0, wbuf.size (), &storeErr);
    env.returnExtraStage (primary);
    assert (got == wbuf.size ());
    assert (!storeErr);
    assert (env.asyncCalls == 1);      // tried chunk 0, got refused, disabled batch for rest of request
    assert (env.syncWriteCalls == 4);  // fell back to sync for all 4 chunks
    assert (env.freeMask == (1U << TestDirectEnv::kStages) - 1U);
  }

  // Verify every written page is readable back, testing partial batch read refusal at chunk 1.
  {
    std::vector<uint8_t> rbuf (16 * 4096, 0);
    TestDirectEnv env { dev, ov, rbuf };
    env.refuseAtChunk = 1; // chunk 0 succeeds async, chunk 1 refused -> chunk 1 runs sync
    const unsigned primary = static_cast<unsigned> (env.tryTakeExtraStage ());
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (seed, ov, env, primary, false, 0, rbuf.size (), &storeErr);
    env.returnExtraStage (primary);
    assert (got == rbuf.size ());
    assert (!storeErr);
    assert (env.syncReadCalls >= 1);
    assert (rbuf == wbuf);
    assert (env.freeMask == (1U << TestDirectEnv::kStages) - 1U);
  }

  // Case 2: Partial batch write refusal at chunk 2 (pages 16..31) -> chunks 0,1 async, chunk 2 sync.
  {
    std::vector<uint8_t> wbuf2 (16 * 4096);
    for (unsigned p = 0; p < 16; ++p) memset (&wbuf2[p * 4096], static_cast<int> (0x30 + p), 4096);
    TestDirectEnv env { dev, ov, wbuf2 };
    env.refuseAtChunk = 2;
    const unsigned primary = static_cast<unsigned> (env.tryTakeExtraStage ());
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (seed, ov, env, primary, true, 16 * 4096, wbuf2.size (), &storeErr);
    env.returnExtraStage (primary);
    assert (got == wbuf2.size ());
    assert (!storeErr);
    assert (env.syncWriteCalls >= 1);
    assert (env.freeMask == (1U << TestDirectEnv::kStages) - 1U);

    // Read back all 16 pages to confirm chunk offsets stayed aligned after partial fallback.
    std::vector<uint8_t> rbuf2 (16 * 4096, 0);
    TestDirectEnv renv { dev, ov, rbuf2 };
    const unsigned rprimary = static_cast<unsigned> (renv.tryTakeExtraStage ());
    assert (directDiskIOConcurrent (seed, ov, renv, rprimary, false, 16 * 4096, rbuf2.size (), &storeErr) == rbuf2.size ());
    renv.returnExtraStage (rprimary);
    assert (!storeErr);
    assert (rbuf2 == wbuf2);
  }

  // Case 3: Real transport I/O error on submission (kDirectAsyncIoError) MUST set storeError and stop.
  {
    std::vector<uint8_t> wbuf3 (16 * 4096, 0x55);
    TestDirectEnv env { dev, ov, wbuf3 };
    env.ioErrorAtChunk = 1;
    const unsigned primary = static_cast<unsigned> (env.tryTakeExtraStage ());
    bool storeErr = false;
    const uint64_t got = directDiskIOConcurrent (seed, ov, env, primary, true, 32 * 4096, wbuf3.size (), &storeErr);
    env.returnExtraStage (primary);
    assert (storeErr);
    assert (got == 0);
    assert (env.syncWriteCalls == 0);
    assert (!ov.has (32)); // must not mark pages present on failed batch
    assert (env.freeMask == (1U << TestDirectEnv::kStages) - 1U);
  }

  // Case 4: Real async completion failure (callback ok=0) MUST set storeError and stop.
  {
    std::vector<uint8_t> wbuf4 (16 * 4096, 0x66);
    TestDirectEnv env { dev, ov, wbuf4 };
    env.failCallbackAt = 2;
    const unsigned primary = static_cast<unsigned> (env.tryTakeExtraStage ());
    bool storeErr = false;
    const uint64_t got = directDiskIOConcurrent (seed, ov, env, primary, true, 48 * 4096, wbuf4.size (), &storeErr);
    env.returnExtraStage (primary);
    assert (storeErr);
    assert (got == 0);
    assert (!ov.has (48));
    assert (env.freeMask == (1U << TestDirectEnv::kStages) - 1U);
  }
}

static void testHasRange ()
{
  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kTestPages) * 4096), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kTestPages)), 0);
  persist::Overlay ov;
  ov.pages = kTestPages;
  ov.bitmap = bits.data ();
  ov.setDirtyBitmap (dirty.data ());
  ov.readOnly = false;
  ov.active = true;

  assert (!ov.hasRange (0, 0));
  assert (!ov.hasRange (0, 1));
  assert (!ov.hasRange (kTestPages, 1));
  assert (!ov.hasRange (kTestPages - 1, 2));

  // Mark unaligned range [5, 37) (spans partial leading byte, 3 full bytes, partial trailing byte).
  assert (ov.markRangeDirty (5, 32));
  assert (ov.hasRange (5, 32));
  assert (ov.hasRange (5, 1));
  assert (ov.hasRange (7, 2));
  assert (ov.hasRange (8, 24));
  assert (ov.hasRange (36, 1));
  assert (!ov.hasRange (4, 33));
  assert (!ov.hasRange (5, 33));
  assert (!ov.hasRange (4, 1));
  assert (!ov.hasRange (37, 1));

  // Clear one bit in the middle -> hasRange must immediately return false.
  bits[2] &= static_cast<uint8_t> (~(1U << 3)); // page 19
  assert (!ov.hasRange (5, 32));
  assert (ov.hasRange (5, 14));
  assert (!ov.hasRange (19, 1));
  assert (ov.hasRange (20, 17));
}

static void testDirectAsyncBatchStateMachine ()
{
  // Single-command request: pending starts at 1; completion thread owns finish().
  {
    DirectAsyncBatch b;
    b.init (1);
    assert (b.pending == 1);
    assert (b.onSubDone (1, false));
    assert (!b.isFailed () && !b.isLive ());
  }

  // Multi-command (4 x 1 MiB = 4 MiB) normal order: submitter drops +1 first, 4th callback finishes.
  {
    DirectAsyncBatch b;
    b.init (4);
    assert (b.pending == 5);
    assert (!b.onSubDone (1, false));
    assert (!b.finishMultiSubmit (4));
    assert (!b.onSubDone (1, false));
    assert (!b.onSubDone (1, false));
    assert (b.onSubDone (1, false));
    assert (!b.isFailed () && !b.isLive ());
  }

  // Multi-command preemption race: all 4 complete before finishMultiSubmit() -> caller defers finish().
  {
    DirectAsyncBatch b;
    b.init (4);
    for (unsigned i = 0; i < 4; ++i) assert (!b.onSubDone (1, false));
    assert (b.finishMultiSubmit (4));
    assert (!b.isFailed () && !b.isLive ());
  }

  // Partial submit (2 of 4 submitted) where callbacks finish AFTER finishMultiSubmit().
  {
    DirectAsyncBatch b;
    b.init (4);
    assert (!b.finishMultiSubmit (2));
    assert (!b.onSubDone (1, false));
    assert (b.onSubDone (1, false));
    assert (b.isFailed () && !b.isLive ());
  }

  // Partial submit (2 of 4 submitted) where callbacks finish BEFORE finishMultiSubmit().
  {
    DirectAsyncBatch b;
    b.init (4);
    assert (!b.onSubDone (1, false));
    assert (!b.onSubDone (1, false));
    assert (b.finishMultiSubmit (2));
    assert (b.isFailed () && !b.isLive ());
  }

  // Live quarantine on one sub-command: both isFailed() and isLive() stay latched for final owner.
  {
    DirectAsyncBatch b;
    b.init (4);
    assert (!b.finishMultiSubmit (4));
    assert (!b.onSubDone (1, false));
    assert (!b.onSubDone (0, true));
    assert (!b.onSubDone (1, false));
    assert (b.onSubDone (1, false));
    assert (b.isFailed () && b.isLive ());
  }
}


// The flush contract APFS relies on, at every point a reset can hit: after each device command of a random run of page writes
// (new pages and overwrites, written cached and marked in the deferred bitmap as the driver does) and flushes (syncDeferred), the
// device is reset with any subset of its volatile cache reaching NAND. Reopened, every page must read what it held at the last
// flush that completed before the reset, or a value written to it after that flush; the stale NAND under the store (0xDE, unmap
// zeros) must never show.
static void testResetAtEveryCommandKeepsWhatAFlushCompleted ()
{
  FakeSeed seed;
  uint8_t seedHash[32] = {};
  for (unsigned i = 0; i < 32; ++i) seedHash[i] = static_cast<uint8_t> (0x40 + i);
  constexpr uint64_t kPages = kTestPages;
  uint64_t rng = 0x9E3779B97F4A7C15ULL;
  auto next = [&] () { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };

  for (unsigned run = 0; run < 4; ++run) {
    VolatileCacheDevice dev (kPages);
    FuaOps fua { dev };
    std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kPages) * 4096), 0);
    std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kPages)), 0);
    persist::Overlay ov;
    ov.setDirtyBitmap (dirty.data ());
    assert (ov.open (fua, kPages, seedHash, false, bits.data ()) == persist::Open::Fresh);

    // What each page may read after a reset: its value at the last completed flush, or one written since.
    std::vector<uint8_t> flushed (kPages), current (kPages);
    std::vector<std::vector<uint8_t>> since (kPages);
    for (uint64_t i = 0; i < kPages; ++i) flushed[i] = current[i] = seed.find (i)[0];
    struct Point {
      VolatileCacheDevice dev;
      std::vector<uint8_t> flushed;
      std::vector<std::vector<uint8_t>> since;
    };
    std::vector<Point> points;
    auto snap = [&] () { points.push_back ({ dev, flushed, since }); };
    struct SnapOps {
      VolatileCacheDevice &dev;
      std::function<void ()> snap;
      bool write (uint64_t b, uint32_t n, const void *s) { const bool ok = dev.write (b, n, s, false); snap (); return ok; }
      bool sync () { const bool ok = dev.sync (); snap (); return ok; }
    } ops { dev, snap };

    uint8_t value = 0x60;
    for (unsigned op = 0; op < 48; ++op) {
      if (next () % 5 == 0) {
        assert (ov.syncDeferred (ops));
        flushed = current;
        for (auto &s : since) s.clear ();
        continue;
      }
      const uint64_t page = next () % kPages;
      uint8_t data[4096];
      memset (data, ++value, sizeof data);
      since[page].push_back (value);   // a write in flight may reach the medium before its completion
      assert (dev.write (persist::pageBlock (kPages, page), 1, data, false));
      snap ();
      assert (ov.markRangeDirty (page, 1));
      current[page] = value;
    }

    for (const Point &point : points) {
      std::vector<uint64_t> cached;
      for (const auto &kv : point.dev.vcache) cached.push_back (kv.first);
      const unsigned subsets = cached.size () <= 10 ? 1U << cached.size () : 256U;
      for (unsigned s = 0; s < subsets; ++s) {
        VolatileCacheDevice crashed = point.dev;
        for (size_t k = 0; k < cached.size (); ++k) {
          const bool reaches = cached.size () <= 10 ? ((s >> k) & 1U) : (next () & 1U);
          if (reaches) memcpy (&crashed.nand[static_cast<size_t> (cached[k] * 4096)], crashed.vcache[cached[k]].data (), 4096);
        }
        crashed.resetDropCache ();
        FuaOps reopenedOps { crashed };
        std::vector<uint8_t> rbits (bits.size (), 0), rdirty (dirty.size (), 0);
        persist::Overlay reopened;
        reopened.setDirtyBitmap (rdirty.data ());
        assert (reopened.open (reopenedOps, kPages, seedHash, false, rbits.data ()) == persist::Open::Resumed);
        for (uint64_t i = 0; i < kPages; ++i) {
          uint8_t page[4096];
          readLogicalPage (seed, reopened, crashed, i, page);
          bool allowed = page[0] == point.flushed[i];
          for (uint8_t v : point.since[i]) allowed = allowed || page[0] == v;
          assert (allowed);
          for (unsigned b = 1; b < 4096; ++b) assert (page[b] == page[0]);
        }
      }
    }
  }
}

// Production stage geometry (5 x 1 MiB = 5 MiB: kDirectMaxBatch + 1 reserved): verify >1 MiB
// unaligned I/O splitting, >4 MiB multi-batch aligned I/O preserving the 4 MiB batch span,
// mixed seed/store reads, and single-stage contention fallback.
static void testLargeUnalignedAndChunkedIO ()
{
  constexpr uint64_t kPages = 1536;                     // 6 MiB logical disk
  constexpr unsigned kStages = kDirectMaxBatch + 1;     // 5 stages (matches NativeRamBlock kDirectStages)
  constexpr uint32_t kStagePages = 256;                 // 1 MiB per stage (matches NativeUfs kXferMax)

  struct LargeSeed {
    uint64_t bytes = kPages * 4096;
    std::vector<uint8_t> data;
    LargeSeed () : data (static_cast<size_t> (kPages * 4096))
    {
      for (uint64_t i = 0; i < kPages; ++i) {
        const uint8_t fill = static_cast<uint8_t> (0x10 + (i % 97));
        memset (&data[static_cast<size_t> (i * 4096)], fill, 4096);
      }
    }
    const uint8_t *find (uint64_t index) const
    {
      return index < kPages ? &data[static_cast<size_t> (index * 4096)] : nullptr;
    }
  } seed;

  uint8_t seedHash[32] = {};
  for (unsigned i = 0; i < 32; ++i) seedHash[i] = static_cast<uint8_t> (0x21 + i);

  VolatileCacheDevice dev (kPages);
  FuaOps fua { dev };
  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kPages) * 4096), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kPages)), 0);
  persist::Overlay ov;
  ov.setDirtyBitmap (dirty.data ());
  assert (ov.open (fua, kPages, seedHash, false, bits.data ()) == persist::Open::Fresh);

  struct LargeEnv {
    VolatileCacheDevice &dev;
    persist::Overlay &ov;
    std::vector<uint8_t> &ioBuf;
    std::vector<uint8_t> stagePool;
    uint32_t freeMask = (1U << kStages) - 1U;
    unsigned fallbackQueued = 0;
    bool denyExtraStages = false;
    unsigned asyncCalls = 0;
    unsigned syncReadCalls = 0;
    unsigned syncWriteCalls = 0;
    unsigned minFreeDuringAsync = kStages;

    LargeEnv (VolatileCacheDevice &d, persist::Overlay &o, std::vector<uint8_t> &b)
      : dev (d), ov (o), ioBuf (b), stagePool (static_cast<size_t> (kStages) * kStagePages * 4096, 0) {}

    unsigned takePrimaryStage ()
    {
      assert (freeMask != 0);
      const unsigned idx = static_cast<unsigned> (__builtin_ctz (freeMask));
      freeMask &= ~(1U << idx);
      return idx;
    }
    void returnPrimaryStage (unsigned idx)
    {
      assert (idx < kStages && !(freeMask & (1U << idx)));
      freeMask |= 1U << idx;
    }

    uint8_t *stageBuf (unsigned idx) { return &stagePool[static_cast<size_t> (idx) * kStagePages * 4096]; }
    uint32_t stagePages (unsigned) { return kStagePages; }
    int tryTakeExtraStage ()
    {
      if (denyExtraStages) return -1;
      return directTryTakeExtraStage (freeMask, fallbackQueued);
    }
    void returnExtraStage (unsigned idx)
    {
      assert (idx < kStages && !(freeMask & (1U << idx)));
      freeMask |= 1U << idx;
    }
    uint64_t readBuf (uint64_t off, void *dst, uint64_t len)
    {
      if (off + len > ioBuf.size ()) return 0;
      memcpy (dst, ioBuf.data () + off, static_cast<size_t> (len));
      return len;
    }
    uint64_t writeBuf (uint64_t off, const void *src, uint64_t len)
    {
      if (off + len > ioBuf.size ()) return 0;
      memcpy (ioBuf.data () + off, src, static_cast<size_t> (len));
      return len;
    }
    bool readSync (uint64_t blk, uint32_t pages, void *dst)
    {
      assert (pages <= kStagePages);
      ++syncReadCalls;
      return dev.read (blk, pages, dst);
    }
    bool writeSync (uint64_t blk, uint32_t pages, const void *src)
    {
      assert (pages <= kStagePages);
      ++syncWriteCalls;
      return dev.write (blk, pages, src, false);
    }
    bool markPresent (uint64_t pageIndex, uint32_t pages) { return ov.markRangeDirty (pageIndex, pages); }
    void accountLoaded (uint32_t) {}
    bool canAsyncBatch () { return true; }
    void lockWait () {}
    void unlockWait () {}
    void sleepWait (void *) { assert (false); }
    void wakeWait (void *) {}
    int submitAsync (bool isWrite, uint64_t blk, uint32_t pages, void *buf,
                     void (*cb) (void *, int, bool), void *ctx)
    {
      assert (pages <= kStagePages);
      const unsigned freeNow = static_cast<unsigned> (__builtin_popcount (freeMask));
      if (freeNow < minFreeDuringAsync) minFreeDuringAsync = freeNow;
      ++asyncCalls;
      const bool ok = isWrite ? dev.write (blk, pages, buf, false) : dev.read (blk, pages, buf);
      cb (ctx, ok ? 1 : 0, false);
      return kDirectAsyncSubmitted;
    }
  };

  // Maintain ground-truth byte image of the 6 MiB disk.
  std::vector<uint8_t> expected = seed.data;

  // 1) >2 MiB unaligned write (offset 512, length 2.5 MiB + 1536 -> leading RMW, 3 middle
  //    stages pipelined across 1 MiB stages, trailing RMW across 641 pages).
  {
    const uint64_t off = 512;
    const uint64_t len = (640ULL * 4096) + 1536;
    std::vector<uint8_t> wbuf (static_cast<size_t> (len));
    for (uint64_t i = 0; i < len; ++i) wbuf[static_cast<size_t> (i)] = static_cast<uint8_t> ((i * 131 + 7) & 0xFF);
    LargeEnv env (dev, ov, wbuf);
    const unsigned primary = env.takePrimaryStage ();
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (seed, ov, env, primary, true, off, len, &storeErr);
    env.returnPrimaryStage (primary);
    assert (got == len && !storeErr);
    assert (env.asyncCalls == 3); // 1 MiB + 1 MiB + 512 KiB middle whole pages pipelined asynchronously
    assert (env.minFreeDuringAsync >= 1);
    assert (env.freeMask == (1U << kStages) - 1U);
    memcpy (expected.data () + off, wbuf.data (), static_cast<size_t> (len));

    // Read back with an even larger unaligned span covering written store pages + untouched seed pages.
    const uint64_t rOff = 0;
    const uint64_t rLen = 896ULL * 4096 + 1024; // 3.5 MiB + 1 KiB unaligned read mixing store + seed
    std::vector<uint8_t> rbuf (static_cast<size_t> (rLen), 0);
    LargeEnv renv (dev, ov, rbuf);
    const unsigned rp = renv.takePrimaryStage ();
    const uint64_t rgot = directDiskIOConcurrent (seed, ov, renv, rp, false, rOff, rLen, &storeErr);
    renv.returnPrimaryStage (rp);
    assert (rgot == rLen && !storeErr);
    assert (renv.asyncCalls >= 2);
    assert (renv.minFreeDuringAsync >= 1);
    assert (renv.freeMask == (1U << kStages) - 1U);
    assert (memcmp (rbuf.data (), expected.data () + rOff, static_cast<size_t> (rLen)) == 0);
  }

  // 2) 5 MiB aligned write & read spanning > kDirectMaxBatch (4 x 1 MiB = 4 MiB) -> full 4 MiB batch + 1 MiB tail.
  {
    const uint64_t off = 64ULL * 4096;
    const uint64_t len = 1280ULL * 4096; // 5 MiB = 5 x 1 MiB chunks
    std::vector<uint8_t> wbuf (static_cast<size_t> (len));
    for (uint64_t i = 0; i < len; ++i) wbuf[static_cast<size_t> (i)] = static_cast<uint8_t> ((i * 73 + 0x5A) & 0xFF);
    LargeEnv env (dev, ov, wbuf);
    const unsigned primary = env.takePrimaryStage ();
    bool storeErr = true;
    assert (directDiskIOConcurrent (seed, ov, env, primary, true, off, len, &storeErr) == len && !storeErr);
    env.returnPrimaryStage (primary);
    assert (env.asyncCalls == kDirectMaxBatch); // first 4 MiB as full 4-stage async batch
    assert (env.syncWriteCalls == 1);           // remaining 1 MiB single-stage sync
    assert (env.minFreeDuringAsync == 1);       // 5th stage stayed free throughout the 4 MiB batch
    assert (env.freeMask == (1U << kStages) - 1U);
    memcpy (expected.data () + off, wbuf.data (), static_cast<size_t> (len));

    // Read back under 1-stage contention (all extra stages denied -> single-stage sync fallback).
    std::vector<uint8_t> rbuf (static_cast<size_t> (len), 0);
    LargeEnv renv (dev, ov, rbuf);
    const unsigned rp = renv.takePrimaryStage ();
    renv.denyExtraStages = true;
    assert (directDiskIOConcurrent (seed, ov, renv, rp, false, off, len, &storeErr) == len && !storeErr);
    renv.denyExtraStages = false;
    renv.returnPrimaryStage (rp);
    assert (renv.asyncCalls == 0 && renv.syncReadCalls == 5);
    assert (renv.freeMask == (1U << kStages) - 1U);
    assert (memcmp (rbuf.data (), expected.data () + off, static_cast<size_t> (len)) == 0);
  }
}

// Verify directTryTakeExtraStage() and directDiskIOConcurrent() never starve the last reserved
// stage (popcount(stageFree) >= 1) and refuse extra stages immediately while fallbackQueued > 0.
static void testExtraStageReservationPreventsStarvation ()
{
  constexpr unsigned kStages = kDirectMaxBatch + 1; // 5 stages
  constexpr uint32_t kAllMask = (1U << kStages) - 1U;

  // Unit invariants on directTryTakeExtraStage():
  {
    // 1 primary held -> 4 free: can take 3 extra (reaching full 4-stage batch), leaving 1 reserved.
    uint32_t freeMask = kAllMask & ~1U;
    assert (__builtin_popcount (freeMask) == 4);
    for (unsigned k = 0; k < 3; ++k) {
      const int idx = directTryTakeExtraStage (freeMask, 0);
      assert (idx >= 1 && idx < static_cast<int> (kStages));
      assert (__builtin_popcount (freeMask) >= 1);
    }
    assert (__builtin_popcount (freeMask) == 1);
    // The final reserved stage must NEVER be granted as an extra batch stage.
    const uint32_t reservedSnapshot = freeMask;
    assert (directTryTakeExtraStage (freeMask, 0) == -1);
    assert (freeMask == reservedSnapshot);

    // 0 free stages -> safe -1.
    uint32_t emptyMask = 0;
    assert (directTryTakeExtraStage (emptyMask, 0) == -1);
    assert (emptyMask == 0);

    // Any queued fallback I/O immediately blocks extra-stage acquisition even with 4 free stages.
    uint32_t plentyMask = kAllMask & ~1U;
    assert (directTryTakeExtraStage (plentyMask, 1) == -1);
    assert (plentyMask == (kAllMask & ~1U));
  }

  // End-to-end verification inside directDiskIOConcurrent():
  constexpr uint64_t kPages = 1024; // 4 MiB logical disk
  constexpr uint32_t kStagePages = 256; // 1 MiB per stage
  struct Seed4M {
    uint64_t bytes = kPages * 4096;
    std::vector<uint8_t> data;
    Seed4M () : data (static_cast<size_t> (kPages * 4096), 0x42) {}
    const uint8_t *find (uint64_t index) const { return index < kPages ? &data[static_cast<size_t> (index * 4096)] : nullptr; }
  } seed;
  uint8_t seedHash[32] = {};
  for (unsigned i = 0; i < 32; ++i) seedHash[i] = static_cast<uint8_t> (0x55 + i);
  VolatileCacheDevice dev (kPages);
  FuaOps fua { dev };
  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kPages) * 4096), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kPages)), 0);
  persist::Overlay ov;
  ov.setDirtyBitmap (dirty.data ());
  assert (ov.open (fua, kPages, seedHash, false, bits.data ()) == persist::Open::Fresh);

  struct ReserveEnv {
    VolatileCacheDevice &dev;
    persist::Overlay &ov;
    std::vector<uint8_t> &ioBuf;
    std::vector<uint8_t> stagePool;
    uint32_t freeMask;
    unsigned fallbackQueued = 0;
    unsigned minFreeSeen = kStages;
    unsigned asyncCalls = 0;
    unsigned syncWriteCalls = 0;

    ReserveEnv (VolatileCacheDevice &d, persist::Overlay &o, std::vector<uint8_t> &b, uint32_t initialFree)
      : dev (d), ov (o), ioBuf (b), stagePool (static_cast<size_t> (kStages) * kStagePages * 4096, 0),
        freeMask (initialFree) {}

    uint8_t *stageBuf (unsigned idx) { return &stagePool[static_cast<size_t> (idx) * kStagePages * 4096]; }
    uint32_t stagePages (unsigned) { return kStagePages; }
    int tryTakeExtraStage ()
    {
      const int idx = directTryTakeExtraStage (freeMask, fallbackQueued);
      const unsigned rem = static_cast<unsigned> (__builtin_popcount (freeMask));
      if (rem < minFreeSeen) minFreeSeen = rem;
      return idx;
    }
    void returnExtraStage (unsigned idx)
    {
      assert (idx < kStages && !(freeMask & (1U << idx)));
      freeMask |= 1U << idx;
    }
    uint64_t readBuf (uint64_t off, void *dst, uint64_t len)
    {
      memcpy (dst, ioBuf.data () + off, static_cast<size_t> (len));
      return len;
    }
    uint64_t writeBuf (uint64_t off, const void *src, uint64_t len)
    {
      memcpy (ioBuf.data () + off, src, static_cast<size_t> (len));
      return len;
    }
    bool readSync (uint64_t blk, uint32_t pages, void *dst) { return dev.read (blk, pages, dst); }
    bool writeSync (uint64_t blk, uint32_t pages, const void *src)
    {
      ++syncWriteCalls;
      return dev.write (blk, pages, src, false);
    }
    bool markPresent (uint64_t pageIndex, uint32_t pages) { return ov.markRangeDirty (pageIndex, pages); }
    void accountLoaded (uint32_t) {}
    bool canAsyncBatch () { return true; }
    void lockWait () {}
    void unlockWait () {}
    void sleepWait (void *) { assert (false); }
    void wakeWait (void *) {}
    int submitAsync (bool isWrite, uint64_t blk, uint32_t pages, void *buf,
                     void (*cb) (void *, int, bool), void *ctx)
    {
      const unsigned rem = static_cast<unsigned> (__builtin_popcount (freeMask));
      if (rem < minFreeSeen) minFreeSeen = rem;
      assert (rem >= 1);
      ++asyncCalls;
      const bool ok = isWrite ? dev.write (blk, pages, buf, false) : dev.read (blk, pages, buf);
      cb (ctx, ok ? 1 : 0, false);
      return kDirectAsyncSubmitted;
    }
  };

  std::vector<uint8_t> wbuf (static_cast<size_t> (kPages * 4096), 0xA7);
  // Case A: 3 primaries already in use (bits 0,1,2 taken -> bits 3,4 free, 2 free stages).
  // A 4 MiB fallback I/O on primary 0 takes at most 1 extra stage (2-stage batches) and leaves 1 free.
  {
    const uint32_t initialFree = (1U << 3) | (1U << 4);
    ReserveEnv env (dev, ov, wbuf, initialFree);
    bool storeErr = true;
    assert (directDiskIOConcurrent (seed, ov, env, 0, true, 0, wbuf.size (), &storeErr) == wbuf.size () && !storeErr);
    assert (env.asyncCalls == 4);       // two 2-stage batches
    assert (env.syncWriteCalls == 0);
    assert (env.minFreeSeen == 1);      // last stage NEVER taken
    assert (env.freeMask == initialFree);
  }
  // Case B: 4 stages free, but fallbackQueued == 1 -> zero extra stages taken, all 4 free stages preserved.
  {
    const uint32_t initialFree = kAllMask & ~1U;
    ReserveEnv env (dev, ov, wbuf, initialFree);
    env.fallbackQueued = 1;
    bool storeErr = true;
    assert (directDiskIOConcurrent (seed, ov, env, 0, true, 0, wbuf.size (), &storeErr) == wbuf.size () && !storeErr);
    assert (env.asyncCalls == 0);
    assert (env.syncWriteCalls == 4);
    assert (env.minFreeSeen == 4);
    assert (env.freeMask == initialFree);
  }
}

// Verify directAttachFinish() skips the lazy 128 KiB stage when directConcurrent is on,
// orders allocLegacyStage() strictly before openStoreUnmap(), and leaves storeUnmap closed
// if lazy stage allocation fails with OOM.
static void testAttachFinishLazyStageOomSkipsStoreUnmap ()
{
  struct MockAttachOps {
    bool initResult = true;
    bool stageResult = true;
    bool unmapResult = true;
    unsigned initCalls = 0;
    unsigned stageCalls = 0;
    unsigned unmapCalls = 0;
    std::vector<int> order; // 1=init, 2=stage, 3=unmap

    bool initDirectStages ()
    {
      ++initCalls;
      order.push_back (1);
      return initResult;
    }
    bool allocLegacyStage ()
    {
      ++stageCalls;
      order.push_back (2);
      return stageResult;
    }
    bool openStoreUnmap ()
    {
      ++unmapCalls;
      order.push_back (3);
      return unmapResult;
    }
  };

  // 1) Normal direct mode: initDirectStages succeeds -> no 128 KiB legacy stage allocated, UNMAP opened.
  {
    DirectStoreAttachState st = {};
    st.direct = true;
    st.overlayActive = true;
    MockAttachOps ops;
    assert (directAttachFinish (st, ops));
    assert (ops.initCalls == 1 && ops.stageCalls == 0 && ops.unmapCalls == 1);
    assert ((ops.order == std::vector<int> { 1, 3 }));
    assert (st.direct && st.overlayActive && st.directConcurrent && !st.hasStage && st.storeUnmapOpened);
  }
  // 2) Direct mode, initDirectStages fails, lazy 128 KiB stage succeeds -> UNMAP opens AFTER stage alloc.
  {
    DirectStoreAttachState st = {};
    st.direct = true;
    st.overlayActive = true;
    MockAttachOps ops;
    ops.initResult = false;
    ops.stageResult = true;
    assert (directAttachFinish (st, ops));
    assert (ops.initCalls == 1 && ops.stageCalls == 1 && ops.unmapCalls == 1);
    assert ((ops.order == std::vector<int> { 1, 2, 3 }));
    assert (st.direct && st.overlayActive && !st.directConcurrent && st.hasStage && st.storeUnmapOpened);
  }
  // 3) Direct mode, initDirectStages fails, lazy 128 KiB stage OOMs -> direct/overlay cleared and UNMAP NEVER opened!
  {
    DirectStoreAttachState st = {};
    st.direct = true;
    st.overlayActive = true;
    MockAttachOps ops;
    ops.initResult = false;
    ops.stageResult = false;
    assert (!directAttachFinish (st, ops));
    assert (ops.initCalls == 1 && ops.stageCalls == 1 && ops.unmapCalls == 0);
    assert ((ops.order == std::vector<int> { 1, 2 }));
    assert (!st.direct && !st.overlayActive && !st.directConcurrent && !st.hasStage && !st.storeUnmapOpened);
  }
  // 4) Non-direct RW overlay: skips initDirectStages and UNMAP; lazy stage OOM deactivates overlay.
  {
    DirectStoreAttachState st = {};
    st.direct = false;
    st.overlayActive = true;
    MockAttachOps ops;
    ops.stageResult = false;
    assert (!directAttachFinish (st, ops));
    assert (ops.initCalls == 0 && ops.stageCalls == 1 && ops.unmapCalls == 0);
    assert (!st.overlayActive && !st.direct && !st.storeUnmapOpened);
  }
  // 5) Read-only probe: allocates nothing and does not open UNMAP.
  {
    DirectStoreAttachState st = {};
    st.direct = false;
    st.overlayActive = true;
    st.overlayReadOnly = true;
    MockAttachOps ops;
    assert (directAttachFinish (st, ops));
    assert (ops.initCalls == 0 && ops.stageCalls == 0 && ops.unmapCalls == 0);
    assert (st.overlayActive && !st.storeUnmapOpened);
  }
}

// Multi-threaded concurrent fallback staging under real contention: 10 threads (4 writers owning
// disjoint 2.5 MiB regions + 6 cross-region overlapping 2.5 MiB readers) sharing 5 x 1 MiB stages
// (kDirectStages = 5) with range-conflict serialization and extra-stage reservation.
// Exercises >1 MiB multi-stage async pipelining, tryTakeExtraStage/returnExtraStage, submitAsync,
// stage waiting, and cross-region hasConflict() serialization with linearizable byte-exact checks.
static void testConcurrentFallbackStagingContention ()
{
  constexpr uint64_t kPages = 2560;                     // 10 MiB logical disk (4 x 2.5 MiB writer regions)
  constexpr unsigned kStages = kDirectMaxBatch + 1;     // 5 stages (matches NativeRamBlock kDirectStages)
  constexpr uint32_t kStagePages = 256;                 // 1 MiB per stage (matches NativeUfs kXferMax)
  constexpr unsigned kWriters = 4;
  constexpr unsigned kReaders = 6;
  constexpr unsigned kWorkers = kWriters + kReaders;    // 10 threads > 5 stages (6 concurrent readers saturate all 5)

  struct Seed10M {
    uint64_t bytes = kPages * 4096;
    std::vector<uint8_t> data;
    Seed10M () : data (static_cast<size_t> (kPages * 4096), 0x11) {}
    const uint8_t *find (uint64_t index) const
    {
      return index < kPages ? &data[static_cast<size_t> (index * 4096)] : nullptr;
    }
  } seed;

  uint8_t seedHash[32] = {};
  for (unsigned i = 0; i < 32; ++i) seedHash[i] = static_cast<uint8_t> (0x90 + i);

  VolatileCacheDevice dev (kPages);
  FuaOps fua { dev };
  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kPages) * 4096), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kPages)), 0);
  persist::Overlay ov;
  ov.setDirtyBitmap (dirty.data ());
  assert (ov.open (fua, kPages, seedHash, false, bits.data ()) == persist::Open::Fresh);
  // Pre-populate the overlay across the 10 MiB disk so reader I/Os always traverse dev.read/submitAsync.
  assert (dev.write (persist::pageBlock (kPages, 0), static_cast<uint32_t> (kPages), seed.data.data (), false));
  assert (ov.markRangeDirty (0, static_cast<uint32_t> (kPages)));

  std::mutex gateMu, devMu, bitmapMu, waitMu;
  std::condition_variable gateCv, waitCv;
  uint32_t stageFree = (1U << kStages) - 1U;
  unsigned fallbackQueued = 0;
  std::vector<uint8_t> stagePool (static_cast<size_t> (kStages) * kStagePages * 4096, 0);
  std::vector<uint8_t> groundTruth = seed.data;
  struct Range { bool used = false; bool write = false; uint64_t first = 0, last = 0; };
  Range active[kStages];

  std::atomic<unsigned> peakActive { 0 };
  std::atomic<unsigned> waitedForStage { 0 };
  std::atomic<unsigned> conflictWaits { 0 };
  std::atomic<unsigned> extraStagesTaken { 0 };
  std::atomic<unsigned> extraStagesReturned { 0 };
  std::atomic<unsigned> asyncSubmits { 0 };
  std::atomic<unsigned> minFreeOnExtraTake { kStages };
  std::atomic<unsigned> readyThreads { 0 };

  auto hasConflict = [&] (bool w, uint64_t f, uint64_t l) {
    for (unsigned i = 0; i < kStages; ++i) {
      if (active[i].used && (w || active[i].write) && f <= active[i].last && active[i].first <= l) return true;
    }
    return false;
  };

  struct WorkerEnv {
    std::mutex &gateMu, &devMu, &bitmapMu, &waitMu;
    std::condition_variable &gateCv, &waitCv;
    uint32_t &stageFree;
    unsigned &fallbackQueued;
    std::vector<uint8_t> &stagePool;
    VolatileCacheDevice &dev;
    persist::Overlay &ov;
    std::vector<uint8_t> &buf;
    std::atomic<unsigned> &extraStagesTaken;
    std::atomic<unsigned> &extraStagesReturned;
    std::atomic<unsigned> &asyncSubmits;
    std::atomic<unsigned> &minFreeOnExtraTake;

    uint8_t *stageBuf (unsigned idx) { return &stagePool[static_cast<size_t> (idx) * kStagePages * 4096]; }
    uint32_t stagePages (unsigned) { return kStagePages; }
    int tryTakeExtraStage ()
    {
      std::lock_guard<std::mutex> lk (gateMu);
      const int idx = directTryTakeExtraStage (stageFree, fallbackQueued);
      if (idx >= 0) {
        const unsigned rem = static_cast<unsigned> (__builtin_popcount (stageFree));
        unsigned prev = minFreeOnExtraTake.load (std::memory_order_relaxed);
        while (rem < prev && !minFreeOnExtraTake.compare_exchange_weak (prev, rem)) {}
        extraStagesTaken.fetch_add (1, std::memory_order_relaxed);
      }
      return idx;
    }
    void returnExtraStage (unsigned idx)
    {
      {
        std::lock_guard<std::mutex> lk (gateMu);
        assert (idx < kStages && !(stageFree & (1U << idx)));
        stageFree |= 1U << idx;
        extraStagesReturned.fetch_add (1, std::memory_order_relaxed);
      }
      gateCv.notify_all ();
    }
    uint64_t readBuf (uint64_t off, void *dst, uint64_t len)
    {
      if (off + len > buf.size ()) return 0;
      memcpy (dst, buf.data () + off, static_cast<size_t> (len));
      return len;
    }
    uint64_t writeBuf (uint64_t off, const void *src, uint64_t len)
    {
      if (off + len > buf.size ()) return 0;
      memcpy (buf.data () + off, src, static_cast<size_t> (len));
      return len;
    }
    bool readSync (uint64_t blk, uint32_t pages, void *dst)
    {
      std::this_thread::yield ();
      std::lock_guard<std::mutex> lk (devMu);
      return dev.read (blk, pages, dst);
    }
    bool writeSync (uint64_t blk, uint32_t pages, const void *src)
    {
      std::this_thread::yield ();
      std::lock_guard<std::mutex> lk (devMu);
      return dev.write (blk, pages, src, false);
    }
    bool markPresent (uint64_t pageIndex, uint32_t pages)
    {
      std::lock_guard<std::mutex> lk (bitmapMu);
      return ov.markRangeDirty (pageIndex, pages);
    }
    void accountLoaded (uint32_t) {}
    bool canAsyncBatch () { return true; }
    void lockWait () { waitMu.lock (); }
    void unlockWait () { waitMu.unlock (); }
    void sleepWait (void *)
    {
      std::unique_lock<std::mutex> ul (waitMu, std::adopt_lock);
      waitCv.wait (ul);
      ul.release ();
    }
    void wakeWait (void *) { waitCv.notify_all (); }
    int submitAsync (bool isWrite, uint64_t blk, uint32_t pages, void *b,
                     void (*cb) (void *, int, bool), void *ctx)
    {
      asyncSubmits.fetch_add (1, std::memory_order_relaxed);
      std::this_thread::yield ();
      bool ok = false;
      {
        std::lock_guard<std::mutex> lk (devMu);
        ok = isWrite ? dev.write (blk, pages, b, false) : dev.read (blk, pages, b);
      }
      cb (ctx, ok ? 1 : 0, false);
      return kDirectAsyncSubmitted;
    }
  };

  auto runIO = [&] (bool write, uint64_t off, uint64_t len, std::vector<uint8_t> &buf,
                    std::vector<uint8_t> *expectedSnap) {
    const uint64_t fp = off / 4096;
    const uint64_t lp = (off + len - 1) / 4096;
    unsigned stIdx = 0;
    {
      std::unique_lock<std::mutex> lk (gateMu);
      if (!stageFree || hasConflict (write, fp, lp)) {
        ++fallbackQueued;
        while (!stageFree || hasConflict (write, fp, lp)) {
          if (!stageFree) waitedForStage.fetch_add (1, std::memory_order_relaxed);
          if (hasConflict (write, fp, lp)) conflictWaits.fetch_add (1, std::memory_order_relaxed);
          gateCv.wait (lk);
        }
        --fallbackQueued;
      }
      stIdx = static_cast<unsigned> (__builtin_ctz (stageFree));
      stageFree &= ~(1U << stIdx);
      active[stIdx] = { true, write, fp, lp };
      if (!write && expectedSnap) {
        expectedSnap->assign (groundTruth.begin () + static_cast<ptrdiff_t> (off),
                              groundTruth.begin () + static_cast<ptrdiff_t> (off + len));
      }
      unsigned cur = 0;
      for (unsigned i = 0; i < kStages; ++i) if (active[i].used) ++cur;
      unsigned prev = peakActive.load (std::memory_order_relaxed);
      while (cur > prev && !peakActive.compare_exchange_weak (prev, cur)) {}
    }
    WorkerEnv env {
      gateMu, devMu, bitmapMu, waitMu, gateCv, waitCv, stageFree, fallbackQueued,
      stagePool, dev, ov, buf, extraStagesTaken, extraStagesReturned, asyncSubmits, minFreeOnExtraTake
    };
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (seed, ov, env, stIdx, write, off, len, &storeErr);
    assert (got == len && !storeErr);
    {
      std::lock_guard<std::mutex> lk (gateMu);
      if (write) memcpy (groundTruth.data () + off, buf.data (), static_cast<size_t> (len));
      active[stIdx].used = false;
      stageFree |= 1U << stIdx;
    }
    gateCv.notify_all ();
  };

  constexpr uint64_t kRegionLen = 640ULL * 4096ULL; // 2.5 MiB (> 1 MiB stage size)
  // Cross-region read spans that straddle neighboring writer regions to trigger real hasConflict() & stage saturation.
  const uint64_t crossReadOff[kReaders] = {
    0ULL,                     // [0.0 .. 2.5 MiB) -> overlaps writer 0
    384ULL * 4096ULL,         // [1.5 .. 4.0 MiB) -> overlaps writers 0 and 1
    1024ULL * 4096ULL,        // [4.0 .. 6.5 MiB) -> overlaps writers 1 and 2
    1664ULL * 4096ULL,        // [6.5 .. 9.0 MiB) -> overlaps writers 2 and 3
    512ULL * 4096ULL,         // [2.0 .. 4.5 MiB) -> overlaps writers 0 and 1
    1408ULL * 4096ULL,        // [5.5 .. 8.0 MiB) -> overlaps writers 2 and 3
  };

  // Pre-build writer payload buffers before the thread start barrier so writers and readers collide immediately.
  std::vector<std::vector<uint8_t>> writerPayloads (kWriters * 6);
  for (unsigned tid = 0; tid < kWriters; ++tid) {
    for (unsigned iter = 0; iter < 6; ++iter) {
      const uint64_t len = (iter & 1U) ? (kRegionLen - 1024ULL) : kRegionLen;
      auto &wb = writerPayloads[tid * 6 + iter];
      wb.resize (static_cast<size_t> (len));
      const uint8_t tag = static_cast<uint8_t> (0x30 + tid * 8 + iter);
      for (uint64_t i = 0; i < len; ++i) wb[static_cast<size_t> (i)] = static_cast<uint8_t> (tag ^ (i & 0xFF));
    }
  }

  std::vector<std::thread> threads;
  for (unsigned tid = 0; tid < kWorkers; ++tid) {
    threads.emplace_back ([&, tid] () {
      readyThreads.fetch_add (1, std::memory_order_release);
      while (readyThreads.load (std::memory_order_acquire) < kWorkers) std::this_thread::yield ();

      if (tid < kWriters) {
        const uint64_t regionOff = static_cast<uint64_t> (tid) * kRegionLen;
        for (unsigned iter = 0; iter < 6; ++iter) {
          const uint64_t relOff = (iter & 1U) ? 512ULL : 0ULL;
          auto &wbuf = writerPayloads[tid * 6 + iter];
          runIO (true, regionOff + relOff, wbuf.size (), wbuf, nullptr);

          std::vector<uint8_t> rbuf (static_cast<size_t> (kRegionLen), 0), snap;
          runIO (false, regionOff, kRegionLen, rbuf, &snap);
          assert (rbuf == snap);
        }
      } else {
        const unsigned rid = tid - kWriters;
        const uint64_t baseOff = crossReadOff[rid];
        for (unsigned iter = 0; iter < 8; ++iter) {
          const uint64_t relOff = (iter & 1U) ? 512ULL : 0ULL;
          const uint64_t len = (iter & 1U) ? (kRegionLen - 1024ULL) : kRegionLen;
          std::vector<uint8_t> rbuf (static_cast<size_t> (len), 0), snap;
          runIO (false, baseOff + relOff, len, rbuf, &snap);
          assert (rbuf == snap);
        }
      }
    });
  }
  for (auto &t : threads) t.join ();
  assert (stageFree == (1U << kStages) - 1U);
  assert (fallbackQueued == 0);
  assert (peakActive.load () > 1 && peakActive.load () <= kStages);
  assert (waitedForStage.load () > 0);
  assert (conflictWaits.load () > 0);
  assert (extraStagesTaken.load () > 0);
  assert (extraStagesReturned.load () == extraStagesTaken.load ());
  assert (asyncSubmits.load () > 0);
  assert (minFreeOnExtraTake.load () >= 1);
  for (unsigned i = 0; i < kStages; ++i) assert (!active[i].used);
}

} // namespace

int main ()
{
  testResetBeforeAndAfterFlush ();
  testResetAtEveryCommandKeepsWhatAFlushCompleted ();
  testBatchRefusalFallbackVsIoError ();
  testHasRange ();
  testDirectAsyncBatchStateMachine ();
  testLargeUnalignedAndChunkedIO ();
  testExtraStageReservationPreventsStarvation ();
  testAttachFinishLazyStageOomSkipsStoreUnmap ();
  testConcurrentFallbackStagingContention ();
  std::printf ("ramblock-persist-writeback: all tests passed\n");
  return 0;
}
