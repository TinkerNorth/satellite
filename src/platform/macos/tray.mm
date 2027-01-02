// SPDX-License-Identifier: LGPL-3.0-or-later
// Written for ARC: blocks capture reply objects and nothing here retains or
// releases by hand. CMake compiles OBJCXX without ARC unless told (see the
// set_source_files_properties in CMakeLists.txt); refuse to build that way.
#if !__has_feature(objc_arc)
#error "compile the Objective-C++ sources with -fobjc-arc"
#endif

#include "tray.h"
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

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <UserNotifications/UserNotifications.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

static NSString* const kPairCategoryId = @"com.tinkernorth.satellite.pair";
static NSString* const kPairAcceptActionId = @"com.tinkernorth.satellite.pair.accept";
static NSString* const kPairDeclineActionId = @"com.tinkernorth.satellite.pair.decline";

@interface SatelliteTrayTarget : NSObject <NSMenuDelegate, UNUserNotificationCenterDelegate>
// The runtime's services back the menu items and outlive the run loop.
- (instancetype)initWithRuntime:(satellite::app::RuntimeHost*)runtime;
- (void)openUI:(id)sender;
- (void)restoreDisplays:(id)sender;
- (void)stopShowing:(id)sender;
- (void)toggleMouseControl:(id)sender;
- (void)toggleScreenViewing:(id)sender;
- (void)toggleAutoStart:(id)sender;
- (void)openDiagnostics:(id)sender;
- (void)supportDish:(id)sender;
- (void)updateAction:(id)sender;
- (void)reviewPairing:(id)sender;
- (void)quit:(id)sender;
- (void)populateMenu:(NSMenu*)menu;
- (void)refreshStatusItem;
- (void)openLocalPath:(NSString*)path;
@end

static NSStatusItem* g_statusItem = nil;
static SatelliteTrayTarget* g_target = nil;
static NSTimer* g_statusTimer = nil;
static std::atomic<bool> g_trayActive{false};
static std::atomic<bool> g_trayRefreshPending{false};

// Monochrome template glyph of the Dish parabolic reflector (+28 deg tilt) with
// feed arm, pedestal and two concentric signal arcs on a 24x24 virtual grid
// scaled to 18x18 pt. `template = YES` lets AppKit tint for light, dark and
// wallpaper-tinted menu bars automatically. When `attention` is true, a small
// monochrome geometric dot sits in the clear lower-right quadrant.
static void addCubicArc(CGContextRef ctx, CGFloat cx, CGFloat cy, CGFloat radius, CGFloat a1Deg,
                        CGFloat a2Deg) {
    constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
    const double a1 = static_cast<double>(a1Deg) * kDegToRad;
    const double a2 = static_cast<double>(a2Deg) * kDegToRad;
    const double k = (4.0 / 3.0) * std::tan((a2 - a1) / 4.0);
    const auto r = static_cast<double>(radius);
    const double x0 = static_cast<double>(cx) + r * std::cos(a1);
    const double y0 = static_cast<double>(cy) + r * std::sin(a1);
    const double x3 = static_cast<double>(cx) + r * std::cos(a2);
    const double y3 = static_cast<double>(cy) + r * std::sin(a2);
    const double x1 = x0 - k * r * std::sin(a1);
    const double y1 = y0 + k * r * std::cos(a1);
    const double x2 = x3 + k * r * std::sin(a2);
    const double y2 = y3 - k * r * std::cos(a2);
    CGContextMoveToPoint(ctx, static_cast<CGFloat>(x0), static_cast<CGFloat>(y0));
    CGContextAddCurveToPoint(ctx, static_cast<CGFloat>(x1), static_cast<CGFloat>(y1),
                             static_cast<CGFloat>(x2), static_cast<CGFloat>(y2),
                             static_cast<CGFloat>(x3), static_cast<CGFloat>(y3));
}

