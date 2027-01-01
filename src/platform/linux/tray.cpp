// SPDX-License-Identifier: LGPL-3.0-or-later
// Caveat: on vanilla GNOME (no AppIndicator extension) the indicator is created
// and "active" on D-Bus but no shell renders it, with no runtime way to detect that.
#include "tray.h"

#ifdef SATELLITE_HAS_TRAY

#include "app/runtime_host.h"
#include "app/tray_screen.h"
#include "core/config_effects.h"
#include "config.h"
#include "core/checked_io.h"
#include "core/session_service.h"
#include "core/tray_status.h"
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

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#ifdef SATELLITE_HAS_LIBNOTIFY
#include <unordered_map>
#include <unordered_set>
#endif

struct TrayContext {
    UpdateService* updates = nullptr;
    SessionService* sessions = nullptr;
    satellite::ConfigEffects* effects = nullptr;
    std::unique_ptr<satellite::tray::TrayScreen> screen;
};

static TrayContext g_trayCtx{};
static AppIndicator* g_indicator = nullptr;
static GtkWidget* g_menu = nullptr;
static GtkWidget* g_statusItem = nullptr;
// What cannot be read of Satellite's own files, what a device shows and what one plays, optional
// display restore, and the item that ends both; hidden while nothing is.
static std::array<GtkWidget*, 3> g_screenRows{};
static GtkWidget* g_activeStreamsItem = nullptr;
static GtkWidget* g_castRootItem = nullptr;
static GtkWidget* g_toggleCastOverlayItem = nullptr;
static std::vector<std::string> g_lastCastSig;
static GtkWidget* g_restoreDisplaysItem = nullptr;
static GtkWidget* g_stopScreenItem = nullptr;
static GtkWidget* g_updateItem = nullptr;
static GtkWidget* g_mouseControlItem = nullptr;
static GtkWidget* g_screenItem = nullptr;
static GtkWidget* g_autoStartItem = nullptr;
static guint g_pollSourceId = 0;
static std::atomic<bool> g_trayActive{false};
static std::atomic<bool> g_trayRefreshPending{false};
static bool g_syncingMouseItem = false;
static bool g_syncingScreenItem = false;
static bool g_syncingAutoStartItem = false;
static bool g_lastAllowMouse = false;
static bool g_lastAllowScreen = false;
static bool g_lastAutoStart = false;
static bool g_lastAttention = false;
static std::string g_lastStatusLine;
static std::string g_lastTooltip;
static std::vector<GtkWidget*> g_pairMenuItems;
static std::vector<std::string> g_lastPairSig;

// GTK's cast macros go through void*; this is the same run-time checked cast,
// typed at both ends.
template <typename To, typename From> To* gobjectCast(From* object, GType type) {
    return reinterpret_cast<To*>(
        g_type_check_instance_cast(reinterpret_cast<GTypeInstance*>(object), type));
}

static UpdateState g_lastUpdateState = UpdateState::Idle;
static std::string g_lastUpdateVersion;

#ifdef SATELLITE_HAS_LIBNOTIFY
struct ActivePairNotif {
    NotifyNotification* notif = nullptr;
    gulong closedHandlerId = 0;
};

static std::unordered_map<std::string, ActivePairNotif> g_activePairNotifs;

static void closePairNotificationById(const std::string& deviceId) {
    const auto it = g_activePairNotifs.find(deviceId);
    if (it == g_activePairNotifs.end()) return;
    const ActivePairNotif entry = it->second;
    g_activePairNotifs.erase(it);
    if (entry.notif == nullptr) return;
    if (entry.closedHandlerId != 0) {
        g_signal_handler_disconnect(entry.notif, entry.closedHandlerId);
    }
    GError* err = nullptr;
    if (notify_notification_close(entry.notif, &err) == FALSE) { g_clear_error(&err); }
    g_object_unref(entry.notif);
}

static void closeStalePairNotifications(const std::vector<PairRequestView>& pending) {
    if (g_activePairNotifs.empty()) return;
    std::unordered_set<std::string> liveIds;
    liveIds.reserve(pending.size());
    for (const auto& req : pending) liveIds.insert(req.deviceId);

    std::vector<std::string> stale;
    for (const auto& kv : g_activePairNotifs) {
        if (liveIds.find(kv.first) == liveIds.end()) stale.push_back(kv.first);
    }
    for (const std::string& id : stale) closePairNotificationById(id);
}

static void closeAllPairNotifications() {
    std::vector<std::string> ids;
    ids.reserve(g_activePairNotifs.size());
    for (const auto& kv : g_activePairNotifs) ids.push_back(kv.first);
    for (const std::string& id : ids) closePairNotificationById(id);
}
#endif

