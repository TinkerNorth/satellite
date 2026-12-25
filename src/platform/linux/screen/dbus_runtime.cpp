// SPDX-License-Identifier: LGPL-3.0-or-later
#include "platform/linux/screen/dbus_runtime.h"

#include <array>
#include <mutex>

namespace satellite::screen::linuxos {

namespace {

constexpr std::array<const char*, 2> DBUS_SONAMES = {"libdbus-1.so.3", "libdbus-1.so"};

struct DbusErrorGuard {
    const DbusApi& api;
    DBusErrorBuf err{};
    explicit DbusErrorGuard(const DbusApi& a) noexcept : api(a) {
        if (api.errorInit != nullptr) api.errorInit(&err);
    }
    ~DbusErrorGuard() {
        if (api.errorFree != nullptr) api.errorFree(&err);
    }
    DbusErrorGuard(const DbusErrorGuard&) = delete;
    DbusErrorGuard& operator=(const DbusErrorGuard&) = delete;
    bool isSet() const noexcept { return api.errorIsSet != nullptr && api.errorIsSet(&err) != 0U; }
};

bool openDictVariantEntry(const DbusApi& api, DBusIterBuf& dictIter, const char* key,
                          const char* sig, DBusIterBuf& entry, DBusIterBuf& variant) {
    if (api.msgIterOpenContainer(&dictIter, DBUS_TYPE_DICT_ENTRY_CODE, nullptr, &entry) == 0U) {
        return false;
    }
    if (!dbusAppendString(api, entry, DBUS_TYPE_STRING_CODE, key)) {
        api.msgIterCloseContainer(&dictIter, &entry);
        return false;
    }
    if (api.msgIterOpenContainer(&entry, DBUS_TYPE_VARIANT_CODE, sig, &variant) == 0U) {
        api.msgIterCloseContainer(&dictIter, &entry);
        return false;
    }
    return true;
}

bool closeDictVariantEntry(const DbusApi& api, DBusIterBuf& dictIter, DBusIterBuf& entry,
                           DBusIterBuf& variant) {
    const bool vOk = api.msgIterCloseContainer(&entry, &variant) != 0U;
    const bool eOk = api.msgIterCloseContainer(&dictIter, &entry) != 0U;
    return vOk && eOk;
}

} // namespace

bool DbusApi::load() {
    if (loaded()) return true;
    if (!lib.openFirst(DBUS_SONAMES, /*noDelete=*/true)) return false;
    threadsInitDefault = lib.loadOptional<ThreadsInitFn>("dbus_threads_init_default");
    const bool ok =
        lib.load("dbus_error_init", errorInit) && lib.load("dbus_error_free", errorFree) &&
        lib.load("dbus_error_is_set", errorIsSet) &&
        lib.load("dbus_bus_get_private", busGetPrivate) &&
        lib.load("dbus_bus_add_match", busAddMatch) &&
        lib.load("dbus_bus_remove_match", busRemoveMatch) &&
        lib.load("dbus_bus_get_unique_name", busGetUniqueName) &&
        lib.load("dbus_connection_set_exit_on_disconnect", connSetExitOnDisconnect) &&
        lib.load("dbus_connection_close", connClose) &&
        lib.load("dbus_connection_unref", connUnref) &&
        lib.load("dbus_connection_flush", connFlush) &&
        lib.load("dbus_connection_send_with_reply_and_block", connSendWithReplyAndBlock) &&
        lib.load("dbus_connection_read_write", connReadWrite) &&
        lib.load("dbus_connection_pop_message", connPopMessage) &&
        lib.load("dbus_message_new_method_call", msgNewMethodCall) &&
        lib.load("dbus_message_unref", msgUnref) && lib.load("dbus_message_get_type", msgGetType) &&
        lib.load("dbus_message_is_signal", msgIsSignal) &&
        lib.load("dbus_message_get_path", msgGetPath) &&
        lib.load("dbus_message_iter_init_append", msgIterInitAppend) &&
        lib.load("dbus_message_iter_append_basic", msgIterAppendBasic) &&
        lib.load("dbus_message_iter_open_container", msgIterOpenContainer) &&
        lib.load("dbus_message_iter_close_container", msgIterCloseContainer) &&
        lib.load("dbus_message_iter_init", msgIterInit) &&
        lib.load("dbus_message_iter_get_arg_type", msgIterGetArgType) &&
        lib.load("dbus_message_iter_get_basic", msgIterGetBasic) &&
        lib.load("dbus_message_iter_next", msgIterNext) &&
        lib.load("dbus_message_iter_recurse", msgIterRecurse);
    if (!ok) {
        lib.close();
        return false;
    }
    if (threadsInitDefault != nullptr) {
        static std::once_flag initOnce;
        std::call_once(initOnce, [fn = threadsInitDefault] { fn(); });
    }
    return true;
}

bool DbusPrivateConnection::connect(int busType) {
    close();
    if (!api_.load()) return false;
    DbusErrorGuard err(api_);
    conn_ = api_.busGetPrivate(busType, &err.err);
    if (conn_ == nullptr || err.isSet()) {
        if (conn_ != nullptr) {
            api_.connClose(conn_);
            api_.connUnref(conn_);
            conn_ = nullptr;
        }
        return false;
    }
    api_.connSetExitOnDisconnect(conn_, 0U);
    return true;
}

void DbusPrivateConnection::close() noexcept {
    if (conn_ != nullptr && api_.loaded()) {
        api_.connClose(conn_);
        api_.connUnref(conn_);
        conn_ = nullptr;
    }
}

std::string DbusPrivateConnection::uniqueName() const {
    if (!connected()) return {};
    const char* const raw = api_.busGetUniqueName(conn_);
    return raw != nullptr ? std::string(raw) : std::string();
}

std::string DbusPrivateConnection::sanitizedSenderName() const {
    return sanitizeDbusSenderName(uniqueName());
}

bool DbusPrivateConnection::addMatch(const char* rule) const {
    if (!connected() || rule == nullptr) return false;
    DbusErrorGuard err(api_);
    api_.busAddMatch(conn_, rule, &err.err);
    api_.connFlush(conn_);
    return !err.isSet();
}

void DbusPrivateConnection::removeMatch(const char* rule) const {
    if (!connected() || rule == nullptr) return;
    DbusErrorGuard err(api_);
    api_.busRemoveMatch(conn_, rule, &err.err);
    api_.connFlush(conn_);
}

DbusMessageHandle DbusPrivateConnection::call(DBusMessage* request, int timeoutMs) const {
    if (!connected() || request == nullptr) return {};
    DbusErrorGuard err(api_);
    DBusMessage* const reply = api_.connSendWithReplyAndBlock(conn_, request, timeoutMs, &err.err);
    if (reply == nullptr || err.isSet()) {
        if (reply != nullptr) api_.msgUnref(reply);
        return {};
    }
    if (api_.msgGetType(reply) == DBUS_MSG_ERROR) {
        api_.msgUnref(reply);
        return {};
    }
    return {&api_, reply};
}

bool DbusPrivateConnection::nameHasOwner(const char* busName) const {
    if (!connected() || busName == nullptr) return false;
    const DbusMessageHandle req(
        &api_, api_.msgNewMethodCall("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                     "org.freedesktop.DBus", "NameHasOwner"));
    if (!req) return false;
    DBusIterBuf iter{};
    api_.msgIterInitAppend(req.get(), &iter);
    if (!dbusAppendString(api_, iter, DBUS_TYPE_STRING_CODE, busName)) return false;
    const DbusMessageHandle reply = call(req.get(), 2000);
    if (!reply) return false;
    DBusIterBuf riter{};
    if (api_.msgIterInit(reply.get(), &riter) == 0U) return false;
    if (api_.msgIterGetArgType(&riter) != DBUS_TYPE_BOOLEAN_CODE) return false;
    uint32_t owned = 0;
    api_.msgIterGetBasic(&riter, &owned);
    return owned != 0U;
}

std::optional<bool> DbusPrivateConnection::getBoolProperty(const char* dest, const char* path,
                                                           const char* iface,
                                                           const char* property) const {
    if (!connected() || dest == nullptr || path == nullptr || iface == nullptr ||
        property == nullptr) {
        return std::nullopt;
    }
    const DbusMessageHandle req(
        &api_, api_.msgNewMethodCall(dest, path, "org.freedesktop.DBus.Properties", "Get"));
    if (!req) return std::nullopt;
    DBusIterBuf iter{};
    api_.msgIterInitAppend(req.get(), &iter);
    if (!dbusAppendString(api_, iter, DBUS_TYPE_STRING_CODE, iface) ||
        !dbusAppendString(api_, iter, DBUS_TYPE_STRING_CODE, property)) {
        return std::nullopt;
    }
    const DbusMessageHandle reply = call(req.get(), 2000);
    if (!reply) return std::nullopt;
    DBusIterBuf riter{};
    if (api_.msgIterInit(reply.get(), &riter) == 0U ||
        api_.msgIterGetArgType(&riter) != DBUS_TYPE_VARIANT_CODE) {
        return std::nullopt;
    }
    DBusIterBuf sub{};
    api_.msgIterRecurse(&riter, &sub);
    if (api_.msgIterGetArgType(&sub) != DBUS_TYPE_BOOLEAN_CODE) return std::nullopt;
    uint32_t value = 0;
    api_.msgIterGetBasic(&sub, &value);
    return value != 0U;
}

std::optional<uint32_t> DbusPrivateConnection::getUint32Property(const char* dest, const char* path,
                                                                 const char* iface,
                                                                 const char* property) const {
    if (!connected() || dest == nullptr || path == nullptr || iface == nullptr ||
        property == nullptr) {
        return std::nullopt;
    }
    const DbusMessageHandle req(
        &api_, api_.msgNewMethodCall(dest, path, "org.freedesktop.DBus.Properties", "Get"));
    if (!req) return std::nullopt;
    DBusIterBuf iter{};
    api_.msgIterInitAppend(req.get(), &iter);
    if (!dbusAppendString(api_, iter, DBUS_TYPE_STRING_CODE, iface) ||
        !dbusAppendString(api_, iter, DBUS_TYPE_STRING_CODE, property)) {
        return std::nullopt;
    }
    const DbusMessageHandle reply = call(req.get(), 2000);
    if (!reply) return std::nullopt;
    DBusIterBuf riter{};
    if (api_.msgIterInit(reply.get(), &riter) == 0U ||
        api_.msgIterGetArgType(&riter) != DBUS_TYPE_VARIANT_CODE) {
        return std::nullopt;
    }
    DBusIterBuf sub{};
    api_.msgIterRecurse(&riter, &sub);
    if (api_.msgIterGetArgType(&sub) != DBUS_TYPE_UINT32_CODE) return std::nullopt;
    uint32_t value = 0;
    api_.msgIterGetBasic(&sub, &value);
    return value;
}

bool dbusAppendDictString(const DbusApi& api, DBusIterBuf& dictIter, const char* key,
                          const char* value) {
    DBusIterBuf entry{};
    DBusIterBuf variant{};
    if (!openDictVariantEntry(api, dictIter, key, "s", entry, variant)) return false;
    const bool ok = dbusAppendString(api, variant, DBUS_TYPE_STRING_CODE, value);
    return closeDictVariantEntry(api, dictIter, entry, variant) && ok;
}

bool dbusAppendDictUint32(const DbusApi& api, DBusIterBuf& dictIter, const char* key,
                          uint32_t value) {
    DBusIterBuf entry{};
    DBusIterBuf variant{};
    if (!openDictVariantEntry(api, dictIter, key, "u", entry, variant)) return false;
    const bool ok = api.msgIterAppendBasic(&variant, DBUS_TYPE_UINT32_CODE, &value) != 0U;
    return closeDictVariantEntry(api, dictIter, entry, variant) && ok;
}

bool dbusAppendDictBool(const DbusApi& api, DBusIterBuf& dictIter, const char* key, bool value) {
    DBusIterBuf entry{};
    DBusIterBuf variant{};
    if (!openDictVariantEntry(api, dictIter, key, "b", entry, variant)) return false;
    const uint32_t raw = value ? 1U : 0U;
    const bool ok = api.msgIterAppendBasic(&variant, DBUS_TYPE_BOOLEAN_CODE, &raw) != 0U;
    return closeDictVariantEntry(api, dictIter, entry, variant) && ok;
}

bool dbusAppendDictByte(const DbusApi& api, DBusIterBuf& dictIter, const char* key, uint8_t value) {
    DBusIterBuf entry{};
    DBusIterBuf variant{};
    if (!openDictVariantEntry(api, dictIter, key, "y", entry, variant)) return false;
    const bool ok = api.msgIterAppendBasic(&variant, DBUS_TYPE_BYTE_CODE, &value) != 0U;
    return closeDictVariantEntry(api, dictIter, entry, variant) && ok;
}

std::string sanitizeDbusSenderName(std::string_view uniqueName) {
    std::string out;
    out.reserve(uniqueName.size());
    for (size_t i = 0; i < uniqueName.size(); i++) {
        const char ch = uniqueName[i];
        if (i == 0 && ch == ':') continue;
        out.push_back(ch == '.' ? '_' : ch);
    }
    return out;
}

} // namespace satellite::screen::linuxos
