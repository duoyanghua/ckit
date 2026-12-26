// SPDX-License-Identifier: MIT
// ============================================================================
//  spmc_reuse_model.cpp —— 槽位复用接力（docs/broadcast_spmc.md §7.2 / 引理 2 / §5.3、§5.4）
//
//  场景：cap=2, MaxConsumers=1，3 线程。
//    A：订阅（槽 0）-> 消费到至少 1 条（读过 slot 0 的消息 0）-> 注销（写 -1）。
//    B：等 A 注销后抢到槽 0（CAS -1 -> w1）-> 重读 w2 -> 消费到关闭排空。
//    P：发布 0,1,2 三条（cap=2，所以 slot 0 会被消息 2 覆写），然后 close。
//  性质：任何消费者读 slot s 时它必须仍是消息 s；A 读 slot 0 与 P 写 slot 0
//        之间必须有 hb 链 A 读 -> A 注销/release -> B CAS acquire -> B 写 release
//        -> P refresh acquire。
//  负向对照（-D）：
//    MUT_CAS_REL_ONLY  B 的抢槽 CAS 只 release -> A 的读与 P 的写之间无线
//    MUT_WUPD_RELAXED  B 的 w2 修正写 relaxed -> 同上
//  运行：genmc --rc11 --disable-estimation -- -std=c++17 -I. spmc_reuse_model.cpp
// ============================================================================

#include <atomic>
#include <cassert>
#include <pthread.h>

#include "spmc_model.hpp"

namespace {

constexpr int kMessages = 3;  // 0,1,2：cap=2 时消息 2 覆写 slot 0
std::atomic<bool> g_a_subscribed{false};

}  // namespace

void* producer(void*) {
  for (int i = 0; i < kMessages; ++i) {
    while (!spmc_model::try_publish_idx(i)) {
    }
  }
  spmc_model::close_now();
  return nullptr;
}

void* consumer_a(void*) {
  spmc_model::i64 r = 0;
  assert(spmc_model::subscribe(r));
  g_a_subscribed.store(true, std::memory_order_release);
  // 至少消费一条（读过 slot 0 的消息 0）再注销
  int got = 0;
  while (got == 0) {
    got += static_cast<int>(spmc_model::consume_all(r, [](int) {}));
  }
  spmc_model::unsubscribe();
  return nullptr;
}

void* consumer_b(void*) {
  while (!g_a_subscribed.load(std::memory_order_acquire)) {
  }
  spmc_model::i64 r = 0;
  while (!spmc_model::subscribe(r)) {
    // 等 A 注销后复用槽 0
  }
  for (;;) {
    const std::size_t n = spmc_model::consume_all(r, [](int) {});
    if (n == 0 && spmc_model::is_closed_and_drained(r)) break;
  }
  spmc_model::unsubscribe();
  return nullptr;
}

int main() {
  pthread_t p, a, b;
  pthread_create(&p, nullptr, producer, nullptr);
  pthread_create(&a, nullptr, consumer_a, nullptr);
  pthread_create(&b, nullptr, consumer_b, nullptr);
  pthread_join(p, nullptr);
  pthread_join(a, nullptr);
  pthread_join(b, nullptr);
  assert(spmc_model::write_seq.load(std::memory_order_relaxed) == kMessages);
  assert(spmc_model::cursor.load(std::memory_order_relaxed) == -1);
  return 0;
}
