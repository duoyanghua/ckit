// Tests for ob::BroadcastSPMC (Disruptor-style independent-cursor broadcast SPMC).
//
// Coverage: capacity rounding, broadcast fan-out, late subscribers, backpressure,
// ring wrap, ack_batch incremental acknowledgement, Subscriber RAII/move/MaxConsumers,
// non-trivial payloads, close/drain (forms A and B), plus 1-producer/multi-subscriber
// stress including dynamic subscribe/unsubscribe churn and mid-stream late subscribe.
#include <ckit/broadcast_spmc/broadcast_spmc.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "test_utils.hpp"

using namespace ckit_test;

#ifndef CKIT_BSPMC_N
#define CKIT_BSPMC_N 100000
#endif

namespace {

using u64 = std::uint64_t;

inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#else
  std::this_thread::yield();
#endif
}

void section(const char* name) { std::printf("-- %s --\n", name); }

struct Msg {
  u64 v;
  u64 check;
};
struct alignas(64) Big64 {
  u64 v;
};
struct Pair2 {
  int a;
  int b;
  Pair2(int x, int y) noexcept : a(x), b(y) {}
};

// Non-trivially destructible payload: the queue must destroy every element
// exactly once, either when a cursor passes it (producer refresh) or when the
// queue itself is destroyed.
struct Tracked {
  static std::atomic<int> live;
  static std::atomic<int> destroyed;
  int v;
  explicit Tracked(int x) noexcept : v(x) { live.fetch_add(1, std::memory_order_relaxed); }
  Tracked(const Tracked& o) noexcept : v(o.v) { live.fetch_add(1, std::memory_order_relaxed); }
  Tracked(Tracked&& o) noexcept : v(o.v) { live.fetch_add(1, std::memory_order_relaxed); }
  Tracked& operator=(const Tracked&) = default;
  Tracked& operator=(Tracked&&) = default;
  ~Tracked() noexcept {
    live.fetch_sub(1, std::memory_order_relaxed);
    destroyed.fetch_add(1, std::memory_order_relaxed);
  }
};
std::atomic<int> Tracked::live{0};
std::atomic<int> Tracked::destroyed{0};