static NSImage* createTrayTemplateImage(bool attention) {
    NSImage* img =
        [NSImage imageWithSize:NSMakeSize(18.0, 18.0)
                       flipped:YES
                drawingHandler:^BOOL(NSRect dstRect) {
                  CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
                  if (ctx == nullptr) return NO;
                  CGContextSaveGState(ctx);
                  CGContextScaleCTM(ctx, dstRect.size.width / 24.0, dstRect.size.height / 24.0);
                  CGContextSetRGBFillColor(ctx, 0.0, 0.0, 0.0, 1.0);
                  CGContextSetRGBStrokeColor(ctx, 0.0, 0.0, 0.0, 1.0);
                  CGContextSetLineCap(ctx, kCGLineCapRound);
                  CGContextSetLineJoin(ctx, kCGLineJoinRound);

                  // Parabolic reflector bowl tilted +28 deg clockwise from vertical.
                  CGContextBeginPath(ctx);
                  CGContextMoveToPoint(ctx, 5.13, 9.89);
                  CGContextAddQuadCurveToPoint(ctx, 7.40, 18.80, 16.07, 15.71);
                  CGContextClosePath(ctx);
                  CGContextFillPath(ctx);

                  // Feed arm and focal node.
                  CGContextSetLineWidth(ctx, 1.8);
                  CGContextBeginPath(ctx);
                  CGContextMoveToPoint(ctx, 10.10, 13.70);
                  CGContextAddLineToPoint(ctx, 12.54, 9.11);
                  CGContextStrokePath(ctx);
                  CGContextFillEllipseInRect(ctx, CGRectMake(11.14, 7.71, 2.80, 2.80));

                  // Two concentric signal arcs radiating along the reflector axis (-62 deg).
                  CGContextSetLineWidth(ctx, 1.75);
                  CGContextBeginPath(ctx);
                  addCubicArc(ctx, 12.54, 9.11, 4.2, -96.0, -28.0);
                  addCubicArc(ctx, 12.54, 9.11, 7.4, -96.0, -28.0);
                  CGContextStrokePath(ctx);

                  // Compact pedestal and foot.
                  CGContextSetLineWidth(ctx, 1.85);
                  CGContextBeginPath(ctx);
                  CGContextMoveToPoint(ctx, 8.40, 16.90);
                  CGContextAddLineToPoint(ctx, 7.40, 21.00);
                  CGContextMoveToPoint(ctx, 4.80, 21.00);
                  CGContextAddLineToPoint(ctx, 12.20, 21.00);
                  CGContextStrokePath(ctx);

                  if (attention) {
                      CGContextFillEllipseInRect(ctx, CGRectMake(16.90, 16.90, 5.20, 5.20));
                  }

                  CGContextRestoreGState(ctx);
                  return YES;
                }];
    [img setTemplate:YES];
    [img setAccessibilityDescription:@(APP_TITLE)];
    return img;
}

// Pairing notifications are keyed per device, so a repeat request from the
// same dish replaces its earlier banner instead of stacking a second one.
static NSString* pairNotificationIdentifier(const std::string& deviceId) {
    return [NSString stringWithFormat:@"com.tinkernorth.satellite.pair.%s", deviceId.c_str()];
}

// UserNotifications needs a bundle identifier behind the process and aborts
// without one (a bare binary run from outside satellite.app). The dashboard
// shows every pairing request regardless, so the notification is skipped
// rather than the daemon lost.
static UNUserNotificationCenter* notificationCenter() {
    if ([[NSBundle mainBundle] bundleIdentifier] == nil) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            satellite::io::stderrWritten(
                std::fprintf(stderr, "[satellite] no bundle identifier: no notifications will be "
                                     "raised (use the web UI)\n"));
        }
        return nil;
    }
    return [UNUserNotificationCenter currentNotificationCenter];
}

// No trigger: delivered now. `what` names it when it is not.
static void deliver(UNUserNotificationCenter* center, NSString* identifier,
                    UNNotificationContent* content, const char* what) {
    UNNotificationRequest* request = [UNNotificationRequest requestWithIdentifier:identifier
                                                                          content:content
                                                                          trigger:nil];
    [center addNotificationRequest:request
             withCompletionHandler:^(NSError* error) {
               if (error == nil) return;
               satellite::io::stderrWritten(
                   std::fprintf(stderr, "[satellite] %s notification not delivered: %s\n", what,
                                error.localizedDescription.UTF8String));
             }];
}

