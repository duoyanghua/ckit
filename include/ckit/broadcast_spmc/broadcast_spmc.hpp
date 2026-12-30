// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <cassert>
#include <bit>




// Disruptor 独立游标广播型 SPMC（似乎 Disruptor 还有别的实现重名但是不同）：
// - 有符号 int64_t 游标，单调索引 映射到 有界数组：-1 表示空闲/已注销，>= 0 表示该消费者下一条待读逻辑序号，
// - 每个消费者独占一条 64B 缓存行，消费者间零争抢
// - 生产者仅在追尾冷路径重扫游标，通过冷路径 Dekker seq_cst 屏障保证中途动态订阅无覆写竞态
// - RAII Subscriber 析构自动写回 -1 注销，防止消费者退出卡死生产者


namespace ob {

template <typename T, size_t MaxConsumers = 8, class Allocator = std::allocator<T>>
class BroadcastSPMC : private Allocator {
    static_assert(std::is_nothrow_destructible_v<T>);
    static_assert(MaxConsumers >= 1, "MaxConsumers must be >= 1");

    static constexpr size_t kCacheLine = 64;
    static constexpr int64_t kInactive = -1;

    struct alignas(kCacheLine) ConsumerCursor {
        std::atomic<int64_t> seq{kInactive};
    };

private:
    // 数组长度 2^n，掩码 替代 取模，
    size_t mask_ = 0;
    T* slots_;
    // 索引单调无界 映射到 有界环形数组，
    alignas(kCacheLine) std::atomic<int64_t> write_seq_{0};
    int64_t to_destroy{0};
    int64_t cached_min_read_seq_{0};

    alignas(kCacheLine) std::atomic<bool> closed_{false};

    std::array<ConsumerCursor, MaxConsumers> cursors_{};

private:

    // 传入当前的 写者索引 的值，更新 cached_min_read_seq_ 并返回值，
    // 即使动态订阅导致 cached_min_read_seq_ 暂时回退，也不会双重析构或覆写活对象：
    // to_destroy 单调不减，每次更新 cached_min_read_seq_ 后都会立刻推进到 max(to_destroy, cached_min_read_seq_)，
    // 因此全程恒有 cached_min_read_seq_ <= to_destroy <= write_seq_
    int64_t refresh_min_read_seq(int64_t w) noexcept {
        // 与 subscribe() 中的 seq_cst 屏障配对（Dekker 模式），保证动态订阅不丢失同步
        std::atomic_thread_fence(std::memory_order_seq_cst);
        int64_t min_seq = w;
        for (size_t i = 0; i < MaxConsumers; ++i) {
            int64_t r = cursors_[i].seq.load(std::memory_order_acquire);
            if (r >= 0 && r < min_seq) min_seq = r;
        }
        cached_min_read_seq_ = min_seq;
        if constexpr(!std::is_trivially_destructible_v<T>) {
            while(to_destroy < cached_min_read_seq_) {
                slots_[static_cast<size_t>(to_destroy) & mask_].~T();
                to_destroy++;
            }
        }
        return min_seq;
    }

    void unsubscribe(int id) noexcept {
        if (id >= 0 && static_cast<size_t>(id) < MaxConsumers) {
            cursors_[static_cast<size_t>(id)].seq.store(kInactive, std::memory_order_release);
        }
    }

public:
    class Subscriber {
        BroadcastSPMC* q_ = nullptr;
        int id_ = -1;
        int64_t local_read_ = 0;    // 消费者写了cursors_数组自己的索引，就知道了自己的消费者索引值，

        friend class BroadcastSPMC;
        Subscriber(BroadcastSPMC* q, int id, int64_t start_seq) noexcept
            : q_(q), id_(id), local_read_(start_seq) {}
    public:
        Subscriber() = default;
        Subscriber(const Subscriber&) = delete;
        Subscriber& operator=(const Subscriber&) = delete;

        Subscriber(Subscriber&& other) noexcept
            : q_(other.q_), id_(other.id_), local_read_(other.local_read_) {
            other.q_ = nullptr;
            other.id_ = -1;
        }
        Subscriber& operator=(Subscriber&& other) noexcept {
            if (this != &other) {
                reset();
                q_ = other.q_;
                id_ = other.id_;
                local_read_ = other.local_read_;
                other.q_ = nullptr;
                other.id_ = -1;
            }
            return *this;
        }

        ~Subscriber() { reset(); }

        void reset() noexcept {
            if (q_) {
                q_->unsubscribe(id_);
                q_ = nullptr;
                id_ = -1;
            }
        }

