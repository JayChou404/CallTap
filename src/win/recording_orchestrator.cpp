#include "win/recording_orchestrator.hpp"

#include "core/archive_planner.hpp"
#include "core/flac_encoder.hpp"
#include "core/hash.hpp"
#include "core/json_writer.hpp"
#include "core/logger.hpp"
#include "core/resampler.hpp"
#include "core/wav_rf64.hpp"
#include "win/com_helpers.hpp"
#include "win/mic_capture.hpp"
#include "win/process_inspector.hpp"
#include "win/process_loopback.hpp"
#include "win/session_monitor.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <queue>
#include <thread>

namespace calltap::win {
namespace {

struct PostProcessJob {
    RecordingPaths paths;
    SessionMetadata meta;
    FlacEncoderMode encoder_mode = FlacEncoderMode::Builtin;
    std::string external_flac_path;
    int compression_level = 5;
    bool keep_wav = false;
    bool write_json = true;
    std::string post_record_command;
};

bool RunExternalFlacEncoder(const std::string& flac_exe,
                            int level,
                            const std::filesystem::path& wav_path,
                            const std::filesystem::path& flac_path,
                            std::string* err_out) {
    const std::wstring wexe = Utf8ToWide(flac_exe);
    const std::wstring cmd = L"\"" + wexe + L"\" -" + std::to_wstring(std::clamp(level, 0, 8)) +
                             L" -s -f \"" + wav_path.wstring() + L"\" -o \"" + flac_path.wstring() + L"\"";

    std::wstring mutable_cmd = cmd;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    if (!CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        if (err_out) *err_out = "CreateProcessW failed for external flac.exe (err=" + std::to_string(GetLastError()) + ")";
        return false;
    }

    UniqueHandle proc(pi.hProcess);
    UniqueHandle thr(pi.hThread);
    WaitForSingleObject(proc.Get(), INFINITE);

    DWORD exit_code = 1;
    GetExitCodeProcess(proc.Get(), &exit_code);
    if (exit_code != 0) {
        if (err_out) *err_out = "External flac.exe exited with code " + std::to_string(exit_code);
        return false;
    }
    return true;
}

void LaunchPostRecordHookAsync(const std::string& expanded_cmd) {
    if (expanded_cmd.empty()) return;
    std::wstring cmdline = L"cmd.exe /c " + Utf8ToWide(expanded_cmd);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        LogInfo("Hook", "Launched post-record hook command");
    } else {
        LogWarn("Hook", "Failed launching post-record hook (err=" + std::to_string(GetLastError()) + ")");
    }
}

uint64_t QueryFreeDiskBytes(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    ULARGE_INTEGER free_avail{};
    if (GetDiskFreeSpaceExW(dir.wstring().c_str(), &free_avail, nullptr, nullptr)) {
        return free_avail.QuadPart;
    }
    return std::numeric_limits<uint64_t>::max();
}

// Extract display name from orphan filename stem "YYYYMMDD_HHMMSS_<AppName>"
std::string GuessAppFromOrphanStem(const std::string& stem) {
    // Expected prefix: 8 digits + '_' + 6 digits + '_' = 16 chars
    if (stem.size() > 16 && stem[8] == '_' && stem[15] == '_') {
        return stem.substr(16);
    }
    return "RecoveredCall";
}

class ActiveRecordingSession {
public:
    ActiveRecordingSession(uint64_t rec_id,
                           const TriggerCommand& start_cmd,
                           const RecordingPaths& paths,
                           uint32_t sample_rate,
                           bool capture_window_title,
                           SharedMicCapture* shared_mic)
        : recording_id_(rec_id),
          paths_(paths),
          sample_rate_(sample_rate),
          shared_mic_(shared_mic),
          mic_ring_(std::make_shared<AudioRingBuffer>()),
          loopback_ring_(std::make_shared<AudioRingBuffer>()),
          aligner_(sample_rate, 60.0) {
        meta_.call_id = GenerateUuidV4();
        meta_.display_name = start_cmd.display_name;
        meta_.exe = start_cmd.exe;
        meta_.root_pid = start_cmd.root_pid;
        meta_.matched_pids = start_cmd.matched_pids;
        meta_.trigger_mode = start_cmd.is_manual ? "manual" : TriggerModeToString(start_cmd.trigger_mode);
        meta_.sample_rate = sample_rate;
        meta_.bits_per_sample = kDefaultBitsPerSample;
        meta_.channels = kDefaultChannels;
        start_time_ = std::chrono::system_clock::now();
        meta_.start_utc = FormatUtcIso8601(start_time_);

        if (capture_window_title) {
            meta_.window_title = ProcessInspector::GetBestWindowTitleForProcessTree(
                start_cmd.root_pid, start_cmd.matched_pids);
        }
        preferred_mic_endpoint_ = start_cmd.preferred_mic_endpoint_id;
    }