// One of each kind stands: whoever takes the screen over replaces the one before. It has no
// deviceId, so a click opens the dashboard.
static void postScreenNotice(const satellite::tray::ScreenNotice& notice) {
    UNUserNotificationCenter* center = notificationCenter();
    if (center == nil) return;
    UNMutableNotificationContent* content = [[UNMutableNotificationContent alloc] init];
    NSString* text = [NSString stringWithUTF8String:notice.text.c_str()];
    switch (notice.of) {
    case satellite::tray::SignOf::Screen:
        content.title = text;
        deliver(center, @"com.tinkernorth.satellite.screen", content, "screen");
        return;
    case satellite::tray::SignOf::Sound:
        content.title = text;
        deliver(center, @"com.tinkernorth.satellite.sound", content, "sound");
        return;
    case satellite::tray::SignOf::Files:
        content.title = @(APP_TITLE);
        content.body = text; // sentences, which a title would cut; each of them stands
        deliver(center, [@"com.tinkernorth.satellite.files." stringByAppendingString:text], content,
                "files");
        return;
    }
}

static satellite::tray::ScreenWords screenWords() {
    std::vector<std::string> languages;
    for (NSString* language in [NSLocale preferredLanguages]) {
        languages.emplace_back(language.UTF8String);
    }
    return satellite::tray::loadScreenWords(g_webDir, languages, satellite::tray::MenuCase::Title);
}

// The Accept/Decline alert shows the dish's PIN so the operator confirms it
// matches the device; that visual match is the auth (see net/pairing.h).
// Decline is the safe default button if the operator hits Return.
// Main thread only (AppKit).
static void promptForPairing(const std::string& deviceId) {
    std::string name, ip, pin;
    int secs = 0;
    // Re-snapshot: the request may have expired or been handled since delivery.
    // Open the dashboard and refresh the status item so clicking a stale
    // notification never silently does nothing.
    if (!pairRequestSnapshot(deviceId, name, ip, pin, secs)) {
        if (g_target != nil) {
            [g_target openLocalPath:@"/dashboard"];
            [g_target refreshStatusItem];
        }
        return;
    }

    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText =
        [NSString stringWithFormat:@"%s wants to pair", name.empty() ? "A device" : name.c_str()];
    alert.informativeText = [NSString
        stringWithFormat:@"From %s\n\nPIN on the device:  %s\n\nConfirm this matches the PIN shown "
                         @"on the device, then choose Accept.",
                         ip.c_str(), pin.c_str()];
    NSButton* declineBtn = [alert addButtonWithTitle:@"Decline"];
    NSButton* acceptBtn = [alert addButtonWithTitle:@"Accept"];
    declineBtn.keyEquivalent = @"\r";
    acceptBtn.keyEquivalent = @"";
    // The operator just clicked the notification or menu item, so the system
    // grants activation and the alert comes to the front (accessory app).
    [NSApp activate];
    if ([alert runModal] == NSAlertSecondButtonReturn) {
        confirmPairing(deviceId);
    } else {
        declinePairing(deviceId);
    }
    if (g_target != nil) [g_target refreshStatusItem];
}

@implementation SatelliteTrayTarget {
    UpdateService* updates_;
    SessionService* sessions_;
    satellite::ConfigEffects* effects_;
    std::optional<satellite::tray::TrayScreen> screen_;
    bool lastAttention_;
    std::string lastTooltip_;
}

- (instancetype)initWithRuntime:(satellite::app::RuntimeHost*)runtime {
    self = [super init];
    if (self != nil) {
        updates_ = &runtime->updates();
        sessions_ = &runtime->sessions();
        effects_ = &runtime->effects();
        screen_.emplace(runtime->screen(), screenWords(),
                        [runtime] { return runtime->fileNotices(); });
        lastAttention_ = false;
    }
    return self;
}

- (satellite::tray::TrayStatusInput)currentStatus {
    satellite::tray::TrayStatusInput in;
    in.listening = g_listening.load(std::memory_order_relaxed);
    in.activeControllers = sessions_ != nullptr ? sessions_->totalActiveControllers() : 0;
    in.maxControllers = MAX_BACKEND_CONTROLLERS;
    if (g_configStore) {
        const std::shared_ptr<const Config> cfg = g_configStore->current();
        in.udpPort = cfg->udpPort;
        in.screenPort = cfg->screenPort;
        in.clientPort = DEFAULT_CLIENT_PORT;
    }
    in.webPort = g_webPort;
    in.screenRows = screen_->tooltipRows();
    in.physicalMonitorsBlanked = screen_->physicalMonitorsBlanked();
    in.isFileUnread = screen_->isFileUnread();
    in.pendingPairRequests = pendingPairRequests().size();
    if (updates_ != nullptr) {
        const UpdateStatusSnapshot snap = updates_->snapshot();
        in.updateReady = (snap.state == UpdateState::Downloaded && snap.info.available);
    }
    return in;
}

