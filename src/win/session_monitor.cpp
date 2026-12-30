#include "win/session_monitor.hpp"

#include "core/logger.hpp"
#include "win/com_helpers.hpp"
#include "win/process_inspector.hpp"

#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>

#include <chrono>
#include <map>
#include <unordered_map>

namespace calltap::win {
namespace {

std::string ReadDeviceFriendlyName(IMMDevice* dev) {
    if (!dev) return {};
    ComPtr<IPropertyStore> props;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, props.ReleaseAndGetAddressOf())) || !props) {
        return {};
    }
    PROPVARIANT var;
    PropVariantInit(&var);
    std::string result;
    if (SUCCEEDED(props->GetValue(kPkeyDeviceFriendlyName, &var)) && var.vt == VT_LPWSTR && var.pwszVal) {
        result = WideToUtf8(var.pwszVal);
    }
    PropVariantClear(&var);
    return result;
}

std::string ReadDeviceId(IMMDevice* dev) {
    if (!dev) return {};
    CoTaskMemPtr<wchar_t> id;
    if (FAILED(dev->GetId(id.ReleaseAndGetAddressOf())) || !id) {
        return {};
    }
    return WideToUtf8(id.Get());
}

enum class RawEventKind : uint8_t {
    DeviceAddedOrActive,
    DeviceRemovedOrInactive,
    DefaultDeviceChanged,
    SessionCreated,
    SessionStateChanged,
    SessionDisconnected,
};

struct RawEvent {
    RawEventKind kind = RawEventKind::DeviceAddedOrActive;
    std::string endpoint_id;
    AudioFlow flow = AudioFlow::Capture;
    std::string session_key;
    AudioSessionState new_state = AudioSessionStateInactive;
    ComPtr<IAudioSessionControl> new_session;
};

} // namespace

struct SessionMonitor::Impl {
    // COM callback implementations — strictly non-blocking: enqueue RawEvent and return S_OK!
    class DeviceNotificationClient final : public IMMNotificationClient {
    public:
        explicit DeviceNotificationClient(Impl* owner) : owner_(owner) {}

        ULONG STDMETHODCALLTYPE AddRef() override { return ref_.fetch_add(1, std::memory_order_relaxed) + 1; }
        ULONG STDMETHODCALLTYPE Release() override {
            const ULONG r = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (r == 0) delete this;
            return r;
        }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
                *ppv = static_cast<IMMNotificationClient*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }

        HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR pwstrDeviceId, DWORD dwNewState) override {
            if (!pwstrDeviceId) return S_OK;
            RawEvent ev;
            ev.endpoint_id = WideToUtf8(pwstrDeviceId);
            ev.kind = (dwNewState == DEVICE_STATE_ACTIVE)
                          ? RawEventKind::DeviceAddedOrActive
                          : RawEventKind::DeviceRemovedOrInactive;
            owner_->Enqueue(std::move(ev));
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR pwstrDeviceId) override {
            if (!pwstrDeviceId) return S_OK;
            RawEvent ev;
            ev.endpoint_id = WideToUtf8(pwstrDeviceId);
            ev.kind = RawEventKind::DeviceAddedOrActive;
            owner_->Enqueue(std::move(ev));
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR pwstrDeviceId) override {
            if (!pwstrDeviceId) return S_OK;
            RawEvent ev;
            ev.endpoint_id = WideToUtf8(pwstrDeviceId);
            ev.kind = RawEventKind::DeviceRemovedOrInactive;
            owner_->Enqueue(std::move(ev));
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR pwstrDefaultDeviceId) override {
            if (role != eCommunications && role != eConsole) return S_OK;
            RawEvent ev;
            ev.kind = RawEventKind::DefaultDeviceChanged;
            ev.flow = (flow == eCapture) ? AudioFlow::Capture : AudioFlow::Render;
            ev.endpoint_id = pwstrDefaultDeviceId ? WideToUtf8(pwstrDefaultDeviceId) : std::string{};
            owner_->Enqueue(std::move(ev));
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
            return S_OK;
        }

    private:
        std::atomic<ULONG> ref_{1};
        Impl* owner_;
    };

    class EndpointSessionNotifier final : public IAudioSessionNotification {
    public:
        EndpointSessionNotifier(Impl* owner, std::string endpoint_id, AudioFlow flow)
            : owner_(owner), endpoint_id_(std::move(endpoint_id)), flow_(flow) {}

        ULONG STDMETHODCALLTYPE AddRef() override { return ref_.fetch_add(1, std::memory_order_relaxed) + 1; }
        ULONG STDMETHODCALLTYPE Release() override {
            const ULONG r = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (r == 0) delete this;
            return r;
        }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioSessionNotification)) {
                *ppv = static_cast<IAudioSessionNotification*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }

        HRESULT STDMETHODCALLTYPE OnSessionCreated(IAudioSessionControl* NewSession) override {
            if (!NewSession) return S_OK;
            RawEvent ev;
            ev.kind = RawEventKind::SessionCreated;
            ev.endpoint_id = endpoint_id_;
            ev.flow = flow_;
            ev.new_session = ComPtr<IAudioSessionControl>(NewSession);
            owner_->Enqueue(std::move(ev));
            return S_OK;
        }

    private:
        std::atomic<ULONG> ref_{1};
        Impl* owner_;
        std::string endpoint_id_;
        AudioFlow flow_;
    };

    class SessionEventsListener final : public IAudioSessionEvents {
    public:
        SessionEventsListener(Impl* owner, std::string endpoint_id, std::string session_key, AudioFlow flow)
            : owner_(owner),
              endpoint_id_(std::move(endpoint_id)),
              session_key_(std::move(session_key)),
              flow_(flow) {}

        ULONG STDMETHODCALLTYPE AddRef() override { return ref_.fetch_add(1, std::memory_order_relaxed) + 1; }
        ULONG STDMETHODCALLTYPE Release() override {
            const ULONG r = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (r == 0) delete this;
            return r;
        }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioSessionEvents)) {
                *ppv = static_cast<IAudioSessionEvents*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }

        HRESULT STDMETHODCALLTYPE OnDisplayNameChanged(LPCWSTR, LPCGUID) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnIconPathChanged(LPCWSTR, LPCGUID) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnSimpleVolumeChanged(float, BOOL, LPCGUID) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnChannelVolumeChanged(DWORD, float[], DWORD, LPCGUID) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnGroupingParamChanged(LPCGUID, LPCGUID) override { return S_OK; }

        HRESULT STDMETHODCALLTYPE OnStateChanged(AudioSessionState NewState) override {
            RawEvent ev;
            ev.kind = RawEventKind::SessionStateChanged;
            ev.endpoint_id = endpoint_id_;
            ev.session_key = session_key_;
            ev.flow = flow_;
            ev.new_state = NewState;
            owner_->Enqueue(std::move(ev));
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE OnSessionDisconnected(AudioSessionDisconnectReason) override {
            RawEvent ev;
            ev.kind = RawEventKind::SessionDisconnected;
            ev.endpoint_id = endpoint_id_;
            ev.session_key = session_key_;
            ev.flow = flow_;
            owner_->Enqueue(std::move(ev));
            return S_OK;
        }

    private:
        std::atomic<ULONG> ref_{1};
        Impl* owner_;
        std::string endpoint_id_;
        std::string session_key_;
        AudioFlow flow_;
    };

    struct TrackedSession {
        ComPtr<IAudioSessionControl2> ctrl2;
        ComPtr<IAudioMeterInformation> meter;
        ComPtr<SessionEventsListener> listener;
        AudioSessionSnapshot snapshot;
        bool matched_whitelist = false;
    };

    struct TrackedEndpoint {
        std::string id;
        AudioFlow flow = AudioFlow::Capture;
        ComPtr<IAudioSessionManager2> manager;
        ComPtr<EndpointSessionNotifier> notifier;
        std::unordered_map<std::string, TrackedSession> sessions;
    };

    void Enqueue(RawEvent ev) {
        {
            std::lock_guard<std::mutex> lk(queue_mtx_);
            if (stopping_) return;
            queue_.push(std::move(ev));
        }
        queue_cv_.notify_one();
    }

    WhitelistMatcher GetMatcher() const {
        std::lock_guard<std::mutex> lk(matcher_mtx_);
        return matcher_;
    }

    void AttachEndpoint(IMMDeviceEnumerator* enumerator, IMMDevice* device) {
        if (!enumerator || !device) return;
        const std::string ep_id = ReadDeviceId(device);
        if (ep_id.empty() || endpoints_.count(ep_id)) {
            return;
        }

        ComPtr<IMMEndpoint> mm_ep;
        if (FAILED(device->QueryInterface(__uuidof(IMMEndpoint), mm_ep.ReleaseAndGetVoidAddressOf())) || !mm_ep) {
            return;
        }
        EDataFlow df = eCapture;
        if (FAILED(mm_ep->GetDataFlow(&df)) || (df != eCapture && df != eRender)) {
            return;
        }
        const AudioFlow flow = (df == eCapture) ? AudioFlow::Capture : AudioFlow::Render;

        ComPtr<IAudioSessionManager2> mgr;
        HRESULT hr = device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                      mgr.ReleaseAndGetVoidAddressOf());
        if (FAILED(hr) || !mgr) {
            return;
        }

        ComPtr<EndpointSessionNotifier> notifier;
        notifier.Attach(new EndpointSessionNotifier(this, ep_id, flow));
        hr = mgr->RegisterSessionNotification(notifier.Get());
        if (FAILED(hr)) {
            LogWarn("SessionMonitor", "RegisterSessionNotification failed (" + FormatHResult(hr) + ") for " + ep_id);
            return;
        }

        TrackedEndpoint ep;
        ep.id = ep_id;
        ep.flow = flow;
        ep.manager = mgr;
        ep.notifier = notifier;
        auto [it, _] = endpoints_.emplace(ep_id, std::move(ep));

        // CRITICAL Windows Core Audio contract: MUST call GetSessionEnumerator + GetCount
        // immediately after RegisterSessionNotification, otherwise OnSessionCreated never fires!
        ComPtr<IAudioSessionEnumerator> session_enum;
        if (SUCCEEDED(mgr->GetSessionEnumerator(session_enum.ReleaseAndGetAddressOf())) && session_enum) {
            int count = 0;
            if (SUCCEEDED(session_enum->GetCount(&count))) {
                for (int i = 0; i < count; ++i) {
                    ComPtr<IAudioSessionControl> ctrl;
                    if (SUCCEEDED(session_enum->GetSession(i, ctrl.ReleaseAndGetAddressOf())) && ctrl) {
                        TrackSession(it->second, ctrl.Get());
                    }
                }
            }
        }
        LogDebug("SessionMonitor", "Attached " + std::string(flow == AudioFlow::Capture ? "eCapture" : "eRender") +
                                       " endpoint: " + ReadDeviceFriendlyName(device));
    }

    void DetachEndpoint(const std::string& ep_id) {
        auto it = endpoints_.find(ep_id);
        if (it == endpoints_.end()) return;

        for (auto& [skey, ts] : it->second.sessions) {
            if (ts.ctrl2 && ts.listener) {
                ts.ctrl2->UnregisterAudioSessionNotification(ts.listener.Get());
            }
            if (ts.matched_whitelist && on_session_) {
                AudioSessionSnapshot removed = ts.snapshot;
                removed.active = false;
                removed.removed = true;
                on_session_(removed);
            }
        }
        if (it->second.manager && it->second.notifier) {
            it->second.manager->UnregisterSessionNotification(it->second.notifier.Get());
        }
        endpoints_.erase(it);
    }

    void TrackSession(TrackedEndpoint& ep, IAudioSessionControl* ctrl) {
        if (!ctrl) return;
        ComPtr<IAudioSessionControl2> ctrl2;
        if (FAILED(ctrl->QueryInterface(__uuidof(IAudioSessionControl2), ctrl2.ReleaseAndGetVoidAddressOf())) || !ctrl2) {
            return;
        }
        if (ctrl2->IsSystemSoundsSession() == S_OK) {
            return;
        }

        DWORD pid = 0;
        if (FAILED(ctrl2->GetProcessId(&pid)) || pid == 0 || pid == GetCurrentProcessId()) {
            return;
        }

        CoTaskMemPtr<wchar_t> inst_id;
        std::string inst_str;
        if (SUCCEEDED(ctrl2->GetSessionInstanceIdentifier(inst_id.ReleaseAndGetAddressOf())) && inst_id) {
            inst_str = WideToUtf8(inst_id.Get());
        } else {
            inst_str = "pid_" + std::to_string(pid) + "_" + std::to_string(reinterpret_cast<uintptr_t>(ctrl));
        }

        const std::string session_key = ep.id + "|" + inst_str;
        if (ep.sessions.count(session_key)) {
            return;
        }

        AudioSessionState state = AudioSessionStateInactive;
        ctrl2->GetState(&state);
        if (state == AudioSessionStateExpired) {
            return;
        }

        const auto matcher = GetMatcher();
        const ProcessMatchResult match = ProcessInspector::ResolveWhitelistedRoot(pid, matcher);

        TrackedSession ts;
        ts.ctrl2 = ctrl2;
        ts.matched_whitelist = match.matched;
        ts.snapshot.session_key = session_key;
        ts.snapshot.endpoint_id = ep.id;
        ts.snapshot.flow = ep.flow;
        ts.snapshot.session_pid = pid;
        ts.snapshot.root_pid = match.matched ? match.root_pid : pid;
        ts.snapshot.root_exe = match.matched ? match.root_exe : match.session_exe;
        ts.snapshot.active = (state == AudioSessionStateActive);
        ts.snapshot.removed = false;

        if (ep.flow == AudioFlow::Render) {
            ctrl2->QueryInterface(__uuidof(IAudioMeterInformation), ts.meter.ReleaseAndGetVoidAddressOf());
        }

        ts.listener.Attach(new SessionEventsListener(this, ep.id, session_key, ep.flow));
        if (FAILED(ctrl2->RegisterAudioSessionNotification(ts.listener.Get()))) {
            return;
        }

        const bool notify_now = ts.matched_whitelist;
        const AudioSessionSnapshot snap_copy = ts.snapshot;
        ep.sessions.emplace(session_key, std::move(ts));

        if (notify_now && on_session_) {
            on_session_(snap_copy);
        }
    }

    void PollRenderMeters() {
        if (!on_render_meter_) return;
        std::map<uint32_t, float> max_peak_per_root;
        for (auto& [ep_id, ep] : endpoints_) {
            if (ep.flow != AudioFlow::Render) continue;
            for (auto& [skey, ts] : ep.sessions) {
                if (!ts.matched_whitelist || !ts.snapshot.active || !ts.meter) continue;
                float peak = 0.0f;
                if (SUCCEEDED(ts.meter->GetPeakValue(&peak))) {
                    auto& cur = max_peak_per_root[ts.snapshot.root_pid];
                    if (peak > cur) cur = peak;
                }
            }
        }
        for (const auto& [root_pid, peak] : max_peak_per_root) {
            on_render_meter_(root_pid, peak);
        }
    }

    void ReevaluateExistingSessions() {
        const auto matcher = GetMatcher();
        for (auto& [ep_id, ep] : endpoints_) {
            for (auto& [skey, ts] : ep.sessions) {
                const ProcessMatchResult match = ProcessInspector::ResolveWhitelistedRoot(ts.snapshot.session_pid, matcher);
                const bool was_matched = ts.matched_whitelist;
                ts.matched_whitelist = match.matched;
                if (match.matched) {
                    ts.snapshot.root_pid = match.root_pid;
                    ts.snapshot.root_exe = match.root_exe;
                    if (!was_matched && on_session_) {
                        on_session_(ts.snapshot);
                    }
                } else if (was_matched && on_session_) {
                    AudioSessionSnapshot removed = ts.snapshot;
                    removed.active = false;
                    removed.removed = true;
                    on_session_(removed);
                }
            }
        }
    }

    void ThreadMain() {
        ScopedComInit com(COINIT_MULTITHREADED);
        if (!com.Ok()) {
            LogError("SessionMonitor", "CoInitializeEx failed: " + FormatHResult(com.Result()));
            return;
        }

        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator), enumerator.ReleaseAndGetVoidAddressOf());
        if (FAILED(hr) || !enumerator) {
            LogError("SessionMonitor", "CoCreateInstance(MMDeviceEnumerator) failed: " + FormatHResult(hr));
            return;
        }

        ComPtr<DeviceNotificationClient> dev_client;
        dev_client.Attach(new DeviceNotificationClient(this));
        enumerator->RegisterEndpointNotificationCallback(dev_client.Get());

        // Attach all currently active Capture & Render endpoints
        ComPtr<IMMDeviceCollection> collection;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE, collection.ReleaseAndGetAddressOf())) &&
            collection) {
            UINT count = 0;
            if (SUCCEEDED(collection->GetCount(&count))) {
                for (UINT i = 0; i < count; ++i) {
                    ComPtr<IMMDevice> dev;
                    if (SUCCEEDED(collection->Item(i, dev.ReleaseAndGetAddressOf())) && dev) {
                        AttachEndpoint(enumerator.Get(), dev.Get());
                    }
                }
            }
        }

        auto next_meter_poll = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);

        while (true) {
            std::queue<RawEvent> local;
            bool need_reeval = false;
            {
                std::unique_lock<std::mutex> lk(queue_mtx_);
                queue_cv_.wait_until(lk, next_meter_poll, [&]() {
                    return stopping_ || !queue_.empty() || reeval_requested_;
                });
                if (stopping_) {
                    break;
                }
                std::swap(local, queue_);
                need_reeval = std::exchange(reeval_requested_, false);
            }

            if (need_reeval) {
                ReevaluateExistingSessions();
            }

            while (!local.empty()) {
                RawEvent ev = std::move(local.front());
                local.pop();

                switch (ev.kind) {
                    case RawEventKind::DeviceAddedOrActive: {
                        ComPtr<IMMDevice> dev;
                        const std::wstring wid = Utf8ToWide(ev.endpoint_id);
                        if (SUCCEEDED(enumerator->GetDevice(wid.c_str(), dev.ReleaseAndGetAddressOf())) && dev) {
                            AttachEndpoint(enumerator.Get(), dev.Get());
                        }
                        break;
                    }
                    case RawEventKind::DeviceRemovedOrInactive: {
                        DetachEndpoint(ev.endpoint_id);
                        break;
                    }
                    case RawEventKind::DefaultDeviceChanged: {
                        if (on_default_device_changed_) {
                            on_default_device_changed_(ev.flow, ev.endpoint_id);
                        }
                        break;
                    }
                    case RawEventKind::SessionCreated: {
                        auto it = endpoints_.find(ev.endpoint_id);
                        if (it != endpoints_.end() && ev.new_session) {
                            TrackSession(it->second, ev.new_session.Get());
                        }
                        break;
                    }
                    case RawEventKind::SessionStateChanged: {
                        auto eit = endpoints_.find(ev.endpoint_id);
                        if (eit == endpoints_.end()) break;
                        auto sit = eit->second.sessions.find(ev.session_key);
                        if (sit == eit->second.sessions.end()) break;

                        TrackedSession& ts = sit->second;
                        if (ev.new_state == AudioSessionStateExpired) {
                            if (ts.ctrl2 && ts.listener) {
                                ts.ctrl2->UnregisterAudioSessionNotification(ts.listener.Get());
                            }
                            if (ts.matched_whitelist && on_session_) {
                                AudioSessionSnapshot removed = ts.snapshot;
                                removed.active = false;
                                removed.removed = true;
                                on_session_(removed);
                            }
                            eit->second.sessions.erase(sit);
                        } else {
                            // Re-check whitelist in case parent process launched or rules updated
                            if (!ts.matched_whitelist) {
                                const auto m = ProcessInspector::ResolveWhitelistedRoot(ts.snapshot.session_pid, GetMatcher());
                                if (m.matched) {
                                    ts.matched_whitelist = true;
                                    ts.snapshot.root_pid = m.root_pid;
                                    ts.snapshot.root_exe = m.root_exe;
                                }
                            }
                            ts.snapshot.active = (ev.new_state == AudioSessionStateActive);
                            if (ts.matched_whitelist && on_session_) {
                                on_session_(ts.snapshot);
                            }
                        }
                        break;
                    }
                    case RawEventKind::SessionDisconnected: {
                        auto eit = endpoints_.find(ev.endpoint_id);
                        if (eit == endpoints_.end()) break;
                        auto sit = eit->second.sessions.find(ev.session_key);
                        if (sit == eit->second.sessions.end()) break;

                        TrackedSession& ts = sit->second;
                        if (ts.ctrl2 && ts.listener) {
                            ts.ctrl2->UnregisterAudioSessionNotification(ts.listener.Get());
                        }
                        if (ts.matched_whitelist && on_session_) {
                            AudioSessionSnapshot removed = ts.snapshot;
                            removed.active = false;
                            removed.removed = true;
                            on_session_(removed);
                        }
                        eit->second.sessions.erase(sit);
                        break;
                    }
                }
            }

            const auto now = std::chrono::steady_clock::now();
            if (now >= next_meter_poll) {
                PollRenderMeters();
                next_meter_poll = now + std::chrono::milliseconds(250);
            }
        }

        // Clean teardown of all COM registrations
        std::vector<std::string> ids;
        ids.reserve(endpoints_.size());
        for (const auto& [id, _] : endpoints_) ids.push_back(id);
        for (const auto& id : ids) DetachEndpoint(id);

        enumerator->UnregisterEndpointNotificationCallback(dev_client.Get());
    }

    mutable std::mutex matcher_mtx_;
    WhitelistMatcher matcher_;
    SessionEventCallback on_session_;
    RenderMeterCallback on_render_meter_;
    DefaultDeviceChangedCallback on_default_device_changed_;

    std::mutex queue_mtx_;
    std::condition_variable queue_cv_;
    std::queue<RawEvent> queue_;
    bool stopping_ = false;
    bool reeval_requested_ = false;
    std::thread worker_;
    std::unordered_map<std::string, TrackedEndpoint> endpoints_;
};

