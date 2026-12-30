// SPDX-License-Identifier: LGPL-3.0-or-later
#include "test_watch.h"

#include "../src/core/checked_io.h"
#include "hermetic.h"
#include "test_env.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>

#include <dbghelp.h>
#else
#include <csignal>
#include <cxxabi.h>
#include <dlfcn.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__has_include)
#if __has_include(<execinfo.h>)
#include <execinfo.h>
#define TEST_WATCH_HAS_BACKTRACE 1
#endif
#endif
#endif

namespace satellite::test {

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto STUCK_AFTER = std::chrono::milliseconds(90'000);
// One stack shows where a wait is; several tell it from a loop, and where the loop goes.
constexpr int STACKS = 3;
constexpr auto BETWEEN_STACKS = std::chrono::milliseconds(200);
// Hard ceiling once STUCK fires, even if symbol lookup or fflush(stdout) blocks on a lock
// held by the stuck thread.
constexpr auto HARD_KILL_AFTER = std::chrono::seconds(5);
constexpr auto FLUSH_KILL_AFTER = std::chrono::milliseconds(500);
constexpr size_t FRAMES_MAX = 48;
constexpr size_t NAME_MAX_BYTES = 256;

// The last byte stays 0.
std::array<std::atomic<char>, NAME_MAX_BYTES> caseName{};
std::atomic<int64_t> caseSinceMs{0};
void (*tidyUp)() = nullptr;

int64_t nowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
        .count();
}

// Writes straight to the OS stderr handle / fd 2 so a stuck or crashing thread holding
// FILE* stderr or UCRT lowio locks cannot block STUCK or CRASH output.
void writeStderr(const char* data, size_t size) noexcept {
#ifdef _WIN32
    const HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if (err == nullptr || err == INVALID_HANDLE_VALUE) return;
    while (size > 0) {
        DWORD wrote = 0;
        if (WriteFile(err, data, static_cast<DWORD>(size), &wrote, nullptr) == 0 || wrote == 0) {
            return;
        }
        data += wrote;
        size -= static_cast<size_t>(wrote);
    }
#else
    while (size > 0) {
        const ssize_t wrote = ::write(STDERR_FILENO, data, size);
        if (wrote <= 0) return;
        data += wrote;
        size -= static_cast<size_t>(wrote);
    }
#endif
}

template <typename... Args> void writeStderrLine(const char* format, Args... args) noexcept {
    std::array<char, 1024> line{};
    const int n = std::snprintf(line.data(), line.size(), format, args...);
    if (n <= 0) return;
    const size_t bytes = std::min(static_cast<size_t>(n), line.size() - 1);
    writeStderr(line.data(), bytes);
}

std::array<char, NAME_MAX_BYTES> currentCase() noexcept {
    std::array<char, NAME_MAX_BYTES> name{};
    for (size_t i = 0; i + 1 < name.size(); ++i) {
        name[i] = caseName[i].load(std::memory_order_relaxed);
        if (name[i] == '\0') break;
    }
    return name;
}

struct Frames {
    std::array<uintptr_t, FRAMES_MAX> at{};
    size_t count = 0;
};

#ifdef _WIN32

HANDLE watched = nullptr;
std::atomic<const char*> watchedTestName{nullptr};
std::atomic<int> crashReports{0};

constexpr int MAX_CRASH_REPORTS = 4;
// Architectural Windows NTSTATUS fault codes spelled without MinGW
// __MSABI_LONG lowercase-l macro expansions.
constexpr DWORD FAULT_ACCESS_VIOLATION = 0xC0000005UL;
constexpr DWORD FAULT_IN_PAGE_ERROR = 0xC0000006UL;
constexpr DWORD FAULT_ILLEGAL_INSTRUCTION = 0xC000001DUL;
constexpr DWORD FAULT_ARRAY_BOUNDS = 0xC000008CUL;
constexpr DWORD FAULT_INT_DIVIDE_BY_ZERO = 0xC0000094UL;
constexpr DWORD FAULT_PRIV_INSTRUCTION = 0xC0000096UL;
constexpr DWORD FAULT_STACK_OVERFLOW = 0xC00000FDUL;

bool isFatalHardwareFault(DWORD code) noexcept {
    switch (code) {
    case FAULT_ACCESS_VIOLATION:
    case FAULT_IN_PAGE_ERROR:
    case FAULT_ILLEGAL_INSTRUCTION:
    case FAULT_ARRAY_BOUNDS:
    case FAULT_INT_DIVIDE_BY_ZERO:
    case FAULT_PRIV_INSTRUCTION:
    case FAULT_STACK_OVERFLOW:
        return true;
    default:
        return false;
    }
}

#if defined(_M_X64) || defined(__x86_64__)
Frames unwindFromContext(CONTEXT context) noexcept {
    Frames out;
    if (context.Rip == 0 && context.Rsp >= 0x10000ULL) {
        // Capture the caller when a null function pointer call faults at RIP == 0.
        out.at[out.count++] = 0;
        context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
        context.Rsp += sizeof(DWORD64);
    }
    while (out.count < out.at.size() && context.Rip != 0) {
        out.at[out.count++] = context.Rip;
        DWORD64 base = 0;
        auto* const function = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
        if (function != nullptr) {
            void* handler = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handler,
                             &frame, nullptr);
        } else if (out.count == 1 && context.Rsp >= 0x10000ULL) {
            // Only a function that calls none has no entry: its caller is on top.
            context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
            context.Rsp += sizeof(DWORD64);
        } else {
            break;
        }
    }
    return out;
}
#endif

