// SPDX-License-Identifier: LGPL-3.0-or-later
#include "app/audio_settings.h"

#include "app/app_state.h"

ControllerAudioPolicy audioPolicyFromConfig() {
    return g_configStore ? g_configStore->audioPolicy() : ControllerAudioPolicy{};
}

bool controllerAudioEnabled() { return g_configStore->current()->controllerAudio; }

bool keepDefaultAudioDevice() { return g_configStore->current()->controllerAudioKeepDefaultDevice; }

bool mouseControlAllowedFromConfig() {
    return g_configStore ? g_configStore->allowMouseControl() : false;
}

bool keyboardControlAllowedFromConfig() {
    return g_configStore ? g_configStore->allowKeyboardControl() : false;
}

bool clipboardSyncAllowedFromConfig() {
    return g_configStore ? g_configStore->allowClipboardSync() : false;
}
