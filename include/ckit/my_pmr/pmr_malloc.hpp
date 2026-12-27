// SPDX-License-Identifier: MIT
// my_pmr: a header-only polymorphic memory resource (PMR) with a lock-free fast path.
//
// Each thread owns a TCB with per-size-class pools over 64 KiB chunks.  The fast
// path allocates from an in-chunk free bitmap; blocks freed by a non-owner thread
// are parked in the owning chunk's MPSC mailbox and drained in batches by the
// owner.  Empty / orphaned chunks are recycled through per-domain sliding-window arenas,
// and large blocks bypass the pool.  See docs/my_pmr.md for the design, invariants
// and verification matrix.
#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>
#include <array>
#include <iterator>

namespace mypmr {


// -----------------------------------------------------------------------------
//  0. memory_resource多态内存资源的虚基类 + new_delete_resource / null_memory_resource

class memory_resource {
private:
  virtual void* do_allocate(std::size_t bytes, std::size_t alignment) = 0;
  virtual void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) = 0;
  virtual bool do_is_equal(const memory_resource& other) const noexcept = 0;
public:
  virtual ~memory_resource() = default;

  virtual const void* domain_id() const noexcept { return this; }

  void* allocate(std::size_t bytes, std::size_t alignment = alignof(std::max_align_t)) {
    return do_allocate(bytes, alignment);
  }
  void deallocate(void* p, std::size_t bytes, std::size_t alignment = alignof(std::max_align_t)) {
    do_deallocate(p, bytes ,alignment);
  }
  bool is_equal(const memory_resource& other) const noexcept {
    return do_is_equal(other);
  }
};

inline bool operator==(const memory_resource& a, const memory_resource& b) noexcept {
  return (&a == &b) || a.is_equal(b);
}
inline bool operator!=(const memory_resource& a, const memory_resource& b) noexcept {
  return !(a == b);
}


namespace detail {

class new_delete_resource_impl final : public memory_resource {
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    return ::operator new(bytes, std::align_val_t(alignment));
  }
  void do_deallocate(void* p, std::size_t , std::size_t alignment) noexcept override {
    ::operator delete(p, std::align_val_t(alignment));
  }
  bool do_is_equal(const memory_resource& other) const noexcept override {
    return this == &other;
  }
};

class null_resource_impl final: public memory_resource {
  void* do_allocate(std::size_t , std::size_t ) override { throw std::bad_alloc(); }
  void do_deallocate(void* , std::size_t , std::size_t ) noexcept override {}
  bool do_is_equal(const memory_resource& other) const noexcept override { return this == &other; }
};

} // namespace detail


inline memory_resource* new_delete_resource() noexcept {
  static detail::new_delete_resource_impl resource;
  return &resource;
}
inline memory_resource* null_memory_resource() noexcept {
  static detail::null_resource_impl resource;
  return &resource;
}

inline std::atomic<memory_resource*>& default_resource_slot() noexcept {
  static std::atomic<memory_resource*> slot{new_delete_resource()};
  return slot;
}
inline memory_resource* get_default_resource() noexcept {
  return default_resource_slot().load(std::memory_order_acquire);
}
inline memory_resource* set_default_resource(memory_resource* resource) noexcept {
  if(resource == nullptr) resource = new_delete_resource();
  return default_resource_slot().exchange(resource, std::memory_order_acq_rel);
}




// -----------------------------------------------------------------------------
//  1. 小工具：对齐、分档表、options

// 返回 x 的最低位的 1（x != 0）
constexpr std::uint64_t lowbit(std::uint64_t x) noexcept {
    assert(x != 0);
    return std::uint64_t{1} << std::countr_zero(x);
}

// A ≈ 2^64 / φ，映射到 2^k 个槽位
inline std::size_t fib_hash(void* ptr, int k) {
  uint64_t x = reinterpret_cast<std::uintptr_t>(ptr);
  return (x * 0x9E3779B97F4A7C15ULL) >> (64 - k);
}

inline constexpr std::size_t pool_sizes[] = {
  8, 16, 24, 32,
  48,  64,  80,  96, 112, 128,
  192, 256, 320, 384, 448, 512,
  768, 1024, 1536, 2048, 3072, 1u << 12,
};

constexpr std::size_t round_up(std::size_t n, std::size_t alignment) noexcept {
  assert(std::bit_ceil(alignment) == alignment);
  return (n + alignment - 1) & ~(alignment - 1);
}

// alignment应当是 2的次幂
inline std::size_t choose_block_size(std::size_t bytes, std::size_t alignment) {
  assert(std::bit_ceil(alignment) == alignment);
  if(bytes == 0) return alignment;
  const std::size_t block_size = round_up(bytes, alignment);
  return block_size >= bytes ? block_size : std::size_t(-1);
}

inline int pool_index(std::size_t block_size, int npools) {
  auto* p = std::lower_bound(pool_sizes, pool_sizes + npools, block_size);
  const int n = static_cast<int>(p - pool_sizes);
  return n == npools ? -1 : n;
}

// munge_options 和 select_num_pools 都未使用，
//   可指定 pool 最大请求大小，即 size class最大值限制，0 表示实现自选，
inline std::size_t munge_options(std::size_t opts = 0) {
  if(opts == 0)  opts = sizeof(std::size_t) * 8u << 6;
  else           opts = round_up(opts, pool_sizes[0]);
  opts = std::clamp<std::size_t>(opts, 64, pool_sizes[std::size(pool_sizes) - 1]);
  return opts;
}
//   根据 munge_options() 返回的指定服务大小，计算需要多少size class分档，
inline int select_num_pools(const std::size_t& opts) {
  auto* p = std::lower_bound(std::begin(pool_sizes), std::end(pool_sizes), opts);
  const int n = static_cast<int>(p - std::begin(pool_sizes));
  return p == std::end(pool_sizes) ? n : n + 1;
}





// -----------------------------------------------------------------------------------------------------------
// 2. 侵入式回调节点 block 和 wfcq_mailbox，block是内存上 placement构造，发送者构造，消费者析构（和release时析构），
struct block {
  std::atomic<block*> next{nullptr};
};

// -----------------------------------------------------------------------------
// wfcq_mailbox：Vyukov 风格 wait-free MPSC 邮箱（源自 liburcu cds_wfcq）
// 方向约定：head_ 指向最新端（多生产者争抢），tail_ 指向最老端（单消费者独占），
//           链接由老指向新；仅当 tail_ == &stub_ && head_ == &stub_ 时队列为空。
//
// 内存序同步闭环（RC11 / C++20）：
//   1. 生产者 head_.exchange(last, acq_rel) —— 既是发布者也是接收者，缺一不可：
//      - release：发布 last 的构造（placement new）与 last->next = nullptr；
//      - acquire：同步前任对 prev->next 的置空/构造（前任生产者对 last_prev 的初始化，
//                 或消费者 CAS 重置 head_=&stub_ 前的 stub_.next = nullptr），
//                 保证随后的 prev->next.store(first, release) 不构成 data race，
//                 也不会在修改序中被前任延迟落盘的 nullptr 覆盖而丢链。
//   2. 生产者 prev->next.store(first, release) ↔ 消费者 pop() 的 t->next.load(acquire)：
//      - 这是“生产者数据 -> 消费者”的主同步边；消费者沿 next 推进到某节点 t 时，
//        生产者对 t 及整段链的全部写入（含业务内存与 block 构造）已完成 happens-before。
//   3. 消费者 drain() 重置队尾 head_.CAS(t, &stub_, acq_rel)：
//      - 成功侧 release 不可省：把 stub_.next = nullptr 发布给下一个 exchange 换出 &stub_ 的生产者；
//      - 成功侧 acquire 与失败侧理论上均可降为 (release, relaxed)：
//        进入 CAS 时必有 t != &stub_，说明 t 早已由先前 pop() 的 next.load(acquire) 完成数据同步，
//        且 CAS 失败时不消费 t；保留 acq_rel 仅取对称性，x86-64 下 LOCK CMPXCHG 无额外开销。
// -----------------------------------------------------------------------------
class wfcq_mailbox {
  alignas(64) std::atomic<block*> head_;
  alignas(64) block* tail_;
  block stub_;
  static constexpr std::size_t drain_threshold = 128;
public:
  wfcq_mailbox() : head_(&stub_), tail_(&stub_) {}

