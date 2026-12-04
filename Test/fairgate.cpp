// Host tests for FairGate.h: policy, direct handoff, no barging, writers under
// a continuous reader stream, and a threaded stress run with an ownership
// invariant and a lost-wakeup check.
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>
#include "../FairGate.h"

struct HostCtx {
  std::mutex mutex;
  std::condition_variable cv;
};

static void hostLock(void *c) { static_cast<HostCtx *>(c)->mutex.lock(); }
static void hostUnlock(void *c) { static_cast<HostCtx *>(c)->mutex.unlock(); }
static uint64_t hostNow(void *) {
  return (uint64_t) std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}
static int hostSleep(void *c, void *, uint64_t deadlineNs) {
  HostCtx &ctx = *static_cast<HostCtx *>(c);
  std::unique_lock<std::mutex> l(ctx.mutex, std::adopt_lock);
  const auto deadline = std::chrono::steady_clock::time_point(
      std::chrono::nanoseconds(deadlineNs));
  const auto result = ctx.cv.wait_until(l, deadline);
  l.release();
  return result == std::cv_status::timeout ? 1 : 0;
}
static void hostWakeup(void *c, void *, bool) {
  static_cast<HostCtx *>(c)->cv.notify_all();
}
static FairGateOps hostOps(HostCtx &ctx) {
  return FairGateOps{&ctx, hostLock, hostUnlock, hostNow, hostSleep,
      hostWakeup};
}

using Gate = FairGate;

static void policy(void) {
  using G = Gate;
  assert(G::pickNext(0, 0, 0, 4) == 0);
  assert(G::pickNext(1, 0, 0, 4) == G::kReadClass);
  assert(G::pickNext(0, 1, 0, 4) == G::kWriteClass);
  assert(G::pickNext(1, 1, 0, 4) == G::kReadClass);
  assert(G::pickNext(1, 1, 3, 4) == G::kReadClass);
  assert(G::pickNext(1, 1, 4, 4) == G::kWriteClass);
  assert(G::pickNext(2, 1, 4, 4) == G::kWriteClass);
  assert(G::pickNext(1, 1, 4, 8) == G::kReadClass);
  assert(G::pickNext(0, 2, 100, 4) == G::kWriteClass);
  assert(G::pickNext(2, 0, 100, 4) == G::kReadClass);
  puts("PASS: policy");
}

struct Owner {
  std::atomic<int> count{0};
  std::atomic<int> max{0};
  void enter() {
    const int value = ++count;
    int prior = max.load();
    while ((value > prior) &&
        !max.compare_exchange_weak(prior, value)) {
    }
  }
  void leave() { --count; }
};

static void stress(void) {
  HostCtx ctx;
  Gate gate;
  gate.init(hostOps(ctx));
  Owner owner;
  std::atomic<bool> failed{false};
  std::vector<std::thread> threads;
  for (int i = 0; i < 8; ++i) {
    const bool write = (i & 1) != 0;
    threads.emplace_back([&, write] {
      for (int n = 0; n < 20000; ++n) {
        gate.acquire(write);
        owner.enter();
        if (owner.count.load() != 1) failed = true;
        owner.leave();
        gate.release(write);
        if ((n & 15) == 0) std::this_thread::yield();
      }
    });
  }
  for (auto &t : threads) t.join();
  assert(!failed.load());
  assert(owner.max.load() == 1);
  assert(gate.lostWakeupCount() == 0);
  printf("PASS: stress max_owners=%d reader_qmax=%u writer_qmax=%u\n",
      owner.max.load(), gate.readerQueueMaxValue(),
      gate.writerQueueMaxValue());
}

static void handoff(void) {
  HostCtx ctx;
  Gate gate;
  gate.init(hostOps(ctx));
  std::atomic<uint64_t> writerGrants{0};
  std::atomic<bool> readerStarted{false};
  std::atomic<bool> writerStop{false};
  std::atomic<uint64_t> readerDelay{0};

  std::thread writer([&] {
    for (int n = 0; n < 200000 && !writerStop.load(); ++n) {
      gate.acquire(true);
      writerGrants.fetch_add(1);
      const bool last = readerStarted.load();
      gate.release(true);
      if (last) break;
    }
  });
  std::thread reader([&] {
    // Let the writer stream for a while, then ask for the gate.
    while (writerGrants.load() < 5000) std::this_thread::yield();
    const uint64_t before = writerGrants.load();
    readerStarted = true;
    gate.acquire(false);
    const uint64_t after = writerGrants.load();
    readerDelay = after - before;
    gate.release(false);
    writerStop = true;
  });
  reader.join();
  writer.join();
  assert(readerStarted.load());
  // The reader arrives during the writer's hold; it must get in within the
  // writer grant already in flight (allow one scheduling race).
  assert(readerDelay.load() <= 2);
  printf("PASS: handoff reader waited %llu writer grants\n",
      (unsigned long long) readerDelay.load());
}

static void writerUnderReaderStream(void) {
  HostCtx ctx;
  Gate gate;
  gate.init(hostOps(ctx));
  std::atomic<bool> stop{false};
  std::atomic<int> readersDone{0};
  std::atomic<uint64_t> readerGrants{0};
  std::atomic<uint64_t> writerGrants{0};

  std::vector<std::thread> readers;
  for (int i = 0; i < 3; ++i) {
    readers.emplace_back([&] {
      for (int n = 0; n < 30000; ++n) {
        gate.acquire(false);
        readerGrants.fetch_add(1);
        gate.release(false);
      }
      ++readersDone;
    });
  }
  std::thread writer([&] {
    for (int n = 0; n < 20000; ++n) {
      gate.acquire(true);
      writerGrants.fetch_add(1);
      gate.release(true);
    }
  });
  writer.join();
  for (auto &t : readers) t.join();
  assert(readersDone.load() == 3);
  assert(writerGrants.load() == 20000);
  assert(gate.readerStreakHitCount() > 0);
  assert(gate.lostWakeupCount() == 0);
  printf("PASS: writer completed under reader stream (rsc=%u)\n",
      gate.readerStreakHitCount());
}

static void continuousReaders(void) {
  HostCtx ctx;
  Gate gate;
  gate.init(hostOps(ctx));
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> writerGrants{0};

  std::vector<std::thread> readers;
  for (int i = 0; i < 4; ++i) {
    readers.emplace_back([&] {
      while (!stop.load()) {
        gate.acquire(false);
        gate.release(false);
      }
    });
  }
  std::thread writer([&] {
    for (int n = 0; n < 5000; ++n) {
      gate.acquire(true);
      writerGrants.fetch_add(1);
      gate.release(true);
    }
    stop = true;
  });
  writer.join();
  for (auto &t : readers) t.join();
  assert(writerGrants.load() == 5000);
  assert(gate.readerStreakHitCount() > 0);
  assert(gate.lostWakeupCount() == 0);
  printf("PASS: continuous readers did not starve writer (rsc=%u)\n",
      gate.readerStreakHitCount());
}

int main() {
  policy();
  handoff();
  writerUnderReaderStream();
  continuousReaders();
  stress();
  puts("PASS: FairGate");
  return 0;
}
