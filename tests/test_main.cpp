#include "core/archive_planner.hpp"
#include "core/flac_encoder.hpp"
#include "core/hash.hpp"
#include "core/json_writer.hpp"
#include "core/logger.hpp"
#include "core/resampler.hpp"
#include "core/spsc_ring.hpp"
#include "core/toml_parser.hpp"
#include "core/trigger_engine.hpp"
#include "core/wav_rf64.hpp"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                      \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE(" #cond     \
                      << ")\n";                                                                \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

#define EXPECT_EQ(a, b)                                                                        \
    do {                                                                                       \
        const auto _va = (a);                                                                  \
        const auto _vb = (b);                                                                  \
        if (!(_va == _vb)) {                                                                   \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ(" #a ", " #b  \
                      << ") got [" << _va << "] vs [" << _vb << "]\n";                         \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

std::filesystem::path TestTempDir() {
    auto dir = std::filesystem::temp_directory_path() / "calltap_unit_tests";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

void TestSpscRing() {
    calltap::SpscRingBuffer<uint64_t, 1024> ring;
    constexpr uint64_t kCount = 200000;
    std::atomic<bool> ok{true};

    std::thread producer([&]() {
        for (uint64_t i = 1; i <= kCount; ++i) {
            while (!ring.TryPush(i)) {
                std::this_thread::yield();
            }
        }
    });

    std::thread consumer([&]() {
        uint64_t expected = 1;
        while (expected <= kCount) {
            uint64_t v = 0;
            if (ring.TryPop(v)) {
                if (v != expected) {
                    ok.store(false);
                    break;
                }
                ++expected;
            } else {
                std::this_thread::yield();
            }
        }
    });

    producer.join();
    consumer.join();
    EXPECT_TRUE(ok.load());
    EXPECT_TRUE(ring.Empty());

    // Overflow test
    calltap::SpscRingBuffer<int, 4> small;
    EXPECT_TRUE(small.TryPush(1));
    EXPECT_TRUE(small.TryPush(2));
    EXPECT_TRUE(small.TryPush(3));
    EXPECT_TRUE(!small.TryPush(4)); // Capacity-1 slots usable
    EXPECT_EQ(small.DroppedCount(), 1ULL);
}

void TestHashVectors() {
    auto hash_sha = [](const std::string& s) {
        return calltap::Sha256::HashBytesHex(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    };
    auto hash_md5 = [](const std::string& s) {
        return calltap::Md5::HashBytesHex(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    };

    // Standard FIPS 180-4 SHA-256 test vectors
    EXPECT_EQ(hash_sha(""),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(hash_sha("abc"),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(hash_sha("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    // Standard RFC 1321 MD5 test vectors
    EXPECT_EQ(hash_md5(""), "d41d8cd98f00b204e9800998ecf8427e");
    EXPECT_EQ(hash_md5("abc"), "900150983cd24fb0d6963f7d28e17f72");
    EXPECT_EQ(hash_md5("message digest"), "f96b697d7cb7938d525a2f31aaf161d0");
}

void TestTomlAndJson() {
    // 1. Default template parses cleanly
    const std::string def = calltap::GenerateDefaultConfigToml();
    auto res = calltap::ParseAppConfigToml(def);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.config.sample_rate, 48000u);
    EXPECT_EQ(res.config.low_disk_warn_gb, 5u);
    EXPECT_TRUE(res.config.targets.size() >= 5);

    // 2. UTF-8 BOM + CRLF + single-quoted Windows path + per-app overrides
    std::string custom = "\xEF\xBB\xBF"
                         "[general]\r\n"
                         "recordings_dir = 'D:\\Office\\Call Recordings'\r\n"
                         "log_level = \"debug\" # inline comment\r\n"
                         "min_duration_sec = 4.5\r\n"
                         "grace_period_sec = 12\r\n"
                         "[audio]\r\n"
                         "mic_processing = \"communications\"\r\n"
                         "[output]\r\n"
                         "flac_encoder = \"builtin\"\r\n"
                         "flac_compression_level = 6\r\n"
                         "keep_wav = true\r\n"
                         "[hooks]\r\n"
                         "post_record_command = 'python C:\\ai\\transcribe.py \"{audio_path}\" \"{json_path}\"'\r\n"
                         "[[targets]]\r\n"
                         "exe = \"MyVoip.exe\"\r\n"
                         "trigger = \"render\"\r\n"
                         "render_onset_sec = 2.5\r\n";

    auto parsed = calltap::ParseAppConfigToml(custom);
    EXPECT_TRUE(parsed.ok);
    EXPECT_EQ(parsed.config.recordings_dir, "D:\\Office\\Call Recordings");
    EXPECT_TRUE(parsed.config.log_level == calltap::LogLevel::Debug);
    EXPECT_TRUE(parsed.config.mic_processing == calltap::MicProcessingMode::Communications);
    EXPECT_TRUE(parsed.config.keep_wav);
    EXPECT_EQ(parsed.config.targets.size(), 1u);
    EXPECT_EQ(parsed.config.targets[0].display_name, "MyVoip");
    EXPECT_TRUE(parsed.config.targets[0].trigger == calltap::TriggerMode::Render);

    // 3. Invalid config produces meaningful error
    auto bad = calltap::ParseAppConfigToml("[general]\nmin_duration_sec = \"not_a_number\"\n");
    EXPECT_TRUE(!bad.ok);
    EXPECT_TRUE(bad.error.find("Line 2") != std::string::npos);

    // 4. JSON escaping & atomic write
    calltap::SessionMetadata meta;
    meta.call_id = calltap::GenerateUuidV4();
    meta.display_name = "CiscoJabber";
    meta.exe = "CiscoJabber.exe";
    meta.root_pid = 4242;
    meta.matched_pids = {4242, 5100};
    meta.window_title = "项目评审 \"Q4\" \\ 通话\n测试";
    meta.start_utc = "2026-12-30T09:00:00.000Z";
    meta.end_utc = "2026-12-30T09:10:00.500Z";
    meta.duration_sec = 600.5;
    meta.audio_filename = "20261230_170000_CiscoJabber.flac";
    meta.total_frames = 28824000;
    meta.sha256 = "abcdef0123456789";
    meta.health.mic_devices = {"Headset (Jabra)"};
    meta.health.mic_hot_swaps = 1;

    const auto json_path = TestTempDir() / "test_meta.json";
    std::string err;
    EXPECT_TRUE(calltap::WriteSessionMetadataAtomic(json_path, meta, &err));
    std::ifstream in(json_path);
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string body = ss.str();
    EXPECT_TRUE(body.find("\\\"Q4\\\"") != std::string::npos);
    EXPECT_TRUE(body.find("\\\\") != std::string::npos);
    EXPECT_TRUE(body.find("\"left\": \"local_microphone\"") != std::string::npos);
    EXPECT_TRUE(body.find("\"right\": \"remote_process_loopback\"") != std::string::npos);
}

void TestArchivePlanner() {
    EXPECT_EQ(calltap::SanitizeFilenameComponent("CON"), "CallApp");
    EXPECT_EQ(calltap::SanitizeFilenameComponent("Teams: Call *1/2?"), "Teams__Call__1_2");
    EXPECT_EQ(calltap::GenerateUuidV4().size(), 36u);

    const auto root = TestTempDir() / "archive_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    const auto tp = std::chrono::system_clock::now();
    const auto p1 = calltap::PlanRecordingPaths(root, "CiscoJabber", tp);
    std::filesystem::create_directories(p1.directory, ec);
    { std::ofstream f(p1.flac_final_path); f << "x"; }

    const auto p2 = calltap::PlanRecordingPaths(root, "CiscoJabber", tp);
    EXPECT_TRUE(p2.stem == p1.stem + "_2");

    const std::string expanded = calltap::ExpandPostRecordCommand(
        "whisper \"{audio_path}\" --meta \"{json_path}\" --app {app_name} --dur {duration_sec}",
        "C:\\rec\\a.flac", "C:\\rec\\a.json", "Zoom", 123.456);
    EXPECT_EQ(expanded, "whisper \"C:\\rec\\a.flac\" --meta \"C:\\rec\\a.json\" --app Zoom --dur 123.456");
}

void TestWavRf64AndCrashRepair() {
    const auto dir = TestTempDir();

    // 1. Standard WAV + crash simulation (unfinalized header + 3 partial trailing bytes)
    const auto orphan_path = dir / "orphan.wav.recording";
    std::vector<int16_t> pcm(4800 * 2);
    for (size_t i = 0; i < 4800; ++i) {
        pcm[i * 2 + 0] = static_cast<int16_t>(12000.0 * std::sin(2.0 * 3.1415926535 * 440.0 * i / 48000.0));
        pcm[i * 2 + 1] = static_cast<int16_t>(10000.0 * std::sin(2.0 * 3.1415926535 * 880.0 * i / 48000.0));
    }

    {
        calltap::StreamingRf64WavWriter writer;
        EXPECT_TRUE(writer.Open(orphan_path, 48000, 2, 16));
        EXPECT_TRUE(writer.WriteFrames(pcm.data(), 4800));
        // Finalize, then simulate crash by corrupting RIFF size to 0 and appending 3 garbage bytes
        EXPECT_TRUE(writer.Finalize());
    }
    {
        std::fstream f(orphan_path, std::ios::binary | std::ios::in | std::ios::out);
        uint32_t zero = 0;
        f.seekp(4, std::ios::beg);
        f.write(reinterpret_cast<const char*>(&zero), 4);
        f.seekp(76, std::ios::beg);
        f.write(reinterpret_cast<const char*>(&zero), 4);
        f.seekp(0, std::ios::end);
        const char garbage[3] = {1, 2, 3};
        f.write(garbage, 3);
    }

    calltap::WavInfo repaired;
    std::string err;
    EXPECT_TRUE(calltap::RepairOrphanWavRecording(orphan_path, repaired, &err));
    EXPECT_EQ(repaired.sample_rate, 48000u);
    EXPECT_EQ(repaired.channels, 2u);
    EXPECT_EQ(repaired.total_frames, 4800ULL);
    EXPECT_EQ(repaired.data_bytes, 4800ULL * 4ULL);
    EXPECT_TRUE(!repaired.is_rf64);

    // 2. RF64 in-place upgrade using small synthetic threshold (4096 bytes)
    const auto rf64_path = dir / "promoted_rf64.wav";
    {
        calltap::StreamingRf64WavWriter writer;
        EXPECT_TRUE(writer.Open(rf64_path, 48000, 2, 16, /*rf64_threshold=*/4096));
        EXPECT_TRUE(writer.WriteFrames(pcm.data(), 2400));
        EXPECT_TRUE(writer.FlushHeader());
        EXPECT_TRUE(writer.IsRf64());
        EXPECT_TRUE(writer.WriteFrames(pcm.data() + 2400 * 2, 2400));
        EXPECT_TRUE(writer.Finalize());
    }

    calltap::WavInfo rf64_info;
    EXPECT_TRUE(calltap::ReadWavInfo(rf64_path, rf64_info, &err));
    EXPECT_TRUE(rf64_info.is_rf64);
    EXPECT_EQ(rf64_info.total_frames, 4800ULL);
    EXPECT_EQ(rf64_info.data_bytes, 4800ULL * 4ULL);
    EXPECT_EQ(rf64_info.data_offset, 80ULL);
}

void TestFlacEncoder() {
    const auto dir = TestTempDir();
    std::string err;

    // Case 1: 5 seconds of pure silence -> extreme compression via CONSTANT subframes
    {
        constexpr uint64_t frames = 48000 * 5;
        std::vector<int16_t> silence(frames * 2, 0);
        const auto flac_path = dir / "calltap_test_silence.flac";
        calltap::FlacEncodeStats stats;
        EXPECT_TRUE(calltap::EncodePcm16ToFlacFile(silence.data(), frames, 48000, 2, flac_path, 5, &stats, &err));
        EXPECT_EQ(stats.total_frames, frames);
        EXPECT_TRUE(stats.output_flac_bytes < 4096); // ~960 KB PCM crushed to < 4 KB!
    }

    // Case 2: Realistic dual-channel call (turn-taking L=Near mic, R=Far process loopback)
    // Non-multiple of 4096 (50000 frames) to exercise uncommon final blocksize!
    {
        constexpr uint64_t frames = 50000;
        std::vector<int16_t> pcm(frames * 2, 0);
        for (uint64_t i = 0; i < frames; ++i) {
            const double t = static_cast<double>(i) / 48000.0;
            // First 0.4s: Left talks, Right silent; 0.4..0.7s: Both talk; 0.7..1.04s: Right talks
            double l = 0.0;
            double r = 0.0;
            if (t < 0.7) {
                l = 0.45 * std::sin(2.0 * 3.1415926535 * 220.0 * t) +
                    0.20 * std::sin(2.0 * 3.1415926535 * 660.0 * t);
            }
            if (t >= 0.4) {
                r = 0.40 * std::sin(2.0 * 3.1415926535 * 330.0 * t) +
                    0.15 * std::sin(2.0 * 3.1415926535 * 990.0 * t);
            }
            pcm[i * 2 + 0] = static_cast<int16_t>(std::lround(l * 32767.0));
            pcm[i * 2 + 1] = static_cast<int16_t>(std::lround(r * 32767.0));
        }

        const auto wav_path = dir / "calltap_test_dual.wav";
        const auto flac_path = dir / "calltap_test_dual.flac";
        {
            calltap::StreamingRf64WavWriter w;
            EXPECT_TRUE(w.Open(wav_path, 48000, 2, 16));
            EXPECT_TRUE(w.WriteFrames(pcm.data(), frames));
            EXPECT_TRUE(w.Finalize());
        }

        calltap::FlacEncodeStats stats;
        EXPECT_TRUE(calltap::EncodeWavFileToFlac(wav_path, flac_path, 5, &stats, &err));
        EXPECT_EQ(stats.total_frames, frames);
        EXPECT_TRUE(stats.compression_ratio < 0.55); // Should compress nicely
    }

    // Case 3: Worst-case extremes (INT16_MIN/MAX alternating + full-scale white noise)
    // Exercises 17-bit side channel, 5-bit Rice / VERBATIM fallback, and uncommon tail size.
    {
        constexpr uint64_t frames = 4096 + 313;
        std::vector<int16_t> pcm(frames * 2);
        std::mt19937 rng(42);
        std::uniform_int_distribution<int> dist(-32768, 32767);
        for (uint64_t i = 0; i < frames; ++i) {
            if (i < 512) {
                pcm[i * 2 + 0] = (i & 1) ? 32767 : -32768;
                pcm[i * 2 + 1] = (i & 1) ? -32768 : 32767;
            } else {
                pcm[i * 2 + 0] = static_cast<int16_t>(dist(rng));
                pcm[i * 2 + 1] = static_cast<int16_t>(dist(rng));
            }
        }
        const auto wav_path = dir / "calltap_test_extremes.wav";
        const auto flac_path = dir / "calltap_test_extremes.flac";
        {
            calltap::StreamingRf64WavWriter w;
            EXPECT_TRUE(w.Open(wav_path, 48000, 2, 16));
            EXPECT_TRUE(w.WriteFrames(pcm.data(), frames));
            EXPECT_TRUE(w.Finalize());
        }
        calltap::FlacEncodeStats stats;
        EXPECT_TRUE(calltap::EncodeWavFileToFlac(wav_path, flac_path, 5, &stats, &err));
        EXPECT_EQ(stats.total_frames, frames);
    }

    // Case 4: Tiny tail edge case (1 frame and 17 frames at 16kHz mono)
    {
        const int16_t single[2] = {1234, -5678};
        EXPECT_TRUE(calltap::EncodePcm16ToFlacFile(single, 1, 48000, 2, dir / "calltap_test_1frame.flac", 5, nullptr, &err));

        std::vector<int16_t> mono17(17);
        for (int i = 0; i < 17; ++i) mono17[static_cast<size_t>(i)] = static_cast<int16_t>(i * 1000 - 8000);
        EXPECT_TRUE(calltap::EncodePcm16ToFlacFile(mono17.data(), 17, 16000, 1, dir / "calltap_test_mono17.flac", 5, nullptr, &err));
    }
}

void TestResamplerAndQpcAligner() {
    // 1. 16kHz Bluetooth HFP -> 48kHz upsampling fidelity check
    calltap::WindowedSincResampler rs;
    constexpr size_t in_frames = 16000; // 1.0 sec at 16kHz
    std::vector<float> in(in_frames);
    for (size_t i = 0; i < in_frames; ++i) {
        in[i] = 0.5f * std::sin(2.0f * 3.14159265f * 1000.0f * static_cast<float>(i) / 16000.0f);
    }
    std::vector<float> out;
    // Feed in realistic 10ms (160-sample) chunks
    for (size_t pos = 0; pos < in_frames; pos += 160) {
        rs.Process(in.data() + pos, 160, 16000.0, 48000.0, 1.0, out);
    }
    EXPECT_TRUE(std::abs(static_cast<int64_t>(out.size()) - 48000) <= 2);

    // Measure RMS on steady-state middle segment (should match 0.5 / sqrt(2) ~= 0.35355)
    double sum_sq = 0.0;
    size_t count = 0;
    for (size_t i = 4800; i < 43200; ++i) {
        sum_sq += static_cast<double>(out[i]) * static_cast<double>(out[i]);
        ++count;
    }
    const double rms = std::sqrt(sum_sq / static_cast<double>(count));
    EXPECT_TRUE(std::abs(rms - 0.35355) < 0.01);

    // 2. QPC Timeline Aligner: simulate 30 seconds with opposite crystal drifts
    //    Left (Mic) runs +120 ppm FAST (produces 48005.76 samples/real-sec -> needs negative correction)
    //    Right (Loopback) runs -90 ppm SLOW (produces 47995.68 samples/real-sec -> needs positive correction)
    calltap::QpcTimelineAligner aligner(48000, 60.0);
    const uint64_t origin_qpc = 1'000'000'000ULL;
    aligner.Reset(origin_qpc);

    std::vector<int16_t> mixed_pcm;
    constexpr int total_packets = 3000; // 30 seconds of ~10ms packets
    constexpr uint32_t pkt_frames = 480;

    // Actual QPC duration per 480-sample packet for drifted crystals:
    const double left_pkt_qpc = (static_cast<double>(pkt_frames) / (48000.0 * (1.0 + 120e-6))) * 1e7;
    const double right_pkt_qpc = (static_cast<double>(pkt_frames) / (48000.0 * (1.0 - 90e-6))) * 1e7;

    double left_qpc_f = static_cast<double>(origin_qpc);
    double right_qpc_f = static_cast<double>(origin_qpc);
    uint64_t left_sample_idx = 0;
    uint64_t right_sample_idx = 0;

    for (int p = 0; p < total_packets; ++p) {
        calltap::AudioBlock lb;
        lb.qpc_100ns = static_cast<uint64_t>(std::llround(left_qpc_f));
        lb.sample_rate = 48000;
        lb.frame_count = pkt_frames;
        for (uint32_t i = 0; i < pkt_frames; ++i) {
            lb.samples[i] = 0.4f * std::sin(2.0f * 3.14159265f * 400.0f * static_cast<float>(left_sample_idx++) / 48000.0f);
        }
        aligner.PushBlock(0, lb);
        left_qpc_f += left_pkt_qpc;

        // Simulate remote silence gap between t=10s..12s (packets 1000..1199 omitted on Right!)
        if (p < 1000 || p >= 1200) {
            calltap::AudioBlock rb;
            rb.qpc_100ns = static_cast<uint64_t>(std::llround(right_qpc_f));
            rb.sample_rate = 48000;
            rb.frame_count = pkt_frames;
            for (uint32_t i = 0; i < pkt_frames; ++i) {
                rb.samples[i] = 0.4f * std::sin(2.0f * 3.14159265f * 700.0f * static_cast<float>(right_sample_idx++) / 48000.0f);
            }
            aligner.PushBlock(1, rb);
        } else {
            right_sample_idx += pkt_frames;
        }
        right_qpc_f += right_pkt_qpc;

        const uint64_t now_qpc = origin_qpc + static_cast<uint64_t>(p + 1) * 100'000ULL;
        aligner.EmitUpTo(now_qpc, mixed_pcm);
    }
    aligner.FlushFinal(mixed_pcm);

    const auto st = aligner.Stats();
    EXPECT_EQ(st.dropped_frames, 0ULL);
    // True wall-clock end time is determined by the slower (-90 ppm) crystal's final QPC timestamp
    const int64_t expected_end_frames =
        static_cast<int64_t>(std::llround(((right_qpc_f - static_cast<double>(origin_qpc)) / 1e7) * 48000.0));
    EXPECT_TRUE(std::abs(static_cast<int64_t>(st.total_output_frames) - expected_end_frames) < 48); // < 1 ms!
    // Verify PI controller tracked drift in the right directions
    EXPECT_TRUE(st.left_drift_ppm_avg < -60.0 && st.left_drift_ppm_avg > -180.0);
    EXPECT_TRUE(st.right_drift_ppm_avg > 30.0 && st.right_drift_ppm_avg < 150.0);

    // Verify Right channel during silence gap [10.5s .. 11.5s] is pure silence (<= 2 LSB dither)
    // while Left channel still has full energy!
    int16_t max_r_gap = 0;
    int16_t max_l_gap = 0;
    for (size_t f = 48000 * 10 + 24000; f < 48000 * 11 + 24000; ++f) {
        max_l_gap = std::max<int16_t>(max_l_gap, static_cast<int16_t>(std::abs(mixed_pcm[f * 2 + 0])));
        max_r_gap = std::max<int16_t>(max_r_gap, static_cast<int16_t>(std::abs(mixed_pcm[f * 2 + 1])));
    }
    EXPECT_TRUE(max_l_gap > 10000);
    EXPECT_TRUE(max_r_gap <= 2); // Only +/-1 LSB TPDF dither

    // 3. Mid-call Bluetooth HFP hot-swap test: Left switches from 48kHz -> 200ms gap -> 16kHz (gen=1)
    calltap::QpcTimelineAligner hs_aligner(48000, 60.0);
    const uint64_t hs_origin = 2'000'000'000ULL;
    hs_aligner.Reset(hs_origin);
    std::vector<int16_t> hs_pcm;
    for (int p = 0; p < 100; ++p) { // 1.0 sec total
        const uint64_t pkt_qpc = hs_origin + static_cast<uint64_t>(p) * 100'000ULL;
        // Right (loopback) continuous 48kHz throughout
        calltap::AudioBlock rb;
        rb.qpc_100ns = pkt_qpc;
        rb.sample_rate = 48000;
        rb.frame_count = 480;
        for (uint32_t i = 0; i < 480; ++i) {
            rb.samples[i] = 0.35f * std::sin(2.0f * 3.14159265f * 600.0f * static_cast<float>(p * 480 + i) / 48000.0f);
        }
        hs_aligner.PushBlock(1, rb);

        // Left (mic): 0..390ms at 48kHz gen=0, 400..590ms dropout (hot-swap), 600..990ms at 16kHz BT HFP gen=1
        if (p < 40) {
            calltap::AudioBlock lb;
            lb.qpc_100ns = pkt_qpc;
            lb.sample_rate = 48000;
            lb.frame_count = 480;
            lb.generation = 0;
            for (uint32_t i = 0; i < 480; ++i) {
                lb.samples[i] = 0.4f * std::sin(2.0f * 3.14159265f * 350.0f * static_cast<float>(p * 480 + i) / 48000.0f);
            }
            hs_aligner.PushBlock(0, lb);
        } else if (p >= 60) {
            calltap::AudioBlock lb;
            lb.qpc_100ns = pkt_qpc;
            lb.sample_rate = 16000;
            lb.frame_count = 160;
            lb.generation = 1;
            for (uint32_t i = 0; i < 160; ++i) {
                lb.samples[i] = 0.4f * std::sin(2.0f * 3.14159265f * 350.0f * static_cast<float>((p - 60) * 160 + i) / 16000.0f);
            }
            hs_aligner.PushBlock(0, lb);
        }
        hs_aligner.EmitUpTo(pkt_qpc + 100'000ULL, hs_pcm);
    }
    hs_aligner.FlushFinal(hs_pcm);
    EXPECT_EQ(hs_aligner.Stats().dropped_frames, 0ULL);
    // Verify Left silent in [450ms..550ms] dropout, active again at [700ms..900ms] after 16kHz BT HFP reconnect!
    int16_t max_l_drop = 0;
    int16_t max_l_hfp = 0;
    int16_t max_r_drop = 0;
    for (size_t f = 48000 * 45 / 100; f < 48000 * 55 / 100; ++f) {
        max_l_drop = std::max<int16_t>(max_l_drop, static_cast<int16_t>(std::abs(hs_pcm[f * 2 + 0])));
        max_r_drop = std::max<int16_t>(max_r_drop, static_cast<int16_t>(std::abs(hs_pcm[f * 2 + 1])));
    }
    for (size_t f = 48000 * 70 / 100; f < 48000 * 90 / 100; ++f) {
        max_l_hfp = std::max<int16_t>(max_l_hfp, static_cast<int16_t>(std::abs(hs_pcm[f * 2 + 0])));
    }
    EXPECT_TRUE(max_l_drop <= 2);
    EXPECT_TRUE(max_r_drop > 8000);
    EXPECT_TRUE(max_l_hfp > 10000);
}

void TestTriggerEngine() {
    auto parsed = calltap::ParseAppConfigToml(calltap::GenerateDefaultConfigToml());
    EXPECT_TRUE(parsed.ok);
    calltap::AppConfig cfg = parsed.config;
    cfg.grace_period_sec = 10.0;
    cfg.min_duration_sec = 3.0;

    calltap::TargetRule render_app;
    render_app.exe = "ListenOnly.exe";
    render_app.display_name = "ListenOnly";
    render_app.trigger = calltap::TriggerMode::Render;
    render_app.render_onset_sec = 3.0;
    cfg.targets.push_back(render_app);

    calltap::TriggerEngine eng(cfg);

    // 1. Render-only notification chime on CiscoJabber (capture-triggered) must NOT trigger!
    calltap::AudioSessionSnapshot chime;
    chime.session_key = "spk1|sess1";
    chime.endpoint_id = "spk1";
    chime.flow = calltap::AudioFlow::Render;
    chime.session_pid = 100;
    chime.root_pid = 100;
    chime.root_exe = "CiscoJabber.exe";
    chime.active = true;
    auto cmds = eng.OnSessionEvent(chime, 1000);
    EXPECT_TRUE(cmds.empty());

    // 2. Capture session activates on child PID 101 -> StartRecording immediately!
    calltap::AudioSessionSnapshot mic1;
    mic1.session_key = "mic_usb|sess2";
    mic1.endpoint_id = "mic_usb";
    mic1.flow = calltap::AudioFlow::Capture;
    mic1.session_pid = 101;
    mic1.root_pid = 100;
    mic1.root_exe = "CiscoJabber.exe";
    mic1.active = true;
    cmds = eng.OnSessionEvent(mic1, 2000);
    EXPECT_EQ(cmds.size(), 1u);
    EXPECT_TRUE(cmds[0].kind == calltap::TriggerCommandKind::StartRecording);
    EXPECT_EQ(cmds[0].preferred_mic_endpoint_id, "mic_usb");
    const uint64_t jabber_rec_id = cmds[0].recording_id;

    // 3. Concurrent call starts on Zoom.exe -> independent second recording!
    calltap::AudioSessionSnapshot zoom_mic;
    zoom_mic.session_key = "mic_usb|sess3";
    zoom_mic.endpoint_id = "mic_usb";
    zoom_mic.flow = calltap::AudioFlow::Capture;
    zoom_mic.session_pid = 200;
    zoom_mic.root_pid = 200;
    zoom_mic.root_exe = "Zoom.exe";
    zoom_mic.active = true;
    cmds = eng.OnSessionEvent(zoom_mic, 3000);
    EXPECT_EQ(cmds.size(), 1u);
    EXPECT_TRUE(cmds[0].kind == calltap::TriggerCommandKind::StartRecording);
    EXPECT_TRUE(cmds[0].recording_id != jabber_rec_id);
    EXPECT_EQ(eng.ActiveRecordings().size(), 2u);

    // 4. Jabber mic drops -> enters 10s grace period (no Stop yet)
    mic1.active = false;
    cmds = eng.OnSessionEvent(mic1, 10000);
    EXPECT_TRUE(cmds.empty());
    cmds = eng.Tick(15000); // 5s into grace
    EXPECT_TRUE(cmds.empty());

    // 5. Jabber reconnects on Bluetooth HFP mic at 16s -> cancels grace & emits UpdateRecording!
    calltap::AudioSessionSnapshot mic_bt = mic1;
    mic_bt.session_key = "mic_bt_hfp|sess4";
    mic_bt.endpoint_id = "mic_bt_hfp";
    mic_bt.active = true;
    cmds = eng.OnSessionEvent(mic_bt, 16000);
    EXPECT_EQ(cmds.size(), 1u);
    EXPECT_TRUE(cmds[0].kind == calltap::TriggerCommandKind::UpdateRecording);
    EXPECT_EQ(cmds[0].recording_id, jabber_rec_id);
    EXPECT_EQ(cmds[0].preferred_mic_endpoint_id, "mic_bt_hfp");

    // 6. Jabber hangs up permanently -> stops cleanly after 10s grace period
    mic_bt.active = false;
    mic_bt.removed = true;
    EXPECT_TRUE(eng.OnSessionEvent(mic_bt, 20000).empty());
    EXPECT_TRUE(eng.Tick(29999).empty());
    cmds = eng.Tick(30000);
    EXPECT_EQ(cmds.size(), 1u);
    EXPECT_TRUE(cmds[0].kind == calltap::TriggerCommandKind::StopRecording);
    EXPECT_EQ(cmds[0].recording_id, jabber_rec_id);
    EXPECT_TRUE(cmds[0].discard_if_short);

    // 7. Render-trigger onset debounce: 2s beep ignored; 3s continuous audio starts
    calltap::AudioSessionSnapshot ren;
    ren.session_key = "spk1|listen";
    ren.endpoint_id = "spk1";
    ren.flow = calltap::AudioFlow::Render;
    ren.session_pid = 300;
    ren.root_pid = 300;
    ren.root_exe = "ListenOnly.exe";
    ren.active = true;
    EXPECT_TRUE(eng.OnSessionEvent(ren, 40000).empty());
    EXPECT_TRUE(eng.Tick(42000).empty());
    ren.active = false;
    EXPECT_TRUE(eng.OnSessionEvent(ren, 42100).empty()); // Too short -> reset
    ren.active = true;
    EXPECT_TRUE(eng.OnSessionEvent(ren, 45000).empty());
    cmds = eng.Tick(48000); // 3.0s elapsed -> starts!
    EXPECT_EQ(cmds.size(), 1u);
    EXPECT_TRUE(cmds[0].kind == calltap::TriggerCommandKind::StartRecording);

    // 8. Pause blocks new auto-triggers, but manual override still starts & never auto-discards
    eng.SetPaused(true);
    cmds = eng.StartManualRecording(999, "CustomPhone.exe", "CustomPhone", "mic_usb", 50000);
    EXPECT_EQ(cmds.size(), 1u);
    EXPECT_TRUE(cmds[0].is_manual);
    const uint64_t manual_id = cmds[0].recording_id;
    cmds = eng.StopRecordingById(manual_id, "user_stop", 51000);
    EXPECT_EQ(cmds.size(), 1u);
    EXPECT_TRUE(!cmds[0].discard_if_short);
}

} // namespace

int main() {
    std::cout << "Running CallTap core unit tests...\n";
    TestSpscRing();
    TestHashVectors();
    TestTomlAndJson();
    TestArchivePlanner();
    TestWavRf64AndCrashRepair();
    TestFlacEncoder();
    TestResamplerAndQpcAligner();
    TestTriggerEngine();

    if (g_failures == 0) {
        std::cout << "ALL TESTS PASSED!\n";
        return 0;
    }
    std::cerr << g_failures << " test assertion(s) failed.\n";
    return 1;
}
