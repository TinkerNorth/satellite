// SPDX-License-Identifier: LGPL-3.0-or-later

// Runtime-loaded libdbus-1.so.3 client wrapper for Wayland ScreenCast portal,
// Keep-Awake inhibit portals/daemons, StatusNotifierHost detection, persistent
// resident notifications, and Background portal SetStatus. Zero link-time
// dependency on libdbus-1 or GLib/GIO.
#pragma once

#include "platform/linux/screen/dl_loader.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace satellite::screen::linuxos {

// Opaque forward declarations matching libdbus-1 C ABI.
struct DBusConnection;
struct DBusMessage;

// Generously padded ABI buffers for stack-allocated libdbus structs so minor
// libdbus versions can never overrun stack storage. `name` and `message` stay
// at offsets 0 and sizeof(void*) per the frozen libdbus 1.0 ABI.
struct alignas(16) DBusErrorBuf {
    const char* name = nullptr;
    const char* message = nullptr;
    uint8_t opaque[64]{};
};

struct alignas(16) DBusIterBuf {
    uint8_t opaque[128]{};
};

inline constexpr int DBUS_BUS_SESSION_TYPE = 0;
inline constexpr int DBUS_BUS_SYSTEM_TYPE = 1;

inline constexpr int DBUS_TYPE_INVALID_CODE = 0;
inline constexpr int DBUS_TYPE_BYTE_CODE = static_cast<int>('y');
inline constexpr int DBUS_TYPE_BOOLEAN_CODE = static_cast<int>('b');
inline constexpr int DBUS_TYPE_INT32_CODE = static_cast<int>('i');
inline constexpr int DBUS_TYPE_UINT32_CODE = static_cast<int>('u');
inline constexpr int DBUS_TYPE_STRING_CODE = static_cast<int>('s');
inline constexpr int DBUS_TYPE_OBJECT_PATH_CODE = static_cast<int>('o');
inline constexpr int DBUS_TYPE_ARRAY_CODE = static_cast<int>('a');
inline constexpr int DBUS_TYPE_VARIANT_CODE = static_cast<int>('v');
inline constexpr int DBUS_TYPE_STRUCT_CODE = static_cast<int>('r');
inline constexpr int DBUS_TYPE_DICT_ENTRY_CODE = static_cast<int>('e');
inline constexpr int DBUS_TYPE_UNIX_FD_CODE = static_cast<int>('h');

inline constexpr int DBUS_MSG_METHOD_RETURN = 2;
inline constexpr int DBUS_MSG_ERROR = 3;
inline constexpr int DBUS_MSG_SIGNAL = 4;

