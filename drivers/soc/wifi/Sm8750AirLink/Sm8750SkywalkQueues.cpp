// SPDX-License-Identifier: BSD-2-Clause-Patent
// Four-queue / two-pool Skywalk datapath for Sm8750AirLink (macOS 27.3 / 26C5035r).
#include "Sm8750SkywalkQueues.h"

#include <IOKit/IOEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <string.h>

class IOSkywalkRxCompletionQueue;
class IOSkywalkTxCompletionQueue;

namespace {

// 32-byte IOSkywalkPacketBufferPool::PoolOptions layout (26C5035r).
struct PoolOptions {
  uint32_t packets;
  uint32_t buffers;
  uint32_t capacity;
  uint32_t buffersPerPacket;
  uint32_t segmentSize;
  uint32_t flags;
  uint64_t reserved;
};
static_assert(sizeof(PoolOptions) == 32u, "26C5035r PoolOptions size");

using SubmitAction = uint32_t (*)(OSObject *, IOSkywalkTxSubmissionQueue *, IOSkywalkPacket *const *, uint32_t, void *);
using SupplyAction = uint32_t (*)(OSObject *, IOSkywalkRxSubmissionQueue *, IOSkywalkPacket *const *, uint32_t, void *);
using TxCompletionAction = uint32_t (*)(OSObject *, IOSkywalkTxCompletionQueue *, IOSkywalkPacket **, uint32_t, void *);
using RxCompletionAction = uint32_t (*)(OSObject *, IOSkywalkRxCompletionQueue *, IOSkywalkPacket **, uint32_t, void *);

// Non-virtual exported IOSkywalkFamily entry points (verified in 26C5035r-mac17j.json).
extern "C" IOSkywalkPacketBufferPool *skywalkMakePool(const char *, OSObject *, uint32_t, const PoolOptions *)
    __asm__("__ZN25IOSkywalkPacketBufferPool8withNameEPKcP8OSObjectjPKNS_11PoolOptionsE");
extern "C" IOEventSource *skywalkMakeTxSubmit(IOSkywalkPacketBufferPool *, uint32_t, uint32_t, OSObject *,
                                              SubmitAction, void *, uint32_t)
    __asm__("__ZN26IOSkywalkTxSubmissionQueue8withPoolEP25IOSkywalkPacketBufferPooljjP8OSObjectPFjS3_PS_PKP15IOSkywalkPacketjPvES9_j");
extern "C" IOEventSource *skywalkMakeTxComplete(IOSkywalkPacketBufferPool *, uint32_t, uint32_t, OSObject *,
                                                TxCompletionAction, void *, uint32_t)
    __asm__("__ZN26IOSkywalkTxCompletionQueue8withPoolEP25IOSkywalkPacketBufferPooljjP8OSObjectPFjS3_PS_PP15IOSkywalkPacketjPvES8_j");
extern "C" IOEventSource *skywalkMakeRxSubmit(IOSkywalkPacketBufferPool *, uint32_t, uint32_t, uint32_t, OSObject *,
                                              SupplyAction, void *, uint32_t)
    __asm__("__ZN26IOSkywalkRxSubmissionQueue8withPoolEP25IOSkywalkPacketBufferPooljjjP8OSObjectPFjS3_PS_PKP15IOSkywalkPacketjPvES9_j");
extern "C" IOEventSource *skywalkMakeRxComplete(IOSkywalkPacketBufferPool *, uint32_t, uint32_t, OSObject *,
                                                RxCompletionAction, void *, uint32_t)
    __asm__("__ZN26IOSkywalkRxCompletionQueue8withPoolEP25IOSkywalkPacketBufferPooljjP8OSObjectPFjS3_PS_PP15IOSkywalkPacketjPvES8_j");
extern "C" IOReturn skywalkAllocPacket(IOSkywalkPacketBufferPool *, uint32_t, IOSkywalkPacket **, uint32_t)
    __asm__("__ZN25IOSkywalkPacketBufferPool14allocatePacketEjPP15IOSkywalkPacketj");
extern "C" void skywalkFreePacket(IOSkywalkPacketBufferPool *, IOSkywalkPacket *)
    __asm__("__ZN25IOSkywalkPacketBufferPool16deallocatePacketEP15IOSkywalkPacket");
extern "C" IOReturn skywalkPreparePacket(IOSkywalkPacket *, IOEventSource *, uint32_t, uint32_t)
    __asm__("__ZN15IOSkywalkPacket16prepareWithQueueEP20IOSkywalkPacketQueuejj");
extern "C" IOReturn skywalkCompletePacket(IOSkywalkPacket *, IOEventSource *, uint32_t, uint32_t)
    __asm__("__ZN15IOSkywalkPacket17completeWithQueueEP20IOSkywalkPacketQueuejj");
extern "C" IOReturn skywalkSetPacketLength(IOSkywalkPacket *, uint32_t)
    __asm__("__ZN15IOSkywalkPacket13setDataLengthEj");
extern "C" IOReturn skywalkSetPacketOffsetAndLength(IOSkywalkPacket *, uint16_t, uint32_t)
    __asm__("__ZN15IOSkywalkPacket22setDataOffsetAndLengthEtj");
extern "C" IOReturn skywalkSetHeadroom(IOSkywalkPacket *, uint8_t)
    __asm__("__ZN22IOSkywalkNetworkPacket11setHeadroomEh");
extern "C" IOReturn skywalkSetLinkHeaderLength(IOSkywalkPacket *, uint8_t)
    __asm__("__ZN22IOSkywalkNetworkPacket19setLinkHeaderLengthEh");
extern "C" uint32_t skywalkPacketBuffers(const IOSkywalkPacket *)
    __asm__("__ZNK15IOSkywalkPacket20getPacketBufferCountEv");
extern "C" uint32_t skywalkPacketLength(const IOSkywalkPacket *)
    __asm__("__ZNK15IOSkywalkPacket13getDataLengthEv");
extern "C" uint16_t skywalkPacketOffset(const IOSkywalkPacket *)
    __asm__("__ZNK15IOSkywalkPacket13getDataOffsetEv");
extern "C" uint64_t skywalkPacketAddress(const IOSkywalkPacket *)
    __asm__("__ZNK15IOSkywalkPacket21getDataVirtualAddressEv");
extern "C" IOReturn skywalkEnqueueTx(IOEventSource *, IOSkywalkPacket *const *, uint32_t, uint32_t)
    __asm__("__ZN26IOSkywalkTxCompletionQueue14enqueuePacketsEPKP15IOSkywalkPacketjj");
extern "C" IOReturn skywalkEnqueueRx(IOEventSource *, IOSkywalkPacket *const *, uint32_t, uint32_t)
    __asm__("__ZN26IOSkywalkRxCompletionQueue14enqueuePacketsEPKP15IOSkywalkPacketjj");

constexpr uint32_t kTxSubmit = 0u;
constexpr uint32_t kTxComplete = 1u;
constexpr uint32_t kRxSubmit = 2u;
constexpr uint32_t kRxComplete = 3u;
constexpr uint32_t kEthHdrLen = 14u;

}  // namespace