void reset_tracked() {
  Tracked::live.store(0, std::memory_order_relaxed);
  Tracked::destroyed.store(0, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Capacity: the constructor rounds up to a power of two via std::bit_ceil.
// ---------------------------------------------------------------------------
void test_capacity() {
  section("capacity");
  {
    ob::BroadcastSPMC<int> q(8);
    CKIT_CHECK_EQ(q.capacity(), std::size_t{8});
  }
  {
    ob::BroadcastSPMC<int> q(5);
    CKIT_CHECK_EQ(q.capacity(), std::size_t{8});
  }
  {
    ob::BroadcastSPMC<int> q(16);
    CKIT_CHECK_EQ(q.capacity(), std::size_t{16});
  }
  {
    ob::BroadcastSPMC<int> q(1);
    CKIT_CHECK_EQ(q.capacity(), std::size_t{1});
    auto s = q.subscribe();
    CKIT_CHECK(static_cast<bool>(s));
    CKIT_CHECK(q.try_publish(7));
    CKIT_CHECK(!q.try_publish(8));  // a live subscriber gates the ring at cap
    int v = 0;
    CKIT_CHECK_EQ(s.consume_all([&](const int& x) { v = x; }), std::size_t{1});
    CKIT_CHECK_EQ(v, 7);
  }
  {
    ob::BroadcastSPMC<int> q(0);
    CKIT_CHECK_EQ(q.capacity(), std::size_t{1});
  }
  {
    ob::BroadcastSPMC<int> q;
    CKIT_CHECK_EQ(q.capacity(), std::size_t{65536});
  }
}

void test_basic() {
  section("basic");
  ob::BroadcastSPMC<int> q(8);
  auto s = q.subscribe();
  CKIT_CHECK(static_cast<bool>(s));
  CKIT_CHECK_EQ(s.consume_all([](const int&) {}), std::size_t{0});

  for (int i = 1; i <= 5; ++i) CKIT_CHECK(q.try_publish(i));
  std::vector<int> got;
  CKIT_CHECK_EQ(s.consume_all([&](const int& x) { got.push_back(x); }), std::size_t{5});
  CKIT_CHECK_EQ(got.size(), std::size_t{5});
  for (std::size_t i = 0; i < got.size() && i < 5; ++i) CKIT_CHECK_EQ(got[i], static_cast<int>(i + 1));
  CKIT_CHECK_EQ(s.consume_all([](const int&) {}), std::size_t{0});

  CKIT_CHECK(q.try_publish(6));
  got.clear();
  CKIT_CHECK_EQ(s.consume_all([&](const int& x) { got.push_back(x); }), std::size_t{1});
  CKIT_CHECK_EQ(got.size(), std::size_t{1});
  CKIT_CHECK_EQ(got[0], 6);
}

void test_broadcast() {
  section("broadcast");
  ob::BroadcastSPMC<int> q(16);
  auto s1 = q.subscribe();
  auto s2 = q.subscribe();
  auto s3 = q.subscribe();
  CKIT_CHECK(static_cast<bool>(s1) && static_cast<bool>(s2) && static_cast<bool>(s3));

  for (int i = 0; i < 10; ++i) CKIT_CHECK(q.try_publish(i));

  auto drain = [&](auto& s) {
    std::vector<int> v;
    const std::size_t n = s.consume_all([&](const int& x) { v.push_back(x); });
    CKIT_CHECK_EQ(n, std::size_t{10});
    CKIT_CHECK_EQ(v.size(), std::size_t{10});
    for (std::size_t i = 0; i < v.size() && i < 10; ++i) CKIT_CHECK_EQ(v[i], static_cast<int>(i));
  };
  drain(s1);
  drain(s2);
  drain(s3);
}

void test_late_subscriber() {
  section("late subscriber");
  ob::BroadcastSPMC<int> q(16);
  auto s1 = q.subscribe();
  for (int i = 0; i < 5; ++i) CKIT_CHECK(q.try_publish(i));
  CKIT_CHECK_EQ(s1.consume_all([](const int&) {}), std::size_t{5});

  auto s2 = q.subscribe();  // starts at the current write_seq, no replay
  CKIT_CHECK(static_cast<bool>(s2));
  for (int i = 5; i < 8; ++i) CKIT_CHECK(q.try_publish(i));

  std::vector<int> v1, v2;
  CKIT_CHECK_EQ(s1.consume_all([&](const int& x) { v1.push_back(x); }), std::size_t{3});
  CKIT_CHECK_EQ(s2.consume_all([&](const int& x) { v2.push_back(x); }), std::size_t{3});
  CKIT_CHECK_EQ(v1.size(), std::size_t{3});
  CKIT_CHECK_EQ(v2.size(), std::size_t{3});
  CKIT_CHECK_EQ(v1[0], 5);
  CKIT_CHECK_EQ(v1[2], 7);
  CKIT_CHECK_EQ(v2[0], 5);
  CKIT_CHECK_EQ(v2[2], 7);
}

void test_backpressure() {
  section("backpressure");
  {
    ob::BroadcastSPMC<int> q(4);
    auto s = q.subscribe();
    for (int i = 0; i < 4; ++i) CKIT_CHECK(q.try_publish(i));
    CKIT_CHECK(!q.try_publish(99));
    CKIT_CHECK_EQ(s.consume_all([](const int&) {}), std::size_t{4});
    CKIT_CHECK(q.try_publish(99));
    for (int i = 0; i < 3; ++i) CKIT_CHECK(q.try_publish(i));
    CKIT_CHECK(!q.try_publish(100));
  }
  {
    // The slow subscriber holds the producer back until it unsubscribes.
    ob::BroadcastSPMC<int> q(2);
    auto s1 = q.subscribe();
    auto s2 = q.subscribe();
    CKIT_CHECK(q.try_publish(1));
    CKIT_CHECK(q.try_publish(2));
    CKIT_CHECK(!q.try_publish(3));
    CKIT_CHECK_EQ(s1.consume_all([](const int&) {}), std::size_t{2});
    CKIT_CHECK(!q.try_publish(3));
    s2.reset();
    CKIT_CHECK(!static_cast<bool>(s2));
    CKIT_CHECK(q.try_publish(3));
  }
  {
    // Subscriber destructor unsubscribes.
    ob::BroadcastSPMC<int> q(2);
    {
      auto s = q.subscribe();
      CKIT_CHECK(q.try_publish(1));
      CKIT_CHECK(q.try_publish(2));
      CKIT_CHECK(!q.try_publish(3));
    }
    CKIT_CHECK(q.try_publish(3));
    CKIT_CHECK(q.try_publish(4));
  }
}

void test_ring_wrap() {
  section("ring wrap");
  constexpr int kCap = 4;
  ob::BroadcastSPMC<u64> q(kCap);
  auto s1 = q.subscribe();
  auto s2 = q.subscribe();
  u64 seq = 0;

  for (int round = 0; round < 500; ++round) {
    for (int i = 0; i < kCap; ++i) {
      CKIT_CHECK(q.try_publish(seq));
      ++seq;
    }
    const u64 base = seq - static_cast<u64>(kCap);
    for (auto* sp : {&s1, &s2}) {
      u64 expect = base;
      int bad = 0;
      const std::size_t n = sp->consume_all([&](const u64& v) {
        if (v != expect) ++bad;
        ++expect;
      });
      CKIT_CHECK_EQ(n, static_cast<std::size_t>(kCap));
      CKIT_CHECK_EQ(bad, 0);
    }
  }
}

void test_ack_batch() {
  section("ack_batch");
  {
    ob::BroadcastSPMC<u64> q(16);
    auto s = q.subscribe();
    for (u64 i = 0; i < 10; ++i) CKIT_CHECK(q.try_publish(i));
    u64 expect = 0;
    int bad = 0;
    const std::size_t n = s.consume_all(
        [&](const u64& v) {
          if (v != expect) ++bad;
          ++expect;
        },
        3);
    CKIT_CHECK_EQ(n, std::size_t{10});
    CKIT_CHECK_EQ(bad, 0);
    CKIT_CHECK_EQ(s.consume_all([](const u64&) {}), std::size_t{0});

    for (u64 i = 10; i < 15; ++i) CKIT_CHECK(q.try_publish(i));
    expect = 10;
    bad = 0;
    const std::size_t n2 = s.consume_all(
        [&](const u64& v) {
          if (v != expect) ++bad;
          ++expect;
        },
        100);  // ack_batch > available: single batch
    CKIT_CHECK_EQ(n2, std::size_t{5});
    CKIT_CHECK_EQ(bad, 0);
  }
  {
    ob::BroadcastSPMC<int> q(8);
    auto s = q.subscribe();
    for (int i = 0; i < 6; ++i) CKIT_CHECK(q.try_publish(i));
    int expect = 0, bad = 0;
    const std::size_t n = s.consume_all(
        [&](const int& v) {
          if (v != expect) ++bad;
          ++expect;
        },
        1);
    CKIT_CHECK_EQ(n, std::size_t{6});
    CKIT_CHECK_EQ(bad, 0);
  }
}

void test_subscriber_lifetime() {
  section("subscriber lifetime");
  {
    ob::BroadcastSPMC<int> q(8);
    auto s1 = q.subscribe();
    CKIT_CHECK(static_cast<bool>(s1));
    for (int i = 0; i < 3; ++i) CKIT_CHECK(q.try_publish(i));
    auto s2 = std::move(s1);
    CKIT_CHECK(!static_cast<bool>(s1));
    CKIT_CHECK(static_cast<bool>(s2));
    int cnt = 0;
    CKIT_CHECK_EQ(s2.consume_all([&](const int&) { ++cnt; }), std::size_t{3});
    CKIT_CHECK_EQ(cnt, 3);
    s1.reset();  // safe on moved-from
    s2.reset();
    CKIT_CHECK(!static_cast<bool>(s2));

    auto s3 = q.subscribe();
    auto s4 = q.subscribe();
    s4 = std::move(s3);
    CKIT_CHECK(!static_cast<bool>(s3));
    CKIT_CHECK(static_cast<bool>(s4));
    auto s5 = q.subscribe();  // old s4 slot was released by move-assignment
    CKIT_CHECK(static_cast<bool>(s5));
  }
  {
    ob::BroadcastSPMC<int, 3> q(8);
    auto s1 = q.subscribe();
    auto s2 = q.subscribe();
    auto s3 = q.subscribe();
    auto s4 = q.subscribe();
    CKIT_CHECK(static_cast<bool>(s1) && static_cast<bool>(s2) && static_cast<bool>(s3));
    CKIT_CHECK(!static_cast<bool>(s4));
    s2.reset();
    auto s5 = q.subscribe();
    CKIT_CHECK(static_cast<bool>(s5));
  }
}

void test_types() {
  section("types");
  {
    ob::BroadcastSPMC<Msg> q(8);
    auto s = q.subscribe();
    for (u64 i = 0; i < 4; ++i) CKIT_CHECK(q.try_publish(Msg{i, ~i}));
    u64 cnt = 0;
    int bad = 0;
    s.consume_all([&](const Msg& m) {
      if (m.check != ~m.v) ++bad;
      ++cnt;
    });
    CKIT_CHECK_EQ(cnt, u64{4});
    CKIT_CHECK_EQ(bad, 0);
  }
  {
    ob::BroadcastSPMC<Big64> q(4);
    auto s = q.subscribe();
    CKIT_CHECK(q.try_publish(Big64{42}));
    u64 v = 0;
    CKIT_CHECK_EQ(s.consume_all([&](const Big64& b) { v = b.v; }), std::size_t{1});
    CKIT_CHECK_EQ(v, u64{42});
  }
  {
    ob::BroadcastSPMC<std::array<char, 32>> q(4);
    auto s = q.subscribe();
    std::array<char, 32> a{};
    a[0] = 'x';
    a[31] = 'y';
    CKIT_CHECK(q.try_publish(a));
    std::array<char, 32> out{};
    CKIT_CHECK_EQ(s.consume_all([&](const std::array<char, 32>& x) { out = x; }), std::size_t{1});
    CKIT_CHECK_EQ(out[0], 'x');
    CKIT_CHECK_EQ(out[31], 'y');
  }
  {
    ob::BroadcastSPMC<Pair2> q(4);
    auto s = q.subscribe();
    CKIT_CHECK(q.try_publish(3, 4));
    Pair2 out(0, 0);
    CKIT_CHECK_EQ(s.consume_all([&](const Pair2& p) { out = p; }), std::size_t{1});
    CKIT_CHECK_EQ(out.a, 3);
    CKIT_CHECK_EQ(out.b, 4);
  }
}

// ---------------------------------------------------------------------------
// Element lifecycle: destruction happens in the producer's wrap refresh (up to
// the min cursor) and in ~BroadcastSPMC for whatever is still live.
// ---------------------------------------------------------------------------
void test_lifecycle() {
  section("lifecycle");
  {
    // wrap: refresh observes min == 8, destroys 0..7, then constructs 8
    reset_tracked();
    {
      ob::BroadcastSPMC<Tracked> q(8);
      auto s = q.subscribe();
      for (int i = 0; i < 8; ++i) CKIT_CHECK(q.try_publish(i));
      CKIT_CHECK_EQ(Tracked::live.load(), 8);
      int cnt = 0;
      const std::size_t n = s.consume_all([&](const Tracked& t) {
        CKIT_CHECK_EQ(t.v, cnt);
        ++cnt;
      });
      CKIT_CHECK_EQ(n, std::size_t{8});
      CKIT_CHECK_EQ(Tracked::live.load(), 8);  // consuming does not destroy
      CKIT_CHECK_EQ(Tracked::destroyed.load(), 0);
      CKIT_CHECK(q.try_publish(8));
      CKIT_CHECK_EQ(Tracked::destroyed.load(), 8);
      CKIT_CHECK_EQ(Tracked::live.load(), 1);
    }  // ~Subscriber, then ~BroadcastSPMC destroys the remaining element 8
    CKIT_CHECK_EQ(Tracked::live.load(), 0);
    CKIT_CHECK_EQ(Tracked::destroyed.load(), 9);
  }
  {
    // destructor drains elements that were never recycled
    reset_tracked();
    {
      ob::BroadcastSPMC<Tracked> q(4);
      auto s = q.subscribe();
      for (int i = 0; i < 3; ++i) CKIT_CHECK(q.try_publish(i));
      CKIT_CHECK_EQ(Tracked::live.load(), 3);
    }
    CKIT_CHECK_EQ(Tracked::live.load(), 0);
    CKIT_CHECK_EQ(Tracked::destroyed.load(), 3);
  }
  {
    // a slow subscriber pins the elements: nothing is destroyed until it reads
    reset_tracked();
    {
      ob::BroadcastSPMC<Tracked> q(4);
      auto s1 = q.subscribe();
      auto s2 = q.subscribe();
      for (int i = 0; i < 4; ++i) CKIT_CHECK(q.try_publish(i));
      CKIT_CHECK_EQ(s1.consume_all([](const Tracked&) {}), std::size_t{4});
      CKIT_CHECK(!q.try_publish(4));  // full: s2 is still at 0
      CKIT_CHECK_EQ(Tracked::live.load(), 4);
      CKIT_CHECK_EQ(Tracked::destroyed.load(), 0);
      CKIT_CHECK_EQ(s2.consume_all([](const Tracked&) {}), std::size_t{4});
      CKIT_CHECK(q.try_publish(4));  // refresh destroys 0..3, then constructs 4
      CKIT_CHECK_EQ(Tracked::destroyed.load(), 4);
      CKIT_CHECK_EQ(Tracked::live.load(), 1);
    }
    CKIT_CHECK_EQ(Tracked::live.load(), 0);
  }
  {
    // unsubscribing with unread elements: the next publish recycles them
    reset_tracked();
    {
      ob::BroadcastSPMC<Tracked> q(4);
      auto s = q.subscribe();
      for (int i = 0; i < 4; ++i) CKIT_CHECK(q.try_publish(i));
      CKIT_CHECK_EQ(Tracked::live.load(), 4);
      s.reset();
      CKIT_CHECK(q.try_publish(4));  // no active subscriber: min = w = 4
      CKIT_CHECK_EQ(Tracked::destroyed.load(), 4);
      CKIT_CHECK_EQ(Tracked::live.load(), 1);
    }
    CKIT_CHECK_EQ(Tracked::live.load(), 0);
  }
  {
    // ack_batch path: cursor advances mid-batch, destruction follows the min cursor
    reset_tracked();
    {
      ob::BroadcastSPMC<Tracked> q(8);
      auto s = q.subscribe();
      for (int i = 0; i < 8; ++i) CKIT_CHECK(q.try_publish(i));
      int cnt = 0;
      const std::size_t n = s.consume_all(
          [&](const Tracked& t) {
            CKIT_CHECK_EQ(t.v, cnt);
            ++cnt;
          },
          3);
      CKIT_CHECK_EQ(n, std::size_t{8});
      CKIT_CHECK(q.try_publish(8));
      CKIT_CHECK_EQ(Tracked::destroyed.load(), 8);
      CKIT_CHECK_EQ(Tracked::live.load(), 1);
    }
    CKIT_CHECK_EQ(Tracked::live.load(), 0);
  }
  {
    // close: no further publish, so live elements wait for ~BroadcastSPMC
    reset_tracked();
    {
      ob::BroadcastSPMC<Tracked> q(8);
      auto s = q.subscribe();
      for (int i = 0; i < 3; ++i) CKIT_CHECK(q.try_publish(i));
      q.close();
      std::size_t cnt = 0;
      while (!s.is_closed_and_drained()) {
        cnt += s.consume_all([](const Tracked&) {});
      }
      CKIT_CHECK_EQ(cnt, std::size_t{3});
      CKIT_CHECK_EQ(Tracked::live.load(), 3);
    }
    CKIT_CHECK_EQ(Tracked::live.load(), 0);
    CKIT_CHECK_EQ(Tracked::destroyed.load(), 3);
  }
  {
    // late subscriber: both cursors must pass 0..3 before they are destroyed
    reset_tracked();
    {
      ob::BroadcastSPMC<Tracked> q(4);
      auto s1 = q.subscribe();
      for (int i = 0; i < 2; ++i) CKIT_CHECK(q.try_publish(i));
      CKIT_CHECK_EQ(s1.consume_all([](const Tracked&) {}), std::size_t{2});
      auto s2 = q.subscribe();  // starts at 2
      CKIT_CHECK(static_cast<bool>(s2));
      for (int i = 2; i < 4; ++i) CKIT_CHECK(q.try_publish(i));
      int cnt = 0;
      CKIT_CHECK_EQ(s2.consume_all([&](const Tracked& t) {
        CKIT_CHECK_EQ(t.v, 2 + cnt);
        ++cnt;
      }), std::size_t{2});
      // s1 has not read 2,3 yet, so nothing in 0..3 may be destroyed
      CKIT_CHECK_EQ(Tracked::destroyed.load(), 0);
      CKIT_CHECK_EQ(s1.consume_all([](const Tracked&) {}), std::size_t{2});
      CKIT_CHECK(q.try_publish(4));  // min is now 4; refresh destroys 0..3
      CKIT_CHECK_EQ(Tracked::destroyed.load(), 4);
      CKIT_CHECK_EQ(Tracked::live.load(), 1);
    }
    CKIT_CHECK_EQ(Tracked::live.load(), 0);
    CKIT_CHECK_EQ(Tracked::destroyed.load(), 5);
  }
  {
    // move-only / shared ownership payload: the destructor releases the slot
    std::weak_ptr<int> weak;
    {
      ob::BroadcastSPMC<std::shared_ptr<int>> q(4);
      auto s = q.subscribe();
      auto p = std::make_shared<int>(42);
      weak = p;
      CKIT_CHECK(q.try_publish(std::move(p)));
      int seen = 0;
      CKIT_CHECK_EQ(s.consume_all([&](const std::shared_ptr<int>& x) { seen = *x; }), std::size_t{1});
      CKIT_CHECK_EQ(seen, 42);
      CKIT_CHECK(!weak.expired());  // still owned by the ring
    }
    CKIT_CHECK(weak.expired());  // ~BroadcastSPMC released it
  }
}

void test_close() {
  section("close");
  {
    ob::BroadcastSPMC<u64> q(8);
    auto s = q.subscribe();
    for (u64 i = 0; i < 3; ++i) CKIT_CHECK(q.try_publish(i));
    CKIT_CHECK(!s.is_closed_and_drained());
    q.close();
    std::vector<u64> v;
    while (!s.is_closed_and_drained()) {
      s.consume_all([&](const u64& x) { v.push_back(x); });
    }
    CKIT_CHECK_EQ(v.size(), std::size_t{3});
    CKIT_CHECK_EQ(v[0], u64{0});
    CKIT_CHECK_EQ(v[2], u64{2});
    CKIT_CHECK(s.is_closed_and_drained());
  }
  {
    ob::BroadcastSPMC<u64> q(8);
    auto s = q.subscribe();
    for (u64 i = 0; i < 5; ++i) CKIT_CHECK(q.try_publish(i));
    q.close();
    std::vector<u64> v;
    for (;;) {
      const std::size_t n = s.consume_all([&](const u64& x) { v.push_back(x); });
      if (n == 0 && s.is_closed_and_drained()) break;
    }
    CKIT_CHECK_EQ(v.size(), std::size_t{5});
    CKIT_CHECK_EQ(v[0], u64{0});
    CKIT_CHECK_EQ(v[4], u64{4});
  }
  {
    ob::BroadcastSPMC<int> q(4);
    auto s = q.subscribe();
    CKIT_CHECK(!s.is_closed_and_drained());
    q.close();
    CKIT_CHECK(s.is_closed_and_drained());
  }
  {
    ob::BroadcastSPMC<int> q(4);
    CKIT_CHECK(q.try_publish(1));
    q.close();
    auto s = q.subscribe();  // subscribed after close: nothing pending, drained
    CKIT_CHECK_EQ(s.consume_all([](const int&) {}), std::size_t{0});
    CKIT_CHECK(s.is_closed_and_drained());
  }
}

// ---------------------------------------------------------------------------
// Concurrency
// ---------------------------------------------------------------------------
void test_threaded_broadcast() {
  section("threaded: broadcast");
  constexpr int kSubs = 4;
  const u64 kN = CKIT_BSPMC_N;
  using Q = ob::BroadcastSPMC<u64, 8>;
  Q q(256);

  std::vector<Q::Subscriber> subs;
  subs.reserve(kSubs);
  for (int i = 0; i < kSubs; ++i) subs.push_back(q.subscribe());
  for (int i = 0; i < kSubs; ++i) CKIT_CHECK(static_cast<bool>(subs[static_cast<std::size_t>(i)]));

  std::atomic<bool> ok{true};
  std::vector<std::thread> consumers;
  for (int i = 0; i < kSubs; ++i) {
    consumers.emplace_back([&, i] {
      u64 expect = 0;
      Q::Subscriber& s = subs[static_cast<std::size_t>(i)];
      while (!s.is_closed_and_drained()) {
        const std::size_t n = s.consume_all([&](const u64& v) {
          if (v != expect) ok.store(false, std::memory_order_relaxed);
          ++expect;
        });
        if (n == 0) std::this_thread::yield();
      }
      if (expect != kN) ok.store(false, std::memory_order_relaxed);
    });
  }

  std::thread producer([&] {
    for (u64 i = 0; i < kN; ++i) {
      while (!q.try_publish(i)) cpu_relax();
    }
    q.close();
  });

  producer.join();
  for (auto& t : consumers) t.join();
  CKIT_CHECK(ok.load());
}

void test_threaded_small_cap_ack_batch() {
  section("threaded: small cap + ack_batch");
  const u64 kN = CKIT_BSPMC_N / 4;
  using Q = ob::BroadcastSPMC<u64, 8>;
  Q q(4);

  std::vector<Q::Subscriber> subs;
  subs.reserve(2);
  subs.push_back(q.subscribe());
  subs.push_back(q.subscribe());

  auto run_consumer = [&](Q::Subscriber& s, std::size_t ack_batch) {
    u64 expect = 0;
    while (!s.is_closed_and_drained()) {
      const std::size_t n = s.consume_all(
          [&](const u64& v) {
            if (v != expect) std::printf("  consumer mismatch at %llu\n",
                                         static_cast<unsigned long long>(expect));
            ++expect;
          },
          ack_batch);
      if (n == 0) std::this_thread::yield();
    }
    return expect;
  };

  std::atomic<u64> got1{0}, got2{0};
  std::thread t1([&] { got1.store(run_consumer(subs[0], 1)); });
  std::thread t2([&] { got2.store(run_consumer(subs[1], 64)); });

  std::thread producer([&] {
    for (u64 i = 0; i < kN; ++i) {
      while (!q.try_publish(i)) cpu_relax();
    }
    q.close();
  });

  producer.join();
  t1.join();
  t2.join();
  CKIT_CHECK_EQ(got1.load(), kN);
  CKIT_CHECK_EQ(got2.load(), kN);
}

void test_threaded_dynamic() {
  section("threaded: dynamic subscribe/unsubscribe");
  const u64 kN = CKIT_BSPMC_N / 2;
  using Q = ob::BroadcastSPMC<Msg, 8>;
  Q q(4);

  std::atomic<bool> ok{true};
  std::atomic<bool> churn_stop{false};

  std::vector<Q::Subscriber> subs;
  subs.reserve(1);
  subs.push_back(q.subscribe());

  std::thread churn([&] {
    while (!churn_stop.load(std::memory_order_acquire)) {
      auto s = q.subscribe();
      if (!s) {
        std::this_thread::yield();
        continue;
      }
      for (int k = 0; k < 4; ++k) {
        s.consume_all([&](const Msg& m) {
          if (m.check != ~m.v) ok.store(false, std::memory_order_relaxed);
        });
        std::this_thread::yield();
      }
      s.reset();
    }
  });

  std::thread consumer([&] {
    u64 expect = 0;
    Q::Subscriber& s = subs[0];
    while (!s.is_closed_and_drained()) {
      const std::size_t n = s.consume_all([&](const Msg& m) {
        if (m.v != expect || m.check != ~m.v) ok.store(false, std::memory_order_relaxed);
        ++expect;
      });
      if (n == 0) std::this_thread::yield();
    }
    if (expect != kN) ok.store(false, std::memory_order_relaxed);
  });

  std::thread producer([&] {
    for (u64 i = 0; i < kN; ++i) {
      const Msg m{i, ~i};
      while (!q.try_publish(m)) cpu_relax();
    }
    q.close();
  });

  producer.join();
  consumer.join();
  churn_stop.store(true, std::memory_order_release);
  churn.join();
  CKIT_CHECK(ok.load());
}

void test_threaded_close() {
  section("threaded: close protocol");
  const u64 kN = CKIT_BSPMC_N / 2;
  using Q = ob::BroadcastSPMC<u64, 8>;
  Q q(8);

  std::vector<Q::Subscriber> subs;
  subs.reserve(2);
  subs.push_back(q.subscribe());
  subs.push_back(q.subscribe());

  std::atomic<bool> ok{true};
  std::thread a([&] {  // form A
    u64 expect = 0;
    Q::Subscriber& s = subs[0];
    while (!s.is_closed_and_drained()) {
      const std::size_t n = s.consume_all([&](const u64& v) {
        if (v != expect) ok.store(false, std::memory_order_relaxed);
        ++expect;
      });
      if (n == 0) std::this_thread::yield();
    }
    if (expect != kN) ok.store(false, std::memory_order_relaxed);
  });
  std::thread b([&] {  // form B
    u64 expect = 0;
    Q::Subscriber& s = subs[1];
    for (;;) {
      const std::size_t n = s.consume_all([&](const u64& v) {
        if (v != expect) ok.store(false, std::memory_order_relaxed);
        ++expect;
      });
      if (n == 0 && s.is_closed_and_drained()) break;
      if (n == 0) std::this_thread::yield();
    }
    if (expect != kN) ok.store(false, std::memory_order_relaxed);
  });

  std::thread producer([&] {
    for (u64 i = 0; i < kN; ++i) {
      while (!q.try_publish(i)) cpu_relax();
    }
    q.close();
  });

  producer.join();
  a.join();
  b.join();
  CKIT_CHECK(ok.load());
}

void test_threaded_late_subscriber() {
  section("threaded: late subscriber");
  const u64 kN = CKIT_BSPMC_N / 2;
  using Q = ob::BroadcastSPMC<Msg, 8>;
  Q q(8);

  std::atomic<bool> ok{true};
  std::atomic<bool> late_ready{false};
  std::atomic<u64> published{0};
  std::atomic<u64> late_first{0};
  std::atomic<u64> late_count{0};

  std::thread producer([&] {
    for (u64 i = 0; i < kN; ++i) {
      if (i == kN / 4) {
        // Pause until the late subscriber has subscribed, so the "subscribe
        // mid-stream" interleaving is deterministic.
        while (!late_ready.load(std::memory_order_acquire)) std::this_thread::yield();
      }
      const Msg m{i, ~i};
      while (!q.try_publish(m)) cpu_relax();
      published.store(i + 1, std::memory_order_release);
    }
    q.close();
  });

  std::thread late([&] {
    while (published.load(std::memory_order_acquire) < kN / 4) std::this_thread::yield();
    auto s = q.subscribe();  // mid-stream subscribe: starts at the current write_seq
    late_ready.store(true, std::memory_order_release);
    while (!s.is_closed_and_drained()) {
      const std::size_t n = s.consume_all([&](const Msg& m) {
        if (m.check != ~m.v) ok.store(false, std::memory_order_relaxed);
        const u64 prev = late_count.load(std::memory_order_relaxed);
        if (prev == 0) late_first.store(m.v, std::memory_order_relaxed);
        else if (m.v != late_first.load(std::memory_order_relaxed) + prev)
          ok.store(false, std::memory_order_relaxed);
        late_count.store(prev + 1, std::memory_order_relaxed);
      });
      if (n == 0) std::this_thread::yield();
    }
  });

  producer.join();
  late.join();
  CKIT_CHECK(ok.load());
  CKIT_CHECK(late_count.load() > 0);
  CKIT_CHECK_EQ(late_first.load() + late_count.load(), kN);
}

void test_threaded_lifecycle() {
  section("threaded: lifecycle");
  const u64 kN = CKIT_BSPMC_N / 4;
  using Q = ob::BroadcastSPMC<Tracked, 8>;
  reset_tracked();
  {
    Q q(8);
    std::vector<Q::Subscriber> subs;
    subs.reserve(2);
    subs.push_back(q.subscribe());
    subs.push_back(q.subscribe());

    std::atomic<bool> ok{true};
    std::vector<std::thread> consumers;
    for (int i = 0; i < 2; ++i) {
      consumers.emplace_back([&, i] {
        u64 expect = 0;
        Q::Subscriber& s = subs[static_cast<std::size_t>(i)];
        const std::size_t ack = (i == 0) ? 0 : 64;
        while (!s.is_closed_and_drained()) {
          const std::size_t n = s.consume_all(
              [&](const Tracked& t) {
                if (t.v != static_cast<int>(expect)) ok.store(false, std::memory_order_relaxed);
                ++expect;
              },
              ack);
          if (n == 0) std::this_thread::yield();
        }
        if (expect != kN) ok.store(false, std::memory_order_relaxed);
      });
    }

    std::thread producer([&] {
      for (u64 i = 0; i < kN; ++i) {
        while (!q.try_publish(static_cast<int>(i))) cpu_relax();
      }
      q.close();
    });

    producer.join();
    for (auto& t : consumers) t.join();
    CKIT_CHECK(ok.load());
  }
  CKIT_CHECK_EQ(Tracked::live.load(), 0);
  CKIT_CHECK_EQ(Tracked::destroyed.load(), static_cast<int>(kN));
}

}  // namespace

int main() {
  Watchdog watchdog;
  begin("broadcast_spmc");

  test_capacity();
  test_basic();
  test_broadcast();
  test_late_subscriber();
  test_backpressure();
  test_ring_wrap();
  test_ack_batch();
  test_subscriber_lifetime();
  test_types();
  test_lifecycle();
  test_close();

  test_threaded_broadcast();
  test_threaded_small_cap_ack_batch();
  test_threaded_dynamic();
  test_threaded_close();
  test_threaded_late_subscriber();
  test_threaded_lifecycle();

  return finish();
}
