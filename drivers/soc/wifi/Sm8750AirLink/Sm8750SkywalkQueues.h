// SPDX-License-Identifier: BSD-2-Clause-Patent
// Four-queue / two-pool IOSkywalkEthernetInterface datapath for Sm8750AirLink (awdl0).
// Pinned to macOS 27.3 (26C5035r) IOSkywalkFamily exported symbols.
#pragma once

#include "Sm8750AirLinkState.h"

#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <stdint.h>

class Sm8750SkywalkEvents;
class IOEventSource;
class IOWorkLoop;
class IOSkywalkPacket;
class IOSkywalkPacketBufferPool;
class IOSkywalkPacketQueue;
class IOSkywalkRxSubmissionQueue;
class IOSkywalkTxSubmissionQueue;

class Sm8750SkywalkQueues {
public:
  using SendFn = int (*)(void *context, const uint8_t *frame, uint32_t length);

  static constexpr uint32_t kQueues = 4u;
  static constexpr uint32_t kFrameMax = sm8750_airlink::kSkywalkFrameMax;

  struct Statistics {
    uint32_t rxDelivered;
    uint32_t rxDropped;
    uint32_t txAccepted;
    uint32_t txCompleted;
    uint32_t txDropped;
  };

  IOReturn open(IOService *owner, IOWorkLoop *loop, SendFn send, void *context);
  IOReturn quiesce();
  IOReturn close();

  // Reverse-order enable (3 -> 2 -> 1 -> 0) and forward disable (0 -> 1 -> 2 -> 3); call on loop_.
  // Returns false (without enabling queues) if lazy RX staging ring allocation fails.
  bool enableQueues();
  void disableQueues();
  // Poll/re-arm stranded TX completions if kTxComplete experienced transient backpressure; call on loop_.
  bool hasPendingTransmit() const { return __atomic_load_n(&txPending_, __ATOMIC_ACQUIRE) != 0u; }
  void pokeTransmit();

  // Thread-safe RX enqueue helper (safe to invoke from Sm8750Wifi's ladder thread).
  bool enqueueRxParts(const uint8_t dstMac[6], const uint8_t srcMac[6], uint16_t etherTypeHost,
                      const uint8_t *payload, uint32_t payloadLen);

  void registrationQueues(IOSkywalkPacketQueue *(&out)[kQueues]) const;
  IOSkywalkPacketBufferPool *txPool() const { return txPool_; }
  IOSkywalkPacketBufferPool *rxPool() const { return rxPool_; }
  Statistics statistics() const;

private:
  friend class Sm8750SkywalkEvents;

  // Queue/pool sizes sized to match IOSkywalkEthernetInterface AWDL bursts (MTU 1500 <= 2048 B buffer,
  // 4 KiB page segments, 128-entry ring depth matching WifiAwdlBridge::kAwdlDataQueueCap, 64-frame drain batch).
  static constexpr uint32_t kDepth = 128u;
  static constexpr uint32_t kRxDepth = sm8750_airlink::kSkywalkRxDepth;
  static constexpr uint32_t kCapacity = 2048u;
  static constexpr uint32_t kTxPoolCount = 1024u;
  static constexpr uint32_t kRxPoolCount = 256u;
  static constexpr uint32_t kSegmentSize = 4096u;
  static constexpr uint32_t kDrainBatch = 64u;

  using Frame = sm8750_airlink::SkywalkRxFrame;

  static uint32_t submit(OSObject *target, IOSkywalkTxSubmissionQueue *queue,
                         IOSkywalkPacket *const *packets, uint32_t count, void *context);
  static uint32_t receiveBuffers(OSObject *target, IOSkywalkRxSubmissionQueue *queue,
                                 IOSkywalkPacket *const *packets, uint32_t count, void *context);

  bool flushTransmit();
  bool drain();
  bool completeReceive(const Frame &frame);
  bool ensureRxRing();
  void releaseRxRing();
  void releaseResources();

  IOWorkLoop *loop_ = nullptr;
  IOEventSource *queues_[kQueues]{};
  uint32_t added_ = 0u;
  IOSkywalkPacketBufferPool *txPool_ = nullptr;
  IOSkywalkPacketBufferPool *rxPool_ = nullptr;
  Sm8750SkywalkEvents *events_ = nullptr;
  bool eventsAttached_ = false;
  bool open_ = false;
  SendFn send_ = nullptr;
  void *context_ = nullptr;

  IOLock *rxLock_ = nullptr;
  sm8750_airlink::SkywalkRxRing *rx_ = nullptr;  // Lazily allocated while queues are enabled (~400.5 KiB)
  Frame rxScratch_{};                            // Object-lifetime drain scratch (safe across releaseRxRing)

  IOSkywalkPacket *txDone_[kDepth]{};
  uint32_t txDoneCount_ = 0u;
  uint32_t txPending_ = 0u;

  uint32_t rxDelivered_ = 0u;
  uint32_t rxDropped_ = 0u;
  uint32_t txAccepted_ = 0u;
  uint32_t txCompleted_ = 0u;
  uint32_t txDropped_ = 0u;
};