void printFrames(const Frames& frames) noexcept;

void reportCrash(const char* stage, EXCEPTION_POINTERS* info) noexcept {
    static thread_local bool inHandler = false;
    static thread_local const EXCEPTION_RECORD* lastRecord = nullptr;
    if (inHandler) return;
    const EXCEPTION_RECORD* const rec = info != nullptr ? info->ExceptionRecord : nullptr;
    if (rec != nullptr && rec == lastRecord) return;
    if (crashReports.fetch_add(1, std::memory_order_acq_rel) >= MAX_CRASH_REPORTS) return;
    inHandler = true;
    lastRecord = rec;

    const std::array<char, NAME_MAX_BYTES> name = currentCase();
    const char* const test = watchedTestName.load(std::memory_order_acquire);
    const auto code = rec != nullptr ? static_cast<unsigned long>(rec->ExceptionCode) : 0UL;
    const auto addr =
        rec != nullptr
            ? static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(rec->ExceptionAddress))
            : 0ULL;
    const auto op = (rec != nullptr && rec->NumberParameters >= 1U)
                        ? static_cast<unsigned long long>(rec->ExceptionInformation[0])
                        : 0ULL;
    const auto faultAddr = (rec != nullptr && rec->NumberParameters >= 2U)
                               ? static_cast<unsigned long long>(rec->ExceptionInformation[1])
                               : 0ULL;
    const auto tid = static_cast<unsigned long>(GetCurrentThreadId());
#if defined(_M_X64) || defined(__x86_64__)
    const auto rip = (info != nullptr && info->ContextRecord != nullptr)
                         ? static_cast<unsigned long long>(info->ContextRecord->Rip)
                         : 0ULL;
    const auto rsp = (info != nullptr && info->ContextRecord != nullptr)
                         ? static_cast<unsigned long long>(info->ContextRecord->Rsp)
                         : 0ULL;
#else
    const unsigned long long rip = 0ULL;
    const unsigned long long rsp = 0ULL;
#endif
    writeStderrLine(
        "%s: CRASH(%s) code=0x%08lx addr=0x%llx op=%llu fault=0x%llx rip=0x%llx rsp=0x%llx "
        "tid=%lu in [%s]\n",
        test != nullptr ? test : "test", stage, code, addr, op, faultAddr, rip, rsp, tid,
        name.data());
#if defined(_M_X64) || defined(__x86_64__)
    if (info != nullptr && info->ContextRecord != nullptr) {
        const Frames frames = unwindFromContext(*info->ContextRecord);
        writeStderrLine("  crashing thread's stack:%s\n", frames.count == 0 ? " none" : "");
        printFrames(frames);
    }
#endif
    inHandler = false;
}

LONG WINAPI onVectoredException(EXCEPTION_POINTERS* info) noexcept {
    if (info != nullptr && info->ExceptionRecord != nullptr &&
        isFatalHardwareFault(info->ExceptionRecord->ExceptionCode)) {
        reportCrash("VEH", info);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI onUnhandledException(EXCEPTION_POINTERS* info) noexcept {
    reportCrash("UEF", info);
    return EXCEPTION_CONTINUE_SEARCH;
}

void watchThisThread() noexcept {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#ifdef _MSC_VER
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    ULONG guaranteeBytes = 32U * 1024U;
    (void)SetThreadStackGuarantee(&guaranteeBytes);
    (void)AddVectoredExceptionHandler(1U, onVectoredException);
    (void)SetUnhandledExceptionFilter(onUnhandledException);
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &watched, 0,
                        FALSE, DUPLICATE_SAME_ACCESS) == 0) {
        watched = nullptr;
    }
}