class Sm8750SkywalkEvents : public IOEventSource {
  OSDeclareDefaultStructors(Sm8750SkywalkEvents)
  Sm8750SkywalkQueues *port_ = nullptr;

public:
  bool init(IOService *owner, Sm8750SkywalkQueues *port)
  {
    if (!IOEventSource::init(owner)) return false;
    port_ = port;
    return true;
  }

  bool checkForWork() override { return port_ ? port_->drain() : false; }

  void wake() { signalWorkAvailable(); }

  IOReturn retire()
  {
    if (!port_) return kIOReturnSuccess;
    port_->disableQueues();
    return port_->flushTransmit() ? kIOReturnSuccess : kIOReturnBusy;
  }
};
OSDefineMetaClassAndStructors(Sm8750SkywalkEvents, IOEventSource)

IOReturn Sm8750SkywalkQueues::open(IOService *owner, IOWorkLoop *loop, SendFn send, void *context)
{
  if (!owner || !loop || !send) return kIOReturnBadArgument;
  if (loop_) return kIOReturnBusy;

  loop_ = loop;
  loop_->retain();
  send_ = send;
  context_ = context;

  rxLock_ = IOLockAlloc();
  // Allocate kRxDepth ring entries + 1 heap-resident scratch entry used by drain().
  rx_ = static_cast<Frame *>(IOMallocZeroData(sizeof(Frame) * (kRxDepth + 1u)));
  events_ = new Sm8750SkywalkEvents;

  const PoolOptions txOpts{kTxPoolCount, kTxPoolCount, kCapacity, 1u, kSegmentSize, 0u, 0u};
  const PoolOptions rxOpts{kRxPoolCount, kRxPoolCount, kCapacity, 1u, kSegmentSize, 0u, 0u};
  txPool_ = skywalkMakePool("sm8750-awdl-tx", owner, 1u, &txOpts);
  rxPool_ = skywalkMakePool("sm8750-awdl-rx", owner, 1u, &rxOpts);

  if (!rxLock_ || !rx_ || !events_ || !events_->init(owner, this) || !txPool_ || !rxPool_) {
    releaseResources();
    return kIOReturnNoMemory;
  }

  queues_[kTxSubmit] = skywalkMakeTxSubmit(txPool_, kDepth, 0u, owner, submit, this, 0u);
  queues_[kTxComplete] = skywalkMakeTxComplete(txPool_, kDepth, 0u, owner, nullptr, nullptr, 0u);
  queues_[kRxSubmit] = skywalkMakeRxSubmit(rxPool_, kDepth, 1u, 0u, owner, receiveBuffers, this, 0u);
  queues_[kRxComplete] = skywalkMakeRxComplete(rxPool_, kDepth, 0u, owner, nullptr, nullptr, 0u);

  for (auto *q : queues_) {
    const IOReturn rc = q ? loop_->addEventSource(q) : kIOReturnNoMemory;
    if (rc != kIOReturnSuccess) {
      releaseResources();
      return rc;
    }
    ++added_;
  }

  const IOReturn evRc = loop_->addEventSource(events_);
  if (evRc != kIOReturnSuccess) {
    releaseResources();
    return evRc;
  }
  eventsAttached_ = true;
  __atomic_store_n(&open_, true, __ATOMIC_RELEASE);
  return kIOReturnSuccess;
}

