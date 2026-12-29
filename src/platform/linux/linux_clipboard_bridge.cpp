// SPDX-License-Identifier: LGPL-3.0-or-later

#if defined(__linux__)

#include "platform/linux/linux_clipboard_bridge.h"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <mutex>

namespace satellite::linuxos {

namespace {

constexpr int SUBPROCESS_TIMEOUT_MS = 500;

bool pipeTextToCommand(const char* argv0, const char* const* argv, const std::string& utf8) {
    int pipefd[2]{-1, -1};
    if (pipe2(pipefd, O_CLOEXEC) != 0) return false;
    const pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        close(pipefd[1]);
        (void)dup2(pipefd[0], STDIN_FILENO);
        close(pipefd[0]);
        // Redirect stdout & stderr to /dev/null so selection holders like xclip/wl-copy
        // never keep parent descriptors open or stall waitpid().
        const int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        execvp(argv0, const_cast<char* const*>(argv));
        _exit(127);
    }
    close(pipefd[0]);
    const int flags = fcntl(pipefd[1], F_GETFL, 0);
    if (flags >= 0) {
        const auto nonBlockFlags =
            static_cast<int>(static_cast<unsigned>(flags) | static_cast<unsigned>(O_NONBLOCK));
        (void)fcntl(pipefd[1], F_SETFL, nonBlockFlags);
    }

    // Ensure SIGPIPE is ignored process-wide once without ever mutating/restoring
    // the signal handler from a worker thread (races with sockets/httplib).
    static std::once_flag s_sigpipeOnce;
    std::call_once(s_sigpipeOnce, []() {
        struct sigaction sa{};
        sa.sa_handler = SIG_IGN;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGPIPE, &sa, nullptr) != 0) { errno = 0; }
    });
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(SUBPROCESS_TIMEOUT_MS);
    size_t written = 0U;
    while (written < utf8.size()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        const auto remMs = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        pollfd pfd{};
        pfd.fd = pipefd[1];
        pfd.events = POLLOUT;
        if (poll(&pfd, 1U, std::max(remMs, 1)) <= 0) break;
        const ssize_t n = write(pipefd[1], utf8.data() + written, utf8.size() - written);
        if (n <= 0) break;
        written += static_cast<size_t>(n);
    }
    close(pipefd[1]);

    // Bounded non-blocking reap: xclip/wl-copy fork a daemon child and exit immediately,
    // or if hung we terminate after SUBPROCESS_TIMEOUT_MS so we never wedge.
    int status = 0;
    for (;;) {
        const pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (got < 0) return false;
        if (std::chrono::steady_clock::now() >= deadline) {
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

} // namespace

LinuxClipboardBridge::~LinuxClipboardBridge() { stop(); }

void LinuxClipboardBridge::stop() {
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        stopping_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

bool LinuxClipboardBridge::writeClipboardText(const std::string& utf8) {
    if (std::getenv("WAYLAND_DISPLAY") != nullptr) {
        const char* const args[] = {"wl-copy", "--type", "text/plain;charset=utf-8", nullptr};
        if (pipeTextToCommand("wl-copy", args, utf8)) return true;
    }
    if (std::getenv("DISPLAY") != nullptr) {
        const char* const xclipArgs[] = {"xclip", "-selection", "clipboard", nullptr};
        if (pipeTextToCommand("xclip", xclipArgs, utf8)) return true;
        const char* const xselArgs[] = {"xsel", "--clipboard", "--input", nullptr};
        if (pipeTextToCommand("xsel", xselArgs, utf8)) return true;
    }
    return false;
}

void LinuxClipboardBridge::workerLoop() {
    ScopedThreadRole role(ThreadRole::Background);
    for (;;) {
        std::string next;
        {
            std::unique_lock<TrackedMutex> lock(mtx_);
            cv_.wait(lock, [this]() { return stopping_ || hasPending_; });
            if (stopping_) return;
            next = std::move(pendingUtf8_);
            pendingUtf8_.clear();
            hasPending_ = false;
        }
        if (!next.empty()) (void)writeClipboardText(next);
    }
}

void LinuxClipboardBridge::onClientClipboard(uint32_t /*token*/, const ClipboardMessage& msg) {
    if (msg.mimeType != CLIPBOARD_MIME_TEXT_PLAIN || msg.chunkTotal == 0U ||
        msg.chunkIdx >= msg.chunkTotal) {
        return;
    }
    bool wake = false;
    {
        const std::lock_guard<TrackedMutex> lock(mtx_);
        if (stopping_) return;
        if (msg.chunkIdx == 0U || msg.transferId != reassemblyTransferId_) {
            reassemblyTransferId_ = msg.transferId;
            reassemblyExpectedChunks_ = msg.chunkTotal;
            reassemblyReceivedChunks_ = 0U;
            reassemblyBuffer_.clear();
        }
        if (msg.chunkIdx != reassemblyReceivedChunks_) return;
        const std::string_view piece = msg.chunk();
        if (reassemblyBuffer_.size() + piece.size() > MAX_CLIPBOARD_UTF8_BYTES) {
            reassemblyBuffer_.clear();
            reassemblyExpectedChunks_ = 0U;
            reassemblyReceivedChunks_ = 0U;
            return;
        }
        reassemblyBuffer_.append(piece.data(), piece.size());
        reassemblyReceivedChunks_++;
        if (reassemblyReceivedChunks_ == reassemblyExpectedChunks_) {
            pendingUtf8_ = std::move(reassemblyBuffer_);
            reassemblyBuffer_.clear();
            reassemblyExpectedChunks_ = 0U;
            reassemblyReceivedChunks_ = 0U;
            hasPending_ = true;
            if (!worker_.joinable()) {
                worker_ = std::thread(&LinuxClipboardBridge::workerLoop, this);
            }
            wake = true;
        }
    }
    if (wake) cv_.notify_one();
}

} // namespace satellite::linuxos

#endif
