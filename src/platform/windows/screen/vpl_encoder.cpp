// SPDX-License-Identifier: LGPL-3.0-or-later

#ifdef _WIN32

#include "platform/windows/screen/vpl_encoder.h"

#include "core/screen/win_vpl_lookup.h"
#include "platform/windows/screen/win_bitstream.h"

#include <d3d10.h>
#include <vpl/mfximplcaps.h>

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <vector>

namespace satellite::screen::win {

namespace {

// Standard cfgmgr32.dll ABI constants (avoids cfgmgr32.lib link dependency).
using ConfigRet = DWORD;
using DevInst = DWORD;
constexpr ConfigRet K_CR_SUCCESS = 0U;
constexpr ULONG K_CM_GETIDLIST_FILTER_CLASS = 0x00000200UL;
constexpr ULONG K_CM_GETIDLIST_FILTER_PRESENT = 0x00000100UL;
constexpr ULONG K_CM_LOCATE_DEVNODE_NORMAL = 0x00000000UL;
constexpr ULONG K_CM_REGISTRY_SOFTWARE = 0x00000001UL;
constexpr ULONG K_REG_DISPOSITION_OPEN_EXISTING = 0x00000001UL;

using CmGetDeviceIdListSizeWFn = ConfigRet(WINAPI*)(PULONG, PCWSTR, ULONG);
using CmGetDeviceIdListWFn = ConfigRet(WINAPI*)(PCWSTR, PWSTR, ULONG, ULONG);
using CmLocateDevNodeWFn = ConfigRet(WINAPI*)(DevInst*, PWSTR, ULONG);
using CmOpenDevNodeKeyFn = ConfigRet(WINAPI*)(DevInst, REGSAM, ULONG, ULONG, PHKEY, ULONG);

using MfxQueryImplsDescriptionFn = mfxHDL*(MFX_CDECL*)(mfxImplCapsDeliveryFormat, mfxU32*);
using MfxReleaseImplDescriptionFn = mfxStatus(MFX_CDECL*)(mfxHDL);
using MfxInitializeFn = mfxStatus(MFX_CDECL*)(mfxInitializationParam, mfxSession*);
using MfxInitExFn = mfxStatus(MFX_CDECL*)(mfxInitParam, mfxSession*);
using MfxCloseFn = mfxStatus(MFX_CDECL*)(mfxSession);
using MfxQueryVersionFn = mfxStatus(MFX_CDECL*)(mfxSession, mfxVersion*);
using MfxVideoCoreSetHandleFn = mfxStatus(MFX_CDECL*)(mfxSession, mfxHandleType, mfxHDL);
using MfxVideoCoreSetFrameAllocatorFn = mfxStatus(MFX_CDECL*)(mfxSession, mfxFrameAllocator*);
using MfxVideoCoreSyncOperationFn = mfxStatus(MFX_CDECL*)(mfxSession, mfxSyncPoint, mfxU32);
using MfxVideoEncodeQueryFn = mfxStatus(MFX_CDECL*)(mfxSession, mfxVideoParam*, mfxVideoParam*);
using MfxVideoEncodeQueryIoSurfFn = mfxStatus(MFX_CDECL*)(mfxSession, mfxVideoParam*,
                                                          mfxFrameAllocRequest*);
using MfxVideoEncodeInitFn = mfxStatus(MFX_CDECL*)(mfxSession, mfxVideoParam*);
using MfxVideoEncodeResetFn = mfxStatus(MFX_CDECL*)(mfxSession, mfxVideoParam*);
using MfxVideoEncodeCloseFn = mfxStatus(MFX_CDECL*)(mfxSession);
using MfxVideoEncodeFrameAsyncFn = mfxStatus(MFX_CDECL*)(mfxSession, mfxEncodeCtrl*,
                                                         mfxFrameSurface1*, mfxBitstream*,
                                                         mfxSyncPoint*);

std::string mfxStatusText(mfxStatus st) {
    return "oneVPL status " + std::to_string(static_cast<int>(st));
}

struct VplSurfaceSlot {
    ComPtr<ID3D11Texture2D> ownedTex;
    ID3D11Texture2D* externalTex = nullptr;
    UINT subresource = 0;
};

struct VplAllocContext {
    ComPtr<ID3D11Device> device;
    std::vector<std::unique_ptr<VplSurfaceSlot>> ownedSlots;
    VplSurfaceSlot externalSlot;
};

mfxStatus MFX_CDECL vplAlloc(mfxHDL pthis, mfxFrameAllocRequest* request,
                             mfxFrameAllocResponse* response) {
    if (pthis == nullptr || request == nullptr || response == nullptr) return MFX_ERR_NULL_PTR;
    auto* ctx = static_cast<VplAllocContext*>(pthis);
    if (!ctx->device) return MFX_ERR_NOT_INITIALIZED;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = request->Info.Width;
    desc.Height = request->Info.Height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = (request->Info.FourCC == MFX_FOURCC_P010) ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    const mfxU16 count = std::max<mfxU16>(request->NumFrameSuggested, 1U);
    auto* mids = new (std::nothrow) mfxMemId[count];
    if (mids == nullptr) return MFX_ERR_MEMORY_ALLOC;

    for (mfxU16 i = 0; i < count; ++i) {
        auto slot = std::make_unique<VplSurfaceSlot>();
        HRESULT hr = ctx->device->CreateTexture2D(&desc, nullptr, slot->ownedTex.put());
        if (FAILED(hr)) {
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            hr = ctx->device->CreateTexture2D(&desc, nullptr, slot->ownedTex.put());
        }
        if (FAILED(hr)) {
            delete[] mids;
            return MFX_ERR_MEMORY_ALLOC;
        }
        mids[i] = slot.get();
        ctx->ownedSlots.push_back(std::move(slot));
    }

    response->mids = mids;
    response->NumFrameActual = count;
    return MFX_ERR_NONE;
}

mfxStatus MFX_CDECL vplLock(mfxHDL /*pthis*/, mfxMemId /*mid*/, mfxFrameData* /*ptr*/) {
    return MFX_ERR_UNSUPPORTED;
}

mfxStatus MFX_CDECL vplUnlock(mfxHDL /*pthis*/, mfxMemId /*mid*/, mfxFrameData* /*ptr*/) {
    return MFX_ERR_UNSUPPORTED;
}

mfxStatus MFX_CDECL vplGetHdl(mfxHDL /*pthis*/, mfxMemId mid, mfxHDL* handle) {
    if (mid == nullptr || handle == nullptr) return MFX_ERR_NULL_PTR;
    auto* slot = static_cast<VplSurfaceSlot*>(mid);
    auto* pair = reinterpret_cast<mfxHDLPair*>(handle);
    ID3D11Texture2D* tex = slot->ownedTex ? slot->ownedTex.get() : slot->externalTex;
    if (tex == nullptr) return MFX_ERR_INVALID_HANDLE;
    pair->first = tex;
    pair->second = reinterpret_cast<mfxHDL>(static_cast<uintptr_t>(slot->subresource));
    return MFX_ERR_NONE;
}

mfxStatus MFX_CDECL vplFree(mfxHDL pthis, mfxFrameAllocResponse* response) {
    if (response == nullptr) return MFX_ERR_NONE;
    if (pthis != nullptr && response->mids != nullptr) {
        auto* ctx = static_cast<VplAllocContext*>(pthis);
        for (mfxU16 i = 0; i < response->NumFrameActual; ++i) {
            auto* target = static_cast<VplSurfaceSlot*>(response->mids[i]);
            ctx->ownedSlots.erase(
                std::remove_if(ctx->ownedSlots.begin(), ctx->ownedSlots.end(),
                               [target](const std::unique_ptr<VplSurfaceSlot>& s) {
                                   return s.get() == target;
                               }),
                ctx->ownedSlots.end());
        }
    }
    delete[] response->mids;
    response->mids = nullptr;
    response->NumFrameActual = 0;
    return MFX_ERR_NONE;
}

std::string readRegistryString(HKEY key, const wchar_t* valueName) {
    DWORD type = 0;
    DWORD byteSize = 0;
    if (RegQueryValueExW(key, valueName, nullptr, &type, nullptr, &byteSize) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || byteSize < sizeof(wchar_t) ||
        byteSize > 32768U) {
        return {};
    }
    std::wstring buf(byteSize / sizeof(wchar_t), L'\0');
    if (RegQueryValueExW(key, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()),
                         &byteSize) != ERROR_SUCCESS) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
    if (type == REG_EXPAND_SZ) {
        const DWORD expandedLen = ExpandEnvironmentStringsW(buf.c_str(), nullptr, 0);
        if (expandedLen > 0U && expandedLen <= 32768U) {
            std::wstring expanded(expandedLen, L'\0');
            if (ExpandEnvironmentStringsW(buf.c_str(), expanded.data(), expandedLen) > 0U) {
                while (!expanded.empty() && expanded.back() == L'\0') expanded.pop_back();
                buf = std::move(expanded);
            }
        }
    }
    return wideToUtf8(buf);
}

std::vector<std::string> listDllNamesInDir(const std::string& dirUtf8) {
    std::vector<std::string> names;
    const std::wstring pattern = utf8ToWide(joinWindowsPath(dirUtf8, "*.dll"));
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return names;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U) {
            names.push_back(wideToUtf8(fd.cFileName));
        }
    } while (FindNextFileW(find, &fd) != FALSE);
    FindClose(find);
    return names;
}

