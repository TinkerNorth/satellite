// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/x11_capture.h"

#include "core/bits.h"
#include "platform/linux/screen/dl_loader.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>

namespace satellite::screen::linuxos {

namespace {

// ---- Minimal X11 / XShm / XDamage / XFixes / XRandR C ABI -------------------
struct XDisplay;
struct XVisual;
using XID = unsigned long;
using XWindow = XID;
using XDrawable = XID;
using XTime = unsigned long;
using XAtom = unsigned long;
using XRROutput = XID;
using XRRCrtc = XID;
using XRRMode = XID;
using XDamageId = XID;
using XShmSeg = unsigned long;

struct XWindowAttributes {
    int x;
    int y;
    int width;
    int height;
    int borderWidth;
    int depth;
    XVisual* visual;
    XWindow root;
    int cClass;
    int bitGravity;
    int winGravity;
    int backingStore;
    unsigned long backingPlanes;
    unsigned long backingPixel;
    int saveUnder;
    XID colormap;
    int mapInstalled;
    int mapState;
    long allEventMasks;
    long yourEventMask;
    long doNotPropagateMask;
    int overrideRedirect;
    void* screen;
};

struct XImage {
    int width;
    int height;
    int xoffset;
    int format;
    char* data;
    int byteOrder;
    int bitmapUnit;
    int bitmapBitOrder;
    int bitmapPad;
    int depth;
    int bytesPerLine;
    int bitsPerPixel;
    unsigned long redMask;
    unsigned long greenMask;
    unsigned long blueMask;
    void* obdata;
    struct {
        XImage* (*createImage)(XDisplay*, XVisual*, unsigned int, int, int, char*, unsigned int,
                               unsigned int, int, int);
        int (*destroyImage)(XImage*);
        unsigned long (*getPixel)(XImage*, int, int);
        int (*putPixel)(XImage*, int, int, unsigned long);
        XImage* (*subImage)(XImage*, int, int, unsigned int, unsigned int);
        int (*addPixel)(XImage*, long);
    } f;
};

struct XShmSegmentInfo {
    XShmSeg shmseg;
    int shmid;
    char* shmaddr;
    int readOnly;
};

struct XFixesCursorImage {
    short x;
    short y;
    unsigned short width;
    unsigned short height;
    unsigned short xhot;
    unsigned short yhot;
    unsigned long cursorSerial;
    unsigned long* pixels; // Xlib stores 32-bit premultiplied ARGB in unsigned long!
    XAtom atom;
    const char* name;
};

struct XRRModeInfo {
    XRRMode id;
    unsigned int width;
    unsigned int height;
    unsigned long dotClock;
    unsigned int hSyncStart;
    unsigned int hSyncEnd;
    unsigned int hTotal;
    unsigned int hSkew;
    unsigned int vSyncStart;
    unsigned int vSyncEnd;
    unsigned int vTotal;
    char* name;
    unsigned int nameLength;
    unsigned long modeFlags;
};

struct XRRScreenResources {
    XTime timestamp;
    XTime configTimestamp;
    int ncrtc;
    XRRCrtc* crtcs;
    int noutput;
    XRROutput* outputs;
    int nmode;
    XRRModeInfo* modes;
};

struct XRROutputInfo {
    XTime timestamp;
    XRRCrtc crtc;
    char* name;
    int nameLen;
    unsigned long mmWidth;
    unsigned long mmHeight;
    uint16_t connection;
    uint16_t subpixelOrder;
    int ncrtc;
    XRRCrtc* crtcs;
    int nclone;
    XRROutput* clones;
    int nmode;
    int npreferred;
    XRRMode* modes;
};

struct XRRCrtcInfo {
    XTime timestamp;
    int x;
    int y;
    unsigned int width;
    unsigned int height;
    XRRMode mode;
    int noutput;
    XRROutput* outputs;
    uint16_t rotation;
    int npossible;
    XRROutput* possible;
};

union XEvent {
    int type;
    long pad[24];
};

constexpr int X11_ZPIXMAP = 2;
constexpr unsigned long X11_ALL_PLANES = ~0UL;
constexpr int XDAMAGE_REPORT_NON_EMPTY = 3;
constexpr uint32_t XRR_SCREEN_CHANGE_NOTIFY_MASK = 1U << 0U;
constexpr uint32_t XRR_CRTC_CHANGE_NOTIFY_MASK = 1U << 1U;

struct X11ErrorEvent {
    int type;
    XDisplay* display;
    XID resourceid;
    unsigned long serial;
    unsigned char errorCode;
    unsigned char requestCode;
    unsigned char minorCode;
};

using XErrorHandlerFn = int (*)(XDisplay*, X11ErrorEvent*);

std::mutex g_x11ErrMtx;
int g_x11ErrInstallCount = 0;
std::atomic<XDisplay*> g_trappedDisplay{nullptr};
std::atomic<XErrorHandlerFn> g_prevX11Handler{nullptr};
std::atomic<int> g_lastX11Error{0};

int scopedX11ErrorHandler(XDisplay* dpy, X11ErrorEvent* ev) {
    if (dpy != nullptr && dpy == g_trappedDisplay.load(std::memory_order_acquire)) {
        if (ev != nullptr) g_lastX11Error.store(ev->errorCode, std::memory_order_relaxed);
        return 0;
    }
    const XErrorHandlerFn prev = g_prevX11Handler.load(std::memory_order_acquire);
    return prev != nullptr ? prev(dpy, ev) : 0;
}

struct X11Api {
    using InitThreadsFn = int (*)();
    using OpenDisplayFn = XDisplay* (*)(const char*);
    using CloseDisplayFn = int (*)(XDisplay*);
    using DefaultScreenFn = int (*)(XDisplay*);
    using RootWindowFn = XWindow (*)(XDisplay*, int);
    using DefaultVisualFn = XVisual* (*)(XDisplay*, int);
    using DefaultDepthFn = int (*)(XDisplay*, int);
    using ConnectionNumberFn = int (*)(XDisplay*);
    using GetWindowAttributesFn = int (*)(XDisplay*, XWindow, XWindowAttributes*);
    using GetImageFn = XImage* (*)(XDisplay*, XDrawable, int, int, unsigned int, unsigned int,
                                   unsigned long, int);
    using PendingFn = int (*)(XDisplay*);
    using NextEventFn = int (*)(XDisplay*, XEvent*);
    using SyncFn = int (*)(XDisplay*, int);
    using FreeFn = int (*)(void*);
    using SetErrorHandlerFn = XErrorHandlerFn (*)(XErrorHandlerFn);
    using QueryPointerFn = int (*)(XDisplay*, XWindow, XWindow*, XWindow*, int*, int*, int*, int*,
                                   unsigned int*);

