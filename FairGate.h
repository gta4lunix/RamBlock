// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// A fair gate with direct handoff.
//
// The kernel mutex used before q6 let a newly arriving writer barge ahead of a
// reader that was already waiting. This gate decides the next owner at release
// time and hands the gate to it directly; the next owner is already recorded,
// so nobody can take the gate in between.
//
// Readers are preferred. After kReaderStreak consecutive reader grants a
// waiting writer is admitted, so a continuous reader stream cannot starve
// writes. A function-pointer ops table keeps this non-templated for the
// clang-24 kernel build; the host tests and the kernel run the same class.

#include <stdint.h>

struct FairGateOps {
  void *ctx;
  void (*lock)(void *ctx);
  void (*unlock)(void *ctx);
  uint64_t (*now)(void *ctx);
  int (*sleep)(void *ctx, void *event, uint64_t deadlineNs);
  void (*wakeup)(void *ctx, void *event, bool one);
};

class FairGate {
public:
  static constexpr uint32_t kReaderStreak = 4u;
  static constexpr uint32_t kReadClass = 1u;
  static constexpr uint32_t kWriteClass = 2u;
  static constexpr uint64_t kSleepSliceNs = 100000000ull;  // 100 ms recheck

  void init(const FairGateOps &ops_, uint32_t streak = kReaderStreak) {
    ops = ops_;
    streakCap = streak ? streak : 1u;
    busy = false;
    readersWaiting = 0;
    writersWaiting = 0;
    readerStreak = 0;
    grant = 0;
    lostWakeups = 0;
    readerQueueMax = 0;
    writerQueueMax = 0;
    readerStreakHits = 0;
  }

  void acquire(bool write) {
    ops.lock(ops.ctx);
    if (!busy) {
      busy = true;
      ops.unlock(ops.ctx);
      return;
    }
    if (write) {
      ++writersWaiting;
      if (writersWaiting > writerQueueMax) writerQueueMax = writersWaiting;
    } else {
      ++readersWaiting;
      if (readersWaiting > readerQueueMax) readerQueueMax = readersWaiting;
    }
    const uint32_t cls = write ? kWriteClass : kReadClass;
    for (;;) {
      const uint64_t deadline = ops.now(ops.ctx) + kSleepSliceNs;
      const int slept = ops.sleep(ops.ctx,
          write ? &writeEvent : &readEvent, deadline);
      if (grant == cls) {
        if (slept != 0) ++lostWakeups;
        break;
      }
    }
    grant = 0;
    if (write) --writersWaiting;
    else --readersWaiting;
    ops.unlock(ops.ctx);
  }

  void release(bool write) {
    (void)write;
    ops.lock(ops.ctx);
    const uint32_t next = pickNext(readersWaiting, writersWaiting,
        readerStreak, streakCap);
    if (next == kReadClass) {
      ++readerStreak;
    } else if (next == kWriteClass) {
      readerStreak = 0;
      if (readersWaiting != 0) ++readerStreakHits;
    }
    if (next != 0) {
      grant = next;
      ops.wakeup(ops.ctx, next == kReadClass ? &readEvent : &writeEvent, true);
    } else {
      busy = false;
    }
    ops.unlock(ops.ctx);
  }

  static uint32_t pickNext(uint32_t readers, uint32_t writers, uint32_t streak,
      uint32_t cap) {
    if ((readers != 0) && ((writers == 0) || (streak < cap))) {
      return kReadClass;
    }
    if (writers != 0) return kWriteClass;
    return 0;
  }

  uint32_t readerQueueMaxValue(void) const { return readerQueueMax; }
  uint32_t writerQueueMaxValue(void) const { return writerQueueMax; }
  uint32_t readerWaitingValue(void) const { return readersWaiting; }
  uint32_t writerWaitingValue(void) const { return writersWaiting; }
  uint64_t lostWakeupCount(void) const { return lostWakeups; }
  uint32_t readerStreakHitCount(void) const { return readerStreakHits; }

private:
  FairGateOps ops = {};
  uint32_t streakCap = kReaderStreak;
  bool busy = false;
  uint32_t readersWaiting = 0;
  uint32_t writersWaiting = 0;
  uint32_t readerStreak = 0;
  uint32_t grant = 0;
  uint32_t readEvent = 0;
  uint32_t writeEvent = 0;
  uint64_t lostWakeups = 0;
  uint32_t readerQueueMax = 0;
  uint32_t writerQueueMax = 0;
  uint32_t readerStreakHits = 0;
};
