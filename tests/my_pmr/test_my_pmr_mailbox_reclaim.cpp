// Regression tests for the v5 mailbox reclamation fix.
//
// A drain truncates at 128 nodes.  If the mailbox holds exactly 129 nodes, the
// first drain leaves one node behind in the state
//
//     head_ == tail_ == <remaining node>,  tail_ != &stub_
//
// The old `empty()` predicate (`head_ == tail_`) reported that state as empty,
// so the remaining free was never drained and the chunk stayed marked non-empty.
// `wfcq_mailbox::empty()` now requires `tail_ == &stub_ && head_ == &stub_`.
#include "my_pmr_test_common.hpp"

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

namespace {

using mypmr::block;
using mypmr::wfcq_mailbox;

constexpr std::size_t kChunkSize = std::size_t{64} << 10;

std::size_t drain_and_count(wfcq_mailbox& mb) {
  block* p = mb.drain();
  std::size_t n = 0;
  while (p != nullptr) {
    block* next = p->next.load(std::memory_order_relaxed);
    delete p;
    p = next;
    ++n;
  }
  return n;
}

// Direct mailbox semantics for the boundary around drain_threshold (128).
void test_mailbox_boundaries() {
  mypmr_test::header("wfcq_mailbox empty() / drain() around 128");
  for (std::size_t n : {std::size_t{0}, std::size_t{1}, std::size_t{127}, std::size_t{128},
                        std::size_t{129}, std::size_t{130}}) {
    wfcq_mailbox mb;
    TCHECK(mb.empty());
    for (std::size_t i = 0; i < n; ++i) mb.push_one(new block());
    if (n > 0) TCHECK(!mb.empty());

    const std::size_t first = drain_and_count(mb);
    TCHECK(first == std::min<std::size_t>(n, 128));

    if (n <= 128) {
      TCHECK(mb.empty());
      TCHECK(drain_and_count(mb) == 0);
    } else {
      // 129 nodes: after the first drain head == tail == the last node.
      // That state must NOT be reported as empty.
      TCHECK(!mb.empty());
      if (n == 129) {
        TCHECK(mb.head().load(std::memory_order_relaxed) == mb.tail());
        TCHECK(mb.tail() != mb.stub());
      }
      TCHECK(drain_and_count(mb) == n - 128);
      TCHECK(mb.empty());
      TCHECK(drain_and_count(mb) == 0);
    }
  }
}

// Counting upstream memory resource: only 64 KiB / 64 KiB-aligned allocations
// are reported (the chunk allocation path).  TCB and other upstream traffic is
// ignored.
class counting_resource final : public mypmr::memory_resource {
 public:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    void* p = ::operator new(bytes, std::align_val_t(alignment));
    if (bytes == kChunkSize && alignment == kChunkSize) {
      std::lock_guard<std::mutex> lock(mu_);
      ++chunk_allocs_;
    }
    return p;
  }
  void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) noexcept override {
    if (bytes == kChunkSize && alignment == kChunkSize) {
      std::lock_guard<std::mutex> lock(mu_);
      ++chunk_frees_;
    }
    ::operator delete(p, std::align_val_t(alignment));
  }
  bool do_is_equal(const mypmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
  std::size_t chunk_allocs() const {
    std::lock_guard<std::mutex> lock(mu_);
    return chunk_allocs_;
  }
  std::size_t chunk_frees() const {
    std::lock_guard<std::mutex> lock(mu_);
    return chunk_frees_;
  }

 private:
  mutable std::mutex mu_;
  std::size_t chunk_allocs_{0};
  std::size_t chunk_frees_{0};
};

// The header's inline static thread_local / TCB_list are dynamically
// initialised before main(); install the counting upstream resource with a
// high-priority constructor so the domain picks it up (same pattern as the
// upstream v5 verification harness).
static counting_resource* g_counting = nullptr;
__attribute__((constructor(101))) static void install_counting_resource() {
  static counting_resource resource;
  g_counting = &resource;
  mypmr::set_default_resource(g_counting);
}

// End-to-end public-API version of the 129-block scenario:
//   owner allocates 129 x 64 B, exits  ->  chunk (with 129 live blocks) is moved
//   to the orphan arena; main (no TCB yet) frees all 129 into the chunk mailbox;
//   the first allocation drains 128 nodes and leaves the 129th pending.
// Periodic scans must drain the remaining node so the chunk can become empty
// again and be reused by another size class.  This exercises the 129-block
// path end to end and asserts that the whole scenario uses one upstream chunk.
// (The direct mailbox block above is the assertion that separates the old
// head==tail predicate from the v5 tail==stub && head==stub predicate.)
void test_129_blocks_reuse_single_chunk() {
  mypmr_test::header("129 cross-thread frees reuse one chunk");
  TCHECK(g_counting != nullptr);

  {
    mypmr::my_pmr<18> res;
    constexpr std::size_t kN = 129;
    constexpr std::size_t kBytes = 64;
    constexpr std::size_t kAlign = 16;

    std::vector<void*> first(kN, nullptr);
    std::thread owner([&] {
      for (std::size_t i = 0; i < kN; ++i) first[i] = res.allocate(kBytes, kAlign);
    });
    owner.join();
    for (void* p : first) TCHECK(p != nullptr);

    // main has no TCB for this domain: every free goes into the chunk mailbox.
    for (void* p : first) res.deallocate(p, kBytes, kAlign);
    TCHECK(g_counting->chunk_allocs() == 1);

    // Trigger periodic scans (every 16 ops) without keeping live blocks around.
    // In v5 the pending 129th node is drained, the chunk becomes empty and is
    // moved to the free-chunk cache; in the old version the phantom bit keeps
    // the chunk pinned in the 64 B pool.
    for (int i = 0; i < 32; ++i) {
      void* p = res.allocate(kBytes, kAlign);
      TCHECK(p != nullptr);
      res.deallocate(p, kBytes, kAlign);
    }

    // A different size class must be able to reuse the cached chunk; under the
    // old predicate this allocation asks upstream for a second 64 KiB chunk.
    void* big = res.allocate(4096, 64);
    TCHECK(big != nullptr);
    TCHECK(g_counting->chunk_allocs() == 1);
    res.deallocate(big, 4096, 64);

    res.shutdown();
    TCHECK(g_counting->chunk_frees() == g_counting->chunk_allocs());
  }
}

}  // namespace

int main() {
  test_mailbox_boundaries();
  test_129_blocks_reuse_single_chunk();
  return ckit_test::finish();
}