    using ShmQueryExtFn = int (*)(XDisplay*);
    using ShmCreateImageFn = XImage* (*)(XDisplay*, XVisual*, unsigned int, int, char*,
                                         XShmSegmentInfo*, unsigned int, unsigned int);
    using ShmAttachFn = int (*)(XDisplay*, XShmSegmentInfo*);
    using ShmDetachFn = int (*)(XDisplay*, XShmSegmentInfo*);
    using ShmGetImageFn = int (*)(XDisplay*, XDrawable, XImage*, int, int, unsigned long);

    using DamageQueryExtFn = int (*)(XDisplay*, int*, int*);
    using DamageCreateFn = XDamageId (*)(XDisplay*, XDrawable, int);
    using DamageSubtractFn = void (*)(XDisplay*, XDamageId, XID, XID);
    using DamageDestroyFn = void (*)(XDisplay*, XDamageId);

    using FixesQueryExtFn = int (*)(XDisplay*, int*, int*);
    using FixesGetCursorImageFn = XFixesCursorImage* (*)(XDisplay*);
    using FixesSelectCursorInputFn = void (*)(XDisplay*, XWindow, unsigned long);

    using RrQueryExtFn = int (*)(XDisplay*, int*, int*);
    using RrGetResourcesFn = XRRScreenResources* (*)(XDisplay*, XWindow);
    using RrFreeResourcesFn = void (*)(XRRScreenResources*);
    using RrGetPrimaryFn = XRROutput (*)(XDisplay*, XWindow);
    using RrGetOutputInfoFn = XRROutputInfo* (*)(XDisplay*, XRRScreenResources*, XRROutput);
    using RrFreeOutputInfoFn = void (*)(XRROutputInfo*);
    using RrGetCrtcInfoFn = XRRCrtcInfo* (*)(XDisplay*, XRRScreenResources*, XRRCrtc);
    using RrFreeCrtcInfoFn = void (*)(XRRCrtcInfo*);
    using RrSelectInputFn = void (*)(XDisplay*, XWindow, int);

    InitThreadsFn initThreads = nullptr;
    OpenDisplayFn openDisplay = nullptr;
    CloseDisplayFn closeDisplay = nullptr;
    DefaultScreenFn defaultScreen = nullptr;
    RootWindowFn rootWindow = nullptr;
    DefaultVisualFn defaultVisual = nullptr;
    DefaultDepthFn defaultDepth = nullptr;
    ConnectionNumberFn connectionNumber = nullptr;
    GetWindowAttributesFn getWindowAttributes = nullptr;
    GetImageFn getImage = nullptr;
    PendingFn pending = nullptr;
    NextEventFn nextEvent = nullptr;
    SyncFn sync = nullptr;
    FreeFn xFree = nullptr;
    SetErrorHandlerFn setErrorHandler = nullptr;
    QueryPointerFn queryPointer = nullptr;

    ShmQueryExtFn shmQueryExt = nullptr;
    ShmCreateImageFn shmCreateImage = nullptr;
    ShmAttachFn shmAttach = nullptr;
    ShmDetachFn shmDetach = nullptr;
    ShmGetImageFn shmGetImage = nullptr;

    DamageQueryExtFn damageQueryExt = nullptr;
    DamageCreateFn damageCreate = nullptr;
    DamageSubtractFn damageSubtract = nullptr;
    DamageDestroyFn damageDestroy = nullptr;

    FixesQueryExtFn fixesQueryExt = nullptr;
    FixesGetCursorImageFn fixesGetCursorImage = nullptr;
    FixesSelectCursorInputFn fixesSelectCursorInput = nullptr;

