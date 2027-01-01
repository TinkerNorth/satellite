// SPDX-License-Identifier: LGPL-3.0-or-later
// What whoever sits at the PC has to know about Satellite's own files. The page and the trays say
// it in the same words, which web/lang has under "files." and the trouble's name.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace satellite {

enum class FileTrouble : uint8_t {
    SettingsUnread,
    SettingsUnsaved,
    SettingsFromCopy,
    SettingsGone,
    SettingsLost,
    CertificateUnread,
    CertificateNew,
    GameStreamUnread,
    GameStreamLost,
};

struct FileTroubleRow {
    FileTrouble trouble;
    const char* name;
    bool lasts; // until the file can be had again; the others have happened, and are told once
    const char* english;
};

inline constexpr std::array<FileTroubleRow, 9> FILE_TROUBLES{{
    {FileTrouble::SettingsUnread, "settings-unread", true,
     "Satellite cannot read its settings at the moment, so no device can connect. It keeps "
     "trying."},
    {FileTrouble::SettingsUnsaved, "settings-unsaved", true,
     "Satellite cannot read or write its settings file at the moment. Changes work, but they are "
     "not saved yet. It keeps trying."},
    {FileTrouble::SettingsFromCopy, "settings-from-copy", false,
     "The settings file was damaged. Satellite started from its copy and kept the damaged file."},
    {FileTrouble::SettingsGone, "settings-gone", false,
     "The settings file was missing. Satellite started from its copy."},
    {FileTrouble::SettingsLost, "settings-lost", false,
     "The settings file was damaged and there was no copy. Satellite started with the default "
     "settings, so devices need to pair again. The damaged file is kept."},
    {FileTrouble::CertificateUnread, "certificate-unread", true,
     "Satellite cannot read its certificate at the moment, so no device can connect. It keeps "
     "trying."},
    {FileTrouble::CertificateNew, "certificate-new", false,
     "The certificate was damaged or missing, so Satellite made a new one. Paired devices will "
     "warn that this PC's identity changed, and need to pair again."},
    {FileTrouble::GameStreamUnread, "gamestream-unread", true,
     "LAN compatibility mode is off: Satellite cannot read its certificate or its pairings at the "
     "moment."},
    {FileTrouble::GameStreamLost, "gamestream-lost", false,
     "The certificate or the pairings of LAN compatibility mode were damaged or missing. Moonlight "
     "and GameStream clients need to pair again."},
}};

constexpr const FileTroubleRow& rowOf(FileTrouble trouble) noexcept {
    return FILE_TROUBLES[static_cast<size_t>(trouble)];
}

struct FileNotice {
    FileTrouble trouble = FileTrouble::SettingsUnread;
    std::string path; // the file, or where the damaged one is now

    bool operator==(const FileNotice&) const = default;
};

inline std::string logLineOf(const FileNotice& notice) {
    return std::string(rowOf(notice.trouble).english) + " (" + notice.path + ")";
}

} // namespace satellite
