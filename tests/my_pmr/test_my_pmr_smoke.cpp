// Single-thread functional tests: size classes, alignment, layout, reuse.
#include "my_pmr_test_common.hpp"

#include <algorithm>
#include <unordered_set>
#include <vector>

using Resource = mypmr::my_pmr<22>;
using mypmr_test::Rng;

namespace {

void test_sizes_and_alignments() {
  mypmr_test::header("sizes x alignments");
  Resource res;
  std::printf("sizeof(chunk)=%zu sizeof(TCB)=%zu\n", sizeof(mypmr::chunk<Resource>),
              sizeof(mypmr::TCB<Resource>));

  const std::size_t aligns[] = {8, 16, 32, 64, 128, 256, 512, 1024, 4096};
  const std::size_t sizes[] = {1, 7, 8, 9, 16, 24, 32, 40, 48, 64, 80, 96, 112, 128,
                               192, 256, 320, 384, 448, 512, 768, 1024, 1536, 2048,
                               3072, 4096};
  Rng rng(12345);
  long long n = 0;
  for (std::size_t align : aligns) {
    for (std::size_t size : sizes) {
      if (size > 4096) continue;
      std::vector<std::pair<void*, std::size_t>> v;
      std::vector<std::uint64_t> tags;
      for (int i = 0; i < 40; ++i) {
        void* p = res.allocate(size, align);
        ++n;
        TCHECK(p != nullptr);
        TCHECK(reinterpret_cast<std::uintptr_t>(p) % align == 0);
        TCHECK(mypmr_test::inside_chunk<Resource>(p, size));
        const auto tag = rng.next();
        mypmr_test::fill_pattern(p, size, tag);
        v.emplace_back(p, size);
        tags.push_back(tag);
      }
      std::vector<std::size_t> order(v.size());
      for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
      std::shuffle(order.begin(), order.end(), std::mt19937(static_cast<unsigned>(rng.next())));
      for (std::size_t idx : order) {
        TCHECK(mypmr_test::verify_pattern(v[idx].first, v[idx].second, tags[idx]));
        res.deallocate(v[idx].first, v[idx].second, align);
      }
    }
  }
  std::printf("  allocations exercised: %lld\n", n);
}

void test_chunk_capacity_and_reuse() {
  mypmr_test::header("chunk capacity and reuse");
  Resource res;
  std::vector<void*> v;
  constexpr std::size_t kBytes = 64;
  for (int i = 0; i < 20000; ++i) {
    void* p = res.allocate(kBytes, 8);
    TCHECK(p != nullptr);
    TCHECK(mypmr_test::inside_chunk<Resource>(p, kBytes));
    mypmr_test::fill_pattern(p, kBytes, static_cast<std::uint64_t>(i));
    v.push_back(p);
  }
  for (int i = 0; i < 20000; ++i) {
    TCHECK(mypmr_test::verify_pattern(v[static_cast<std::size_t>(i)], kBytes, static_cast<std::uint64_t>(i)));
    res.deallocate(v[static_cast<std::size_t>(i)], kBytes, 8);
  }
  v.clear();
  for (int round = 0; round < 5; ++round) {
    for (int i = 0; i < 3000; ++i) {
      void* p = res.allocate(kBytes, 8);
      TCHECK(p != nullptr);
      mypmr_test::fill_pattern(p, kBytes, static_cast<std::uint64_t>(i + round));
      v.push_back(p);
    }
    for (int i = 0; i < 3000; ++i) {
      void* p = v.back();
      v.pop_back();
      res.deallocate(p, kBytes, 8);
    }
  }
  std::printf("  ok\n");
}

void test_cross_class_reuse() {
  mypmr_test::header("cross size-class chunk reuse");
  Resource res;
  for (int round = 0; round < 4; ++round) {
    // Drain the small class so its empty chunks land in the per-TCB cache.
    std::vector<void*> small;
    for (int i = 0; i < 4000; ++i) small.push_back(res.allocate(8, 8));
    for (void* p : small) res.deallocate(p, 8, 8);

    // Now ask for a large class.  The cached 8 B chunks must be re-laid out.
    std::vector<void*> big;
    std::vector<std::uint64_t> tags;
    for (int i = 0; i < 60; ++i) {
      void* p = res.allocate(3072, 8);
      TCHECK(p != nullptr);
      TCHECK(mypmr_test::inside_chunk<Resource>(p, 3072));
      const auto tag = static_cast<std::uint64_t>(i + 1000 * round);
      mypmr_test::fill_pattern(p, 3072, tag);
      big.push_back(p);
      tags.push_back(tag);
    }
    for (std::size_t i = 0; i < big.size(); ++i) {
      TCHECK(mypmr_test::verify_pattern(big[i], 3072, tags[i]));
      res.deallocate(big[i], 3072, 8);
    }
  }
  std::printf("  ok\n");
}

void test_class_capacity() {
  mypmr_test::header("per-class capacity / no intra-chunk overlap");
  Resource res;
  const std::size_t classes[] = {8, 16, 24, 32, 48, 64, 80, 96, 112, 128, 192,
                                 256, 320, 384, 448, 512, 768, 1024, 1536, 2048,
                                 3072, 4096};
  for (std::size_t cls : classes) {
    std::unordered_set<std::uintptr_t> seen;
    std::unordered_set<std::uintptr_t> chunks;
    std::vector<void*> v;
    const int want_chunks = 3;
    for (int i = 0; i < 400000 && static_cast<int>(chunks.size()) < want_chunks; ++i) {
      void* p = res.allocate(cls, 8);
      TCHECK(p != nullptr);
      TCHECK(seen.insert(reinterpret_cast<std::uintptr_t>(p)).second);
      TCHECK(mypmr_test::inside_chunk<Resource>(p, cls));
      chunks.insert(reinterpret_cast<std::uintptr_t>(p) & ~((std::uintptr_t{64} << 10) - 1));
      v.push_back(p);
    }
    TCHECK(static_cast<int>(chunks.size()) >= want_chunks);
    for (void* p : v) res.deallocate(p, cls, 8);
  }
  std::printf("  ok\n");
}

void test_big_blocks() {
  mypmr_test::header("big blocks");
  Resource res;
  const std::size_t sizes[] = {4097, 5000, 8192, 65536, 1u << 20};
  const std::size_t aligns[] = {8, 64, 4096};
  for (std::size_t size : sizes) {
    for (std::size_t align : aligns) {
      std::vector<std::pair<void*, std::uint64_t>> v;
      for (int i = 0; i < 64; ++i) {
        void* p = res.allocate(size, align);
        TCHECK(p != nullptr);
        TCHECK(reinterpret_cast<std::uintptr_t>(p) % align == 0);
        const auto tag = static_cast<std::uint64_t>(i);
        mypmr_test::fill_pattern(p, std::min<std::size_t>(size, 4096), tag);
        v.emplace_back(p, tag);
      }
      std::mt19937 g(42);
      std::shuffle(v.begin(), v.end(), g);
      for (auto& e : v) {
        TCHECK(mypmr_test::verify_pattern(e.first, std::min<std::size_t>(size, 4096), e.second));
        res.deallocate(e.first, size, align);
      }
    }
  }
  std::printf("  ok\n");
}

void test_multiple_resource_objects_same_domain() {
  mypmr_test::header("multiple my_pmr<22> objects = one domain");
  Resource a;
  Resource b;
  TCHECK(a.is_equal(b));
  for (int i = 0; i < 1000; ++i) {
    void* p = a.allocate(96, 8);
    mypmr_test::fill_pattern(p, 96, static_cast<std::uint64_t>(i));
    TCHECK(mypmr_test::verify_pattern(p, 96, static_cast<std::uint64_t>(i)));
    b.deallocate(p, 96, 8);  // free through another object of the same domain
  }
  mypmr::my_pmr<16> other;
  TCHECK(!a.is_equal(other));
  void* p = other.allocate(64, 8);
  TCHECK(p != nullptr);
  other.deallocate(p, 64, 8);
  std::printf("  ok\n");
}

}  // namespace

int main() {
  test_sizes_and_alignments();
  test_chunk_capacity_and_reuse();
  test_class_capacity();
  test_cross_class_reuse();
  test_big_blocks();
  test_multiple_resource_objects_same_domain();
  return ckit_test::finish();
}
