// Tests for mpmc::mine_mpmc, the self-designed bounded MPMC queue:
//   - capacity semantics, non-power-of-two capacities
//   - single-threaded FIFO, wrap, long-run, random differential vs std::deque
//   - move-only / non-trivial payloads and element lifetime
//   - try_push/try_pop weak/strong API variants
//   - multi-producer/multi-consumer exactly-once + per-producer order,
//     small rings (capacity 1/2), torn-write integrity and threaded lifetime
#include <ckit/mpmc/mpmc_mine.hpp>

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "test_utils.hpp"

using namespace ckit_test;

#ifndef CKIT_MPMC_MINE_N
#define CKIT_MPMC_MINE_N 50000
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

void test_capacity() {
  section("capacity");
  const std::size_t caps[] = {1, 2, 3, 5, 8, 13};
  for (std::size_t cap : caps) {
    mpmc::mine_mpmc<u64> q(cap);
    std::size_t n = 0;
    while (q.try_push(n)) ++n;
    CKIT_CHECK_EQ(n, cap);

    CKIT_CHECK(!q.try_push(999));
    u64 v = 0;
    for (std::size_t i = 0; i < cap; ++i) {
      CKIT_CHECK(q.try_pop(v));
      CKIT_CHECK_EQ(v, static_cast<u64>(i));
    }
    CKIT_CHECK(!q.try_pop(v));

    // second lap (cycle == 1)
    for (std::size_t i = 0; i < cap; ++i) CKIT_CHECK(q.try_push(100 + i));
    CKIT_CHECK(!q.try_push(7));
    for (std::size_t i = 0; i < cap; ++i) {
      CKIT_CHECK(q.try_pop(v));
      CKIT_CHECK_EQ(v, static_cast<u64>(100 + i));
    }
    CKIT_CHECK(!q.try_pop(v));
  }
}

void test_wrap() {
  section("wrap");
  constexpr std::size_t kCap = 5;
  mpmc::mine_mpmc<u64> q(kCap);
  std::deque<u64> model;
  u64 next = 0;
  for (int round = 0; round < 600; ++round) {
    for (std::size_t i = 0; i < 3 && model.size() < kCap; ++i) {
      CKIT_CHECK(q.try_push(next));
      model.push_back(next);
      ++next;
    }
    for (std::size_t i = 0; i < 2 && !model.empty(); ++i) {
      u64 v = 0;
      CKIT_CHECK(q.try_pop(v));
      CKIT_CHECK_EQ(v, model.front());
      model.pop_front();
    }
  }
  while (!model.empty()) {
    u64 v = 0;
    CKIT_CHECK(q.try_pop(v));
    CKIT_CHECK_EQ(v, model.front());
    model.pop_front();
  }
  u64 v = 0;
  CKIT_CHECK(!q.try_pop(v));

  {
    // long run at capacity 2: pos/cycle(pos) wrap many times
    mpmc::mine_mpmc<u64> q2(2);
    constexpr u64 kRounds = 200000;
    u64 expect = 0;
    int bad = 0;
    for (u64 r = 0; r < kRounds; ++r) {
      if (!q2.try_push(expect) || !q2.try_push(expect + 1)) ++bad;
      u64 a = 0, b = 0;
      if (!q2.try_pop(a) || !q2.try_pop(b)) ++bad;
      if (a != expect || b != expect + 1) ++bad;
      expect += 2;
    }
    CKIT_CHECK_EQ(bad, 0);
  }
}