IOReturn Sm8750SkywalkQueues::quiesce()
{
  if (!loop_) return kIOReturnSuccess;
  __atomic_store_n(&open_, false, __ATOMIC_RELEASE);
  return loop_->runAction(
      [](OSObject *ev, void *, void *, void *, void *) -> IOReturn {
        return static_cast<Sm8750SkywalkEvents *>(ev)->retire();
      },
      events_);
}

IOReturn Sm8750SkywalkQueues::close()
{
  const IOReturn rc = quiesce();
  if (loop_) {
    if (rc != kIOReturnSuccess && txDoneCount_ > 0u && txPool_) {
      // Complete any uncompletable TX packets against kTxSubmit before returning them to txPool_
      // so IOSkywalk packet prepare/complete invariants hold during forced teardown.
      for (uint32_t i = 0u; i < txDoneCount_; ++i) {
        if (txDone_[i]) {
          if (queues_[kTxSubmit]) skywalkCompletePacket(txDone_[i], queues_[kTxSubmit], 0u, 0u);
          skywalkFreePacket(txPool_, txDone_[i]);
        }
        txDone_[i] = nullptr;
      }
      txDoneCount_ = 0u;
      __atomic_store_n(&txPending_, 0u, __ATOMIC_RELEASE);
    }
    releaseResources();
  }
  return rc;
}

void Sm8750SkywalkQueues::enableQueues()
{
  // Enable RX & completion queues before TX submission queue (3 -> 2 -> 1 -> 0).
  for (uint32_t i = kQueues; i-- > 0u;) {
    if (queues_[i]) queues_[i]->enable();
  }
}

void Sm8750SkywalkQueues::disableQueues()
{
  // Stop TX submission first, then completions and RX (0 -> 1 -> 2 -> 3).
  for (uint32_t i = 0u; i < kQueues; ++i) {
    if (queues_[i]) queues_[i]->disable();
  }
}

void Sm8750SkywalkQueues::pokeTransmit()
{
  if (__atomic_load_n(&open_, __ATOMIC_ACQUIRE) && events_ && hasPendingTransmit()) {
    events_->wake();
  }
}

void Sm8750SkywalkQueues::releaseResources()
{
  if (eventsAttached_) loop_->removeEventSource(events_);
  eventsAttached_ = false;
  while (added_ > 0u) loop_->removeEventSource(queues_[--added_]);
  for (auto &q : queues_) {
    if (q) q->release();
    q = nullptr;
  }
  if (events_) events_->release();
  events_ = nullptr;
  if (txPool_) reinterpret_cast<OSObject *>(txPool_)->release();
  txPool_ = nullptr;
  if (rxPool_) reinterpret_cast<OSObject *>(rxPool_)->release();
  rxPool_ = nullptr;
  if (rx_) IOFreeData(rx_, sizeof(Frame) * (kRxDepth + 1u));
  rx_ = nullptr;
  if (rxLock_) IOLockFree(rxLock_);
  rxLock_ = nullptr;
  rxHead_ = 0u;
  rxCount_ = 0u;
  txDoneCount_ = 0u;
  __atomic_store_n(&txPending_, 0u, __ATOMIC_RELEASE);
  if (loop_) {
    loop_->release();
    loop_ = nullptr;
  }
}

