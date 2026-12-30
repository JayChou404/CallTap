#include "win/mic_capture.hpp"

#include "core/logger.hpp"
#include "win/com_helpers.hpp"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>

#include <algorithm>
#include <cstring>

namespace calltap::win {
namespace {

enum class SampleKind : uint8_t {
    Float32,
    Pcm16,
    Pcm24,
    Pcm32,
    Unsupported,
};

SampleKind ClassifyFormat(const WAVEFORMATEX* wfx) {
    if (!wfx || wfx->nChannels == 0) {
        return SampleKind::Unsupported;
    }
    WORD tag = wfx->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
        if (IsEqualGUID(ext->SubFormat, kKsSubtypeIeeeFloat)) {
            tag = WAVE_FORMAT_IEEE_FLOAT;
        } else if (IsEqualGUID(ext->SubFormat, kKsSubtypePcm)) {
            tag = WAVE_FORMAT_PCM;
        }
    }

    if (tag == WAVE_FORMAT_IEEE_FLOAT && wfx->wBitsPerSample == 32) {
        return SampleKind::Float32;
    }
    if (tag == WAVE_FORMAT_PCM) {
        if (wfx->wBitsPerSample == 16) return SampleKind::Pcm16;
        if (wfx->wBitsPerSample == 24) return SampleKind::Pcm24;
        if (wfx->wBitsPerSample == 32) return SampleKind::Pcm32;
    }
    return SampleKind::Unsupported;
}

void ConvertToMonoFloat(const WAVEFORMATEX* wfx,
                        SampleKind kind,
                        const BYTE* data,
                        UINT32 offset_frames,
                        UINT32 chunk_frames,
                        float* out_mono) {
    const UINT32 ch = wfx->nChannels;
    const float inv_ch = 1.0f / static_cast<float>(ch);

    switch (kind) {
        case SampleKind::Float32: {
            const float* src = reinterpret_cast<const float*>(data) + static_cast<size_t>(offset_frames) * ch;
            for (UINT32 i = 0; i < chunk_frames; ++i) {
                float sum = 0.0f;
                for (UINT32 c = 0; c < ch; ++c) {
                    sum += src[static_cast<size_t>(i) * ch + c];
                }
                out_mono[i] = sum * inv_ch;
            }
            break;
        }
        case SampleKind::Pcm16: {
            constexpr float kInv = 1.0f / 32768.0f;
            const int16_t* src = reinterpret_cast<const int16_t*>(data) + static_cast<size_t>(offset_frames) * ch;
            for (UINT32 i = 0; i < chunk_frames; ++i) {
                float sum = 0.0f;
                for (UINT32 c = 0; c < ch; ++c) {
                    sum += static_cast<float>(src[static_cast<size_t>(i) * ch + c]) * kInv;
                }
                out_mono[i] = sum * inv_ch;
            }
            break;
        }
        case SampleKind::Pcm24: {
            constexpr float kInv = 1.0f / 8388608.0f;
            const BYTE* src = data + static_cast<size_t>(offset_frames) * ch * 3;
            for (UINT32 i = 0; i < chunk_frames; ++i) {
                float sum = 0.0f;
                for (UINT32 c = 0; c < ch; ++c) {
                    const BYTE* p = src + (static_cast<size_t>(i) * ch + c) * 3;
                    int32_t v = static_cast<int32_t>(p[0]) |
                                (static_cast<int32_t>(p[1]) << 8) |
                                (static_cast<int32_t>(static_cast<int8_t>(p[2])) << 16);
                    sum += static_cast<float>(v) * kInv;
                }
                out_mono[i] = sum * inv_ch;
            }
            break;
        }
        case SampleKind::Pcm32: {
            constexpr float kInv = 1.0f / 2147483648.0f;
            const int32_t* src = reinterpret_cast<const int32_t*>(data) + static_cast<size_t>(offset_frames) * ch;
            for (UINT32 i = 0; i < chunk_frames; ++i) {
                float sum = 0.0f;
                for (UINT32 c = 0; c < ch; ++c) {
                    sum += static_cast<float>(src[static_cast<size_t>(i) * ch + c]) * kInv;
                }
                out_mono[i] = sum * inv_ch;
            }
            break;
        }
        case SampleKind::Unsupported:
            std::memset(out_mono, 0, chunk_frames * sizeof(float));
            break;
    }
}

std::string ReadFriendlyName(IMMDevice* dev) {
    if (!dev) return "Unknown Microphone";
    ComPtr<IPropertyStore> props;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, props.ReleaseAndGetAddressOf())) || !props) {
        return "Unknown Microphone";
    }
    PROPVARIANT var;
    PropVariantInit(&var);
    std::string out = "Unknown Microphone";
    if (SUCCEEDED(props->GetValue(kPkeyDeviceFriendlyName, &var)) && var.vt == VT_LPWSTR && var.pwszVal) {
        out = WideToUtf8(var.pwszVal);
    }
    PropVariantClear(&var);
    return out;
}

} // namespace