void test_random_model(std::size_t cap, int iters, u64 seed) {
  section("random model");
  mpmc::mine_mpmc<u64> q(cap);
  std::deque<u64> model;
  std::mt19937_64 rng(seed);
  u64 next = 1;

  for (int it = 0; it < iters; ++it) {
    if ((rng() & 1) != 0) {
      const u64 v = next++;
      const bool ok = q.try_push(v);
      CKIT_CHECK_EQ(ok, model.size() < cap);
      if (ok) model.push_back(v);
    } else {
      u64 v = 0;
      const bool ok = q.try_pop(v);
      CKIT_CHECK_EQ(ok, !model.empty());
      if (ok) {
        CKIT_CHECK_EQ(v, model.front());
        model.pop_front();
      }
    }
  }
  u64 v = 0;
  while (!model.empty()) {
    CKIT_CHECK(q.try_pop(v));
    CKIT_CHECK_EQ(v, model.front());
    model.pop_front();
  }
  CKIT_CHECK(!q.try_pop(v));
}

struct P24 {
  u64 a, b, c;
  bool operator==(const P24& o) const { return a == o.a && b == o.b && c == o.c; }
};
struct alignas(64) Big64 {
  u64 v;
  bool operator==(const Big64& o) const { return v == o.v; }
};

void test_types() {
  section("types");
  {
    mpmc::mine_mpmc<std::string> q(4);
    CKIT_CHECK(q.try_push(std::string("hello")));
    CKIT_CHECK(q.try_push(std::string("world")));
    std::string out;
    CKIT_CHECK(q.try_pop(out));
    CKIT_CHECK_EQ(out, std::string("hello"));
    CKIT_CHECK(q.try_pop(out));
    CKIT_CHECK_EQ(out, std::string("world"));
  }
  {
    mpmc::mine_mpmc<P24> q(4);
    for (u64 i = 0; i < 4; ++i) CKIT_CHECK(q.try_push(P24{i, i + 1, i + 2}));
    CKIT_CHECK(!q.try_push(P24{9, 9, 9}));
    P24 out{};
    for (u64 i = 0; i < 4; ++i) {
      CKIT_CHECK(q.try_pop(out));
      CKIT_CHECK(out == (P24{i, i + 1, i + 2}));
    }
  }
  {
    mpmc::mine_mpmc<Big64> q(4);
    for (u64 i = 0; i < 4; ++i) CKIT_CHECK(q.try_push(Big64{i}));
    CKIT_CHECK(!q.try_push(Big64{9}));
    Big64 out{};
    for (u64 i = 0; i < 4; ++i) {
      CKIT_CHECK(q.try_pop(out));
      CKIT_CHECK_EQ(out.v, i);
    }
  }
  {
    mpmc::mine_mpmc<std::unique_ptr<int>> q(4);
    CKIT_CHECK(q.try_push(std::make_unique<int>(1)));
    CKIT_CHECK(q.try_push(std::make_unique<int>(2)));
    std::unique_ptr<int> out;
    CKIT_CHECK(q.try_pop(out) && out && *out == 1);
    CKIT_CHECK(q.try_pop(out) && out && *out == 2);
  }
  {
    // multi-argument in-place construction
    mpmc::mine_mpmc<std::pair<int, int>> q(4);
    CKIT_CHECK(q.try_push(std::make_pair(1, 2)));
    std::pair<int, int> out{};
    CKIT_CHECK(q.try_pop(out));
    CKIT_CHECK_EQ(out.first, 1);
    CKIT_CHECK_EQ(out.second, 2);
  }
}

void test_api_variants() {
  section("api variants");
  mpmc::mine_mpmc<u64> q(3);
  CKIT_CHECK(q.try_push_weak(1));
  CKIT_CHECK(q.try_push(2));
  CKIT_CHECK(q.try_push_strong(3));
  CKIT_CHECK(!q.try_push(4));
  CKIT_CHECK(!q.try_push_weak(5));
  CKIT_CHECK(!q.try_push_strong(6));

  u64 v = 0;
  CKIT_CHECK(q.try_pop(v));
  CKIT_CHECK_EQ(v, u64{1});
  CKIT_CHECK(q.try_pop_weak(v));
  CKIT_CHECK_EQ(v, u64{2});
  CKIT_CHECK(q.try_pop_strong(v));
  CKIT_CHECK_EQ(v, u64{3});
  CKIT_CHECK(!q.try_pop(v));
  CKIT_CHECK(!q.try_pop_weak(v));
  CKIT_CHECK(!q.try_pop_strong(v));

  // single-threaded: all three variants are exact (no spurious failures)
  for (u64 round = 0; round < 3; ++round) {
    CKIT_CHECK(q.try_push_weak(10 + round));
    CKIT_CHECK(q.try_push_strong(20 + round));
    CKIT_CHECK(q.try_push(30 + round));
    u64 a = 0, b = 0, c = 0;
    CKIT_CHECK(q.try_pop_weak(a));
    CKIT_CHECK_EQ(a, 10 + round);
    CKIT_CHECK(q.try_pop_strong(b));
    CKIT_CHECK_EQ(b, 20 + round);
    CKIT_CHECK(q.try_pop(c));
    CKIT_CHECK_EQ(c, 30 + round);
  }
}