    RrQueryExtFn rrQueryExt = nullptr;
    RrGetResourcesFn rrGetResources = nullptr;
    RrFreeResourcesFn rrFreeResources = nullptr;
    RrGetPrimaryFn rrGetPrimary = nullptr;
    RrGetOutputInfoFn rrGetOutputInfo = nullptr;
    RrFreeOutputInfoFn rrFreeOutputInfo = nullptr;
    RrGetCrtcInfoFn rrGetCrtcInfo = nullptr;
    RrFreeCrtcInfoFn rrFreeCrtcInfo = nullptr;
    RrSelectInputFn rrSelectInput = nullptr;

    DynamicLibrary libX11;
    DynamicLibrary libXext;
    DynamicLibrary libXdamage;
    DynamicLibrary libXfixes;
    DynamicLibrary libXrandr;

    bool load() {
        constexpr std::array<const char*, 2> X11_NAMES = {"libX11.so.6", "libX11.so"};
        if (!libX11.openFirst(X11_NAMES, /*noDelete=*/true)) return false;
        initThreads = libX11.loadOptional<InitThreadsFn>("XInitThreads");
        const bool baseOk =
            libX11.load("XOpenDisplay", openDisplay) &&
            libX11.load("XCloseDisplay", closeDisplay) &&
            libX11.load("XDefaultScreen", defaultScreen) &&
            libX11.load("XRootWindow", rootWindow) &&
            libX11.load("XDefaultVisual", defaultVisual) &&
            libX11.load("XDefaultDepth", defaultDepth) &&
            libX11.load("XConnectionNumber", connectionNumber) &&
            libX11.load("XGetWindowAttributes", getWindowAttributes) &&
            libX11.load("XGetImage", getImage) && libX11.load("XPending", pending) &&
            libX11.load("XNextEvent", nextEvent) && libX11.load("XSync", sync) &&
            libX11.load("XFree", xFree) && libX11.load("XSetErrorHandler", setErrorHandler);
        queryPointer = libX11.loadOptional<QueryPointerFn>("XQueryPointer");
        if (!baseOk) {
            libX11.close();
            return false;
        }

        constexpr std::array<const char*, 2> XEXT_NAMES = {"libXext.so.6", "libXext.so"};
        if (libXext.openFirst(XEXT_NAMES, /*noDelete=*/true)) {
            shmQueryExt = libXext.loadOptional<ShmQueryExtFn>("XShmQueryExtension");
            shmCreateImage = libXext.loadOptional<ShmCreateImageFn>("XShmCreateImage");
            shmAttach = libXext.loadOptional<ShmAttachFn>("XShmAttach");
            shmDetach = libXext.loadOptional<ShmDetachFn>("XShmDetach");
            shmGetImage = libXext.loadOptional<ShmGetImageFn>("XShmGetImage");
        }

        constexpr std::array<const char*, 2> XDAMAGE_NAMES = {"libXdamage.so.1", "libXdamage.so"};
        if (libXdamage.openFirst(XDAMAGE_NAMES, /*noDelete=*/true)) {
            damageQueryExt = libXdamage.loadOptional<DamageQueryExtFn>("XDamageQueryExtension");
            damageCreate = libXdamage.loadOptional<DamageCreateFn>("XDamageCreate");
            damageSubtract = libXdamage.loadOptional<DamageSubtractFn>("XDamageSubtract");
            damageDestroy = libXdamage.loadOptional<DamageDestroyFn>("XDamageDestroy");
        }

        constexpr std::array<const char*, 2> XFIXES_NAMES = {"libXfixes.so.3", "libXfixes.so"};
        if (libXfixes.openFirst(XFIXES_NAMES, /*noDelete=*/true)) {
            fixesQueryExt = libXfixes.loadOptional<FixesQueryExtFn>("XFixesQueryExtension");
            fixesGetCursorImage =
                libXfixes.loadOptional<FixesGetCursorImageFn>("XFixesGetCursorImage");
            fixesSelectCursorInput =
                libXfixes.loadOptional<FixesSelectCursorInputFn>("XFixesSelectCursorInput");
        }

        constexpr std::array<const char*, 2> XRANDR_NAMES = {"libXrandr.so.2", "libXrandr.so"};
        if (libXrandr.openFirst(XRANDR_NAMES, /*noDelete=*/true)) {
            rrQueryExt = libXrandr.loadOptional<RrQueryExtFn>("XRRQueryExtension");
            rrGetResources =
                libXrandr.loadOptional<RrGetResourcesFn>("XRRGetScreenResourcesCurrent");
            rrFreeResources = libXrandr.loadOptional<RrFreeResourcesFn>("XRRFreeScreenResources");
            rrGetPrimary = libXrandr.loadOptional<RrGetPrimaryFn>("XRRGetOutputPrimary");
            rrGetOutputInfo = libXrandr.loadOptional<RrGetOutputInfoFn>("XRRGetOutputInfo");
            rrFreeOutputInfo = libXrandr.loadOptional<RrFreeOutputInfoFn>("XRRFreeOutputInfo");
            rrGetCrtcInfo = libXrandr.loadOptional<RrGetCrtcInfoFn>("XRRGetCrtcInfo");
            rrFreeCrtcInfo = libXrandr.loadOptional<RrFreeCrtcInfoFn>("XRRFreeCrtcInfo");
            rrSelectInput = libXrandr.loadOptional<RrSelectInputFn>("XRRSelectInput");
        }
        return true;
    }

