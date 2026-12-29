// SPDX-License-Identifier: LGPL-3.0-or-later
#ifdef _WIN32

#include "platform/windows/screen/win_display_probe.h"

#include "platform/windows/screen/amf_encoder.h"
#include "platform/windows/screen/d3d11_convert.h"
#include "platform/windows/screen/mft_encoder.h"
#include "platform/windows/screen/nvenc_encoder.h"
#include "platform/windows/screen/vpl_encoder.h"
#include "platform/windows/screen/win_display_topology.h"
#include "platform/windows/screen/win_dll_loader.h"
#include "platform/windows/screen/win_virtual_display_pool.h"

#include <algorithm>
#include <utility>

namespace satellite::screen::win {

namespace {

struct RtlOsVersionInfoW {
    ULONG dwOSVersionInfoSize;
    ULONG dwMajorVersion;
    ULONG dwMinorVersion;
    ULONG dwBuildNumber;
    ULONG dwPlatformId;
    WCHAR szCSDVersion[128];
};
using RtlGetVersionFn = LONG(WINAPI*)(RtlOsVersionInfoW*);

uint32_t sessionBudgetForBackend(WinEncoderBackend backend) noexcept {
    switch (backend) {
    case WinEncoderBackend::Nvenc:
    case WinEncoderBackend::Amf:
    case WinEncoderBackend::OneVpl:
        return 8U;
    case WinEncoderBackend::MftHardware:
        return 4U;
    case WinEncoderBackend::MftSoftware:
    case WinEncoderBackend::None:
        break;
    }
    return 0U;
}

} // namespace

uint32_t detectWindowsBuildNumber() noexcept {
    UniqueModule ntdll = loadSystem32Dll(L"ntdll.dll");
    if (ntdll) {
        auto* fn = procAddress<RtlGetVersionFn>(ntdll.get(), "RtlGetVersion");
        if (fn != nullptr) {
            RtlOsVersionInfoW vi{};
            vi.dwOSVersionInfoSize = sizeof(vi);
            if (fn(&vi) == 0 && vi.dwBuildNumber > 0UL) {
                return static_cast<uint32_t>(vi.dwBuildNumber);
            }
        }
    }
    return 19045U;
}

bool choiceSupportsHdr10(const WinEncoderChoice& choice) noexcept {
    for (uint8_t i = 0U; i < choice.encoderCount; ++i) {
        if (choice.encoders[i].codec == VideoCodec::Hevc && choice.encoders[i].hdr10) return true;
    }
    return false;
}

bool probeSupportsCodec(const WinEncoderProbeResult& p, VideoCodec codec,
                        bool requireHdr10) noexcept {
    if (p.status != WinProbeStatus::Ready) return false;
    for (uint8_t i = 0U; i < p.codecCount; ++i) {
        if (p.codecs[i].codec == codec && (!requireHdr10 || p.codecs[i].hdr10)) return true;
    }
    return false;
}

uint32_t findAdapterDeviceId(const WinDisplaySnapshot& display, uint32_t luidLow,
                             int32_t luidHigh) noexcept {
    if (display.displayAdapter.luidLow == luidLow && display.displayAdapter.luidHigh == luidHigh) {
        return display.displayAdapter.deviceId;
    }
    for (const auto& a : display.allAdapters) {
        if (a.luidLow == luidLow && a.luidHigh == luidHigh) return a.deviceId;
    }
    return 0U;
}

bool probeAdapterBackends(const WinAdapterInfo& adapter,
                          std::vector<WinEncoderProbeResult>& probes) {
    if (adapter.isSoftwareAdapter) return false;
    UniqueModule d3d11Mod;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    std::string devErr;
    int64_t devCode = 0;
    if (!createD3D11DeviceForAdapterLuid(adapter.luidLow, adapter.luidHigh, d3d11Mod, dev, ctx,
                                         devErr, devCode)) {
        return false;
    }

    bool anyReady = false;
    const WinEncoderBackend native = nativeBackendForVendor(adapter.vendorId);
    if (native == WinEncoderBackend::Nvenc) {
        WinEncoderProbeResult r = probeNvencEncoder(adapter, dev.get());
        anyReady = anyReady || (r.status == WinProbeStatus::Ready);
        probes.push_back(std::move(r));
    } else if (native == WinEncoderBackend::Amf) {
        WinEncoderProbeResult r = probeAmfEncoder(adapter, dev.get());
        anyReady = anyReady || (r.status == WinProbeStatus::Ready);
        probes.push_back(std::move(r));
    } else if (native == WinEncoderBackend::OneVpl) {
        WinEncoderProbeResult r = probeVplEncoder(adapter, dev.get());
        anyReady = anyReady || (r.status == WinProbeStatus::Ready);
        probes.push_back(std::move(r));
    }

    WinEncoderProbeResult mftHw = probeMftHardwareEncoder(adapter, dev.get());
    anyReady = anyReady || (mftHw.status == WinProbeStatus::Ready);
    probes.push_back(std::move(mftHw));
    return anyReady;
}

std::unique_ptr<IWinVideoEncoder> createWinVideoEncoder(WinEncoderBackend backend) {
    switch (backend) {
    case WinEncoderBackend::Nvenc:
        return std::make_unique<NvencEncoder>();
    case WinEncoderBackend::Amf:
        return std::make_unique<AmfEncoder>();
    case WinEncoderBackend::OneVpl:
        return std::make_unique<VplEncoder>();
    case WinEncoderBackend::MftHardware:
        return std::make_unique<MftEncoder>(true);
    case WinEncoderBackend::MftSoftware:
        return std::make_unique<MftEncoder>(false);
    case WinEncoderBackend::None:
        break;
    }
    return nullptr;
}

WinSystemProbeOutcome probeWindowsSystem(WinVirtualDisplayPool* vdisplay,
                                         WindowsDisplayTopologyPort* topology,
                                         std::atomic<bool>& shadersVerified,
                                         std::string_view targetDisplayId) {
    WinSystemProbeOutcome out;
    out.windowsBuild = detectWindowsBuildNumber();
    out.display = probeDisplayById(targetDisplayId);
    if (vdisplay != nullptr) out.vddInfo = vdisplay->probeDriver();
    if (topology != nullptr) out.displays = topology->listDisplays();

    WinEncoderChoiceInput input;
    input.displayPresent = out.display.hasDisplay || out.vddInfo.installed;
    input.displayAdapter = out.display.displayAdapter;

    if (shadersVerified.load(std::memory_order_acquire)) {
        input.shadersCompiled = true;
    } else {
        input.shadersCompiled =
            D3D11Converter::probeShaders(input.shaderError, input.shaderErrorCode);
        if (input.shadersCompiled) shadersVerified.store(true, std::memory_order_release);
    }

    if (input.displayPresent && input.shadersCompiled) {
        bool ownerHasHw = false;
        if (out.display.hasDisplay) {
            ownerHasHw = probeAdapterBackends(out.display.displayAdapter, input.probes);
        }
        if (!ownerHasHw) {
            for (const auto& adapter : out.display.allAdapters) {
                if ((out.display.hasDisplay && adapter.isDisplayOwner) ||
                    adapter.isSoftwareAdapter) {
                    continue;
                }
                probeAdapterBackends(adapter, input.probes);
            }
        }
        input.probes.push_back(probeMftSoftwareEncoder());
    }

    out.choice = chooseWindowsEncoder(input);
    out.probes = std::move(input.probes);
    return out;
}

PictureSupport buildWindowsPictureSupport(const WinSystemProbeOutcome& probe,
                                          const WindowsDisplayTopologyPort* topology) {
    PictureSupport out;
    out.reason = probe.choice.reason;
    out.detail = probe.choice.detail;
    out.code = probe.choice.code;
    out.encoderName = probe.choice.encoderName;
    out.softwareEncoder = probe.choice.isSoftware;
    out.maxReferenceDistance = maxWinRefDistanceForBackend(probe.choice.backend);
    out.virtualDisplayDriver = probe.vddInfo;
    out.displays = probe.displays;
    out.blankPhysicalSupported = topology != nullptr ? topology->supportsBlankingPhysical() : false;
    out.physicalMonitorsBlanked = topology != nullptr ? topology->physicalMonitorsBlanked() : false;

    const bool vddHdr10 = probe.vddInfo.installed &&
                          probe.vddInfo.id == VirtualDisplayDriverId::Satellite &&
                          probe.windowsBuild >= WIN11_22H2_BUILD;
    out.hdr10Supported =
        choiceSupportsHdr10(probe.choice) && (probe.display.hdr10Supported || vddHdr10);

    if (probe.display.hasDisplay) {
        out.screen.width = probe.display.width;
        out.screen.height = probe.display.height;
        out.screen.refreshHz = probe.display.refreshHz;
    } else if (probe.vddInfo.installed) {
        out.screen.width = VDISPLAY_FALLBACK_WIDTH;
        out.screen.height = VDISPLAY_FALLBACK_HEIGHT;
        out.screen.refreshHz =
            std::min(probe.vddInfo.maxRefreshHz > 0U ? probe.vddInfo.maxRefreshHz : 60U, 240U);
    }
    out.screen.hdr10 = out.hdr10Supported;
    out.screen.encoderCount = probe.choice.encoderCount;
    out.screen.encoders = probe.choice.encoders;
    return out;
}

std::vector<EncodeAdapterCapacity> probeWindowsEncodeAdapters() {
    std::vector<EncodeAdapterCapacity> caps;
    const WinDisplaySnapshot snap = probePrimaryDisplay();
    uint32_t idx = 0U;
    for (const auto& ad : snap.allAdapters) {
        if (ad.isSoftwareAdapter) continue;
        std::vector<WinEncoderProbeResult> probes;
        const bool anyReady = probeAdapterBackends(ad, probes);
        uint32_t maxSessions = 0U;
        for (const auto& p : probes) {
            if (p.status == WinProbeStatus::Ready) {
                maxSessions = std::max(maxSessions, sessionBudgetForBackend(p.backend));
            }
        }
        EncodeAdapterCapacity c;
        c.adapterIndex = idx++;
        c.primary = ad.isDisplayOwner || (c.adapterIndex == 0U);
        c.hardwareEncodeAvailable = anyReady && maxSessions > 0U;
        c.maxConcurrentSessions = maxSessions;
        caps.push_back(c);
    }
    if (caps.empty()) {
        caps.push_back(EncodeAdapterCapacity{0U, true, false, 0U, 0U, 0.0});
    }
    return caps;
}

bool resolveWindowsAdapterByIndex(uint32_t adapterIndex, WinAdapterInfo& outAdapter) {
    const WinDisplaySnapshot snap = probePrimaryDisplay();
    uint32_t idx = 0U;
    for (const auto& ad : snap.allAdapters) {
        if (ad.isSoftwareAdapter) continue;
        if (idx == adapterIndex) {
            outAdapter = ad;
            return true;
        }
        ++idx;
    }
    return false;
}

} // namespace satellite::screen::win

#endif
