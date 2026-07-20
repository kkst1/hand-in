#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <thread>

#include "lockfree_ring_buffer.hpp"
#include "types.hpp"

class SharedMemoryTransport {
public:
    SharedMemoryTransport(const AppConfig& config,
                          SpscRingBuffer<AudioFramePtr>& ingress_queue,
                          ChunkReleaseFunc release_func = nullptr);
    ~SharedMemoryTransport();

    bool initialize();
    void start();
    void stop();

    struct Stats {
        uint64_t chunks_received = 0;
        uint64_t dropped_for_ingress_queue_full = 0;
        uint64_t seq_break = 0;
    };

    Stats stats() const;

private:
    void ingest_loop();
    bool poll_chunk(uint32_t& out_idx);
    AudioFramePtr build_frame(uint32_t chunk_idx);
    void release_chunk(uint32_t chunk_idx);
    void set_realtime_priority() const;
    void close_resources();

private:
    AppConfig config_;
    SpscRingBuffer<AudioFramePtr>& ingress_queue_;
    ChunkReleaseFunc release_func_;

    int rpmsg_fd_ = -1;     // /dev/rpmsg0 通知通道
    int shm_fd_ = -1;       // /dev/mem 数据通道
    void* mapped_shm_ptr_ = nullptr;
    size_t mapped_shm_size_ = 0;

    ChunkData* chunks_ = nullptr;
    ShmCtrl* ctrl_ = nullptr;

    std::atomic<bool> running_ {false};
    std::shared_ptr<std::atomic<uint32_t>> outstanding_frames_;
    std::thread ingest_thread_;

    uint32_t next_read_idx_ = 0;
    uint32_t last_seqnum_ = 0;
    bool have_last_seqnum_ = false;

    mutable std::atomic<uint64_t> chunks_received_ {0};
    mutable std::atomic<uint64_t> dropped_for_ingress_queue_full_ {0};
    mutable std::atomic<uint64_t> seq_break_ {0};
};
