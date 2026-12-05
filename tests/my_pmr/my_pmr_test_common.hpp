// Shared helpers for the my_pmr test suite.
#pragma once

#include <ckit/my_pmr/pmr_malloc.hpp>

#include "test_utils.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>
#include <utility>
#include <vector>

// All checks feed the shared ckit test harness, so CTest sees one exit code.
#define TCHECK(cond) ::ckit_test::report(static_cast<bool>(cond), #cond, __FILE__, __LINE__)

namespace mypmr_test {

using ckit_test::run_threads;

inline std::uint64_t splitmix64(std::uint64_t& s) {
  std::uint64_t z = (s += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

struct Rng {
  std::uint64_t s;
  explicit Rng(std::uint64_t seed) : s(seed) {}
  std::uint64_t next() { return splitmix64(s); }
  std::size_t below(std::size_t n) { return n ? static_cast<std::size_t>(next() % n) : 0; }
  bool one_in(int n) { return (next() % static_cast<std::uint64_t>(n)) == 0; }
};

// Fill a block with a position-dependent pattern; verify it later.
inline void fill_pattern(void* p, std::size_t bytes, std::uint64_t tag) {
  auto* b = static_cast<unsigned char*>(p);
  for (std::size_t i = 0; i < bytes; ++i) {
    b[i] = static_cast<unsigned char>((tag * 1315423911u) ^ (i * 2654435761u) ^ (i >> 8));
  }
}

inline bool verify_pattern(const void* p, std::size_t bytes, std::uint64_t tag) {
  const auto* b = static_cast<const unsigned char*>(p);
  for (std::size_t i = 0; i < bytes; ++i) {
    const unsigned char want =
      static_cast<unsigned char>((tag * 1315423911u) ^ (i * 2654435761u) ^ (i >> 8));
    if (b[i] != want) {
      std::printf("pattern mismatch at byte %zu: got %u want %u\n", i, b[i], want);
      return false;
    }
  }
  return true;
}

// A block returned by my_pmr must live inside a 64 KiB aligned chunk and outside
// the chunk header.  sizeof(chunk) is the absolute minimum header size.
template <class Resource>
inline bool inside_chunk(const void* p, std::size_t bytes) {
  const auto addr = reinterpret_cast<std::uintptr_t>(p);
  const std::uintptr_t base = addr & ~((std::uintptr_t{64} << 10) - 1);
  const std::uintptr_t offset = addr - base;
  return offset >= sizeof(mypmr::chunk<Resource>) && offset + bytes <= (std::uintptr_t{64} << 10);
}

inline void header(const char* name) { std::printf("== %s ==\n", name); }

struct Timer {
  std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
  double ms() const {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  }
};

}  // namespace mypmr_test