SharedMicCapture::~SharedMicCapture() {
    Stop();
}

void SharedMicCapture::Configure(MicProcessingMode mode,
                                 std::string pinned_device_id,
                                 bool follow_target_mic,
                                 DeviceSwitchedCallback on_device_switched) {
    bool trigger_reopen = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (processing_mode_ != mode || pinned_device_id_ != pinned_device_id ||
            follow_target_mic_ != follow_target_mic) {
            trigger_reopen = running_.load(std::memory_order_acquire);
        }
        processing_mode_ = mode;
        pinned_device_id_ = std::move(pinned_device_id);
        follow_target_mic_ = follow_target_mic;
        on_device_switched_ = std::move(on_device_switched);
    }
    if (trigger_reopen && reopen_event_) {
        SetEvent(static_cast<HANDLE>(reopen_event_));
    }
}

std::string SharedMicCapture::SelectTargetEndpointLocked() const {
    if (!pinned_device_id_.empty()) {
        return pinned_device_id_;
    }
    if (follow_target_mic_) {
        for (auto it = subscribers_.rbegin(); it != subscribers_.rend(); ++it) {
            if (!it->preferred_endpoint_id.empty()) {
                return it->preferred_endpoint_id;
            }
        }
    }
    return {}; // Empty => default eCommunications -> eConsole
}

void SharedMicCapture::EnsureRunningLocked() {
    if (running_.load(std::memory_order_acquire)) {
        return;
    }
    stop_requested_.store(false, std::memory_order_release);
    if (!stop_event_) {
        stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    } else {
        ResetEvent(static_cast<HANDLE>(stop_event_));
    }
    if (!reopen_event_) {
        reopen_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    } else {
        ResetEvent(static_cast<HANDLE>(reopen_event_));
    }
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this]() { ThreadMain(); });
}

void SharedMicCapture::StopWorker() {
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
    if (reopen_event_) {
        CloseHandle(static_cast<HANDLE>(reopen_event_));
        reopen_event_ = nullptr;
    }
    running_.store(false, std::memory_order_release);
}

void SharedMicCapture::AddSubscriber(uint64_t recording_id,
                                     std::shared_ptr<AudioRingBuffer> ring,
                                     const std::string& preferred_endpoint_id) {
    bool need_reopen = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        subscribers_.push_back(Subscriber{recording_id, std::move(ring), preferred_endpoint_id});
        const std::string desired = SelectTargetEndpointLocked();
        if (running_.load(std::memory_order_acquire)) {
            if (!desired.empty() && desired != active_requested_endpoint_) {
                need_reopen = true;
            }
        } else {
            EnsureRunningLocked();
        }
    }
    if (need_reopen && reopen_event_) {
        SetEvent(static_cast<HANDLE>(reopen_event_));
    }
}