    ~ActiveRecordingSession() {
        StopAndFinalize(false, 0.0);
    }

    bool Start(std::string* err_out) {
        if (!wav_.Open(paths_.wav_recording_path, sample_rate_, kDefaultChannels, kDefaultBitsPerSample,
                       StreamingRf64WavWriter::kDefaultRf64Threshold, err_out)) {
            return false;
        }

        aligner_.Reset(QpcNow100ns());

        shared_mic_->AddSubscriber(recording_id_, mic_ring_, preferred_mic_endpoint_);
        if (!loopback_.Start(meta_.root_pid, sample_rate_, loopback_ring_)) {
            LogWarn("Session", "ProcessLoopback failed to start for PID " + std::to_string(meta_.root_pid) +
                                   "; recording near-end mic only");
        }

        stopping_.store(false, std::memory_order_release);
        mixer_thread_ = std::thread([this]() { MixerLoop(); });
        LogInfo("Session", "Recording started [" + meta_.display_name + " PID=" +
                               std::to_string(meta_.root_pid) + "] -> " +
                               PathToUtf8(paths_.wav_recording_path));
        return true;
    }

    void UpdateMetadata(const std::vector<uint32_t>& matched_pids,
                        const std::string& new_preferred_mic,
                        bool capture_window_title) {
        {
            std::lock_guard<std::mutex> lk(meta_mtx_);
            for (uint32_t p : matched_pids) {
                if (std::find(meta_.matched_pids.begin(), meta_.matched_pids.end(), p) == meta_.matched_pids.end()) {
                    meta_.matched_pids.push_back(p);
                }
            }
            if (capture_window_title && meta_.window_title.empty()) {
                meta_.window_title = ProcessInspector::GetBestWindowTitleForProcessTree(
                    meta_.root_pid, meta_.matched_pids);
            }
        }
        if (!new_preferred_mic.empty() && new_preferred_mic != preferred_mic_endpoint_) {
            preferred_mic_endpoint_ = new_preferred_mic;
            shared_mic_->UpdatePreferredEndpoint(recording_id_, new_preferred_mic);
        }
    }

    void RecordMicDeviceUsed(const std::string& friendly_name, bool is_hot_swap) {
        std::lock_guard<std::mutex> lk(meta_mtx_);
        if (!friendly_name.empty() &&
            std::find(meta_.health.mic_devices.begin(), meta_.health.mic_devices.end(), friendly_name) ==
                meta_.health.mic_devices.end()) {
            meta_.health.mic_devices.push_back(friendly_name);
        }
        if (is_hot_swap) {
            ++meta_.health.mic_hot_swaps;
        }
    }