struct Tracker {
  static std::atomic<int> live;
  int v;
  Tracker() noexcept : v(-1) {}
  explicit Tracker(int x) noexcept : v(x) { live.fetch_add(1, std::memory_order_relaxed); }
  Tracker(const Tracker& o) noexcept : v(o.v) { live.fetch_add(1, std::memory_order_relaxed); }
  Tracker(Tracker&& o) noexcept : v(o.v) { live.fetch_add(1, std::memory_order_relaxed); }
  void set(int nv) noexcept {
    if (v >= 0) live.fetch_sub(1, std::memory_order_relaxed);
    v = nv;
    if (v >= 0) live.fetch_add(1, std::memory_order_relaxed);
  }
  Tracker& operator=(const Tracker& o) noexcept {
    set(o.v);
    return *this;
  }
  Tracker& operator=(Tracker&& o) noexcept {
    set(o.v);
    return *this;
  }
  ~Tracker() noexcept {
    if (v >= 0) live.fetch_sub(1, std::memory_order_relaxed);
  }
};
std::atomic<int> Tracker::live{0};

void test_lifetime() {
  section("lifetime");
  {
    mpmc::mine_mpmc<Tracker> q(16);
    for (int i = 0; i < 10; ++i) CKIT_CHECK(q.try_push(Tracker(i)));
    CKIT_CHECK_EQ(Tracker::live.load(), 10);
    for (int i = 0; i < 4; ++i) {
      Tracker out;  // fresh `out` each time: pop moves out and destroys the slot
      CKIT_CHECK(q.try_pop(out));
      CKIT_CHECK_EQ(out.v, i);
    }
    CKIT_CHECK_EQ(Tracker::live.load(), 6);
  }
  CKIT_CHECK_EQ(Tracker::live.load(), 0);

  {
    // after wrapping, the destructor only destroys the elements still queued
    mpmc::mine_mpmc<Tracker> q(4);
    for (int i = 0; i < 4; ++i) CKIT_CHECK(q.try_push(Tracker(i)));
    for (int i = 0; i < 3; ++i) {
      Tracker out;
      CKIT_CHECK(q.try_pop(out));
    }
    for (int i = 0; i < 3; ++i) CKIT_CHECK(q.try_push(Tracker(100 + i)));
    CKIT_CHECK_EQ(Tracker::live.load(), 4);
  }
  CKIT_CHECK_EQ(Tracker::live.load(), 0);
}

