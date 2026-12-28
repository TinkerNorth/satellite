// SPDX-License-Identifier: LGPL-3.0-or-later

#if defined(__linux__)

#include "platform/linux/linux_clipboard_bridge.h"

#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>

namespace satellite::linuxos {

namespace {

bool pipeTextToCommand(const char* argv0, const char* const* argv, const std::string& utf8) {
    int pipefd[2]{-1, -1};
    if (pipe(pipefd) != 0) return false;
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
        execvp(argv0, const_cast<char* const*>(argv));
        _exit(127);
    }
    close(pipefd[0]);
    size_t written = 0U;
    while (written < utf8.size()) {
        const ssize_t n = write(pipefd[1], utf8.data() + written, utf8.size() - written);
        if (n <= 0) break;
        written += static_cast<size_t>(n);
    }
    close(pipefd[1]);
    int status = 0;
    (void)waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

} // namespace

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

void LinuxClipboardBridge::onClientClipboard(uint32_t /*token*/, const ClipboardMessage& msg) {
    if (msg.mimeType != CLIPBOARD_MIME_TEXT_PLAIN || msg.chunkTotal == 0U ||
        msg.chunkIdx >= msg.chunkTotal) {
        return;
    }
    std::string completed;
    {
        const std::lock_guard<std::mutex> lock(mtx_);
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
            completed = std::move(reassemblyBuffer_);
            reassemblyBuffer_.clear();
            reassemblyExpectedChunks_ = 0U;
            reassemblyReceivedChunks_ = 0U;
        }
    }
    if (!completed.empty()) (void)writeClipboardText(completed);
}

} // namespace satellite::linuxos

#endif
