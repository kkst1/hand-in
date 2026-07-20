#include "shm_transport.hpp"
#include "types.hpp"

#include <cerrno>
#include <cstddef>
#include <cstring>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

namespace {
constexpr uint32_t kChunkTotalBytes = kChunkSize;  // 64KB per chunk
constexpr size_t kShmCacheLineSize = 64;

// ── ARM64 Cache Maintenance ──────────────────────────────────
// R5F 与 A53 不在同一 cache coherency 域时，必须手动管理 cache。

// dc civac: 按 PoC 无效化 cache line，丢弃 A53 cache 中的旧值，
//          迫使后续 load 从 DDR 重新加载（R5F 写入的新数据）。
inline void invalidate_cache_range(const void* addr, size_t bytes) {
    auto p = reinterpret_cast<uintptr_t>(addr) & ~(kShmCacheLineSize - 1);
    const auto end = reinterpret_cast<uintptr_t>(addr) + bytes;
    for (; p < end; p += kShmCacheLineSize) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    // dsb ish: 等待所有 cache invalidate 操作完成后才允许后续 load
    __asm__ volatile("dsb ish" ::: "memory");
}

// dc cvac: 按 PoC 清理 cache line，将 A53 cache 中的脏数据写回 DDR，
//         使 R5F 能看到 A53 的更新（如 read_idx）。
inline void clean_cache_range(const void* addr, size_t bytes) {
    auto p = reinterpret_cast<uintptr_t>(addr) & ~(kShmCacheLineSize - 1);
    const auto end = reinterpret_cast<uintptr_t>(addr) + bytes;
    for (; p < end; p += kShmCacheLineSize) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    // dsb ish: 等待所有 cache clean 操作完成后才允许后续 store
    __asm__ volatile("dsb ish" ::: "memory");
}
} // namespace

SharedMemoryTransport::SharedMemoryTransport(const AppConfig& config,
                                             SpscRingBuffer<AudioFramePtr>& ingress_queue,
                                             ChunkReleaseFunc release_func)
    : config_(config), ingress_queue_(ingress_queue), release_func_(std::move(release_func)) {}

SharedMemoryTransport::~SharedMemoryTransport() { stop(); }

bool SharedMemoryTransport::initialize() {
    close_resources();

    // 打开 rpmsg 通知通道 (非阻塞, 用于 poll 唤醒)
    rpmsg_fd_ = ::open(config_.rpmsg_device.c_str(), O_RDONLY | O_NONBLOCK);
    if (rpmsg_fd_ < 0) {
        // rpmsg 不可用时降级为纯轮询模式
        rpmsg_fd_ = -1;
    }

    shm_fd_ = ::open(config_.shm_device.c_str(), O_RDONLY);
    if (shm_fd_ < 0) {
        close_resources();
        return false;
    }

    const long page_size = ::sysconf(_SC_PAGESIZE);
    if (page_size <= 0) {
        close_resources();
        return false;
    }

    const uint64_t page_mask = static_cast<uint64_t>(page_size - 1);
    const uint64_t map_offset = config_.shm_base & ~page_mask;
    const size_t delta = static_cast<size_t>(config_.shm_base - map_offset);

    // 总映射大小 = chunks[16] + ShmCtrl
    const size_t shm_total = kNumChunks * kChunkTotalBytes + sizeof(ShmCtrl);
    mapped_shm_size_ = shm_total + delta;

    mapped_shm_ptr_ = ::mmap(nullptr,
                             mapped_shm_size_,
                             PROT_READ,
                             MAP_SHARED,
                             shm_fd_,
                             static_cast<off_t>(map_offset));
    if (mapped_shm_ptr_ == MAP_FAILED) {
        mapped_shm_ptr_ = nullptr;
        mapped_shm_size_ = 0;
        close_resources();
        return false;
    }

    const uint8_t* base = reinterpret_cast<const uint8_t*>(mapped_shm_ptr_) + delta;
    chunks_ = const_cast<ChunkData*>(reinterpret_cast<const ChunkData*>(base));
    ctrl_   = const_cast<ShmCtrl*>(reinterpret_cast<const ShmCtrl*>(base + kNumChunks * kChunkTotalBytes));

    invalidate_cache_range(ctrl_, kShmCacheLineSize);
    next_read_idx_ = ctrl_->read_idx;

    outstanding_frames_ = std::make_shared<std::atomic<uint32_t>>(0);

    // 如果外部没有提供 release 回调，使用内部默认实现
    // 捕获 ctrl 原始指针而非 this，避免悬垂指针（stop() 保证 munmap 在计数归零后执行）
    if (!release_func_) {
        auto* ctrl = ctrl_;
        release_func_ = [ctrl](uint32_t idx) {
            if (ctrl && idx < kNumChunks) {
                std::atomic_thread_fence(std::memory_order_release);
                ctrl->filled[idx] = 0;
                ctrl->read_idx = (idx + 1) % kNumChunks;
                clean_cache_range(ctrl, kShmCacheLineSize);
            }
        };
    }
    return true;
}

