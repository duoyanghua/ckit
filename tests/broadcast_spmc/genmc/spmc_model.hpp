// SPDX-License-Identifier: MIT
// ============================================================================
//  spmc_model.hpp —— ob::BroadcastSPMC 的 GenMC 等价模型（cap=2, MaxConsumers=1）
//
//  为什么不是直接 #include "broadcast_spmc.hpp"：
//    GenMC 0.10 自带裁剪版 pthread.h，与真头文件的 <memory> 冲突；且真头文件的
//    类成员/模板在 GenMC 的错误轨迹打印里会触发 NameInfo.cpp 内部崩溃。
//    前面 SPSC/MPMC 两次都已确认。这里把算法逐行搬到平铺全局变量上。
//
//  为什么用标量而不是 Subscriber 结构体：
//    GenMC 对"结构体按值返回/拷贝"（8 字节 + bool 混合大小）会报
//    "Mixed-size accesses"；改成 `bool subscribe(i64& start)` + 调用方自己持有
//    i64 local_read，就没有结构体拷贝了。
//
//  与真头文件逐行对应（include/ckit/broadcast_spmc/broadcast_spmc.hpp）：
//    refresh_min_read_seq  57-73   ->  refresh_min_read_seq()
//    unsubscribe           75-79   ->  unsubscribe()
//    consume_all           126-153 ->  consume_all(local_read, fn, ack_batch)
//    is_closed_and_drained 154-159 ->  is_closed_and_drained(local_read)
//    subscribe             181-201 ->  subscribe(local_read)
//    try_publish           203-215 ->  try_publish_idx()
//    close                 216-218 ->  close_now()
//
//  槽位里的值 = 逻辑序号 seq；consume_all 断言 `slots[seq & mask] == seq`，
//  槽位被绕圈覆写就会当场违反。
//
//  生命周期建模：模型始终模拟"非平凡析构 T"的路径（真头文件对 trivially
//  destructible T 走 if constexpr 跳过析构）：refresh 在算出 min 游标后把
//  [to_destroy, cached_min_read_seq) 的槽位标成 kDestroyed(-2)，消费端读到
//  已析构的槽位或生产者覆盖活对象都会触发断言；GenMC 同时检查非原子析构写
//  与订阅者读之间的数据竞争。
//
//  变异体（-D 打开，仅用于负向对照，不在真头文件里）：
//    MUT_NO_FP           去掉 refresh 的 seq_cst 闸
//    MUT_NO_FS           去掉 subscribe 的 seq_cst 闸
//    MUT_CAS_REL_ONLY    subscribe 抢槽 CAS 只 release（缺 acquire）
//                        注意：CAS 后面紧跟的 seq_cst fence 是 acquire fence，
//                        按 [atomics.fences] 的 atomic-fence 同步规则仍能拿到 A 的 hb，
//                        所以这个变异体在 GenMC 下预期仍是 CLEAN（文档 §5.3 的预期过严）
//    MUT_WUPD_RELAXED    subscribe 的 w2 修正写 relaxed
//                        注意：fence 是 release fence 且 seq-before 这个 store，
//                        按 fence-atomic 规则仍与生产者的 acquire load 同步，
//                        所以这个变异体在 GenMC 下预期也仍是 CLEAN（文档 §5.4 的预期过严）
//    MUT_WADV_RELAXED    consume_all 的游标推进写 relaxed
//    MUT_NO_W2_REREAD    subscribe 先读 w 再 CAS（两段式被合并）
//    MUT_REVERSE_CLOSE_CHECK  is_closed_and_drained 先读 write_seq 再读 closed
//    MUT_CLOSE_RELAXED   close 的写 relaxed
// ============================================================================
#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>

