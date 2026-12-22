// ym_audio_dsp.hpp -- Self-contained ITU-R BS.1770-4 real-time LUFS normalizer,
// soft limiter, and onset-autocorrelation BPM estimator for streaming radio audio.
// Header-only, zero game or OS dependencies (directly unit-testable).
// Loudness & tempo concepts inspired by Yuskay0/VK-Music-GTA-VI (MIT).
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace ym {

inline constexpr double kPi = 3.14159265358979323846;

// Global live DSP configuration & published tempo state (lock-free atomics).
inline std::atomic<bool> g_live_lufs_enabled{true};
inline std::atomic<float> g_live_lufs_target{-14.0f}; // -23.0 .. -6.0 LUFS
inline std::atomic<bool> g_live_bpm_enabled{true};
inline std::atomic<float> g_live_bpm{0.0f};           // 0 = not locked yet, else 60..180
inline std::atomic<double> g_live_beat_at_s{0.0};     // beat timestamp on monotonic clock (s)
inline std::atomic<uint64_t> g_track_epoch{0};        // incremented on track change

inline void dsp_set_lufs(bool enabled, float target_lufs) {
    g_live_lufs_enabled.store(enabled, std::memory_order_relaxed);
    g_live_lufs_target.store(std::clamp(target_lufs, -23.0f, -6.0f), std::memory_order_relaxed);
}

inline void dsp_set_bpm_enabled(bool enabled) {
    g_live_bpm_enabled.store(enabled, std::memory_order_relaxed);
}

inline void dsp_notify_track_change() {
    g_track_epoch.fetch_add(1, std::memory_order_relaxed);
}

inline float live_bpm_value() {
    return g_live_bpm.load(std::memory_order_relaxed);
}

inline double live_beat_at_s() {
    return g_live_beat_at_s.load(std::memory_order_relaxed);
}

inline float soft_limit(float x) {
    if (!std::isfinite(x)) return 0.0f;
    constexpr float kKnee = 0.85f;
    constexpr float kCeiling = 0.985f;
    constexpr float kHeadroom = kCeiling - kKnee;
    const float a = std::fabs(x);
    if (a <= kKnee) return x;
    return std::copysign(kKnee + kHeadroom * std::tanh((a - kKnee) / kHeadroom), x);
}

// ITU-R BS.1770-4 K-weighted loudness normalizer + soft limiter.
class LiveLufsNormalizer {
public:
    void reset(unsigned sample_rate = 48000) {
        if (sample_rate < 8000) sample_rate = 48000;
        rate_ = sample_rate;
        design_k_weighting(static_cast<double>(sample_rate));
        sub_len_ = std::max<size_t>(1, sample_rate / 10); // 100 ms sub-blocks
        reset_meter();
        gain_ = 1.0;
        last_lufs_ = -200.0;
    }

    void reset_meter() {
        sub_fill_ = 0;
        sub_sum_ = 0.0;
        subs_seen_ = 0;
        last_subs_.fill(0.0);
        block_head_ = 0;
        block_count_ = 0;
    }

    void set_target_lufs(double target_lufs) {
        target_lufs_ = std::clamp(target_lufs, -23.0, -6.0);
    }

    double current_lufs() const { return last_lufs_; }
    double current_gain() const { return gain_; }

    // Measure K-weighted loudness on normalized stereo float frames (L, R interleaved),
    // update smooth gain towards target_lufs_, and write soft-limited stereo samples.
    // input_scale converts raw input samples to nominal full-scale [-1, 1] before metering.
    void process_to_int16(const float* in_lr, size_t frames, float input_scale,
                          float extra_boost, float fade_in, int16_t* out_lr) {
        if (!frames || !in_lr || !out_lr) return;
        if (rate_ == 0) reset(48000);

        for (size_t i = 0; i < frames; ++i) {
            const float raw_l = std::isfinite(in_lr[2 * i]) ? in_lr[2 * i] * input_scale : 0.0f;
            const float raw_r = std::isfinite(in_lr[2 * i + 1]) ? in_lr[2 * i + 1] * input_scale : 0.0f;

            const double kl = hp_.run(shelf_.run(raw_l, 0), 0);
            const double kr = hp_.run(shelf_.run(raw_r, 1), 1);
            sub_sum_ += kl * kl + kr * kr;
            if (++sub_fill_ >= sub_len_) {
                push_subblock(sub_sum_ / static_cast<double>(sub_len_));
                sub_sum_ = 0.0;
                sub_fill_ = 0;
            }
        }

        const double measured = gated_lufs();
        if (measured > -65.0) {
            last_lufs_ = measured;
            const double delta_db = std::clamp(target_lufs_ - measured, -18.0, 18.0);
            const double want_gain = std::pow(10.0, delta_db / 20.0);
            const double dt = static_cast<double>(frames) / static_cast<double>(rate_);
            // Faster attenuation on sudden loud tracks, gentler rise on quiet passages.
            const double tau = (want_gain < gain_) ? 0.35 : 1.5;
            const double alpha = 1.0 - std::exp(-dt / tau);
            gain_ += (want_gain - gain_) * alpha;
        }

        const float total_gain = static_cast<float>(gain_) * input_scale * extra_boost;
        for (size_t i = 0; i < frames * 2; ++i) {
            const float x = std::isfinite(in_lr[i]) ? in_lr[i] * total_gain : 0.0f;
            const float y = soft_limit(x) * fade_in;
            out_lr[i] = static_cast<int16_t>(std::lround(std::clamp(y, -1.0f, 1.0f) * 32767.0f));
        }
    }

    // Convenience float-to-float overload for unit testing and offline checks.
    void process_float(const float* in_lr, size_t frames, float* out_lr) {
        if (!frames || !in_lr || !out_lr) return;
        if (rate_ == 0) reset(48000);

        for (size_t i = 0; i < frames; ++i) {
            const float raw_l = std::isfinite(in_lr[2 * i]) ? in_lr[2 * i] : 0.0f;
            const float raw_r = std::isfinite(in_lr[2 * i + 1]) ? in_lr[2 * i + 1] : 0.0f;
            const double kl = hp_.run(shelf_.run(raw_l, 0), 0);
            const double kr = hp_.run(shelf_.run(raw_r, 1), 1);
            sub_sum_ += kl * kl + kr * kr;
            if (++sub_fill_ >= sub_len_) {
                push_subblock(sub_sum_ / static_cast<double>(sub_len_));
                sub_sum_ = 0.0;
                sub_fill_ = 0;
            }
        }

        const double measured = gated_lufs();
        if (measured > -65.0) {
            last_lufs_ = measured;
            const double delta_db = std::clamp(target_lufs_ - measured, -18.0, 18.0);
            const double want_gain = std::pow(10.0, delta_db / 20.0);
            const double dt = static_cast<double>(frames) / static_cast<double>(rate_);
            const double tau = (want_gain < gain_) ? 0.35 : 1.5;
            const double alpha = 1.0 - std::exp(-dt / tau);
            gain_ += (want_gain - gain_) * alpha;
        }

        const float g = static_cast<float>(gain_);
        for (size_t i = 0; i < frames * 2; ++i) {
            const float x = std::isfinite(in_lr[i]) ? in_lr[i] * g : 0.0f;
            out_lr[i] = soft_limit(x);
        }
    }

private:
    struct Biquad {
        double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
        double z1[2] = {}, z2[2] = {};
        double run(double x, unsigned ch) {
            const double y = b0 * x + z1[ch];
            z1[ch] = b1 * x - a1 * y + z2[ch];
            z2[ch] = b2 * x - a2 * y;
            return y;
        }
        void clear() { z1[0] = z1[1] = z2[0] = z2[1] = 0.0; }
    };

    void design_k_weighting(double sr) {
        shelf_.clear();
        hp_.clear();
        // Stage 1: ITU-R BS.1770-4 pre-filter high-shelf
        constexpr double db = 3.999843853973347;
        constexpr double f0 = 1681.974450955533;
        constexpr double Q  = 0.7071752369554196;
        const double K  = std::tan(kPi * f0 / sr);
        const double Vh = std::pow(10.0, db / 20.0);
        const double Vb = std::pow(Vh, 0.4996667741545416);
        const double a0 = 1.0 + K / Q + K * K;
        shelf_.b0 = (Vh + Vb * K / Q + K * K) / a0;
        shelf_.b1 = 2.0 * (K * K - Vh) / a0;
        shelf_.b2 = (Vh - Vb * K / Q + K * K) / a0;
        shelf_.a1 = 2.0 * (K * K - 1.0) / a0;
        shelf_.a2 = (1.0 - K / Q + K * K) / a0;

        // Stage 2: ITU-R BS.1770-4 RLB high-pass
        constexpr double f0_hp = 38.13547087602444;
        constexpr double Q_hp  = 0.5003270373238773;
        const double K_hp  = std::tan(kPi * f0_hp / sr);
        const double a0_hp = 1.0 + K_hp / Q_hp + K_hp * K_hp;
        hp_.b0 = 1.0 / a0_hp;
        hp_.b1 = -2.0 / a0_hp;
        hp_.b2 = 1.0 / a0_hp;
        hp_.a1 = 2.0 * (K_hp * K_hp - 1.0) / a0_hp;
        hp_.a2 = (1.0 - K_hp / Q_hp + K_hp * K_hp) / a0_hp;
    }

    void push_subblock(double mean_sq) {
        last_subs_[subs_seen_ % 4] = mean_sq;
        ++subs_seen_;
        if (subs_seen_ >= 4) {
            const double blk = 0.25 * (last_subs_[0] + last_subs_[1] + last_subs_[2] + last_subs_[3]);
            blocks_[block_head_] = blk;
            block_head_ = (block_head_ + 1) % kMaxBlocks;
            if (block_count_ < kMaxBlocks) ++block_count_;
        }
    }

    double gated_lufs() const {
        if (block_count_ == 0) return -200.0;
        // Absolute gate at -70 LUFS: 10^((-70 + 0.691) / 10)
        constexpr double kAbsGate = 1.1724653e-7;
        double sum_abs = 0.0;
        size_t n_abs = 0;
        for (size_t i = 0; i < block_count_; ++i) {
            if (blocks_[i] > kAbsGate) {
                sum_abs += blocks_[i];
                ++n_abs;
            }
        }
        if (n_abs == 0) return -200.0;
        const double rel_gate = (sum_abs / static_cast<double>(n_abs)) * 0.1; // -10 LU
        double sum_rel = 0.0;
        size_t n_rel = 0;
        for (size_t i = 0; i < block_count_; ++i) {
            if (blocks_[i] > kAbsGate && blocks_[i] > rel_gate) {
                sum_rel += blocks_[i];
                ++n_rel;
            }
        }
        if (n_rel == 0) return -200.0;
        return -0.691 + 10.0 * std::log10(sum_rel / static_cast<double>(n_rel));
    }

    static constexpr size_t kMaxBlocks = 300; // 30 s sliding window
    unsigned rate_ = 0;
    Biquad shelf_, hp_;
    size_t sub_len_ = 4800;
    size_t sub_fill_ = 0;
    double sub_sum_ = 0.0;
    std::array<double, 4> last_subs_{};
    size_t subs_seen_ = 0;
    std::array<double, kMaxBlocks> blocks_{};
    size_t block_head_ = 0;
    size_t block_count_ = 0;
    double target_lufs_ = -14.0;
    double gain_ = 1.0;
    double last_lufs_ = -200.0;
};

// Lightweight real-time onset-autocorrelation BPM & beat-phase estimator (60..180 BPM).
class LiveBpmEstimator {
public:
    static constexpr double kEnvFps = 100.0; // 10 ms envelope frames
    static constexpr size_t kWindow = 800;   // 8.0 s history
    static constexpr size_t kMinFrames = 350;// 3.5 s before first lock
    static constexpr size_t kEvery = 25;     // re-estimate every 0.25 s

    void reset(unsigned sample_rate = 48000) {
        if (sample_rate < 8000) sample_rate = 48000;
        rate_ = sample_rate;
        hop_ = std::max<size_t>(1, static_cast<size_t>(std::llround(sample_rate / kEnvFps)));
        hop_fill_ = 0;
        hop_energy_ = 0.0;
        prev_log_e_ = 0.0;
        dc_x_ = 0.0;
        dc_y_ = 0.0;
        env_.fill(0.0);
        env_head_ = 0;
        env_count_ = 0;
        since_est_ = 0;
        bpm_ = 0.0;
        candidate_bpm_ = 0.0;
        candidate_hits_ = 0;
        beat_at_s_ = 0.0;
    }

    // Feed stereo float frames and the current monotonic clock time (seconds) at the end of the buffer.
    void push(const float* in_lr, size_t frames, float input_scale, double now_s) {
        if (!frames || !in_lr) return;
        if (rate_ == 0) reset(48000);

        for (size_t i = 0; i < frames; ++i) {
            const double l = std::isfinite(in_lr[2 * i]) ? in_lr[2 * i] * input_scale : 0.0;
            const double r = std::isfinite(in_lr[2 * i + 1]) ? in_lr[2 * i + 1] * input_scale : 0.0;
            const double m = 0.5 * (l + r);
            // Simple DC blocker (~30 Hz) to remove sub-audible rumble.
            const double y = m - dc_x_ + 0.995 * dc_y_;
            dc_x_ = m;
            dc_y_ = y;
            hop_energy_ += y * y;
            if (++hop_fill_ >= hop_) {
                const double rms = std::sqrt(hop_energy_ / static_cast<double>(hop_));
                const double log_e = std::log1p(30.0 * rms);
                const double flux = std::max(0.0, log_e - prev_log_e_);
                prev_log_e_ = log_e;
                env_[env_head_] = flux;
                env_head_ = (env_head_ + 1) % kWindow;
                if (env_count_ < kWindow) ++env_count_;
                hop_energy_ = 0.0;
                hop_fill_ = 0;
                if (++since_est_ >= kEvery && env_count_ >= kMinFrames) {
                    since_est_ = 0;
                    estimate(now_s);
                }
            }
        }
    }

    double bpm() const { return bpm_; }
    double beat_at_s() const { return beat_at_s_; }

private:
    double env_at(size_t age_back) const {
        // age_back = 0 is most recent frame
        const size_t idx = (env_head_ + kWindow - 1 - age_back) % kWindow;
        return env_[idx];
    }

    void estimate(double now_s) {
        const size_t n = env_count_;
        // Check that there is meaningful rhythmic energy (not silence).
        double mean = 0.0;
        for (size_t i = 0; i < n; ++i) mean += env_at(i);
        mean /= static_cast<double>(n);
        if (mean < 1e-4) return;

        // Autocorrelation over lags 33..100 (181.8 BPM down to 60.0 BPM) plus 2x lag up to 200.
        constexpr size_t kMinLag = 33;
        constexpr size_t kMaxLag = 100;
        constexpr size_t kMaxCorr = 200;
        std::array<double, kMaxCorr + 1> acf{};

        for (size_t lag = 16; lag <= kMaxCorr && lag < n; ++lag) {
            double s = 0.0;
            const size_t len = n - lag;
            for (size_t i = 0; i < len; ++i) {
                s += env_at(i) * env_at(i + lag);
            }
            acf[lag] = s / static_cast<double>(len);
        }

        double best_score = 0.0;
        double sum_score = 0.0;
        size_t best_lag = 0;
        std::array<double, kMaxLag + 1> scores{};

        for (size_t lag = kMinLag; lag <= kMaxLag; ++lag) {
            const double bpm = 60.0 * kEnvFps / static_cast<double>(lag);
            // Gentle log-normal prior around 120 BPM to discourage half/double-time octave flips.
            const double oct = std::log2(bpm / 120.0);
            const double prior = std::exp(-0.5 * (oct / 0.65) * (oct / 0.65));
            const double h2 = (2 * lag <= kMaxCorr) ? acf[2 * lag] : 0.0;
            const double h05 = acf[lag / 2];
            const double sc = (acf[lag] + 0.55 * h2 + 0.25 * h05) * prior;
            scores[lag] = sc;
            sum_score += sc;
            if (sc > best_score) {
                best_score = sc;
                best_lag = lag;
            }
        }

        const double avg_score = sum_score / static_cast<double>(kMaxLag - kMinLag + 1);
        if (best_lag == 0 || avg_score <= 0.0 || best_score < avg_score * 1.25) return;

        // Parabolic interpolation around best_lag for sub-frame precision.
        double refined_lag = static_cast<double>(best_lag);
        if (best_lag > kMinLag && best_lag < kMaxLag) {
            const double y0 = scores[best_lag - 1];
            const double y1 = scores[best_lag];
            const double y2 = scores[best_lag + 1];
            const double denom = y0 - 2.0 * y1 + y2;
            if (std::fabs(denom) > 1e-12) {
                const double delta = std::clamp(0.5 * (y0 - y2) / denom, -0.5, 0.5);
                refined_lag += delta;
            }
        }

        const double measured_bpm = std::clamp(60.0 * kEnvFps / refined_lag, 60.0, 180.0);

        if (bpm_ <= 0.0) {
            bpm_ = measured_bpm;
            candidate_bpm_ = measured_bpm;
            candidate_hits_ = 0;
        } else if (std::fabs(measured_bpm - bpm_) <= 4.0) {
            bpm_ = bpm_ * 0.75 + measured_bpm * 0.25;
            candidate_hits_ = 0;
        } else {
            // Stability hysteresis: require 3 consistent readings before jumping to a new tempo.
            if (std::fabs(measured_bpm - candidate_bpm_) <= 4.0) {
                candidate_bpm_ = 0.5 * (candidate_bpm_ + measured_bpm);
                if (++candidate_hits_ >= 3) {
                    bpm_ = candidate_bpm_;
                    candidate_hits_ = 0;
                }
            } else {
                candidate_bpm_ = measured_bpm;
                candidate_hits_ = 1;
            }
        }

        // Estimate beat phase via comb over last 2.0 s of onset envelope.
        const double period_frames = 60.0 * kEnvFps / bpm_;
        const size_t p_int = std::max<size_t>(1, static_cast<size_t>(std::llround(period_frames)));
        size_t best_phase = 0;
        double best_comb = -1.0;
        const size_t scan = std::min<size_t>(n, 250);
        for (size_t ph = 0; ph < p_int; ++ph) {
            double c = 0.0;
            for (size_t k = ph; k < scan; k += p_int) {
                c += env_at(k);
            }
            if (c > best_comb) {
                best_comb = c;
                best_phase = ph;
            }
        }
        beat_at_s_ = now_s - static_cast<double>(best_phase) / kEnvFps;
    }

    unsigned rate_ = 0;
    size_t hop_ = 480;
    size_t hop_fill_ = 0;
    double hop_energy_ = 0.0;
    double prev_log_e_ = 0.0;
    double dc_x_ = 0.0;
    double dc_y_ = 0.0;
    std::array<double, kWindow> env_{};
    size_t env_head_ = 0;
    size_t env_count_ = 0;
    size_t since_est_ = 0;
    double bpm_ = 0.0;
    double candidate_bpm_ = 0.0;
    int candidate_hits_ = 0;
    double beat_at_s_ = 0.0;
};

// Combined real-time DSP processor used from spotify_capture.cpp (1-line hook).
class LiveAudioDsp {
public:
    void reset(unsigned sample_rate) {
        rate_ = sample_rate ? sample_rate : 48000;
        lufs_.reset(rate_);
        bpm_.reset(rate_);
        seen_epoch_ = g_track_epoch.load(std::memory_order_relaxed);
    }

    // Returns true if live LUFS normalization wrote out_lr; false if live_lufs is disabled
    // (in which case BPM estimation still runs if live_bpm is enabled).
    bool process_capture(const float* in_lr, size_t frames, unsigned sample_rate,
                         float divisor, float boost, float fade_in, double now_s,
                         int16_t* out_lr) {
        if (!in_lr || !frames) return false;
        if (sample_rate == 0) sample_rate = 48000;
        if (sample_rate != rate_) reset(sample_rate);

        const uint64_t ep = g_track_epoch.load(std::memory_order_relaxed);
        if (ep != seen_epoch_) {
            seen_epoch_ = ep;
            lufs_.reset_meter();
        }

        const float input_scale = (divisor > 0.0f && std::isfinite(divisor)) ? (1.0f / divisor) : 1.0f;

        if (g_live_bpm_enabled.load(std::memory_order_relaxed)) {
            bpm_.push(in_lr, frames, input_scale, now_s);
            if (bpm_.bpm() > 0.0) {
                g_live_bpm.store(static_cast<float>(bpm_.bpm()), std::memory_order_relaxed);
                g_live_beat_at_s.store(bpm_.beat_at_s(), std::memory_order_relaxed);
            }
        }

        if (!g_live_lufs_enabled.load(std::memory_order_relaxed)) {
            return false;
        }

        lufs_.set_target_lufs(static_cast<double>(g_live_lufs_target.load(std::memory_order_relaxed)));
        lufs_.process_to_int16(in_lr, frames, input_scale, boost, fade_in, out_lr);
        return true;
    }

private:
    unsigned rate_ = 0;
    uint64_t seen_epoch_ = 0;
    LiveLufsNormalizer lufs_;
    LiveBpmEstimator bpm_;
};

} // namespace ym