    // Stops capture + mixer, finalizes WAV header. Returns true if valid and ready for post-processing;
    // returns false if discarded due to short trigger duration.
    bool StopAndFinalize(bool discard_if_short, double min_duration_sec) {
        if (finalized_.exchange(true)) {
            return false;
        }

        // Stop capture producers first, then join mixer so remaining buffered packets flush cleanly
        loopback_.Stop();
        shared_mic_->RemoveSubscriber(recording_id_);

        stopping_.store(true, std::memory_order_release);
        if (mixer_thread_.joinable()) {
            mixer_thread_.join();
        }

        const auto end_time = std::chrono::system_clock::now();
        const AlignerStats st = aligner_.Stats();
        const uint64_t frames = wav_.TotalFrames();
        const double duration_sec = (sample_rate_ > 0)
                                        ? static_cast<double>(frames) / static_cast<double>(sample_rate_)
                                        : 0.0;

        {
            std::lock_guard<std::mutex> lk(meta_mtx_);
            meta_.end_utc = FormatUtcIso8601(end_time);
            meta_.duration_sec = duration_sec;
            meta_.total_frames = frames;
            meta_.health.mic_drift_ppm_avg = st.left_drift_ppm_avg;
            meta_.health.loopback_drift_ppm_avg = st.right_drift_ppm_avg;
            meta_.health.discontinuity_events = st.discontinuity_events;
            meta_.health.dropped_frames =
                st.dropped_frames + mic_ring_->DroppedCount() + loopback_ring_->DroppedCount();
        }

        if (discard_if_short && duration_sec < min_duration_sec) {
            std::error_code ec;
            std::filesystem::remove(paths_.wav_recording_path, ec);
            LogInfo("Session", "Discarded short recording (" + std::to_string(duration_sec) +
                                   "s < " + std::to_string(min_duration_sec) + "s) for " + meta_.display_name);
            return false;
        }

        LogInfo("Session", "Recording finalized [" + meta_.display_name + "] duration=" +
                               std::to_string(duration_sec) + "s frames=" + std::to_string(frames));
        return frames > 0;
    }

    const RecordingPaths& Paths() const noexcept { return paths_; }
    SessionMetadata CopyMetadata() const {
        std::lock_guard<std::mutex> lk(meta_mtx_);
        return meta_;
    }

private:
    void MixerLoop() {
        std::vector<int16_t> pcm_out;
        pcm_out.reserve(4800 * 2);
        AudioBlock blk{};
        auto last_flush = std::chrono::steady_clock::now();

        while (!stopping_.load(std::memory_order_acquire)) {
            bool got_any = false;
            while (mic_ring_->TryPop(blk)) {
                aligner_.PushBlock(0, blk);
                got_any = true;
            }
            while (loopback_ring_->TryPop(blk)) {
                aligner_.PushBlock(1, blk);
                got_any = true;
            }

            pcm_out.clear();
            const size_t emitted = aligner_.EmitUpTo(QpcNow100ns(), pcm_out);
            if (emitted > 0) {
                std::string err;
                if (!wav_.WriteFrames(pcm_out.data(), emitted, &err)) {
                    LogError("Session", "WAV write failed: " + err);
                }
            }

            const auto now = std::chrono::steady_clock::now();
            if (now - last_flush >= std::chrono::seconds(2)) {
                wav_.FlushHeader(nullptr);
                last_flush = now;
            }

            if (!got_any && emitted == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }

        // Drain final packets and flush aligner tail cleanly
        while (mic_ring_->TryPop(blk)) {
            aligner_.PushBlock(0, blk);
        }
        while (loopback_ring_->TryPop(blk)) {
            aligner_.PushBlock(1, blk);
        }
        pcm_out.clear();
        const size_t tail = aligner_.FlushFinal(pcm_out);
        if (tail > 0) {
            wav_.WriteFrames(pcm_out.data(), tail, nullptr);
        }
        wav_.Finalize(nullptr);
    }

    uint64_t recording_id_ = 0;
    RecordingPaths paths_;
    uint32_t sample_rate_ = kDefaultSampleRate;
    SharedMicCapture* shared_mic_ = nullptr;
    std::string preferred_mic_endpoint_;

    std::shared_ptr<AudioRingBuffer> mic_ring_;
    std::shared_ptr<AudioRingBuffer> loopback_ring_;
    ProcessLoopbackCapture loopback_;
    QpcTimelineAligner aligner_;
    StreamingRf64WavWriter wav_;

    mutable std::mutex meta_mtx_;
    std::chrono::system_clock::time_point start_time_;
    SessionMetadata meta_;

    std::atomic<bool> stopping_{false};
    std::atomic<bool> finalized_{false};
    std::thread mixer_thread_;
};

} // namespace

struct RecordingOrchestrator::Impl {
    Impl(std::filesystem::path base_dir, AppConfig cfg)
        : base_dir_(std::move(base_dir)),
          config_(std::move(cfg)),
          trigger_(config_) {}

