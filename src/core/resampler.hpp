#pragma once

#include "core/types.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace calltap {

// High-quality Kaiser-windowed Sinc fractional resampler for mono float32 audio.
// Handles arbitrary ratio conversions (e.g. 8kHz / 16kHz BT HFP / 44.1kHz -> 48kHz)
// as well as smooth continuous clock-drift rate ratios without packet-boundary clicks.
class WindowedSincResampler {
public:
    static constexpr int kHalfTaps = 16;
    static constexpr int kFullTaps = kHalfTaps * 2;
    static constexpr int kPhaseSteps = 256;

    WindowedSincResampler();

    void Reset();

    // Resample `in_count` input samples at `in_rate` to `out_rate` (adjusted by `drift_factor`,
    // where drift_factor > 1.0 produces slightly more output samples per input sample).
    // Appends resampled output to `out` and returns the number of samples appended.
    size_t Process(const float* in,
                   size_t in_count,
                   double in_rate,
                   double out_rate,
                   double drift_factor,
                   std::vector<float>& out);

private:
    void RebuildTableIfNeeded(double cutoff_ratio);
    static double BesselI0(double x);

    double current_cutoff_ = 0.0;
    // Table of (kPhaseSteps + 1) fractional phases x kFullTaps coefficients
    std::vector<float> table_;
    std::vector<float> history_;
    double frac_pos_ = 0.0; // Position in current input buffer relative to kHalfTaps
    bool initialized_ = false;
};

struct AlignerStats {
    double left_drift_ppm_avg = 0.0;
    double right_drift_ppm_avg = 0.0;
    uint64_t discontinuity_events = 0;
    uint64_t dropped_frames = 0;
    uint64_t total_output_frames = 0;
};

// Synchronizes two independent mono capture streams (Left = Local Mic, Right = Remote Process
// Loopback) onto a unified QPC-anchored stereo 16-bit PCM output timeline.
// - Compensates continuous hardware crystal drift via a bounded PI controller (+/-1000 ppm)
// - Automatically zero-fills silence gaps (e.g. silent loopback) and hot-swap dropouts
// - Quantizes float32 to int16 with soft limiting + TPDF dither
class QpcTimelineAligner {
public:
    explicit QpcTimelineAligner(uint32_t out_sample_rate = kDefaultSampleRate,
                                double jitter_margin_ms = 60.0);

    void Reset(uint64_t origin_qpc_100ns = 0);

    // Push a timestamped mono packet to channel 0 (Left = Mic) or channel 1 (Right = Process Loopback).
    void PushBlock(int channel, const AudioBlock& block);

    // Emit interleaved stereo int16 samples up to (now_qpc_100ns - jitter_margin).
    // Appends 2 * frames samples to `stereo_pcm_out` and returns frames emitted.
    size_t EmitUpTo(uint64_t now_qpc_100ns, std::vector<int16_t>& stereo_pcm_out);

    // Flush remaining buffered samples up to the latest received packet timestamp on session stop.
    size_t FlushFinal(std::vector<int16_t>& stereo_pcm_out);

    AlignerStats Stats() const noexcept;
    uint64_t EmittedFrames() const noexcept { return emitted_frames_; }
    bool HasOrigin() const noexcept { return has_origin_; }

private:
    static constexpr size_t kStagingCapacity = 131072; // ~2.73 sec at 48kHz (power of 2)
    static constexpr size_t kStagingMask = kStagingCapacity - 1;

    struct TrackState {
        WindowedSincResampler resampler;
        std::vector<float> staging;        // Circular buffer indexed by output frame number
        std::vector<float> scratch_in;
        std::vector<float> scratch_out;
        double write_cursor_frame = 0.0;
        double ewma_error_frames = 0.0;
        double pi_integral = 0.0;
        double current_ppm = 0.0;
        double ppm_sum = 0.0;
        uint64_t ppm_samples = 0;
        uint64_t latest_end_frame = 0;
        uint32_t last_sample_rate = 0;
        uint32_t last_generation = 0;
        int fade_in_remaining = 0;
        bool has_data = false;

        TrackState() : staging(kStagingCapacity, 0.0f) {}
    };

    int16_t FloatToInt16Dither(float x) noexcept;
    double QpcToOutputFrame(uint64_t qpc_100ns) const noexcept;
    size_t EmitRange(uint64_t target_end_frame, std::vector<int16_t>& stereo_pcm_out);

    uint32_t out_sample_rate_;
    uint64_t jitter_margin_frames_;
    bool has_origin_ = false;
    uint64_t origin_qpc_100ns_ = 0;
    uint64_t emitted_frames_ = 0;
    uint64_t discontinuity_events_ = 0;
    uint64_t dropped_frames_ = 0;
    uint32_t dither_rng_ = 0x12345678u;
    std::array<TrackState, 2> tracks_;
};

} // namespace calltap
