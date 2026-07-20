#pragma once

#include <atomic>
#include <cstddef>
#include <utility>
#include <vector>

// C++11 兼容的轻量 Optional
template <typename T>
class Optional {
public:
    Optional() : has_value_(false) {}
    Optional(T value) : has_value_(true), value_(std::move(value)) {}

    explicit operator bool() const { return has_value_; }
    bool has_value() const { return has_value_; }

    T& value() { return value_; }
    const T& value() const { return value_; }

    void reset() { has_value_ = false; }

private:
    bool has_value_;
    T value_;
};

// 单生产者单消费者（SPSC）无锁环形队列。
// 线程1->线程2、线程1->线程4 这种固定一进一出模型非常适合用 SPSC。
template <typename T>
class SpscRingBuffer {
public:
    explicit SpscRingBuffer(size_t capacity)
        : capacity_(capacity + 1), buffer_(capacity_) {}

    // 生产者入队。
    // 返回 false 表示队列已满，此时上层可选择丢弃或覆盖。
    bool push(T item) {
        const auto head = head_.value.load(std::memory_order_relaxed);
        const auto next = increment(head);
        if (next == tail_.value.load(std::memory_order_acquire)) {
            return false;
        }
        buffer_[head] = std::move(item);
        head_.value.store(next, std::memory_order_release);
        return true;
    }

    // 消费者出队。
    // 返回空 Optional 表示队列为空。
    Optional<T> pop() {
        const auto tail = tail_.value.load(std::memory_order_relaxed);
        if (tail == head_.value.load(std::memory_order_acquire)) {
            return Optional<T>();
        }
        T item = std::move(buffer_[tail]);
        tail_.value.store(increment(tail), std::memory_order_release);
        return Optional<T>(std::move(item));
    }

    // 只用于监控，不用于强一致业务判断。
    size_t approx_size() const {
        const auto head = head_.value.load(std::memory_order_acquire);
        const auto tail = tail_.value.load(std::memory_order_acquire);
        if (head >= tail) {
            return head - tail;
        }
        return capacity_ - (tail - head);
    }

private:
    size_t increment(size_t i) const { return (i + 1) % capacity_; }

    static constexpr size_t kCacheLineSize = 64;

    const size_t capacity_;
    std::vector<T> buffer_;

    // head_ 和 tail_ 各占独立 cache line，消除伪共享
    // 生产者写 head_，消费者写 tail_，若在同一 cache line
    // 会导致核心间 cache line bouncing，严重降低性能
    struct alignas(kCacheLineSize) {
        std::atomic<size_t> value {0};
    } head_;

    struct alignas(kCacheLineSize) {
        std::atomic<size_t> value {0};
    } tail_;
};

