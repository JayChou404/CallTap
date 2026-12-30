#include "core/resampler.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace calltap {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kKaiserBeta = 6.0; // ~63 dB sidelobe attenuation, crisp voice passband
constexpr double kQpcTicksPerSecond = 10'000'000.0;

inline float SoftLimit(float x) noexcept {
    if (x > 0.98f) {
        return 0.98f + 0.02f * std::tanh((x - 0.98f) / 0.02f);
    }
    if (x < -0.98f) {
        return -0.98f + 0.02f * std::tanh((x + 0.98f) / 0.02f);
    }
    return x;
}

} // namespace

// ======================== WindowedSincResampler ========================

WindowedSincResampler::WindowedSincResampler() {
    table_.resize(static_cast<size_t>(kPhaseSteps + 1) * static_cast<size_t>(kFullTaps));
    RebuildTableIfNeeded(0.94);
    Reset();
}

void WindowedSincResampler::Reset() {
    history_.assign(static_cast<size_t>(kFullTaps), 0.0f);
    frac_pos_ = 0.0;
    initialized_ = false;
}

double WindowedSincResampler::BesselI0(double x) {
    double sum = 1.0;
    double term = 1.0;
    const double half_x = x * 0.5;
    for (int k = 1; k < 25; ++k) {
        term *= (half_x / static_cast<double>(k));
        const double t2 = term * term;
        sum += t2;
        if (t2 < 1e-16 * sum) {
            break;
        }
    }
    return sum;
}

void WindowedSincResampler::RebuildTableIfNeeded(double cutoff_ratio) {
    cutoff_ratio = std::clamp(cutoff_ratio, 0.05, 0.96);
    if (std::abs(cutoff_ratio - current_cutoff_) < 0.005) {
        return;
    }
    current_cutoff_ = cutoff_ratio;
    const double inv_i0_beta = 1.0 / BesselI0(kKaiserBeta);

    for (int p = 0; p <= kPhaseSteps; ++p) {
        const double frac = static_cast<double>(p) / static_cast<double>(kPhaseSteps);
        float* row = &table_[static_cast<size_t>(p) * static_cast<size_t>(kFullTaps)];
        double gain = 0.0;
        for (int t = 0; t < kFullTaps; ++t) {
            // Tap center relative to sample index (t - kHalfTaps + 1 - frac)
            const double x = static_cast<double>(t - kHalfTaps + 1) - frac;
            const double norm = x / static_cast<double>(kHalfTaps);
            double w = 0.0;
            if (std::abs(norm) <= 1.0) {
                w = BesselI0(kKaiserBeta * std::sqrt(std::max(0.0, 1.0 - norm * norm))) * inv_i0_beta;
            }
            const double sinc_arg = kPi * cutoff_ratio * x;
            const double sinc = (std::abs(sinc_arg) < 1e-12) ? 1.0 : (std::sin(sinc_arg) / sinc_arg);
            const double coeff = sinc * cutoff_ratio * w;
            row[t] = static_cast<float>(coeff);
            gain += coeff;
        }
        // Normalize DC gain to exactly 1.0 for every fractional phase
        if (std::abs(gain) > 1e-9) {
            const float inv_gain = static_cast<float>(1.0 / gain);
            for (int t = 0; t < kFullTaps; ++t) {
                row[t] *= inv_gain;
            }
        }
    }
}