  // 不应该再有人邮寄了，
  ~wfcq_mailbox() noexcept {
    block* tail = (tail_ == &stub_) ? stub_.next.load(std::memory_order_relaxed) : tail_;
    while(tail != nullptr) {
      block* n = tail;
      tail = tail->next.load(std::memory_order_relaxed);
      n->~block();
    }
  }

  bool empty() const {
    return tail_ == &stub_ && head_.load(std::memory_order_relaxed) == &stub_;
  }

  // 预留访问器
  std::atomic<block*>& head() { return head_;  }
  block* tail() const { return tail_; }
  void set_tail(block* t) { tail_ = t; }
  block* stub() { return &stub_; }

public:
  // 严格 wait-free：exchange(acq_rel) 接住 prev->next 置空并发布 last 初始化；next(release) 发布链给消费者
  void push_chain(block* first, block* last) {
    last->next.store(nullptr, std::memory_order_relaxed);
    block* prev = head_.exchange(last, std::memory_order_acq_rel);
    prev->next.store(first, std::memory_order_release);
  }
  void push_one(block* n) {
    push_chain(n, n);
  }

  // next(acquire) 配对生产者 prev->next(release)；head_(relaxed) 仅作空队列/发布窗口快判，不承担数据同步
  block* pop() {
    block* t = tail_;
    block* next = t->next.load(std::memory_order_acquire);
    if(next == nullptr) {
      if(head_.load(std::memory_order_relaxed) == t) return nullptr;
      next = t->next.load(std::memory_order_acquire);
      if(next == nullptr) return nullptr;           // 命中生产者发布窗口：非阻塞直接截断，留待下次扫描
    }
    tail_ = next;
    return t;
  }

  // 消费者批量摘取，单次最多 drain_threshold 个；子链长度到阈值，或者遍历到末尾，就 CAS 将 head_/tail_ 重置回 &stub_；
  block* drain() {
    block* first = nullptr;      // 返回的子链的 首指针，
    block* prev = nullptr;
    std::size_t count = 0;
    for(;;) {
      block* n = pop();
      if(n == &stub_) continue;
      if(n == nullptr) {         // 可能队列为空：真空 或 非空但是遍历到末尾；
        block* t = tail_;
        if(t == &stub_) break;   // break：真为空队列，
        stub_.next.store(nullptr, std::memory_order_relaxed);
        block* expected = t;
        // release 发布上方 stub_.next=nullptr 给下一生产者；t 的数据已在先前 pop() 的 next(acquire) 同步完毕，
        // 理论最小序为 (release, relaxed)，此处留 acq_rel 对齐原版且 x86-64 零额外开销
        if(head_.compare_exchange_strong(expected, &stub_, std::memory_order_acq_rel,
                                                           std::memory_order_relaxed)) {
          tail_ = &stub_;
          if(prev != nullptr)  prev->next.store(t, std::memory_order_relaxed);
          else                 first = t;
          break;                // break：cas 成功就退出循环；
        }
        // continue;                             // continue：cas 失败就重试；
        if (prev) prev->next.store(nullptr, std::memory_order_relaxed);
        break;
      }
      if(prev != nullptr)  prev->next.store(n, std::memory_order_relaxed);
      else                 first = n;
      prev = n;
      if(++count >= drain_threshold) {
        prev->next.store(nullptr, std::memory_order_relaxed);
        break;                  // break：截断：剩余仍在队列
      }
    }
    return first;
  }
};



// -----------------------------------------------------------------------------
//  3. bitset 句柄：控制 chunk 末尾的空闲位图（1 = 已分配，0 = 空闲）

template<class Domain>
class chunk;
template<class Domain>
struct thread_data_impl;
template<std::size_t N, bool hash, class Domain>
struct shared_arena;
template<std::size_t npools, class Domain>
class thread_block_list;

class bitset {
  template<class>
  friend class chunk;
  uint64_t* words_ = nullptr;
  std::size_t nblocks_ = 0;
  std::size_t next_word_ = 0;
  std::size_t allocated_ = 0;        // 已分配的block数量，归零 == 整个chunk都是free状态。
public:
  static constexpr std::size_t npos = std::size_t(-1);

  std::size_t size() const noexcept { return nblocks_; }
  std::size_t allocated() const noexcept { return allocated_; }
  std::size_t nwords() const noexcept { return (nblocks_ + std::size_t{63}) / std::size_t{64}; }
  uint64_t* data() const noexcept { return words_; }

  bitset() = default;

  bitset(void* words, std::size_t nblocks) noexcept
  : words_(static_cast<uint64_t*>(words)), nblocks_(nblocks), next_word_(0), allocated_(0) {
    const std::size_t full_words = nblocks_ / 64;
    if(full_words) std::memset(words_, 0, full_words * sizeof(uint64_t));
    if(const std::size_t extra = nblocks_ % 64) words_[full_words] = ~uint64_t{0} << extra;
  }

  // 检查目标block位是否为1，下标需合法，
  bool test(std::size_t i) const noexcept {
    assert(i < nblocks_);
    return (words_[i/64] >> (i%64)) & 1u;
  }

  // 返回第一个 0 位的下标（总索引），并置 1；没有空位返回 npos。
  std::size_t first_unset() noexcept {
    std::size_t nwords_ = nwords();
    while(next_word_ < nwords_ && words_[next_word_] == ~uint64_t{0}) ++next_word_;
    if(next_word_ >= nwords_) return npos;
    const uint64_t word = words_[next_word_];
    const std::size_t bit = static_cast<std::size_t>(std::countr_one(word));
    words_[next_word_] |= uint64_t{1} << bit;
    const std::size_t index = next_word_ * 64 + bit;
    allocated_++;
    // 该字可能没空位了，检查维护 next_word_ 索引，
    while(next_word_ < nwords_ && words_[next_word_] == ~uint64_t{0}) ++next_word_;
    return index;
  }

  void clear(std::size_t i) noexcept {
    assert(i < nblocks_);
    assert(test(i));                                  // 要求该block之前是已分配状态，
    const std::size_t word = i / 64;
    words_[word] &= ~(uint64_t{1} << (i % 64));
    allocated_--;
    if(word < next_word_) next_word_ = word;
  }
  bool empty() const noexcept {
    return allocated() == 0;
  }
  bool full() const noexcept {
    return allocated() == nblocks_;
  }
};


// -----------------------------------------------------------------------------
//  4. chunk：
template<class Domain>
class pool;
template<class Domain>
class TCB;
template<class Domain>
struct mail_cache;
template<class Domain>
struct chunk_cache;

template<std::size_t npools, class Domain>
class thread_block_list;
// 固定 64KiB 的 chunk，且64KiB对齐，block_size由upstream持有；
// chunk也是 placement new构建的。
// chunk的成员大小 = 64 + 128 + 32 + 24 = 248，实际对齐到64，是256，

template<class Domain>
class chunk {
  friend class pool<Domain>;
  friend struct mail_cache<Domain>;
  friend struct chunk_cache<Domain>;
  friend class TCB<Domain>;
  friend struct thread_data_impl<Domain>;
  template<std::size_t N, bool hash, class D>
  friend struct shared_arena;

  alignas(64) std::atomic<TCB<Domain>*> TCB_ptr{nullptr};
  wfcq_mailbox mailbox_;
  bitset free_;
  chunk<Domain>* prev_ = nullptr;
  chunk<Domain>* next_ = nullptr;
  std::byte* base_ = nullptr;                     // 指向裸内存
  std::size_t block_size_;
  bool in_full_{false};