// Nothing here may allocate: the suspended thread may hold the heap's lock. So the walk is
// ntdll's, over the unwind tables, and DbgHelp only names what it found, afterwards.
Frames framesOfWatched() noexcept {
    Frames out;
#if defined(_M_X64) || defined(__x86_64__)
    if (watched == nullptr || SuspendThread(watched) == static_cast<DWORD>(-1)) return out;
    CONTEXT context{};
    context.ContextFlags = CONTEXT_FULL;
    if (GetThreadContext(watched, &context) != 0) { out = unwindFromContext(context); }
    ResumeThread(watched);
#endif
    return out;
}

void printFrames(const Frames& frames) noexcept {
    const HANDLE process = GetCurrentProcess();
    static const bool ready = [process] {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES);
        return SymInitialize(process, nullptr, TRUE) != 0;
    }();
    constexpr size_t SYMBOL_NAME_MAX = 512;
    for (size_t i = 0; i < frames.count; i++) {
        // A return address is behind the call, which can be the last thing of its line.
        const DWORD64 at = frames.at[i] - (i == 0 || frames.at[i] == 0 ? 0 : 1);
        std::array<char, MAX_PATH> module{};
        HMODULE base = nullptr;
        if (at != 0 && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                          reinterpret_cast<const char*>(at), &base) != 0) {
            GetModuleFileNameA(base, module.data(), static_cast<DWORD>(module.size() - 1));
        }
        const char* const slash = std::strrchr(module.data(), '\\');
        const char* const file = slash != nullptr ? slash + 1 : module.data();
        alignas(SYMBOL_INFO) std::array<char, sizeof(SYMBOL_INFO) + SYMBOL_NAME_MAX> room{};
        auto* const symbol = reinterpret_cast<SYMBOL_INFO*>(room.data());
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = SYMBOL_NAME_MAX - 1;
        DWORD64 into = 0;
        const bool named = ready && at != 0 && SymFromAddr(process, at, &into, symbol) != 0;
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD column = 0;
        const bool lined =
            ready && at != 0 && SymGetLineFromAddr64(process, at, &column, &line) != 0;
        writeStderrLine("    #%-2zu %s+0x%llx %s %s:%lu\n", i, file,
                        static_cast<unsigned long long>(at - reinterpret_cast<uintptr_t>(base)),
                        named ? symbol->Name : "?", lined ? line.FileName : "?",
                        lined ? line.LineNumber : 0);
    }
}

[[noreturn]] void endAsFailure() noexcept {
    TerminateProcess(GetCurrentProcess(), 1);
    std::abort();
}

#else

pthread_t watched{};

void watchThisThread() noexcept { watched = pthread_self(); }

#ifdef TEST_WATCH_HAS_BACKTRACE

std::array<void*, FRAMES_MAX> taken{};
std::atomic<int> takenCount{-1};
std::atomic<uintptr_t> interruptedAt{0};

// Where the signal met the thread; 0 on a processor this does not know.
uintptr_t programCounter(const void* context) noexcept {
    [[maybe_unused]] const auto* const at = static_cast<const ucontext_t*>(context);
#if defined(__APPLE__) && defined(__aarch64__)
    return static_cast<uintptr_t>(__darwin_arm_thread_state64_get_pc(at->uc_mcontext->__ss));
#elif defined(__APPLE__) && defined(__x86_64__)
    return static_cast<uintptr_t>(at->uc_mcontext->__ss.__rip);
#elif defined(__linux__) && defined(__aarch64__)
    return static_cast<uintptr_t>(at->uc_mcontext.pc);
#elif defined(__linux__) && defined(__x86_64__)
    return static_cast<uintptr_t>(at->uc_mcontext.gregs[REG_RIP]);
#else
    return 0;
#endif
}

void takeStack(int /*signal*/, siginfo_t* /*info*/, void* context) {
    interruptedAt.store(programCounter(context), std::memory_order_relaxed);
    takenCount.store(backtrace(taken.data(), static_cast<int>(taken.size())),
                     std::memory_order_release);
}