- (void)refreshStatusItem {
    if (g_statusItem == nil) return;
    NSStatusBarButton* btn = [g_statusItem button];
    if (btn == nil) return;

    for (const satellite::tray::ScreenNotice& notice : screen_->refresh()) {
        postScreenNotice(notice);
    }
    const satellite::tray::TrayStatusInput st = [self currentStatus];
    const std::string tip = satellite::tray::formatTrayTooltip(st);
    if (tip != lastTooltip_) {
        lastTooltip_ = tip;
        NSString* nsTip = [NSString stringWithUTF8String:tip.c_str()];
        if (nsTip != nil) [btn setToolTip:nsTip];
    }

    const bool attention = satellite::tray::trayNeedsAttention(st);
    if (attention != lastAttention_) {
        lastAttention_ = attention;
        [btn setImage:createTrayTemplateImage(attention)];
    }

    // Only arm a low-frequency tolerant timer while a pair request is pending
    // (so its 5-minute TTL clears the attention dot without idle polling).
    if (st.pendingPairRequests > 0) {
        if (g_statusTimer == nil) {
            g_statusTimer = [NSTimer scheduledTimerWithTimeInterval:2.0
                                                            repeats:YES
                                                              block:^(NSTimer*) {
                                                                if (g_target != nil) {
                                                                    [g_target refreshStatusItem];
                                                                }
                                                              }];
            [g_statusTimer setTolerance:1.0];
        }
    } else if (g_statusTimer != nil) {
        [g_statusTimer invalidate];
        g_statusTimer = nil;
    }
}

- (void)openLocalPath:(NSString*)path {
    NSString* url = [NSString stringWithFormat:@"http://localhost:%d%@", g_webPort.load(), path];
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:url]];
}

- (void)openUI:(id)sender {
    (void)sender;
    [self openLocalPath:@"/dashboard"];
}

- (void)restoreDisplays:(id)sender {
    (void)sender;
    if (g_configStore) {
        g_configStore->update([](Config& cfg) {
            if (!cfg.screenBlankPhysicalMonitors) return false;
            cfg.screenBlankPhysicalMonitors = false;
            return true;
        });
    }
    logMsg(LogLevel::INFO, "tray", "The operator restored physical displays");
    screen_->restorePhysicalDisplays();
    [self refreshStatusItem];
}

- (void)stopShowing:(id)sender {
    (void)sender;
    logMsg(LogLevel::INFO, "tray", "The operator stopped the picture and the sound");
    screen_->stopEverything();
}

- (void)toggleMouseControl:(id)sender {
    (void)sender;
    const std::shared_ptr<const Config> next = g_configStore->update([](Config& cfg) {
        const bool nextVal = !(cfg.allowMouseControl || cfg.allowKeyboardControl);
        cfg.allowMouseControl = nextVal;
        cfg.allowKeyboardControl = nextVal;
        return true;
    });
    if (sessions_ != nullptr) {
        sessions_->notifyMousePolicyChanged();
        sessions_->setAllowKeyboardControl(next->allowKeyboardControl);
    }
    logMsg(LogLevel::INFO, "tray",
           std::string("Allow keyboard and mouse control set to ") +
               (next->allowMouseControl ? "on" : "off"));
}

- (void)toggleScreenViewing:(id)sender {
    (void)sender;
    const std::shared_ptr<const Config> next = g_configStore->update([](Config& cfg) {
        cfg.allowScreen = !cfg.allowScreen;
        return true;
    });
    if (sessions_ != nullptr) sessions_->notifyScreenPolicyChanged();
    logMsg(LogLevel::INFO, "tray",
           std::string("Allow screen and sound set to ") + (next->allowScreen ? "on" : "off"));
}

