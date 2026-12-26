// SPDX-License-Identifier: MIT
// ============================================================================
//  spmc_close_model.cpp —— 关闭/排空协议（§7.2 / 定理 2 / §5.5）
//
//  场景：cap=2, MaxConsumers=1，2 线程。
//    B：先 subscribe()，然后形态 A：while (!is_closed_and_drained()) consume_all。
//    P：等 B 订阅好之后发布消息 0，再 close()。
//  性质：B 退出循环时必须已经消费了消息 0（assert(count == 1)）。
//  负向对照（-D）：
//    MUT_REVERSE_CLOSE_CHECK  先读 write_seq 再读 closed（§5.5）
//    MUT_CLOSE_RELAXED        close 的写 relaxed（读到 closed=true 但 write_seq 旧）
//  运行：genmc --rc11 --disable-estimation -- -std=c++17 -I. spmc_close_model.cpp
// ============================================================================

#include <atomic>
#include <cassert>
#include <pthread.h>

#include "spmc_model.hpp"

namespace {

std::atomic<bool> g_b_subscribed{false};

}  // namespace

void* producer(void*) {
  while (!g_b_subscribed.load(std::memory_order_acquire)) {
  }
  while (!spmc_model::try_publish_idx(0)) {
  }
  spmc_model::close_now();
  return nullptr;
}

void* consumer_b(void*) {
  spmc_model::i64 r = 0;
  while (!spmc_model::subscribe(r)) {
  }
  g_b_subscribed.store(true, std::memory_order_release);
  int got = 0;
  while (!spmc_model::is_closed_and_drained(r)) {
    got += static_cast<int>(spmc_model::consume_all(r, [](int) {}));
  }
  assert(got == 1);
  spmc_model::unsubscribe();
  return nullptr;
}

int main() {
  pthread_t p, b;
  pthread_create(&p, nullptr, producer, nullptr);
  pthread_create(&b, nullptr, consumer_b, nullptr);
  pthread_join(p, nullptr);
  pthread_join(b, nullptr);
  return 0;
}