size_t WindowedSincResampler::Process(const float* in,
                                      size_t in_count,
                                      double in_rate,
                                      double out_rate,
                                      double drift_factor,
                                      std::vector<float>& out) {
    if (in_count == 0 || in_rate <= 0.0 || out_rate <= 0.0) {
        return 0;
    }

    const double effective_out_rate = out_rate * std::clamp(drift_factor, 0.995, 1.005);
    const double step = in_rate / effective_out_rate; // input samples advanced per output sample

    // Fast exact bypass when rates match and drift is negligible (< 0.01 ppm)
    if (std::abs(step - 1.0) < 1e-8 && std::abs(frac_pos_) < 1e-8) {
        if (!initialized_) {
            initialized_ = true;
        }
        // Keep history updated in case drift/rate changes on a future packet
        if (in_count >= static_cast<size_t>(kFullTaps)) {
            std::memcpy(history_.data(), in + (in_count - static_cast<size_t>(kFullTaps)),
                        static_cast<size_t>(kFullTaps) * sizeof(float));
        } else {
            const size_t keep = static_cast<size_t>(kFullTaps) - in_count;
            std::memmove(history_.data(), history_.data() + in_count, keep * sizeof(float));
            std::memcpy(history_.data() + keep, in, in_count * sizeof(float));
        }
        const size_t prev_size = out.size();
        out.insert(out.end(), in, in + in_count);
        return out.size() - prev_size;
    }

    const double cutoff = (step > 1.0) ? (0.94 / step) : 0.94;
    RebuildTableIfNeeded(cutoff);

    // Concatenate previous kFullTaps history + new input so kernel access is contiguous & branchless
    const size_t total_len = static_cast<size_t>(kFullTaps) + in_count;
    std::vector<float> work(total_len);
    std::memcpy(work.data(), history_.data(), static_cast<size_t>(kFullTaps) * sizeof(float));
    std::memcpy(work.data() + kFullTaps, in, in_count * sizeof(float));

    if (!initialized_) {
        frac_pos_ = 0.0;
        initialized_ = true;
    }

    // Center index in `work` starts at kHalfTaps + frac_pos_.
    // Valid kernel window needs [center - kHalfTaps + 1 .. center + kHalfTaps],
    // which requires center + kHalfTaps < total_len -> center < kHalfTaps + in_count.
    const double limit = static_cast<double>(in_count);
    const size_t prev_out = out.size();
    out.reserve(prev_out + static_cast<size_t>(std::ceil(limit / step)) + 4);

    double pos = frac_pos_;
    while (pos < limit) {
        const int int_pos = static_cast<int>(std::floor(pos));
        const double frac = pos - static_cast<double>(int_pos);
        const double scaled = frac * static_cast<double>(kPhaseSteps);
        const int p0 = std::clamp(static_cast<int>(scaled), 0, kPhaseSteps - 1);
        const float alpha = static_cast<float>(scaled - static_cast<double>(p0));

        const float* row0 = &table_[static_cast<size_t>(p0) * static_cast<size_t>(kFullTaps)];
        const float* row1 = &table_[static_cast<size_t>(p0 + 1) * static_cast<size_t>(kFullTaps)];
        // Base index in `work`: (kHalfTaps + int_pos) - kHalfTaps + 1 = int_pos + 1
        const float* src = &work[static_cast<size_t>(int_pos + 1)];

        float acc0 = 0.0f;
        float acc1 = 0.0f;
        for (int t = 0; t < kFullTaps; ++t) {
            const float s = src[t];
            acc0 += row0[t] * s;
            acc1 += row1[t] * s;
        }
        out.push_back(acc0 + alpha * (acc1 - acc0));
        pos += step;
    }

    frac_pos_ = pos - limit;
    std::memcpy(history_.data(), work.data() + in_count, static_cast<size_t>(kFullTaps) * sizeof(float));
    return out.size() - prev_out;
}

// ======================== QpcTimelineAligner ========================

QpcTimelineAligner::QpcTimelineAligner(uint32_t out_sample_rate, double jitter_margin_ms)
    : out_sample_rate_(out_sample_rate > 0 ? out_sample_rate : kDefaultSampleRate),
      jitter_margin_frames_(static_cast<uint64_t>(
          std::max(10.0, jitter_margin_ms) * static_cast<double>(out_sample_rate_) / 1000.0)) {}

void QpcTimelineAligner::Reset(uint64_t origin_qpc_100ns) {
    has_origin_ = (origin_qpc_100ns != 0);
    origin_qpc_100ns_ = origin_qpc_100ns;
    emitted_frames_ = 0;
    discontinuity_events_ = 0;
    dropped_frames_ = 0;
    dither_rng_ = 0x12345678u;
    for (auto& track : tracks_) {
        track.resampler.Reset();
        std::fill(track.staging.begin(), track.staging.end(), 0.0f);
        track.write_cursor_frame = 0.0;
        track.ewma_error_frames = 0.0;
        track.pi_integral = 0.0;
        track.current_ppm = 0.0;
        track.ppm_sum = 0.0;
        track.ppm_samples = 0;
        track.latest_end_frame = 0;
        track.last_sample_rate = 0;
        track.last_generation = 0;
        track.fade_in_remaining = 0;
        track.has_data = false;
    }
}