        // 消费全部已发布快照：
        // - ack_batch == 0（默认）：本批结束统一 release 写回 1 次游标，最小化共享缓存行写流量
        // - ack_batch > 0（如 64~256）：每消费 ack_batch 条提前 release 写回一次，降低小环反压阻塞
        template <typename Fn>
        size_t consume_all(Fn&& fn, size_t ack_batch = 0) {
            const int64_t w = q_->write_seq_.load(std::memory_order_acquire);
            const int64_t avail = w - local_read_;
            if (avail <= 0) {
                return 0;
            }
            if (ack_batch == 0 || static_cast<size_t>(avail) <= ack_batch) {
                for (int64_t s = local_read_; s < w; ++s) {
                    fn(static_cast<const T&>(q_->slots_[static_cast<size_t>(s) & q_->mask_]));
                }
                local_read_ = w;
                q_->cursors_[static_cast<size_t>(id_)].seq.store(local_read_, std::memory_order_release);
                return static_cast<size_t>(avail);
            }
            const int64_t batch = static_cast<int64_t>(ack_batch);
            int64_t cur = local_read_;
            while (cur < w) {
                const int64_t next = (w - cur < batch) ? w : (cur + batch);
                for (int64_t s = cur; s < next; ++s) {
                    fn(static_cast<const T&>(q_->slots_[static_cast<size_t>(s) & q_->mask_]));
                }
                cur = next;
                local_read_ = cur;
                q_->cursors_[static_cast<size_t>(id_)].seq.store(local_read_, std::memory_order_release);
            }
            return static_cast<size_t>(avail);
        }

        bool is_closed_and_drained() const noexcept {
            return q_->closed_.load(std::memory_order_acquire) &&
                   local_read_ >= q_->write_seq_.load(std::memory_order_acquire);
        }

        explicit operator bool() const noexcept { return q_ != nullptr; }
    };

public:
    explicit BroadcastSPMC(size_t capacity = 65536, const Allocator & Alloc = Allocator())
        : Allocator{Alloc}, mask_(std::bit_ceil(capacity) - 1) {
            slots_ = std::allocator_traits<Allocator>::allocate(static_cast<Allocator&>(*this), mask_ + 1);
            assert(reinterpret_cast<size_t>(slots_) % alignof(T) == 0);
        }

    BroadcastSPMC(const BroadcastSPMC&) = delete;
    BroadcastSPMC& operator=(const BroadcastSPMC&) = delete;

    ~BroadcastSPMC() {
        if constexpr(!std::is_trivially_destructible_v<T>) {
            int64_t w = write_seq_.load(std::memory_order_relaxed);
            for (int64_t i = to_destroy; i < w; ++i) slots_[static_cast<size_t>(i) & mask_].~T();
        }
        std::allocator_traits<Allocator>::deallocate(static_cast<Allocator&>(*this),slots_ , mask_ + 1);
    }

public:
    Subscriber subscribe() noexcept {
        for (size_t i = 0; i < MaxConsumers; ++i) {
            if (cursors_[i].seq.load(std::memory_order_relaxed) != kInactive) continue;
            int64_t expected = kInactive;
            int64_t w1 = write_seq_.load(std::memory_order_relaxed);
            // cas成功序可以是 acquire 即可，成功路径跟着 seq_cst fence，甚至fence提供acquire
            if (cursors_[i].seq.compare_exchange_strong(
                    expected, w1, std::memory_order_acquire, std::memory_order_relaxed)) {
                std::atomic_thread_fence(std::memory_order_seq_cst);
                // relaxed读即可，消费函数 consume_all 会建立同步，
                int64_t w2 = write_seq_.load(std::memory_order_relaxed);
                if (w2 != w1) {
                    // release才不会切断链，但fence已经提供release，
                    cursors_[i].seq.store(w2, std::memory_order_release);
                }
                return Subscriber(this, static_cast<int>(i), w2);
            }
        }
        return Subscriber{};
    }

    template<class... Args>
    bool try_publish(Args&&... args) noexcept {
        static_assert(std::is_nothrow_constructible_v<T, Args &&...>);
        const int64_t w = write_seq_.load(std::memory_order_relaxed);
        if (w - cached_min_read_seq_ >= static_cast<int64_t>(mask_ + 1)) {
            if (w - refresh_min_read_seq(w) >= static_cast<int64_t>(mask_ + 1)) {
                return false;
            }
        }
        ::new (slots_ + (static_cast<size_t>(w) & mask_)) T(std::forward<Args>(args)...);
        write_seq_.store(w + 1, std::memory_order_release);
        return true;
    }

    void close() noexcept {
        closed_.store(true, std::memory_order_release);
    }

    size_t capacity() const noexcept { return mask_ + 1; }
};

} // namespace ob
