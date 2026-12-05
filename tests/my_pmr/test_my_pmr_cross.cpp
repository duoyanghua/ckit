// Cross-thread free, owner drain, thread churn, TCB-less freer.
#include "my_pmr_test_common.hpp"

#include <algorithm>
#include <unordered_set>
#include <vector>

using Resource = mypmr::my_pmr<22>;
using mypmr_test::Rng;

namespace {

inline std::uintptr_t chunk_of(const void* p) {
  return reinterpret_cast<std::uintptr_t>(p) & ~((std::uintptr_t{64} << 10) - 1);
}

// Owner allocates N blocks, remote threads free them, then the owner allocates
// N blocks again.  Checks: no duplicate live pointer, no canary damage, and
// reports how many distinct chunks were touched (reuse indicator).
void test_remote_free_and_owner_reuse() {
  mypmr_test::header("remote free + owner drain reuse");
  Resource res;
  constexpr int kOwners = 1;
  constexpr int kN = 6000;
  constexpr std::size_t kBytes = 64;
  (void)kOwners;

  std::vector<void*> blocks;
  std::vector<std::uint64_t> tags;
  blocks.reserve(kN);
  tags.reserve(kN);
  Rng rng(7);
  for (int i = 0; i < kN; ++i) {
    void* p = res.allocate(kBytes, 8);
    TCHECK(p != nullptr);
    const auto tag = rng.next();
    mypmr_test::fill_pattern(p, kBytes, tag);
    blocks.push_back(p);
    tags.push_back(tag);
  }
  std::unordered_set<std::uintptr_t> chunks_before;
  for (void* p : blocks) chunks_before.insert(chunk_of(p));

  constexpr int kFreers = 6;
  std::vector<std::vector<std::size_t>> slices(static_cast<std::size_t>(kFreers));
  for (int i = 0; i < kN; ++i) slices[static_cast<std::size_t>(i % kFreers)].push_back(static_cast<std::size_t>(i));

  mypmr_test::run_threads(kFreers, [&](int t) {
    for (std::size_t i : slices[static_cast<std::size_t>(t)]) {
      TCHECK(mypmr_test::verify_pattern(blocks[i], kBytes, tags[i]));
      res.deallocate(blocks[i], kBytes, 8);
    }
  });

  // Owner allocates again: drains happen through the heartbeat scan.
  std::unordered_set<std::uintptr_t> live;
  std::vector<void*> again;
  again.reserve(kN);
  for (int i = 0; i < kN; ++i) {
    void* p = res.allocate(kBytes, 8);
    TCHECK(p != nullptr);
    TCHECK(live.insert(reinterpret_cast<std::uintptr_t>(p)).second);  // no double alloc
    mypmr_test::fill_pattern(p, kBytes, static_cast<std::uint64_t>(i));
    again.push_back(p);
  }
  std::unordered_set<std::uintptr_t> chunks_after;
  for (void* p : again) chunks_after.insert(chunk_of(p));
  std::printf("  chunks before=%zu after=%zu (lower/equal is good)\n", chunks_before.size(),
              chunks_after.size());
  TCHECK(chunks_after.size() <= chunks_before.size() + 1);

  for (void* p : again) res.deallocate(p, kBytes, 8);
  std::printf("  ok\n");
}

// A thread that never allocates frees blocks: exercises the no-TCB path.
void test_tcbless_freer() {
  mypmr_test::header("free from thread without TCB");
  Resource res;
  constexpr int kN = 3000;
  std::vector<void*> blocks;
  std::vector<std::uint64_t> tags;
  for (int i = 0; i < kN; ++i) {
    void* p = res.allocate(48, 8);
    const auto tag = static_cast<std::uint64_t>(i) * 3 + 1;
    mypmr_test::fill_pattern(p, 48, tag);
    blocks.push_back(p);
    tags.push_back(tag);
  }
  std::thread freer([&] {
    for (int i = 0; i < kN; ++i) {
      TCHECK(mypmr_test::verify_pattern(blocks[static_cast<std::size_t>(i)], 48, tags[static_cast<std::size_t>(i)]));
      res.deallocate(blocks[static_cast<std::size_t>(i)], 48, 8);
    }
  });
  freer.join();
  // Owner still alive; make it drain by doing some traffic.
  std::vector<void*> again;
  for (int i = 0; i < kN; ++i) {
    void* p = res.allocate(48, 8);
    TCHECK(p != nullptr);
    again.push_back(p);
  }
  for (void* p : again) res.deallocate(p, 48, 8);
  std::printf("  ok\n");
}

// Many threads allocate a private batch, free half, then exit.  Their TCBs are
// abandoned into the orphan arena and adopted by the next wave.
void test_thread_churn() {
  mypmr_test::header("thread churn / orphan adoption");
  Resource res;
  constexpr int kWaves = 6;
  constexpr int kThreads = 8;
  constexpr int kPerThread = 700;
  std::atomic<long long> total{0};

  for (int wave = 0; wave < kWaves; ++wave) {
    mypmr_test::run_threads(kThreads, [&](int t) {
      Rng rng(static_cast<std::uint64_t>(wave) * 1000 + t);
      std::vector<std::pair<void*, std::pair<std::size_t, std::uint64_t>>> mine;
      mine.reserve(kPerThread);
      for (int i = 0; i < kPerThread; ++i) {
        const std::size_t size = 8 + rng.below(120);
        void* p = res.allocate(size, 8);
        TCHECK(p != nullptr);
        const auto tag = rng.next();
        mypmr_test::fill_pattern(p, size, tag);
        mine.push_back({p, {size, tag}});
      }
      // Free half (the rest is abandoned with the chunk on thread exit).
      for (int i = 0; i < kPerThread; i += 2) {
        auto& e = mine[static_cast<std::size_t>(i)];
        TCHECK(mypmr_test::verify_pattern(e.first, e.second.first, e.second.second));
        res.deallocate(e.first, e.second.first, 8);
      }
      total += kPerThread / 2;
    });
    // A surviving thread allocates, forcing orphan adoption and drains.
    std::vector<std::pair<void*, std::size_t>> keep;
    for (int i = 0; i < 500; ++i) {
      const std::size_t size = 8 + static_cast<std::size_t>(i % 100);
      keep.push_back({res.allocate(size, 8), size});
    }
    for (auto& e : keep) res.deallocate(e.first, e.second, 8);
    std::printf("  wave %d done (allocated=%lld)\n", wave, total.load());
  }
  // Final burst: must not crash or alias.
  std::unordered_set<std::uintptr_t> live;
  std::vector<std::pair<void*, std::size_t>> v;
  for (int i = 0; i < 4000; ++i) {
    const std::size_t size = 8 + static_cast<std::size_t>(i % 200);
    void* p = res.allocate(size, 8);
    TCHECK(p != nullptr);
    TCHECK(live.insert(reinterpret_cast<std::uintptr_t>(p)).second);
    mypmr_test::fill_pattern(p, size, static_cast<std::uint64_t>(i));
    v.push_back({p, size});
  }
  for (std::size_t i = 0; i < v.size(); ++i) {
    TCHECK(mypmr_test::verify_pattern(v[i].first, v[i].second, static_cast<std::uint64_t>(i)));
    res.deallocate(v[i].first, v[i].second, 8);
  }
  std::printf("  ok\n");
}

void test_concurrent_domains() {
  mypmr_test::header("two template domains concurrently");
  mypmr::my_pmr<22> a;
  mypmr::my_pmr<16> b;
  mypmr_test::run_threads(8, [&](int t) {
    Rng rng(static_cast<std::uint64_t>(t) + 99);
    struct item {
      void* p;
      std::size_t size;
      std::uint64_t tag;
      bool domain22;
    };
    std::vector<item> mine;
    for (int i = 0; i < 1000; ++i) {
      const std::size_t size = 8 + rng.below(300);
      const auto tag = rng.next();
      const bool use22 = (rng.next() & 1) != 0;
      void* p = use22 ? a.allocate(size, 8) : b.allocate(size, 8);
      mypmr_test::fill_pattern(p, size, tag);
      mine.push_back({p, size, tag, use22});
    }
    for (auto& e : mine) {
      TCHECK(mypmr_test::verify_pattern(e.p, e.size, e.tag));
      if (e.domain22) a.deallocate(e.p, e.size, 8);
      else b.deallocate(e.p, e.size, 8);
    }
  });
  std::printf("  ok\n");
}

}  // namespace

int main() {
  test_remote_free_and_owner_reuse();
  test_tcbless_freer();
  test_thread_churn();
  test_concurrent_domains();
  return ckit_test::finish();
}