void Sm8750SkywalkQueues::registrationQueues(IOSkywalkPacketQueue *(&out)[kQueues]) const
{
  for (uint32_t i = 0u; i < kQueues; ++i) {
    out[i] = reinterpret_cast<IOSkywalkPacketQueue *>(queues_[i]);
  }
}

uint32_t Sm8750SkywalkQueues::submit(OSObject *, IOSkywalkTxSubmissionQueue *,
                                    IOSkywalkPacket *const *packets, uint32_t count, void *context)
{
  auto &port = *static_cast<Sm8750SkywalkQueues *>(context);
  if (!__atomic_load_n(&port.open_, __ATOMIC_ACQUIRE)) return 0u;

  // Reclaim already-completed TX descriptors before processing a new burst.
  if (port.txDoneCount_ >= kDepth || port.txDoneCount_ + count > kDepth) {
    port.flushTransmit();
  }

  uint32_t accepted = 0u;
  uint32_t sentOk = 0u;
  uint32_t dropped = 0u;
  while (accepted < count && port.txDoneCount_ < kDepth) {
    IOSkywalkPacket *packet = packets[accepted];
    const uint32_t length = skywalkPacketLength(packet);
    const uint32_t offset = skywalkPacketOffset(packet);
    const auto *base = reinterpret_cast<const uint8_t *>(skywalkPacketAddress(packet));
    const bool valid = base != nullptr && skywalkPacketBuffers(packet) == 1u &&
                       length >= kEthHdrLen && length <= kFrameMax &&
                       offset <= kCapacity - length;
    // Never return 0 or stop early on malformed packets or lower-layer backpressure:
    // IOSkywalkTxSubmissionQueue wedges permanently with no re-signal path. Tail-drop
    // and always complete the packet cleanly via txDone_.
    if (!valid || port.send_(port.context_, base + offset, length) != 0) {
      ++dropped;
    } else {
      ++sentOk;
    }
    port.txDone_[port.txDoneCount_++] = packet;
    ++accepted;
  }

  if (sentOk) __atomic_add_fetch(&port.txAccepted_, sentOk, __ATOMIC_RELAXED);
  if (dropped) __atomic_add_fetch(&port.txDropped_, dropped, __ATOMIC_RELAXED);
  __atomic_store_n(&port.txPending_, port.txDoneCount_, __ATOMIC_RELEASE);
  if (accepted || port.txDoneCount_) {
    // Queue releases ownership of the accepted prefix only after submit() returns.
    port.events_->wake();
  }
  return accepted;
}

uint32_t Sm8750SkywalkQueues::receiveBuffers(OSObject *, IOSkywalkRxSubmissionQueue *,
                                            IOSkywalkPacket *const *, uint32_t, void *)
{
  // RX packets are allocated on demand from rxPool_ when frames arrive.
  return 0u;
}

bool Sm8750SkywalkQueues::flushTransmit()
{
  while (txDoneCount_ > 0u) {
    uint32_t batch = txDoneCount_ > (kDepth / 2u) ? (kDepth / 2u) : txDoneCount_;
    IOReturn rc = skywalkEnqueueTx(queues_[kTxComplete], txDone_, batch, 0u);
    while (rc != kIOReturnSuccess && batch > 1u) {
      batch >>= 1u;
      rc = skywalkEnqueueTx(queues_[kTxComplete], txDone_, batch, 0u);
    }
    if (rc != kIOReturnSuccess) {
      __atomic_store_n(&txPending_, txDoneCount_, __ATOMIC_RELEASE);
      return false;
    }
    txDoneCount_ -= batch;
    if (txDoneCount_ > 0u) {
      memmove(txDone_, txDone_ + batch, txDoneCount_ * sizeof(txDone_[0]));
    }
    __atomic_add_fetch(&txCompleted_, batch, __ATOMIC_RELAXED);
  }
  __atomic_store_n(&txPending_, 0u, __ATOMIC_RELEASE);
  return true;
}

