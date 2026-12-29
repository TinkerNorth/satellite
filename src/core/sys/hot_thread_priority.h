// SPDX-License-Identifier: LGPL-3.0-or-later

// Runs the calling thread ahead of ordinary work for as long as this lives.
// OS-header-free declaration (ERR-R4-03): platform implementations live in
// src/platform/{windows,linux,macos}/hot_thread_priority.cpp.
#pragma once

class HotThreadPriority {
  public:
    explicit HotThreadPriority(const wchar_t* mmcssTask = L"Games");
    ~HotThreadPriority();
    HotThreadPriority(const HotThreadPriority&) = delete;
    HotThreadPriority& operator=(const HotThreadPriority&) = delete;

  private:
    void* handle_ = nullptr;
};