// Discovers Intel's signed oneVPL / Media SDK runtime DLL strictly via the graphics
// adapter's DriverStore registry entries (cfgmgr32.dll) or System32 — never PATH or CWD.
UniqueModule loadHardenedIntelRuntime(uint32_t targetDeviceId, std::string& errorDetail,
                                      int64_t& errorCode) {
    const std::string sysRoot = windowsRootDirUtf8();
    UniqueModule cfgMod = loadSystem32Dll(L"cfgmgr32.dll");
    if (cfgMod && !sysRoot.empty()) {
        auto* getListSize =
            procAddress<CmGetDeviceIdListSizeWFn>(cfgMod.get(), "CM_Get_Device_ID_List_SizeW");
        auto* getList = procAddress<CmGetDeviceIdListWFn>(cfgMod.get(), "CM_Get_Device_ID_ListW");
        auto* locateDev = procAddress<CmLocateDevNodeWFn>(cfgMod.get(), "CM_Locate_DevNodeW");
        auto* openKey = procAddress<CmOpenDevNodeKeyFn>(cfgMod.get(), "CM_Open_DevNode_Key");

        if (getListSize != nullptr && getList != nullptr && locateDev != nullptr &&
            openKey != nullptr) {
            constexpr const wchar_t* DISPLAY_CLASS_GUID = L"{4d36e968-e325-11ce-bfc1-08002be10318}";
            ULONG listChars = 0;
            const ULONG flags = K_CM_GETIDLIST_FILTER_CLASS | K_CM_GETIDLIST_FILTER_PRESENT;
            if (getListSize(&listChars, DISPLAY_CLASS_GUID, flags) == K_CR_SUCCESS &&
                listChars > 1U && listChars <= 65536U) {
                std::wstring multiSz(listChars, L'\0');
                if (getList(DISPLAY_CLASS_GUID, multiSz.data(), listChars, flags) == K_CR_SUCCESS) {
                    struct Candidate {
                        std::string dir;
                        bool exactDeviceMatch = false;
                    };
                    std::vector<Candidate> candidates;

                    for (const wchar_t* p = multiSz.c_str(); *p != L'\0';
                         p += std::wcslen(p) + 1U) {
                        const std::string instUtf8 = wideToUtf8(p);
                        const auto parsed = parseIntelDeviceInstanceId(instUtf8);
                        if (!parsed.has_value()) continue;

                        DevInst devInst = 0;
                        std::wstring mutableId(p);
                        if (locateDev(&devInst, mutableId.data(), K_CM_LOCATE_DEVNODE_NORMAL) !=
                            K_CR_SUCCESS) {
                            continue;
                        }
                        HKEY hkey = nullptr;
                        if (openKey(devInst, KEY_READ, 0U, K_REG_DISPOSITION_OPEN_EXISTING, &hkey,
                                    K_CM_REGISTRY_SOFTWARE) != K_CR_SUCCESS ||
                            hkey == nullptr) {
                            continue;
                        }
                        std::string vplDir = readRegistryString(hkey, L"DriverStorePathForVPL");
                        std::string msdkDir =
                            readRegistryString(hkey, L"DriverStorePathForMediaSDK");
                        RegCloseKey(hkey);

                        const bool exact =
                            targetDeviceId != 0U && parsed->deviceId == targetDeviceId;
                        if (!vplDir.empty() && isTrustedIntelDriverDir(vplDir, sysRoot)) {
                            candidates.push_back({std::move(vplDir), exact});
                        }
                        if (!msdkDir.empty() && isTrustedIntelDriverDir(msdkDir, sysRoot)) {
                            candidates.push_back({std::move(msdkDir), exact});
                        }
                    }

                    std::stable_sort(candidates.begin(), candidates.end(),
                                     [](const Candidate& a, const Candidate& b) {
                                         return a.exactDeviceMatch && !b.exactDeviceMatch;
                                     });

                    for (const auto& cand : candidates) {
                        const auto dlls = listDllNamesInDir(cand.dir);
                        const auto selected = selectIntelRuntimeDll(dlls);
                        if (!selected.has_value()) continue;
                        const std::wstring fullPath =
                            utf8ToWide(joinWindowsPath(cand.dir, *selected));
                        UniqueModule mod = loadVerifiedDriverDll(fullPath);
                        if (mod) return mod;
                    }
                }
            }
        }
    }

    // Legacy fallback: signed Intel runtimes installed directly in System32.
    static constexpr const wchar_t* SYSTEM32_CANDIDATES[] = {
        L"libmfx64-gen.dll",
        L"libmfxhw64.dll",
    };
    for (const wchar_t* name : SYSTEM32_CANDIDATES) {
        UniqueModule mod = loadSystem32Dll(name);
        if (mod) return mod;
    }

    errorCode = static_cast<int64_t>(ERROR_MOD_NOT_FOUND);
    errorDetail = "Intel oneVPL / Quick Sync driver runtime not found in DriverStore or System32";
    return {};
}