bool Sm8750SkywalkQueues::enqueueRxParts(const uint8_t dstMac[6], const uint8_t srcMac[6],
                                        uint16_t etherTypeHost, const uint8_t *payload,
                                        uint32_t payloadLen)
{
  const uint32_t total = kEthHdrLen + payloadLen;
  if (!dstMac || !srcMac || (payloadLen > 0u && !payload) || total > kFrameMax ||
      !__atomic_load_n(&open_, __ATOMIC_ACQUIRE)) {
    return false;
  }
  IOLockLock(rxLock_);
  const bool room = rxCount_ < kRxDepth;
  if (room) {
    Frame &next = rx_[(rxHead_ + rxCount_) % kRxDepth];
    next.length = static_cast<uint16_t>(total);
    memcpy(next.bytes + 0u, dstMac, 6u);
    memcpy(next.bytes + 6u, srcMac, 6u);
    next.bytes[12u] = static_cast<uint8_t>((etherTypeHost >> 8) & 0xffu);
    next.bytes[13u] = static_cast<uint8_t>(etherTypeHost & 0xffu);
    if (payloadLen > 0u) memcpy(next.bytes + kEthHdrLen, payload, payloadLen);
    ++rxCount_;
  }
  IOLockUnlock(rxLock_);
  if (room) {
    events_->wake();
  } else {
    __atomic_add_fetch(&rxDropped_, 1u, __ATOMIC_RELAXED);
  }
  return room;
}

bool Sm8750SkywalkQueues::completeReceive(const Frame &frame)
{
  IOSkywalkPacket *packet = nullptr;
  if (skywalkAllocPacket(rxPool_, 1u, &packet, 1u) != kIOReturnSuccess || !packet) return false;
  const bool prepared = skywalkPreparePacket(packet, queues_[kRxSubmit], 0u, 0u) == kIOReturnSuccess;
  if (prepared && skywalkPacketBuffers(packet) == 1u &&
      skywalkSetPacketOffsetAndLength(packet, 0u, frame.length) == kIOReturnSuccess) {
    auto *dst = reinterpret_cast<uint8_t *>(skywalkPacketAddress(packet));
    if (dst && reinterpret_cast<OSObject *>(packet)->metaCast("IOSkywalkNetworkPacket") &&
        skywalkSetHeadroom(packet, 0u) == kIOReturnSuccess &&
        skywalkSetLinkHeaderLength(packet, static_cast<uint8_t>(kEthHdrLen)) == kIOReturnSuccess) {
      memcpy(dst, frame.bytes, frame.length);
      if (skywalkEnqueueRx(queues_[kRxComplete], &packet, 1u, 0u) == kIOReturnSuccess) return true;
      bzero(dst, frame.length);
    }
  }
  if (prepared) {
    skywalkSetPacketLength(packet, 0u);
    skywalkCompletePacket(packet, queues_[kRxSubmit], 0u, 0u);
  }
  skywalkFreePacket(rxPool_, packet);
  return false;
}

bool Sm8750SkywalkQueues::drain()
{
  if (!__atomic_load_n(&open_, __ATOMIC_ACQUIRE)) return false;
  if (!flushTransmit() && backpressure_) {
    backpressure_(context_);
  }
  bool more = false;
  Frame &scratch = rx_[kRxDepth];
  for (uint32_t i = 0u; i < kDrainBatch; ++i) {
    IOLockLock(rxLock_);
    if (rxCount_ == 0u) {
      IOLockUnlock(rxLock_);
      return false;
    }
    scratch.length = rx_[rxHead_].length;
    memcpy(scratch.bytes, rx_[rxHead_].bytes, scratch.length);
    rxHead_ = (rxHead_ + 1u) % kRxDepth;
    more = --rxCount_ != 0u;
    IOLockUnlock(rxLock_);
    if (completeReceive(scratch)) {
      __atomic_add_fetch(&rxDelivered_, 1u, __ATOMIC_RELAXED);
    } else {
      __atomic_add_fetch(&rxDropped_, 1u, __ATOMIC_RELAXED);
    }
  }
  return more;
}

Sm8750SkywalkQueues::Statistics Sm8750SkywalkQueues::statistics() const
{
  return {
      __atomic_load_n(&rxDelivered_, __ATOMIC_RELAXED),
      __atomic_load_n(&rxDropped_, __ATOMIC_RELAXED),
      __atomic_load_n(&txAccepted_, __ATOMIC_RELAXED),
      __atomic_load_n(&txCompleted_, __ATOMIC_RELAXED),
      __atomic_load_n(&txDropped_, __ATOMIC_RELAXED),
  };
}