struct DbusApi {
    using ThreadsInitFn = uint32_t (*)();
    using ErrorInitFn = void (*)(DBusErrorBuf*);
    using ErrorFreeFn = void (*)(DBusErrorBuf*);
    using ErrorIsSetFn = uint32_t (*)(const DBusErrorBuf*);
    using BusGetPrivateFn = DBusConnection* (*)(int, DBusErrorBuf*);
    using BusAddMatchFn = void (*)(DBusConnection*, const char*, DBusErrorBuf*);
    using BusRemoveMatchFn = void (*)(DBusConnection*, const char*, DBusErrorBuf*);
    using BusGetUniqueNameFn = const char* (*)(DBusConnection*);
    using ConnSetExitOnDisconnectFn = void (*)(DBusConnection*, uint32_t);
    using ConnCloseFn = void (*)(DBusConnection*);
    using ConnUnrefFn = void (*)(DBusConnection*);
    using ConnFlushFn = void (*)(DBusConnection*);
    using ConnSendWithReplyAndBlockFn = DBusMessage* (*)(DBusConnection*, DBusMessage*, int,
                                                         DBusErrorBuf*);
    using ConnReadWriteFn = uint32_t (*)(DBusConnection*, int);
    using ConnPopMessageFn = DBusMessage* (*)(DBusConnection*);
    using MsgNewMethodCallFn = DBusMessage* (*)(const char*, const char*, const char*, const char*);
    using MsgUnrefFn = void (*)(DBusMessage*);
    using MsgGetTypeFn = int (*)(DBusMessage*);
    using MsgIsSignalFn = uint32_t (*)(DBusMessage*, const char*, const char*);
    using MsgGetPathFn = const char* (*)(DBusMessage*);
    using MsgIterInitAppendFn = void (*)(DBusMessage*, DBusIterBuf*);
    using MsgIterAppendBasicFn = uint32_t (*)(DBusIterBuf*, int, const void*);
    using MsgIterOpenContainerFn = uint32_t (*)(DBusIterBuf*, int, const char*, DBusIterBuf*);
    using MsgIterCloseContainerFn = uint32_t (*)(DBusIterBuf*, DBusIterBuf*);
    using MsgIterInitFn = uint32_t (*)(DBusMessage*, DBusIterBuf*);
    using MsgIterGetArgTypeFn = int (*)(DBusIterBuf*);
    using MsgIterGetBasicFn = void (*)(DBusIterBuf*, void*);
    using MsgIterNextFn = uint32_t (*)(DBusIterBuf*);
    using MsgIterRecurseFn = void (*)(DBusIterBuf*, DBusIterBuf*);

    ThreadsInitFn threadsInitDefault = nullptr;
    ErrorInitFn errorInit = nullptr;
    ErrorFreeFn errorFree = nullptr;
    ErrorIsSetFn errorIsSet = nullptr;
    BusGetPrivateFn busGetPrivate = nullptr;
    BusAddMatchFn busAddMatch = nullptr;
    BusRemoveMatchFn busRemoveMatch = nullptr;
    BusGetUniqueNameFn busGetUniqueName = nullptr;
    ConnSetExitOnDisconnectFn connSetExitOnDisconnect = nullptr;
    ConnCloseFn connClose = nullptr;
    ConnUnrefFn connUnref = nullptr;
    ConnFlushFn connFlush = nullptr;
    ConnSendWithReplyAndBlockFn connSendWithReplyAndBlock = nullptr;
    ConnReadWriteFn connReadWrite = nullptr;
    ConnPopMessageFn connPopMessage = nullptr;
    MsgNewMethodCallFn msgNewMethodCall = nullptr;
    MsgUnrefFn msgUnref = nullptr;
    MsgGetTypeFn msgGetType = nullptr;
    MsgIsSignalFn msgIsSignal = nullptr;
    MsgGetPathFn msgGetPath = nullptr;
    MsgIterInitAppendFn msgIterInitAppend = nullptr;
    MsgIterAppendBasicFn msgIterAppendBasic = nullptr;
    MsgIterOpenContainerFn msgIterOpenContainer = nullptr;
    MsgIterCloseContainerFn msgIterCloseContainer = nullptr;
    MsgIterInitFn msgIterInit = nullptr;
    MsgIterGetArgTypeFn msgIterGetArgType = nullptr;
    MsgIterGetBasicFn msgIterGetBasic = nullptr;
    MsgIterNextFn msgIterNext = nullptr;
    MsgIterRecurseFn msgIterRecurse = nullptr;

    DynamicLibrary lib;

    bool load();
    bool loaded() const noexcept { return lib.isOpen() && busGetPrivate != nullptr; }
};

// Move-only handle for a DBusMessage.
class DbusMessageHandle {
  public:
    DbusMessageHandle() = default;
    DbusMessageHandle(const DbusApi* api, DBusMessage* msg) noexcept : api_(api), msg_(msg) {}
    ~DbusMessageHandle() { reset(); }
    DbusMessageHandle(const DbusMessageHandle&) = delete;
    DbusMessageHandle& operator=(const DbusMessageHandle&) = delete;
    DbusMessageHandle(DbusMessageHandle&& o) noexcept
        : api_(o.api_), msg_(std::exchange(o.msg_, nullptr)) {}
    DbusMessageHandle& operator=(DbusMessageHandle&& o) noexcept {
        if (this != &o) {
            reset();
            api_ = o.api_;
            msg_ = std::exchange(o.msg_, nullptr);
        }
        return *this;
    }