- (void)toggleAutoStart:(id)sender {
    (void)sender;
    const std::shared_ptr<const Config> next = g_configStore->update([](Config& cfg) {
        cfg.autoStart = !cfg.autoStart;
        return true;
    });
    effects_->apply(*g_configStore);
    logMsg(LogLevel::INFO, "tray",
           std::string("Launch at Login set to ") + (next->autoStart ? "on" : "off"));
}

- (void)openDiagnostics:(id)sender {
    (void)sender;
    [self openLocalPath:@"/diagnostics"];
}

- (void)supportDish:(id)sender {
    (void)sender;
    [self openLocalPath:@"/support"];
}

- (void)reviewPairing:(id)sender {
    auto* item = static_cast<NSMenuItem*>(sender);
    NSString* devId = item.representedObject;
    if (devId == nil) return;
    promptForPairing(std::string(devId.UTF8String));
}

- (void)updateAction:(id)sender {
    (void)sender;
    const UpdateStatusSnapshot s = updates_->snapshot();
    if (s.state == UpdateState::Downloaded && s.info.available) {
        updates_->requestInstall();
    } else if (s.state == UpdateState::UpdateAvailable && s.info.available &&
               s.info.installMethod == InstallMethod::SelfInstall) {
        updates_->requestDownload();
    } else {
        updates_->requestCheck(/*userInitiated=*/true);
    }
    [self openLocalPath:@"/settings"];
}

- (void)startCastTarget:(id)sender {
    auto* item = static_cast<NSMenuItem*>(sender);
    NSString* targetId = item.representedObject;
    if (targetId == nil) return;
    screen_->startCastToTarget(std::string(targetId.UTF8String));
}

- (void)toggleCastOverlay:(id)sender {
    (void)sender;
    screen_->toggleCastOverlay();
}

- (void)quit:(id)sender {
    (void)sender;
    [NSApp terminate:nil];
}

- (void)menuWillOpen:(NSMenu*)menu {
    [self refreshStatusItem];
    [self populateMenu:menu];
}