  static constexpr std::uintptr_t kChunkSize = std::uintptr_t{64} << 10;
  static constexpr std::uintptr_t kChunkMask = ~(kChunkSize - 1);
public:
  std::byte* base() const noexcept { return base_; }
  bool empty() const noexcept { return free_.empty(); }

  chunk() = default;
  chunk(TCB<Domain>* ptr, void* base, void* words, std::size_t blocks, std::size_t block_size) noexcept
  : TCB_ptr{ptr}, free_(words, blocks), base_(static_cast<std::byte*>(base)), block_size_{block_size} {}

  chunk(const chunk&) = delete;
  chunk& operator=(const chunk&) = delete;

  // 返回 是否拥有这一个block，主要负责检查指针是否满足block对齐，
  bool owns(void* p, std::size_t block_size) const noexcept {
    assert((reinterpret_cast<std::uintptr_t>(p) & kChunkMask) == reinterpret_cast<std::uintptr_t>(this));
    const auto base = reinterpret_cast<uintptr_t>(base_);
    const auto address = reinterpret_cast<uintptr_t>(p);
    const auto end = reinterpret_cast<uintptr_t>(base_) + block_size * free_.nblocks_;
    return base <= address && address + block_size <= end;
  }

  void* reserve(std::size_t block_size) noexcept {
    const std::size_t index = free_.first_unset();
    if(index == bitset::npos) return nullptr;
    return base_ + index * block_size;
  }

  // chunk::release 只是 try_release 的内部辅助
  void release(void* p, std::size_t block_size) {
    assert(owns(p, block_size));
    const std::size_t offset = static_cast<std::byte*>(p) - base_;
    assert(offset % block_size == 0);
    free_.clear(offset / block_size);
  }

  bool try_release(void* p, std::size_t block_size) {
    if(!owns(p, block_size)) return false;
    release(p, block_size);
    return true;
  }

  block* drain() {
    return mailbox_.drain();
  }
};





// -----------------------------------------------------------------------------------------------------------
// 5. mail_cache 、 chunk_cache

template<class Domain>
struct mail {
  block* first_{nullptr};
  block* last_{nullptr};
  chunk<Domain>* owner{nullptr};
  std::size_t bytes_{0};
};

template<class Domain>
struct mail_cache {
  std::array<mail<Domain>, 16> pending_;
  static constexpr std::int64_t send_threshold_ = std::size_t{16} << 10;
  std::int64_t cost_ = 0;
  std::size_t max_bytes_index_ = 0;

  chunk<Domain>* ownerof(std::size_t i) const noexcept {
    assert(i<16);
    return pending_[i].owner;
  }

  void send_mail(std::size_t index, bool update_index) {
    if(pending_[index].owner == nullptr) return;
    pending_[index].owner->mailbox_.push_chain(pending_[index].first_, pending_[index].last_);
    cost_ -= pending_[index].bytes_;
    pending_[index].first_ = nullptr;
    pending_[index].last_ = nullptr;
    pending_[index].owner = nullptr;
    assert(cost_ >= 0);
    pending_[index].bytes_ = 0;
    if(update_index == false || max_bytes_index_ != index) return;
    std::size_t bytes = pending_[0].bytes_;
    for(std::size_t i = 1; i < 16; i++){
      if(bytes < pending_[i].bytes_) {
        bytes = pending_[i].bytes_;
        max_bytes_index_ = i;
      }
    }
  }

  void send_if_cost_too_much() {
    if(cost_ >= send_threshold_) send_mail(max_bytes_index_, true);
  }

  void flush_pending() {
    for(std::size_t i = 0; i < 16; i++) send_mail(i, false);
  }

  void push(chunk<Domain>* owner, block* n, std::size_t i) {
    n->next.store(pending_[i].first_, std::memory_order_relaxed);
    if(pending_[i].first_ == nullptr) {
      pending_[i].first_ = n;
      pending_[i].last_ = n;
      pending_[i].owner = owner;
    }
    else {
      pending_[i].first_ = n;
    }
    pending_[i].bytes_ += owner->block_size_;
    if(pending_[max_bytes_index_].bytes_ < pending_[i].bytes_) max_bytes_index_ = i;
    cost_ += owner->block_size_;
  }
};

template<class Domain>
struct chunk_cache {
  memory_resource* upstream_ {nullptr};
  // 第一条 list 长度阈值内，
  std::size_t free_chunks_ = 0;
  chunk<Domain>* first_ {nullptr};
  chunk<Domain>* last_ {nullptr};
  // 第二条 list 放超阈值的部分，
  chunk<Domain>* begin_ {nullptr};
  chunk<Domain>* end_ {nullptr};
  static constexpr std::size_t unused_threshold_ = 4;

  chunk_cache(memory_resource* upstream) : upstream_(upstream) {}

  std::pair<chunk<Domain>*,chunk<Domain>*> check_threshold() {
    std::pair<chunk<Domain>*,chunk<Domain>*> n {nullptr, nullptr};
    if(free_chunks_ >= unused_threshold_ * 2) {
      n.first = begin_;
      n.second = end_;
      begin_ = nullptr;
      end_ = nullptr;
      free_chunks_ = unused_threshold_;
      return n;
    }
    return n;
  }

  void set_all_chunks(TCB<Domain>* ptr) {
    chunk<Domain>* cur = first_;
    while(cur) {
      cur->TCB_ptr.store(ptr, std::memory_order_relaxed);
      cur = cur->next_;
    }
    cur = begin_;
    while(cur) {
      cur->TCB_ptr.store(ptr, std::memory_order_relaxed);
      cur = cur->next_;
    }
  }

  void fetch_add_free_chunks(std::size_t i) {
    free_chunks_ += i;
  }
  void fetch_sub_free_chunks(std::size_t i) {
    free_chunks_ -= i;
  }

  void push(chunk<Domain>*& head, chunk<Domain>*& tail, chunk<Domain>* n) {
    n->next_ = nullptr;
    n->prev_ = nullptr;
    if(head == nullptr) tail = n;
    n->next_ = head;
    head = n;
  }
  chunk<Domain>* pop(chunk<Domain>*& head, chunk<Domain>*& tail) {
    if(head == nullptr) return nullptr;
    chunk<Domain>* n = head;
    head = head->next_;
    if(n == tail) tail = nullptr;
    n->next_ = nullptr;
    n->prev_ = nullptr;
    return n;
  }

  void add_push(chunk<Domain>* n) {
    fetch_add_free_chunks(1);
    if(free_chunks_ > unused_threshold_) push(begin_, end_, n);
    else push(first_, last_, n);
  }

  chunk<Domain>* sub_pop() {
    chunk<Domain>* n = nullptr;
    if(free_chunks_ > unused_threshold_) n = pop(begin_, end_);
    else n = pop(first_, last_);
    if(n != nullptr) fetch_sub_free_chunks(1);
    return n;
  }
};



// -----------------------------------------------------------------------------------------------------------
// 6. pool

// 64KiB >=  size * ceil( (chunk + words)/size ) + n*size，
// chunk的大小应该是256，然后是words，然后两者加起来对齐到block_size_，
// 64KiB >=  size + (chunk + words) + n*size，
// words = 8 * ceil(n/64) < 8* (n/64 + 1) = n/8 + 8，
// 64KiB >= size + chunk + 8 + n/8 + n*size，
// (64KiB - size - chunk - 8)*8 / (1 + 8*size) >= n
template <typename Domain>
class pool {
  friend class TCB<Domain>;
  template<std::size_t N, class D>
  friend class thread_block_list;
  template<std::size_t N, bool hash, class D>
  friend struct shared_arena;

  std::size_t block_size_{0};
  memory_resource* upstream_ {nullptr};

  // 双链 + 双游标，
  chunk<Domain>* available_ {nullptr};
  chunk<Domain>* full_ {nullptr};
  chunk<Domain>* cur_available_ {nullptr};
  chunk<Domain>* cur_full_ {nullptr};