    void reset() noexcept {
        if (msg_ != nullptr && api_ != nullptr && api_->msgUnref != nullptr) {
            api_->msgUnref(msg_);
        }
        msg_ = nullptr;
    }

    DBusMessage* get() const noexcept { return msg_; }
    explicit operator bool() const noexcept { return msg_ != nullptr; }

  private:
    const DbusApi* api_ = nullptr;
    DBusMessage* msg_ = nullptr;
};

// Private D-Bus connection (closed & unreffed on destruction; exit-on-disconnect
// disabled so a bus restart never terminates Satellite).
class DbusPrivateConnection {
  public:
    DbusPrivateConnection() = default;
    ~DbusPrivateConnection() { close(); }
    DbusPrivateConnection(const DbusPrivateConnection&) = delete;
    DbusPrivateConnection& operator=(const DbusPrivateConnection&) = delete;
    DbusPrivateConnection(DbusPrivateConnection&& o) noexcept
        : api_(std::move(o.api_)), conn_(std::exchange(o.conn_, nullptr)) {}
    DbusPrivateConnection& operator=(DbusPrivateConnection&& o) noexcept {
        if (this != &o) {
            close();
            api_ = std::move(o.api_);
            conn_ = std::exchange(o.conn_, nullptr);
        }
        return *this;
    }

    bool connect(int busType);
    void close() noexcept;

    bool connected() const noexcept { return conn_ != nullptr && api_.loaded(); }
    const DbusApi& api() const noexcept { return api_; }
    DBusConnection* raw() const noexcept { return conn_; }

    std::string uniqueName() const;
    std::string sanitizedSenderName() const;

    bool addMatch(const char* rule) const;
    void removeMatch(const char* rule) const;

    DbusMessageHandle call(DBusMessage* request, int timeoutMs = 5000) const;

    // Convenience queries.
    bool nameHasOwner(const char* busName) const;
    std::optional<bool> getBoolProperty(const char* dest, const char* path, const char* iface,
                                        const char* property) const;
    std::optional<uint32_t> getUint32Property(const char* dest, const char* path, const char* iface,
                                              const char* property) const;

  private:
    DbusApi api_;
    DBusConnection* conn_ = nullptr;
};

// Typed helpers for appending/reading D-Bus string and object-path values
// without implicit multi-level pointer conversions to void*.
inline bool dbusAppendString(const DbusApi& api, DBusIterBuf& iter, int typeCode,
                             const char* value) noexcept {
    return api.msgIterAppendBasic(&iter, typeCode, static_cast<const void*>(&value)) != 0U;
}

inline const char* dbusReadString(const DbusApi& api, DBusIterBuf& iter) noexcept {
    const char* value = nullptr;
    api.msgIterGetBasic(&iter, static_cast<void*>(&value));
    return value;
}

// Dict/variant builders for a{sv} options dictionaries.
bool dbusAppendDictString(const DbusApi& api, DBusIterBuf& dictIter, const char* key,
                          const char* value);
bool dbusAppendDictUint32(const DbusApi& api, DBusIterBuf& dictIter, const char* key,
                          uint32_t value);
bool dbusAppendDictBool(const DbusApi& api, DBusIterBuf& dictIter, const char* key, bool value);
bool dbusAppendDictByte(const DbusApi& api, DBusIterBuf& dictIter, const char* key, uint8_t value);

// Pure helper: converts a D-Bus unique name like ":1.42" to "1_42" for
// xdg-desktop-portal request/session object paths.
std::string sanitizeDbusSenderName(std::string_view uniqueName);

} // namespace satellite::screen::linuxos