namespace spmc_model {

using i64 = std::int64_t;

constexpr std::size_t kCap = 2;
constexpr i64 kMask = static_cast<i64>(kCap) - 1;

inline std::atomic<i64> write_seq{0};
inline i64 cached_min_read_seq = 0;
inline i64 to_destroy = 0;  // 真头文件同名成员：已析构到的逻辑序号
inline std::atomic<bool> closed{false};
inline std::atomic<i64> cursor{-1};  // MaxConsumers = 1
constexpr int kDestroyed = -2;      // 槽位没有存活对象（未构造或已析构）
inline int slots[kCap] = {kDestroyed, kDestroyed};

inline i64 refresh_min_read_seq(i64 w) {
#ifndef MUT_NO_FP
  std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
  i64 min_seq = w;
  const i64 r = cursor.load(std::memory_order_acquire);
  if (r >= 0 && r < min_seq) min_seq = r;
  cached_min_read_seq = min_seq;
  while (to_destroy < cached_min_read_seq) {
    const std::size_t i = static_cast<std::size_t>(to_destroy) & kMask;
    assert(slots[i] == static_cast<int>(to_destroy));  // 析构的必须是这个活对象
    slots[i] = kDestroyed;
    ++to_destroy;
  }
  return min_seq;
}

inline i64 next_seq() { return write_seq.load(std::memory_order_relaxed); }

// 发布一条消息；value 由场景传入（= 逻辑序号）。返回 false 表示环满。
inline bool try_publish_idx(int value) {
  const i64 w = write_seq.load(std::memory_order_relaxed);
  if (w - cached_min_read_seq >= static_cast<i64>(kCap)) {
    if (w - refresh_min_read_seq(w) >= static_cast<i64>(kCap)) return false;
  }
  assert(slots[static_cast<std::size_t>(w) & kMask] == kDestroyed);  // 覆盖前旧对象已析构
  slots[static_cast<std::size_t>(w) & kMask] = value;
  write_seq.store(w + 1, std::memory_order_release);
  return true;
}

// 订阅成功时把起点写进 local_read 并返回 true。
inline bool subscribe(i64& local_read) {
  i64 expected = -1;
#ifdef MUT_NO_W2_REREAD
  const i64 w1 = write_seq.load(std::memory_order_acquire);  // 变异：读在 CAS 之前
#else
  const i64 w1 = write_seq.load(std::memory_order_relaxed);
#endif
#ifdef MUT_CAS_REL_ONLY
  const bool won = cursor.compare_exchange_strong(expected, w1, std::memory_order_release,
                                                  std::memory_order_relaxed);
#else
  const bool won = cursor.compare_exchange_strong(expected, w1, std::memory_order_acquire,
                                                  std::memory_order_relaxed);
#endif
  if (!won) return false;
#ifndef MUT_NO_FS
  std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
#ifdef MUT_NO_W2_REREAD
  local_read = w1;  // 变异：不再重读 w2
  return true;
#else
  const i64 w2 = write_seq.load(std::memory_order_relaxed);
  if (w2 != w1) {
#ifdef MUT_WUPD_RELAXED
    cursor.store(w2, std::memory_order_relaxed);
#else
    cursor.store(w2, std::memory_order_release);
#endif
  }
  local_read = w2;
  return true;
#endif
}

inline void unsubscribe() { cursor.store(-1, std::memory_order_release); }

template <class Fn>
inline std::size_t consume_all(i64& local_read, Fn fn, std::size_t ack_batch = 0) {
  const i64 w = write_seq.load(std::memory_order_acquire);
  const i64 avail = w - local_read;
  if (avail <= 0) return 0;

  auto read_one = [&](i64 seq) {
    const int value = slots[static_cast<std::size_t>(seq) & kMask];
    assert(value == static_cast<int>(seq));  // 槽位仍是序号 seq 的消息
    fn(value);
  };

  if (ack_batch == 0 || static_cast<std::size_t>(avail) <= ack_batch) {
    for (i64 seq = local_read; seq < w; ++seq) read_one(seq);
    local_read = w;
#ifdef MUT_WADV_RELAXED
    cursor.store(local_read, std::memory_order_relaxed);
#else
    cursor.store(local_read, std::memory_order_release);
#endif
    return static_cast<std::size_t>(avail);
  }

  const i64 batch = static_cast<i64>(ack_batch);
  i64 cur = local_read;
  while (cur < w) {
    const i64 next = (w - cur < batch) ? w : (cur + batch);
    for (i64 seq = cur; seq < next; ++seq) read_one(seq);
    cur = next;
    local_read = cur;
#ifdef MUT_WADV_RELAXED
    cursor.store(local_read, std::memory_order_relaxed);
#else
    cursor.store(local_read, std::memory_order_release);
#endif
  }
  return static_cast<std::size_t>(avail);
}

inline bool is_closed_and_drained(i64 local_read) {
#ifdef MUT_REVERSE_CLOSE_CHECK
  const bool drained = local_read >= write_seq.load(std::memory_order_acquire);
  return drained && closed.load(std::memory_order_acquire);
#else
  return closed.load(std::memory_order_acquire) &&
         local_read >= write_seq.load(std::memory_order_acquire);
#endif
}

inline void close_now() {
#ifdef MUT_CLOSE_RELAXED
  closed.store(true, std::memory_order_relaxed);
#else
  closed.store(true, std::memory_order_release);
#endif
}

}  // namespace spmc_model