- (void)populateMenu:(NSMenu*)menu {
    [menu removeAllItems];

    const satellite::tray::TrayStatusInput st = [self currentStatus];
    const std::string statusLine = satellite::tray::formatTrayStatusLine(st);
    NSMenuItem* statusItem =
        [[NSMenuItem alloc] initWithTitle:[NSString stringWithUTF8String:statusLine.c_str()]
                                   action:nil
                            keyEquivalent:@""];
    [statusItem setEnabled:NO];
    [menu addItem:statusItem];
    [self addScreenItemsTo:menu];
    if (screen_->activeStreamCount() > 1U) {
        NSString* multiTitle =
            [NSString stringWithFormat:@"Active Streams: %zu", screen_->activeStreamCount()];
        NSMenuItem* multiItem = [[NSMenuItem alloc] initWithTitle:multiTitle
                                                           action:nil
                                                    keyEquivalent:@""];
        [multiItem setEnabled:NO];
        [menu addItem:multiItem];
    }
    const auto castTargets = screen_->castTargets();
    if (!castTargets.empty()) {
        NSMenuItem* tvMenuRoot = [[NSMenuItem alloc] initWithTitle:@"Show on TV"
                                                            action:nil
                                                     keyEquivalent:@""];
        NSMenu* tvSub = [[NSMenu alloc] initWithTitle:@"Show on TV"];
        for (const auto& t : castTargets) {
            const std::string lbl =
                t.nativeDishOnline ? (t.name + " (Dish App Available)") : t.name;
            NSMenuItem* targetItem =
                [[NSMenuItem alloc] initWithTitle:[NSString stringWithUTF8String:lbl.c_str()]
                                           action:@selector(startCastTarget:)
                                    keyEquivalent:@""];
            [targetItem setTarget:self];
            [targetItem setRepresentedObject:[NSString stringWithUTF8String:t.targetId.c_str()]];
            [tvSub addItem:targetItem];
        }
        [tvMenuRoot setSubmenu:tvSub];
        [menu addItem:tvMenuRoot];
    }
    if (screen_->castActive()) {
        NSMenuItem* hudItem = [[NSMenuItem alloc] initWithTitle:@"Toggle TV Stats"
                                                         action:@selector(toggleCastOverlay:)
                                                  keyEquivalent:@""];
        [hudItem setTarget:self];
        [menu addItem:hudItem];
    }
    [menu addItem:[NSMenuItem separatorItem]];

    const auto pairReqs = pendingPairRequests();
    if (!pairReqs.empty()) {
        for (const auto& r : pairReqs) {
            const std::string label =
                "Pairing: " + (r.deviceName.empty() ? r.clientIP : r.deviceName) + " (" +
                r.clientIP + ")";
            NSMenuItem* pairItem =
                [[NSMenuItem alloc] initWithTitle:[NSString stringWithUTF8String:label.c_str()]
                                           action:@selector(reviewPairing:)
                                    keyEquivalent:@""];
            [pairItem setTarget:self];
            [pairItem setRepresentedObject:[NSString stringWithUTF8String:r.deviceId.c_str()]];
            [menu addItem:pairItem];
        }
        [menu addItem:[NSMenuItem separatorItem]];
    }

    // Title Case (D-61) across every action item.
    NSMenuItem* openItem = [[NSMenuItem alloc] initWithTitle:@"Open Dashboard"
                                                      action:@selector(openUI:)
                                               keyEquivalent:@""];
    [openItem setTarget:self];
    [menu addItem:openItem];

    const std::shared_ptr<const Config> cfg = g_configStore->current();
    const bool allowKm = cfg->allowMouseControl || cfg->allowKeyboardControl;
    NSMenuItem* mouseItem = [[NSMenuItem alloc] initWithTitle:@"Allow Keyboard and Mouse Control"
                                                       action:@selector(toggleMouseControl:)
                                                keyEquivalent:@""];
    [mouseItem setTarget:self];
    [mouseItem setState:allowKm ? NSControlStateValueOn : NSControlStateValueOff];
    [menu addItem:mouseItem];

    NSString* const screenLabel = [NSString stringWithUTF8String:screen_->switchLabel().c_str()];
    NSMenuItem* screenItem = [[NSMenuItem alloc] initWithTitle:screenLabel
                                                        action:@selector(toggleScreenViewing:)
                                                 keyEquivalent:@""];
    [screenItem setTarget:self];
    [screenItem setEnabled:screen_->switchWorks()];
    [screenItem setState:screen_->switchOn() ? NSControlStateValueOn : NSControlStateValueOff];
    [menu addItem:screenItem];

    NSMenuItem* loginItem = [[NSMenuItem alloc] initWithTitle:@"Launch at Login"
                                                       action:@selector(toggleAutoStart:)
                                                keyEquivalent:@""];
    [loginItem setTarget:self];
    [loginItem setState:cfg->autoStart ? NSControlStateValueOn : NSControlStateValueOff];
    [menu addItem:loginItem];

    [menu addItem:[NSMenuItem separatorItem]];

    // Title Case (D-61). Disabled while in flight.
    NSString* updateTitle = @"Check for Updates…";
    BOOL updateEnabled = YES;
    const UpdateStatusSnapshot s = updates_->snapshot();
    if (s.state == UpdateState::Downloaded && s.info.available) {
        updateTitle = [NSString stringWithFormat:@"Install Update %s", s.info.version.c_str()];
    } else if (s.state == UpdateState::UpdateAvailable && s.info.available) {
        updateTitle = [NSString stringWithFormat:@"Download Update %s…", s.info.version.c_str()];
    } else if (s.state == UpdateState::Downloading || s.state == UpdateState::Verifying) {
        updateTitle = @"Downloading Update…";
        updateEnabled = NO;
    } else if (s.state == UpdateState::Checking) {
        updateTitle = @"Checking for Updates…";
        updateEnabled = NO;
    }
    NSMenuItem* updateItem = [[NSMenuItem alloc] initWithTitle:updateTitle
                                                        action:@selector(updateAction:)
                                                 keyEquivalent:@""];
    [updateItem setTarget:self];
    [updateItem setEnabled:updateEnabled];
    [menu addItem:updateItem];

    [menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem* diagItem = [[NSMenuItem alloc] initWithTitle:@"Diagnostics"
                                                      action:@selector(openDiagnostics:)
                                               keyEquivalent:@""];
    [diagItem setTarget:self];
    [menu addItem:diagItem];

    NSMenuItem* supportItem = [[NSMenuItem alloc] initWithTitle:@"Support Dish"
                                                         action:@selector(supportDish:)
                                                  keyEquivalent:@""];
    [supportItem setTarget:self];
    [menu addItem:supportItem];

    [menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem* quitItem = [[NSMenuItem alloc] initWithTitle:@"Quit"
                                                      action:@selector(quit:)
                                               keyEquivalent:@"q"];
    [quitItem setTarget:self];
    [menu addItem:quitItem];
}

// What a device shows or plays, a row each, optional physical-display restore, and the one item
// that ends viewing.
- (void)addScreenItemsTo:(NSMenu*)menu {
    for (const std::string& row : screen_->rows()) {
        NSMenuItem* rowItem =
            [[NSMenuItem alloc] initWithTitle:[NSString stringWithUTF8String:row.c_str()]
                                       action:nil
                                keyEquivalent:@""];
        [rowItem setEnabled:NO];
        [menu addItem:rowItem];
    }
    const std::string restore = screen_->restoreDisplaysItem();
    if (!restore.empty()) {
        NSMenuItem* restoreItem =
            [[NSMenuItem alloc] initWithTitle:[NSString stringWithUTF8String:restore.c_str()]
                                       action:@selector(restoreDisplays:)
                                keyEquivalent:@""];
        [restoreItem setTarget:self];
        [menu addItem:restoreItem];
    }
    const std::string stop = screen_->stopItem();
    if (stop.empty()) return;
    NSMenuItem* stopItem =
        [[NSMenuItem alloc] initWithTitle:[NSString stringWithUTF8String:stop.c_str()]
                                   action:@selector(stopShowing:)
                            keyEquivalent:@""];
    [stopItem setTarget:self];
    [menu addItem:stopItem];
}

// Always present: the app is an accessory item, never frontmost, so this
// only runs when the alert itself is up; the banner still belongs on screen.
- (void)userNotificationCenter:(UNUserNotificationCenter*)center
       willPresentNotification:(UNNotification*)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))completionHandler {
    (void)center;
    (void)notification;
    completionHandler(UNNotificationPresentationOptionBanner |
                      UNNotificationPresentationOptionList);
}

