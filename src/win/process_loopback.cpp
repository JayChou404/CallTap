#include "win/process_loopback.hpp"

#include "core/logger.hpp"
#include "win/com_helpers.hpp"

#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <propidl.h>

#include <algorithm>
#include <cstring>

namespace calltap::win {
namespace {

// Zero-dependency agile COM completion handler required by ActivateAudioInterfaceAsync.
class LoopbackActivationHandler final : public IActivateAudioInterfaceCompletionHandler,
                                        public IAgileObject {
public:
    explicit LoopbackActivationHandler(HANDLE ready_event) : ready_event_(ready_event) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return ref_.fetch_add(1, std::memory_order_relaxed) + 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IAgileObject)) {
            *ppv = static_cast<IAgileObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
        HRESULT hr_activate = E_FAIL;
        ComPtr<IUnknown> unk;
        HRESULT hr = operation->GetActivateResult(&hr_activate, unk.ReleaseAndGetAddressOf());
        if (SUCCEEDED(hr) && SUCCEEDED(hr_activate) && unk) {
            hr = unk.As(audio_client_);
            result_hr_ = hr;
        } else {
            result_hr_ = FAILED(hr) ? hr : hr_activate;
        }
        SetEvent(ready_event_);
        return S_OK;
    }

    HRESULT ResultHr() const noexcept { return result_hr_; }
    ComPtr<IAudioClient> Client() const noexcept { return audio_client_; }

private:
    std::atomic<ULONG> ref_{1};
    HANDLE ready_event_ = nullptr;
    HRESULT result_hr_ = E_FAIL;
    ComPtr<IAudioClient> audio_client_;
};

WAVEFORMATEX MakeFloatStereoFormat(uint32_t sr) {
    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = sr;
    wfx.wBitsPerSample = 32;
    wfx.nBlockAlign = static_cast<WORD>(wfx.nChannels * (wfx.wBitsPerSample / 8));
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
    wfx.cbSize = 0;
    return wfx;
}

WAVEFORMATEX MakePcm16StereoFormat(uint32_t sr) {
    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = sr;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = static_cast<WORD>(wfx.nChannels * (wfx.wBitsPerSample / 8));
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
    wfx.cbSize = 0;
    return wfx;
}

bool IsProcessStillAlive(uint32_t pid) {
    UniqueHandle h(OpenProcess(SYNCHRONIZE, FALSE, pid));
    if (!h) {
        // ACCESS_DENIED still implies process exists; only treat WAIT_OBJECT_0 as exited
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    return WaitForSingleObject(h.Get(), 0) == WAIT_TIMEOUT;
}

} // namespace

ProcessLoopbackCapture::~ProcessLoopbackCapture() {
    Stop();
}

bool ProcessLoopbackCapture::Start(uint32_t target_root_pid,
                                   uint32_t capture_sample_rate,
                                   std::shared_ptr<AudioRingBuffer> output_ring) {
    Stop();
    if (target_root_pid == 0 || !output_ring) {
        return false;
    }
    target_root_pid_ = target_root_pid;
    capture_sample_rate_ = capture_sample_rate > 0 ? capture_sample_rate : kDefaultSampleRate;
    output_ring_ = std::move(output_ring);
    stop_requested_.store(false, std::memory_order_release);

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) {
        return false;
    }
    stop_event_ = ev;
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this]() { ThreadMain(); });
    return true;
}

