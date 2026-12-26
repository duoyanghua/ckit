// SPDX-License-Identifier: MIT
// ============================================================================
//  spmc_dekker_model.cpp —— 动态订阅 Dekker 三明治（§7.2 / 定理 1 / §5.1、§5.2）
//
//  场景：cap=2, MaxConsumers=1，2 线程。
//    P：连续发布 0,1,2,3（环满则重试），然后 close。
//    B：中途 subscribe()（可能在任何 write_seq 处），然后消费到关闭排空。
//  性质：B 从自己的起点 w2 起读到的 slot 必须仍是消息 seq（consume_all 内断言）。
//        若 P 的 refresh 漏看 B（缺 fence）或 B 先读 w 再 CAS，会读到被覆写的槽。
//  负向对照（-D）：
//    MUT_NO_FP         去掉 refresh_min_read_seq 的 seq_cst 闸
//    MUT_NO_FS         去掉 subscribe 的 seq_cst 闸
//    MUT_NO_W2_REREAD  先读 w 再 CAS（§5.2 的两段式被合并）
//  运行：genmc --rc11 --disable-estimation -- -std=c++17 -I. spmc_dekker_model.cpp
// ============================================================================

#include <atomic>
#include <cassert>
#include <pthread.h>

#include "spmc_model.hpp"

namespace {

constexpr int kMessages = 4;  // cap=2 -> 绕两圈，slot 0 被消息 2 覆写

}  // namespace

void* producer(void*) {
  for (int i = 0; i < kMessages; ++i) {
    while (!spmc_model::try_publish_idx(i)) {
    }
  }
  spmc_model::close_now();
  return nullptr;
}

void* consumer_b(void*) {
  spmc_model::i64 r = 0;
  while (!spmc_model::subscribe(r)) {
  }
  for (;;) {
    const std::size_t n = spmc_model::consume_all(r, [](int) {});
    if (n == 0 && spmc_model::is_closed_and_drained(r)) break;
  }
  assert(r == kMessages);
  spmc_model::unsubscribe();
  return nullptr;
}

int main() {
  pthread_t p, b;
  pthread_create(&p, nullptr, producer, nullptr);
  pthread_create(&b, nullptr, consumer_b, nullptr);
  pthread_join(p, nullptr);
  pthread_join(b, nullptr);
  assert(spmc_model::write_seq.load(std::memory_order_relaxed) == kMessages);
  return 0;
}