bool luidMatches(const mfxExtendedDeviceId& ext, uint32_t luidLow, int32_t luidHigh) noexcept {
    if (ext.LUIDValid == 0U) return false;
    LUID expected{};
    expected.LowPart = luidLow;
    expected.HighPart = luidHigh;
    LUID actual{};
    std::memcpy(&actual, ext.DeviceLUID, sizeof(LUID));
    return actual.LowPart == expected.LowPart && actual.HighPart == expected.HighPart;
}

// Fixed BRCParamMultiplier covering up to 262 Mbps so soft MFXVideoENCODE_Reset()
// never changes BRCParamMultiplier / BufferSizeInKB / InitialDelayInKB (Intel QSV
// rejects soft bitrate resets with MFX_ERR_INCOMPATIBLE_VIDEO_PARAM if those move).
constexpr mfxU16 K_FIXED_VPL_BRC_MULTIPLIER = 4U;

void computeBrcParams(uint64_t bps, uint32_t fps, mfxU16& targetKbps, mfxU16& maxKbps,
                      mfxU16& bufferKb, mfxU16& initialDelayKb, mfxU16& multiplier) noexcept {
    const uint64_t clampedBps = std::clamp<uint64_t>(bps, 100'000ULL, 250'000'000ULL);
    const uint64_t kbps = std::max<uint64_t>(clampedBps / 1000ULL, 100ULL);
    const uint64_t clampedFps = std::max<uint64_t>(fps, 1ULL);
    const uint64_t oneFrameKb = std::max<uint64_t>(clampedBps / (clampedFps * 8000ULL), 16ULL);

    multiplier = K_FIXED_VPL_BRC_MULTIPLIER;
    targetKbps = static_cast<mfxU16>(
        std::clamp<uint64_t>(kbps / K_FIXED_VPL_BRC_MULTIPLIER, 1ULL, 65535ULL));
    maxKbps = targetKbps;
    bufferKb = static_cast<mfxU16>(
        std::clamp<uint64_t>(oneFrameKb / K_FIXED_VPL_BRC_MULTIPLIER, 1ULL, 65535ULL));
    initialDelayKb = bufferKb;
}

} // namespace

struct VplEncoder::RuntimeApi {
    MfxQueryImplsDescriptionFn queryImpls = nullptr;
    MfxReleaseImplDescriptionFn releaseImpl = nullptr;
    MfxInitializeFn initialize = nullptr;
    MfxInitExFn initEx = nullptr;
    MfxCloseFn close = nullptr;
    MfxQueryVersionFn queryVersion = nullptr;
    MfxVideoCoreSetHandleFn setHandle = nullptr;
    MfxVideoCoreSetFrameAllocatorFn setAllocator = nullptr;
    MfxVideoCoreSyncOperationFn syncOp = nullptr;
    MfxVideoEncodeQueryFn encodeQuery = nullptr;
    MfxVideoEncodeQueryIoSurfFn encodeQueryIoSurf = nullptr;
    MfxVideoEncodeInitFn encodeInit = nullptr;
    MfxVideoEncodeResetFn encodeReset = nullptr;
    MfxVideoEncodeCloseFn encodeClose = nullptr;
    MfxVideoEncodeFrameAsyncFn encodeFrameAsync = nullptr;
    VplAllocContext allocCtx;

    bool resolve(HMODULE mod) noexcept {
        queryImpls = procAddress<MfxQueryImplsDescriptionFn>(mod, "MFXQueryImplsDescription");
        releaseImpl = procAddress<MfxReleaseImplDescriptionFn>(mod, "MFXReleaseImplDescription");
        initialize = procAddress<MfxInitializeFn>(mod, "MFXInitialize");
        initEx = procAddress<MfxInitExFn>(mod, "MFXInitEx");
        close = procAddress<MfxCloseFn>(mod, "MFXClose");
        queryVersion = procAddress<MfxQueryVersionFn>(mod, "MFXQueryVersion");
        setHandle = procAddress<MfxVideoCoreSetHandleFn>(mod, "MFXVideoCORE_SetHandle");
        setAllocator =
            procAddress<MfxVideoCoreSetFrameAllocatorFn>(mod, "MFXVideoCORE_SetFrameAllocator");
        syncOp = procAddress<MfxVideoCoreSyncOperationFn>(mod, "MFXVideoCORE_SyncOperation");
        encodeQuery = procAddress<MfxVideoEncodeQueryFn>(mod, "MFXVideoENCODE_Query");
        encodeQueryIoSurf =
            procAddress<MfxVideoEncodeQueryIoSurfFn>(mod, "MFXVideoENCODE_QueryIOSurf");
        encodeInit = procAddress<MfxVideoEncodeInitFn>(mod, "MFXVideoENCODE_Init");
        encodeReset = procAddress<MfxVideoEncodeResetFn>(mod, "MFXVideoENCODE_Reset");
        encodeClose = procAddress<MfxVideoEncodeCloseFn>(mod, "MFXVideoENCODE_Close");
        encodeFrameAsync =
            procAddress<MfxVideoEncodeFrameAsyncFn>(mod, "MFXVideoENCODE_EncodeFrameAsync");

        const bool hasSessionInit = (initialize != nullptr) || (initEx != nullptr);
        return hasSessionInit && close != nullptr && setHandle != nullptr &&
               setAllocator != nullptr && syncOp != nullptr && encodeQuery != nullptr &&
               encodeInit != nullptr && encodeReset != nullptr && encodeClose != nullptr &&
               encodeFrameAsync != nullptr;
    }
};