template <bool Strong = false, class Q>
bool run_exactly_once(Q& q, int producers, int consumers, u64 per_producer, bool check_order) {
  const u64 total = per_producer * static_cast<u64>(producers);
  std::vector<std::atomic<std::uint8_t>> seen(static_cast<std::size_t>(total));
  for (auto& s : seen) s.store(0, std::memory_order_relaxed);

  std::atomic<u64> consumed{0};
  std::atomic<bool> ok{true};
  std::atomic<bool> go{false};
  std::atomic<bool> prod_done{false};
  std::atomic<int> ready{0};
  std::vector<std::thread> threads;

  for (int p = 0; p < producers; ++p) {
    threads.emplace_back([&, p] {
      ready.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire)) cpu_relax();
      for (u64 i = 0; i < per_producer; ++i) {
        const u64 v = static_cast<u64>(p) * per_producer + i;
        while (!(Strong ? q.try_push_strong(v) : q.try_push(v))) cpu_relax();
      }
    });
  }
  for (int c = 0; c < consumers; ++c) {
    threads.emplace_back([&] {
      std::vector<std::int64_t> last(static_cast<std::size_t>(producers), -1);
      u64 spins = 0;
      ready.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire)) cpu_relax();
      u64 v = 0;
      while (consumed.load(std::memory_order_relaxed) < total) {
        if (Strong ? q.try_pop_strong(v) : q.try_pop(v)) {
          spins = 0;
          if (v >= total) {
            ok.store(false, std::memory_order_relaxed);
          } else {
            if (seen[static_cast<std::size_t>(v)].fetch_add(1, std::memory_order_relaxed) != 0) {
              ok.store(false, std::memory_order_relaxed);
            }
            const u64 pp = v / per_producer;
            const u64 ii = v % per_producer;
            if (check_order && static_cast<std::int64_t>(ii) <= last[static_cast<std::size_t>(pp)]) {
              ok.store(false, std::memory_order_relaxed);
            }
            last[static_cast<std::size_t>(pp)] = static_cast<std::int64_t>(ii);
          }
          consumed.fetch_add(1, std::memory_order_relaxed);
        } else if (prod_done.load(std::memory_order_acquire)) {
          if (++spins > 2000000) {
            ok.store(false, std::memory_order_relaxed);
            break;
          }
          cpu_relax();
        } else {
          cpu_relax();
        }
      }
    });
  }

  while (ready.load(std::memory_order_acquire) < producers + consumers) cpu_relax();
  go.store(true, std::memory_order_release);
  for (int p = 0; p < producers; ++p) threads[static_cast<std::size_t>(p)].join();
  prod_done.store(true, std::memory_order_release);
  for (int c = 0; c < consumers; ++c) {
    threads[static_cast<std::size_t>(producers + c)].join();
  }

  if (consumed.load() != total) return false;
  for (auto& s : seen) {
    if (s.load() != 1) return false;
  }
  return ok.load();
}

void test_threaded() {
  section("threaded");
  constexpr u64 kN = CKIT_MPMC_MINE_N;
  {
    mpmc::mine_mpmc<u64> q(1024);
    CKIT_CHECK(run_exactly_once(q, 4, 4, kN, true));
  }
  {
    mpmc::mine_mpmc<u64> q(2);
    CKIT_CHECK(run_exactly_once(q, 3, 3, kN / 10, true));
  }
  {
    mpmc::mine_mpmc<u64> q(1);
    CKIT_CHECK(run_exactly_once(q, 2, 2, kN / 20, true));
  }
  {
    mpmc::mine_mpmc<u64> q(3);
    CKIT_CHECK(run_exactly_once(q, 1, 4, kN / 5, true));
  }
  {
    mpmc::mine_mpmc<u64> q(7);
    CKIT_CHECK(run_exactly_once(q, 4, 1, kN / 5, true));
  }
  {
    // strong path: failure branch reads the peer cursor for a true full/empty verdict
    mpmc::mine_mpmc<u64> q(4);
    CKIT_CHECK((run_exactly_once<true>(q, 2, 2, kN / 10, true)));
  }
}

struct Item {
  u64 v;
  u64 check;
};

