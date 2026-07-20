#include "dsp_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

#include <pthread.h>

#ifdef __aarch64__
#include <arm_neon.h>
#endif

#include <QMetaObject>

#include "ui_bridge.hpp"

namespace {
constexpr float kPi = 3.14159265358979323846f;
constexpr float kInt32Norm = 1.0f / 2147483648.0f;

size_t floor_pow2(size_t n) {
    size_t p = 1;
    while ((p << 1) <= n) {
        p <<= 1;
    }
    return p;
}

// 1/1 倍频程中心频率 (Hz), 覆盖 31.5Hz ~ 16kHz
struct OctaveBand {
    float center_hz;
    float low_hz;
    float high_hz;
    const char* label;
};

static const OctaveBand kOctaveBands[] = {
    {    31.5f,     22.4f,     44.7f,  "31.5"  },
    {    63.0f,     44.7f,     89.1f,  "63"    },
    {   125.0f,     89.1f,    177.8f,  "125"   },
    {   250.0f,    177.8f,    354.8f,  "250"   },
    {   500.0f,    354.8f,    707.9f,  "500"   },
    {  1000.0f,    707.9f,   1413.0f,  "1k"    },
    {  2000.0f,   1413.0f,   2818.0f,  "2k"    },
    {  4000.0f,   2818.0f,   5623.0f,  "4k"    },
    {  8000.0f,   5623.0f,  11220.0f,  "8k"    },
    { 16000.0f,  11220.0f,  22390.0f,  "16k"   },
};
constexpr size_t kNumOctaveBands = sizeof(kOctaveBands) / sizeof(kOctaveBands[0]);

} // namespace

DspEngineWorker::DspEngineWorker(const AppConfig& config,
                                 SpscRingBuffer<AudioFramePtr>& dsp_queue,
                                 UiBridge* ui_bridge)
    : config_(config), dsp_queue_(dsp_queue), ui_bridge_(ui_bridge) {}

DspEngineWorker::~DspEngineWorker() { stop(); }

void DspEngineWorker::start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    dsp_thread_ = std::thread(&DspEngineWorker::dsp_loop, this);
}

void DspEngineWorker::stop() {
    running_.store(false, std::memory_order_release);
    if (dsp_thread_.joinable()) {
        dsp_thread_.join();
    }
}

void DspEngineWorker::dsp_loop() {
    set_realtime_priority();

    while (running_.load(std::memory_order_acquire)) {
        auto item = dsp_queue_.pop();
        if (!item.has_value()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        const AudioFramePtr& block = item.value();
        if (!block) {
            continue;
        }

        DspUiFrame frame = process_block(*block);
        if (ui_bridge_ == nullptr) {
            continue;
        }

        QMetaObject::invokeMethod(
            ui_bridge_,
            "enqueue_frame",
            Qt::QueuedConnection,
            Q_ARG(DspUiFrame, frame));
    }
}

DspUiFrame DspEngineWorker::process_block(const AudioFrame& block) {
    DspUiFrame frame {};
    frame.sequence = block.sequence;
    frame.timestamp_ns = block.timestamp_us * 1000ULL;

    constexpr size_t channel_count = 1;
    const size_t samples_per_channel = block.samples.size() / channel_count;
    if (samples_per_channel < 2) {
        return frame;
    }

    ensure_workspace(samples_per_channel);

    // ── int32 → float 转换 (NEON 加速) ──────────────────────
    convert_int32_to_float(block.samples.data(), mono_buffer_.data(), samples_per_channel);

    frame.waveform_envelope = build_ui_envelope(mono_buffer_);

    const size_t fft_size = floor_pow2(samples_per_channel);
    frame.spectrum_db = compute_fft_db(mono_buffer_, fft_size);

    // ── 1/1 倍频程分析 ──────────────────────────────────────
    if (fft_size >= 2) {
        compute_octave_bands(fft_size, config_.capture_rate, frame);
    }

    return frame;
}

void DspEngineWorker::ensure_workspace(size_t sample_count) {
    if (mono_buffer_.size() != sample_count) {
        mono_buffer_.assign(sample_count, 0.0f);
    }

    const size_t fft_size = floor_pow2(sample_count);
    if (fft_buffer_.size() != fft_size) {
        fft_buffer_.assign(fft_size, std::complex<float>(0.0f, 0.0f));
    }

    if (window_cache_size_ != fft_size) {
        window_cache_.resize(fft_size);
        if (fft_size > 1) {
            for (size_t i = 0; i < fft_size; ++i) {
                window_cache_[i] =
                    0.5f - 0.5f * std::cos((2.0f * kPi * static_cast<float>(i)) / static_cast<float>(fft_size - 1));
            }
        } else if (fft_size == 1) {
            window_cache_[0] = 1.0f;
        }
        window_cache_size_ = fft_size;
    }
}

// ══════════════════════════════════════════════════════════════
// NEON 加速: int32 → float 归一化
// ══════════════════════════════════════════════════════════════

void DspEngineWorker::convert_int32_to_float(const int32_t* src, float* dst, size_t count) {
#ifdef __aarch64__
    const float32x4_t vnorm = vdupq_n_f32(kInt32Norm);
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        int32x4_t vi = vld1q_s32(src + i);
        float32x4_t vf = vcvtq_f32_s32(vi);
        vf = vmulq_f32(vf, vnorm);
        vst1q_f32(dst + i, vf);
    }
    for (; i < count; ++i) {
        dst[i] = static_cast<float>(src[i]) * kInt32Norm;
    }
#else
    for (size_t i = 0; i < count; ++i) {
        dst[i] = static_cast<float>(src[i]) * kInt32Norm;
    }
#endif
}

