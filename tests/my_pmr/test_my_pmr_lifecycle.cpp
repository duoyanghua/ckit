// Lifetime contract of my_pmr: shutdown() may only be called once all worker
// threads have joined and all user blocks have been freed.  The pools must drain
// orphan mailboxes, return the empty chunks to the upstream resource, and the
// call must be idempotent.
//
// shutdown() is a property of the whole static domain, so each phase below uses
// its own template domain (my_pmr<20> / my_pmr<19>).  The domains are otherwise
// unused, which also keeps this test isolated from the other test executables.
#include "my_pmr_test_common.hpp"

#include <cstdio>
#include <thread>
#include <utility>
#include <vector>

using mypmr_test::Rng;

namespace {

// Normal allocate/free traffic, then shutdown twice.
void test_shutdown_after_normal_use() {
  mypmr_test::header("shutdown after normal alloc/free");
  mypmr::my_pmr<20> res;
  Rng rng(1);
  std::vector<std::pair<void*, std::size_t>> v;
  for (int i = 0; i < 2000; ++i) {
    const std::size_t size = 8 + rng.below(400);
    void* p = res.allocate(size, 8);
    TCHECK(p != nullptr);
    v.emplace_back(p, size);
  }
  for (auto& e : v) res.deallocate(e.first, e.second, 8);
  res.shutdown();
  res.shutdown();  // idempotent
  std::printf("  ok\n");
}

// All blocks are freed by the main thread after the allocating owner thread has
// exited, i.e. they sit in orphan chunks' mailboxes when shutdown() runs.
void test_shutdown_after_orphan_mailbox_drain() {
  mypmr_test::header("shutdown drains orphan mailboxes");
  mypmr::my_pmr<19> res;
  std::vector<void*> blocks;
  blocks.reserve(4000);
  std::thread owner([&] {
    for (int i = 0; i < 4000; ++i) blocks.push_back(res.allocate(64, 8));
  });
  owner.join();
  for (void* p : blocks) res.deallocate(p, 64, 8);
  res.shutdown();
  std::printf("  ok\n");
}

}  // namespace

int main() {
  test_shutdown_after_normal_use();
  test_shutdown_after_orphan_mailbox_drain();
  return ckit_test::finish();
}
