// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app_lifecycle.h"
#include "config.h"
#include "core/checked_io.h"
#include "platform/windows/win_utf8.h"

#include "adapters/crash_adapter.h"
#include "autostart_rule.h"
#include "core/log_writer.h"
#include "core/tracked_mutex.h"
#include "hidmaestro_helper_client.h"
#include "single_instance.h"

#include <DbgHelp.h>
#include <knownfolders.h>
#include <processthreadsapi.h>
#include <shlobj.h>
#include <strsafe.h>
#include <werapi.h>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <typeinfo>
#include <vector>

namespace {

// GetProcAddress hands back FARPROC, and casting that straight to the real
// signature is what -Wcast-function-type exists to flag. GCC documents
// `void (*)()` as the one function type that matches everything, so the
// conversion goes through it: no pragma, and the warning stays armed for the
// rest of the file.
template <typename Fn> Fn procAddress(HMODULE module, const char* name) {
    using Anything = void (*)();
    return reinterpret_cast<Fn>(reinterpret_cast<Anything>(GetProcAddress(module, name)));
}

} // namespace

namespace lifecycle {

namespace {

constexpr const wchar_t* kAppFolder = L"TinkerNorth\\Satellite";
constexpr const char* kSingletonMutex = "Local\\TinkerNorth.Satellite.Singleton.v1";
// Held by the one launch waiting for a Satellite on its way out.
constexpr const char* kRelaunchMutex = "Local\\TinkerNorth.Satellite.Relaunch.v1";

// Retention cap: a leaky build can drop a 5-20MB .dmp per minute.
constexpr size_t kMaxDumpFiles = 10;

// Whoever held the top-level filter before us. Sentry installs its own during
// sentry_init(), so swallowing the exception here would mean a crash is only
// ever recorded in one of the two places. We chain instead.
LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter = nullptr;

HANDLE g_singletonMutex = nullptr;

wchar_t g_dumpDirW[MAX_PATH] = {};
wchar_t g_dumpPathW[MAX_PATH] = {};

using AbortHandler = void (*)(int);
AbortHandler g_prevAbortHandler = nullptr;

constexpr DWORD kStatusFatalAppExit = 0x40000015;

// Resolve %LOCALAPPDATA%\TinkerNorth\Satellite\<sub>, creating dirs on the way.
std::wstring ensureSubdirW(const wchar_t* sub) {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) || raw == nullptr) {
        return {};
    }
    std::wstring out(raw);
    CoTaskMemFree(raw);

    out += L'\\';
    out += kAppFolder;
    out += L'\\';
    out += sub;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(out), ec);
    return out;
}

std::string ensureSubdir(const wchar_t* sub) {
    return satellite::win::wideToUtf8(ensureSubdirW(sub));
}

// Keep the N newest files matching `ext`, delete the rest. Best-effort.
void retainNewestN(const std::wstring& dir, const wchar_t* ext, size_t keep) {
    struct Entry {
        std::filesystem::path path;
        std::filesystem::file_time_type mtime;
    };
    std::vector<Entry> entries;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(std::filesystem::path(dir), ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code entryEc;
        if (!it->is_regular_file(entryEc) || entryEc) continue;
        if (_wcsicmp(it->path().extension().c_str(), ext) != 0) continue;
        const auto t = it->last_write_time(entryEc);
        if (!entryEc) entries.push_back({it->path(), t});
    }

    if (entries.size() <= keep) return;
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.mtime > b.mtime; });
    for (size_t i = keep; i < entries.size(); ++i) {
        std::error_code rmEc;
        std::filesystem::remove(entries[i].path, rmEc);
    }
}

// Passes the exception on to whoever held the filter before us, or to the OS
// when nobody did. Every exit from dumpFilter goes through here so a later
// early return cannot silently drop the chain.
LONG chainOrDefault(EXCEPTION_POINTERS* ep) {
    if (g_prevFilter != nullptr) return g_prevFilter(ep);
    return EXCEPTION_CONTINUE_SEARCH;
}

struct DumpJob {
    EXCEPTION_POINTERS* ep;
    DWORD threadId;
};

DWORD WINAPI writeDumpThread(LPVOID param) {
    const auto* job = static_cast<const DumpJob*>(param);
    HANDLE f = CreateFileW(g_dumpPathW, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return 1;
    MINIDUMP_EXCEPTION_INFORMATION mei{job->threadId, job->ep, FALSE};
    // Small dumps that still capture locals + per-thread state.
    auto type =
        static_cast<MINIDUMP_TYPE>(static_cast<unsigned>(MiniDumpNormal) |
                                   static_cast<unsigned>(MiniDumpWithIndirectlyReferencedMemory) |
                                   static_cast<unsigned>(MiniDumpWithThreadInfo) |
                                   static_cast<unsigned>(MiniDumpWithUnloadedModules));
    MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f, type,
                      job->ep != nullptr ? &mei : nullptr, nullptr, nullptr);
    CloseHandle(f);
    return 0;
}