// ══════════════════════════════════════════════════════════════
// FFT (Cooley-Tukey radix-2 DIT) — NEON 加速蝶形运算
// ══════════════════════════════════════════════════════════════

std::vector<float> DspEngineWorker::compute_fft_db(const std::vector<float>& samples, size_t fft_size) {
    if (fft_size < 2 || samples.size() < fft_size) {
        return {};
    }

    // 应用 Hann 窗
    for (size_t i = 0; i < fft_size; ++i) {
        fft_buffer_[i] = std::complex<float>(samples[i] * window_cache_[i], 0.0f);
    }

    // 位反转置换
    size_t j = 0;
    for (size_t i = 1; i < fft_size; ++i) {
        size_t bit = fft_size >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            std::swap(fft_buffer_[i], fft_buffer_[j]);
        }
    }

    // 蝶形运算
    for (size_t len = 2; len <= fft_size; len <<= 1) {
        const float ang = -2.0f * kPi / static_cast<float>(len);
        const std::complex<float> wlen(std::cos(ang), std::sin(ang));
        for (size_t i = 0; i < fft_size; i += len) {
            std::complex<float> w(1.0f, 0.0f);
            const size_t half_len = len / 2;
#ifdef __aarch64__
            // NEON: 每次处理 2 个蝶形 (4 个 float = 2 个 complex)
            size_t k = 0;
            for (; k + 1 < half_len; k += 2) {
                // 加载 u0, u1
                float32x2_t u0 = vld1_f32(reinterpret_cast<const float*>(&fft_buffer_[i + k]));
                float32x2_t u1 = vld1_f32(reinterpret_cast<const float*>(&fft_buffer_[i + k + 1]));
                // 加载 v0, v1
                float32x2_t v0 = vld1_f32(reinterpret_cast<const float*>(&fft_buffer_[i + k + half_len]));
                float32x2_t v1 = vld1_f32(reinterpret_cast<const float*>(&fft_buffer_[i + k + 1 + half_len]));

                // w 的实部和虚部
                const float w_re = w.real();
                const float w_im = w.imag();
                const std::complex<float> w2 = w * wlen;
                const float w2_re = w2.real();
                const float w2_im = w2.imag();

                // 复数乘法: v * w = (v_re*w_re - v_im*w_im, v_re*w_im + v_im*w_re)
                // v0 * w
                float32x2_t vw0;
                vw0 = vset_lane_f32(vget_lane_f32(v0, 0) * w_re - vget_lane_f32(v0, 1) * w_im, vw0, 0);
                vw0 = vset_lane_f32(vget_lane_f32(v0, 0) * w_im + vget_lane_f32(v0, 1) * w_re, vw0, 1);
                // v1 * w2
                float32x2_t vw1;
                vw1 = vset_lane_f32(vget_lane_f32(v1, 0) * w2_re - vget_lane_f32(v1, 1) * w2_im, vw1, 0);
                vw1 = vset_lane_f32(vget_lane_f32(v1, 0) * w2_im + vget_lane_f32(v1, 1) * w2_re, vw1, 1);

                // u + v*w, u - v*w
                float32x2_t r0 = vadd_f32(u0, vw0);
                float32x2_t r1 = vsub_f32(u0, vw0);
                float32x2_t r2 = vadd_f32(u1, vw1);
                float32x2_t r3 = vsub_f32(u1, vw1);

                vst1_f32(reinterpret_cast<float*>(&fft_buffer_[i + k]), r0);
                vst1_f32(reinterpret_cast<float*>(&fft_buffer_[i + k + half_len]), r1);
                vst1_f32(reinterpret_cast<float*>(&fft_buffer_[i + k + 1]), r2);
                vst1_f32(reinterpret_cast<float*>(&fft_buffer_[i + k + 1 + half_len]), r3);

                w = w2 * wlen;  // advance by 2
            }
            // 处理剩余
            for (; k < half_len; ++k) {
                const auto u = fft_buffer_[i + k];
                const auto v = fft_buffer_[i + k + half_len] * w;
                fft_buffer_[i + k] = u + v;
                fft_buffer_[i + k + half_len] = u - v;
                w *= wlen;
            }
#else
            for (size_t k = 0; k < half_len; ++k) {
                const auto u = fft_buffer_[i + k];
                const auto v = fft_buffer_[i + k + half_len] * w;
                fft_buffer_[i + k] = u + v;
                fft_buffer_[i + k + half_len] = u - v;
                w *= wlen;
            }
#endif
        }
    }

    // ── 幅度谱 → dB (NEON 加速) ─────────────────────────────
    const size_t half = fft_size / 2;
    std::vector<float> out(half);
    const float norm = 2.0f / static_cast<float>(fft_size);

