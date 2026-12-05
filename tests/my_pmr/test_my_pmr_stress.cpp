// Randomized multi-threaded stress: mixed size classes, cross-thread frees,
// concurrent thread churn, occasional big blocks, long-running owner drain.
#include "my_pmr_test_common.hpp"

#include <deque>
#include <mutex>
#include <unordered_set>
#include <vector>

using Resource = mypmr::my_pmr<22>;
using mypmr_test::Rng;

namespace {

struct Item {
  void* p;
  std::uint32_t size;
  std::uint64_t tag;
};

struct SharedQueue {
  std::mutex mu;
  std::deque<Item> q;

  void push(const Item& it) {
    std::lock_guard<std::mutex> g(mu);
    q.push_back(it);
  }
  bool pop(Item& out) {
    std::lock_guard<std::mutex> g(mu);
    if (q.empty()) return false;
    out = q.front();
    q.pop_front();
    return true;
  }
  std::size_t drain_some(std::vector<Item>& out, std::size_t max) {
    std::lock_guard<std::mutex> g(mu);
    std::size_t n = 0;
    while (n < max && !q.empty()) {
      out.push_back(q.front());
      q.pop_front();
      ++n;
    }
    return n;
  }
  std::size_t size() {
    std::lock_guard<std::mutex> g(mu);
    return q.size();
  }
};

std::uint32_t random_size(Rng& rng, bool big_ok) {
  const std::uint64_t r = rng.next();
  if (big_ok && (r % 97) == 0) return static_cast<std::uint32_t>(5000 + (r >> 8) % 60000);
  return static_cast<std::uint32_t>(1 + (r >> 8) % 4096);
}

void worker(Resource& res, SharedQueue& queue, int id, int iters) {
  Rng rng(0xC0FFEEULL + static_cast<std::uint64_t>(id));
  std::vector<Item> mine;
  mine.reserve(64);
  for (int it = 0; it < iters; ++it) {
    // Allocate a small burst.
    const int burst = 1 + static_cast<int>(rng.below(8));
    for (int i = 0; i < burst; ++i) {
      const std::uint32_t size = random_size(rng, true);
      void* p = res.allocate(size, 8);
      TCHECK(p != nullptr);
      TCHECK(mypmr_test::inside_chunk<Resource>(p, size) || size > 4096);
      const std::uint64_t tag = rng.next();
      mypmr_test::fill_pattern(p, std::min<std::size_t>(size, 64), tag);
      mine.push_back({p, size, tag});
    }
    // Free a few locally, hand a few to other threads.
    for (int i = 0; i < burst; ++i) {
      if (mine.empty()) break;
      const std::size_t idx = rng.below(mine.size());
      Item it = mine[idx];
      mine[idx] = mine.back();
      mine.pop_back();
      TCHECK(mypmr_test::verify_pattern(it.p, std::min<std::size_t>(it.size, 64), it.tag));
      if ((rng.next() & 1) != 0) {
        queue.push(it);
      } else {
        res.deallocate(it.p, it.size, 8);
      }
    }
    // Take work from other threads and free it.
    std::vector<Item> taken;
    const std::size_t n = queue.drain_some(taken, 1 + rng.below(4));
    for (std::size_t i = 0; i < n; ++i) {
      TCHECK(mypmr_test::verify_pattern(taken[i].p, std::min<std::size_t>(taken[i].size, 64), taken[i].tag));
      res.deallocate(taken[i].p, taken[i].size, 8);
    }
    if (mine.size() > 96) {
      for (auto& it : mine) res.deallocate(it.p, it.size, 8);
      mine.clear();
    }
  }
  for (auto& it : mine) {
    TCHECK(mypmr_test::verify_pattern(it.p, std::min<std::size_t>(it.size, 64), it.tag));
    res.deallocate(it.p, it.size, 8);
  }
}

// Short-lived threads: their TCBs are abandoned mid-run and re-adopted.
void churn(Resource& res, int rounds) {
  for (int r = 0; r < rounds; ++r) {
    std::thread t([&res, r] {
      Rng rng(0xABCDEFULL + static_cast<std::uint64_t>(r));
      std::vector<Item> v;
      for (int i = 0; i < 400; ++i) {
        const std::uint32_t size = random_size(rng, false);
        void* p = res.allocate(size, 8);
        const std::uint64_t tag = rng.next();
        mypmr_test::fill_pattern(p, std::min<std::size_t>(size, 64), tag);
        v.push_back({p, size, tag});
      }
      for (std::size_t i = 0; i < v.size(); i += 2) {
        res.deallocate(v[i].p, v[i].size, 8);
      }
      // The remaining half is intentionally abandoned with the TCB.
    });
    t.join();
  }
}

void run_stress(const char* name, unsigned seed, int workers, int iters, int churn_rounds) {
  mypmr_test::header(name);
  Resource res;
  SharedQueue queue;
  std::atomic<bool> stop{false};

  std::thread churner([&] {
    int r = 0;
    while (!stop.load(std::memory_order_relaxed) && r < churn_rounds) {
      churn(res, 1);
      ++r;
    }
  });

  mypmr_test::run_threads(workers, [&](int id) { worker(res, queue, id + static_cast<int>(seed), iters); });

  stop.store(true, std::memory_order_relaxed);
  churner.join();

  // Drain everything left in the shared queue.
  std::vector<Item> left;
  queue.drain_some(left, static_cast<std::size_t>(-1));
  for (auto& it : left) {
    TCHECK(mypmr_test::verify_pattern(it.p, std::min<std::size_t>(it.size, 64), it.tag));
    res.deallocate(it.p, it.size, 8);
  }
  std::printf("  done, leftover=%zu\n", queue.size());
}

void test_same_thread_reuse() {
  mypmr_test::header("single-thread mixed workload");
  Resource res;
  Rng rng(1);
  std::vector<Item> v;
  for (int round = 0; round < 2000; ++round) {
    const std::uint32_t size = random_size(rng, true);
    void* p = res.allocate(size, 8);
    TCHECK(p != nullptr);
    const std::uint64_t tag = rng.next();
    mypmr_test::fill_pattern(p, std::min<std::size_t>(size, 64), tag);
    v.push_back({p, size, tag});
    if (v.size() > 200) {
      for (std::size_t i = 0; i < 100; ++i) {
        std::size_t idx = rng.below(v.size());
        Item it = v[idx];
        v[idx] = v.back();
        v.pop_back();
        TCHECK(mypmr_test::verify_pattern(it.p, std::min<std::size_t>(it.size, 64), it.tag));
        res.deallocate(it.p, it.size, 8);
      }
    }
  }
  for (auto& it : v) res.deallocate(it.p, it.size, 8);
  std::printf("  ok\n");
}

}  // namespace

int main(int argc, char** argv) {
  const int iters = argc > 1 ? std::atoi(argv[1]) : 4000;
  const int workers = argc > 2 ? std::atoi(argv[2]) : 8;
  test_same_thread_reuse();
  run_stress("stress: mixed + cross-thread", 1, workers, iters, 200);
  run_stress("stress: second seed", 7, workers, iters / 2, 100);
  return ckit_test::finish();
}