    std::filesystem::path ResolveRecordingsDirLocked() const {
        std::filesystem::path p = Utf8ToPath(config_.recordings_dir);
        if (p.is_relative()) {
            p = base_dir_ / p;
        }
        return p;
    }

    void CheckDiskSpaceAndWarn(const std::filesystem::path& rec_dir, uint32_t warn_gb) {
        if (warn_gb == 0) return;
        const uint64_t free_bytes = QueryFreeDiskBytes(rec_dir);
        const uint64_t threshold = static_cast<uint64_t>(warn_gb) * 1024ULL * 1024ULL * 1024ULL;
        if (free_bytes < threshold) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_disk_warn_ >= std::chrono::minutes(15)) {
                last_disk_warn_ = now;
                const double free_gb = static_cast<double>(free_bytes) / (1024.0 * 1024.0 * 1024.0);
                char msg[160];
                std::snprintf(msg, sizeof(msg),
                              "Disk free space is low (%.2f GB remaining, threshold %u GB). "
                              "CallTap never deletes historical recordings automatically.",
                              free_gb, warn_gb);
                LogWarn("DiskGuard", msg);
                if (on_notification_) {
                    on_notification_("CallTap — Low Disk Space Warning", msg, true);
                }
            }
        }
    }

    void ExecuteCommands(const std::vector<TriggerCommand>& cmds) {
        bool status_changed = false;

        for (const auto& cmd : cmds) {
            switch (cmd.kind) {
                case TriggerCommandKind::StartRecording: {
                    std::filesystem::path rec_dir;
                    AppConfig cfg_copy;
                    {
                        std::lock_guard<std::mutex> lk(mtx_);
                        cfg_copy = config_;
                        rec_dir = ResolveRecordingsDirLocked();
                    }

                    CheckDiskSpaceAndWarn(rec_dir, cfg_copy.low_disk_warn_gb);
                    const RecordingPaths paths = PlanRecordingPaths(
                        rec_dir, cmd.display_name, std::chrono::system_clock::now());

                    auto session = std::make_unique<ActiveRecordingSession>(
                        cmd.recording_id, cmd, paths, cfg_copy.sample_rate,
                        cfg_copy.capture_window_title, &shared_mic_);

                    std::string err;
                    if (session->Start(&err)) {
                        std::lock_guard<std::mutex> lk(sessions_mtx_);
                        sessions_.emplace(cmd.recording_id, std::move(session));
                        status_changed = true;
                    } else {
                        LogError("Orchestrator", "Failed starting session for " + cmd.display_name + ": " + err);
                    }
                    break;
                }

                case TriggerCommandKind::UpdateRecording: {
                    bool cap_title = true;
                    {
                        std::lock_guard<std::mutex> lk(mtx_);
                        cap_title = config_.capture_window_title;
                    }
                    std::lock_guard<std::mutex> lk(sessions_mtx_);
                    auto it = sessions_.find(cmd.recording_id);
                    if (it != sessions_.end()) {
                        it->second->UpdateMetadata(cmd.matched_pids, cmd.preferred_mic_endpoint_id, cap_title);
                    }
                    break;
                }

                case TriggerCommandKind::StopRecording: {
                    std::unique_ptr<ActiveRecordingSession> session;
                    {
                        std::lock_guard<std::mutex> lk(sessions_mtx_);
                        auto it = sessions_.find(cmd.recording_id);
                        if (it != sessions_.end()) {
                            session = std::move(it->second);
                            sessions_.erase(it);
                            status_changed = true;
                        }
                    }
                    if (session) {
                        if (session->StopAndFinalize(cmd.discard_if_short, cmd.min_duration_sec)) {
                            PostProcessJob job;
                            job.paths = session->Paths();
                            job.meta = session->CopyMetadata();
                            {
                                std::lock_guard<std::mutex> lk(mtx_);
                                job.encoder_mode = config_.flac_encoder;
                                job.external_flac_path = config_.external_flac_path;
                                job.compression_level = config_.flac_compression_level;
                                job.keep_wav = config_.keep_wav;
                                job.write_json = config_.write_metadata_json;
                                job.post_record_command = config_.post_record_command;
                            }
                            EnqueuePostJob(std::move(job));
                        }
                    }
                    break;
                }
            }
        }

        if (status_changed && on_status_changed_) {
            on_status_changed_();
        }
    }

    void EnqueuePostJob(PostProcessJob job) {
        {
            std::lock_guard<std::mutex> lk(post_mtx_);
            post_queue_.push(std::move(job));
        }
        post_cv_.notify_one();
        if (on_status_changed_) {
            on_status_changed_();
        }
    }

    void ProcessSinglePostJob(PostProcessJob& job) {
        std::filesystem::path final_audio_path;
        std::string final_format = "wav";

        if (job.encoder_mode == FlacEncoderMode::None) {
            std::error_code ec;
            std::filesystem::rename(job.paths.wav_recording_path, job.paths.wav_final_path, ec);
            if (ec) {
                LogError("PostProcessor", "Failed renaming WAV recording: " + ec.message());
                return;
            }
            final_audio_path = job.paths.wav_final_path;
            final_format = "wav";
        } else {
            bool flac_ok = false;
            std::string err;
            FlacEncodeStats fstats{};

            if (job.encoder_mode == FlacEncoderMode::External) {
                flac_ok = RunExternalFlacEncoder(job.external_flac_path, job.compression_level,
                                                 job.paths.wav_recording_path, job.paths.flac_final_path, &err);
                if (!flac_ok) {
                    LogWarn("PostProcessor", "External flac.exe failed (" + err +
                                                 "); falling back to built-in RFC 9639 encoder");
                }
            }

            if (!flac_ok) {
                err.clear();
                flac_ok = EncodeWavFileToFlac(job.paths.wav_recording_path, job.paths.flac_final_path,
                                              job.compression_level, &fstats, &err);
            }

            if (flac_ok) {
                final_audio_path = job.paths.flac_final_path;
                final_format = "flac";
                std::error_code ec;
                if (job.keep_wav) {
                    std::filesystem::rename(job.paths.wav_recording_path, job.paths.wav_final_path, ec);
                } else {
                    std::filesystem::remove(job.paths.wav_recording_path, ec);
                }
                LogInfo("PostProcessor", "Encoded FLAC: " + PathToUtf8(final_audio_path) +
                                             (fstats.output_flac_bytes > 0
                                                  ? (" (" + std::to_string(fstats.output_flac_bytes / 1024) + " KB)")
                                                  : ""));
            } else {
                LogError("PostProcessor", "FLAC encoding failed (" + err + "); preserving raw WAV");
                std::error_code ec;
                std::filesystem::rename(job.paths.wav_recording_path, job.paths.wav_final_path, ec);
                final_audio_path = job.paths.wav_final_path;
                final_format = "wav";
            }
        }

        job.meta.audio_filename = PathToUtf8(final_audio_path.filename());
        job.meta.audio_format = final_format;
        if (auto sha = Sha256::HashFileHex(final_audio_path)) {
            job.meta.sha256 = *sha;
        }

        std::string json_path_utf8;
        if (job.write_json) {
            std::string jerr;
            if (WriteSessionMetadataAtomic(job.paths.json_path, job.meta, &jerr)) {
                json_path_utf8 = PathToUtf8(job.paths.json_path);
            } else {
                LogWarn("PostProcessor", "Failed writing JSON metadata: " + jerr);
            }
        }

        if (!job.post_record_command.empty()) {
            const std::string expanded = ExpandPostRecordCommand(
                job.post_record_command,
                PathToUtf8(final_audio_path),
                json_path_utf8,
                job.meta.display_name,
                job.meta.duration_sec);
            LaunchPostRecordHookAsync(expanded);
        }
    }

    void PostWorkerLoop() {
        while (true) {
            PostProcessJob job;
            {
                std::unique_lock<std::mutex> lk(post_mtx_);
                post_cv_.wait(lk, [&]() { return post_stopping_ || !post_queue_.empty(); });
                if (post_stopping_ && post_queue_.empty()) {
                    break;
                }
                job = std::move(post_queue_.front());
                post_queue_.pop();
                post_busy_ = true;
            }

            ProcessSinglePostJob(job);

            {
                std::lock_guard<std::mutex> lk(post_mtx_);
                post_busy_ = false;
            }
            if (on_status_changed_) {
                on_status_changed_();
            }
        }
    }

    void TickLoop() {
        while (!tick_stopping_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            if (tick_stopping_.load(std::memory_order_acquire)) break;

            std::vector<TriggerCommand> cmds;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                cmds = trigger_.Tick(QpcNowMs());
            }
            if (!cmds.empty()) {
                ExecuteCommands(cmds);
            }
        }
    }

    size_t ScanAndRecoverOrphans() {
        std::filesystem::path rec_dir;
        AppConfig cfg_copy;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            rec_dir = ResolveRecordingsDirLocked();
            cfg_copy = config_;
        }

        std::error_code ec;
        if (!std::filesystem::exists(rec_dir, ec)) {
            return 0;
        }

        size_t recovered = 0;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(rec_dir, ec)) {
            if (!entry.is_regular_file()) continue;
            const std::string fname = PathToUtf8(entry.path().filename());
            static constexpr std::string_view kSuffix = ".wav.recording";
            if (fname.size() <= kSuffix.size() ||
                fname.compare(fname.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
                continue;
            }

            WavInfo info{};
            std::string err;
            if (!RepairOrphanWavRecording(entry.path(), info, &err)) {
                LogWarn("CrashRecovery", "Skipping unrecoverable orphan " + PathToUtf8(entry.path()) + ": " + err);
                continue;
            }
            if (info.total_frames == 0) {
                std::filesystem::remove(entry.path(), ec);
                continue;
            }

            const std::string stem = fname.substr(0, fname.size() - kSuffix.size());
            const auto dir = entry.path().parent_path();

            PostProcessJob job;
            job.paths.directory = dir;
            job.paths.stem = stem;
            job.paths.wav_recording_path = entry.path();
            job.paths.wav_final_path = dir / Utf8ToPath(stem + ".wav");
            job.paths.flac_final_path = dir / Utf8ToPath(stem + ".flac");
            job.paths.json_path = dir / Utf8ToPath(stem + ".json");

            job.meta.call_id = GenerateUuidV4();
            job.meta.display_name = GuessAppFromOrphanStem(stem);
            job.meta.exe = job.meta.display_name;
            job.meta.trigger_mode = "recovered";
            job.meta.sample_rate = info.sample_rate;
            job.meta.bits_per_sample = info.bits_per_sample;
            job.meta.channels = info.channels;
            job.meta.total_frames = info.total_frames;
            job.meta.duration_sec = (info.sample_rate > 0)
                                        ? static_cast<double>(info.total_frames) / static_cast<double>(info.sample_rate)
                                        : 0.0;
            job.meta.end_utc = FormatUtcIso8601(std::chrono::system_clock::now());
            job.meta.health.recovered_from_crash = true;

            job.encoder_mode = cfg_copy.flac_encoder;
            job.external_flac_path = cfg_copy.external_flac_path;
            job.compression_level = cfg_copy.flac_compression_level;
            job.keep_wav = cfg_copy.keep_wav;
            job.write_json = cfg_copy.write_metadata_json;
            job.post_record_command = cfg_copy.post_record_command;

            LogInfo("CrashRecovery", "Recovered orphaned recording: " + PathToUtf8(entry.path()) +
                                         " (" + std::to_string(job.meta.duration_sec) + "s)");
            EnqueuePostJob(std::move(job));
            ++recovered;
        }
        return recovered;
    }

    std::filesystem::path base_dir_;
    mutable std::mutex mtx_;
    AppConfig config_;
    TriggerEngine trigger_;

    std::mutex sessions_mtx_;
    std::map<uint64_t, std::unique_ptr<ActiveRecordingSession>> sessions_;

    SharedMicCapture shared_mic_;
    SessionMonitor session_monitor_;

    StatusChangedCallback on_status_changed_;
    NotificationCallback on_notification_;
    std::chrono::steady_clock::time_point last_disk_warn_{std::chrono::steady_clock::now() - std::chrono::hours(1)};

    std::atomic<bool> tick_stopping_{false};
    std::thread tick_thread_;

    mutable std::mutex post_mtx_;
    std::condition_variable post_cv_;
    std::queue<PostProcessJob> post_queue_;
    bool post_busy_ = false;
    bool post_stopping_ = false;
    std::thread post_thread_;
};

