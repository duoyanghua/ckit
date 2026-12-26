// SPDX-License-Identifier: MIT
// ============================================================================
//  spmc_batch_model.cpp —— ack_batch 分段确认（§7.2 / 定理 1 / §5.4）
//
//  场景：cap=2, MaxConsumers=1，2 线程。
//    P：发布 0,1,2（环满则重试）。
//    B：订阅后以 ack_batch=1 分段确认，消费到关闭排空。
//  性质：分段推进游标（W_adv）必须是 release，消费者读过的 slot 才能被 P 覆写。
//  负向对照（-D）：
//    MUT_WADV_RELAXED  consume_all 的游标推进写改成 relaxed
//  运行：genmc --rc11 --disable-estimation -- -std=c++17 -I. spmc_batch_model.cpp
// ============================================================================

#include <atomic>
#include <cassert>
#include <pthread.h>

#include "spmc_model.hpp"

namespace {

constexpr int kMessages = 3;  // cap=2 -> 消息 2 覆写 slot 0，需要 B 读过后放行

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
    const std::size_t n = spmc_model::consume_all(r, [](int) {}, /*ack_batch=*/1);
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