Frames framesOfWatched() noexcept {
    Frames out;
    // The first call loads what it needs, which a signal handler must not.
    std::array<void*, 1> first{};
    if (backtrace(first.data(), 1) < 0) return out;
    // Installed only now, so a test that ends in time ran with the signals it set itself.
    struct sigaction action{};
    action.sa_sigaction = takeStack;
    action.sa_flags = SA_RESTART | SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR2, &action, nullptr) != 0) return out;
    takenCount.store(-1, std::memory_order_relaxed);
    if (pthread_kill(watched, SIGUSR2) != 0) return out;
    const auto giveUpAt = Clock::now() + std::chrono::seconds(2);
    int count = -1;
    while ((count = takenCount.load(std::memory_order_acquire)) < 0 && Clock::now() < giveUpAt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // The first two are the handler and what the system calls it through. Not every
    // system's walk has the interrupted function itself after them.
    const uintptr_t at = interruptedAt.load(std::memory_order_relaxed);
    size_t from = 2;
    const size_t end = count < 0 ? 0 : static_cast<size_t>(count);
    for (size_t i = from; i < end; i++) {
        if (reinterpret_cast<uintptr_t>(taken[i]) == at) from = i + 1;
    }
    if (at != 0 && end != 0) out.at[out.count++] = at;
    for (size_t i = from; i < end && out.count < out.at.size(); i++) {
        out.at[out.count++] = reinterpret_cast<uintptr_t>(taken[i]);
    }
    return out;
}

#else

Frames framesOfWatched() noexcept { return {}; }

#endif

#ifdef __linux__
// The dynamic table names no function of the test itself; its symbol table does, and the
// tool that reads one comes with the compiler. Without the tool the offsets are there.
void nameWithAddr2line(const std::string& program, const std::vector<std::string>& offsets) {
    if (offsets.empty()) return;
    std::vector<std::string> words{"addr2line", "-C", "-f", "-p", "-i", "-e", program};
    words.insert(words.end(), offsets.begin(), offsets.end());
    std::vector<char*> argv;
    argv.reserve(words.size() + 1);
    for (std::string& word : words) argv.push_back(word.data());
    argv.push_back(nullptr);
    posix_spawn_file_actions_t files;
    if (posix_spawn_file_actions_init(&files) != 0) return;
    pid_t child = 0;
    const bool ours = posix_spawn_file_actions_adddup2(&files, STDERR_FILENO, STDOUT_FILENO) == 0;
    // The system's: a test program may start none (hermetic_desktop.cpp).
    auto* const start = systems(&::posix_spawnp, "posix_spawnp");
    if (ours && start(&child, argv[0], &files, nullptr, argv.data(), environ) == 0) {
        int status = 0;
        waitpid(child, &status, 0);
    }
    posix_spawn_file_actions_destroy(&files);
}
#endif

void printFrames(const Frames& frames) {
    std::vector<std::string> ownOffsets;
    Dl_info own{};
    const bool knowsItself = dladdr(reinterpret_cast<const void*>(&caseStarted), &own) != 0;
    for (size_t i = 0; i < frames.count; i++) {
        // A return address is behind the call, which can be the last thing of its line.
        const uintptr_t at = frames.at[i] - (i == 0 ? 0 : 1);
        Dl_info info{};
        if (dladdr(reinterpret_cast<const void*>(at), &info) == 0) {
            writeStderrLine("    #%-2zu 0x%zx\n", i, size_t{at});
            continue;
        }
        const uintptr_t offset = at - reinterpret_cast<uintptr_t>(info.dli_fbase);
        int status = 0;
        char* const plain = info.dli_sname != nullptr
                                ? abi::__cxa_demangle(info.dli_sname, nullptr, nullptr, &status)
                                : nullptr;
        const char* const name = plain != nullptr            ? plain
                                 : info.dli_sname != nullptr ? info.dli_sname
                                                             : "?";
        const std::string path = info.dli_fname != nullptr ? info.dli_fname : "?";
        writeStderrLine("    #%-2zu %s+0x%zx %s\n", i,
                        path.substr(path.find_last_of('/') + 1).c_str(), size_t{offset}, name);
        std::free(plain);
        if (knowsItself && info.dli_fbase == own.dli_fbase) {
            std::array<char, 32> hex{};
            if (io::formatted(std::snprintf(hex.data(), hex.size(), "0x%zx", size_t{offset}),
                              hex.data(), hex.size())) {
                ownOffsets.emplace_back(hex.data());
            }
        }
    }
#ifdef __linux__
    // By number: in the tool, "self" would be the tool.
    if (knowsItself) nameWithAddr2line("/proc/" + std::to_string(getpid()) + "/exe", ownOffsets);
#endif
}