  // TCB级 的 发送邮件缓存 和 全空 chunk 缓存 ，
  mail_cache<Domain>* mail_cache_ {nullptr};
  chunk_cache<Domain>* free_cache_ {nullptr};

public:
  void set_all_chunks(TCB<Domain>* ptr) {
    chunk<Domain>* cur = available_;
    while(cur) {
      cur->TCB_ptr.store(ptr, std::memory_order_relaxed);
      cur = cur->next_;
    }
    cur = full_;
    while(cur) {
      cur->TCB_ptr.store(ptr, std::memory_order_relaxed);
      cur = cur->next_;
    }
  }

  bool empty() const noexcept {
    if(available_ == nullptr && full_ == nullptr) return true;
    return false;
  }

private:
  // 工具函数 -----
  chunk<Domain>* unlink(chunk<Domain>* n, chunk<Domain>*& head_ptr) {
    if(head_ptr == nullptr || n == nullptr) return nullptr;
    if(n == cur_available_) cur_available_ = n->next_;
    if(n == cur_full_) cur_full_ = n->next_;
    if(head_ptr == n) {
      head_ptr = n->next_;
      if(head_ptr != nullptr) head_ptr->prev_ = nullptr;
      n->prev_ = nullptr;
      n->next_ = nullptr;
    }
    else {
      chunk<Domain>* prev = n->prev_;
      chunk<Domain>* next = n->next_;
      if(prev) prev->next_ = next;
      if(next) next->prev_ = prev;
      n->prev_ = nullptr;
      n->next_ = nullptr;
    }
    return n;
  }

  void push_available(chunk<Domain>* n) {
    n->in_full_ = false;
    n->next_ = available_;
    n->prev_ = nullptr;
    if(available_) available_->prev_ = n;
    available_ = n;
  }

  void push_full(chunk<Domain>* n) {
    n->in_full_ = true;
    n->next_ = full_;
    n->prev_ = nullptr;
    if(full_) full_->prev_ = n;
    full_ = n;
  }

public:
  void push_batch(chunk<Domain>* first, chunk<Domain>* last) {
    assert(first != nullptr && last != nullptr);
    first->prev_ = nullptr;
    last->next_ = full_;
    if(full_) full_->prev_ = last;
    full_ = first;
  }

  chunk<Domain>* adopt() {
    chunk<Domain>* result = nullptr;
    if (available_ != nullptr) result = unlink(available_, available_);
    else if (full_ != nullptr) result = unlink(full_, full_);
    return result;
  }

  std::pair<chunk<Domain>*,chunk<Domain>*> move_nonempty() {
    // Splice available_ and full_ into one chain and return its [first,last].
    chunk<Domain>* first = available_;
    chunk<Domain>* last = nullptr;
    if(first != nullptr) {
      last = first;
      while(last->next_ != nullptr) last = last->next_;
    }
    if(full_ != nullptr) {
      if(last != nullptr) {
        last->next_ = full_;
        full_->prev_ = last;
      }
      else {
        first = full_;
      }
      last = full_;
      while(last->next_ != nullptr) last = last->next_;
    }
    available_ = nullptr;
    full_ = nullptr;
    cur_available_ = nullptr;
    cur_full_ = nullptr;
    return {first, last};
  }

public:
  // ---------- 初始化部分 ----------
  pool() = default;

  void  initialize(std::size_t block_size, memory_resource* upstream,
    mail_cache<Domain>* cache, chunk_cache<Domain>* free_cache) noexcept {
    block_size_ = block_size;
    upstream_ = upstream;
    mail_cache_ = cache;
    free_cache_ = free_cache;
  }

  pool(const pool&) = delete;
  pool& operator=(const pool&) = delete;

  // ---------- 析构 ----------
  // 全部归还upstream_，
  ~pool() { release(); }

  // 无条件所有 chunk 归还 upstream_，
  void release() noexcept {
    while(available_ != nullptr) {
      chunk<Domain>* n = available_;
      available_ = available_->next_;
      n->~chunk<Domain>();
      upstream_->deallocate(n, chunk<Domain>::kChunkSize, chunk<Domain>::kChunkSize);
    }
    while(full_ != nullptr) {
      chunk<Domain>* n = full_;
      full_ = full_->next_;
      n->~chunk<Domain>();
      upstream_->deallocate(n, chunk<Domain>::kChunkSize, chunk<Domain>::kChunkSize);
    }
  }

public:
  // ---------- 扫描邮箱 ----------
  // 扫描传入的 chunk 的邮箱，
  bool drain_one_chunk(chunk<Domain>* n) {
    if(n == nullptr)
      return false;
    if(n->mailbox_.empty())
      return false;
    block* first = n->drain();
    bool success_drain =( first != nullptr);
    while(first) {
      block* e = first;
      first = first->next.load(std::memory_order_relaxed);
      e->~block();
      [[maybe_unused]] bool success = n->try_release(e, block_size_);
      assert(success && "归还失败");
    }
    return success_drain;
  }

  // 扫描 当前游标所指的 chunk 的邮箱，
  void scan_and_drain(chunk<Domain>*& cur, chunk<Domain>*& reset) {
    if(reset == nullptr) return;
    if(cur == nullptr) cur = reset;
    chunk<Domain>* n = cur;
    bool success_drain = drain_one_chunk(n);  // 理论上，传入的n非空，返回false要么是读到邮箱空，要么以为非空结果是空的。
    cur = cur->next_;               // 无论邮箱是否空，都要推进游标
    if(!success_drain) {            // 邮箱为空，又在available_/full_，必然非全空，直接return
      return;
    }
    // 如果drain() 返回的first为nullptr，且empty()为真，执行到此又说明邮箱非空，可能是远程free方的问题。
    if(success_drain && n->free_.empty()) {
      unlink(n, reset);
      free_cache_->add_push(n);
      return;
    }
    if(reset == available_) return;
    // 把full_链上，足够多空位的chunk移动到available_链
    const std::size_t total = n->free_.size();
    const std::size_t wake_free = std::max<std::size_t>(1, std::min<std::size_t>(total / 4, 16));
    if((total - n->free_.allocated()) >= wake_free) {
      unlink(n, full_);
      push_available(n);
    }
  }
  // pool的scan()就是两条链表都扫一个；
  void scan() {
    if(available_) scan_and_drain(cur_available_, available_);
    if(full_) scan_and_drain(cur_full_, full_);
  }

  // ---------- 分配 ----------
  void* allocate() {
    if(void* p = try_allocate()) return p;
    if(void* p = reuse_free_chunk()) return p;
    return replenish();
  }

  void* try_allocate() noexcept {
    while(available_ != nullptr) {
      void* p = available_->reserve(block_size_);
      if(p != nullptr) {
        return p;
      }
      // 如果该chunk无空位，放入full_链表，
      chunk<Domain>* n = unlink(available_, available_);
      push_full(n);
    }
    return nullptr;
  }

  void* reuse_free_chunk() {
    chunk<Domain>* free_chunk =  free_cache_->sub_pop();
    if(free_chunk == nullptr) return nullptr;
    reinit_empty_chunk(free_chunk);
    void* result = free_chunk->reserve(block_size_);
    push_available(free_chunk);
    return result;
  }

  static constexpr std::size_t chunk_num_blocks(std::size_t block_size) noexcept {
    return ((std::size_t{64} << 10) - block_size - sizeof(chunk<Domain>) - 8) * 8 / (1 + 8 * block_size);
  }

