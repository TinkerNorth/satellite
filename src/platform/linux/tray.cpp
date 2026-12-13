// SPDX-License-Identifier: LGPL-3.0-or-later
// Caveat: on vanilla GNOME (no AppIndicator extension) the indicator is created
// and "active" on D-Bus but no shell renders it, with no runtime way to detect that.
#include "tray.h"

#ifdef SATELLITE_HAS_TRAY

#include "config.h"
#include "core/checked_io.h"
#include "core/session_service.h"
#include "core/update_service.h"
#include "net/pairing.h"
#include "net/pairing_service.h"
#include "tray_indicator.h"

#include <glib-unix.h>
#include <gtk/gtk.h>
#include <libayatana-appindicator/app-indicator.h>
#ifdef SATELLITE_HAS_LIBNOTIFY
#include <libnotify/notify.h>
#endif

#include <sys/stat.h>

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

static AppIndicator* g_indicator = nullptr;
static GtkWidget* g_updateItem = nullptr;
static GtkWidget* g_mouseControlItem = nullptr;
static guint g_pollSourceId = 0;
static bool g_syncingMouseItem = false;
static bool g_lastAllowMouse = true;

// GTK's cast macros go through void*; this is the same run-time checked cast,
// typed at both ends.
template <typename To, typename From> To* gobjectCast(From* object, GType type) {
    return reinterpret_cast<To*>(
        g_type_check_instance_cast(reinterpret_cast<GTypeInstance*>(object), type));
}

static UpdateState g_lastUpdateState = UpdateState::Idle;
static std::string g_lastUpdateVersion;

// xdg-open runs without a shell and without being waited for; GLib reaps it.
// A spawn failure is the only one this side can see.
static void openLocalUrl(const char* path) {
    std::string url = "http://localhost:" + std::to_string(g_configStore->current()->webPort);
    url += path;
    std::string program = "xdg-open";
    gchar* argv[] = {program.data(), url.data(), nullptr};
    const auto flags = static_cast<GSpawnFlags>(static_cast<unsigned>(G_SPAWN_SEARCH_PATH) |
                                                static_cast<unsigned>(G_SPAWN_STDOUT_TO_DEV_NULL) |
                                                static_cast<unsigned>(G_SPAWN_STDERR_TO_DEV_NULL));
    GError* error = nullptr;
    if (g_spawn_async(nullptr, argv, nullptr, flags, nullptr, nullptr, nullptr, &error) == FALSE) {
        satellite::io::stderrWritten(
            std::fprintf(stderr, "satellite: tray failed to spawn xdg-open for %s: %s\n",
                         path[0] != '\0' ? path : "/", error != nullptr ? error->message : ""));
        g_clear_error(&error);
    }
}

static void onOpenUI(GtkMenuItem*, gpointer) { openLocalUrl(""); }

static void onSupportDish(GtkMenuItem*, gpointer) { openLocalUrl("/support"); }

static void onToggleMouseControl(GtkCheckMenuItem* item, gpointer data) {
    if (g_syncingMouseItem) return;
    const bool allow = gtk_check_menu_item_get_active(item) != FALSE;
    g_lastAllowMouse = allow;
    g_configStore->update([allow](Config& cfg) {
        cfg.allowMouseControl = allow;
        return true;
    });
    auto* const sessions = static_cast<SessionService*>(data);
    if (sessions != nullptr) sessions->notifyMousePolicyChanged();
    logMsg(LogLevel::INFO, "tray",
           std::string("Allow mouse control set to ") + (allow ? "on" : "off"));
}

// `data` is the UpdateService addTrayIcon was given, which outlives the loop.
static void onUpdateClick(GtkMenuItem*, gpointer data) {
    auto* const updates = static_cast<UpdateService*>(data);
    const UpdateStatusSnapshot s = updates->snapshot();
    if (s.state == UpdateState::Downloaded && s.info.available) {
        updates->requestInstall();
    } else if (s.state == UpdateState::UpdateAvailable && s.info.available &&
               s.info.installMethod == InstallMethod::SelfInstall) {
        updates->requestDownload();
    } else {
        updates->requestCheck(/*userInitiated=*/true);
    }
    openLocalUrl("/settings");
}

// main stops the servers once the loop has returned.
static void onQuit(GtkMenuItem*, gpointer) { gtk_main_quit(); }