void test_threaded_torn() {
  section("threaded: torn write");
  mpmc::mine_mpmc<Item> q(8);
  constexpr int P = 4, C = 4;
  const u64 per = CKIT_MPMC_MINE_N / 10;
  const u64 total = per * P;

  std::atomic<u64> consumed{0};
  std::atomic<bool> ok{true};
  std::atomic<bool> go{false};
  std::atomic<bool> prod_done{false};
  std::atomic<int> ready{0};
  std::vector<std::thread> threads;

  for (int p = 0; p < P; ++p) {
    threads.emplace_back([&, p] {
      ready.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire)) cpu_relax();
      for (u64 i = 0; i < per; ++i) {
        const u64 v = static_cast<u64>(p) * per + i;
        const Item it{v, ~v};
        while (!q.try_push(it)) cpu_relax();
      }
    });
  }
  for (int c = 0; c < C; ++c) {
    threads.emplace_back([&] {
      u64 spins = 0;
      ready.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire)) cpu_relax();
      Item it{0, 0};
      while (consumed.load(std::memory_order_relaxed) < total) {
        if (q.try_pop(it)) {
          spins = 0;
          if (it.v >= total || it.check != ~it.v) ok.store(false, std::memory_order_relaxed);
          consumed.fetch_add(1, std::memory_order_relaxed);
        } else if (prod_done.load(std::memory_order_acquire)) {
          if (++spins > 2000000) {
            ok.store(false, std::memory_order_relaxed);
            break;
          }
          cpu_relax();
        } else {
          cpu_relax();
        }
      }
    });
  }

  while (ready.load(std::memory_order_acquire) < P + C) cpu_relax();
  go.store(true, std::memory_order_release);
  for (int p = 0; p < P; ++p) threads[static_cast<std::size_t>(p)].join();
  prod_done.store(true, std::memory_order_release);
  for (int c = 0; c < C; ++c) threads[static_cast<std::size_t>(P + c)].join();

  CKIT_CHECK_EQ(consumed.load(), total);
  CKIT_CHECK(ok.load());
}

void test_threaded_lifetime() {
  section("threaded: lifetime");
  constexpr int P = 2, C = 2;
  const u64 per = CKIT_MPMC_MINE_N / 10;
  const u64 total = per * P;

  {
    mpmc::mine_mpmc<Tracker> q(64);
    std::atomic<u64> consumed{0};
    std::atomic<bool> go{false};
    std::atomic<bool> prod_done{false};
    std::atomic<int> ready{0};
    std::vector<std::thread> threads;

    for (int p = 0; p < P; ++p) {
      threads.emplace_back([&] {
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) cpu_relax();
        for (u64 i = 0; i < per; ++i) {
          while (!q.try_push(Tracker(1))) cpu_relax();
        }
      });
    }
    for (int c = 0; c < C; ++c) {
      threads.emplace_back([&] {
        Tracker out;
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) cpu_relax();
        while (consumed.load(std::memory_order_relaxed) < total) {
          if (q.try_pop(out)) {
            consumed.fetch_add(1, std::memory_order_relaxed);
          } else if (prod_done.load(std::memory_order_acquire)) {
            if (consumed.load(std::memory_order_relaxed) >= total) break;
            cpu_relax();
          } else {
            cpu_relax();
          }
        }
      });
    }

    while (ready.load(std::memory_order_acquire) < P + C) cpu_relax();
    go.store(true, std::memory_order_release);
    for (int p = 0; p < P; ++p) threads[static_cast<std::size_t>(p)].join();
    prod_done.store(true, std::memory_order_release);
    for (int c = 0; c < C; ++c) threads[static_cast<std::size_t>(P + c)].join();

    CKIT_CHECK_EQ(consumed.load(), total);
    CKIT_CHECK_EQ(Tracker::live.load(), 0);
  }
  CKIT_CHECK_EQ(Tracker::live.load(), 0);
}

}  // namespace

int main() {
  Watchdog watchdog;
  begin("mpmc_mine");

  test_capacity();
  test_wrap();
  test_random_model(3, 30000, 0x5eed11);
  test_random_model(7, 30000, 0x5eed12);
  test_random_model(13, 30000, 0x5eed13);
  test_random_model(1, 10000, 0x5eed14);
  test_types();
  test_api_variants();
  test_lifetime();
  test_threaded();
  test_threaded_torn();
  test_threaded_lifetime();

  return finish();
}