void ProcessLoopbackCapture::Stop() {
    stop_requested_.store(true, std::memory_order_release);
    if (stop_event_) {
        SetEvent(static_cast<HANDLE>(stop_event_));
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (stop_event_) {
        CloseHandle(static_cast<HANDLE>(stop_event_));
        stop_event_ = nullptr;
    }
    running_.store(false, std::memory_order_release);
}

void ProcessLoopbackCapture::ThreadMain() {
    ScopedComInit com(COINIT_MULTITHREADED);
    if (!com.Ok()) {
        LogError("ProcessLoopback", "CoInitializeEx(MTA) failed: " + FormatHResult(com.Result()));
        running_.store(false, std::memory_order_release);
        return;
    }

    ScopedMmcssThread mmcss(L"Pro Audio");
    const HANDLE stop_h = static_cast<HANDLE>(stop_event_);
    uint32_t generation = 0;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        UniqueHandle activated_event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        UniqueHandle sample_ready_event(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!activated_event || !sample_ready_event) {
            break;
        }

        AUDIOCLIENT_ACTIVATION_PARAMS params{};
        params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        params.ProcessLoopbackParams.TargetProcessId = target_root_pid_;
        params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

        PROPVARIANT activate_pv{};
        activate_pv.vt = VT_BLOB;
        activate_pv.blob.cbSize = sizeof(params);
        activate_pv.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

        ComPtr<LoopbackActivationHandler> handler;
        handler.Attach(new LoopbackActivationHandler(activated_event.Get()));
        ComPtr<IActivateAudioInterfaceAsyncOperation> async_op;

        HRESULT hr = ActivateAudioInterfaceAsync(
            VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
            __uuidof(IAudioClient),
            &activate_pv,
            handler.Get(),
            async_op.ReleaseAndGetAddressOf());

        if (FAILED(hr)) {
            LogError("ProcessLoopback", "ActivateAudioInterfaceAsync failed for PID " +
                                            std::to_string(target_root_pid_) + ": " + FormatHResult(hr));
            break;
        }

        HANDLE init_waits[2] = {stop_h, activated_event.Get()};
        const DWORD wait_res = WaitForMultipleObjects(2, init_waits, FALSE, 5000);
        if (wait_res == WAIT_OBJECT_0 || stop_requested_.load(std::memory_order_acquire)) {
            break;
        }
        if (wait_res != WAIT_OBJECT_0 + 1) {
            LogError("ProcessLoopback", "Timed out waiting for VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK activation");
            break;
        }

        ComPtr<IAudioClient> client = handler->Client();
        if (FAILED(handler->ResultHr()) || !client) {
            LogError("ProcessLoopback", "Activation result failed for PID " +
                                            std::to_string(target_root_pid_) + ": " +
                                            FormatHResult(handler->ResultHr()));
            break;
        }

        // NOTE: VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK does NOT implement GetMixFormat() or IsFormatSupported().
        // Try 48kHz float32 stereo first, then cleanly fall back to 16-bit PCM stereo across Win11 builds.
        bool is_float_format = true;
        WAVEFORMATEX wfx = MakeFloatStereoFormat(capture_sample_rate_);
        hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            0,
            0,
            &wfx,
            nullptr);

        if (FAILED(hr)) {
            is_float_format = false;
            wfx = MakePcm16StereoFormat(capture_sample_rate_);
            hr = client->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                0,
                0,
                &wfx,
                nullptr);
        }
        if (FAILED(hr)) {
            is_float_format = false;
            wfx = MakePcm16StereoFormat(capture_sample_rate_);
            hr = client->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                200000, // 20 ms shared buffer fallback
                0,
                &wfx,
                nullptr);
        }
        if (FAILED(hr)) {
            LogError("ProcessLoopback", "IAudioClient::Initialize failed for PID " +
                                            std::to_string(target_root_pid_) + ": " + FormatHResult(hr));
            break;
        }

        hr = client->SetEventHandle(sample_ready_event.Get());
        if (FAILED(hr)) {
            LogError("ProcessLoopback", "SetEventHandle failed: " + FormatHResult(hr));
            break;
        }

        ComPtr<IAudioCaptureClient> capture;
        hr = client->GetService(__uuidof(IAudioCaptureClient), capture.ReleaseAndGetVoidAddressOf());
        if (FAILED(hr) || !capture) {
            LogError("ProcessLoopback", "GetService(IAudioCaptureClient) failed: " + FormatHResult(hr));
            break;
        }

        hr = client->Start();
        if (FAILED(hr)) {
            LogError("ProcessLoopback", "IAudioClient::Start failed: " + FormatHResult(hr));
            break;
        }

        LogInfo("ProcessLoopback", "Started process-tree loopback capture for PID " +
                                       std::to_string(target_root_pid_) + " (" +
                                       std::to_string(capture_sample_rate_) + " Hz " +
                                       (is_float_format ? "f32" : "s16") + ")");

        bool need_restart = false;
        HANDLE loop_waits[2] = {stop_h, sample_ready_event.Get()};

        while (!stop_requested_.load(std::memory_order_acquire)) {
            const DWORD w = WaitForMultipleObjects(2, loop_waits, FALSE, 50);
            if (w == WAIT_OBJECT_0) {
                break;
            }
            if (w != WAIT_OBJECT_0 + 1 && w != WAIT_TIMEOUT) {
                need_restart = true;
                break;
            }

            UINT32 packet_frames = 0;
            while (true) {
                hr = capture->GetNextPacketSize(&packet_frames);
                if (FAILED(hr)) {
                    LogWarn("ProcessLoopback", "GetNextPacketSize failed: " + FormatHResult(hr));
                    need_restart = true;
                    break;
                }
                if (packet_frames == 0) {
                    break;
                }

                BYTE* data = nullptr;
                UINT32 num_frames = 0;
                DWORD flags = 0;
                UINT64 dev_pos = 0;
                UINT64 qpc_pos = 0;
                hr = capture->GetBuffer(&data, &num_frames, &flags, &dev_pos, &qpc_pos);
                if (FAILED(hr)) {
                    LogWarn("ProcessLoopback", "GetBuffer failed: " + FormatHResult(hr));
                    need_restart = true;
                    break;
                }

                if (num_frames > 0) {
                    const uint64_t packet_dur_100ns =
                        (static_cast<uint64_t>(num_frames) * 10'000'000ULL) / capture_sample_rate_;
                    if (qpc_pos == 0) {
                        const uint64_t now = QpcNow100ns();
                        qpc_pos = (now > packet_dur_100ns) ? (now - packet_dur_100ns) : now;
                    }

                    const bool is_silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr;
                    const bool is_discont = (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;

                    UINT32 offset = 0;
                    while (offset < num_frames) {
                        const UINT32 chunk = std::min<UINT32>(num_frames - offset, kMaxBlockFrames);
                        AudioBlock* slot = output_ring_->PreparePush();
                        if (slot) {
                            slot->qpc_100ns = qpc_pos +
                                              (static_cast<uint64_t>(offset) * 10'000'000ULL) / capture_sample_rate_;
                            slot->sample_rate = capture_sample_rate_;
                            slot->frame_count = chunk;
                            slot->generation = generation;
                            slot->silent = is_silent;
                            slot->discontinuity = (offset == 0) && is_discont;

                            if (!is_silent) {
                                if (is_float_format) {
                                    const float* fptr = reinterpret_cast<const float*>(data) + static_cast<size_t>(offset) * 2;
                                    for (UINT32 i = 0; i < chunk; ++i) {
                                        slot->samples[i] = 0.5f * (fptr[i * 2 + 0] + fptr[i * 2 + 1]);
                                    }
                                } else {
                                    const int16_t* sptr = reinterpret_cast<const int16_t*>(data) + static_cast<size_t>(offset) * 2;
                                    constexpr float kInv32768 = 1.0f / 32768.0f;
                                    for (UINT32 i = 0; i < chunk; ++i) {
                                        const float l = static_cast<float>(sptr[i * 2 + 0]) * kInv32768;
                                        const float r = static_cast<float>(sptr[i * 2 + 1]) * kInv32768;
                                        slot->samples[i] = 0.5f * (l + r);
                                    }
                                }
                            }
                            output_ring_->CommitPush();
                        }
                        offset += chunk;
                    }
                }

                capture->ReleaseBuffer(num_frames);
            }

            if (need_restart) {
                break;
            }
        }

        client->Stop();

        if (!need_restart || stop_requested_.load(std::memory_order_acquire) ||
            !IsProcessStillAlive(target_root_pid_)) {
            break;
        }
        ++generation;
        WaitForSingleObject(stop_h, 250);
    }

    LogInfo("ProcessLoopback", "Stopped process-tree loopback capture for PID " + std::to_string(target_root_pid_));
    running_.store(false, std::memory_order_release);
}

} // namespace calltap::win