// Inline Accept / Decline actions act immediately; clicking the notification
// body opens the Decline-default NSAlert fallback.
- (void)userNotificationCenter:(UNUserNotificationCenter*)center
    didReceiveNotificationResponse:(UNNotificationResponse*)response
             withCompletionHandler:(void (^)())completionHandler {
    UNNotificationRequest* request = response.notification.request;
    [center removeDeliveredNotificationsWithIdentifiers:@[ request.identifier ]];
    NSString* devId = request.content.userInfo[@"deviceId"];
    NSString* actionId = response.actionIdentifier;
    // Acknowledged before any modal alert: the system expects the handler
    // back promptly, and an alert can run for as long as the operator takes.
    completionHandler();
    if (devId == nil) {
        if ([actionId isEqualToString:UNNotificationDefaultActionIdentifier]) {
            dispatch_async(dispatch_get_main_queue(), ^{
              if (g_target != nil) {
                  [g_target openLocalPath:@"/dashboard"];
                  [g_target refreshStatusItem];
              }
            });
        }
        return;
    }
    std::string deviceId([devId UTF8String]);
    if ([actionId isEqualToString:kPairAcceptActionId]) {
        dispatch_async(dispatch_get_main_queue(), ^{
          confirmPairing(deviceId);
          if (g_target != nil) [g_target refreshStatusItem];
        });
        return;
    }
    if ([actionId isEqualToString:kPairDeclineActionId]) {
        dispatch_async(dispatch_get_main_queue(), ^{
          declinePairing(deviceId);
          if (g_target != nil) [g_target refreshStatusItem];
        });
        return;
    }
    if ([actionId isEqualToString:UNNotificationDefaultActionIdentifier]) {
        dispatch_async(dispatch_get_main_queue(), ^{ promptForPairing(deviceId); });
    }
}

@end