RecordingOrchestrator::RecordingOrchestrator(std::filesystem::path base_dir, AppConfig initial_config)
    : impl_(std::make_unique<Impl>(std::move(base_dir), std::move(initial_config))) {}

RecordingOrchestrator::~RecordingOrchestrator() {
    Stop();
}

bool RecordingOrchestrator::Start(StatusChangedCallback on_status_changed, NotificationCallback on_notification) {
    impl_->on_status_changed_ = std::move(on_status_changed);
    impl_->on_notification_ = std::move(on_notification);

    // Start background FLAC/JSON post-processor thread
    impl_->post_stopping_ = false;
    impl_->post_thread_ = std::thread([this]() { impl_->PostWorkerLoop(); });

    // Scan and recover any orphaned recordings from previous unexpected shutdowns
    const size_t recovered = impl_->ScanAndRecoverOrphans();
    if (recovered > 0 && impl_->on_notification_) {
        impl_->on_notification_("CallTap — Crash Recovery",
                                "Recovered " + std::to_string(recovered) +
                                    " interrupted recording(s) and queued lossless FLAC conversion.",
                                false);
    }

    // Configure shared microphone engine
    {
        std::lock_guard<std::mutex> lk(impl_->mtx_);
        impl_->shared_mic_.Configure(
            impl_->config_.mic_processing,
            impl_->config_.mic_device_id,
            impl_->config_.follow_target_mic,
            [this](const std::string& friendly_name, bool is_hot_swap) {
                std::lock_guard<std::mutex> slk(impl_->sessions_mtx_);
                for (auto& [id, sess] : impl_->sessions_) {
                    sess->RecordMicDeviceUsed(friendly_name, is_hot_swap);
                }
            });
    }

    // Start grace-period & onset tick thread
    impl_->tick_stopping_.store(false, std::memory_order_release);
    impl_->tick_thread_ = std::thread([this]() { impl_->TickLoop(); });

    // Start Windows Core Audio full-endpoint session monitor
    auto matcher = [this](const std::string& exe) {
        std::lock_guard<std::mutex> lk(impl_->mtx_);
        return impl_->trigger_.MatchExecutable(exe) != nullptr;
    };

    impl_->session_monitor_.Start(
        std::move(matcher),
        [this](const AudioSessionSnapshot& snap) {
            std::vector<TriggerCommand> cmds;
            {
                std::lock_guard<std::mutex> lk(impl_->mtx_);
                cmds = impl_->trigger_.OnSessionEvent(snap, QpcNowMs());
            }
            if (!cmds.empty()) {
                impl_->ExecuteCommands(cmds);
            }
        },
        [this](uint32_t root_pid, float peak) {
            std::vector<TriggerCommand> cmds;
            {
                std::lock_guard<std::mutex> lk(impl_->mtx_);
                cmds = impl_->trigger_.OnRenderMeter(root_pid, peak, QpcNowMs());
            }
            if (!cmds.empty()) {
                impl_->ExecuteCommands(cmds);
            }
        },
        [this](AudioFlow flow, const std::string& new_id) {
            if (flow == AudioFlow::Capture) {
                impl_->shared_mic_.NotifyDefaultCaptureChanged(new_id);
            }
        });

    LogInfo("Orchestrator", "CallTap engine started");
    return true;
}

