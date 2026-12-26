// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

namespace satellite::screen {

// Holds the display and the PC awake while a picture is shown.
class IKeepAwakePort {
  public:
    virtual ~IKeepAwakePort() = default;
    virtual void hold(bool awake) = 0;
};

} // namespace satellite::screen