void SharedMemoryTransport::start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    ingest_thread_ = std::thread(&SharedMemoryTransport::ingest_loop, this);
}

void SharedMemoryTransport::stop() {
    running_.store(false, std::memory_order_release);
    if (ingest_thread_.joinable()) {
        ingest_thread_.join();
    }
    // 等待所有下游持有的 AudioFramePtr 释放，确保 mmap 内存安全
    while (outstanding_frames_ && outstanding_frames_->load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
    }
    close_resources();
}

SharedMemoryTransport::Stats SharedMemoryTransport::stats() const {
    Stats s {};
    s.chunks_received = chunks_received_.load(std::memory_order_relaxed);
    s.dropped_for_ingress_queue_full = dropped_for_ingress_queue_full_.load(std::memory_order_relaxed);
    s.seq_break = seq_break_.load(std::memory_order_relaxed);
    return s;
}

void SharedMemoryTransport::ingest_loop() {
    set_realtime_priority();

    // pollfd: rpmsg 通知通道 (可选)
    pollfd pfd {};
    pfd.fd = rpmsg_fd_;
    pfd.events = POLLIN;
    const bool has_rpmsg = (rpmsg_fd_ >= 0);

    while (running_.load(std::memory_order_acquire)) {
        // ── 事件驱动: poll rpmsg 通知 ──────────────────────
        // R5F 每填满一个 chunk 后通过 mailbox 发送 rpmsg 通知，
        // poll 在此阻塞等待，避免空转浪费 CPU。
        // 超时 100ms 兜底: 即使 rpmsg 通知丢失，也能通过轮询捡到数据。
        if (has_rpmsg) {
            const int ret = ::poll(&pfd, 1, 100);
            if (ret < 0) {
                if (errno == EINTR) continue;
                break;  // fd 错误，退出
            }
            // 消费 rpmsg 通知 (读空即可，实际数据在共享内存)
            if (ret > 0 && (pfd.revents & POLLIN)) {
                uint8_t dummy[64];
                while (::read(rpmsg_fd_, dummy, sizeof(dummy)) > 0) {}
            }
        }

        // ── 检查共享内存 filled[] 标志 ────────────────────
        uint32_t chunk_idx = 0;
        while (poll_chunk(chunk_idx)) {
            auto frame = build_frame(chunk_idx);
            if (!frame) {
                continue;
            }

            // 序列号连续性检查
            if (have_last_seqnum_) {
                if (frame->sequence != last_seqnum_ + 1) {
                    seq_break_.fetch_add(1, std::memory_order_relaxed);
                }
            }
            last_seqnum_ = frame->sequence;
            have_last_seqnum_ = true;

            chunks_received_.fetch_add(1, std::memory_order_relaxed);

            if (!ingress_queue_.push(std::move(frame))) {
                dropped_for_ingress_queue_full_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        // 无 rpmsg 时降级为短轮询
        if (!has_rpmsg) {
            usleep(1000);  // 1ms
        }
    }
}

bool SharedMemoryTransport::poll_chunk(uint32_t& out_idx) {
    // 无效化 filled[] 所在 cache line，确保读到 R5F 的最新写入
    invalidate_cache_range(const_cast<const uint8_t*>(ctrl_->filled), sizeof(ctrl_->filled));

    // 从上次读取位置开始，查找已填充的 chunk
    for (uint32_t i = 0; i < kNumChunks; ++i) {
        const uint32_t idx = (next_read_idx_ + i) % kNumChunks;
        if (ctrl_->filled[idx] != 0) {
            std::atomic_thread_fence(std::memory_order_acquire);
            out_idx = idx;
            next_read_idx_ = (idx + 1) % kNumChunks;
            return true;
        }
    }
    return false;
}

AudioFramePtr SharedMemoryTransport::build_frame(uint32_t chunk_idx) {
    ChunkData& chunk = chunks_[chunk_idx];

    // 无效化 chunk header 的 cache line，确保读到 R5F 写入的 seqnum/sample_count 等
    invalidate_cache_range(&chunk.header, sizeof(ChunkHeader));

    const ChunkHeader& hdr = chunk.header;
    if (hdr.sample_count == 0) {
        return nullptr;
    }

    // 无效化 samples 区域的 cache lines，确保读到 R5F 写入的采样数据
    invalidate_cache_range(chunk.samples, hdr.sample_count * sizeof(int32_t));

    // 零拷贝: SampleView 直接指向共享内存中的 chunk samples
    auto frame = std::make_shared<AudioFrame>();
    frame->sequence    = hdr.seqnum;
    frame->timestamp_us = hdr.timestamp_us;
    frame->chunk_idx   = chunk_idx;
    SampleView samples;
    samples.data = chunk.samples;
    samples.count = hdr.sample_count;
    frame->samples = samples;
  
    // shared_ptr 析构时调用 release 回归 chunk
    outstanding_frames_->fetch_add(1, std::memory_order_relaxed);
    uint32_t idx = chunk_idx;
    ChunkReleaseFunc release = release_func_;
    auto counter = outstanding_frames_;
    return AudioFramePtr(frame.get(), [release, idx, counter](const AudioFrame*) {
        if (release) {
            release(idx);
        }
        counter->fetch_sub(1, std::memory_order_release);
    });
}

void SharedMemoryTransport::release_chunk(uint32_t chunk_idx) {
    if (ctrl_ && chunk_idx < kNumChunks) {
        std::atomic_thread_fence(std::memory_order_release);
        ctrl_->filled[chunk_idx] = 0;
        ctrl_->read_idx = (chunk_idx + 1) % kNumChunks;
        // 清理 cache line，将 A53 的写入刷回 DDR，使 R5F 可见
        // ShmCtrl 头部 (write_idx ~ filled[]) 在同一 cache line 内
        clean_cache_range(ctrl_, kShmCacheLineSize);
    }
}

void SharedMemoryTransport::set_realtime_priority() const {
    sched_param param {};
    param.sched_priority = 80;
    ::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &param);
}

void SharedMemoryTransport::close_resources() {
    chunks_ = nullptr;
    ctrl_ = nullptr;

    if (mapped_shm_ptr_ != nullptr) {
        ::munmap(mapped_shm_ptr_, mapped_shm_size_);
        mapped_shm_ptr_ = nullptr;
        mapped_shm_size_ = 0;
    }

    if (shm_fd_ >= 0) {
        ::close(shm_fd_);
        shm_fd_ = -1;
    }

    if (rpmsg_fd_ >= 0) {
        ::close(rpmsg_fd_);
        rpmsg_fd_ = -1;
    }
}
