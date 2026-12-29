// SPDX-License-Identifier: LGPL-3.0-or-later
#include "file_log.h"

#include "core/log_rotation.h"
#include "core/log_writer.h"
#include "platform/windows/win_utf8.h"

#include <strsafe.h>

#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace lifecycle {

namespace {

constexpr size_t kMaxLogFileBytes = size_t{5} * 1024 * 1024;
constexpr auto kRetention = std::chrono::hours(24 * 7);
constexpr int kMaxRotatedSuffix = 100;
constexpr auto kReopenRetry = std::chrono::seconds(1);

std::atomic<HANDLE> g_openLog{nullptr};

std::tm localNow() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    // A time localtime_s cannot convert reads as the zeroed tm.
    return localtime_s(&tm, &now) == 0 ? tm : std::tm{};
}

int dayKey(const std::tm& tm) {
    return (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
}

class FileLogSink : public satellite::ILogSink {
  public:
    explicit FileLogSink(std::wstring dir) : dir_(std::move(dir)) {}
    ~FileLogSink() override { close(); }

    FileLogSink(const FileLogSink&) = delete;
    FileLogSink& operator=(const FileLogSink&) = delete;

    bool write(std::string_view batch) override {
        if (file_ == INVALID_HANDLE_VALUE) return false;
        DWORD wrote = 0;
        const BOOL ok =
            WriteFile(file_, batch.data(), static_cast<DWORD>(batch.size()), &wrote, nullptr);
        bytes_ += wrote;
        return ok != 0 && wrote == batch.size();
    }

    bool flush() override { return file_ != INVALID_HANDLE_VALUE && FlushFileBuffers(file_) != 0; }

    bool rotateIfDue() override {
        const std::tm today = localNow();
        const int key = dayKey(today);
        if (file_ == INVALID_HANDLE_VALUE) {
            openFor(key, today);
            return false;
        }
        if (bytes_ >= kMaxLogFileBytes) return rotateOversized();
        if (key != day_) return openFor(key, today);
        return false;
    }

    void purge() override {
        if (!dir_.empty()) satellite::purgeOldLogs(std::filesystem::path(dir_), kRetention);
    }

  private:
    bool openFor(int key, const std::tm& day) {
        if (dir_.empty()) return false;
        const auto now = std::chrono::steady_clock::now();
        if (now < retryAt_) return false;
        wchar_t name[32];
        StringCchPrintfW(name, ARRAYSIZE(name), L"satellite-%04d%02d%02d.log", day.tm_year + 1900,
                         day.tm_mon + 1, day.tm_mday);
        if (open(dir_ + L"\\" + name, key)) return true;
        retryAt_ = now + kReopenRetry;
        return false;
    }

    bool open(const std::wstring& path, int key) {
        const HANDLE file =
            CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_DELETE,
                        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        bytes_ = (GetFileSizeEx(file, &size) != 0) ? static_cast<size_t>(size.QuadPart) : 0;
        const HANDLE previous = file_;
        g_openLog.store(file, std::memory_order_release);
        file_ = file;
        path_ = path;
        day_ = key;
        if (previous != INVALID_HANDLE_VALUE) CloseHandle(previous);
        return true;
    }

    bool rotateOversized() {
        const std::wstring current = path_;
        if (satellite::rotateLogFile(std::filesystem::path(current), kMaxRotatedSuffix)) {
            return open(current, day_);
        }
        bytes_ = 0;
        return false;
    }

    void close() {
        if (file_ == INVALID_HANDLE_VALUE) return;
        HANDLE published = file_;
        g_openLog.compare_exchange_strong(published, nullptr, std::memory_order_acq_rel);
        CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
    }

    const std::wstring dir_;
    std::wstring path_;
    HANDLE file_ = INVALID_HANDLE_VALUE;
    int day_ = 0;
    size_t bytes_ = 0;
    std::chrono::steady_clock::time_point retryAt_{};
};

} // namespace

void startFileLogger(const std::string& dir) {
    if (logWriter().running()) return;
    logWriter().start(std::make_unique<FileLogSink>(satellite::win::utf8ToWide(dir)));
}

void stopFileLogger() { logWriter().stop(); }

bool flushFileLog(DWORD timeoutMs) {
    return logWriter().flush(std::chrono::milliseconds(timeoutMs));
}

bool writeLogLineDirect(const char* line, size_t length) {
    const HANDLE file = g_openLog.load(std::memory_order_acquire);
    if (file == nullptr) return false;
    DWORD wrote = 0;
    const bool written =
        WriteFile(file, line, static_cast<DWORD>(length), &wrote, nullptr) != 0 && wrote == length;
    const bool flushed = FlushFileBuffers(file) != 0;
    return written && flushed;
}

} // namespace lifecycle
