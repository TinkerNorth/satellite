// SPDX-License-Identifier: LGPL-3.0-or-later
// The sound devices of a PC that has Steam's virtual speakers beside its own, where Windows would
// name the real ones. The code under test finds them through CoCreateInstance as ever: it captures
// a tone from them, and makes the virtual ones the default and gives that back, and nobody hears
// or misses anything.
#pragma once

#include "hermetic.h"

#include <winsock2.h>
#include <windows.h>

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propsys.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cwchar>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace satellite::test {

// One object for all who ask, which lives as long as the test does.
template <typename Interface> class Lent : public Interface {
  public:
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID /*as*/, void** out) override {
        *out = nullptr;
        return E_NOINTERFACE;
    }
};

inline LPWSTR comText(const std::wstring& text) {
    auto* const copy = static_cast<LPWSTR>(CoTaskMemAlloc((text.size() + 1) * sizeof(wchar_t)));
    if (copy != nullptr) std::wmemcpy(copy, text.c_str(), text.size() + 1);
    return copy;
}

// A tone in loopback: once it has an event and is started, a packet every period.
class FakeStream final : public Lent<IAudioClient3>, public Lent<IAudioCaptureClient> {
  public:
    static constexpr WORD CHANNELS = 2;
    static constexpr DWORD RATE = 48'000;
    static constexpr UINT32 PERIOD_FRAMES = 240;
    static constexpr auto PERIOD = std::chrono::milliseconds(5);

    FakeStream() {
        for (size_t i = 0; i < tone_.size(); ++i) tone_[i] = i % 96 < 48 ? 0.5F : -0.5F;
    }
    ~FakeStream() { end(); }
    FakeStream(const FakeStream&) = delete;
    FakeStream& operator=(const FakeStream&) = delete;