namespace {

bool openVplSessionForAdapter(const VplEncoder::RuntimeApi& api, uint32_t luidLow, int32_t luidHigh,
                              uint32_t deviceId, mfxSession& outSession, std::string& runtimeVer,
                              std::array<HostEncoder, HostScreen::MAX_ENCODERS>* outCodecs,
                              uint8_t* outCodecCount, std::string& errorDetail,
                              int64_t& errorCode) {
    outSession = nullptr;
    if (api.queryImpls != nullptr && api.releaseImpl != nullptr && api.initialize != nullptr) {
        mfxU32 numDescs = 0;
        mfxHDL* descHandles = api.queryImpls(MFX_IMPLCAPS_IMPLDESCSTRUCTURE, &numDescs);
        mfxU32 numExt = 0;
        mfxHDL* extHandles = api.queryImpls(MFX_IMPLCAPS_DEVICE_ID_EXTENDED, &numExt);

        int matchedIdx = -1;
        int fallbackIdx = -1;
        if (descHandles != nullptr && numDescs > 0U) {
            for (mfxU32 i = 0; i < numDescs; ++i) {
                const auto* desc = static_cast<const mfxImplDescription*>(descHandles[i]);
                if (desc == nullptr || desc->Impl != MFX_IMPL_TYPE_HARDWARE) continue;
                if (fallbackIdx < 0) fallbackIdx = static_cast<int>(i);
                if (extHandles != nullptr && i < numExt && extHandles[i] != nullptr) {
                    const auto* ext = static_cast<const mfxExtendedDeviceId*>(extHandles[i]);
                    if (luidMatches(*ext, luidLow, luidHigh)) {
                        matchedIdx = static_cast<int>(i);
                        break;
                    }
                    if (ext->LUIDValid == 0U && ext->VendorID == PCI_VENDOR_INTEL &&
                        deviceId != 0U && ext->DeviceID == deviceId) {
                        matchedIdx = static_cast<int>(i);
                    }
                }
            }
        }

        const int chosen = matchedIdx >= 0 ? matchedIdx : fallbackIdx;
        mfxU32 vendorImplId = 0;
        if (chosen >= 0 && descHandles != nullptr) {
            const auto* desc = static_cast<const mfxImplDescription*>(descHandles[chosen]);
            vendorImplId = desc->VendorImplID;
            runtimeVer = std::to_string(desc->ApiVersion.Major) + "." +
                         std::to_string(desc->ApiVersion.Minor);

            if (outCodecs != nullptr && outCodecCount != nullptr) {
                auto addCodec = [&](VideoCodec vc, mfxU32 fourcc) {
                    if (*outCodecCount >= HostScreen::MAX_ENCODERS) return;
                    for (mfxU16 c = 0; c < desc->Enc.NumCodecs; ++c) {
                        const auto& codec = desc->Enc.Codecs[c];
                        if (codec.CodecID != fourcc) continue;
                        uint32_t maxW = 0;
                        uint32_t maxH = 0;
                        bool supportsMain10 = false;
                        for (mfxU16 p = 0; p < codec.NumProfiles; ++p) {
                            const auto& prof = codec.Profiles[p];
                            if (vc == VideoCodec::Hevc &&
                                prof.Profile == static_cast<mfxU32>(MFX_PROFILE_HEVC_MAIN10)) {
                                supportsMain10 = true;
                            }
                            for (mfxU16 m = 0; m < prof.NumMemTypes; ++m) {
                                const auto& mem = prof.MemDesc[m];
                                if (mem.MemHandleType == MFX_RESOURCE_DX11_TEXTURE || maxW == 0U) {
                                    maxW = std::max<uint32_t>(maxW, mem.Width.Max);
                                    maxH = std::max<uint32_t>(maxH, mem.Height.Max);
                                }
                            }
                        }
                        if (maxW == 0U) maxW = 4096U;
                        if (maxH == 0U) maxH = 4096U;
                        HostEncoder enc;
                        enc.codec = vc;
                        enc.maxWidth = maxW;
                        enc.maxHeight = maxH;
                        enc.hdr10 = supportsMain10;
                        (*outCodecs)[(*outCodecCount)++] = enc;
                        return;
                    }
                };
                addCodec(VideoCodec::H264, MFX_CODEC_AVC);
                addCodec(VideoCodec::Hevc, MFX_CODEC_HEVC);
            }
        }

        if (extHandles != nullptr) {
            for (mfxU32 i = 0; i < numExt; ++i) {
                if (extHandles[i] != nullptr) api.releaseImpl(extHandles[i]);
            }
        }
        if (descHandles != nullptr) {
            for (mfxU32 i = 0; i < numDescs; ++i) {
                if (descHandles[i] != nullptr) api.releaseImpl(descHandles[i]);
            }
        }

        if (chosen >= 0) {
            mfxInitializationParam initParam{};
            initParam.AccelerationMode = MFX_ACCEL_MODE_VIA_D3D11;
            initParam.VendorImplID = vendorImplId;
            const mfxStatus st = api.initialize(initParam, &outSession);
            if (st == MFX_ERR_NONE && outSession != nullptr) return true;
            errorCode = static_cast<int64_t>(st);
            errorDetail = "MFXInitialize failed (" + mfxStatusText(st) + ")";
        }
    }

    if (api.initEx != nullptr) {
        mfxInitParam par{};
        par.Implementation = MFX_IMPL_HARDWARE_ANY | MFX_IMPL_VIA_D3D11;
        par.Version.Major = 1;
        par.Version.Minor = 0;
        const mfxStatus st = api.initEx(par, &outSession);
        if (st == MFX_ERR_NONE && outSession != nullptr) {
            if (api.queryVersion != nullptr) {
                mfxVersion ver{};
                if (api.queryVersion(outSession, &ver) == MFX_ERR_NONE) {
                    runtimeVer = std::to_string(ver.Major) + "." + std::to_string(ver.Minor);
                }
            }
            return true;
        }
        errorCode = static_cast<int64_t>(st);
        errorDetail = "MFXInitEx failed (" + mfxStatusText(st) + ")";
    }

    return false;
}

bool probeLegacyCodec(const VplEncoder::RuntimeApi& api, mfxSession session, mfxU32 codecId) {
    mfxVideoParam in{};
    in.mfx.CodecId = codecId;
    in.mfx.TargetUsage = MFX_TARGETUSAGE_BEST_SPEED;
    in.mfx.RateControlMethod = MFX_RATECONTROL_CBR;
    in.mfx.TargetKbps = 8000;
    in.mfx.FrameInfo.FourCC = MFX_FOURCC_NV12;
    in.mfx.FrameInfo.ChromaFormat = MFX_CHROMAFORMAT_YUV420;
    in.mfx.FrameInfo.Width = 1920;
    in.mfx.FrameInfo.Height = 1088;
    in.mfx.FrameInfo.CropW = 1920;
    in.mfx.FrameInfo.CropH = 1080;
    in.mfx.FrameInfo.FrameRateExtN = 60;
    in.mfx.FrameInfo.FrameRateExtD = 1;
    in.mfx.FrameInfo.PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
    in.IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY;
    mfxVideoParam out = in;
    const mfxStatus st = api.encodeQuery(session, &in, &out);
    return st >= MFX_ERR_NONE;
}

} // namespace

