# Satellite: Privacy Policy

**Effective date:** 2027-01-02.
**Canonical copy:** this file, at
[`https://github.com/TinkerNorth/satellite/blob/main/PRIVACY.md`](https://github.com/TinkerNorth/satellite/blob/main/PRIVACY.md).
The privacy index on [dish.tinkernorth.com](https://dish.tinkernorth.com/privacy/)
points here, so the code and the policy ship together.

This document describes what data Satellite stores, what it sends, to whom,
and the choices you have over it. Satellite is the receiver half of Dish: it
runs on the gaming PC and turns controller input from your Dish clients into
a virtual gamepad. If you allow it, it also sends them the PC's screen and
sound. The Dish clients (Dish for Android, Dish for iOS, Dish for macOS, Dish
for Windows and Dish for Linux) each have their own policy; do not read one as
describing another.

---

## 1. Short version

- Satellite runs on your own PC and receives controller input from your own
  Dish clients over your own network. The only TinkerNorth server it contacts
  is the static site that publishes the controller database (section 5), and
  only to ask whether a newer copy exists.
- **Your screen and your sound go to nobody until you allow it.** With *Allow
  screen and sound* on, the devices you have paired can see this PC's screen
  and hear its sound. It is off until you turn it on. Satellite sends both
  straight to the device, encrypted, and records neither (section 3).
- **Satellite sends three things to the internet**, and you can turn each off
  in Settings: an update check against GitHub Releases (section 4), a check
  for a newer controller database at dish.tinkernorth.com (section 5) and,
  when Satellite crashes, one crash report to Sentry (section 6).
- **A diagnostics file** for support is something you save and email
  yourself (section 7). Satellite never sends it.
- Crash reports are off by default (opt-in), matching every Dish client.
  Nothing is sent unless you turn the switch on; turning it off stops the very
  next report. A report carries a stack trace and the Satellite and
  operating-system versions. It never carries controller input, controller
  audio, your paired devices or their keys. On Windows it also carries a small
  part of the program's memory; section 6 says what that could hold.
- There is no analytics SDK, no telemetry, no advertising identifier, no
  usage reporting and no account.
- We do not sell, share or rent your data. We do not show ads. We do not
  profile you.

---

## 2. What stays on your PC

**Configuration.** Satellite keeps its settings in a JSON file: `%APPDATA%\satellite\config.json`
on Windows, `$XDG_CONFIG_HOME/satellite/config.json` (usually
`~/.config/satellite/config.json`) on Linux, and
`~/Library/Application Support/satellite/config.json` on macOS. It holds your
settings:

- Network, ports and startup: `udpPort`, `webPort`, `discPort`,
  `discoveryBroadcastEnabled`, `autoStart`, `networkInterface`,
  `allowPublicNetwork`, `installDefaultsStamp`.
- Updates and controller database: `updateChannel`, `autoCheck`,
  `autoDownload`, `autoInstall`, `updateCheckIntervalHours`, `lastCheckEpoch`,
  `controllerDbUpdates`, `lastSeenVersion`, `skipVersion`.
- Input and remote control: `allowMouseControl`, `allowKeyboardControl`,
  `allowClipboardSync`, `allowRemoteSleep`, `autoApproveGuestGamepad`,
  `allowReversePairingWhenWindowClosed`.
- Screen and sound (the *Allow screen and sound* switch and display/audio
  preferences): `allowScreen`, `screenPort`, `screenDisplayStrategy`,
  `screenMatchClientMode`, `screenRefreshMultiplier`,
  `screenBlankPhysicalMonitors`, `screenHdrMode`, `screenPhysicalDisplayId`,
  `screenSoundStrategy`, `maxVirtualDisplays`, `discoverLocalGames`,
  `onGameExit`, `sessionMode`, and on Linux Wayland the system's screen-picker
  restore token (`screenRestoreToken`) so your desktop does not have to ask
  which display to share every time.
- Controller audio: `controllerAudio`, `controllerAudioMic`,
  `controllerAudioSpeaker`, `controllerAudioHaptics`,
  `controllerAudioKeepDefaultDevice`.
- Optional GameStream / Moonlight host (off by default): `gamestreamHost`,
  `gamestreamHttpPort`, `gamestreamAllowDoubleRefresh`.
- Crash reporting (off by default): `crashReporting`.
- Paired Dish clients (`pairedDevices`): each paired device's identifier (`id`),
  display name (`name`), last seen LAN address (`lastIP`), pairing date
  (`pairedAt`), symmetric pairing key (`sharedKey`), trust role (`role`), and
  optional device hints (`formFactor`, `platform`).

Beside `config.json` lies a copy, `config.json.bak`, for the day the file is
damaged, and a damaged file is kept as `config.json.damaged-1` and so on until
you delete it. They hold the same as the file does. Nothing in them is uploaded
anywhere.

**Host TLS identity and machine identifier.** In the same configuration folder,
Satellite generates and stores a self-signed TLS certificate (`server-cert.pem`)
and its private key (`server-key.pem`, mode `0600` on Linux and macOS, with
`.bak` / `.damaged-N` recovery copies) for the encrypted LAN client API, plus a
random local host identifier (`machine-id`) used for LAN discovery and QR
pairing. Neither the private key nor `machine-id` is sent to TinkerNorth.

**Optional GameStream / Moonlight trust store.** If you enable the opt-in
GameStream host, Satellite keeps an isolated trust store under `gamestream/`
inside the configuration folder: its own TLS certificate and private key
(`gamestream-server-cert.pem`, `gamestream-server-key.pem`) and the list of
paired GameStream clients (`gamestream_paired.json`, storing `schemaVersion`,
`isolatedStore`, and the `clients` array where each entry holds `uuid`, `name`,
`certPem`, `certFingerprintSha256`, `permissions`, `pairedAtUnixSec`, and
`isPrimary`, with `.bak` / `.damaged-N` copies). Removing or unpairing a
GameStream client deletes its entry from `gamestream_paired.json`, cancels any
pending pairing for it, and ends any active session immediately.

**Crash-recovery journals.** While Satellite temporarily changes display
layout or switches the default audio output during a screen/sound session, it
records the prior system state in `display_topology_journal.json` and
`audio_state_journal.json` under `%LOCALAPPDATA%\TinkerNorth\Satellite\` on
Windows and `~/.local/state/satellite/` on Linux so a crash or power loss
restores your displays and speakers on the next start. They contain only local
display/audio device descriptors and no personal or client data.

**Staged update downloads.** When you download an update, Satellite stages the
downloaded package before verification and install under
`%LOCALAPPDATA%\satellite\updates\` on Windows,
`$XDG_CACHE_HOME/satellite/updates/` (usually `~/.cache/satellite/updates/`) on
Linux, and `$TMPDIR/satellite/updates/` on macOS.

**Logs.** A rolling log of what Satellite is doing (pairings, sessions,
errors, and that a picture or a sound began or ended, never what was in it or
which app was open) at `%LOCALAPPDATA%\TinkerNorth\Satellite\logs\` on
Windows, `~/Library/Logs/Satellite/` on macOS, and
`$XDG_STATE_HOME/satellite/logs/` (usually `~/.local/state/satellite/logs/`) on
Linux (in addition to standard error and, under systemd, the journal). It stays
on disk and is overwritten as it rolls.

**Crash artefacts.** On Windows, a crash writes a minidump to
`%LOCALAPPDATA%\TinkerNorth\Satellite\dumps\` whether or not crash reporting
is on. A minidump is a snapshot of the crashed process and can contain
whatever it held in memory, including the address of a connected Dish client
and a part of the picture or the sound it was sending; treat it as sensitive
before attaching it to a public issue. A few kinds of crash (a
stack-protection or control-flow check firing, or an `abort()`)
never reach Satellite's own handler; for those, Windows Error Reporting
records an *Application Error* event in Event Viewer and writes its own
minidump into the same `dumps\` folder, under the same cap of ten files.
With crash reporting on, Windows hands such a crash to the Sentry SDK's
handler instead (section 6) and writes no minidump of its own.
Windows may also send Microsoft its own report of such a crash, exactly as it
does for any other program on the PC; that is governed by the Windows
diagnostics settings, not by Satellite's switch. With crash reporting on,
the Sentry SDK keeps its run state and any report it has not yet delivered
under `%LOCALAPPDATA%\TinkerNorth\Satellite\sentry\` on Windows,
`~/.config/satellite/sentry/` on Linux, and
`~/Library/Application Support/satellite/sentry/` on macOS; on Windows the
handler's minidumps stay there after delivery too. Delete either folder at any
time; Satellite recreates it only when it needs it again.

**The web UI.** Settings, pairing and diagnostics live in a small web page
Satellite serves to your own browser on `http://localhost:9877`. It answers
local requests only and stores nothing beyond the configuration above.

---

## 3. Sent to your own network, not to TinkerNorth

Satellite announces itself on your local network so Dish clients can find it
(mDNS and a discovery beacon), accepts pairing from clients you approve, and
then receives their encrypted controller input, and controller audio when you
turn that on, over UDP. That traffic goes between your devices on your own
network. None of it reaches TinkerNorth or any third party, and Satellite
stores none of it: input is applied to the virtual gamepad and discarded,
controller audio is played or captured and discarded.

### This PC's screen and sound

Satellite can show this PC's screen on a device you have paired, play the PC's
sound there, and start an app for it. All of it is off until you turn on
*Allow screen and sound* (Settings, *Screen and sound*).

**Who can see and hear it.** While the switch is on, every device you have
paired can ask for the picture and the sound at any time, and gets them
without a question on this PC. It can also start the apps listed in that card,
see whether they are running, and ask them to close. A device that is not
paired gets nothing.

**What it is.** The picture is the PC's display as you see it when you sit in
front of it: every window, and every message or notification that appears. The
sound is what the PC plays. The PC's microphone is no part of it.

**Where it goes.** Straight from this PC to the device that asked, encrypted
with keys only the two of them have. No server stands between them, ours or
anybody else's, and Satellite asks no router to open a port. On your own
network it stays on your own network. It goes further only if you connect that
network to another one yourself, with a VPN or a forwarded port, and use a
paired device there.

**Nothing is recorded.** Satellite holds each picture and each piece of sound
in memory while it sends them, and writes neither to a file. Only a crash can
leave a fragment of one, in the files section 2 describes. On a Mac the system
asks whether Satellite may *record* the screen and the sound: that is its word
for reading them, and nothing is recorded there either.

**How you can tell, and stop it.** While a device shows the screen or plays
the sound, the tray and the Dashboard name it, and the tray posts a
notification when it begins. *Stop*, in either place, ends both everywhere.
So does turning the switch off, which also refuses the next request.
Unpairing a device ends what it has and lets it ask no more.

**Cast devices.** While a paired Dish app looks for a TV, and while a picture is
on one, Satellite asks your network which Cast devices it has (mDNS). It stops a
few seconds after the app does, or with the picture. It connects to a device only
when a paired Dish app picks it. The device first proves that it is a genuine
Cast device; this PC checks that by itself, and neither Google nor TinkerNorth is
asked or told. Satellite then has the device open the Dish receiver, a page the
device fetches from the internet by itself, as it does for every Cast app; the
[receiver's own policy](https://github.com/TinkerNorth/dish-chromecast/blob/main/PRIVACY.md)
covers that. Paired Dish apps get a device's name and model, and in place of its
own identifier one that Satellite made. Satellite writes none of this to disk.

---

## 4. Update check (GitHub)

Once a day (configurable under Settings, Updates), Satellite asks the GitHub
Releases API whether a newer version exists. GitHub sees your public IP
address, as it does for any request, and a standard user-agent string. No
identifier is sent. On Windows and with the Linux AppImage, Satellite can
also download and install the update after verifying its checksum; package
manager installs only show you the command. Turn the check off under
Settings, Updates, and nothing update-related leaves your PC. On Windows the
installer asks about the check on first install; a silent install can pass
`/UPDATECHECK=no`.

---

## 5. Controller database updates

Satellite ships a list of the controllers the Dish apps know (their USB and
Bluetooth ids, which protocol each speaks, how well each is verified) and uses
it to tell Dish apps which physical pads each virtual controller stands for.
A newer copy of that list is published at `https://dish.tinkernorth.com/controllers/v1/`,
a static site in an Amazon S3 bucket behind Amazon CloudFront, operated for
TinkerNorth by Amazon Web Services.

**What is fetched, and how often.** Ten seconds after Satellite starts, and
then on the update check's schedule (Settings, Updates; once a day by
default), Satellite asks for the list's manifest, a small file naming the
published version. Only when it names a newer version does Satellite download
the controller list and its strings in each language, check each file against
the manifest's SHA-256, and keep them beside its configuration
(`controllerdb-*.json`). The request carries no query and no identifier, and
on Windows and Linux no user-agent at all (the macOS build, a stub released
without virtual gamepads that runs only with Homebrew's libsodium, OpenSSL
and opus installed, sends the system's default one, which names the app and its
version); Satellite sends nothing about you,
your PC or your controllers.

**What the host sees.** Like any web server, CloudFront's access logs see your
public IP address and the time of the request. TinkerNorth does not combine
them with anything.

**Your choice.** Settings, Updates, *Check for controller updates
automatically*, on by default. Off means no request for the list leaves your
PC, and *Check now* is off with it. Satellite keeps using the copy it has.

**The mirror.** Satellite also serves the copy it uses to Dish apps on your
own network at `/api/controllers/v1/` on its client port, so a Dish app on a
network without internet access can read it. That traffic stays on your
network.

---

## 6. Crash reports (Sentry)

**What is sent, and when.** Settings, Diagnostics, has a *Share crash reports*
switch, off by default (opt-in); on Windows the installer asks about it on first
install (`/CRASHREPORTS=yes` to opt in on a silent install). With it on, an
official release build that crashes
sends one report to [Sentry](https://sentry.io), a crash-reporting service
operated by Functional Software, Inc. (San Francisco, USA), which processes
it on our behalf. The report is produced by the Sentry native SDK and
contains:

- the stack of the crashing thread and the list of loaded modules with their
  versions, so we can see where it failed;
- on Windows, a minidump of the crashed process: register state and the
  stack memory of its threads, not a full memory image. Stack memory can
  contain fragments of whatever Satellite held at that moment, which in
  principle includes the address of a connected Dish client and, while a
  device shows this PC's screen or plays its sound, a small part of either;
- the Satellite version and a build environment label, the operating system
  name and version, the CPU architecture, and a random event id;
- when the crash went through `abort()` or an uncaught exception, one line
  naming the thread and, where the runtime can tell, the exception type and
  message.

On Windows the SDK's handler is a separate program, `crashpad_handler.exe`,
and its Windows Error Reporting module, `crashpad_wer.dll`, is registered
with Windows (a value under the current user's registry hive) so that a
crash Windows catches first is still handed to the same handler and reported
the same way, with the switch honoured.

It does **not** contain controller input, controller audio, your paired
devices or their keys, your configuration, your user name, or a device
identifier, and Satellite never reports starts, stops, sessions or usage:
the crash is the only event. Sentry sees the public IP address of your PC
when it receives the report, as any web service does; Satellite does not
attach it and we do not use it. Sentry retains crash data for 90 days, then
deletes it. We use Sentry's US region, so the data is stored in the United
States. See Sentry's [privacy policy](https://sentry.io/privacy/) for its
role as a processor.

**Opting out.** Turn *Share crash reports* off. The switch disarms the SDK
immediately, so it stops the very next report, not just later ones, and the
choice persists across restarts and upgrades. Opting out never costs you the
local crash artefacts in section 2. The status line under the switch says
whether this build can send at all.

**Builds that cannot send.** Only official releases from this repository
carry the Sentry address (DSN) that the SDK needs. A source build, a
pull-request build or a fork carries none and cannot upload, whatever the
switch says; the status line says so.

**Symbols.** To make reports readable we upload the debug symbols of official
builds to Sentry at release time. They describe the program, not you.

---

## 7. Diagnostics by email

The Diagnostics page has *Report a problem*. You pick what it is about, write what
happened, and press *Save diagnostics file*. Satellite builds one
file, `dish-diagnostics-satellite-<date>-<time>.json`, with your category and
your words in it, and your browser saves it. Beside the button, *Email
support@tinkernorth.com* opens your own mail app with a subject, your words
and a short summary filled in. Nothing is sent unless you attach the file
yourself and press Send.

**What the file holds:** your category and your words, the Satellite version
and build, the operating system and CPU architecture, the controller
database's versions and last check, the virtual controllers (their type, the
backend that runs them, which features the Dish app said its controller has,
how many input frames arrived and at what rate, how many times a game set
each feedback lane and the last value it set, and the kind and time of the
last output a game sent), the connected Dish apps as "Host 1", "Host 2" with
their protocol version and link state, the counters the Debug page shows, the
backends' status, your settings, and the last 500 log lines.

**What it never holds:** pairing keys, pairing secrets, PINs or the Linux
Wayland screen-picker restore token (`screenRestoreToken`) (each is omitted
from the exported settings, and any occurrence in a log line is replaced by
"[redacted]"), IP addresses (log lines have IPv4
and IPv6 addresses masked), the network interface you chose, the names of your
Cast devices (no log line has them), the names or ids
of your Dish apps and devices (log lines have them replaced by "Host 1",
"Host 2": every device connected or paired, and every one that asked to pair
or opened a session since Satellite started, paired now or not), this PC's
name (log lines have it replaced by "this PC"), nothing from the
microphone or the speaker, and nothing of what was on this PC's screen, what
its sound was or which app a device started. Read the file before you send it;
it is plain JSON.

- **A Dish app may ask Satellite about its own connection.** When you report
  a problem from a paired Dish app, the app may ask Satellite, over the
  paired, encrypted connection and with the same pairing proof every session
  request carries, for a document about that app's own connection, and put
  it in the file the app saves for you. Satellite answers only the app that
  owns the connection, never a stranger and never another paired app. The
  document holds the Satellite version, the platform and how long Satellite
  has run, the backends' status, that connection's virtual controllers (their
  type, backend, features, input counts and the feedback a game set), the
  audio switches this PC grants, the counters the Debug page shows, the
  controller database's versions, and up to 200 log lines about that
  connection: the lines Satellite wrote naming that connection or the app's
  own device id, never a line picked because the name the app chose appears
  in it. It never holds another app's name, id or address (every app that
  asked to pair or opened a session since Satellite started included), this
  PC's name, an IP address, a pairing key, a PIN or any other secret: the
  asking app is called "this connection", every other app "another client"
  and the PC "this PC". Satellite sends it to nobody else; the app, like Satellite,
  sends nothing until you press Send.

---

## 8. Your choices

- **Keep this PC's screen and sound to yourself.** Settings, *Screen and
  sound*, *Allow screen and sound*, off, which it is until you turn it on.
- **Stop crash reports being sent.** Settings, Diagnostics, *Share crash
  reports*, off; or untick it on the Windows installer's Privacy page.
- **Stop the update check.** Settings, Updates; or untick it on the Windows
  installer's Privacy page.
- **Stop the controller database check.** Settings, Updates, *Check for
  controller updates automatically*, off.
- **Unpair a device.** Removing a Dish client from the paired list deletes its
  record and wipes its `sharedKey` from `config.json`, purges any pending
  pairing requests or staged key handshakes for it, closes its active
  sessions and virtual controllers, and ends its picture, sound, and ended
  stream history immediately. Unpairing a GameStream client removes it from
  `gamestream_paired.json`, clears any in-flight pairing state, wipes its
  session keys, and stops any active stream.
- **Uninstall.** The Windows uninstaller removes the program files. The
  configuration in `%APPDATA%\satellite\` and the state under
  `%LOCALAPPDATA%\TinkerNorth\Satellite\` and `%LOCALAPPDATA%\satellite\updates\`
  are left behind so that reinstalling restores your pairings; delete those
  folders by hand to remove everything. On Linux, removing the package leaves
  `~/.config/satellite/`, `~/.local/state/satellite/`, and
  `~/.cache/satellite/updates/` for the same reason. On macOS, remove
  `~/Library/Application Support/satellite/` and `~/Library/Logs/Satellite/` to
  delete all stored state.
- **Verify any of this.** Satellite is free software under
  [LGPL-3.0-or-later](LICENSE). Every claim above is checkable in this
  repository, and you can build the binary yourself.

---

## 9. Children's privacy

Satellite is suitable for general audiences. It collects nothing from anyone,
of any age, beyond the crash report described above, so there is no
children's data for us to hold. If you believe that is wrong in some way we
have not anticipated, contact `privacy@tinkernorth.com`.

---

## 10. International transfers

Crash reports, when enabled, are stored by Sentry in the United States
(section 6). The update check goes to GitHub, also in the United States. The
controller database check goes to dish.tinkernorth.com, served by Amazon
CloudFront from the edge location nearest you, from a bucket in the United
States. Nothing else leaves your machine to us.

---

## 11. Changes to this policy

We will update the *Effective date* at the top whenever this policy changes.
Material changes, such as any new analytics backend, will be made here before
the code ships and called out in that release's notes in
[`CHANGELOG.md`](CHANGELOG.md). Previous versions remain in the git history
of this file.

---

## 12. Contact

- Privacy questions: `privacy@tinkernorth.com`
- Security disclosures: see [`SECURITY.md`](SECURITY.md)
- General contact and bug reports: open an issue in this repository