    HRESULT STDMETHODCALLTYPE GetMixFormat(WAVEFORMATEX** format) override {
        auto* const mix = static_cast<WAVEFORMATEX*>(CoTaskMemAlloc(sizeof(WAVEFORMATEX)));
        if (mix == nullptr) return E_OUTOFMEMORY;
        constexpr WORD FRAME_BYTES = CHANNELS * sizeof(float);
        *mix = {WAVE_FORMAT_IEEE_FLOAT, CHANNELS, RATE, RATE * FRAME_BYTES, FRAME_BYTES, 32, 0};
        *format = mix;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDevicePeriod(REFERENCE_TIME* usual,
                                              REFERENCE_TIME* least) override {
        *usual = 100'000;
        *least = 50'000;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSharedModeEnginePeriod(const WAVEFORMATEX* /*format*/,
                                                        UINT32* usual, UINT32* step, UINT32* least,
                                                        UINT32* most) override {
        *usual = *most = 2 * PERIOD_FRAMES;
        *step = *least = PERIOD_FRAMES;
        return S_OK;
    }
    // Windows takes no loopback this way in.
    HRESULT STDMETHODCALLTYPE InitializeSharedAudioStream(DWORD flags, UINT32 /*period*/,
                                                          const WAVEFORMATEX* /*format*/,
                                                          LPCGUID /*session*/) override {
        return (flags & static_cast<DWORD>(AUDCLNT_STREAMFLAGS_LOOPBACK)) == 0U ? S_OK
                                                                                : E_INVALIDARG;
    }
    HRESULT STDMETHODCALLTYPE Initialize(AUDCLNT_SHAREMODE /*mode*/, DWORD /*flags*/,
                                         REFERENCE_TIME /*buffer*/, REFERENCE_TIME /*period*/,
                                         const WAVEFORMATEX* /*format*/,
                                         LPCGUID /*session*/) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetEventHandle(HANDLE event) override {
        event_ = event;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetService(REFIID /*as*/, void** service) override {
        *service = static_cast<IAudioCaptureClient*>(this);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Start() override {
        if (event_ == nullptr || plays_.exchange(true)) return S_OK;
        periods_ = std::thread([this] {
            while (plays_) {
                std::this_thread::sleep_for(PERIOD);
                packets_++;
                SetEvent(event_);
            }
        });
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Stop() override {
        end();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetNextPacketSize(UINT32* frames) override {
        *frames = packets_ > 0 ? PERIOD_FRAMES : 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(BYTE** data, UINT32* frames, DWORD* flags,
                                        UINT64* /*position*/, UINT64* counter) override {
        LARGE_INTEGER now{};
        LARGE_INTEGER rate{};
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&rate);
        *data = reinterpret_cast<BYTE*>(tone_.data());
        *frames = PERIOD_FRAMES;
        *flags = 0;
        *counter = static_cast<UINT64>(static_cast<double>(now.QuadPart) * 1e7 /
                                       static_cast<double>(rate.QuadPart));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ReleaseBuffer(UINT32 /*frames*/) override {
        packets_--;
        return S_OK;
    }

    // Not asked for.
    HRESULT STDMETHODCALLTYPE GetBufferSize(UINT32* /*frames*/) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetStreamLatency(REFERENCE_TIME* /*latency*/) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentPadding(UINT32* /*frames*/) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE IsFormatSupported(AUDCLNT_SHAREMODE /*mode*/,
                                                const WAVEFORMATEX* /*format*/,
                                                WAVEFORMATEX** /*closest*/) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE Reset() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE IsOffloadCapable(AUDIO_STREAM_CATEGORY /*category*/,
                                               BOOL* /*can*/) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE
    SetClientProperties(const AudioClientProperties* /*properties*/) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetBufferSizeLimits(const WAVEFORMATEX* /*format*/, BOOL /*events*/,
                                                  REFERENCE_TIME* /*least*/,
                                                  REFERENCE_TIME* /*most*/) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentSharedModeEnginePeriod(WAVEFORMATEX** /*format*/,
                                                               UINT32* /*period*/) override {
        return E_NOTIMPL;
    }

  private:
    void end() {
        plays_ = false;
        if (periods_.joinable()) periods_.join();
        event_ = nullptr;
        packets_ = 0;
    }

    std::array<float, size_t{PERIOD_FRAMES} * CHANNELS> tone_{};
    HANDLE event_ = nullptr;
    std::atomic<bool> plays_{false};
    std::atomic<int> packets_{0};
    std::thread periods_;
};

class FakeSoundDevice final : public Lent<IMMDevice>, public Lent<IPropertyStore> {
  public:
    FakeSoundDevice(std::wstring its, std::wstring name)
        : id(std::move(its)), name_(std::move(name)) {}

    const std::wstring id;

    HRESULT STDMETHODCALLTYPE Activate(REFIID as, DWORD /*where*/, PROPVARIANT* /*with*/,
                                       void** made) override {
        *made = nullptr;
        if (IsEqualIID(as, __uuidof(IAudioClient)) == 0 &&
            IsEqualIID(as, __uuidof(IAudioClient3)) == 0) {
            return E_NOINTERFACE;
        }
        *made = static_cast<IAudioClient3*>(&stream_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OpenPropertyStore(DWORD /*access*/, IPropertyStore** store) override {
        *store = this;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetId(LPWSTR* text) override {
        *text = comText(id);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetState(DWORD* state) override {
        *state = DEVICE_STATE_ACTIVE;
        return S_OK;
    }

    // Its name, and to those who follow it to the hardware the path of a device that is not there.
    HRESULT STDMETHODCALLTYPE GetValue(REFPROPERTYKEY key, PROPVARIANT* value) override {
        constexpr unsigned long NAMES = 0xA45C254E;
        value->vt = VT_LPWSTR;
        value->pwszVal = comText(key.fmtid.Data1 == NAMES ? name_ : L"{2}.SATELLITE\\TEST\\NONE");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCount(DWORD* /*count*/) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetAt(DWORD /*which*/, PROPERTYKEY* /*key*/) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetValue(REFPROPERTYKEY /*key*/, REFPROPVARIANT /*value*/) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE Commit() override { return E_NOTIMPL; }

  private:
    const std::wstring name_;
    FakeStream stream_;
};

// While one lives, it is what CoCreateInstance has to give of the PC's sound.
class FakeSoundDevices final : public Lent<IMMDeviceEnumerator>, public Lent<IMMDeviceCollection> {
  public:
    FakeSoundDevices() {
        defaults_.fill(speakers.id);
        there_ = this;
        others_ = replaceImport(L"ole32.dll", "CoCreateInstance", &create);
    }
    ~FakeSoundDevices() {
        replaceImport(L"ole32.dll", "CoCreateInstance", others_);
        there_ = nullptr;
    }
    FakeSoundDevices(const FakeSoundDevices&) = delete;
    FakeSoundDevices& operator=(const FakeSoundDevices&) = delete;

    FakeSoundDevice speakers{L"{0.0.0.00000000}.{speakers}", L"Speakers (Test)"};
    FakeSoundDevice virtualSpeakers{L"{0.0.0.00000000}.{virtual}",
                                    L"Speakers (Steam Streaming Speakers)"};

    bool isDefault(const FakeSoundDevice& device) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return std::all_of(defaults_.begin(), defaults_.end(),
                           [&device](const std::wstring& id) { return id == device.id; });
    }

    HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(EDataFlow /*flow*/, DWORD /*states*/,
                                                 IMMDeviceCollection** all) override {
        *all = this;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(EDataFlow /*flow*/, ERole role,
                                                      IMMDevice** device) override {
        std::wstring id;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            id = defaults_[role];
        }
        return GetDevice(id.c_str(), device);
    }
    HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR id, IMMDevice** device) override {
        *device = id == speakers.id ? &speakers : &virtualSpeakers;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE
    RegisterEndpointNotificationCallback(IMMNotificationClient* client) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        listener_ = client;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE
    UnregisterEndpointNotificationCallback(IMMNotificationClient* /*client*/) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        listener_ = nullptr;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetCount(UINT* count) override {
        *count = 2;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Item(UINT which, IMMDevice** device) override {
        *device = which == 0 ? &speakers : &virtualSpeakers;
        return S_OK;
    }

  private:
    // The undocumented IPolicyConfig, by its slots; audio_default_guard.h names the two in use.
    class Policy : public Lent<IUnknown> {
      public:
        virtual HRESULT STDMETHODCALLTYPE slot3() { return E_NOTIMPL; }
        virtual HRESULT STDMETHODCALLTYPE slot4() { return E_NOTIMPL; }
        virtual HRESULT STDMETHODCALLTYPE slot5() { return E_NOTIMPL; }
        virtual HRESULT STDMETHODCALLTYPE slot6() { return E_NOTIMPL; }
        virtual HRESULT STDMETHODCALLTYPE getProcessingPeriod(LPCWSTR /*id*/, INT /*usual*/,
                                                              INT64* usual, INT64* least) {
            *usual = 100'000;
            *least = 50'000;
            return S_OK;
        }
        virtual HRESULT STDMETHODCALLTYPE slot8() { return E_NOTIMPL; }
        virtual HRESULT STDMETHODCALLTYPE slot9() { return E_NOTIMPL; }
        virtual HRESULT STDMETHODCALLTYPE slot10() { return E_NOTIMPL; }
        virtual HRESULT STDMETHODCALLTYPE slot11() { return E_NOTIMPL; }
        virtual HRESULT STDMETHODCALLTYPE slot12() { return E_NOTIMPL; }
        virtual HRESULT STDMETHODCALLTYPE setDefaultEndpoint(LPCWSTR id, INT role) {
            there_->makeDefault(id, static_cast<ERole>(role));
            return S_OK;
        }
    };

    void makeDefault(const std::wstring& id, ERole role) {
        IMMNotificationClient* told = nullptr;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            defaults_[role] = id;
            told = listener_;
        }
        if (told == nullptr) return;
        // Windows tells on a thread of its own.
        std::thread([&] { told->OnDefaultDeviceChanged(eRender, role, id.c_str()); }).join();
    }

    static HRESULT WINAPI create(REFCLSID what, LPUNKNOWN outer, DWORD where, REFIID as,
                                 LPVOID* made) {
        constexpr unsigned long POLICY_CONFIG_CLIENT = 0x870AF99C;
        if (IsEqualCLSID(what, __uuidof(MMDeviceEnumerator)) != 0) {
            *made = static_cast<IMMDeviceEnumerator*>(there_);
        } else if (what.Data1 == POLICY_CONFIG_CLIENT) {
            *made = &there_->policy_;
        } else {
            return others_(what, outer, where, as, made);
        }
        return S_OK;
    }

    static inline FakeSoundDevices* there_ = nullptr;
    static inline decltype(&::CoCreateInstance) others_ = nullptr;

    mutable std::mutex mutex_;
    std::array<std::wstring, ERole_enum_count> defaults_;
    IMMNotificationClient* listener_ = nullptr;
    Policy policy_;
};

} // namespace satellite::test