SessionMonitor::SessionMonitor() : impl_(std::make_unique<Impl>()) {}
SessionMonitor::~SessionMonitor() { Stop(); }

bool SessionMonitor::Start(WhitelistMatcher matcher,
                           SessionEventCallback on_session,
                           RenderMeterCallback on_render_meter,
                           DefaultDeviceChangedCallback on_default_device_changed) {
    Stop();
    impl_->matcher_ = std::move(matcher);
    impl_->on_session_ = std::move(on_session);
    impl_->on_render_meter_ = std::move(on_render_meter);
    impl_->on_default_device_changed_ = std::move(on_default_device_changed);
    impl_->stopping_ = false;
    impl_->worker_ = std::thread([this]() { impl_->ThreadMain(); });
    return true;
}

void SessionMonitor::Stop() {
    if (!impl_) return;
    {
        std::lock_guard<std::mutex> lk(impl_->queue_mtx_);
        impl_->stopping_ = true;
    }
    impl_->queue_cv_.notify_all();
    if (impl_->worker_.joinable()) {
        impl_->worker_.join();
    }
}

void SessionMonitor::UpdateWhitelistMatcher(WhitelistMatcher matcher) {
    {
        std::lock_guard<std::mutex> lk(impl_->matcher_mtx_);
        impl_->matcher_ = std::move(matcher);
    }
    {
        std::lock_guard<std::mutex> lk(impl_->queue_mtx_);
        impl_->reeval_requested_ = true;
    }
    impl_->queue_cv_.notify_one();
}