WinEncoderProbeResult probeVplEncoder(const WinAdapterInfo& adapter, ID3D11Device* device) {
    WinEncoderProbeResult out;
    out.backend = WinEncoderBackend::OneVpl;
    out.adapterLuidLow = adapter.luidLow;
    out.adapterLuidHigh = adapter.luidHigh;
    out.adapterName = adapter.name;

    if (device == nullptr) {
        out.status = WinProbeStatus::Failed;
        out.detail = "D3D11 device unavailable for Intel oneVPL probe";
        return out;
    }

    std::string detail;
    int64_t code = 0;
    UniqueModule mod = loadHardenedIntelRuntime(adapter.deviceId, detail, code);
    if (!mod) {
        out.status = WinProbeStatus::NotPresent;
        out.detail = std::move(detail);
        out.code = code;
        return out;
    }

    VplEncoder::RuntimeApi api;
    if (!api.resolve(mod.get())) {
        out.status = WinProbeStatus::Failed;
        out.code = static_cast<int64_t>(ERROR_PROC_NOT_FOUND);
        out.detail = "Intel oneVPL runtime DLL is missing required MFX entry points";
        return out;
    }

    mfxSession session = nullptr;
    if (!openVplSessionForAdapter(api, adapter.luidLow, adapter.luidHigh, adapter.deviceId, session,
                                  out.runtimeVersion, &out.codecs, &out.codecCount, detail, code)) {
        out.status = WinProbeStatus::Failed;
        out.detail = std::move(detail);
        out.code = code;
        return out;
    }

    // Ensure multithread protection on the D3D11 device before attaching it.
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D10Multithread), mt.vput())) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }

    const mfxStatus handleSt = api.setHandle(session, MFX_HANDLE_D3D11_DEVICE, device);
    if (handleSt != MFX_ERR_NONE) {
        api.close(session);
        out.status = WinProbeStatus::Failed;
        out.code = static_cast<int64_t>(handleSt);
        out.detail = "MFXVideoCORE_SetHandle(D3D11) failed (" + mfxStatusText(handleSt) + ")";
        return out;
    }

    // Legacy Media SDK DLLs do not return capability lists from MFXQueryImplsDescription.
    if (out.codecCount == 0U) {
        if (probeLegacyCodec(api, session, MFX_CODEC_AVC)) {
            out.codecs[out.codecCount++] = {VideoCodec::H264, 4096U, 4096U, false};
        }
        if (out.codecCount < HostScreen::MAX_ENCODERS &&
            probeLegacyCodec(api, session, MFX_CODEC_HEVC)) {
            out.codecs[out.codecCount++] = {VideoCodec::Hevc, 4096U, 4096U, false};
        }
    }

    api.close(session);
    if (out.codecCount == 0U) {
        out.status = WinProbeStatus::NoSupportedCodecs;
        out.detail = "Intel GPU exposes no H.264 or HEVC Quick Sync encoder";
        return out;
    }

    out.status = WinProbeStatus::Ready;
    return out;
}