void writeLocalDump(EXCEPTION_POINTERS* ep) {
    if (g_dumpDirW[0] == L'\0') return;

    SYSTEMTIME st;
    GetLocalTime(&st);
    if (FAILED(StringCchPrintfW(g_dumpPathW, ARRAYSIZE(g_dumpPathW),
                                L"%s\\satellite-%04u%02u%02u-%02u%02u%02u.dmp", g_dumpDirW,
                                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond))) {
        return;
    }

    DumpJob job{ep, GetCurrentThreadId()};
    HANDLE t = CreateThread(nullptr, 0, writeDumpThread, &job, 0, nullptr);
    if (t == nullptr) {
        writeDumpThread(&job);
        return;
    }
    WaitForSingleObject(t, 60000);
    CloseHandle(t);
}

LONG WINAPI dumpFilter(EXCEPTION_POINTERS* ep) {
    flushFileLog(kLogFlushTimeoutMs);
    writeLocalDump(ep);

    // Hand off so WER, and Sentry's filter when crash reporting is armed,
    // still run.
    return chainOrDefault(ep);
}

void logCrashLine(const char* message) {
    satellite::LogRecord record =
        satellite::makeLogRecord(satellite::logClockNowNs(), LogLevel::ERR, "crash", message);
    char line[satellite::LOG_LINE_CAPACITY];
    satellite::LogLineFormatter formatter;
    const size_t length = formatter.format(record, line, sizeof(line));
    if (writeLogLineDirect(line, length)) record.flags = satellite::LOG_RECORD_RING_ONLY;
    logWriter().submit(record);
}

void onAbortSignal(int signum) {
    char message[64];
    const int written = std::snprintf(message, sizeof(message), "abort() on thread %lu",
                                      static_cast<unsigned long>(GetCurrentThreadId()));
    // The thread id always fits; a line that could not be formatted still says what happened.
    const char* line = satellite::io::formatted(written, message) ? message : "abort()";
    logCrashLine(line);
    satellite::crash::breadcrumb("crash", line);
    flushFileLog(kLogFlushTimeoutMs);

    CONTEXT ctx{};
    RtlCaptureContext(&ctx);
    EXCEPTION_RECORD rec{};
    rec.ExceptionCode = kStatusFatalAppExit;
    rec.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
#if defined(_M_ARM64) || defined(__aarch64__)
    rec.ExceptionAddress = reinterpret_cast<PVOID>(ctx.Pc);
#else
    rec.ExceptionAddress = reinterpret_cast<PVOID>(ctx.Rip);
#endif
    EXCEPTION_POINTERS ep{&rec, &ctx};
    writeLocalDump(&ep);

    if (g_prevAbortHandler != nullptr && g_prevAbortHandler != SIG_IGN) {
        g_prevAbortHandler(signum);
    }
}

void onTerminate() {
    char reason[satellite::LOG_MESSAGE_CAPACITY] = "no active exception";
    bool reasonWhole = true;
    if (std::exception_ptr active = std::current_exception()) {
        try {
            std::rethrow_exception(active);
        } catch (const std::exception& e) {
            const int written =
                std::snprintf(reason, sizeof(reason), "%s: %s", typeid(e).name(), e.what());
            reasonWhole = satellite::io::formatted(written, reason);
        } catch (...) {
            const int written =
                std::snprintf(reason, sizeof(reason), "%s", "non-standard exception");
            reasonWhole = satellite::io::formatted(written, reason);
        }
    }
    // A reason cut at the buffer's end is kept, and the line says it was cut.
    char message[satellite::LOG_MESSAGE_CAPACITY + 64];
    const int written = std::snprintf(
        message, sizeof(message), "std::terminate on thread %lu: %s%s",
        static_cast<unsigned long>(GetCurrentThreadId()), reason, reasonWhole ? "" : " (cut)");
    const char* line = satellite::io::formatted(written, message) ? message : "std::terminate";
    logCrashLine(line);
    satellite::crash::breadcrumb("crash", line);
    std::abort();
}

} // namespace