void RecordingOrchestrator::Stop() {
    if (!impl_) return;

    impl_->session_monitor_.Stop();
    impl_->tick_stopping_.store(true, std::memory_order_release);
    if (impl_->tick_thread_.joinable()) {
        impl_->tick_thread_.join();
    }

    StopAllRecordings();
    impl_->shared_mic_.Stop();

    {
        std::lock_guard<std::mutex> lk(impl_->post_mtx_);
        impl_->post_stopping_ = true;
    }
    impl_->post_cv_.notify_all();
    if (impl_->post_thread_.joinable()) {
        impl_->post_thread_.join();
    }

    Logger::Instance().Flush();
}

bool RecordingOrchestrator::ReloadConfig(const AppConfig& new_config) {
    {
        std::lock_guard<std::mutex> lk(impl_->mtx_);
        impl_->config_ = new_config;
        impl_->trigger_.UpdateConfig(new_config);
        Logger::Instance().SetLevel(new_config.log_level);
    }

    impl_->shared_mic_.Configure(
        new_config.mic_processing,
        new_config.mic_device_id,
        new_config.follow_target_mic,
        [this](const std::string& friendly_name, bool is_hot_swap) {
            std::lock_guard<std::mutex> slk(impl_->sessions_mtx_);
            for (auto& [id, sess] : impl_->sessions_) {
                sess->RecordMicDeviceUsed(friendly_name, is_hot_swap);
            }
        });

    impl_->session_monitor_.UpdateWhitelistMatcher([this](const std::string& exe) {
        std::lock_guard<std::mutex> lk(impl_->mtx_);
        return impl_->trigger_.MatchExecutable(exe) != nullptr;
    });

    if (impl_->on_status_changed_) {
        impl_->on_status_changed_();
    }
    LogInfo("Orchestrator", "Reloaded configuration (" + std::to_string(new_config.targets.size()) + " targets)");
    return true;
}