void SharedMicCapture::UpdatePreferredEndpoint(uint64_t recording_id,
                                               const std::string& preferred_endpoint_id) {
    bool need_reopen = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& sub : subscribers_) {
            if (sub.recording_id == recording_id) {
                sub.preferred_endpoint_id = preferred_endpoint_id;
                break;
            }
        }
        if (running_.load(std::memory_order_acquire)) {
            const std::string desired = SelectTargetEndpointLocked();
            if (desired != active_requested_endpoint_) {
                need_reopen = true;
            }
        }
    }
    if (need_reopen && reopen_event_) {
        SetEvent(static_cast<HANDLE>(reopen_event_));
    }
}

void SharedMicCapture::RemoveSubscriber(uint64_t recording_id) {
    bool should_stop = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        subscribers_.erase(
            std::remove_if(subscribers_.begin(), subscribers_.end(),
                           [recording_id](const Subscriber& s) { return s.recording_id == recording_id; }),
            subscribers_.end());
        should_stop = subscribers_.empty();
    }
    if (should_stop) {
        // Release microphone immediately so Windows 11 turns off the mic privacy indicator while idle!
        StopWorker();
    }
}

void SharedMicCapture::NotifyDefaultCaptureChanged(const std::string& /*new_default_id*/) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (running_.load(std::memory_order_acquire) && pinned_device_id_.empty() && reopen_event_) {
        SetEvent(static_cast<HANDLE>(reopen_event_));
    }
}

void SharedMicCapture::Stop() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        subscribers_.clear();
    }
    StopWorker();
}