#ifdef __aarch64__
    const float32x4_t vnorm = vdupq_n_f32(norm);
    const float32x4_t vmin  = vdupq_n_f32(1e-12f);
    const float32x4_t vlogk = vdupq_n_f32(20.0f / std::log(10.0f));  // 20/ln(10) ≈ 8.6859
    size_t i = 0;
    for (; i + 4 <= half; i += 4) {
        // 加载 4 个 complex → 8 个 float
        float32x4_t re_lo = vld1q_f32(reinterpret_cast<const float*>(&fft_buffer_[i]));
        float32x4_t re_hi = vld1q_f32(reinterpret_cast<const float*>(&fft_buffer_[i + 2]));
        // 提取实部和虚部 (交错存储: re0,im0,re1,im1,...)
        float32x4_t re = vtrn1q_f32(re_lo, re_hi);   // re0, re1, re2, re3
        float32x4_t im = vtrn2q_f32(re_lo, re_hi);   // im0, im1, im2, im3

        // |X| = sqrt(re^2 + im^2)
        float32x4_t mag_sq = vmlaq_f32(vmulq_f32(re, re), im, im);
        float32x4_t mag = vsqrtq_f32(mag_sq);
        mag = vmulq_f32(mag, vnorm);
        mag = vmaxq_f32(mag, vmin);

        // dB = 20 * log10(mag) = 20/ln(10) * ln(mag)
        // 使用近似: ln(x) ≈ log10(x) * ln(10), 所以 20*log10(x) = 20/ln(10) * ln(x)
        // 但 NEON 没有 ln 指令，用标量计算
        float tmp[4];
        vst1q_f32(tmp, mag);
        out[i]     = 20.0f * std::log10f(tmp[0]);
        out[i + 1] = 20.0f * std::log10f(tmp[1]);
        out[i + 2] = 20.0f * std::log10f(tmp[2]);
        out[i + 3] = 20.0f * std::log10f(tmp[3]);
    }
    for (; i < half; ++i) {
        float mag = std::abs(fft_buffer_[i]) * norm;
        mag = std::max(mag, 1e-12f);
        out[i] = 20.0f * std::log10f(mag);
    }
#else
    for (size_t i = 0; i < half; ++i) {
        float mag = std::abs(fft_buffer_[i]) * norm;
        mag = std::max(mag, 1e-12f);
        out[i] = 20.0f * std::log10f(mag);
    }