double QpcTimelineAligner::QpcToOutputFrame(uint64_t qpc_100ns) const noexcept {
    if (qpc_100ns >= origin_qpc_100ns_) {
        const double delta_sec = static_cast<double>(qpc_100ns - origin_qpc_100ns_) / kQpcTicksPerSecond;
        return delta_sec * static_cast<double>(out_sample_rate_);
    }
    const double delta_sec = static_cast<double>(origin_qpc_100ns_ - qpc_100ns) / kQpcTicksPerSecond;
    return -delta_sec * static_cast<double>(out_sample_rate_);
}

void QpcTimelineAligner::PushBlock(int channel, const AudioBlock& block) {
    if (channel < 0 || channel > 1 || block.frame_count == 0 || block.sample_rate == 0) {
        return;
    }
    const uint32_t frames = std::min(block.frame_count, kMaxBlockFrames);

    if (!has_origin_) {
        has_origin_ = true;
        origin_qpc_100ns_ = block.qpc_100ns;
    }

    TrackState& tr = tracks_[static_cast<size_t>(channel)];
    const double expected_frame = QpcToOutputFrame(block.qpc_100ns);
    const double max_continuous_gap = 0.045 * static_cast<double>(out_sample_rate_); // 45 ms

    const bool stream_reset = (!tr.has_data) ||
                              (block.generation != tr.last_generation) ||
                              (block.sample_rate != tr.last_sample_rate) ||
                              block.discontinuity;

    if (block.discontinuity && tr.has_data) {
        ++discontinuity_events_;
    }

    if (stream_reset || std::abs(expected_frame - tr.write_cursor_frame) > max_continuous_gap) {
        if (tr.has_data && !stream_reset) {
            // Genuine gap (e.g. remote stopped speaking, then started again)
            if (expected_frame < tr.write_cursor_frame - max_continuous_gap) {
                ++discontinuity_events_;
            }
        }
        tr.resampler.Reset();
        tr.ewma_error_frames = 0.0;
        tr.pi_integral = 0.0;
        tr.current_ppm = 0.0;
        tr.write_cursor_frame = std::max(expected_frame, static_cast<double>(emitted_frames_));
        tr.last_sample_rate = block.sample_rate;
        tr.last_generation = block.generation;
        tr.fade_in_remaining = static_cast<int>(out_sample_rate_ / 500); // 2 ms de-click fade-in
        tr.has_data = true;
    } else {
        // Continuous stream: update PI clock-drift controller
        const double error_frames = expected_frame - tr.write_cursor_frame;
        tr.ewma_error_frames = 0.90 * tr.ewma_error_frames + 0.10 * error_frames;

        const double dt_sec = static_cast<double>(frames) / static_cast<double>(block.sample_rate);
        // PI gains tuned for fast lock (~1s) with <0.1% max pitch deviation and zero ringing
        constexpr double kKp = 18.0; // ppm per frame of error
        constexpr double kKi = 6.0;  // ppm per (frame * sec)
        tr.pi_integral = std::clamp(tr.pi_integral + tr.ewma_error_frames * dt_sec, -150.0, 150.0);
        tr.current_ppm = std::clamp(kKp * tr.ewma_error_frames + kKi * tr.pi_integral, -1000.0, 1000.0);

        tr.ppm_sum += tr.current_ppm;
        tr.ppm_samples += 1;
    }

    tr.scratch_out.clear();
    const double drift_factor = 1.0 + tr.current_ppm * 1e-6;

    if (block.silent) {
        // Fast path for silent blocks: advance resampler with zeros to keep filter state clean
        tr.scratch_in.assign(frames, 0.0f);
        tr.resampler.Process(tr.scratch_in.data(), frames,
                             static_cast<double>(block.sample_rate),
                             static_cast<double>(out_sample_rate_),
                             drift_factor,
                             tr.scratch_out);
    } else {
        tr.resampler.Process(block.samples.data(), frames,
                             static_cast<double>(block.sample_rate),
                             static_cast<double>(out_sample_rate_),
                             drift_factor,
                             tr.scratch_out);
    }

    const int fade_total = std::max(1, static_cast<int>(out_sample_rate_ / 500));
    uint64_t write_idx = static_cast<uint64_t>(std::max<long long>(0LL, std::llround(tr.write_cursor_frame)));

    for (size_t i = 0; i < tr.scratch_out.size(); ++i, ++write_idx) {
        float sample = tr.scratch_out[i];
        if (tr.fade_in_remaining > 0) {
            const float gain = 1.0f - static_cast<float>(tr.fade_in_remaining) / static_cast<float>(fade_total);
            sample *= gain;
            --tr.fade_in_remaining;
        }
        if (write_idx < emitted_frames_) {
            ++dropped_frames_;
            continue;
        }
        if (write_idx >= emitted_frames_ + kStagingCapacity) {
            ++dropped_frames_;
            continue;
        }
        tr.staging[write_idx & kStagingMask] = sample;
    }

    tr.write_cursor_frame += static_cast<double>(tr.scratch_out.size());
    if (write_idx > tr.latest_end_frame) {
        tr.latest_end_frame = write_idx;
    }
}

