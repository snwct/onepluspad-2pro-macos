// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang. The same V3 bank, with independent backed session pages and invalid guards.
#pragma once
#include "VideoOps.h"
#include "VideoBuffers.h"
#include "VideoSmmu.h"
namespace sm8750video
{
namespace session
{
inline bool buildArena(vsmmu::Tables &t, const Layout &layout, const uint64_t *pages, uint32_t backingBytes = 0)
{
  t.lastAllocOom = false;
  const uint32_t arenaBytes = layout.arenaBytes();
  if (!backingBytes) backingBytes = arenaBytes;
  if (!t.cpu || !pages || (t.pa & 4095) || !t.usedPages || t.usedPages > t.pageCount ||
      !arenaBytes || layout.bytes > arenaBytes || arenaBytes > backingBytes ||
      (backingBytes & 4095u) || layout.iovaBase < kArenaBase || (layout.iovaBase & 4095u) ||
      uint64_t(layout.iovaBase) + backingBytes > kIovaLimit ||
      (!t.ops.alloc && t.pageCount < vsmmu::tablePagesForRange(kIovaBase, uint64_t(layout.iovaBase) + backingBytes)))
    return false;
  const unsigned activePages = backingBytes / 4096u;
  const uint32_t base = layout.iovaBase;
  static_assert(uint64_t(kArenaBase) + kArenaBytes == kIovaLimit, "arena ends at Iris dma_mask");
  for (unsigned i = 0; i < activePages; ++i)
    if (layout.mapped(i) && ((pages[i] & 4095) || !managedPage(pages[i])))
      return false;
  vsmmu::unmap(t, base, activePages);
  for (unsigned i = 0; i < activePages; ++i)
    if (layout.mapped(i) && !vsmmu::map(t, base + 4096u * i, pages[i]))
      return false;
  // Every buffer is followed by an unmapped guard inside the span (Layout::add), so a neighbouring session's arena may follow it.
  for (unsigned i = 0; i < activePages; ++i)
    if (vsmmu::walk(t, base + 4096u * i) != (layout.mapped(i) ? pages[i] : 0))
      return false;
  return true;
}

inline void clearArena(vsmmu::Tables &t, const Layout &layout, uint32_t backingBytes)
{
  vsmmu::unmap(t, layout.iovaBase, backingBytes / 4096u);
  (void)vsmmu::detachEmptyL3InRange(t, layout.iovaBase, backingBytes);
}
} // namespace session
} // namespace sm8750video