static gboolean pollMenuState(gpointer data) {
    const auto* const updates = static_cast<const UpdateService*>(data);
    if (g_mouseControlItem != nullptr) {
        const bool allow = g_configStore->allowMouseControl();
        if (allow != g_lastAllowMouse) {
            g_lastAllowMouse = allow;
            g_syncingMouseItem = true;
            gtk_check_menu_item_set_active(
                gobjectCast<GtkCheckMenuItem>(g_mouseControlItem, GTK_TYPE_CHECK_MENU_ITEM),
                static_cast<gboolean>(allow));
            g_syncingMouseItem = false;
        }
    }
    if (g_updateItem != nullptr) {
        const UpdateStatusSnapshot s = updates->snapshot();
        if (s.state != g_lastUpdateState || s.info.version != g_lastUpdateVersion) {
            std::string label;
            bool enabled = true;
            if (s.state == UpdateState::Downloaded && s.info.available) {
                label = "Install Update " + s.info.version;
            } else if (s.state == UpdateState::UpdateAvailable && s.info.available) {
                label = "Download Update " + s.info.version + "\xE2\x80\xA6";
            } else if (s.state == UpdateState::Downloading || s.state == UpdateState::Verifying) {
                label = "Downloading update\xE2\x80\xA6";
                enabled = false;
            } else if (s.state == UpdateState::Checking) {
                label = "Checking for updates\xE2\x80\xA6";
                enabled = false;
            } else {
                label = "Check for Updates\xE2\x80\xA6";
            }
            gtk_menu_item_set_label(gobjectCast<GtkMenuItem>(g_updateItem, GTK_TYPE_MENU_ITEM),
                                    label.c_str());
            gtk_widget_set_sensitive(g_updateItem, static_cast<gboolean>(enabled));
            g_lastUpdateState = s.state;
            g_lastUpdateVersion = s.info.version;
        }
    }
    return G_SOURCE_CONTINUE;
}

// Prefer bundled symbolic monochrome SVG (recoloured by GNOME Shell / KDE
// Plasma panels per Freedesktop Icon Naming Spec), falling back to web/icon.png
// and finally the themed "input-gaming" icon.
static void applyIcon(AppIndicator* ind) {
    if (!g_webDir.empty()) {
        struct stat st;
        const std::string symbolicFile = g_webDir + "/dish-satellite-symbolic.svg";
        if (stat(symbolicFile.c_str(), &st) == 0) {
            app_indicator_set_icon_theme_path(ind, g_webDir.c_str());
            app_indicator_set_icon_full(ind, "dish-satellite-symbolic", APP_TITLE);
            return;
        }
        const std::string iconFile = g_webDir + "/icon.png";
        if (stat(iconFile.c_str(), &st) == 0) {
            // app-indicator resolves names within the theme path, so point it at
            // <dir> and ask for "icon" (no extension).
            app_indicator_set_icon_theme_path(ind, g_webDir.c_str());
            app_indicator_set_icon_full(ind, "icon", APP_TITLE);
            return;
        }
    }
    app_indicator_set_icon_full(ind, "input-gaming", APP_TITLE);
}

#ifdef SATELLITE_HAS_LIBNOTIFY
static void onPairAccept(NotifyNotification*, char* /*action*/, gpointer user_data) {
    const char* id = static_cast<const char*>(user_data);
    if (id != nullptr) confirmPairing(id);
}

static void onPairDecline(NotifyNotification*, char* /*action*/, gpointer user_data) {
    const char* id = static_cast<const char*>(user_data);
    if (id != nullptr) declinePairing(id);
}

static void onPairClosed(NotifyNotification* n, gpointer) { g_object_unref(n); }

// Shows the dish's PIN so the operator confirms it matches the device; that
// visual match is the auth.
static gboolean showPairPromptIdle(gpointer data) {
    std::unique_ptr<std::string> deviceId(static_cast<std::string*>(data));
    std::string name, ip, pin;
    int secs = 0;
    if (!pairRequestSnapshot(*deviceId, name, ip, pin, secs)) return G_SOURCE_REMOVE;

    const std::string body = (name.empty() ? std::string("A device") : name) + " (" + ip +
                             ") wants to pair.\nPIN on the device: " + pin +
                             "\nConfirm it matches the device, then choose Accept or Decline.";
    NotifyNotification* n =
        notify_notification_new("Pairing request", body.c_str(), "input-gaming");
    notify_notification_set_timeout(n, NOTIFY_EXPIRES_NEVER);
    // The action user_data must outlive the notification: g_strdup + g_free.
    notify_notification_add_action(n, "accept", "Accept", onPairAccept, g_strdup(deviceId->c_str()),
                                   g_free);
    notify_notification_add_action(n, "decline", "Decline", onPairDecline,
                                   g_strdup(deviceId->c_str()), g_free);
    g_signal_connect(n, "closed", G_CALLBACK(onPairClosed), nullptr);
    notify_notification_show(n, nullptr);
    return G_SOURCE_REMOVE;
}