  // Re-layout an empty chunk that came from the per-TCB/domain free cache so
  // that its bitset/block size match this pool's size class.
  void reinit_empty_chunk(chunk<Domain>* n) noexcept {
    assert(n != nullptr && n->empty());
    assert(n->mailbox_.empty());
    n->~chunk<Domain>();
    const std::size_t num_of_blocks = chunk_num_blocks(block_size_);
    const std::size_t num_of_words = (num_of_blocks + 63) / 64;
    const std::size_t head_size = round_up(sizeof(chunk<Domain>) + 8 * num_of_words, lowbit(block_size_));
    auto* raw = reinterpret_cast<char*>(n);
    ::new(n) chunk<Domain>(Domain::guard.local_TCB_ptr, raw + head_size,
                           raw + sizeof(chunk<Domain>), num_of_blocks, block_size_);
  }

  void* get_chunk_from_shared(chunk<Domain>* n) {
    if(n == nullptr) return nullptr;
    if(n->empty()) {
      reinit_empty_chunk(n);
    }
    else {
      // Non-empty orphan chunks are indexed by size class, so the layout must match.
      assert(n->block_size_ == block_size_);
      drain_one_chunk(n);               // 单纯扫描邮箱，
    }
    void* result = n->reserve(block_size_);
    if(result) {
      push_available(n);
      return result;
    }
    push_full(n);
    return nullptr;
  }

  void* replenish() {
    const std::size_t num_of_blocks = chunk_num_blocks(block_size_);
    const std::size_t num_of_words = (num_of_blocks + 63)/64;
    const std::size_t head_size = round_up(sizeof(chunk<Domain>) + 8 * num_of_words, lowbit(block_size_));
    void* p = upstream_->allocate(chunk<Domain>::kChunkSize, chunk<Domain>::kChunkSize);
    auto* base_ptr = static_cast<char*>(p) + head_size;
    auto* words_ptr = static_cast<char*>(p) + sizeof(chunk<Domain>);
    try {
      ::new(p) chunk<Domain>(Domain::guard.local_TCB_ptr, base_ptr, words_ptr, num_of_blocks, block_size_);
    } catch(...) {
      upstream_->deallocate(p, chunk<Domain>::kChunkSize, chunk<Domain>::kChunkSize);
      throw;
    }
    chunk<Domain>* new_chunk = static_cast<chunk<Domain>*>(p);
    void* result = new_chunk->reserve(block_size_);
    // 尾插法，available_链从头消费直到消费完。
    push_available(new_chunk);
    return result;
  }

  // ---------- 回收 ----------
  bool deallocate(void* p) {
    chunk<Domain>* owner = reinterpret_cast<chunk<Domain>*>(reinterpret_cast<std::uintptr_t>(p) & chunk<Domain>::kChunkMask);
    if(Domain::guard.local_TCB_ptr == nullptr) {
      // 如果某线程从未调用过 allocate，只负责帮别的线程 deallocate，此时它还没有 TCB，自然也没有 pool 和 mail_cache_。
      owner->mailbox_.push_one(::new(p) block());
      return true;
    }
    if(Domain::guard.local_TCB_ptr != nullptr
       && owner->TCB_ptr.load(std::memory_order_relaxed) == Domain::guard.local_TCB_ptr){
      bool success = owner->try_release(p, block_size_);
      if(owner->free_.empty()) {
        chunk<Domain>*& head = owner->in_full_ ? full_ : available_;
        unlink(owner, head);
        free_cache_->add_push(owner);
        return success;
      }
      const std::size_t total = owner->free_.size();
      const std::size_t wake_free = std::max<std::size_t>(1, std::min<std::size_t>(total / 4, 16));
      if(owner->in_full_ && (total - owner->free_.allocated()) >= wake_free){
        unlink(owner, full_);
        push_available(owner);
      }
      return success;
    }
    // 跨线程free
    std::size_t index = fib_hash(owner, 4);
    // 当发生槽位目标冲突（先 flush 旧槽腾位）;
    if(mail_cache_->ownerof(index) != owner) mail_cache_->send_mail(index, true);
    // 放入缓存Pending，
    block* n = ::new(p) block();
    mail_cache_->push(owner, n, index);
    mail_cache_->send_if_cost_too_much();
    return true;
  }
};





// -----------------------------------------------------------------------------
//  7. big_block 大块

// void* pointer = nullptr;
// 如果是尾头，big_block 里就不需要 pointer 字段（p 自己就是数据块起点，尾头位置由 bytes 算出）；
// std::size_t shard_idx;
// shard_idx 也可以省，释放时重新 fib_hash(p, 6) 即可，

// 申请大块时向 upstream_ 要 total = round_up(bytes, alignof(big_block)) + sizeof(big_block)
struct big_block {           // 本层不池化，直接交给 upstream，
  std::size_t bytes = 0;
  std::size_t alignment = 0;
  big_block* prev_ {nullptr};
  big_block* next_ {nullptr};

  big_block(std::size_t Bytes, std::size_t Alignment) noexcept : bytes(Bytes), alignment(Alignment) {}
};

struct alignas(64) big_block_shard {
  big_block* first {nullptr};
  std::mutex list_mutex;
};

class unpooled {
  static constexpr std::size_t kBigShardBits  = 6;
  static constexpr std::size_t kBigShardCount = std::size_t{1} << kBigShardBits;  // 64
  memory_resource* upstream_ {nullptr};
  std::array<big_block_shard, kBigShardCount> shards_;
public:
  unpooled(memory_resource* upstream): upstream_(upstream) {}

  unpooled(const unpooled&) = delete;
  unpooled& operator=(const unpooled&) = delete;

  memory_resource* upstream() const noexcept { return upstream_; }

  ~unpooled() { release(); }

  void release() {
    for(std::size_t i = 0; i < kBigShardCount; i++) {
      std::lock_guard<std::mutex> locked(shards_[i].list_mutex);
      while(shards_[i].first != nullptr) {
        big_block* n = shards_[i].first;
        shards_[i].first = shards_[i].first->next_;
        std::size_t payload_size = round_up(n->bytes, alignof(big_block));
        std::uintptr_t p = reinterpret_cast<std::uintptr_t>(n) - payload_size;
        std::size_t alignment = n->alignment;
        n->~big_block();
        upstream_->deallocate(reinterpret_cast<void*>(p), payload_size + sizeof(big_block) , alignment);
      }
    }
  }

public:
  void* allocate_big(std::size_t bytes, std::size_t alignment) {
    std::size_t payload_size = round_up(bytes, alignof(big_block));
    if(payload_size < bytes) throw std::bad_alloc{};          // 溢出
    void* p = upstream_->allocate(payload_size + sizeof(big_block), alignment);
    big_block* header = reinterpret_cast<big_block*>(static_cast<char*>(p) + payload_size);
    try {
      ::new(header) big_block(bytes, alignment);
    } catch(...) {
      upstream_->deallocate(p, payload_size + sizeof(big_block), alignment);
      throw;
    }
    std::size_t index = fib_hash(p, kBigShardBits);
    std::lock_guard<std::mutex> locked(shards_[index].list_mutex);
    header->next_ = shards_[index].first;
    if(shards_[index].first != nullptr) shards_[index].first->prev_ = header;
    shards_[index].first = header;
    return p;
  }

  void deallocate_big(void* p, std::size_t bytes, std::size_t alignment) {
    std::size_t payload_size = round_up(bytes, alignof(big_block));
    if(payload_size < bytes) throw std::bad_alloc{};          // 溢出
    big_block* header = reinterpret_cast<big_block*>(static_cast<char*>(p) + payload_size);
    std::size_t index = fib_hash(p, kBigShardBits);
    {
      std::lock_guard<std::mutex> locked(shards_[index].list_mutex);
      if(header->prev_ == nullptr) shards_[index].first = header->next_;
      else header->prev_->next_ = header->next_;
      if(header->next_ != nullptr) header->next_->prev_ = header->prev_;
    }
    assert(round_up(header->bytes, alignof(big_block)) == payload_size);
    upstream_->deallocate(p, payload_size + sizeof(big_block), alignment);
  }
};




// -----------------------------------------------------------------------------
// 8. shared_arena

