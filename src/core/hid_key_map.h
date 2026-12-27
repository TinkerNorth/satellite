// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure USB HID Usage Page 0x07 (Keyboard/Keypad) translation tables for
// Windows PS/2 scan codes, Linux evdev KEY_* codes, and macOS virtual keycodes.
// Zero OS headers so every platform builds and unit-tests all three maps.
#pragma once

#include <cstdint>

namespace satellite {

struct WinScanCode {
    uint16_t scan = 0;
    bool extended = false;
};

// Maps USB HID Usage Page 0x07 usage ID -> Windows Set-1 PS/2 scan code.
inline WinScanCode hidUsageToWinScanCode(uint16_t usage) noexcept {
    switch (usage) {
    case 0x04:
        return {0x1E, false}; // A
    case 0x05:
        return {0x30, false}; // B
    case 0x06:
        return {0x2E, false}; // C
    case 0x07:
        return {0x20, false}; // D
    case 0x08:
        return {0x12, false}; // E
    case 0x09:
        return {0x21, false}; // F
    case 0x0A:
        return {0x22, false}; // G
    case 0x0B:
        return {0x23, false}; // H
    case 0x0C:
        return {0x17, false}; // I
    case 0x0D:
        return {0x24, false}; // J
    case 0x0E:
        return {0x25, false}; // K
    case 0x0F:
        return {0x26, false}; // L
    case 0x10:
        return {0x32, false}; // M
    case 0x11:
        return {0x31, false}; // N
    case 0x12:
        return {0x18, false}; // O
    case 0x13:
        return {0x19, false}; // P
    case 0x14:
        return {0x10, false}; // Q
    case 0x15:
        return {0x13, false}; // R
    case 0x16:
        return {0x1F, false}; // S
    case 0x17:
        return {0x14, false}; // T
    case 0x18:
        return {0x16, false}; // U
    case 0x19:
        return {0x2F, false}; // V
    case 0x1A:
        return {0x11, false}; // W
    case 0x1B:
        return {0x2D, false}; // X
    case 0x1C:
        return {0x15, false}; // Y
    case 0x1D:
        return {0x2C, false}; // Z
    case 0x1E:
        return {0x02, false}; // 1
    case 0x1F:
        return {0x03, false}; // 2
    case 0x20:
        return {0x04, false}; // 3
    case 0x21:
        return {0x05, false}; // 4
    case 0x22:
        return {0x06, false}; // 5
    case 0x23:
        return {0x07, false}; // 6
    case 0x24:
        return {0x08, false}; // 7
    case 0x25:
        return {0x09, false}; // 8
    case 0x26:
        return {0x0A, false}; // 9
    case 0x27:
        return {0x0B, false}; // 0
    case 0x28:
        return {0x1C, false}; // Enter
    case 0x29:
        return {0x01, false}; // Escape
    case 0x2A:
        return {0x0E, false}; // Backspace
    case 0x2B:
        return {0x0F, false}; // Tab
    case 0x2C:
        return {0x39, false}; // Space
    case 0x2D:
        return {0x0C, false}; // Minus
    case 0x2E:
        return {0x0D, false}; // Equal
    case 0x2F:
        return {0x1A, false}; // LeftBracket
    case 0x30:
        return {0x1B, false}; // RightBracket
    case 0x31:
        return {0x2B, false}; // Backslash
    case 0x33:
        return {0x27, false}; // Semicolon
    case 0x34:
        return {0x28, false}; // Apostrophe
    case 0x35:
        return {0x29, false}; // Grave
    case 0x36:
        return {0x33, false}; // Comma
    case 0x37:
        return {0x34, false}; // Period
    case 0x38:
        return {0x35, false}; // Slash
    case 0x39:
        return {0x3A, false}; // CapsLock
    case 0x3A:
        return {0x3B, false}; // F1
    case 0x3B:
        return {0x3C, false}; // F2
    case 0x3C:
        return {0x3D, false}; // F3
    case 0x3D:
        return {0x3E, false}; // F4
    case 0x3E:
        return {0x3F, false}; // F5
    case 0x3F:
        return {0x40, false}; // F6
    case 0x40:
        return {0x41, false}; // F7
    case 0x41:
        return {0x42, false}; // F8
    case 0x42:
        return {0x43, false}; // F9
    case 0x43:
        return {0x44, false}; // F10
    case 0x44:
        return {0x57, false}; // F11
    case 0x45:
        return {0x58, false}; // F12
    case 0x49:
        return {0x52, true}; // Insert
    case 0x4A:
        return {0x47, true}; // Home
    case 0x4B:
        return {0x49, true}; // PageUp
    case 0x4C:
        return {0x53, true}; // Delete
    case 0x4D:
        return {0x4F, true}; // End
    case 0x4E:
        return {0x51, true}; // PageDown
    case 0x4F:
        return {0x4D, true}; // Right
    case 0x50:
        return {0x4B, true}; // Left
    case 0x51:
        return {0x50, true}; // Down
    case 0x52:
        return {0x48, true}; // Up
    case 0xE0:
        return {0x1D, false}; // LeftCtrl
    case 0xE1:
        return {0x2A, false}; // LeftShift
    case 0xE2:
        return {0x38, false}; // LeftAlt
    case 0xE3:
        return {0x5B, true}; // LeftMeta
    case 0xE4:
        return {0x1D, true}; // RightCtrl
    case 0xE5:
        return {0x36, false}; // RightShift
    case 0xE6:
        return {0x38, true}; // RightAlt
    case 0xE7:
        return {0x5C, true}; // RightMeta
    default:
        return {0, false};
    }
}

// Maps USB HID Usage Page 0x07 usage ID -> Linux input-event-codes.h KEY_* value (0 = unmapped).
inline uint16_t hidUsageToLinuxKeyCode(uint16_t usage) noexcept {
    switch (usage) {
    case 0x04:
        return 30; // KEY_A
    case 0x05:
        return 48; // KEY_B
    case 0x06:
        return 46; // KEY_C
    case 0x07:
        return 32; // KEY_D
    case 0x08:
        return 18; // KEY_E
    case 0x09:
        return 33; // KEY_F
    case 0x0A:
        return 34; // KEY_G
    case 0x0B:
        return 35; // KEY_H
    case 0x0C:
        return 23; // KEY_I
    case 0x0D:
        return 36; // KEY_J
    case 0x0E:
        return 37; // KEY_K
    case 0x0F:
        return 38; // KEY_L
    case 0x10:
        return 50; // KEY_M
    case 0x11:
        return 49; // KEY_N
    case 0x12:
        return 24; // KEY_O
    case 0x13:
        return 25; // KEY_P
    case 0x14:
        return 16; // KEY_Q
    case 0x15:
        return 19; // KEY_R
    case 0x16:
        return 31; // KEY_S
    case 0x17:
        return 20; // KEY_T
    case 0x18:
        return 22; // KEY_U
    case 0x19:
        return 47; // KEY_V
    case 0x1A:
        return 17; // KEY_W
    case 0x1B:
        return 45; // KEY_X
    case 0x1C:
        return 21; // KEY_Y
    case 0x1D:
        return 44; // KEY_Z
    case 0x1E:
        return 2; // KEY_1
    case 0x1F:
        return 3; // KEY_2
    case 0x20:
        return 4; // KEY_3
    case 0x21:
        return 5; // KEY_4
    case 0x22:
        return 6; // KEY_5
    case 0x23:
        return 7; // KEY_6
    case 0x24:
        return 8; // KEY_7
    case 0x25:
        return 9; // KEY_8
    case 0x26:
        return 10; // KEY_9
    case 0x27:
        return 11; // KEY_0
    case 0x28:
        return 28; // KEY_ENTER
    case 0x29:
        return 1; // KEY_ESC
    case 0x2A:
        return 14; // KEY_BACKSPACE
    case 0x2B:
        return 15; // KEY_TAB
    case 0x2C:
        return 57; // KEY_SPACE
    case 0x2D:
        return 12; // KEY_MINUS
    case 0x2E:
        return 13; // KEY_EQUAL
    case 0x2F:
        return 26; // KEY_LEFTBRACE
    case 0x30:
        return 27; // KEY_RIGHTBRACE
    case 0x31:
        return 43; // KEY_BACKSLASH
    case 0x33:
        return 39; // KEY_SEMICOLON
    case 0x34:
        return 40; // KEY_APOSTROPHE
    case 0x35:
        return 41; // KEY_GRAVE
    case 0x36:
        return 51; // KEY_COMMA
    case 0x37:
        return 52; // KEY_DOT
    case 0x38:
        return 53; // KEY_SLASH
    case 0x39:
        return 58; // KEY_CAPSLOCK
    case 0x3A:
        return 59; // KEY_F1
    case 0x3B:
        return 60; // KEY_F2
    case 0x3C:
        return 61; // KEY_F3
    case 0x3D:
        return 62; // KEY_F4
    case 0x3E:
        return 63; // KEY_F5
    case 0x3F:
        return 64; // KEY_F6
    case 0x40:
        return 65; // KEY_F7
    case 0x41:
        return 66; // KEY_F8
    case 0x42:
        return 67; // KEY_F9
    case 0x43:
        return 68; // KEY_F10
    case 0x44:
        return 87; // KEY_F11
    case 0x45:
        return 88; // KEY_F12
    case 0x49:
        return 110; // KEY_INSERT
    case 0x4A:
        return 102; // KEY_HOME
    case 0x4B:
        return 104; // KEY_PAGEUP
    case 0x4C:
        return 111; // KEY_DELETE
    case 0x4D:
        return 107; // KEY_END
    case 0x4E:
        return 109; // KEY_PAGEDOWN
    case 0x4F:
        return 106; // KEY_RIGHT
    case 0x50:
        return 105; // KEY_LEFT
    case 0x51:
        return 108; // KEY_DOWN
    case 0x52:
        return 103; // KEY_UP
    case 0xE0:
        return 29; // KEY_LEFTCTRL
    case 0xE1:
        return 42; // KEY_LEFTSHIFT
    case 0xE2:
        return 56; // KEY_LEFTALT
    case 0xE3:
        return 125; // KEY_LEFTMETA
    case 0xE4:
        return 97; // KEY_RIGHTCTRL
    case 0xE5:
        return 54; // KEY_RIGHTSHIFT
    case 0xE6:
        return 100; // KEY_RIGHTALT
    case 0xE7:
        return 126; // KEY_RIGHTMETA
    default:
        return 0;
    }
}

// Maps USB HID Usage Page 0x07 usage ID -> macOS virtual CGKeyCode (-1 = unmapped).
inline int16_t hidUsageToMacKeyCode(uint16_t usage) noexcept {
    switch (usage) {
    case 0x04:
        return 0x00; // A
    case 0x05:
        return 0x0B; // B
    case 0x06:
        return 0x08; // C
    case 0x07:
        return 0x02; // D
    case 0x08:
        return 0x0E; // E
    case 0x09:
        return 0x03; // F
    case 0x0A:
        return 0x05; // G
    case 0x0B:
        return 0x04; // H
    case 0x0C:
        return 0x22; // I
    case 0x0D:
        return 0x26; // J
    case 0x0E:
        return 0x28; // K
    case 0x0F:
        return 0x25; // L
    case 0x10:
        return 0x2E; // M
    case 0x11:
        return 0x2D; // N
    case 0x12:
        return 0x1F; // O
    case 0x13:
        return 0x23; // P
    case 0x14:
        return 0x0C; // Q
    case 0x15:
        return 0x0F; // R
    case 0x16:
        return 0x01; // S
    case 0x17:
        return 0x11; // T
    case 0x18:
        return 0x20; // U
    case 0x19:
        return 0x09; // V
    case 0x1A:
        return 0x0D; // W
    case 0x1B:
        return 0x07; // X
    case 0x1C:
        return 0x10; // Y
    case 0x1D:
        return 0x06; // Z
    case 0x1E:
        return 0x12; // 1
    case 0x1F:
        return 0x13; // 2
    case 0x20:
        return 0x14; // 3
    case 0x21:
        return 0x15; // 4
    case 0x22:
        return 0x17; // 5
    case 0x23:
        return 0x16; // 6
    case 0x24:
        return 0x1A; // 7
    case 0x25:
        return 0x1C; // 8
    case 0x26:
        return 0x19; // 9
    case 0x27:
        return 0x1D; // 0
    case 0x28:
        return 0x24; // Return
    case 0x29:
        return 0x35; // Escape
    case 0x2A:
        return 0x33; // Delete/Backspace
    case 0x2B:
        return 0x30; // Tab
    case 0x2C:
        return 0x31; // Space
    case 0x2D:
        return 0x1B; // Minus
    case 0x2E:
        return 0x18; // Equal
    case 0x2F:
        return 0x21; // LeftBracket
    case 0x30:
        return 0x1E; // RightBracket
    case 0x31:
        return 0x2A; // Backslash
    case 0x33:
        return 0x29; // Semicolon
    case 0x34:
        return 0x27; // Quote
    case 0x35:
        return 0x32; // Grave
    case 0x36:
        return 0x2B; // Comma
    case 0x37:
        return 0x2F; // Period
    case 0x38:
        return 0x2C; // Slash
    case 0x39:
        return 0x39; // CapsLock
    case 0x3A:
        return 0x7A; // F1
    case 0x3B:
        return 0x78; // F2
    case 0x3C:
        return 0x63; // F3
    case 0x3D:
        return 0x76; // F4
    case 0x3E:
        return 0x60; // F5
    case 0x3F:
        return 0x61; // F6
    case 0x40:
        return 0x62; // F7
    case 0x41:
        return 0x64; // F8
    case 0x42:
        return 0x65; // F9
    case 0x43:
        return 0x6D; // F10
    case 0x44:
        return 0x67; // F11
    case 0x45:
        return 0x6F; // F12
    case 0x4A:
        return 0x73; // Home
    case 0x4B:
        return 0x74; // PageUp
    case 0x4C:
        return 0x75; // ForwardDelete
    case 0x4D:
        return 0x77; // End
    case 0x4E:
        return 0x79; // PageDown
    case 0x4F:
        return 0x7C; // Right
    case 0x50:
        return 0x7B; // Left
    case 0x51:
        return 0x7D; // Down
    case 0x52:
        return 0x7E; // Up
    case 0xE0:
        return 0x3B; // Control
    case 0xE1:
        return 0x38; // Shift
    case 0xE2:
        return 0x3A; // Option
    case 0xE3:
        return 0x37; // Command
    case 0xE4:
        return 0x3E; // RightControl
    case 0xE5:
        return 0x3C; // RightShift
    case 0xE6:
        return 0x3D; // RightOption
    case 0xE7:
        return 0x36; // RightCommand
    default:
        return -1;
    }
}

} // namespace satellite