void RecordingOrchestrator::SetPaused(bool paused) {
    {
        std::lock_guard<std::mutex> lk(impl_->mtx_);
        impl_->trigger_.SetPaused(paused);
    }
    LogInfo("Orchestrator", paused ? "Auto-trigger paused" : "Auto-trigger resumed");
    if (impl_->on_status_changed_) {
        impl_->on_status_changed_();
    }
}

bool RecordingOrchestrator::IsPaused() const {
    std::lock_guard<std::mutex> lk(impl_->mtx_);
    return impl_->trigger_.IsPaused();
}

void RecordingOrchestrator::StartManualRecording(uint32_t root_pid,
                                                 const std::string& exe,
                                                 const std::string& display_name) {
    std::vector<TriggerCommand> cmds;
    {
        std::lock_guard<std::mutex> lk(impl_->mtx_);
        cmds = impl_->trigger_.StartManualRecording(root_pid, exe, display_name, "", QpcNowMs());
    }
    impl_->ExecuteCommands(cmds);
}

void RecordingOrchestrator::StopRecording(uint64_t recording_id) {
    std::vector<TriggerCommand> cmds;
    {
        std::lock_guard<std::mutex> lk(impl_->mtx_);
        cmds = impl_->trigger_.StopRecordingById(recording_id, "user_stop", QpcNowMs());
    }
    impl_->ExecuteCommands(cmds);
}