bool VplEncoder::initialize(const WinEncoderConfig& cfg, std::string& errorDetail,
                            int64_t& errorCode) {
    shutdown();
    if (cfg.device == nullptr || cfg.width == 0U || cfg.height == 0U) {
        errorDetail = "Invalid Intel oneVPL configuration";
        errorCode = E_INVALIDARG;
        return false;
    }

    runtimeMod_ = loadHardenedIntelRuntime(cfg.adapterDeviceId, errorDetail, errorCode);
    if (!runtimeMod_) return false;

    api_ = new RuntimeApi();
    if (!api_->resolve(runtimeMod_.get())) {
        errorCode = static_cast<int64_t>(ERROR_PROC_NOT_FOUND);
        errorDetail = "Intel oneVPL runtime is missing required MFX entry points";
        shutdown();
        return false;
    }

    device_.reset(cfg.device);
    device_->AddRef();
    if (cfg.context != nullptr) {
        context_.reset(cfg.context);
        context_->AddRef();
    } else {
        device_->GetImmediateContext(context_.put());
    }
    api_->allocCtx.device = device_;

    {
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(device_->QueryInterface(__uuidof(ID3D10Multithread), mt.vput())) && mt) {
            mt->SetMultithreadProtected(TRUE);
        }
    }

    std::string runtimeVer;
    if (!openVplSessionForAdapter(*api_, cfg.adapterLuidLow, cfg.adapterLuidHigh,
                                  cfg.adapterDeviceId, session_, runtimeVer, nullptr, nullptr,
                                  errorDetail, errorCode)) {
        shutdown();
        return false;
    }

    mfxStatus st = api_->setHandle(session_, MFX_HANDLE_D3D11_DEVICE, device_.get());
    if (st != MFX_ERR_NONE) {
        errorCode = static_cast<int64_t>(st);
        errorDetail = "MFXVideoCORE_SetHandle(D3D11) failed (" + mfxStatusText(st) + ")";
        shutdown();
        return false;
    }

    std::memset(&allocator_, 0, sizeof(allocator_));
    allocator_.pthis = &api_->allocCtx;
    allocator_.Alloc = &vplAlloc;
    allocator_.Lock = &vplLock;
    allocator_.Unlock = &vplUnlock;
    allocator_.GetHDL = &vplGetHdl;
    allocator_.Free = &vplFree;

    st = api_->setAllocator(session_, &allocator_);
    if (st != MFX_ERR_NONE) {
        errorCode = static_cast<int64_t>(st);
        errorDetail = "MFXVideoCORE_SetFrameAllocator failed (" + mfxStatusText(st) + ")";
        shutdown();
        return false;
    }

    codec_ = cfg.codec;
    hdr10_ = cfg.hdr10 && (codec_ == VideoCodec::Hevc);
    hdr10Metadata_ = cfg.hdr10Metadata;
    ltrEnabled_ = cfg.enableLtr;
    nextLtrSlot_ = 0U;
    framesSinceLtrMark_ = 0U;
    ltrEntries_ = {};
    width_ = cfg.width;
    height_ = cfg.height;
    fps_ = std::max<uint32_t>(cfg.fps, 1U);
    currentBitrate_ = std::clamp<uint64_t>(cfg.bitsPerSecond, 100'000ULL, 250'000'000ULL);
    frameIndex_ = 0;
    needFirstKeyframe_ = true;

    const auto alignedW = static_cast<mfxU16>((width_ + 15U) & ~15U);
    const auto alignedH = static_cast<mfxU16>((height_ + 15U) & ~15U);

    // Intel oneVPL D3D11 surfaces must match the 16-aligned FrameInfo dimensions
    // (e.g. 1920x1088 for 1080p); allocate an aligned GPU staging texture when
    // the converter output isn't already a multiple of 16.
    if (alignedW != width_ || alignedH != height_) {
        D3D11_TEXTURE2D_DESC alignedDesc{};
        alignedDesc.Width = alignedW;
        alignedDesc.Height = alignedH;
        alignedDesc.MipLevels = 1U;
        alignedDesc.ArraySize = 1U;
        alignedDesc.Format = hdr10_ ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
        alignedDesc.SampleDesc.Count = 1U;
        alignedDesc.Usage = D3D11_USAGE_DEFAULT;
        alignedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const HRESULT texHr =
            device_->CreateTexture2D(&alignedDesc, nullptr, alignedNv12Tex_.put());
        if (FAILED(texHr) || !alignedNv12Tex_) {
            errorCode = static_cast<int64_t>(texHr);
            errorDetail = "CreateTexture2D(oneVPL aligned YUV) failed (" + hrHex(texHr) + ")";
            shutdown();
            return false;
        }
    }
    hasAlignedFrame_ = false;

    std::memset(&params_, 0, sizeof(params_));
    params_.AsyncDepth = 1;
    params_.IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY;
    params_.mfx.CodecId = (codec_ == VideoCodec::Hevc) ? MFX_CODEC_HEVC : MFX_CODEC_AVC;
    if (codec_ == VideoCodec::Hevc) {
        params_.mfx.CodecProfile = hdr10_ ? static_cast<mfxU16>(MFX_PROFILE_HEVC_MAIN10)
                                          : static_cast<mfxU16>(MFX_PROFILE_HEVC_MAIN);
    } else {
        params_.mfx.CodecProfile = static_cast<mfxU16>(MFX_PROFILE_AVC_HIGH);
    }
    params_.mfx.TargetUsage = MFX_TARGETUSAGE_BEST_SPEED;
    params_.mfx.GopPicSize = 0xFFFFU;
    params_.mfx.GopRefDist = 1; // 0 B-frames
    params_.mfx.IdrInterval = (codec_ == VideoCodec::Hevc) ? 0U : 0xFFFFU;
    params_.mfx.NumRefFrame = ltrEnabled_ ? 4U : 1U;
    params_.mfx.NumSlice = 1;
    params_.mfx.LowPower = MFX_CODINGOPTION_ON;
    params_.mfx.RateControlMethod = MFX_RATECONTROL_CBR;
    computeBrcParams(currentBitrate_, fps_, params_.mfx.TargetKbps, params_.mfx.MaxKbps,
                     params_.mfx.BufferSizeInKB, params_.mfx.InitialDelayInKB,
                     params_.mfx.BRCParamMultiplier);

    params_.mfx.FrameInfo.FourCC = hdr10_ ? MFX_FOURCC_P010 : MFX_FOURCC_NV12;
    params_.mfx.FrameInfo.ChromaFormat = MFX_CHROMAFORMAT_YUV420;
    params_.mfx.FrameInfo.BitDepthLuma = hdr10_ ? 10U : 8U;
    params_.mfx.FrameInfo.BitDepthChroma = hdr10_ ? 10U : 8U;
    params_.mfx.FrameInfo.Shift = hdr10_ ? 1U : 0U;
    params_.mfx.FrameInfo.Width = alignedW;
    params_.mfx.FrameInfo.Height = alignedH;
    params_.mfx.FrameInfo.CropX = 0;
    params_.mfx.FrameInfo.CropY = 0;
    params_.mfx.FrameInfo.CropW = static_cast<mfxU16>(width_);
    params_.mfx.FrameInfo.CropH = static_cast<mfxU16>(height_);
    params_.mfx.FrameInfo.FrameRateExtN = fps_;
    params_.mfx.FrameInfo.FrameRateExtD = 1;
    params_.mfx.FrameInfo.AspectRatioW = 1;
    params_.mfx.FrameInfo.AspectRatioH = 1;
    params_.mfx.FrameInfo.PicStruct = MFX_PICSTRUCT_PROGRESSIVE;

    std::memset(&co1_, 0, sizeof(co1_));
    co1_.Header.BufferId = MFX_EXTBUFF_CODING_OPTION;
    co1_.Header.BufferSz = sizeof(co1_);
    co1_.NalHrdConformance = MFX_CODINGOPTION_OFF;
    co1_.PicTimingSEI = MFX_CODINGOPTION_OFF;
    co1_.AUDelimiter = MFX_CODINGOPTION_OFF;
    co1_.VuiNalHrdParameters = MFX_CODINGOPTION_OFF;
    co1_.SingleSeiNalUnit = MFX_CODINGOPTION_OFF;
    co1_.MaxDecFrameBuffering = ltrEnabled_ ? 4U : 1U;

    std::memset(&co2_, 0, sizeof(co2_));
    co2_.Header.BufferId = MFX_EXTBUFF_CODING_OPTION2;
    co2_.Header.BufferSz = sizeof(co2_);
    co2_.SkipFrame = MFX_SKIPFRAME_NO_SKIP;
    co2_.RepeatPPS = MFX_CODINGOPTION_ON;
    co2_.AdaptiveI = MFX_CODINGOPTION_OFF;
    co2_.AdaptiveB = MFX_CODINGOPTION_OFF;
    co2_.LookAheadDepth = 0;
    co2_.BRefType = MFX_B_REF_OFF;
    if (cfg.maxFrameBytes > 0U) {
        // Cap peak frame size to prevent Intel QSV CBR 4x P-frame bursts.
        co2_.MaxFrameSize = cfg.maxFrameBytes;
    }

    std::memset(&co3_, 0, sizeof(co3_));
    co3_.Header.BufferId = MFX_EXTBUFF_CODING_OPTION3;
    co3_.Header.BufferSz = sizeof(co3_);
    co3_.GPB = MFX_CODINGOPTION_OFF;
    co3_.BitstreamRestriction = MFX_CODINGOPTION_ON;
    co3_.LowDelayHrd = MFX_CODINGOPTION_ON;
    co3_.ScenarioInfo = MFX_SCENARIO_GAME_STREAMING;
    co3_.BRCPanicMode = MFX_CODINGOPTION_OFF;

    std::memset(&vsi_, 0, sizeof(vsi_));
    vsi_.Header.BufferId = MFX_EXTBUFF_VIDEO_SIGNAL_INFO;
    vsi_.Header.BufferSz = sizeof(vsi_);
    vsi_.VideoFormat = 5;
    vsi_.VideoFullRange = 0;
    vsi_.ColourDescriptionPresent = 1;
    vsi_.ColourPrimaries = hdr10_ ? VUI_COLOUR_BT2020_PRIMARIES : VUI_COLOUR_BT709;
    vsi_.TransferCharacteristics = hdr10_ ? VUI_TRANSFER_PQ_ST2084 : VUI_COLOUR_BT709;
    vsi_.MatrixCoefficients = hdr10_ ? VUI_MATRIX_BT2020_NCL : VUI_COLOUR_BT709;

    mfxU16 numExt = 0U;
    extBufs_[numExt++] = &co1_.Header;
    extBufs_[numExt++] = &co2_.Header;
    extBufs_[numExt++] = &co3_.Header;
    extBufs_[numExt++] = &vsi_.Header;

    if (hdr10_) {
        std::memset(&mdcv_, 0, sizeof(mdcv_));
        mdcv_.Header.BufferId = MFX_EXTBUFF_MASTERING_DISPLAY_COLOUR_VOLUME;
        mdcv_.Header.BufferSz = sizeof(mdcv_);
        mdcv_.InsertPayloadToggle = MFX_PAYLOAD_IDR;
        for (size_t i = 0U; i < 3U; ++i) {
            mdcv_.DisplayPrimariesX[i] = hdr10Metadata_.displayPrimariesX[i];
            mdcv_.DisplayPrimariesY[i] = hdr10Metadata_.displayPrimariesY[i];
        }
        mdcv_.WhitePointX = hdr10Metadata_.whitePointX;
        mdcv_.WhitePointY = hdr10Metadata_.whitePointY;
        mdcv_.MaxDisplayMasteringLuminance = hdr10Metadata_.maxMasteringLuminance;
        mdcv_.MinDisplayMasteringLuminance = hdr10Metadata_.minMasteringLuminance;

        std::memset(&clli_, 0, sizeof(clli_));
        clli_.Header.BufferId = MFX_EXTBUFF_CONTENT_LIGHT_LEVEL_INFO;
        clli_.Header.BufferSz = sizeof(clli_);
        clli_.InsertPayloadToggle = MFX_PAYLOAD_IDR;
        clli_.MaxContentLightLevel = hdr10Metadata_.maxContentLightLevel;
        clli_.MaxPicAverageLightLevel = hdr10Metadata_.maxFrameAverageLightLevel;

        extBufs_[numExt++] = &mdcv_.Header;
        extBufs_[numExt++] = &clli_.Header;
    }

    params_.ExtParam = extBufs_;
    params_.NumExtParam = numExt;

    st = api_->encodeQuery(session_, &params_, &params_);
    if (st < MFX_ERR_NONE) {
        // Older Intel integrated GPUs without VDEnc for this codec require shader mode.
        params_.mfx.LowPower = MFX_CODINGOPTION_OFF;
        st = api_->encodeQuery(session_, &params_, &params_);
    }
    if (st < MFX_ERR_NONE) {
        errorCode = static_cast<int64_t>(st);
        errorDetail = "MFXVideoENCODE_Query failed (" + mfxStatusText(st) + ")";
        shutdown();
        return false;
    }

    st = api_->encodeInit(session_, &params_);
    if (st < MFX_ERR_NONE) {
        errorCode = static_cast<int64_t>(st);
        errorDetail = "MFXVideoENCODE_Init failed (" + mfxStatusText(st) + ")";
        shutdown();
        return false;
    }
    encoderInitialized_ = true;

    const size_t bsBytes =
        std::max<size_t>(static_cast<size_t>(width_) * height_ * 2U, size_t{2} * 1024U * 1024U);
    bitstreamStorage_.assign(bsBytes, 0U);
    sanitizedBuf_.reserve(bsBytes);
    // High-resolution waitable timer (Windows 10 1803+) for sub-ms VPL busy waits.
    constexpr DWORD K_CREATE_WAITABLE_TIMER_HIGH_RESOLUTION = 0x00000002U;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, K_CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    if (timer == nullptr) { timer = CreateWaitableTimerW(nullptr, TRUE, nullptr); }
    busyTimer_.reset(timer);
    return true;
}