[[noreturn]] void endAsFailure() noexcept { _exit(1); }

#endif

void armHardKill(std::chrono::milliseconds after) noexcept {
    try {
        std::thread([after] {
            std::this_thread::sleep_for(after);
            endAsFailure();
        }).detach();
    } catch (...) {
        constexpr std::string_view note = "STUCK: hard-kill timer could not start\n";
        writeStderr(note.data(), note.size());
    }
}

std::chrono::milliseconds limitFromEnvironment() {
    const std::optional<std::string> said = environmentValue("SATELLITE_TEST_STUCK_AFTER_MS");
    if (!said) return STUCK_AFTER;
    return parseStuckAfterMs(*said);
}

} // namespace

std::chrono::milliseconds parseStuckAfterMs(std::optional<std::string_view> value) noexcept {
    if (!value || value->empty()) return STUCK_AFTER;
    uint64_t parsed = 0;
    for (const char ch : *value) {
        if (ch < '0' || ch > '9') return STUCK_AFTER;
        constexpr uint64_t MAX_MS = 86'400'000;
        parsed = parsed * 10 + static_cast<uint64_t>(ch - '0');
        if (parsed > MAX_MS) return std::chrono::milliseconds(MAX_MS);
    }
    return std::chrono::milliseconds(parsed);
}

void caseStarted(const std::string& name) noexcept {
    const size_t bytes = std::min(name.size(), caseName.size() - 1);
    for (size_t i = 0; i < bytes; i++) caseName[i].store(name[i], std::memory_order_relaxed);
    caseName[bytes].store('\0', std::memory_order_relaxed);
    caseSinceMs.store(nowMs(), std::memory_order_release);
}

void beforeRunEnds(void (*tidy)()) noexcept { tidyUp = tidy; }

void endRun(const char* why) noexcept {
    writeStderrLine("  FAIL [%s] %s\n", currentCase().data(), why);
    if (tidyUp != nullptr) tidyUp();
    endAsFailure();
}

Watch::Watch(const char* testName) : testName_(testName) {
#ifdef _WIN32
    watchedTestName.store(testName, std::memory_order_release);
#endif
    watchThisThread();
    caseStarted("before the first case");
    const std::chrono::milliseconds limit = limitFromEnvironment();
    if (limit.count() > 0) thread_ = std::thread([this, limit] { run(limit); });
}

Watch::~Watch() {
    if (!thread_.joinable()) return;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        isOver_ = true;
    }
    over_.notify_one();
    thread_.join();
}

void Watch::run(std::chrono::milliseconds limit) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!isOver_) {
            const int64_t elapsed = nowMs() - caseSinceMs.load(std::memory_order_acquire);
            if (elapsed >= limit.count()) break;
            const auto remaining =
                std::chrono::milliseconds(std::max<int64_t>(1, limit.count() - elapsed));
            over_.wait_for(lock, remaining, [this] { return isOver_; });
        }
        if (isOver_) return;
    }
    armHardKill(HARD_KILL_AFTER);
    const int64_t ago = nowMs() - caseSinceMs.load(std::memory_order_acquire);
    writeStderrLine("%s: STUCK after %lld ms in [%s], which began %lld ms ago\n", testName_,
                    static_cast<long long>(limit.count()), currentCase().data(),
                    static_cast<long long>(ago));
    for (int i = 0; i < STACKS; i++) {
        if (i != 0) std::this_thread::sleep_for(BETWEEN_STACKS);
        const Frames frames = framesOfWatched();
        writeStderrLine("  the main thread's stack, %d of %d:%s\n", i + 1, STACKS,
                        frames.count == 0 ? " none" : "");
        printFrames(frames);
    }
    // Last, because the stuck thread may hold stdout's lock: give flush half a second,
    // then hard-kill so the process never hangs on a locked stream.
    armHardKill(FLUSH_KILL_AFTER);
    io::written(stdout, std::fflush(stdout));
    endAsFailure();
}

} // namespace satellite::test