template<std::size_t N, bool hash, class Domain>
struct shared_arena {
  constexpr static std::size_t kWinSize = 4;          // 滑动窗口周期数（宽限期）
  constexpr static std::size_t min_length_ = 1;       // 保底留 1 块缓冲（想彻底归零可设 0）
  constexpr static std::size_t max_length_ = 16;      // 单桶目标上限（abandon 单次最多退 8；bulk 输入可能短暂超过 16）
  constexpr static std::size_t max_return_batch_ = 8; // 单次锁外归还上限，控制 p99

  struct alignas(64) slot{
    pool<Domain> pool_;
    std::mutex mutex_;
    std::size_t count{0};                       // 当前空 chunk 数
    std::size_t cur_min{0};                     // 当前周期内观测到的最低水位
    std::array<std::size_t, kWinSize> win{};    // 最近 kWinSize 个周期的最低水位环
    std::size_t win_idx{0};                     // 环形数组写下标
  };

  std::array<slot, N> slots;
  memory_resource* upstream_{nullptr};

  shared_arena(memory_resource* upstream) : upstream_(upstream) {
    for(std::size_t i = 0; i < N; i++) slots[i].pool_.initialize(pool_sizes[i], upstream, nullptr, nullptr);
  }

  void release() {
    for(std::size_t i = 0; i < N; i++) {
      std::lock_guard<std::mutex> locked(slots[i].mutex_);
      chunk<Domain>* n {nullptr};
      while((n = slots[i].pool_.adopt()) != nullptr) {
        // All worker threads have joined.  Drain whatever remote frees are
        // still sitting in the chunk's mailbox before deciding it is live.
        if(!n->empty()) {
          for(;;) {
            block* first = n->drain();
            if(first == nullptr) break;
            while(first != nullptr) {
              block* next = first->next.load(std::memory_order_relaxed);
              first->~block();
              n->try_release(first, n->block_size_);
              first = next;
            }
          }
        }
        if(!n->empty()) {
          // A user block is still live (contract violation): leak the chunk
          // instead of freeing memory the caller may still touch.
          continue;
        }
        n->~chunk<Domain>();
        upstream_->deallocate(n, chunk<Domain>::kChunkSize, chunk<Domain>::kChunkSize);
      }
      slots[i].count = 0;
      slots[i].cur_min = 0;
      slots[i].win.fill(0);
      slots[i].win_idx = 0;
    }
  }

  void abandon(chunk<Domain>* first, chunk<Domain>* last) {
    if (first == nullptr) return;
    int index = -1;
    if constexpr (!hash)  index = pool_index(first->block_size_, N);
    else       index = fib_hash(Domain::guard.local_TCB_ptr, std::countr_zero(N));
    assert(first && last);
    chunk<Domain>* cur = first;
    last->next_ = nullptr;
    std::size_t n = 0;
    while(cur) {
      cur->TCB_ptr.store(nullptr, std::memory_order_relaxed);
      cur = cur->next_;
      n++;
    }
    chunk<Domain>* to_return_first = nullptr;
    {
      std::lock_guard<std::mutex> locked(slots[index].mutex_);
      slots[index].pool_.push_batch(first, last);
      // abandon() 锁内（仅 hash == true 分支）
      if constexpr (hash) {
        auto& s = slots[index];
        s.count += n;
        if (s.count > max_length_) {
          const std::size_t to_return = std::min(s.count - max_length_, max_return_batch_);
          std::size_t returned = 0;
          while (returned < to_return) {
            chunk<Domain>* c = s.pool_.adopt();
            if (!c) break;
            c->next_ = to_return_first;
            to_return_first = c;
            ++returned;
          }
          s.count -= returned;
          s.cur_min = std::min(s.cur_min, s.count);
        }
      }
    }
    if constexpr (hash) {
      // 锁外归还 upstream
      chunk<Domain>* cur = to_return_first;
      while(cur) {
        chunk<Domain>* n = cur;
        cur = cur->next_;
        assert(n->mailbox_.empty() && n->free_.empty());
        n->~chunk<Domain>();
        upstream_->deallocate(n, chunk<Domain>::kChunkSize, chunk<Domain>::kChunkSize);
      }
    }
  }

  chunk<Domain>* adopt(std::size_t block_size = 0) {
    int index = -1;
    if constexpr (!hash)  index = pool_index(block_size, N);
    else       index = fib_hash(Domain::guard.local_TCB_ptr, std::countr_zero(N));
    chunk<Domain>* result{nullptr};
    {
      std::lock_guard<std::mutex> locked(slots[index].mutex_);
      result = slots[index].pool_.adopt();
      // adopt() 本桶锁内（仅 hash == true 分支）
      if constexpr (hash) {
        auto& s = slots[index];
        if (result) {
          s.count -= 1;
          s.cur_min = std::min(s.cur_min, s.count);
        }
      }
    }
    // 跨桶偷取循环仅（仅 hash == true 分支）
    if constexpr (hash) {
      if(result == nullptr) {
        for(std::size_t i = 1; i < N; i++) {
          const std::size_t idx = (index + i) % N;
          auto& s = slots[idx];
          std::unique_lock<std::mutex> locked(s.mutex_, std::try_to_lock);
          if (!locked.owns_lock()) continue;        // 被占用，跳过，不等待
          result = s.pool_.adopt();
          if (result) {
            s.count -= 1;
            s.cur_min = std::min(s.cur_min, s.count);
            break;
          }
        }
      }
    }
    if(result) result->TCB_ptr.store(Domain::guard.local_TCB_ptr, std::memory_order_relaxed);
    return result;
  }

  void try_scavenge_one(std::size_t idx) {
    if constexpr (hash) {
      auto& s = slots[idx];
      chunk<Domain>* to_return_first = nullptr;
      {
        std::unique_lock<std::mutex> locked(s.mutex_, std::try_to_lock);
        if (!locked.owns_lock()) return;        // 被占用，跳过，不等待

        // 1. 无论桶是否为空，先将本周期最低水位写入环形窗口，冲刷陈旧高位
        s.win[s.win_idx] = s.cur_min;
        s.win_idx = (s.win_idx + 1) % kWinSize;
        s.cur_min = s.count;

        if (s.count <= min_length_) return;

        // 2. 窗口最小值 = 连续 kWinSize 个周期保持的最低水位，作为长期未用的冗余底座
        std::size_t idle_floor = s.win[0];
        for (std::size_t i = 1; i < kWinSize; ++i) {
          idle_floor = std::min(idle_floor, s.win[i]);
        }
        if (idle_floor <= min_length_) return;

        // 3. 对冗余底座做指数半衰 + 限批摘链
        const std::size_t excess = idle_floor - min_length_;
        const std::size_t to_return = std::min((excess + 1) / 2, max_return_batch_);
        std::size_t returned = 0;
        while (returned < to_return) {
          chunk<Domain>* c = s.pool_.adopt();
          if (!c) break;
          c->next_ = to_return_first;
          to_return_first = c;
          ++returned;
        }
        s.count -= returned;
        s.cur_min = std::min(s.cur_min, s.count);
        // 同步下调窗口历史，避免下个周期把刚归还的块重复计入底座
        for (auto& w : s.win) {
          const std::size_t shifted = (w > returned) ? (w - returned) : 0;
          w = std::min(shifted, s.count);
        }
      }
      // 锁外归还 upstream
      chunk<Domain>* cur = to_return_first;
      while (cur) {
        chunk<Domain>* n = cur;
        cur = cur->next_;
        assert(n->mailbox_.empty() && n->free_.empty());
        n->~chunk<Domain>();
        upstream_->deallocate(n, chunk<Domain>::kChunkSize, chunk<Domain>::kChunkSize);
      }
    }
  }
};



// -----------------------------------------------------------------------------
// 9. 线程控制块 = 槽位数组 + 控制块状态（此处只使用free和active）
enum class TCB_state { free, inactive, active };