std::vector<AudioEndpointInfo> SessionMonitor::EnumerateCaptureEndpoints() {
    std::vector<AudioEndpointInfo> list;
    ScopedComInit com(COINIT_MULTITHREADED);

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), enumerator.ReleaseAndGetVoidAddressOf())) ||
        !enumerator) {
        return list;
    }

    std::string def_console_id;
    std::string def_comms_id;
    {
        ComPtr<IMMDevice> d;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, d.ReleaseAndGetAddressOf())) && d) {
            def_console_id = ReadDeviceId(d.Get());
        }
    }
    {
        ComPtr<IMMDevice> d;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, d.ReleaseAndGetAddressOf())) && d) {
            def_comms_id = ReadDeviceId(d.Get());
        }
    }

    ComPtr<IMMDeviceCollection> col;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, col.ReleaseAndGetAddressOf())) && col) {
        UINT count = 0;
        if (SUCCEEDED(col->GetCount(&count))) {
            for (UINT i = 0; i < count; ++i) {
                ComPtr<IMMDevice> dev;
                if (SUCCEEDED(col->Item(i, dev.ReleaseAndGetAddressOf())) && dev) {
                    AudioEndpointInfo info;
                    info.id = ReadDeviceId(dev.Get());
                    info.friendly_name = ReadDeviceFriendlyName(dev.Get());
                    info.is_default_console = (!def_console_id.empty() && info.id == def_console_id);
                    info.is_default_comms = (!def_comms_id.empty() && info.id == def_comms_id);
                    list.push_back(std::move(info));
                }
            }
        }
    }
    return list;
}

} // namespace calltap::win