void SharedMicCapture::ThreadMain() {
    ScopedComInit com(COINIT_MULTITHREADED);
    if (!com.Ok()) {
        LogError("MicCapture", "CoInitializeEx(MTA) failed: " + FormatHResult(com.Result()));
        running_.store(false, std::memory_order_release);
        return;
    }

    ScopedMmcssThread mmcss(L"Pro Audio");
    const HANDLE stop_h = static_cast<HANDLE>(stop_event_);
    const HANDLE reopen_h = static_cast<HANDLE>(reopen_event_);

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator), enumerator.ReleaseAndGetVoidAddressOf());
    if (FAILED(hr) || !enumerator) {
        LogError("MicCapture", "Failed creating MMDeviceEnumerator: " + FormatHResult(hr));
        running_.store(false, std::memory_order_release);
        return;
    }

    uint32_t generation = 0;
    bool opened_once = false;
    DWORD retry_delay_ms = 200;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        std::string target_id;
        MicProcessingMode proc_mode = MicProcessingMode::Raw;
        DeviceSwitchedCallback dev_cb;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            target_id = SelectTargetEndpointLocked();
            active_requested_endpoint_ = target_id;
            proc_mode = processing_mode_;
            dev_cb = on_device_switched_;
        }

        // Resolve IMMDevice: pinned/followed ID -> fallback eCommunications -> fallback eConsole
        ComPtr<IMMDevice> device;
        if (!target_id.empty()) {
            const std::wstring wid = Utf8ToWide(target_id);
            hr = enumerator->GetDevice(wid.c_str(), device.ReleaseAndGetAddressOf());
            if (FAILED(hr) || !device) {
                LogWarn("MicCapture", "Requested capture endpoint unavailable, falling back to default comms mic");
            }
        }
        if (!device) {
            hr = enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, device.ReleaseAndGetAddressOf());
        }
        if (!device) {
            hr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, device.ReleaseAndGetAddressOf());
        }
        if (!device) {
            LogWarn("MicCapture", "No active capture microphone found; retrying...");
            HANDLE w[2] = {stop_h, reopen_h};
            WaitForMultipleObjects(2, w, FALSE, retry_delay_ms);
            retry_delay_ms = std::min<DWORD>(retry_delay_ms * 2, 2000);
            continue;
        }

        const std::string friendly = ReadFriendlyName(device.Get());

        ComPtr<IAudioClient> client;
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.ReleaseAndGetVoidAddressOf());
        if (FAILED(hr) || !client) {
            LogWarn("MicCapture", "Activate(IAudioClient) failed on " + friendly + ": " + FormatHResult(hr));
            HANDLE w[2] = {stop_h, reopen_h};
            WaitForMultipleObjects(2, w, FALSE, retry_delay_ms);
            retry_delay_ms = std::min<DWORD>(retry_delay_ms * 2, 2000);
            continue;
        }

        // Configure client processing properties (Raw / Communications) via IAudioClient2
        bool raw_requested = false;
        ComPtr<IAudioClient2> client2;
        if (SUCCEEDED(client.As(client2)) && client2) {
            AudioClientProperties props{};
            props.cbSize = sizeof(props);
            props.bIsOffload = FALSE;
            if (proc_mode == MicProcessingMode::Raw) {
                props.eCategory = AudioCategory_Other;
                props.Options = AUDCLNT_STREAMOPTIONS_RAW;
                if (SUCCEEDED(client2->SetClientProperties(&props))) {
                    raw_requested = true;
                }
            } else if (proc_mode == MicProcessingMode::Communications) {
                props.eCategory = AudioCategory_Communications;
                props.Options = AUDCLNT_STREAMOPTIONS_NONE;
                client2->SetClientProperties(&props);
            }
        }

        CoTaskMemPtr<WAVEFORMATEX> mix_fmt;
        hr = client->GetMixFormat(mix_fmt.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !mix_fmt) {
            LogWarn("MicCapture", "GetMixFormat failed on " + friendly + ": " + FormatHResult(hr));
            WaitForSingleObject(stop_h, 300);
            continue;
        }

        SampleKind sample_kind = ClassifyFormat(mix_fmt.Get());
        if (sample_kind == SampleKind::Unsupported) {
            LogError("MicCapture", "Unsupported microphone mix format on " + friendly);
            WaitForSingleObject(stop_h, 1000);
            continue;
        }

        UniqueHandle sample_ready(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!sample_ready) {
            break;
        }

        hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            0,
            0,
            mix_fmt.Get(),
            nullptr);

        // Many Bluetooth HFP drivers reject AUDCLNT_STREAMOPTIONS_RAW -> automatically fall back cleanly!
        if (FAILED(hr) && raw_requested) {
            LogInfo("MicCapture", "Driver rejected RAW mode on " + friendly + "; falling back to Default mode");
            client.Reset();
            if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                           client.ReleaseAndGetVoidAddressOf())) &&
                client) {
                mix_fmt.Reset();
                if (SUCCEEDED(client->GetMixFormat(mix_fmt.ReleaseAndGetAddressOf())) && mix_fmt) {
                    sample_kind = ClassifyFormat(mix_fmt.Get());
                    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                            0, 0, mix_fmt.Get(), nullptr);
                }
            }
        }

        if (FAILED(hr)) {
            LogWarn("MicCapture", "IAudioClient::Initialize failed on " + friendly + ": " + FormatHResult(hr));
            HANDLE w[2] = {stop_h, reopen_h};
            WaitForMultipleObjects(2, w, FALSE, retry_delay_ms);
            retry_delay_ms = std::min<DWORD>(retry_delay_ms * 2, 2000);
            continue;
        }

#ifdef __IAcousticEchoCancellationControl_INTERFACE_DEFINED__
        if (proc_mode == MicProcessingMode::Communications) {
            ComPtr<IAcousticEchoCancellationControl> aec_ctrl;
            if (SUCCEEDED(client->GetService(__uuidof(IAcousticEchoCancellationControl),
                                             aec_ctrl.ReleaseAndGetVoidAddressOf())) &&
                aec_ctrl) {
                // Use default communications render endpoint as system AEC reference
                aec_ctrl->SetEchoCancellationRenderEndpoint(nullptr);
            }
        }
