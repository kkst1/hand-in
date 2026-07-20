#include "frame_dispatcher.hpp"

#include <chrono>
#include <thread>
#include <unistd.h>

FrameDispatcher::FrameDispatcher(SpscRingBuffer<AudioFramePtr>& ingress_queue,
                                 SpscRingBuffer<AudioFramePtr>& dsp_queue,
                                 SpscRingBuffer<AudioFramePtr>& persist_queue)
    : ingress_queue_(ingress_queue), dsp_queue_(dsp_queue), persist_queue_(persist_queue) {}

FrameDispatcher::~FrameDispatcher() { stop(); }

void FrameDispatcher::start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    dispatch_thread_ = std::thread(&FrameDispatcher::dispatch_loop, this);
}

void FrameDispatcher::stop() {
    running_.store(false, std::memory_order_release);
    if (dispatch_thread_.joinable()) {
        dispatch_thread_.join();
    }
}

FrameDispatcher::Stats FrameDispatcher::stats() const {
    Stats s {};
    s.dispatched_frames = dispatched_frames_.load(std::memory_order_relaxed);
    s.dropped_for_dsp_queue_full = dropped_for_dsp_queue_full_.load(std::memory_order_relaxed);
    s.dropped_for_persist_queue_full = dropped_for_persist_queue_full_.load(std::memory_order_relaxed);
    return s;
}

void FrameDispatcher::dispatch_loop() {
    // 退避轮询参数: yield -> usleep(100μs) -> usleep(1000μs)
    static constexpr int kYieldThreshold = 10;
    static constexpr int kShortSleepThreshold = 30;
    int empty_count = 0;

    while (running_.load(std::memory_order_acquire) || ingress_queue_.approx_size() > 0) {
        auto item = ingress_queue_.pop();
        if (!item.has_value()) {
            if (empty_count < kYieldThreshold) {
                std::this_thread::yield();
            } else if (empty_count < kShortSleepThreshold) {
                usleep(100);
            } else {
                usleep(1000);
            }
            ++empty_count;
            continue;
        }
        empty_count = 0;

        AudioFramePtr& frame = item.value();
        if (!frame) {
            continue;
        }

        // 第一个队列: 拷贝 shared_ptr（1次原子递增）
        if (!dsp_queue_.push(frame)) {
            dropped_for_dsp_queue_full_.fetch_add(1, std::memory_order_relaxed);
        }
        // 第二个队列: 移动 shared_ptr（避免第2次原子递增）
        if (!persist_queue_.push(std::move(frame))) {
            dropped_for_persist_queue_full_.fetch_add(1, std::memory_order_relaxed);
        }
        dispatched_frames_.fetch_add(1, std::memory_order_relaxed);
    }
}