template<class Domain>
class TCB {
  template<std::size_t N, class D>
  friend class thread_block_list;
  alignas(64) std::atomic<TCB_state> state;
  TCB<Domain>* next_TCB{nullptr};                 // TCB链表单调增，发布后就不再改变，只会头插法新增；

  alignas(64) std::array<pool<Domain>, 22> pools_;
  unpooled* ptr_to_unpooled{nullptr};

  std::size_t npools;
  std::size_t scan_cur{0};
  std::uint32_t active_pools_mask_{0};
  // 某 pools_[idx] 的 available_ 与 full_ 同时变空时清位 active_pools_mask_ &= ~(1u << idx)

  std::size_t op_ticks{0};              // 单调增计数，和scan_with_ticks()相关
  std::size_t scavenge_cur_{0};
  static constexpr std::size_t scan_mask_{15};       // 每 16 op 扫一次邮箱
  static constexpr std::size_t scavenge_mask_{2047}; // 每 2048 op 巡检一个空闲桶（与 scan_mask_ 解耦）
  static_assert(((scan_mask_ + 1) & scan_mask_) == 0 &&
                ((scavenge_mask_ + 1) & scavenge_mask_) == 0 &&
                scan_mask_ <= scavenge_mask_);

  mail_cache<Domain> cache;
  chunk_cache<Domain> free_cache;
  shared_arena<22, false, Domain>* orphan_ptr;
  shared_arena<16, true, Domain>* free_ptr;
public:
  TCB(memory_resource* upstream, unpooled* ptr, std::size_t n,
    shared_arena<22, false, Domain>* orphan_, shared_arena<16, true, Domain>* free_)
    : state(TCB_state::active), ptr_to_unpooled(ptr), npools(n), scavenge_cur_(fib_hash(this, 4)),
      free_cache(upstream), orphan_ptr(orphan_), free_ptr(free_) {
    for(std::size_t i = 0; i < 22; i++) pools_[i].initialize(pool_sizes[i], upstream, &cache, &free_cache);
  }

  TCB(const TCB&) = delete;
  TCB& operator=(const TCB&) = delete;

  // ---------- TCB的状态和复用 ----------
  bool is_active(std::memory_order order = std::memory_order_relaxed) const {
    return state.load(order) == TCB_state::active;
  }

  bool try_adopt(TCB_state initial_state) {
    if(state.load(std::memory_order_relaxed) == TCB_state::free){
      auto expected = TCB_state::free;
      return state.compare_exchange_strong(expected, initial_state, std::memory_order_acquire);
    }
    return false;
  }

  void abandon() {
    assert(is_active());
    cache.flush_pending();
    for(std::size_t i = 0; i < npools; i++) {
      pools_[i].scan();
    }
    // 清空 free_cache
    chunk<Domain>* first = free_cache.first_;
    chunk<Domain>* last = free_cache.last_;
    chunk<Domain>* begin = free_cache.begin_;
    chunk<Domain>* end = free_cache.end_;
    free_cache.fetch_sub_free_chunks(free_cache.free_chunks_);
    assert(free_cache.free_chunks_ == 0);
    free_cache.first_ = nullptr;
    free_cache.last_ = nullptr;
    free_cache.begin_ = nullptr;
    free_cache.end_ = nullptr;
    free_ptr->abandon(first, last);
    free_ptr->abandon(begin, end);
    // 每个pool的非空chunk连成一条链，存储所有句柄；
    std::pair<chunk<Domain>*, chunk<Domain>*> arr[22] {};
    for(std::size_t i = 0; i < npools; i++) {
      arr[i] = pools_[i].move_nonempty();
    }
    for(std::size_t i = 0; i < npools; i++) {
      // std::lock_guard<std::mutex> locked(orphan_ptr->slots[i].mutex_);
      // 当前线程放弃控制块是：清空邮箱 + 清空本地空chunk + 非空chunk移到孤儿池；
      // 那么“非空chunk移到孤儿池”这一步，move_nonempty_to 可能不需要遍历了，前提是我的代码，全空chunk都在chunk_cache；
      // 设置一个结构体，只有两个chunk*指针，这样只需要让底层返回一对指针，上层就可以锁外调用，锁内直接把整条链放进去。
      // pools_[i].move_nonempty_to(orphan_ptr->slots[i].pool_);
      // shared_arena::abandon 内部已经 std::lock_guard locked(slots[index].mutex_)，
      orphan_ptr->abandon(arr[i].first, arr[i].second);
    }
    // set_all_chunks(nullptr);  // 实际上是个空循环
    active_pools_mask_ = 0;
    Domain::guard.local_TCB_ptr = nullptr;
    state.store(TCB_state::free, std::memory_order_release);
  }

  // ---------- 设置本地所有chunk的owner（当前未使用） ----------
  void set_all_chunks(TCB<Domain>* ptr) {
    for(std::size_t i = 0; i < npools; i++) {
      pools_[i].set_all_chunks(ptr);
    }
    free_cache.set_all_chunks(ptr);
  }

  // ---------- 扫描某个pool和检查线程的全空chunk数量 ----------
  void flush_free_cache_if_needed() {
    auto n = free_cache.check_threshold();  // 内部自带阈值检查，这里判断返回值即可。
    if (n.first != nullptr) free_ptr->abandon(n.first, n.second);
  }

  void scan_with_ticks() {
    if ((++op_ticks & scan_mask_) != 0) return;  // 15/16 快路径：单分支直接返回
    if ((op_ticks & scavenge_mask_) == 0) {      // 每 2048 op 执行一次非阻塞死水巡检
      free_ptr->try_scavenge_one((scavenge_cur_++) & 15);
      return;
    }
    if (active_pools_mask_ != 0) {
      const std::uint32_t active = active_pools_mask_ & ((1u << npools) - 1);  // 截掉高位
      if (active != 0) {
        const std::uint32_t rotated = std::rotr(active, static_cast<int>(scan_cur));
        const std::size_t k = static_cast<std::size_t>(std::countr_zero(rotated));
        const std::size_t idx = (scan_cur + k) & 31u;
        pools_[idx].scan();
        if (pools_[idx].empty()) active_pools_mask_ &= ~(1u << idx);
        scan_cur = (idx + 1 == npools) ? 0 : (idx + 1);
        flush_free_cache_if_needed();
      }
    }
  }

  // ---------- 分配和回收路由到pool ----------
  void* allocate(std::size_t bytes, std::size_t alignment) {
    scan_with_ticks();
    const std::size_t block_size = choose_block_size(bytes, alignment);
    if(block_size <= pool_sizes[npools-1]) {
      const int index = pool_index(block_size, npools);
      assert(index >= 0);
      assert(pools_[index].empty() || (active_pools_mask_ & (1u << index)));
      // 尝试命中available_链
      void* result = pools_[index].try_allocate();
      if(result) return result;
      pools_[index].scan();
      result = pools_[index].try_allocate();
      if(result) return result;
      // 尝试复用TCB级别的空闲chunk
      result = pools_[index].reuse_free_chunk();
      if(result) {
        // 获取全空chunk时result就非空，
        active_pools_mask_ |= (1u << index);
        return result;
      }
      chunk<Domain>* n = nullptr;
      // 尝试复用域级的孤儿
      n = orphan_ptr->adopt(block_size);
      if(n) {
        active_pools_mask_ |= (1u << index);
        result = pools_[index].get_chunk_from_shared(n);
      }
      if(result) return result;
      // 尝试复用域级的空闲chunk
      n = free_ptr->adopt();
      if(n) {
        active_pools_mask_ |= (1u << index);
        result = pools_[index].get_chunk_from_shared(n);
      }
      if(result) return result;
      // 向upstream索要
      void* res = pools_[index].replenish();
      active_pools_mask_ |= (1u << index);
      return res;
    }
    // big_block路径 不需要 choose_block_size()
    return ptr_to_unpooled->allocate_big(bytes, alignment);
  }

