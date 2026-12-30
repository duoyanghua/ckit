// SPDX-License-Identifier: MIT
#pragma once


#include <atomic>
#include <cassert>
#include <cstddef>  // offsetof
#include <limits>
#include <memory>
#include <new>      // std::hardware_destructive_interference_size (upstream)
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <ckit/mpmc/mpmc_config.hpp>



namespace mpmc {


// 不写~slot()，就是平凡析构，不用管理slot的生命周期，storage_上的手动管理即可，
template <class T>
struct alignas(kCacheLineSize) slot {
  std::atomic<size_t> seq_ {0};                  // 持有 "圈号 + 是否为空" 这两个信息，
  alignas(T) std::byte storage_[sizeof(T)];      // storage_[sizeof(T)] {}; 是零初始化，清零是不必要的开销，
  
  template <class... Args>
  void construct(Args&&... args) {
    ::new(&storage_) T(std::forward<Args>(args)...);
  }

  void destroy() {
    reinterpret_cast<T*>(&storage_)->~T();
  }

  T&& move() {
    return std::move(*reinterpret_cast<T*>(&storage_));
  }
  // ~slot() { if( seq_ & 1) destroy(); }           // 非平凡析构，手动 构造和析构 以管理生命周期，
};


template <class T, class Allocator = std::allocator<slot<T>>>
class mine_mpmc : private Allocator {
  size_t size_ {0};
  slot<T>* arr_ {nullptr};

  alignas(kCacheLineSize) std::atomic<size_t> enqueue_pos_ {0};
  alignas(kCacheLineSize) std::atomic<size_t> dequeue_pos_ {0};

  static_assert(std::is_nothrow_move_assignable_v<T>, "T must be nothrow move assignable");
  static_assert(std::is_nothrow_destructible_v<T>, "T must be nothrow destructible");

private:
  constexpr size_t index(size_t pos) const noexcept { return pos % size_; }
  constexpr size_t cycle(size_t pos) const noexcept { return pos / size_; }

public:
  explicit mine_mpmc(size_t capacity, const Allocator& alloc = Allocator())
                  : Allocator{alloc}, size_{capacity}  {
    if(capacity == 0) size_ = 1;
    // 这个 + 1 真正防的是 x86 L2 空间预取器（按 128B 成对预取相邻缓存行）或 128B 缓存行架构上的相邻堆块干扰。
    arr_ = std::allocator_traits<Allocator>::allocate(static_cast<Allocator&>(*this), size_ + 1);
    // 对齐断言，
    assert(reinterpret_cast<size_t>(arr_) % alignof(slot<T>) == 0);
    for(size_t i = 0; i < size_; i++) {
      ::new(&arr_[i]) slot<T>();
    }
   }

   // 析构时无并发，满足 0 <= enqueue_pos_ - dequeue_pos_ <= size_（哪怕提供 fetch_add 的阻塞接口 也应当满足）
   ~mine_mpmc() { 
    // 如果 T 也是平凡析构，slot 和 T 都不用管，
    if constexpr (!std::is_trivially_destructible_v<T>) {
      const size_t deq = dequeue_pos_.load(std::memory_order_relaxed);
      const size_t enq = enqueue_pos_.load(std::memory_order_relaxed);
      for (size_t i = deq; i != enq; i++) {
        arr_[index(i)].destroy();
      }
    }
    std::allocator_traits<Allocator>::deallocate(static_cast<Allocator&>(*this), arr_, size_ + 1);
   }

   mine_mpmc(const mine_mpmc&) = delete;
   mine_mpmc& operator=(const mine_mpmc&) = delete;

private:
  // "noexcept 契约"的正常代价：
  // mpmc::mine_mpmc<std::string> 不能 push 字符串字面值，string(const char*) 不是 noexcept
  // mpmc::mine_mpmc<std::pair<int,int>> 需要构造 pair 再传入，pair(U1&&,U2&&) 在 libstdc++ 里不是 noexcept
  template <bool weak = true, class... Args>
  bool push(Args&&... args) noexcept {
    static_assert(std::is_nothrow_constructible_v<T, Args &&...>, "T must be nothrow constructible with Args&&...");
    slot<T>* c{nullptr};
    const size_t sz = size_;
    size_t pos = enqueue_pos_.load(std::memory_order_relaxed);
    for(;;) {
      const size_t idx = pos % sz;
      const size_t cyc = pos / sz;
      c = &arr_[idx];
      size_t seq = c->seq_.load(std::memory_order_acquire);
      if(seq == cyc * 2) {
        if(enqueue_pos_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
          c->construct(std::forward<Args>(args)...);
          c->seq_.store(seq + 1, std::memory_order_release);
          return true;
        }
        // cas 失败就进入下一轮循环
      }
      else {
        if constexpr (weak) {
          if(seq < cyc * 2) return false;
          pos = enqueue_pos_.load(std::memory_order_relaxed);
        }
        else {
          size_t pos2 = enqueue_pos_.load(std::memory_order_relaxed);
          // 跨端游标缓存行污染：strong 分支就会去读对端游标，会把原本独占在对端核心 L1 里的热缓存行
          // 反复从 M 态拉成 S 态，额外制造出生产端与消费端之间的游标乒乓。
          if (pos == pos2 && dequeue_pos_.load(std::memory_order_relaxed) + sz == pos) return false;
          pos = pos2;
        }
      }
    }
  }

  template <bool weak = true>
  bool pop(T& v) noexcept {
    slot<T>* c{nullptr};
    const size_t sz = size_;
    size_t pos = dequeue_pos_.load(std::memory_order_relaxed);
    for(;;) {
      const size_t idx = pos % sz;
      const size_t cyc = pos / sz;
      c = &arr_[idx];
      size_t seq = c->seq_.load(std::memory_order_acquire);
      if(seq == cyc * 2 + 1) {
        if(dequeue_pos_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
          v = c->move();
          c->destroy();
          // 恰好加一就是 cycle(pos) * 2 + 2
          c->seq_.store(seq + 1, std::memory_order_release);
          return true;
        }
        // cas 失败就进入下一轮循环
      }
      else {
        if constexpr (weak) {
          if(seq < cyc * 2 + 1) return false;
          pos = dequeue_pos_.load(std::memory_order_relaxed);
        }
        else {
          size_t pos2 = dequeue_pos_.load(std::memory_order_relaxed);
          if(pos == pos2 && enqueue_pos_.load(std::memory_order_relaxed) == pos) return false;
          pos = pos2;
        }
        
      }
    }
  }

public:
  template <class... Args> 
  [[nodiscard]] bool try_push(Args &&...args) noexcept {
    return push<true>(std::forward<Args>(args)...);
  }
  
  template <class... Args> 
  [[nodiscard]] bool try_push_weak(Args &&...args) noexcept {
    return push<true>(std::forward<Args>(args)...);
  }

  template <class... Args> 
  [[nodiscard]] bool try_push_strong(Args &&...args) noexcept {
    return push<false>(std::forward<Args>(args)...);
  }

  [[nodiscard]] bool try_pop(T &result) noexcept {
    return pop<true>(result);
  }

  [[nodiscard]] bool try_pop_weak(T &result) noexcept {
    return pop<true>(result);
  }

  [[nodiscard]] bool try_pop_strong(T &result) noexcept {
    return pop<false>(result);
  }

};








}  // namespace mpmc