    bool hasShm() const noexcept {
        return shmQueryExt != nullptr && shmCreateImage != nullptr && shmAttach != nullptr &&
               shmDetach != nullptr && shmGetImage != nullptr;
    }
    bool hasDamage() const noexcept {
        return damageQueryExt != nullptr && damageCreate != nullptr && damageSubtract != nullptr &&
               damageDestroy != nullptr;
    }
    bool hasFixes() const noexcept {
        return fixesQueryExt != nullptr && fixesGetCursorImage != nullptr;
    }
    bool hasRandr() const noexcept {
        return rrQueryExt != nullptr && rrGetResources != nullptr && rrFreeResources != nullptr &&
               rrGetPrimary != nullptr && rrGetOutputInfo != nullptr &&
               rrFreeOutputInfo != nullptr && rrGetCrtcInfo != nullptr && rrFreeCrtcInfo != nullptr;
    }
};

// Installs scopedX11ErrorHandler once per session (refcounted under g_x11ErrMtx
// only at session start/stop), avoiding mutex locks and XSetErrorHandler on every frame.
class ScopedX11ErrorTrap {
  public:
    ScopedX11ErrorTrap(const X11Api& api, XDisplay* dpy) : api_(api) {
        const std::lock_guard<std::mutex> lock(g_x11ErrMtx);
        g_lastX11Error.store(0, std::memory_order_relaxed);
        prevDisplay_ = g_trappedDisplay.exchange(dpy, std::memory_order_acq_rel);
        if (g_x11ErrInstallCount++ == 0) {
            const XErrorHandlerFn prev = api_.setErrorHandler(scopedX11ErrorHandler);
            g_prevX11Handler.store(prev, std::memory_order_release);
        }
    }
    ~ScopedX11ErrorTrap() {
        const std::lock_guard<std::mutex> lock(g_x11ErrMtx);
        g_trappedDisplay.store(prevDisplay_, std::memory_order_release);
        if (--g_x11ErrInstallCount == 0) {
            const XErrorHandlerFn prev =
                g_prevX11Handler.exchange(nullptr, std::memory_order_acq_rel);
            api_.setErrorHandler(prev);
        }
    }
    ScopedX11ErrorTrap(const ScopedX11ErrorTrap&) = delete;
    ScopedX11ErrorTrap& operator=(const ScopedX11ErrorTrap&) = delete;

    static void resetError() noexcept { g_lastX11Error.store(0, std::memory_order_relaxed); }
    static int lastError() noexcept { return g_lastX11Error.load(std::memory_order_relaxed); }