  void deallocate(void* p, std::size_t bytes, std::size_t alignment) {
    scan_with_ticks();
    const std::size_t block_size = choose_block_size(bytes, alignment);
    if(block_size <= pool_sizes[npools-1]) {
      const int index = pool_index(block_size, npools);
      assert(index >= 0);
      assert(pools_[index].empty() || (active_pools_mask_ & (1u << index)));
      [[maybe_unused]] bool success = pools_[index].deallocate(p);
      if(pools_[index].empty()) active_pools_mask_ &= ~(1u << index);
      assert(success);
      flush_free_cache_if_needed();
      return;
    }
    ptr_to_unpooled->deallocate_big(p, bytes, alignment);
  }

};



// -----------------------------------------------------------------------------
// 10. 线程控制块链表，

template<std::size_t npools, class Domain>
class thread_block_list {
  friend struct thread_data_impl<Domain>;
  alignas(64) std::atomic<TCB<Domain>*> head_{nullptr};
  alignas(64) memory_resource* upstream_{nullptr};
  // std::size_t npools_{0};
  // npools_{select_num_pools(munge_options(largest_required_pool_block))},

  unpooled unpooled_;
  shared_arena<22, false, Domain> orphan_;
  shared_arena<16, true, Domain> free_;
public:
  thread_block_list(memory_resource* upstream = get_default_resource())
   : upstream_(upstream), unpooled_(upstream), orphan_(upstream), free_(upstream) {}

  thread_block_list(const thread_block_list&) = delete;
  thread_block_list& operator=(const thread_block_list&) = delete;

  ~thread_block_list() {
    release();
  }

  void release() {
    // 清理当前线程的 `guard.local_TCB_ptr` 避免后续本地的guard析构 UAF，
    // 契约：所有工作线程已退出，且所有用户 block 已释放。
    Domain::guard.local_TCB_ptr = nullptr;
    TCB<Domain>* h = head_.exchange(nullptr, std::memory_order_acq_rel);
    while(h != nullptr) {
      TCB<Domain>* n = h;
      h = h->next_TCB;
      if(n->is_active()) n->abandon();
      n->~TCB<Domain>();
      upstream_->deallocate(n, sizeof(TCB<Domain>), alignof(TCB<Domain>));
    }
    free_.release();     // 需要新增 shared_arena::release()
    orphan_.release();   // 同上
    unpooled_.release();
  }

private:

  void add_TCB(TCB<Domain>* node) {
    TCB<Domain>* h = head_.load(std::memory_order_relaxed);
    do {
      node->next_TCB = h;
    } while(!head_.compare_exchange_weak(h, node, std::memory_order_release, std::memory_order_relaxed));
  }

  TCB<Domain>* adopt_or_create_TCB(TCB_state init) {
    TCB<Domain>* result = head_.load(std::memory_order_acquire);
    while(result != nullptr) {
      if(result->try_adopt(init)) {
        // 由于当前线程放弃控制块，会把控制块的chunk都清空，放到全局（我没有写全局的全空chunk水位机制），
        // 所以可能不需要设置set_all_chunks()
        Domain::guard.local_TCB_ptr = result;
        result->set_all_chunks(Domain::guard.local_TCB_ptr);
        return result;
      }
      result = result->next_TCB;
    }
    void* p = upstream_->allocate(sizeof(TCB<Domain>), alignof(TCB<Domain>));
    try {
      result = ::new(p) TCB<Domain>(upstream_, &unpooled_, npools, &orphan_, &free_);
      Domain::guard.local_TCB_ptr = result;
    } catch(...) {
      Domain::guard.local_TCB_ptr = nullptr;
      upstream_->deallocate(p, sizeof(TCB<Domain>), alignof(TCB<Domain>));
      throw;
    }
    result->state.store(init, std::memory_order_relaxed);
    add_TCB(result);
    return result;
  }
public:
  TCB<Domain>* acquire_TCB() {
    return adopt_or_create_TCB(TCB_state::active);
  }

  void release_TCB(TCB<Domain>* n) {
    n->abandon();
  }

  TCB<Domain>* head() const {
    return head_.load(std::memory_order_acquire);
  }

  static TCB<Domain>* next(TCB<Domain>* e) {
    return e->next_TCB;         // next_TCB 插入后不再变，普通读即可；
  }
};


// -----------------------------------------------------------------------------
// 11. thread_local 句柄

template <typename Domain>
struct thread_data_impl {
  decltype(&Domain::TCB_list) domain;        // 多域实例时需要；单例域可省
  typename Domain::TCB_TYPE* local_TCB_ptr{nullptr};

  thread_data_impl(): domain(&Domain::TCB_list) {}

  ~thread_data_impl() {
    if (local_TCB_ptr) local_TCB_ptr->abandon();
  }

  void* do_allocate(std::size_t bytes, std::size_t alignment) {
      ensure_has_TCB();
      return local_TCB_ptr->allocate(bytes, alignment);
  }

  void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) {
    // 如果某线程从未调用过 allocate，只负责帮别的线程 deallocate，此时它还没有 TCB，自然也没有 pool 和 mail_cache_。
    if (local_TCB_ptr == nullptr) {
      // 无TCB的池化路径
      if (choose_block_size(bytes, alignment) <= pool_sizes[Domain::npools_ - 1]) {
        chunk<Domain>* owner = reinterpret_cast<chunk<Domain>*>(reinterpret_cast<std::uintptr_t>(p) & chunk<Domain>::kChunkMask);
        owner->mailbox_.push_one(::new(p) block());
        return;
      } // 无TCB的big_block路径
      else {
        domain->unpooled_.deallocate_big(p, bytes, alignment);
        return;
      }
    }
    // 有TCB时，直接转发给TCB
    local_TCB_ptr->deallocate(p, bytes, alignment);
  }

private:
  void ensure_has_TCB() {
    if (!local_TCB_ptr) local_TCB_ptr = Domain::TCB_list.acquire_TCB();
  }
};



// -----------------------------------------------------------------------------
// 12. 域


// Contract of my_pmr:
//  * a block must be deallocated with the same (bytes, alignment) tuple used to
//    allocate it;
//  * all blocks of a domain must be freed and all worker threads joined before
//    shutdown(); using the domain after shutdown() is undefined behaviour;
//  * every my_pmr<npools> instance in a process shares one static domain, so
//    cross-instance deallocation is valid (same npools) and domains compare
//    equal iff they have the same npools.
template<std::size_t npools = 22>
struct my_pmr final : memory_resource {
  static_assert(npools >= 1 && npools <= std::size(pool_sizes));
  using TCB_TYPE = TCB<my_pmr<npools>>;
  using thread_data = thread_data_impl<my_pmr<npools>>;

  inline static thread_block_list<npools, my_pmr<npools>> TCB_list;
  inline static thread_local thread_data guard;
  constexpr static std::size_t npools_ = npools;
  inline static std::atomic<bool> shutdown_{false};

  my_pmr() = default;

  // shutdown() 只能在“所有使用该域的工作线程已 join”后调用；
  void shutdown() {
    TCB_list.release();
    shutdown_.exchange(true);
  }

  const void* domain_id() const noexcept override {
    assert(!shutdown_.load());
    return &TCB_list;
  }

  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    assert(!shutdown_.load());
    return guard.do_allocate(bytes, alignment);
  }

  void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
    assert(!shutdown_.load());
    guard.do_deallocate(p, bytes, alignment);
  }

  bool do_is_equal(const memory_resource& other) const noexcept override {
    assert(!shutdown_.load());
    // All instances of the same my_pmr<npools> share one static domain.
    // Comparing typeid avoids the static_cast UB for a foreign resource; a
    // static_cast here would make every resource compare equal, because
    // &o->TCB_list names my_pmr<npools>::TCB_list regardless of o's real type.
    // return typeid(other) == typeid(my_pmr<npools>);
    return &TCB_list == other.domain_id();
  }
};





} // namespace mypmr
