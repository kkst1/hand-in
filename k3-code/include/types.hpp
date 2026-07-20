#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

/* ══════════════════════════════════════════════════════════════
 * Chunk 共享内存结构
 *
 * R5F 将采样数据写入 16 个 64KB 的 chunk，组成环形缓冲。
 * A53 通过检查 filled[idx] 标志获取数据，零拷贝读取。
 * ══════════════════════════════════════════════════════════════ */

static constexpr uint32_t kChunkSize      = 64 * 1024;     // 每个 chunk 64KB
static constexpr uint32_t kSampleBytes    = 4;             // 32-bit ADC
static constexpr uint32_t kNumChunks      = 16;            // 环形缓冲 chunk 数
static constexpr uint32_t kCacheLineSize  = 64;

// chunk 头部 — 64 字节，刚好一个 cache line
struct __attribute__((aligned(64))) ChunkHeader {
    uint32_t seqnum        = 0;       // 序列号，单调递增
    uint32_t timestamp_us  = 0;       // R5F 时间戳 (微秒)
    uint16_t sample_count  = 0;       // 本 chunk 有效采样数
    uint16_t flags         = 0;       // 标志位
    uint32_t checksum      = 0;       // 校验和
    uint8_t  reserved[48] = {};       // 填充至 64 字节
};

static constexpr uint16_t kChunkFlagOk        = 0x0000;
static constexpr uint16_t kChunkFlagOverload  = 0x0001;
static constexpr uint16_t kChunkFlagSeqBreak  = 0x0002;

// 最大可用采样数 = (64KB - 64B) / 4 = 16368
static constexpr uint32_t kChunkMaxSamples =
    (kChunkSize - sizeof(ChunkHeader)) / kSampleBytes;

// 完整 chunk 数据块
struct __attribute__((aligned(64))) ChunkData {
    ChunkHeader header;
    int32_t     samples[kChunkMaxSamples];
};

// 共享内存控制块 — 位于 chunk 区域之后
struct __attribute__((aligned(64))) ShmCtrl {
    volatile uint32_t write_idx     = 0;    // R5F: 下一个写入位置
    volatile uint32_t read_idx      = 0;    // A53: 下一个读取位置
    volatile uint32_t total_written = 0;    // 累计写入
    volatile uint32_t total_read    = 0;    // 累计读取
    volatile uint32_t error_count   = 0;    // 错误计数
    volatile uint8_t  filled[kNumChunks] = {}; // 每个 chunk 的填充状态
};

/* ══════════════════════════════════════════════════════════════
 * 音频帧 — 下游消费的数据单元
 * ══════════════════════════════════════════════════════════════ */

struct SampleView {
    const int32_t* data = nullptr;
    size_t count = 0;

    const int32_t* begin() const noexcept { return data; }
    const int32_t* end() const noexcept { return data + count; }
    const int32_t& operator[](size_t index) const noexcept { return data[index]; }
    size_t size() const noexcept { return count; }
    bool empty() const noexcept { return count == 0; }
};

struct AudioFrame {
    uint32_t sequence    = 0;       // 来自 ChunkHeader::seqnum
    uint32_t timestamp_us = 0;      // 来自 ChunkHeader::timestamp_us
    uint32_t chunk_idx   = 0;       // chunk 在环中的索引 (用于释放)
    SampleView samples   = {};      // 零拷贝视图，指向共享内存
};

using AudioFramePtr = std::shared_ptr<const AudioFrame>;

// chunk 释放回调类型
using ChunkReleaseFunc = std::function<void(uint32_t chunk_idx)>;

struct DspUiFrame {
    uint32_t sequence = 0;
    uint64_t timestamp_ns = 0;
    std::vector<float> waveform_envelope;
    std::vector<float> spectrum_db;
    std::vector<float> octave_spl_db;   // 1/1 倍频程 SPL (dB)
    std::vector<std::string> octave_labels;  // 倍频程标签 ("31.5", "63", ...)
};

/* ══════════════════════════════════════════════════════════════
 * 应用配置
 * ══════════════════════════════════════════════════════════════ */

struct AppConfig {
    std::string rpmsg_device = "/dev/rpmsg0";
    std::string shm_device   = "/dev/mem";
    uint64_t shm_base        = 0xA0000000;
    size_t shm_size          = 16 * 1024 * 1024;
    size_t ring_capacity     = 128;
    size_t samples_per_block = 4096;
    uint32_t capture_rate    = 512000;
    std::string persist_path = "/tmp/k3_capture.raw";
    size_t persist_flush_bytes = 4 * 1024 * 1024;
    bool persist_fsync_on_flush = false;
    size_t ingress_capacity  = 128;
    std::string alsa_device  = "hw:0,0";
    uint32_t playback_rate   = 48000;
    uint32_t playback_channels = 1;
};