std::string dumpDir() { return ensureSubdir(L"dumps"); }
std::string logDir() { return ensureSubdir(L"logs"); }
std::string sentryDir() { return ensureSubdir(L"sentry"); }

// A Satellite on its way out waits for its helper's shutdown, then for the
// helper to exit, besides the rest of its exit; a relaunch outwaits all of it
// at any timeout scale, since the shutdown's wait has its cap.
static_assert(satellite::hidmaestro::HELPER_SHUTDOWN_WAIT_CAP_MS +
                      satellite::hidmaestro::HELPER_EXIT_WAIT_MS + EXIT_BESIDES_HELPER_MS <
                  PREVIOUS_INSTANCE_EXIT_WAIT_MS,
              "a relaunch must outwait the exit of a Satellite whose helper is still removing");

bool acquireSingleInstance(const char* appTitle) {
    // Local\ namespace = per-session, so RDP sessions/fast user switching get
    // independent instances.
    const SingleInstanceNames names{kSingletonMutex, "ControllerForwardTray", appTitle,
                                    kRelaunchMutex};
    const SingleInstanceWaits waits{SECOND_INSTANCE_ANSWER_MS, PREVIOUS_INSTANCE_SLICE_MS,
                                    PREVIOUS_INSTANCE_EXIT_WAIT_MS};
    return acquireSingleInstance(names, waits, g_singletonMutex);
}

void installCrashHandler() {
    static bool installed = false;
    if (installed) return;
    installed = true;

    // WER stays armed: it is the only recorder left for a fast-fail (stack
    // cookie, CFG, CET, abort with no handler), which never reaches a filter.
    // Only its "Satellite has stopped working" dialog is suppressed.
    SetErrorMode(SEM_FAILCRITICALERRORS);
    if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll")) {
        using WSF = HRESULT(WINAPI*)(DWORD);
        if (WSF werSetFlags = procAddress<WSF>(k32, "WerSetFlags")) {
            werSetFlags(WER_FAULT_REPORTING_NO_UI);
        }
    }

    std::wstring dumps = ensureSubdirW(L"dumps");
    StringCchCopyW(g_dumpDirW, ARRAYSIZE(g_dumpDirW), dumps.c_str());

    // Keep whatever was installed before us. crash::init() runs first in
    // WinMain, so when reporting is armed this is Sentry's filter and both it
    // and the local dumps\ artifact see the crash.
    g_prevFilter = SetUnhandledExceptionFilter(dumpFilter);

    // One-shot trim now, since rotation otherwise waits for the next crash.
    retainNewestN(dumps, L".dmp", kMaxDumpFiles);
}

void rearmCrashFilterChain() {
    LPTOP_LEVEL_EXCEPTION_FILTER prev = SetUnhandledExceptionFilter(dumpFilter);
    // Guard against chaining to ourselves, which would recurse until the stack
    // is gone. prev == dumpFilter means nothing installed after us and there is
    // nothing new to chain to.
    if (prev != dumpFilter) { g_prevFilter = prev; }

    AbortHandler prevAbort = signal(SIGABRT, onAbortSignal);
    if (prevAbort != SIG_ERR && prevAbort != onAbortSignal) { g_prevAbortHandler = prevAbort; }
}

void installTerminateHandler() { std::set_terminate(onTerminate); }

bool parseCrashTestSwitch(const std::string& cmdLine, CrashTestKind& kind) {
    const std::size_t at = cmdLine.find("/crash-test");
    if (at == std::string::npos) return false;
    if (cmdLine.compare(at, 20, "/crash-test=fastfail") == 0) {
        kind = CrashTestKind::FastFail;
    } else if (cmdLine.compare(at, 17, "/crash-test=abort") == 0) {
        kind = CrashTestKind::Abort;
    } else {
        kind = CrashTestKind::Exception;
    }
    return true;
}

