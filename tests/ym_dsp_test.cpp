// ym_dsp_test.cpp -- Unit tests for ym_audio_dsp.hpp:
// 1. ITU-R BS.1770-4 LUFS normalizer attenuates loud signals and boosts quiet signals toward -14 LUFS.
// 2. Soft limiter prevents clipping (>1.0) even on extreme overdrive transients.
// 3. Real-time BPM estimator accurately detects a synthetic 120 BPM click track.
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

#include "../src/ym_audio_dsp.hpp"

static double rms_stereo(const std::vector<float>& buf) {
    double s = 0.0;
    for (float v : buf) s += static_cast<double>(v) * v;
    return std::sqrt(s / static_cast<double>(buf.size()));
}

int main() {
    constexpr unsigned kRate = 48000;
    constexpr size_t kChunk = 960; // 20 ms

    // 1. Soft limiter ceiling test
    {
        for (float x : {-100.0f, -5.0f, -1.5f, -0.9f, 0.0f, 0.5f, 0.9f, 1.5f, 5.0f, 100.0f}) {
            const float y = ym::soft_limit(x);
            assert(std::isfinite(y));
            assert(std::fabs(y) < 1.0f);
            if (std::fabs(x) <= 0.85f) assert(std::fabs(y - x) < 1e-6f);
        }
        assert(ym::soft_limit(NAN) == 0.0f);
        std::printf("PASS: soft_limit bounds & transparency\n");
    }

    // 2. LUFS normalizer: loud 1 kHz sine (-3 dBFS) attenuated, quiet 1 kHz sine (-30 dBFS) boosted
    {
        ym::LiveLufsNormalizer loud_norm;
        loud_norm.reset(kRate);
        loud_norm.set_target_lufs(-14.0);

        std::vector<float> in(kChunk * 2), out(kChunk * 2);
        double phase = 0.0;
        const double inc = 2.0 * ym::kPi * 1000.0 / kRate;
        const float loud_amp = 0.707f; // ~ -3 dBFS
        for (int iter = 0; iter < 250; ++iter) { // 5 seconds
            for (size_t i = 0; i < kChunk; ++i) {
                const float s = loud_amp * static_cast<float>(std::sin(phase));
                phase += inc;
                in[2 * i] = s;
                in[2 * i + 1] = s;
            }
            loud_norm.process_float(in.data(), kChunk, out.data());
        }
        const double loud_out_rms = rms_stereo(out);
        assert(loud_norm.current_gain() < 0.5);
        assert(loud_out_rms < loud_amp * 0.5);
        std::printf("PASS: LUFS loud attenuation (gain=%.3f, lufs=%.1f, out_rms=%.3f)\n",
                    loud_norm.current_gain(), loud_norm.current_lufs(), loud_out_rms);

        ym::LiveLufsNormalizer quiet_norm;
        quiet_norm.reset(kRate);
        quiet_norm.set_target_lufs(-14.0);
        const float quiet_amp = 0.0316f; // ~ -30 dBFS
        phase = 0.0;
        for (int iter = 0; iter < 350; ++iter) { // 7 seconds
            for (size_t i = 0; i < kChunk; ++i) {
                const float s = quiet_amp * static_cast<float>(std::sin(phase));
                phase += inc;
                in[2 * i] = s;
                in[2 * i + 1] = s;
            }
            quiet_norm.process_float(in.data(), kChunk, out.data());
        }
        const double quiet_out_rms = rms_stereo(out);
        assert(quiet_norm.current_gain() > 2.5);
        assert(quiet_out_rms > quiet_amp * 2.5);
        // Both loud and quiet outputs should converge near the same level!
        const double ratio = loud_out_rms / quiet_out_rms;
        assert(ratio > 0.65 && ratio < 1.55);
        std::printf("PASS: LUFS quiet boost (gain=%.3f, lufs=%.1f, out_rms=%.3f, loud/quiet ratio=%.2f)\n",
                    quiet_norm.current_gain(), quiet_norm.current_lufs(), quiet_out_rms, ratio);
    }

    // 3. BPM estimator: synthetic 120 BPM click track (beat every 0.500 s)
    {
        ym::LiveBpmEstimator est;
        est.reset(kRate);
        std::vector<float> buf(kChunk * 2);
        const size_t beat_samples = kRate / 2; // 120 BPM = 24000 samples/beat
        size_t sample_idx = 0;
        for (int iter = 0; iter < 350; ++iter) { // 7 seconds
            for (size_t i = 0; i < kChunk; ++i) {
                const size_t pos = sample_idx % beat_samples;
                float s = 0.0f;
                if (pos < 1440) { // 30 ms percussive burst
                    const double env = std::exp(-static_cast<double>(pos) / 400.0);
                    s = static_cast<float>(0.8 * env * std::sin(2.0 * ym::kPi * 120.0 * pos / kRate));
                }
                buf[2 * i] = s;
                buf[2 * i + 1] = s;
                ++sample_idx;
            }
            est.push(buf.data(), kChunk, 1.0f, static_cast<double>(sample_idx) / kRate);
        }
        const double detected = est.bpm();
        std::printf("INFO: synthetic 120 BPM -> detected %.2f BPM\n", detected);
        assert(detected >= 117.0 && detected <= 123.0);
        std::printf("PASS: BPM estimator 120 BPM lock\n");
    }

    std::printf("ALL YM DSP/BPM TESTS PASSED\n");
    return 0;
}