  private:
    const X11Api& api_;
    XDisplay* prevDisplay_ = nullptr;
};

struct MonitorRect {
    int x = 0;
    int y = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refreshHz = 60;
    bool valid = false;
};

uint32_t modeRefreshHz(const XRRScreenResources* res, XRRMode modeId) noexcept {
    if (res == nullptr || modeId == 0) return 60;
    for (int i = 0; i < res->nmode; i++) {
        const XRRModeInfo& m = res->modes[i];
        if (m.id != modeId) continue;
        if (m.hTotal > 0 && m.vTotal > 0 && m.dotClock > 0) {
            const double hz =
                static_cast<double>(m.dotClock) / (static_cast<double>(m.hTotal) * m.vTotal);
            const auto rounded = static_cast<uint32_t>(std::lround(hz));
            return std::clamp(rounded, 24U, 360U);
        }
    }
    return 60;
}

MonitorRect queryPrimaryMonitor(const X11Api& api, XDisplay* dpy, XWindow root) {
    MonitorRect out;
    if (api.hasRandr()) {
        int evBase = 0;
        int errBase = 0;
        if (api.rrQueryExt(dpy, &evBase, &errBase) != 0) {
            XRRScreenResources* const res = api.rrGetResources(dpy, root);
            if (res != nullptr) {
                const XRROutput primary = api.rrGetPrimary(dpy, root);
                auto inspectOutput = [&](XRROutput output) -> bool {
                    XRROutputInfo* const info = api.rrGetOutputInfo(dpy, res, output);
                    if (info == nullptr) return false;
                    const XRRCrtc crtc = info->crtc;
                    api.rrFreeOutputInfo(info);
                    if (crtc == 0) return false;
                    XRRCrtcInfo* const ci = api.rrGetCrtcInfo(dpy, res, crtc);
                    if (ci == nullptr) return false;
                    const bool ok = ci->width > 0 && ci->height > 0;
                    if (ok) {
                        out.x = ci->x;
                        out.y = ci->y;
                        out.width = ci->width;
                        out.height = ci->height;
                        out.refreshHz = modeRefreshHz(res, ci->mode);
                        out.valid = true;
                    }
                    api.rrFreeCrtcInfo(ci);
                    return ok;
                };
                if (primary == 0 || !inspectOutput(primary)) {
                    for (int i = 0; i < res->noutput && !out.valid; i++) {
                        inspectOutput(res->outputs[i]);
                    }
                }
                api.rrFreeResources(res);
                if (out.valid) return out;
            }
        }
    }
    XWindowAttributes attrs{};
    if (api.getWindowAttributes(dpy, root, &attrs) != 0 && attrs.width > 0 && attrs.height > 0) {
        out.x = 0;
        out.y = 0;
        out.width = static_cast<uint32_t>(attrs.width);
        out.height = static_cast<uint32_t>(attrs.height);
        out.refreshHz = 60;
        out.valid = true;
    }
    return out;
}

struct CachedX11Cursor {
    uint16_t width = 0U;
    uint16_t height = 0U;
    uint16_t xhot = 0U;
    uint16_t yhot = 0U;
    unsigned long serial = 0UL;
    bool valid = false;
    std::vector<uint32_t> pixels;
};

void compositeCachedCursor(uint8_t* frameBgrx, uint32_t stride, const MonitorRect& mon,
                           const CachedX11Cursor& cursor, int curX, int curY) noexcept {
    if (frameBgrx == nullptr || !cursor.valid || cursor.pixels.empty()) return;
    const int baseX = curX - static_cast<int>(cursor.xhot) - mon.x;
    const int baseY = curY - static_cast<int>(cursor.yhot) - mon.y;
    for (int cy = 0; cy < static_cast<int>(cursor.height); cy++) {
        const int dy = baseY + cy;
        if (dy < 0 || dy >= static_cast<int>(mon.height)) continue;
        uint8_t* const dstRow = frameBgrx + size_t{static_cast<uint32_t>(dy)} * stride;
        for (int cx = 0; cx < static_cast<int>(cursor.width); cx++) {
            const int dx = baseX + cx;
            if (dx < 0 || dx >= static_cast<int>(mon.width)) continue;
            const uint32_t px = cursor.pixels[size_t{static_cast<uint32_t>(cy)} * cursor.width +
                                              static_cast<uint32_t>(cx)];
            const uint32_t a = (px >> 24U) & 0xFFU;
            if (a == 0U) continue;
            const uint32_t r = (px >> 16U) & 0xFFU;
            const uint32_t g = (px >> 8U) & 0xFFU;
            const uint32_t b = px & 0xFFU;
            uint8_t* const dst = dstRow + size_t{static_cast<uint32_t>(dx)} * 4U;
            if (a == 255U) {
                dst[0] = static_cast<uint8_t>(b);
                dst[1] = static_cast<uint8_t>(g);
                dst[2] = static_cast<uint8_t>(r);
            } else {
                const uint32_t invA = 255U - a;
                dst[0] = static_cast<uint8_t>(std::min(255U, b + (dst[0] * invA) / 255U));
                dst[1] = static_cast<uint8_t>(std::min(255U, g + (dst[1] * invA) / 255U));
                dst[2] = static_cast<uint8_t>(std::min(255U, r + (dst[2] * invA) / 255U));
            }
        }
    }
}

void setNonBlockCloexec(int fd) noexcept {
    const int fdFlags = ::fcntl(fd, F_GETFD, 0);
    if (fdFlags >= 0) {
        ::fcntl(fd, F_SETFD,
                satellite::bits::asInt32(satellite::bits::asUint32(fdFlags) |
                                         satellite::bits::asUint32(FD_CLOEXEC)));
    }
    const int stFlags = ::fcntl(fd, F_GETFL, 0);
    if (stFlags >= 0) {
        ::fcntl(fd, F_SETFL,
                satellite::bits::asInt32(satellite::bits::asUint32(stFlags) |
                                         satellite::bits::asUint32(O_NONBLOCK)));
    }
}

} // namespace

struct X11Capture::Impl {
    X11Api api;
    XDisplay* display = nullptr;
    int screen = 0;
    XWindow root = 0;
    MonitorRect monitor;

    bool useShm = false;
    bool shmExtensionAvailable = false;
    XImage* shmImage = nullptr;
    XShmSegmentInfo shmInfo{};

    bool useDamage = false;
    int damageEventBase = 0;
    XDamageId damage = 0;

    bool useFixes = false;
    int fixesEventBase = 0;
    bool useRandrEvents = false;
    int randrEventBase = 0;

    int wakePipe[2] = {-1, -1};
    CaptureCallbacks callbacks;
    std::atomic<bool> stopping{false};
    std::thread thread;

    void wake() const noexcept {
        if (wakePipe[1] < 0) return;
        const char b = 1;
        ssize_t n = 0;
        do { n = ::write(wakePipe[1], &b, 1); } while (n < 0 && errno == EINTR);
    }

    void detachShm() noexcept {
        if (display != nullptr && shmImage != nullptr) {
            if (useShm) {
                const ScopedX11ErrorTrap trap(api, display);
                api.shmDetach(display, &shmInfo);
                api.sync(display, 0);
            }
            if (shmImage->f.destroyImage != nullptr) shmImage->f.destroyImage(shmImage);
            shmImage = nullptr;
            if (shmInfo.shmaddr != nullptr && shmInfo.shmaddr != reinterpret_cast<char*>(-1)) {
                ::shmdt(shmInfo.shmaddr);
            }
            shmInfo = {};
        }
        useShm = false;
    }