void crashForTest(CrashTestKind kind) {
    if (kind == CrashTestKind::FastFail) {
        RaiseFailFastException(nullptr, nullptr, FAIL_FAST_GENERATE_EXCEPTION_ADDRESS);
    }
    if (kind == CrashTestKind::Abort) std::abort();
    RaiseException(EXCEPTION_ACCESS_VIOLATION, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    TerminateProcess(GetCurrentProcess(), 3);
}

void registerForRestart() {
    // /restart lets a recovery relaunch (Update reboot, Restart Manager, etc.)
    // be distinguished from a user double-click. GetProcAddress: Vista+.
    using RAR = HRESULT(WINAPI*)(PCWSTR, DWORD);
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (k32 == nullptr) return;
    RAR rar = procAddress<RAR>(k32, "RegisterApplicationRestart");
    if (rar == nullptr) return;
    rar(L"/restart", RESTART_NO_CRASH | RESTART_NO_HANG);
}

void hardenDllSearchPath() {
    // SetDefaultDllDirectories(SYSTEM32 | APPLICATION_DIR). Win8+, so GetProcAddress.
    using SDDD = BOOL(WINAPI*)(DWORD);
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (k32 == nullptr) return;
    SDDD sddd = procAddress<SDDD>(k32, "SetDefaultDllDirectories");
    if (sddd != nullptr) {
        // 0x00000800 = LOAD_LIBRARY_SEARCH_SYSTEM32
        // 0x00000200 = LOAD_LIBRARY_SEARCH_APPLICATION_DIR
        sddd(0x00000800U | 0x00000200U);
    }
}

void applyRuntimeMitigations() {
    // GetProcAddress because the policy enums grew across Win10 servicing
    // branches and older SDK headers may lack the constants.
    using SPMP = BOOL(WINAPI*)(int, PVOID, SIZE_T);
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (k32 == nullptr) return;
    SPMP set = procAddress<SPMP>(k32, "SetProcessMitigationPolicy");
    if (set == nullptr) return;

    // ProcessImageLoadPolicy (4): refuse remote/low-IL image loads (stops the
    // "drop DLL in UNC share + LoadLibrary" attack); prefer System32.
    struct ImageLoad {
        DWORD flags;
    } il{};
    il.flags = 0x1U /*NoRemoteImages*/ | 0x2U /*NoLowMandatoryLabelImages*/ |
               0x4U /*PreferSystem32Images*/;
    set(4, &il, sizeof(il));

    // ProcessExtensionPointDisablePolicy (5): block legacy AppInit_DLLs/IME
    // extension-point injection (we host no extensions).
    struct ExtPoint {
        DWORD flags;
    } ep{};
    ep.flags = 0x1; // DisableExtensionPoints
    set(5, &ep, sizeof(ep));

    // ProcessSignaturePolicy (8) and ProcessDynamicCodePolicy (2) are
    // deliberately NOT enabled: signature policy silently exits at LoadLibrary
    // time on OEM cross-signed driver shims/AV hooks; dynamic-code policy crashes
    // us when third-party hook DLLs (Discord overlay, RTSS) trampoline. We must
    // coexist with unsigned in-process tooling.
}

static std::wstring readRunEntryW(HKEY key) {
    DWORD size = 0;
    if (RegGetValueW(key, nullptr, L"Satellite", RRF_RT_REG_SZ, nullptr, nullptr, &size) !=
            ERROR_SUCCESS ||
        size < sizeof(wchar_t)) {
        return {};
    }
    std::wstring existing(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(key, nullptr, L"Satellite", RRF_RT_REG_SZ, nullptr, existing.data(), &size) !=
        ERROR_SUCCESS) {
        return {};
    }
    while (!existing.empty() && existing.back() == L'\0') existing.pop_back();
    return existing;
}

static std::wstring currentExePathW() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) {
            buf.resize(n);
            return buf;
        }
        if (buf.size() >= 32768U) return {};
        buf.resize(buf.size() * 2U);
    }
}

// Never deletes (the user toggle does that); the write rule is
// runEntryNeedsWrite, which keeps an entry pointing at a DIFFERENT real exe.
void reconcileAutoStart() {
    if (!g_configStore->current()->autoStart) return;

    const std::wstring exeW = currentExePathW();
    if (exeW.empty()) return;

    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run", 0,
                        nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key,
                        nullptr) != ERROR_SUCCESS) {
        return;
    }

    const std::wstring existingW = readRunEntryW(key);
    const std::string existing = satellite::win::wideToUtf8(existingW);
    const std::string exe = satellite::win::wideToUtf8(exeW);
    const std::wstring existingPathW =
        (existingW.size() >= 2 && existingW.front() == L'"' && existingW.back() == L'"')
            ? existingW.substr(1, existingW.size() - 2)
            : existingW;
    const bool existingTargetExists =
        !existingPathW.empty() &&
        GetFileAttributesW(existingPathW.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (runEntryNeedsWrite(existing, exe, existingTargetExists)) {
        const std::wstring quotedW = L"\"" + exeW + L"\"";
        RegSetValueExW(key, L"Satellite", 0, REG_SZ, reinterpret_cast<const BYTE*>(quotedW.c_str()),
                       static_cast<DWORD>((quotedW.size() + 1) * sizeof(wchar_t)));
    }
    RegCloseKey(key);
}

} // namespace lifecycle