void addTrayIcon(satellite::app::RuntimeHost& runtime) {
    g_statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSStatusBarButton* btn = [g_statusItem button];
    [btn setTitle:@""];
    [btn setImage:createTrayTemplateImage(false)];
    [btn setImagePosition:NSImageOnly];
    [btn setToolTip:@(APP_TITLE)];

    g_target = [[SatelliteTrayTarget alloc] initWithRuntime:&runtime];
    NSMenu* menu = [[NSMenu alloc] initWithTitle:@""];
    [menu setAutoenablesItems:NO];
    [menu setDelegate:g_target];
    [g_target populateMenu:menu];
    [g_target refreshStatusItem];
    [g_statusItem setMenu:menu];
    g_trayRefreshPending.store(false, std::memory_order_release);
    g_trayActive.store(true, std::memory_order_release);
    requestTrayRefresh(); // for what changed before anyone was listening

    UNUserNotificationCenter* center = notificationCenter();
    if (center == nil) return;
    center.delegate = g_target;

    UNNotificationAction* acceptAction =
        [UNNotificationAction actionWithIdentifier:kPairAcceptActionId
                                             title:@"Accept"
                                           options:UNNotificationActionOptionNone];
    UNNotificationAction* declineAction =
        [UNNotificationAction actionWithIdentifier:kPairDeclineActionId
                                             title:@"Decline"
                                           options:UNNotificationActionOptionDestructive];
    UNNotificationCategory* pairCategory =
        [UNNotificationCategory categoryWithIdentifier:kPairCategoryId
                                               actions:@[ acceptAction, declineAction ]
                                     intentIdentifiers:@[]
                                               options:UNNotificationCategoryOptionNone];
    [center setNotificationCategories:[NSSet setWithObject:pairCategory]];

    // Banners only: no sound, no badge. The system asks the operator once and
    // remembers; a refusal leaves the web UI as the place pairing requests show.
    [center requestAuthorizationWithOptions:UNAuthorizationOptionAlert
                          completionHandler:^(BOOL granted, NSError* error) {
                            if (granted) return;
                            satellite::io::stderrWritten(std::fprintf(
                                stderr,
                                "[satellite] notifications not authorized%s%s; pairing "
                                "requests show in the web UI only\n",
                                error != nil ? ": " : "",
                                error != nil ? error.localizedDescription.UTF8String : ""));
                          }];
}

// pairing.cpp listener. Fires on the HTTP thread, so it hops to the main queue
// before touching AppKit; the notification carries the 4-digit PIN and inline
// Accept/Decline actions plus deviceId in userInfo for the click handler.
void notifyPairRequestMac(const std::string& deviceId) {
    // The block outlives the caller's string; an NSString is what it retains. A
    // deviceId that is not UTF-8 could not ride in the notification's userInfo.
    NSString* devId = [NSString stringWithUTF8String:deviceId.c_str()];
    if (devId == nil) return;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (g_target != nil) [g_target refreshStatusItem];
      const std::string devCopy = devId.UTF8String;
      std::string name, ip, pin;
      int secs = 0;
      if (!pairRequestSnapshot(devCopy, name, ip, pin, secs)) return;
      UNUserNotificationCenter* center = notificationCenter();
      if (center == nil) return;
      UNMutableNotificationContent* content = [[UNMutableNotificationContent alloc] init];
      content.title = @"Pairing Request";
      content.body = [NSString
          stringWithFormat:@"%s (%s) wants to pair. PIN on the device: %s. Confirm it matches "
                           @"before accepting.",
                           name.empty() ? "A device" : name.c_str(), ip.c_str(), pin.c_str()];
      content.categoryIdentifier = kPairCategoryId;
      content.userInfo = @{@"deviceId" : devId};
      deliver(center, pairNotificationIdentifier(devCopy), content, "pairing");
    });
}

void requestTrayRefresh() {
    if (!g_trayActive.load(std::memory_order_acquire)) return;
    if (g_trayRefreshPending.exchange(true, std::memory_order_acq_rel)) return;
    dispatch_async(dispatch_get_main_queue(), ^{
      g_trayRefreshPending.store(false, std::memory_order_release);
      if (g_trayActive.load(std::memory_order_acquire) && g_target != nil) {
          [g_target refreshStatusItem];
      }
    });
}

void removeTrayIcon() {
    g_trayActive.store(false, std::memory_order_release);
    g_trayRefreshPending.store(false, std::memory_order_release);
    if (g_statusTimer != nil) {
        [g_statusTimer invalidate];
        g_statusTimer = nil;
    }
    if (g_statusItem != nil) {
        [[NSStatusBar systemStatusBar] removeStatusItem:g_statusItem];
        g_statusItem = nil;
    }
    g_target = nil;
}