    void allocateShmForMonitor() noexcept {
        detachShm();
        if (!shmExtensionAvailable || display == nullptr || !monitor.valid) return;
        XVisual* const visual = api.defaultVisual(display, screen);
        const int depth = api.defaultDepth(display, screen);
        XImage* const img =
            api.shmCreateImage(display, visual, static_cast<unsigned int>(depth), X11_ZPIXMAP,
                               nullptr, &shmInfo, monitor.width, monitor.height);
        if (img == nullptr || img->bitsPerPixel != 32) {
            if (img != nullptr && img->f.destroyImage != nullptr) img->f.destroyImage(img);
            return;
        }
        const size_t bytes =
            size_t{static_cast<uint32_t>(img->bytesPerLine)} * static_cast<uint32_t>(img->height);
        const int shmFlags = satellite::bits::asInt32(satellite::bits::asUint32(IPC_CREAT) | 0600U);
        shmInfo.shmid = ::shmget(IPC_PRIVATE, bytes, shmFlags);
        if (shmInfo.shmid < 0) {
            if (img->f.destroyImage != nullptr) img->f.destroyImage(img);
            return;
        }
        void* const addr = ::shmat(shmInfo.shmid, nullptr, 0);
        if (addr == reinterpret_cast<void*>(-1)) {
            ::shmctl(shmInfo.shmid, IPC_RMID, nullptr);
            if (img->f.destroyImage != nullptr) img->f.destroyImage(img);
            return;
        }
        shmInfo.shmaddr = static_cast<char*>(addr);
        img->data = shmInfo.shmaddr;
        shmInfo.readOnly = 0;

        int attached = 0;
        int err = 0;
        {
            const ScopedX11ErrorTrap trap(api, display);
            attached = api.shmAttach(display, &shmInfo);
            api.sync(display, 0);
            err = ScopedX11ErrorTrap::lastError();
        }
        ::shmctl(shmInfo.shmid, IPC_RMID, nullptr);
        if (attached != 0 && err == 0) {
            shmImage = img;
            useShm = true;
        } else {
            ::shmdt(addr);
            shmInfo = {};
            if (img->f.destroyImage != nullptr) img->f.destroyImage(img);
        }
    }

    void handleModeChange() {
        const MonitorRect nextMon = queryPrimaryMonitor(api, display, root);
        if (nextMon.valid) {
            const bool resized = nextMon.width != monitor.width || nextMon.height != monitor.height;
            monitor = nextMon;
            if (resized || (shmExtensionAvailable && !useShm)) { allocateShmForMonitor(); }
        }
        if (callbacks.onModeChanged) callbacks.onModeChanged();
    }