int16_t QpcTimelineAligner::FloatToInt16Dither(float x) noexcept {
    // Fast xorshift32 PRNG for TPDF dither (+/- 1 LSB triangular noise)
    auto next_u32 = [&]() noexcept -> uint32_t {
        uint32_t s = dither_rng_;
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        dither_rng_ = s;
        return s;
    };
    const float r1 = static_cast<float>(next_u32() >> 8) * (1.0f / 16777216.0f);
    const float r2 = static_cast<float>(next_u32() >> 8) * (1.0f / 16777216.0f);
    const float tpdf = (r1 - r2); // [-1, +1] LSB

    const float limited = SoftLimit(x);
    const float scaled = limited * 32767.0f + tpdf;
    const long v = std::lround(scaled);
    return static_cast<int16_t>(std::clamp(v, -32768L, 32767L));
}

size_t QpcTimelineAligner::EmitRange(uint64_t target_end_frame, std::vector<int16_t>& stereo_pcm_out) {
    if (target_end_frame <= emitted_frames_) {
        return 0;
    }
    const uint64_t count = target_end_frame - emitted_frames_;
    stereo_pcm_out.reserve(stereo_pcm_out.size() + static_cast<size_t>(count) * 2);

    for (uint64_t f = emitted_frames_; f < target_end_frame; ++f) {
        const size_t slot = f & kStagingMask;
        const float left = tracks_[0].staging[slot];
        const float right = tracks_[1].staging[slot];
        tracks_[0].staging[slot] = 0.0f;
        tracks_[1].staging[slot] = 0.0f;

        stereo_pcm_out.push_back(FloatToInt16Dither(left));
        stereo_pcm_out.push_back(FloatToInt16Dither(right));
    }

    emitted_frames_ = target_end_frame;
    return static_cast<size_t>(count);
}

size_t QpcTimelineAligner::EmitUpTo(uint64_t now_qpc_100ns, std::vector<int16_t>& stereo_pcm_out) {
    if (!has_origin_) {
        return 0;
    }
    const double now_frame = QpcToOutputFrame(now_qpc_100ns);
    if (now_frame <= static_cast<double>(jitter_margin_frames_)) {
        return 0;
    }
    const uint64_t safe_end = static_cast<uint64_t>(now_frame) - jitter_margin_frames_;
    // Cap per-call emission to staging capacity to avoid wrapping unconsumed slots
    const uint64_t capped_end = std::min(safe_end, emitted_frames_ + kStagingCapacity - 1);
    return EmitRange(capped_end, stereo_pcm_out);
}

size_t QpcTimelineAligner::FlushFinal(std::vector<int16_t>& stereo_pcm_out) {
    if (!has_origin_) {
        return 0;
    }
    const uint64_t latest = std::max(tracks_[0].latest_end_frame, tracks_[1].latest_end_frame);
    const uint64_t capped_end = std::min(latest, emitted_frames_ + kStagingCapacity - 1);
    return EmitRange(capped_end, stereo_pcm_out);
}

AlignerStats QpcTimelineAligner::Stats() const noexcept {
    AlignerStats st;
    if (tracks_[0].ppm_samples > 0) {
        st.left_drift_ppm_avg = tracks_[0].ppm_sum / static_cast<double>(tracks_[0].ppm_samples);
    }
    if (tracks_[1].ppm_samples > 0) {
        st.right_drift_ppm_avg = tracks_[1].ppm_sum / static_cast<double>(tracks_[1].ppm_samples);
    }
    st.discontinuity_events = discontinuity_events_;
    st.dropped_frames = dropped_frames_;
    st.total_output_frames = emitted_frames_;
    return st;
}

} // namespace calltap
