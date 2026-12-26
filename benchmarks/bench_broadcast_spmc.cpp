// BroadcastSPMC throughput: one producer publishes N messages; each of S subscribers
// receives every message (broadcast fan-out).  Also measures the single-thread
// publish+consume round trip.
#include <ckit/broadcast_spmc/broadcast_spmc.hpp>

#include <atomic>
#include <cstddef>
#include <thread>
#include <vector>

#include "bench_util.hpp"

namespace {

constexpr int kCapacity = 4096;
constexpr int kWarmupPerProducer = 50000;
constexpr int kPerProducer = 1000000;

template <int Subscribers>
void run_case(const char* name, std::size_t ack_batch) {
  using Q = ob::BroadcastSPMC<int, 8>;
  bool ok = true;

  auto round = [&](int n) {
    Q queue(kCapacity);
    std::vector<Q::Subscriber> subscribers;
    subscribers.reserve(Subscribers);
    for (int i = 0; i < Subscribers; ++i) subscribers.push_back(queue.subscribe());

    std::vector<std::thread> consumers;
    for (int i = 0; i < Subscribers; ++i) {
      consumers.emplace_back([&, i] {
        Q::Subscriber& s = subscribers[static_cast<std::size_t>(i)];
        int expect = 0;
        while (!s.is_closed_and_drained()) {
          const std::size_t got = s.consume_all(
              [&](const int& v) {
                if (v != expect) ok = false;
                ++expect;
              },
              ack_batch);
          if (got == 0) std::this_thread::yield();
        }
        if (expect != n) ok = false;
      });
    }

    std::thread producer([&] {
      for (int i = 0; i < n; ++i) {
        while (!queue.try_publish(i)) std::this_thread::yield();
      }
      queue.close();
    });

    producer.join();
    for (auto& t : consumers) t.join();
  };

  round(kWarmupPerProducer);
  const auto start = bench::now_ns();
  round(kPerProducer);
  const auto elapsed = bench::now_ns() - start;

  bench::report(name, kPerProducer, static_cast<double>(elapsed));
  bench::report("  delivery across all subscribers", kPerProducer * Subscribers,
                static_cast<double>(elapsed));
  if (!ok) std::printf("  [MISMATCH] subscriber saw wrong values\n");
}

void run_single_thread() {
  using Q = ob::BroadcastSPMC<int, 8>;
  constexpr int kOps = 1000000;

  auto round = [](int n) {
    Q queue(kCapacity);
    auto s = queue.subscribe();
    int expect = 0;
    for (int i = 0; i < n; ++i) {
      while (!queue.try_publish(i)) {
      }
      s.consume_all([&](const int& v) {
        if (v != expect) std::printf("  mismatch\n");
        ++expect;
      });
    }
  };

  round(kWarmupPerProducer);
  const auto start = bench::now_ns();
  round(kOps);
  const auto elapsed = bench::now_ns() - start;
  bench::report("BroadcastSPMC single-thread publish+consume (cap 4096)", kOps,
                static_cast<double>(elapsed));
}

}  // namespace

int main() {
  bench::header("BroadcastSPMC broadcast SPMC (1 producer, capacity 4096)");

  run_case<1>("broadcast_spmc 1P/1S cap 4096 ack_batch=0", 0);
  run_case<1>("broadcast_spmc 1P/1S cap 4096 ack_batch=64", 64);
  run_case<2>("broadcast_spmc 1P/2S cap 4096 ack_batch=0", 0);
  run_case<2>("broadcast_spmc 1P/2S cap 4096 ack_batch=64", 64);
  run_case<4>("broadcast_spmc 1P/4S cap 4096 ack_batch=0", 0);
  run_case<4>("broadcast_spmc 1P/4S cap 4096 ack_batch=64", 64);

  run_single_thread();
  return 0;
}