#endif
    return out;
}

// ══════════════════════════════════════════════════════════════
// UI 波形包络 (降采样到 1024 点)
// ══════════════════════════════════════════════════════════════

std::vector<float> DspEngineWorker::build_ui_envelope(const std::vector<float>& samples) const {
    constexpr size_t kUiPoints = 1024;
    if (samples.empty()) {
        return {};
    }

    const size_t step = std::max<size_t>(1, samples.size() / kUiPoints);
    std::vector<float> envelope;
    envelope.reserve((samples.size() + step - 1) / step);
    for (size_t i = 0; i < samples.size(); i += step) {
        const size_t end = std::min(samples.size(), i + step);
        float max_abs = 0.0f;
        for (size_t j = i; j < end; ++j) {
            max_abs = std::max(max_abs, std::fabs(samples[j]));
        }
        envelope.push_back(max_abs);
    }
    return envelope;
}

// ══════════════════════════════════════════════════════════════
// 1/1 倍频程分析
//
// 将 FFT 频谱能量按 ISO 1/1 倍频程带宽聚合，
// 计算每个频带的声压级 (SPL, dB re 20μPa)。
// ══════════════════════════════════════════════════════════════

void DspEngineWorker::compute_octave_bands(size_t fft_size, uint32_t sample_rate, DspUiFrame& frame) const {
    if (fft_buffer_.empty() || fft_size < 2) {
        return;
    }

    const float freq_resolution = static_cast<float>(sample_rate) / static_cast<float>(fft_size);
    const size_t half = fft_size / 2;

    frame.octave_spl_db.resize(kNumOctaveBands);
    frame.octave_labels.resize(kNumOctaveBands);

    for (size_t b = 0; b < kNumOctaveBands; ++b) {
        const float low_bin  = kOctaveBands[b].low_hz / freq_resolution;
        const float high_bin = kOctaveBands[b].high_hz / freq_resolution;

        const size_t bin_start = std::max<size_t>(1, static_cast<size_t>(std::floor(low_bin)));
        const size_t bin_end   = std::min(half, static_cast<size_t>(std::ceil(high_bin)));

        // 累加频带内的功率 (|X[k]|^2)
        float power = 0.0f;
#ifdef __aarch64__
        float32x4_t vpower = vdupq_n_f32(0.0f);
        size_t k = bin_start;
        for (; k + 4 <= bin_end; k += 4) {
            float32x4_t re_lo = vld1q_f32(reinterpret_cast<const float*>(&fft_buffer_[k]));
            float32x4_t re_hi = vld1q_f32(reinterpret_cast<const float*>(&fft_buffer_[k + 2]));
            float32x4_t re = vtrn1q_f32(re_lo, re_hi);
            float32x4_t im = vtrn2q_f32(re_lo, re_hi);
            float32x4_t mag_sq = vmlaq_f32(vmulq_f32(re, re), im, im);
            vpower = vaddq_f32(vpower, mag_sq);
        }
        // 水平求和
        float tmp[4];
        vst1q_f32(tmp, vpower);
        power = tmp[0] + tmp[1] + tmp[2] + tmp[3];
        for (; k < bin_end; ++k) {
            const auto& c = fft_buffer_[k];
            power += c.real() * c.real() + c.imag() * c.imag();
        }
#else
        for (size_t k = bin_start; k < bin_end; ++k) {
            const auto& c = fft_buffer_[k];
            power += c.real() * c.real() + c.imag() * c.imag();
        }
#endif

        // 单边谱功率归一化 (×2/N^2), 转 dB SPL
        const float norm = 2.0f / (static_cast<float>(fft_size) * static_cast<float>(fft_size));
        power *= norm;

        if (power > 1e-20f) {
            frame.octave_spl_db[b] = 10.0f * std::log10f(power / 1e-10f);  // dB re 20μPa (假设满量程=1Pa)
        } else {
            frame.octave_spl_db[b] = -200.0f;
        }

        frame.octave_labels[b] = kOctaveBands[b].label;
    }
}

void DspEngineWorker::set_realtime_priority() const {
    sched_param param {};
    param.sched_priority = 60;
    ::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &param);
}