bool VplEncoder::applyDynamicBitrate(uint64_t bitsPerSecond) {
    if (!encoderInitialized_ || session_ == nullptr || api_ == nullptr) return false;
    const uint64_t clamped = std::clamp<uint64_t>(bitsPerSecond, 100'000ULL, 250'000'000ULL);
    if (clamped == currentBitrate_) return true;

    mfxVideoParam next = params_;
    const mfxU16 mult = std::max<mfxU16>(next.mfx.BRCParamMultiplier, 1U);
    const uint64_t kbps = std::max<uint64_t>(clamped / 1000ULL, 100ULL);
    // Keep BufferSizeInKB, InitialDelayInKB, and BRCParamMultiplier constant
    // so Intel QSV accepts soft dynamic bitrate reset without IDR re-init.
    next.mfx.TargetKbps = static_cast<mfxU16>(std::clamp<uint64_t>(kbps / mult, 1ULL, 65535ULL));
    next.mfx.MaxKbps = next.mfx.TargetKbps;
    const mfxStatus st = api_->encodeReset(session_, &next);
    if (st >= MFX_ERR_NONE) {
        params_ = next;
        currentBitrate_ = clamped;
        return true;
    }
    return false;
}

int VplEncoder::findLtrEntryForFrame(uint32_t refFrame) const noexcept {
    if (!ltrEnabled_ || refFrame == 0U) return -1;
    for (size_t i = 0U; i < MAX_VPL_LTR_ENTRIES; ++i) {
        if (ltrEntries_[i].valid && ltrEntries_[i].frame == refFrame) return static_cast<int>(i);
    }
    return -1;
}

WinEncodeOutput VplEncoder::encode(const WinEncodeInput& in) {
    WinEncodeOutput out;
    if (!encoderInitialized_ || session_ == nullptr || api_ == nullptr ||
        in.nv12Texture == nullptr) {
        out.status = WinEncodeStatus::Failed;
        out.errorDetail = "Intel oneVPL encoder not initialized or missing YUV texture";
        out.errorCode = E_UNEXPECTED;
        return out;
    }

    int repairIdx = -1;
    if (in.isRepair && !in.forceKeyframe) {
        repairIdx = findLtrEntryForFrame(in.refFrame);
        if (repairIdx < 0) {
            out.status = WinEncodeStatus::CannotPredict;
            return out;
        }
    }

    if (!in.isAgain && in.bitsPerSecond > 0ULL) {
        const uint64_t nowUs = BitrateReconfigGate::steadyNowUs();
        if (bitrateGate_.shouldReconfigure(currentBitrate_, in.bitsPerSecond, nowUs)) {
            if (applyDynamicBitrate(in.bitsPerSecond)) {
                bitrateGate_.record(nowUs);
            } else {
                currentBitrate_ = in.bitsPerSecond;
            }
        }
    }

    ID3D11Texture2D* submitTex = in.nv12Texture;
    if (alignedNv12Tex_) {
        if (!context_) {
            out.status = WinEncodeStatus::Failed;
            out.errorDetail = "Intel oneVPL missing D3D11 context for aligned YUV copy";
            out.errorCode = E_UNEXPECTED;
            return out;
        }
        if (!in.isAgain || !hasAlignedFrame_) {
            context_->CopySubresourceRegion(alignedNv12Tex_.get(), 0U, 0U, 0U, 0U, in.nv12Texture,
                                            0U, nullptr);
            hasAlignedFrame_ = true;
        }
        submitTex = alignedNv12Tex_.get();
    }

    api_->allocCtx.externalSlot.externalTex = submitTex;
    api_->allocCtx.externalSlot.subresource = 0U;

    const auto currentFrameOrder = static_cast<mfxU32>(frameIndex_);
    mfxFrameSurface1 surface{};
    surface.Info = params_.mfx.FrameInfo;
    surface.Data.MemId = &api_->allocCtx.externalSlot;
    surface.Data.FrameOrder = currentFrameOrder;
    surface.Data.TimeStamp = (frameIndex_ * 90'000ULL) / static_cast<uint64_t>(fps_);
    ++frameIndex_;

    mfxEncodeCtrl ctrl{};
    mfxExtAVCRefListCtrl refCtrl{};
    mfxExtBuffer* ctrlExts[1]{};
    mfxEncodeCtrl* ctrlPtr = nullptr;
    const bool keyframe = in.forceKeyframe || needFirstKeyframe_;
    bool markedLtrThisFrame = false;
    uint32_t markedSlotIdx = 0U;

    if (keyframe) {
        ltrEntries_ = {};
        nextLtrSlot_ = 0U;
        framesSinceLtrMark_ = 0U;
        ctrl.FrameType = static_cast<mfxU16>(static_cast<uint32_t>(MFX_FRAMETYPE_I) |
                                             static_cast<uint32_t>(MFX_FRAMETYPE_REF) |
                                             static_cast<uint32_t>(MFX_FRAMETYPE_IDR));
        ctrlPtr = &ctrl;
    }

    if (ltrEnabled_) {
        const bool shouldMark = !in.isAgain && in.frame != 0U &&
                                (keyframe || repairIdx >= 0 || framesSinceLtrMark_ >= 8U);
        if (repairIdx >= 0 || shouldMark) {
            std::memset(&refCtrl, 0, sizeof(refCtrl));
            refCtrl.Header.BufferId = (codec_ == VideoCodec::Hevc) ? MFX_EXTBUFF_HEVC_REFLIST_CTRL
                                                                   : MFX_EXTBUFF_AVC_REFLIST_CTRL;
            refCtrl.Header.BufferSz = sizeof(refCtrl);
            const auto unknownOrder = static_cast<mfxU32>(MFX_FRAMEORDER_UNKNOWN);
            for (auto& e : refCtrl.PreferredRefList) e.FrameOrder = unknownOrder;
            for (auto& e : refCtrl.RejectedRefList) e.FrameOrder = unknownOrder;
            for (auto& e : refCtrl.LongTermRefList) e.FrameOrder = unknownOrder;

            if (repairIdx >= 0) {
                refCtrl.NumRefIdxL0Active = 1U;
                refCtrl.PreferredRefList[0].FrameOrder =
                    ltrEntries_[static_cast<size_t>(repairIdx)].frameOrder;
                refCtrl.PreferredRefList[0].PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
            }
            if (shouldMark) {
                markedLtrThisFrame = true;
                markedSlotIdx = nextLtrSlot_ % static_cast<uint32_t>(MAX_VPL_LTR_ENTRIES);
                refCtrl.LongTermRefList[0].FrameOrder = currentFrameOrder;
                refCtrl.LongTermRefList[0].PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
                refCtrl.LongTermRefList[0].LongTermIdx = static_cast<mfxU16>(markedSlotIdx);
                refCtrl.ApplyLongTermIdx = 1U;
            }
            ctrlExts[0] = &refCtrl.Header;
            ctrl.ExtParam = ctrlExts;
            ctrl.NumExtParam = 1U;
            ctrlPtr = &ctrl;
        }
    }

    mfxBitstream bs{};
    bs.Data = bitstreamStorage_.data();
    bs.MaxLength = static_cast<mfxU32>(bitstreamStorage_.size());

    mfxSyncPoint syncp = nullptr;
    mfxStatus st = MFX_ERR_NONE;
    constexpr int MAX_BUSY_RETRIES = 25;
    for (int attempt = 0; attempt < MAX_BUSY_RETRIES; ++attempt) {
        st = api_->encodeFrameAsync(session_, ctrlPtr, &surface, &bs, &syncp);
        if (st != MFX_WRN_DEVICE_BUSY) break;
        if (busyTimer_) {
            LARGE_INTEGER due{};
            due.QuadPart = -5000LL; // 0.5 ms relative high-res wait
            if (SetWaitableTimer(busyTimer_.get(), &due, 0, nullptr, nullptr, FALSE) != FALSE) {
                WaitForSingleObject(busyTimer_.get(), 2U);
                continue;
            }
        }
        Sleep(1);
    }

    if (st == MFX_ERR_MORE_DATA || syncp == nullptr) {
        if (st < MFX_ERR_NONE && st != MFX_ERR_MORE_DATA) {
            out.status = WinEncodeStatus::Failed;
            out.errorCode = static_cast<int64_t>(st);
            out.errorDetail = "MFXVideoENCODE_EncodeFrameAsync failed (" + mfxStatusText(st) + ")";
        } else {
            out.status = WinEncodeStatus::Empty;
        }
        return out;
    }

    if (st < MFX_ERR_NONE) {
        out.status = WinEncodeStatus::Failed;
        out.errorCode = static_cast<int64_t>(st);
        out.errorDetail = "MFXVideoENCODE_EncodeFrameAsync failed (" + mfxStatusText(st) + ")";
        return out;
    }

    const mfxStatus syncSt = api_->syncOp(session_, syncp, 1000U);
    if (syncSt != MFX_ERR_NONE) {
        out.status = WinEncodeStatus::Failed;
        out.errorCode = static_cast<int64_t>(syncSt);
        out.errorDetail = "MFXVideoCORE_SyncOperation failed (" + mfxStatusText(syncSt) + ")";
        return out;
    }

    if (bs.DataLength == 0U || bs.Data == nullptr) {
        out.status = WinEncodeStatus::Empty;
        return out;
    }

    const std::span<const uint8_t> raw(bs.Data + bs.DataOffset, bs.DataLength);
    const ColorProfile profile =
        hdr10_ ? ColorProfile::Hdr10PqBt2020Limited : ColorProfile::SdrBt709Limited;
    const std::optional<Hdr10MasteringMetadata> meta =
        hdr10_ ? std::optional<Hdr10MasteringMetadata>(hdr10Metadata_) : std::nullopt;
    out.annexB = sanitizeWindowsAnnexB(codec_, raw, sanitizedBuf_, profile, meta);
    if (out.annexB.empty()) {
        out.status = WinEncodeStatus::Empty;
    } else {
        out.status = WinEncodeStatus::Ok;
        needFirstKeyframe_ = false;
        if (markedLtrThisFrame) {
            ltrEntries_[markedSlotIdx] = {true, in.frame, currentFrameOrder};
            nextLtrSlot_ = (markedSlotIdx + 1U) % static_cast<uint32_t>(MAX_VPL_LTR_ENTRIES);
            framesSinceLtrMark_ = 0U;
        } else if (ltrEnabled_) {
            ++framesSinceLtrMark_;
        }
    }
    return out;
}

void VplEncoder::shutdown() noexcept {
    if (api_ != nullptr && session_ != nullptr) {
        if (encoderInitialized_ && api_->encodeClose != nullptr) {
            const mfxStatus st = api_->encodeClose(session_);
            if (st != MFX_ERR_NONE) { encoderInitialized_ = false; }
        }
        encoderInitialized_ = false;
        if (api_->close != nullptr) {
            const mfxStatus st = api_->close(session_);
            if (st != MFX_ERR_NONE) { session_ = nullptr; }
        }
        session_ = nullptr;
    }
    encoderInitialized_ = false;
    session_ = nullptr;
    delete api_;
    api_ = nullptr;
    alignedNv12Tex_.reset();
    hasAlignedFrame_ = false;
    bitrateGate_.reset();
    busyTimer_.reset();
    context_.reset();
    device_.reset();
    runtimeMod_.reset();
}

} // namespace satellite::screen::win

#endif