void RecordingOrchestrator::StopAllRecordings() {
    std::vector<TriggerCommand> cmds;
    {
        std::lock_guard<std::mutex> lk(impl_->mtx_);
        cmds = impl_->trigger_.StopAll("shutdown_or_stop_all", QpcNowMs());
    }
    impl_->ExecuteCommands(cmds);
}

size_t RecordingOrchestrator::RunCrashRecoveryScan() {
    return impl_->ScanAndRecoverOrphans();
}

std::filesystem::path RecordingOrchestrator::RecordingsDirectory() const {
    std::lock_guard<std::mutex> lk(impl_->mtx_);
    return impl_->ResolveRecordingsDirLocked();
}

OrchestratorStatus RecordingOrchestrator::GetStatus() const {
    OrchestratorStatus st;
    {
        std::lock_guard<std::mutex> lk(impl_->mtx_);
        st.paused = impl_->trigger_.IsPaused();
        st.monitored_target_count = impl_->config_.targets.size();
        st.active_recordings = impl_->trigger_.ActiveRecordings();
    }
    {
        std::lock_guard<std::mutex> lk(impl_->post_mtx_);
        st.pending_post_jobs = impl_->post_queue_.size() + (impl_->post_busy_ ? 1 : 0);
    }
    return st;
}

} // namespace calltap::win