    void teardownResources() noexcept {
        if (display != nullptr) {
            if (useDamage && damage != 0) {
                api.damageDestroy(display, damage);
                damage = 0;
            }
            detachShm();
            api.closeDisplay(display);
            display = nullptr;
        }
        for (int& fd : wakePipe) {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
    }

    void runLoop() {
        uint64_t seq = 0;
        const int xfd = api.connectionNumber(display);
        bool dirty = true; // capture initial frame immediately
        int lastCursorX = -32768;
        int lastCursorY = -32768;
        CachedX11Cursor cachedCursor;
        cachedCursor.pixels.reserve(size_t{64} * size_t{64});
        bool cursorShapeDirty = useFixes;

        const auto refreshCursorShape = [&]() {
            if (!useFixes) return;
            XFixesCursorImage* const cur = api.fixesGetCursorImage(display);
            if (cur == nullptr) return;
            lastCursorX = cur->x;
            lastCursorY = cur->y;
            if (cur->pixels != nullptr && cur->width > 0U && cur->height > 0U &&
                (!cachedCursor.valid || cachedCursor.serial != cur->cursorSerial)) {
                cachedCursor.width = cur->width;
                cachedCursor.height = cur->height;
                cachedCursor.xhot = cur->xhot;
                cachedCursor.yhot = cur->yhot;
                cachedCursor.serial = cur->cursorSerial;
                const size_t count = size_t{cur->width} * size_t{cur->height};
                cachedCursor.pixels.resize(count);
                for (size_t i = 0U; i < count; ++i) {
                    cachedCursor.pixels[i] = static_cast<uint32_t>(cur->pixels[i]);
                }
                cachedCursor.valid = true;
            }
            cursorShapeDirty = false;
            api.xFree(cur);
        };

        const auto queryCursorCoords = [&](int& outX, int& outY) -> bool {
            if (api.queryPointer == nullptr) return false;
            XWindow rootRet = 0;
            XWindow childRet = 0;
            int winX = 0;
            int winY = 0;
            unsigned int mask = 0U;
            return api.queryPointer(display, root, &rootRet, &childRet, &outX, &outY, &winX, &winY,
                                    &mask) != 0;
        };

        // Install the X11 error handler once for the entire capture session.
        const ScopedX11ErrorTrap sessionErrorTrap(api, display);

        while (!stopping.load(std::memory_order_acquire)) {
            const int minIntervalMs =
                std::max(4, static_cast<int>(1000U / std::max(monitor.refreshHz, 30U)));

            if (dirty) {
                dirty = false;
                XImage* fallbackImg = nullptr;
                uint8_t* framePixels = nullptr;
                uint32_t frameStride = 0;
                size_t frameBytes = 0;

                if (useShm && shmImage != nullptr) {
                    ScopedX11ErrorTrap::resetError();
                    const int ok = api.shmGetImage(display, root, shmImage, monitor.x, monitor.y,
                                                   X11_ALL_PLANES);
                    const int err = ScopedX11ErrorTrap::lastError();
                    if (ok != 0 && err == 0) {
                        framePixels = reinterpret_cast<uint8_t*>(shmImage->data);
                        frameStride = static_cast<uint32_t>(shmImage->bytesPerLine);
                        frameBytes = size_t{frameStride} * monitor.height;
                    } else if (err != 0) {
                        // Monitor shrunk/moved before RandR event arrived: re-sync SHM geometry.
                        handleModeChange();
                        dirty = true;
                        continue;
                    }
                } else {
                    ScopedX11ErrorTrap::resetError();
                    fallbackImg = api.getImage(display, root, monitor.x, monitor.y, monitor.width,
                                               monitor.height, X11_ALL_PLANES, X11_ZPIXMAP);
                    if (fallbackImg != nullptr && fallbackImg->bitsPerPixel == 32 &&
                        ScopedX11ErrorTrap::lastError() == 0) {
                        framePixels = reinterpret_cast<uint8_t*>(fallbackImg->data);
                        frameStride = static_cast<uint32_t>(fallbackImg->bytesPerLine);
                        frameBytes = size_t{frameStride} * monitor.height;
                    }
                }

                if (framePixels != nullptr) {
                    if (useFixes) {
                        if (cursorShapeDirty || !cachedCursor.valid) {
                            refreshCursorShape();
                        } else {
                            int qx = lastCursorX;
                            int qy = lastCursorY;
                            if (queryCursorCoords(qx, qy)) {
                                lastCursorX = qx;
                                lastCursorY = qy;
                            }
                        }
                        compositeCachedCursor(framePixels, frameStride, monitor, cachedCursor,
                                              lastCursorX, lastCursorY);
                    }
                    CapturedFrame frame;
                    frame.width = monitor.width;
                    frame.height = monitor.height;
                    frame.drmFormat = FOURCC_XRGB8888;
                    frame.drmModifier = DRM_MODIFIER_LINEAR;
                    frame.isDmaBuf = false;
                    frame.data = framePixels;
                    frame.dataSize = frameBytes;
                    frame.stride = frameStride;
                    frame.capturedAt = std::chrono::steady_clock::now();
                    frame.sequence = ++seq;
                    if (callbacks.onFrame) callbacks.onFrame(frame);
                }

                if (fallbackImg != nullptr && fallbackImg->f.destroyImage != nullptr) {
                    fallbackImg->f.destroyImage(fallbackImg);
                }
            }

            // Event-driven wait: with XDamage, wake on damage/RandR/cursor events;
            // when XFixes cursor compositing is active, also check cursor motion
            // periodically while streaming so hardware cursor movement over a
            // static desktop updates smoothly.
            struct pollfd pfds[2]{};
            pfds[0] = {xfd, POLLIN, 0};
            pfds[1] = {wakePipe[0], POLLIN, 0};
            const int timeoutMs = (useDamage && !useFixes) ? -1 : minIntervalMs;
            const int prc = ::poll(pfds, 2, timeoutMs);
            if (prc < 0) {
                if (errno == EINTR) continue;
                if (callbacks.onFailed) callbacks.onFailed(-errno);
                return;
            }
            const uint32_t wakeRevents =
                satellite::bits::u32(static_cast<uint16_t>(pfds[1].revents));
            if (satellite::bits::anySet(wakeRevents, satellite::bits::asUint32(POLLIN))) break;

            if (!useDamage) {
                dirty = true;
                continue;
            }
            bool modeChanged = false;
            while (api.pending(display) > 0) {
                XEvent ev{};
                api.nextEvent(display, &ev);
                if (ev.type == damageEventBase) {
                    api.damageSubtract(display, damage, 0, 0);
                    dirty = true;
                } else if (useFixes && ev.type == fixesEventBase) {
                    cursorShapeDirty = true;
                    dirty = true;
                } else if (useRandrEvents &&
                           (ev.type == randrEventBase || ev.type == randrEventBase + 1)) {
                    modeChanged = true;
                }
            }
            if (modeChanged) {
                handleModeChange();
                dirty = true;
            } else if (!dirty && prc == 0 && useFixes) {
                if (cursorShapeDirty || !cachedCursor.valid) {
                    dirty = true;
                } else {
                    int qx = lastCursorX;
                    int qy = lastCursorY;
                    if (queryCursorCoords(qx, qy) && (qx != lastCursorX || qy != lastCursorY)) {
                        lastCursorX = qx;
                        lastCursorY = qy;
                        dirty = true;
                    }
                }
            }
        }
    }
};

void ensureX11ThreadsInitialized() noexcept {
    static std::once_flag initOnce;
    std::call_once(initOnce, [] {
        DynamicLibrary lib;
        constexpr std::array<const char*, 2> X11_NAMES = {"libX11.so.6", "libX11.so"};
        if (!lib.openFirst(X11_NAMES, /*noDelete=*/true)) return;
        using InitThreadsFn = int (*)();
        if (const auto fn = lib.loadOptional<InitThreadsFn>("XInitThreads")) { fn(); }
    });
}

CaptureProbeInfo X11Capture::probe() const {
    CaptureProbeInfo info;
    ensureX11ThreadsInitialized();
    X11Api api;
    if (!api.load()) return info;
    XDisplay* const dpy = api.openDisplay(nullptr);
    if (dpy == nullptr) return info;
    MonitorRect mon;
    {
        const ScopedX11ErrorTrap trap(api, dpy);
        const int screen = api.defaultScreen(dpy);
        const XWindow root = api.rootWindow(dpy, screen);
        mon = queryPrimaryMonitor(api, dpy, root);
    }
    api.closeDisplay(dpy);

    info.available = true;
    info.hasDisplay = mon.valid;
    info.width = mon.width;
    info.height = mon.height;
    info.refreshHz = mon.refreshHz;
    info.drmRenderNode = detectConnectedDrmRenderNode();
    return info;
}

X11Capture::X11Capture() = default;
X11Capture::~X11Capture() { X11Capture::stop(); }

PictureStartResult X11Capture::start(const CaptureCallbacks& callbacks) {
    stop();
    ensureX11ThreadsInitialized();
    PictureStartResult res;
    res.stage = PictureStage::Capture;

    auto state = std::make_unique<Impl>();
    if (!state->api.load()) {
        res.reason = PictureReason::GraphicsFailed;
        res.detail = "libX11.so.6 could not be loaded.";
        return res;
    }
    state->display = state->api.openDisplay(nullptr);
    if (state->display == nullptr) {
        res.reason = PictureReason::NoDisplay;
        res.detail = "Could not open X11 display.";
        return res;
    }
    state->screen = state->api.defaultScreen(state->display);
    state->root = state->api.rootWindow(state->display, state->screen);
    state->monitor = queryPrimaryMonitor(state->api, state->display, state->root);
    if (!state->monitor.valid) {
        state->teardownResources();
        res.reason = PictureReason::NoDisplay;
        res.detail = "No active X11 monitor found.";
        return res;
    }

    if (::pipe(state->wakePipe) != 0) {
        state->teardownResources();
        res.detail = "Failed to open X11 capture wake pipe.";
        return res;
    }
    setNonBlockCloexec(state->wakePipe[0]);
    setNonBlockCloexec(state->wakePipe[1]);

    // Try MIT-SHM for zero-socket-copy root capture; mark IPC_RMID right after
    // attach so shared memory never leaks on process termination.
    state->shmExtensionAvailable =
        state->api.hasShm() && state->api.shmQueryExt(state->display) != 0;
    state->allocateShmForMonitor();

    if (state->api.hasDamage()) {
        int errBase = 0;
        if (state->api.damageQueryExt(state->display, &state->damageEventBase, &errBase) != 0) {
            state->damage =
                state->api.damageCreate(state->display, state->root, XDAMAGE_REPORT_NON_EMPTY);
            state->useDamage = state->damage != 0;
        }
    }

    if (state->api.hasFixes()) {
        int errBase = 0;
        state->useFixes =
            state->api.fixesQueryExt(state->display, &state->fixesEventBase, &errBase) != 0;
        if (state->useFixes && state->api.fixesSelectCursorInput != nullptr) {
            constexpr unsigned long XFIXES_DISPLAY_CURSOR_NOTIFY_MASK = 1UL;
            state->api.fixesSelectCursorInput(state->display, state->root,
                                              XFIXES_DISPLAY_CURSOR_NOTIFY_MASK);
        }
    }

    if (state->api.hasRandr() && state->api.rrSelectInput != nullptr) {
        int errBase = 0;
        if (state->api.rrQueryExt(state->display, &state->randrEventBase, &errBase) != 0) {
            const int rrMask = satellite::bits::asInt32(XRR_SCREEN_CHANGE_NOTIFY_MASK |
                                                        XRR_CRTC_CHANGE_NOTIFY_MASK);
            state->api.rrSelectInput(state->display, state->root, rrMask);
            state->useRandrEvents = true;
        }
    }

    state->callbacks = callbacks;
    impl_ = std::move(state);
    impl_->thread = std::thread([this] { impl_->runLoop(); });

    res.started = true;
    res.reason = PictureReason::None;
    return res;
}

void X11Capture::stopProduction() {
    if (!impl_) return;
    impl_->stopping.store(true, std::memory_order_release);
    impl_->wake();
    if (impl_->thread.joinable()) impl_->thread.join();
}

void X11Capture::stop() {
    if (!impl_) return;
    stopProduction();
    impl_->teardownResources();
    impl_.reset();
}

} // namespace satellite::screen::linuxos