void notifyPairRequestLinux(const std::string& deviceId) {
    // Marshal onto the GTK main loop: libnotify/GLib isn't thread-safe off it,
    // and the listener fires on the HTTP thread.
    g_idle_add(showPairPromptIdle, new std::string(deviceId));
}
#else
void notifyPairRequestLinux(const std::string&) {}
#endif

bool addTrayIcon(UpdateService& updates, SessionService& sessions) {
    if (getenv("DISPLAY") == nullptr && getenv("WAYLAND_DISPLAY") == nullptr) { return false; }
    int argc = 0;
    char** argv = nullptr;
    if (gtk_init_check(&argc, &argv) == 0) return false;
#ifdef SATELLITE_HAS_LIBNOTIFY
    notify_init(APP_TITLE);
#endif

    g_indicator = newStatusIndicator("satellite", "input-gaming");
    if (g_indicator == nullptr) return false;
    app_indicator_set_status(g_indicator, APP_INDICATOR_STATUS_ACTIVE);
    app_indicator_set_title(g_indicator, APP_TITLE);
    applyIcon(g_indicator);

    GtkWidget* menu = gtk_menu_new();
    GtkMenuShell* shell = gobjectCast<GtkMenuShell>(menu, GTK_TYPE_MENU_SHELL);

    GtkWidget* openItem = gtk_menu_item_new_with_label("Open Web UI");
    g_signal_connect(openItem, "activate", G_CALLBACK(onOpenUI), nullptr);
    gtk_menu_shell_append(shell, openItem);

    g_mouseControlItem = gtk_check_menu_item_new_with_label("Allow mouse control");
    g_lastAllowMouse = g_configStore->allowMouseControl();
    g_syncingMouseItem = true;
    gtk_check_menu_item_set_active(
        gobjectCast<GtkCheckMenuItem>(g_mouseControlItem, GTK_TYPE_CHECK_MENU_ITEM),
        static_cast<gboolean>(g_lastAllowMouse));
    g_syncingMouseItem = false;
    g_signal_connect(g_mouseControlItem, "toggled", G_CALLBACK(onToggleMouseControl), &sessions);
    gtk_menu_shell_append(shell, g_mouseControlItem);

    gtk_menu_shell_append(shell, gtk_separator_menu_item_new());

    // Label kept current by pollMenuState().
    g_updateItem = gtk_menu_item_new_with_label("Check for Updates\xE2\x80\xA6");
    g_signal_connect(g_updateItem, "activate", G_CALLBACK(onUpdateClick), &updates);
    gtk_menu_shell_append(shell, g_updateItem);

    gtk_menu_shell_append(shell, gtk_separator_menu_item_new());

    GtkWidget* supportItem = gtk_menu_item_new_with_label("Support Dish");
    g_signal_connect(supportItem, "activate", G_CALLBACK(onSupportDish), nullptr);
    gtk_menu_shell_append(shell, supportItem);

    gtk_menu_shell_append(shell, gtk_separator_menu_item_new());

    GtkWidget* quitItem = gtk_menu_item_new_with_label("Quit");
    g_signal_connect(quitItem, "activate", G_CALLBACK(onQuit), nullptr);
    gtk_menu_shell_append(shell, quitItem);

    gtk_widget_show_all(menu);
    app_indicator_set_menu(g_indicator, gobjectCast<GtkMenu>(menu, GTK_TYPE_MENU));

    g_pollSourceId = g_timeout_add(500, pollMenuState, &updates);
    return true;
}

void removeTrayIcon() {
    if (g_pollSourceId != 0) {
        g_source_remove(g_pollSourceId);
        g_pollSourceId = 0;
    }
    if (g_indicator != nullptr) {
        app_indicator_set_status(g_indicator, APP_INDICATOR_STATUS_PASSIVE);
        g_object_unref(g_indicator); // takes a gpointer: no cast to make
        g_indicator = nullptr;
    }
    g_updateItem = nullptr;
    g_mouseControlItem = nullptr;
#ifdef SATELLITE_HAS_LIBNOTIFY
    notify_uninit();
#endif
}

#else // SATELLITE_HAS_TRAY

bool addTrayIcon(UpdateService&, SessionService&) { return false; }
void removeTrayIcon() {}
void notifyPairRequestLinux(const std::string&) {}

#endif // SATELLITE_HAS_TRAY
