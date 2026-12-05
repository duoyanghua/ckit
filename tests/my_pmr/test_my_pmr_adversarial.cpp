// Adversarial cases: owner exits while remote frees are in flight; zero-size;
// large alignment; freeing into an orphaned (owner-gone) chunk.
#include "my_pmr_test_common.hpp"

#include <memory>
#include <unordered_set>
#include <vector>

using Resource = mypmr::my_pmr<22>;
using mypmr_test::Rng;

namespace {

struct Rec {
  void* p;
  std::size_t size;
  std::uint64_t tag;
};

// The owner thread allocates, then exits while remote threads are still
// freeing its blocks.  abandon() meanwhile moves live chunks to the orphan
// arena; those chunks must stay alive and their mailboxes must stay usable.
void test_owner_exit_while_remote_free() {
  mypmr_test::header("owner exits during remote free");
  Resource res;
  Rng rng(0xDEADBEEF);
  for (int round = 0; round < 12; ++round) {
    auto batch = std::make_shared<std::vector<Rec>>();
    std::atomic<bool> ready{false};
    std::thread owner([&] {
      for (int i = 0; i < 4000; ++i) {
        const std::size_t size = 8 + rng.below(249);
        void* p = res.allocate(size, 8);
        const std::uint64_t tag = rng.next();
        mypmr_test::fill_pattern(p, size, tag);
        batch->push_back({p, size, tag});
      }
      ready.store(true, std::memory_order_release);
      // leave: thread_data_impl destructor calls TCB::abandon() while the
      // freers below may already be pushing into the chunks' mailboxes.
    });

    std::vector<std::thread> freers;
    for (int t = 0; t < 4; ++t) {
      freers.emplace_back([&, t] {
        while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();
        for (std::size_t i = static_cast<std::size_t>(t); i < batch->size(); i += 4) {
          const Rec& r = (*batch)[i];
          TCHECK(mypmr_test::verify_pattern(r.p, r.size, r.tag));
          res.deallocate(r.p, r.size, 8);
        }
      });
    }
    owner.join();
    for (auto& f : freers) f.join();

    // Force adoption of any orphaned chunks and check for aliasing.
    std::unordered_set<std::uintptr_t> live;
    std::vector<Rec> again;
    for (int i = 0; i < 4000; ++i) {
      const std::size_t size = 8 + static_cast<std::size_t>(i % 249);
      void* p = res.allocate(size, 8);
      TCHECK(p != nullptr);
      TCHECK(live.insert(reinterpret_cast<std::uintptr_t>(p)).second);
      mypmr_test::fill_pattern(p, size, static_cast<std::uint64_t>(i));
      again.push_back({p, size, static_cast<std::uint64_t>(i)});
    }
    for (auto& r : again) {
      TCHECK(mypmr_test::verify_pattern(r.p, r.size, r.tag));
      res.deallocate(r.p, r.size, 8);
    }
    std::printf("  round %d done (live blocks=%zu)\n", round, live.size());
  }
  std::printf("  ok\n");
}

// Free the blocks after all owner threads are gone (pure orphan mailboxes).
void test_free_into_orphan_chunks() {
  mypmr_test::header("free into orphan chunks (all owners gone)");
  Resource res;
  constexpr int kOwners = 4;
  constexpr int kPerOwner = 3000;
  std::vector<std::vector<Rec>> per_owner(kOwners);
  std::vector<std::thread> owners;
  for (int t = 0; t < kOwners; ++t) {
    owners.emplace_back([&, t] {
      Rng rng(42 + static_cast<std::uint64_t>(t));
      auto& mine = per_owner[static_cast<std::size_t>(t)];
      mine.reserve(kPerOwner);
      for (int i = 0; i < kPerOwner; ++i) {
        const std::size_t size = 8 + rng.below(120);
        void* p = res.allocate(size, 8);
        const std::uint64_t tag = rng.next();
        mypmr_test::fill_pattern(p, size, tag);
        mine.push_back({p, size, tag});
      }
    });
  }
  for (auto& o : owners) o.join();
  // All four TCBs are abandoned now; the blocks live in orphan chunks.
  std::vector<std::thread> freers;
  for (int t = 0; t < 6; ++t) {
    freers.emplace_back([&, t] {
      for (int owner = 0; owner < kOwners; ++owner) {
        auto& mine = per_owner[static_cast<std::size_t>(owner)];
        for (std::size_t i = static_cast<std::size_t>(t); i < mine.size(); i += 6) {
          TCHECK(mypmr_test::verify_pattern(mine[i].p, mine[i].size, mine[i].tag));
          res.deallocate(mine[i].p, mine[i].size, 8);
        }
      }
    });
  }
  for (auto& f : freers) f.join();

  // Reuse: adopt the orphan chunks (with mailboxes full of freed blocks).
  std::vector<Rec> v;
  for (int i = 0; i < 8000; ++i) {
    const std::size_t size = 8 + static_cast<std::size_t>(i % 120);
    void* p = res.allocate(size, 8);
    TCHECK(p != nullptr);
    mypmr_test::fill_pattern(p, size, static_cast<std::uint64_t>(i));
    v.push_back({p, size, static_cast<std::uint64_t>(i)});
  }
  for (auto& r : v) {
    TCHECK(mypmr_test::verify_pattern(r.p, r.size, r.tag));
    res.deallocate(r.p, r.size, 8);
  }
  std::printf("  ok\n");
}

void test_zero_size_and_alignment() {
  mypmr_test::header("zero-size and large alignment");
  Resource res;
  for (std::size_t align : {std::size_t{1}, std::size_t{2}, std::size_t{4}, std::size_t{8},
                            std::size_t{64}, std::size_t{4096}, std::size_t{8192},
                            std::size_t{65536}, std::size_t{1} << 20}) {
    void* p = res.allocate(0, align);
    TCHECK(p != nullptr);
    TCHECK(reinterpret_cast<std::uintptr_t>(p) % align == 0);
    res.deallocate(p, 0, align);
  }
  for (std::size_t align : {std::size_t{8192}, std::size_t{65536}, std::size_t{1} << 20}) {
    const std::size_t size = 100;
    void* p = res.allocate(size, align);
    TCHECK(p != nullptr);
    TCHECK(reinterpret_cast<std::uintptr_t>(p) % align == 0);
    mypmr_test::fill_pattern(p, size, 7);
    TCHECK(mypmr_test::verify_pattern(p, size, 7));
    res.deallocate(p, size, align);
  }
  std::printf("  ok\n");
}

void test_same_block_remote_pingpong() {
  mypmr_test::header("one block freed remotely by many threads (rounds)");
  Resource res;
  constexpr int kBlocks = 256;
  std::vector<std::pair<void*, std::size_t>> v;
  for (int i = 0; i < kBlocks; ++i) v.push_back({res.allocate(64, 8), 64});
  for (int round = 0; round < 200; ++round) {
    std::atomic<int> next{0};
    mypmr_test::run_threads(4, [&](int) {
      for (;;) {
        const int i = next.fetch_add(1, std::memory_order_relaxed);
        if (i >= kBlocks) break;
        void* p = v[static_cast<std::size_t>(i)].first;
        mypmr_test::fill_pattern(p, 64, static_cast<std::uint64_t>(i));
        res.deallocate(p, 64, 8);
      }
    });
    for (int i = 0; i < kBlocks; ++i) v[static_cast<std::size_t>(i)].first = res.allocate(64, 8);
  }
  for (auto& e : v) res.deallocate(e.first, e.second, 8);
  std::printf("  ok\n");
}

}  // namespace

int main() {
  test_zero_size_and_alignment();
  test_same_block_remote_pingpong();
  test_free_into_orphan_chunks();
  test_owner_exit_while_remote_free();
  return ckit_test::finish();
}