// xdg-open runs without a shell and without being waited for; GLib reaps it.
// A spawn failure is the only one this side can see.
static void openLocalUrl(const char* path) {
    std::string url = "http://localhost:" + std::to_string(g_webPort);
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

static void onOpenUI(GtkMenuItem*, gpointer) { openLocalUrl("/dashboard"); }

static void onDiagnostics(GtkMenuItem*, gpointer) { openLocalUrl("/diagnostics"); }

static void onSupportDish(GtkMenuItem*, gpointer) { openLocalUrl("/support"); }

static void onStopShowing(GtkMenuItem*, gpointer) {
    logMsg(LogLevel::INFO, "tray", "The operator stopped the picture and the sound");
    g_trayCtx.screen->stopEverything();
}

static void onRestoreDisplays(GtkMenuItem*, gpointer) {
    if (g_configStore) {
        g_configStore->update([](Config& cfg) {
            if (!cfg.screenBlankPhysicalMonitors) return false;
            cfg.screenBlankPhysicalMonitors = false;
            return true;
        });
    }
    logMsg(LogLevel::INFO, "tray", "The operator restored physical displays");
    g_trayCtx.screen->restorePhysicalDisplays();
    requestTrayRefresh();
}

static void onToggleMouseControl(GtkCheckMenuItem* item, gpointer data) {
    if (g_syncingMouseItem) return;
    const bool allow = gtk_check_menu_item_get_active(item) != FALSE;
    g_lastAllowMouse = allow;
    g_configStore->update([allow](Config& cfg) {
        cfg.allowMouseControl = allow;
        cfg.allowKeyboardControl = allow;
        return true;
    });
    auto* const sessions = static_cast<SessionService*>(data);
    if (sessions != nullptr) {
        sessions->notifyMousePolicyChanged();
        sessions->setAllowKeyboardControl(allow);
    }
    logMsg(LogLevel::INFO, "tray",
           std::string("Allow keyboard and mouse control set to ") + (allow ? "on" : "off"));
}

static void onToggleScreenViewing(GtkCheckMenuItem* item, gpointer data) {
    if (g_syncingScreenItem) return;
    const bool allow = gtk_check_menu_item_get_active(item) != FALSE;
    g_lastAllowScreen = allow;
    g_configStore->update([allow](Config& cfg) {
        cfg.allowScreen = allow;
        return true;
    });
    auto* const sessions = static_cast<SessionService*>(data);
    if (sessions != nullptr) sessions->notifyScreenPolicyChanged();
    logMsg(LogLevel::INFO, "tray",
           std::string("Allow screen and sound set to ") + (allow ? "on" : "off"));
}

static void onToggleAutoStart(GtkCheckMenuItem* item, gpointer) {
    if (g_syncingAutoStartItem) return;
    const bool enable = gtk_check_menu_item_get_active(item) != FALSE;
    g_lastAutoStart = enable;
    g_configStore->update([enable](Config& cfg) {
        cfg.autoStart = enable;
        return true;
    });
    g_trayCtx.effects->apply(*g_configStore);
    logMsg(LogLevel::INFO, "tray", std::string("Start at login set to ") + (enable ? "on" : "off"));
}

// Native GTK Accept/Decline dialog with Decline as the default response,
// matching Windows TaskDialogIndirect and macOS NSAlert.
static void showPairingDialogGtk(const std::string& deviceId) {
    std::string name;
    std::string ip;
    std::string pin;
    int secs = 0;
    if (!pairRequestSnapshot(deviceId, name, ip, pin, secs)) return;

    const std::string titleName = name.empty() ? std::string("A device") : name;
    GtkWidget* dialog =
        gtk_message_dialog_new(nullptr, GTK_DIALOG_MODAL, GTK_MESSAGE_INFO, GTK_BUTTONS_NONE,
                               "%s wants to pair", titleName.c_str());
    gtk_window_set_title(gobjectCast<GtkWindow>(dialog, GTK_TYPE_WINDOW),
                         "Satellite: pairing request");
    gtk_message_dialog_format_secondary_text(
        gobjectCast<GtkMessageDialog>(dialog, GTK_TYPE_MESSAGE_DIALOG),
        "From %s\n\nPIN on the device: %s\n\nConfirm this matches the PIN shown on the device, "
        "then choose Accept.",
        ip.c_str(), pin.c_str());
    auto* dlg = gobjectCast<GtkDialog>(dialog, GTK_TYPE_DIALOG);
    gtk_dialog_add_button(dlg, "Decline", GTK_RESPONSE_REJECT);
    gtk_dialog_add_button(dlg, "Accept", GTK_RESPONSE_ACCEPT);
    gtk_dialog_set_default_response(dlg, GTK_RESPONSE_REJECT);

    const gint resp = gtk_dialog_run(dlg);
    gtk_widget_destroy(dialog);

    if (resp == GTK_RESPONSE_ACCEPT) {
        confirmPairing(deviceId);
#ifdef SATELLITE_HAS_LIBNOTIFY
        closePairNotificationById(deviceId);
#endif
    } else if (resp == GTK_RESPONSE_REJECT) {
        declinePairing(deviceId);
#ifdef SATELLITE_HAS_LIBNOTIFY
        closePairNotificationById(deviceId);
#endif
    }
}

static void freeDeviceIdData(gpointer data, GClosure*) { g_free(data); }

static void onStartCastTarget(GtkMenuItem*, gpointer data) {
    const auto* rawTarget = static_cast<const char*>(data);
    if (rawTarget == nullptr || rawTarget[0] == '\0' || !g_trayCtx.screen) return;
    g_trayCtx.screen->startCastToTarget(std::string(rawTarget));
}

static void onToggleCastOverlay(GtkMenuItem*, gpointer) {
    if (g_trayCtx.screen) g_trayCtx.screen->toggleCastOverlay();
}

static void onReviewPairingItem(GtkMenuItem*, gpointer data) {
    const auto* rawId = static_cast<const char*>(data);
    if (rawId == nullptr || rawId[0] == '\0') {
        openLocalUrl("/dashboard");
        return;
    }
    showPairingDialogGtk(std::string(rawId));
}

// Rebuilds dynamic pending Path B pairing rows at the top of the menu
// (directly below the disabled status row and its separator) whenever the
// pending request set changes.
static void syncPairMenuItems(const std::vector<PairRequestView>& reqs) {
    if (g_menu == nullptr) return;
    std::vector<std::string> sig;
    sig.reserve(reqs.size());
    for (const auto& r : reqs) {
        sig.push_back(r.deviceId + "|" + r.deviceName + "|" + r.clientIP);
    }
    if (sig == g_lastPairSig) return;
    g_lastPairSig = std::move(sig);

    for (GtkWidget* w : g_pairMenuItems) gtk_widget_destroy(w);
    g_pairMenuItems.clear();
    if (reqs.empty()) return;

    auto* shell = gobjectCast<GtkMenuShell>(g_menu, GTK_TYPE_MENU_SHELL);
    // The status row, the screen's items (rows + activeStreams + cast + tvStats + restore + stop)
    // and their separator stand above.
    gint insertPos = static_cast<gint>(g_screenRows.size()) + 7;
    for (const auto& r : reqs) {
        const std::string label = "Pairing: " + (r.deviceName.empty() ? r.clientIP : r.deviceName) +
                                  " (" + r.clientIP + ")\xE2\x80\xA6";
        GtkWidget* item = gtk_menu_item_new_with_label(label.c_str());
        g_signal_connect_data(item, "activate", G_CALLBACK(onReviewPairingItem),
                              g_strdup(r.deviceId.c_str()), freeDeviceIdData,
                              static_cast<GConnectFlags>(0));
        gtk_menu_shell_insert(shell, item, insertPos++);
        gtk_widget_show(item);
        g_pairMenuItems.push_back(item);
    }
    GtkWidget* sep = gtk_separator_menu_item_new();
    gtk_menu_shell_insert(shell, sep, insertPos);
    gtk_widget_show(sep);
    g_pairMenuItems.push_back(sep);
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
static void onDisplayClosed(GdkDisplay*, gboolean, gpointer) {
    // SteamOS / Plasma -> Gaming Mode switches tear down the Wayland/X11 display.
    // Quit the GTK main loop cleanly so main() transitions to headless mode instead
    // of letting GDK abort the entire Satellite process.
    if (gtk_main_level() > 0) gtk_main_quit();
}

static void onQuit(GtkMenuItem*, gpointer) { gtk_main_quit(); }

static satellite::tray::TrayStatusInput
buildTrayStatus(const TrayContext& ctx, const std::vector<PairRequestView>& pairReqs,
                const UpdateStatusSnapshot& upd) {
    satellite::tray::TrayStatusInput in;
    in.listening = g_listening.load(std::memory_order_relaxed);
    in.activeControllers = ctx.sessions != nullptr ? ctx.sessions->totalActiveControllers() : 0;
    in.maxControllers = MAX_BACKEND_CONTROLLERS;
    if (g_configStore) {
        const std::shared_ptr<const Config> cfg = g_configStore->current();
        in.udpPort = cfg->udpPort;
        in.screenPort = cfg->screenPort;
        in.clientPort = DEFAULT_CLIENT_PORT;
    }
    in.webPort = g_webPort;
    in.screenRows = ctx.screen->tooltipRows();
    in.physicalMonitorsBlanked = ctx.screen->physicalMonitorsBlanked();
    in.isFileUnread = ctx.screen->isFileUnread();
    in.pendingPairRequests = pairReqs.size();
    in.updateReady = (upd.state == UpdateState::Downloaded && upd.info.available);
    return in;
}

static gboolean syncMenuState(gpointer data);

static void showLabelled(GtkWidget* item, const std::string& text) {
    if (!text.empty()) {
        gtk_menu_item_set_label(gobjectCast<GtkMenuItem>(item, GTK_TYPE_MENU_ITEM),
                                satellite::tray::menuLabel(text, '_').c_str());
    }
    gtk_widget_set_visible(item, static_cast<gboolean>(!text.empty()));
}

static void syncScreenItems(const satellite::tray::TrayScreen& screen) {
    const std::vector<std::string> rows = screen.rows();
    for (size_t i = 0; i < g_screenRows.size(); i++) {
        showLabelled(g_screenRows[i], i < rows.size() ? rows[i] : std::string());
    }
    if (g_activeStreamsItem != nullptr) {
        const size_t n = screen.activeStreamCount();
        showLabelled(g_activeStreamsItem,
                     n > 1U ? ("Active streams: " + std::to_string(n)) : std::string());
    }
    if (g_castRootItem != nullptr) {
        const auto targets = screen.castTargets();
        std::vector<std::string> sig;
        sig.reserve(targets.size());
        for (const auto& t : targets) {
            sig.push_back(t.targetId + "|" + t.name + (t.nativeDishOnline ? "|1" : "|0"));
        }
        if (sig != g_lastCastSig) {
            g_lastCastSig = std::move(sig);
            if (targets.empty()) {
                gtk_menu_item_set_submenu(
                    gobjectCast<GtkMenuItem>(g_castRootItem, GTK_TYPE_MENU_ITEM), nullptr);
                gtk_widget_set_visible(g_castRootItem, FALSE);
            } else {
                GtkWidget* sub = gtk_menu_new();
                auto* subShell = gobjectCast<GtkMenuShell>(sub, GTK_TYPE_MENU_SHELL);
                for (const auto& t : targets) {
                    const std::string lbl =
                        t.nativeDishOnline ? (t.name + " (Dish app available)") : t.name;
                    GtkWidget* item = gtk_menu_item_new_with_label(lbl.c_str());
                    g_signal_connect_data(item, "activate", G_CALLBACK(onStartCastTarget),
                                          g_strdup(t.targetId.c_str()), freeDeviceIdData,
                                          static_cast<GConnectFlags>(0));
                    gtk_menu_shell_append(subShell, item);
                    gtk_widget_show(item);
                }
                gtk_menu_item_set_submenu(
                    gobjectCast<GtkMenuItem>(g_castRootItem, GTK_TYPE_MENU_ITEM), sub);
                gtk_widget_set_visible(g_castRootItem, TRUE);
            }
        }
    }
    if (g_toggleCastOverlayItem != nullptr) {
        showLabelled(g_toggleCastOverlayItem,
                     screen.castActive() ? std::string("Toggle TV Stats") : std::string());
    }
    showLabelled(g_restoreDisplaysItem, screen.restoreDisplaysItem());
    showLabelled(g_stopScreenItem, screen.stopItem());
    gtk_widget_set_sensitive(g_screenItem, static_cast<gboolean>(screen.switchWorks()));
}

static gboolean pollPairExpiry(gpointer data) {
    syncMenuState(data);
    return g_pollSourceId != 0 ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

#ifdef SATELLITE_HAS_LIBNOTIFY
static void notifyOfFiles(const std::string& text) {
    NotifyNotification* n = notify_notification_new(APP_TITLE, text.c_str(), "dialog-warning");
    GError* err = nullptr;
    if (notify_notification_show(n, &err) == FALSE) g_clear_error(&err);
    g_object_unref(n);
}
#else
static void notifyOfFiles(const std::string&) {} // the menu's row and the dashboard say it
#endif

static gboolean syncMenuState(gpointer data) {
    const auto* const ctx = static_cast<const TrayContext*>(data);
    if (!g_trayActive.load(std::memory_order_acquire) || ctx == nullptr) return G_SOURCE_REMOVE;
    // LinuxScreenSign owns desktop screen/sound notifications on Linux so stock
    // GNOME (tray built with no active SNI host) never shows duplicate notices.
    for (const satellite::tray::ScreenNotice& notice : ctx->screen->refresh()) {
        if (notice.of == satellite::tray::SignOf::Files) notifyOfFiles(notice.text);
    }
    syncScreenItems(*ctx->screen);
    const std::vector<PairRequestView> pairReqs = pendingPairRequests();
    const UpdateStatusSnapshot upd =
        ctx->updates != nullptr ? ctx->updates->snapshot() : UpdateStatusSnapshot{};
    const satellite::tray::TrayStatusInput status = buildTrayStatus(*ctx, pairReqs, upd);

    if (g_statusItem != nullptr) {
        const std::string line = satellite::tray::formatTrayStatusLine(status);
        if (line != g_lastStatusLine) {
            g_lastStatusLine = line;
            gtk_menu_item_set_label(gobjectCast<GtkMenuItem>(g_statusItem, GTK_TYPE_MENU_ITEM),
                                    line.c_str());
        }
    }

    if (g_indicator != nullptr) {
        const std::string tip = satellite::tray::formatTrayTooltip(status);
        if (tip != g_lastTooltip) {
            g_lastTooltip = tip;
            app_indicator_set_title(g_indicator, tip.c_str());
        }
        const bool attention = satellite::tray::trayNeedsAttention(status);
        if (attention != g_lastAttention) {
            g_lastAttention = attention;
            app_indicator_set_status(g_indicator, attention ? APP_INDICATOR_STATUS_ATTENTION
                                                            : APP_INDICATOR_STATUS_ACTIVE);
        }
    }

    syncPairMenuItems(pairReqs);
#ifdef SATELLITE_HAS_LIBNOTIFY
    closeStalePairNotifications(pairReqs);
#endif

    // Only arm a coarse whole-second timer while pairing requests are pending
    // so their 5-minute TTL clears stale menu items/notifications at 0 Hz idle.
    if (!pairReqs.empty()) {
        if (g_pollSourceId == 0) {
            g_pollSourceId = g_timeout_add_seconds(2, pollPairExpiry, &g_trayCtx);
        }
    } else if (g_pollSourceId != 0) {
        g_source_remove(g_pollSourceId);
        g_pollSourceId = 0;
    }

    const std::shared_ptr<const Config> cfg = g_configStore->current();
    if (g_mouseControlItem != nullptr) {
        const bool allow = cfg->allowMouseControl || cfg->allowKeyboardControl;
        if (allow != g_lastAllowMouse) {
            g_lastAllowMouse = allow;
            g_syncingMouseItem = true;
            gtk_check_menu_item_set_active(
                gobjectCast<GtkCheckMenuItem>(g_mouseControlItem, GTK_TYPE_CHECK_MENU_ITEM),
                static_cast<gboolean>(allow));
            g_syncingMouseItem = false;
        }
    }
    if (g_screenItem != nullptr) {
        const bool allow = ctx->screen->switchOn();
        if (allow != g_lastAllowScreen) {
            g_lastAllowScreen = allow;
            g_syncingScreenItem = true;
            gtk_check_menu_item_set_active(
                gobjectCast<GtkCheckMenuItem>(g_screenItem, GTK_TYPE_CHECK_MENU_ITEM),
                static_cast<gboolean>(allow));
            g_syncingScreenItem = false;
        }
    }
    if (g_autoStartItem != nullptr) {
        const bool autoStart = cfg->autoStart;
        if (autoStart != g_lastAutoStart) {
            g_lastAutoStart = autoStart;
            g_syncingAutoStartItem = true;
            gtk_check_menu_item_set_active(
                gobjectCast<GtkCheckMenuItem>(g_autoStartItem, GTK_TYPE_CHECK_MENU_ITEM),
                static_cast<gboolean>(autoStart));
            g_syncingAutoStartItem = false;
        }
    }
    if (g_updateItem != nullptr) {
        if (upd.state != g_lastUpdateState || upd.info.version != g_lastUpdateVersion) {
            std::string label;
            bool enabled = true;
            if (upd.state == UpdateState::Downloaded && upd.info.available) {
                label = "Install Update " + upd.info.version;
            } else if (upd.state == UpdateState::UpdateAvailable && upd.info.available) {
                label = "Download Update " + upd.info.version + "\xE2\x80\xA6";
            } else if (upd.state == UpdateState::Downloading ||
                       upd.state == UpdateState::Verifying) {
                label = "Downloading update\xE2\x80\xA6";
                enabled = false;
            } else if (upd.state == UpdateState::Checking) {
                label = "Checking for updates\xE2\x80\xA6";
                enabled = false;
            } else {
                label = "Check for Updates\xE2\x80\xA6";
            }
            gtk_menu_item_set_label(gobjectCast<GtkMenuItem>(g_updateItem, GTK_TYPE_MENU_ITEM),
                                    label.c_str());
            gtk_widget_set_sensitive(g_updateItem, static_cast<gboolean>(enabled));
            g_lastUpdateState = upd.state;
            g_lastUpdateVersion = upd.info.version;
        }
    }
    return G_SOURCE_REMOVE;
}

static gboolean refreshTrayIdle(gpointer) {
    g_trayRefreshPending.store(false, std::memory_order_release);
    if (g_trayActive.load(std::memory_order_acquire)) syncMenuState(&g_trayCtx);
    return G_SOURCE_REMOVE;
}

void requestTrayRefresh() {
    if (!g_trayActive.load(std::memory_order_acquire)) return;
    if (g_trayRefreshPending.exchange(true, std::memory_order_acq_rel)) return;
    g_idle_add(refreshTrayIdle, nullptr);
}

// Prefer bundled symbolic monochrome SVG (recoloured by GNOME Shell / KDE
// Plasma panels per Freedesktop Icon Naming Spec), with matching attention
// glyph when a pairing request or downloaded update awaits action.
static void applyIcon(AppIndicator* ind) {
    if (!g_webDir.empty()) {
        struct stat st{};
        const std::string symbolicFile = g_webDir + "/dish-satellite-symbolic.svg";
        if (stat(symbolicFile.c_str(), &st) == 0) {
            app_indicator_set_icon_theme_path(ind, g_webDir.c_str());
            app_indicator_set_icon_full(ind, "dish-satellite-symbolic", APP_TITLE);
            const std::string attentionFile = g_webDir + "/dish-satellite-attention-symbolic.svg";
            if (stat(attentionFile.c_str(), &st) == 0) {
                app_indicator_set_attention_icon_full(ind, "dish-satellite-attention-symbolic",
                                                      APP_TITLE);
            } else {
                app_indicator_set_attention_icon_full(ind, "dish-satellite-symbolic", APP_TITLE);
            }
            return;
        }
        const std::string iconFile = g_webDir + "/icon.png";
        if (stat(iconFile.c_str(), &st) == 0) {
            // app-indicator resolves names within the theme path, so point it at
            // <dir> and ask for "icon" (no extension).
            app_indicator_set_icon_theme_path(ind, g_webDir.c_str());
            app_indicator_set_icon_full(ind, "icon", APP_TITLE);
            app_indicator_set_attention_icon_full(ind, "icon", APP_TITLE);
            return;
        }
    }
    app_indicator_set_icon_full(ind, "input-gaming", APP_TITLE);
    app_indicator_set_attention_icon_full(ind, "input-gaming", APP_TITLE);
}

#ifdef SATELLITE_HAS_LIBNOTIFY
static bool notifyServerSupportsActions() {
    GList* caps = notify_get_server_caps();
    bool supported = false;
    for (GList* it = caps; it != nullptr; it = it->next) {
        const auto* cap = static_cast<const char*>(it->data);
        if (cap != nullptr && std::strcmp(cap, "actions") == 0) {
            supported = true;
            break;
        }
    }
    g_list_free_full(caps, g_free);
    return supported;
}

static std::string pairingNotificationIcon() {
    if (!g_webDir.empty()) {
        struct stat st{};
        const std::string sym = g_webDir + "/dish-satellite-symbolic.svg";
        if (stat(sym.c_str(), &st) == 0) return sym;
    }
    return "dish-satellite-symbolic";
}

static void onPairDefaultAction(NotifyNotification*, char* /*action*/, gpointer) {
    openLocalUrl("/dashboard");
}

static void onPairAccept(NotifyNotification*, char* /*action*/, gpointer user_data) {
    const auto* id = static_cast<const char*>(user_data);
    if (id != nullptr) confirmPairing(id);
}

static void onPairDecline(NotifyNotification*, char* /*action*/, gpointer user_data) {
    const auto* id = static_cast<const char*>(user_data);
    if (id != nullptr) declinePairing(id);
}

static void onPairClosed(NotifyNotification* n, gpointer) {
    for (auto it = g_activePairNotifs.begin(); it != g_activePairNotifs.end(); ++it) {
        if (it->second.notif == n) {
            g_activePairNotifs.erase(it);
            break;
        }
    }
    g_object_unref(n);
}

// Shows the dish's PIN so the operator confirms it matches the device; that
// visual match is the auth.
static gboolean showPairPromptIdle(gpointer data) {
    std::unique_ptr<std::string> deviceId(static_cast<std::string*>(data));
    std::string name;
    std::string ip;
    std::string pin;
    int secs = 0;
    if (!pairRequestSnapshot(*deviceId, name, ip, pin, secs)) return G_SOURCE_REMOVE;

    closePairNotificationById(*deviceId);

    const bool supportsActions = notifyServerSupportsActions();
    const std::string body =
        (name.empty() ? std::string("A device") : name) + " (" + ip +
        ") wants to pair.\nPIN on the device: " + pin +
        (supportsActions ? "\nConfirm it matches the device, then choose Accept or Decline."
                         : "\nOpen the Satellite tray menu or dashboard to accept or decline.");
    const std::string icon = pairingNotificationIcon();
    NotifyNotification* n = notify_notification_new("Pairing request", body.c_str(), icon.c_str());
    notify_notification_set_timeout(n, NOTIFY_EXPIRES_NEVER);
    if (supportsActions) {
        // The action user_data must outlive the notification: g_strdup + g_free.
        notify_notification_add_action(n, "default", "Open Dashboard", onPairDefaultAction, nullptr,
                                       nullptr);
        notify_notification_add_action(n, "accept", "Accept", onPairAccept,
                                       g_strdup(deviceId->c_str()), g_free);
        notify_notification_add_action(n, "decline", "Decline", onPairDecline,
                                       g_strdup(deviceId->c_str()), g_free);
    }
    const gulong handlerId = g_signal_connect(n, "closed", G_CALLBACK(onPairClosed), nullptr);
    g_activePairNotifs[*deviceId] = ActivePairNotif{n, handlerId};

    GError* err = nullptr;
    if (notify_notification_show(n, &err) == FALSE) {
        g_clear_error(&err);
        g_activePairNotifs.erase(*deviceId);
        g_signal_handler_disconnect(n, handlerId);
        g_object_unref(n);
    }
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

// GLib reads LANGUAGE, LC_ALL, LC_MESSAGES and LANG, as every GTK program does.
static satellite::tray::ScreenWords screenWords() {
    std::vector<std::string> languages;
    for (const gchar* const* name = g_get_language_names(); *name != nullptr; name++) {
        languages.emplace_back(*name);
    }
    return satellite::tray::loadScreenWords(g_webDir, languages,
                                            satellite::tray::MenuCase::Sentence);
}

// Never by gtk_widget_show_all: syncScreenItems shows them while they have something to say.
// A label set later reaches the panel as it is, and a panel always reads mnemonics in it.
static GtkWidget* newHiddenItem(GtkMenuShell* shell) {
    GtkWidget* item = gtk_menu_item_new_with_mnemonic("");
    gtk_widget_set_no_show_all(item, TRUE);
    gtk_menu_shell_append(shell, item);
    return item;
}

bool addTrayIcon(satellite::app::RuntimeHost& runtime) {
    if (getenv("DISPLAY") == nullptr && getenv("WAYLAND_DISPLAY") == nullptr) { return false; }
    int argc = 0;
    char** argv = nullptr;
    if (gtk_init_check(&argc, &argv) == 0) return false;
#ifdef SATELLITE_HAS_LIBNOTIFY
    notify_init(APP_TITLE);
#endif

    UpdateService& updates = runtime.updates();
    SessionService& sessions = runtime.sessions();
    g_trayCtx = TrayContext{
        &updates, &sessions, &runtime.effects(),
        std::make_unique<satellite::tray::TrayScreen>(
            runtime.screen(), screenWords(), [&runtime] { return runtime.fileNotices(); })};

    g_indicator = newStatusIndicator("satellite", "input-gaming");
    if (g_indicator == nullptr) {
#ifdef SATELLITE_HAS_LIBNOTIFY
        notify_uninit();
#endif
        return false;
    }
    app_indicator_set_status(g_indicator, APP_INDICATOR_STATUS_ACTIVE);
    app_indicator_set_title(g_indicator, APP_TITLE);
    applyIcon(g_indicator);

    g_menu = gtk_menu_new();
    auto* shell = gobjectCast<GtkMenuShell>(g_menu, GTK_TYPE_MENU_SHELL);

    g_lastStatusLine =
        satellite::tray::formatTrayStatusLine(buildTrayStatus(g_trayCtx, {}, updates.snapshot()));
    g_statusItem = gtk_menu_item_new_with_label(g_lastStatusLine.c_str());
    gtk_widget_set_sensitive(g_statusItem, FALSE);
    gtk_menu_shell_append(shell, g_statusItem);
    for (GtkWidget*& row : g_screenRows) {
        row = newHiddenItem(shell);
        gtk_widget_set_sensitive(row, FALSE);
    }
    g_activeStreamsItem = newHiddenItem(shell);
    gtk_widget_set_sensitive(g_activeStreamsItem, FALSE);
    g_castRootItem = newHiddenItem(shell);
    gtk_menu_item_set_label(gobjectCast<GtkMenuItem>(g_castRootItem, GTK_TYPE_MENU_ITEM),
                            "Show on TV");
    g_toggleCastOverlayItem = newHiddenItem(shell);
    g_signal_connect(g_toggleCastOverlayItem, "activate", G_CALLBACK(onToggleCastOverlay), nullptr);
    g_restoreDisplaysItem = newHiddenItem(shell);
    g_signal_connect(g_restoreDisplaysItem, "activate", G_CALLBACK(onRestoreDisplays), nullptr);
    g_stopScreenItem = newHiddenItem(shell);
    g_signal_connect(g_stopScreenItem, "activate", G_CALLBACK(onStopShowing), nullptr);
    gtk_menu_shell_append(shell, gtk_separator_menu_item_new());

    GtkWidget* openItem = gtk_menu_item_new_with_label("Open Dashboard");
    g_signal_connect(openItem, "activate", G_CALLBACK(onOpenUI), nullptr);
    gtk_menu_shell_append(shell, openItem);

    const std::shared_ptr<const Config> cfg = g_configStore->current();
    g_mouseControlItem = gtk_check_menu_item_new_with_label("Allow keyboard and mouse control");
    g_lastAllowMouse = cfg->allowMouseControl || cfg->allowKeyboardControl;
    g_syncingMouseItem = true;
    gtk_check_menu_item_set_active(
        gobjectCast<GtkCheckMenuItem>(g_mouseControlItem, GTK_TYPE_CHECK_MENU_ITEM),
        static_cast<gboolean>(g_lastAllowMouse));
    g_syncingMouseItem = false;
    g_signal_connect(g_mouseControlItem, "toggled", G_CALLBACK(onToggleMouseControl), &sessions);
    gtk_menu_shell_append(shell, g_mouseControlItem);

    g_screenItem = gtk_check_menu_item_new_with_label(g_trayCtx.screen->switchLabel().c_str());
    g_lastAllowScreen = false; // as it is made; the first syncMenuState sets it
    g_signal_connect(g_screenItem, "toggled", G_CALLBACK(onToggleScreenViewing), &sessions);
    gtk_menu_shell_append(shell, g_screenItem);

    g_autoStartItem = gtk_check_menu_item_new_with_label("Start at login");
    g_lastAutoStart = cfg->autoStart;
    g_syncingAutoStartItem = true;
    gtk_check_menu_item_set_active(
        gobjectCast<GtkCheckMenuItem>(g_autoStartItem, GTK_TYPE_CHECK_MENU_ITEM),
        static_cast<gboolean>(g_lastAutoStart));
    g_syncingAutoStartItem = false;
    g_signal_connect(g_autoStartItem, "toggled", G_CALLBACK(onToggleAutoStart), nullptr);
    gtk_menu_shell_append(shell, g_autoStartItem);

    gtk_menu_shell_append(shell, gtk_separator_menu_item_new());

    // Label kept current by event-driven syncMenuState().
    g_updateItem = gtk_menu_item_new_with_label("Check for Updates\xE2\x80\xA6");
    g_signal_connect(g_updateItem, "activate", G_CALLBACK(onUpdateClick), &updates);
    gtk_menu_shell_append(shell, g_updateItem);

    gtk_menu_shell_append(shell, gtk_separator_menu_item_new());

    GtkWidget* diagItem = gtk_menu_item_new_with_label("Diagnostics");
    g_signal_connect(diagItem, "activate", G_CALLBACK(onDiagnostics), nullptr);
    gtk_menu_shell_append(shell, diagItem);

    GtkWidget* supportItem = gtk_menu_item_new_with_label("Support Dish");
    g_signal_connect(supportItem, "activate", G_CALLBACK(onSupportDish), nullptr);
    gtk_menu_shell_append(shell, supportItem);

    gtk_menu_shell_append(shell, gtk_separator_menu_item_new());

    GtkWidget* quitItem = gtk_menu_item_new_with_label("Quit");
    g_signal_connect(quitItem, "activate", G_CALLBACK(onQuit), nullptr);
    gtk_menu_shell_append(shell, quitItem);

    gtk_widget_show_all(g_menu);
    app_indicator_set_menu(g_indicator, gobjectCast<GtkMenu>(g_menu, GTK_TYPE_MENU));

    g_trayRefreshPending.store(false, std::memory_order_release);
    g_trayActive.store(true, std::memory_order_release);
    if (GdkDisplay* dpy = gdk_display_get_default(); dpy != nullptr) {
        g_signal_connect(dpy, "closed", G_CALLBACK(onDisplayClosed), nullptr);
    }
    syncMenuState(&g_trayCtx);
    return true;
}

void removeTrayIcon() {
    g_trayActive.store(false, std::memory_order_release);
    g_trayRefreshPending.store(false, std::memory_order_release);
    if (g_pollSourceId != 0) {
        g_source_remove(g_pollSourceId);
        g_pollSourceId = 0;
    }
#ifdef SATELLITE_HAS_LIBNOTIFY
    closeAllPairNotifications();
#endif
    if (g_indicator != nullptr) {
        app_indicator_set_status(g_indicator, APP_INDICATOR_STATUS_PASSIVE);
        g_object_unref(g_indicator); // takes a gpointer: no cast to make
        g_indicator = nullptr;
    }
    g_pairMenuItems.clear();
    g_lastPairSig.clear();
    g_lastStatusLine.clear();
    g_lastTooltip.clear();
    g_lastAttention = false;
    g_menu = nullptr;
    g_statusItem = nullptr;
    g_screenRows = {};
    g_activeStreamsItem = nullptr;
    g_castRootItem = nullptr;
    g_toggleCastOverlayItem = nullptr;
    g_lastCastSig.clear();
    g_restoreDisplaysItem = nullptr;
    g_stopScreenItem = nullptr;
    g_updateItem = nullptr;
    g_mouseControlItem = nullptr;
    g_screenItem = nullptr;
    g_autoStartItem = nullptr;
    g_trayCtx = {};
#ifdef SATELLITE_HAS_LIBNOTIFY
    notify_uninit();
#endif
}

#else // SATELLITE_HAS_TRAY

bool addTrayIcon(satellite::app::RuntimeHost&) { return false; }
void removeTrayIcon() {}
void requestTrayRefresh() {}
void notifyPairRequestLinux(const std::string&) {}

#endif // SATELLITE_HAS_TRAY
