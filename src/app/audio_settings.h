// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include "core/types.h"

ControllerAudioPolicy audioPolicyFromConfig();
bool controllerAudioEnabled();
bool keepDefaultAudioDevice();
bool mouseControlAllowedFromConfig();
bool keyboardControlAllowedFromConfig();
bool clipboardSyncAllowedFromConfig();