#endif

        hr = client->SetEventHandle(sample_ready.Get());
        ComPtr<IAudioCaptureClient> capture;
        if (SUCCEEDED(hr)) {
            hr = client->GetService(__uuidof(IAudioCaptureClient), capture.ReleaseAndGetVoidAddressOf());
        }
        if (FAILED(hr) || !capture) {
            LogWarn("MicCapture", "Failed preparing IAudioCaptureClient: " + FormatHResult(hr));
            WaitForSingleObject(stop_h, 300);
            continue;
        }

        hr = client->Start();
        if (FAILED(hr)) {
            LogWarn("MicCapture", "IAudioClient::Start failed on " + friendly + ": " + FormatHResult(hr));
            WaitForSingleObject(stop_h, 300);
            continue;
        }

        retry_delay_ms = 200;
        const uint32_t mic_sr = mix_fmt->nSamplesPerSec;
        LogInfo("MicCapture", "Capturing microphone: " + friendly + " (" +
                                  std::to_string(mic_sr) + " Hz, " +
                                  std::to_string(mix_fmt->nChannels) + " ch, " +
                                  std::to_string(mix_fmt->wBitsPerSample) + " bit)");

        if (dev_cb) {
            dev_cb(friendly, opened_once);
        }
        opened_once = true;

        HANDLE waits[3] = {stop_h, reopen_h, sample_ready.Get()};
        AudioBlock block{};
        std::vector<std::shared_ptr<AudioRingBuffer>> fanout_rings;
        fanout_rings.reserve(4);

        while (!stop_requested_.load(std::memory_order_acquire)) {
            const DWORD w = WaitForMultipleObjects(3, waits, FALSE, 50);
            if (w == WAIT_OBJECT_0) {
                break;
            }
            if (w == WAIT_OBJECT_0 + 1) {
                LogInfo("MicCapture", "Hot-swapping microphone endpoint on device/session change");
                break;
            }

            UINT32 packet_frames = 0;
            bool invalidated = false;
            while (true) {
                hr = capture->GetNextPacketSize(&packet_frames);
                if (FAILED(hr)) {
                    LogWarn("MicCapture", "Mic GetNextPacketSize failed (" + FormatHResult(hr) + "), reconnecting");
                    invalidated = true;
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
                    LogWarn("MicCapture", "Mic GetBuffer failed (" + FormatHResult(hr) + "), reconnecting");
                    invalidated = true;
                    break;
                }

                if (num_frames > 0) {
                    const uint64_t pkt_dur = (static_cast<uint64_t>(num_frames) * 10'000'000ULL) / mic_sr;
                    if (qpc_pos == 0) {
                        const uint64_t now = QpcNow100ns();
                        qpc_pos = (now > pkt_dur) ? (now - pkt_dur) : now;
                    }

                    const bool is_silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr;
                    const bool is_discont = (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;

                    // Snapshot subscriber ring pointers briefly
                    fanout_rings.clear();
                    {
                        std::lock_guard<std::mutex> lk(mtx_);
                        for (const auto& sub : subscribers_) {
                            fanout_rings.push_back(sub.ring);
                        }
                    }

                    UINT32 offset = 0;
                    while (offset < num_frames) {
                        const UINT32 chunk = std::min<UINT32>(num_frames - offset, kMaxBlockFrames);
                        block.qpc_100ns = qpc_pos + (static_cast<uint64_t>(offset) * 10'000'000ULL) / mic_sr;
                        block.sample_rate = mic_sr;
                        block.frame_count = chunk;
                        block.generation = generation;
                        block.silent = is_silent;
                        block.discontinuity = (offset == 0) && is_discont;

                        if (!is_silent) {
                            ConvertToMonoFloat(mix_fmt.Get(), sample_kind, data, offset, chunk, block.samples.data());
                        }
                        for (const auto& ring : fanout_rings) {
                            ring->TryPush(block);
                        }
                        offset += chunk;
                    }
                }

                capture->ReleaseBuffer(num_frames);
            }

            if (invalidated) {
                break;
            }
        }

        client->Stop();
        ++generation;
    }

    LogInfo("MicCapture", "Shared microphone capture stopped (idle)");
    running_.store(false, std::memory_order_release);
}

} // namespace calltap::win
