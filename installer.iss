; ============================================================================
;  Satellite Inno Setup Installer Script
;  Requires: Inno Setup 6.2+ (https://jrsoftware.org/isinfo.php)
;
;  Build:  pwsh scripts/fetch-redist.ps1 ; iscc installer.iss
;  Output: dist\SatelliteSetup.exe
;
;  Notes:
;    * Authenticode signing wired in via SignTool=signtool (define a
;      signtool program with `iscc /Ssigntool=...` or your CI); see
;      scripts/sign.ps1 for the recipe and the registration line below.
;    * Restart Manager: if satellite.exe is running, it gets closed
;      cleanly (WM_QUERYENDSESSION) instead of taskkill /F so config
;      writes survive an in-place upgrade, and force-closed only if it
;      does not answer.
;    * SetupMutex prevents two installers from racing each other.
;    * SetupLogging=yes preserves logs under %TEMP% so failed installs
;      can be diagnosed remotely.
;    * Autostart is OPT-IN (Flags: unchecked): users actively choose to
;      add the app to startup.
;    * OTA upgrades preserve the user's last autostart / desktop-icon
;      choices via GetPreviousData, instead of clobbering them.
;    * Firewall rules apply to private and domain profiles (public is
;      excluded).
;    * Per-machine install only (PrivilegesRequired=admin): gates
;      ViGEmBus + firewall behind one UAC consent at install time, then
;      the app itself runs asInvoker (see satellite.manifest.in; signed
;      builds also request uiAccess="true", see /DUiAccess=1 below).
;
;  ViGEmBus 1.22.0 (final upstream release, repo archived 2023-11) is
;  bundled as a prerequisite. 1.22.0 is the installer's own version; the
;  driver it lays down is ViGEmBus.sys 1.21.442.0, and that file version is
;  what every comparison here -- and satellite.exe's driver banner -- reads.
;  It creates the virtual gamepads and (from v1.17 on, so v1.22.0
;  included) carries controller motion (gyro / accelerometer) to games
;  via the DualShock 4 extended report. An older ViGEmBus is therefore
;  upgraded, not kept.
;
;  HIDMaestro (user-mode UMDF2 driver, MIT) is the second, optional-but-
;  default backend: it adds virtual DualSense, Switch Pro and DualShock 4 /
;  Xbox 360 identities beyond what ViGEmBus can materialize. There is no
;  standalone driver installer; the bundled satellite-hm-helper.exe embeds
;  the HIDMaestro SDK and `install-driver` deploys it (self-signed cert +
;  pnputil, no reboot). Satellite runs with either driver, both, or none
;  (controller types degrade accordingly).
;
;  The same helper is registered as the LocalSystem service SatelliteHmBroker
;  (demand-start; the SCM's named-pipe trigger or satellite itself starts it,
;  and it exits after five idle minutes). Creating a HIDMaestro device needs
;  an elevated token, and the service is what lets the unelevated satellite
;  get one without a UAC prompt at plug time. Without it satellite falls back
;  to spawning the helper `runas` (one prompt per session).
;
;  Setup installs NO kernel driver for HIDMaestro. One runtime feature does:
;  controller audio (the emulated DualSense / DualShock 4 v2 presenting its
;  own microphone and speaker to Windows) is served over HIDMaestro's
;  bundled WHLK-certified usbip-win2 kernel USB transport, which HIDMaestro
;  installs the first time such a controller is created. That is a first-use
;  event, not a setup event, and Satellite's `controllerAudio` setting
;  (Settings > Controller audio, on by default) turns it off entirely. The
;  per-direction switches beside it only gate the network traffic; that one
;  is what decides whether the transport is ever installed.
;
;  Switches:
;    /VIGEM=auto      (default)  install only if missing or older
;    /VIGEM=bundled              force install even over a newer version
;    /VIGEM=skip                 leave the driver alone entirely
;    /REMOVEVIGEM=yes|no|auto    uninstall-time companion (see bottom)
;    /HIDMAESTRO=auto (default)  deploy/refresh the driver (idempotent)
;    /HIDMAESTRO=bundled         same as auto (kept for switch symmetry)
;    /HIDMAESTRO=skip            leave the driver alone entirely
;    /REMOVEHIDMAESTRO=yes|no|auto  uninstall-time companion (see bottom)
;    /OTA                        signals an in-app self-update; we relaunch
;                                the binary via Restart Manager (no UI)
;    /UPDATECHECK=yes|no         first install: check GitHub for new versions
;                                (default yes; the Privacy page asks otherwise)
;    /CRASHREPORTS=yes|no        first install: send crash reports to Sentry
;                                (default yes; the Privacy page asks otherwise)
;
;  Compile-time switch (iscc):
;    /DUiAccess=1                signed builds only: satellite.exe requests
;                                uiAccess="true" (CMake SATELLITE_UIACCESS=ON),
;                                so Setup accepts only a destination under
;                                Program Files and relocates an install found
;                                elsewhere (docs/PACKAGING.md)
; ============================================================================

#define MyAppName "Satellite"
; Read the authoritative version from /VERSION at preprocess time. Single
; source of truth shared with CMake + src/core/version.h.
#ifndef MyAppVersion
#define VersionFile FileOpen(SourcePath + "VERSION")
#define MyAppVersion Trim(FileRead(VersionFile))
#expr FileClose(VersionFile)
#undef VersionFile
#endif
#define MyAppPublisher "TinkerNorth"
#define MyAppURL "https://github.com/TinkerNorth/satellite"
#define MyAppExeName "satellite.exe"
#define MyAppCopyright "Copyright (c) 2026 TinkerNorth"

; --- Bundled ViGEmBus (see redist/README.md for vendoring notes) ---
#define ViGEmBusVersion "1.22.0"
#define ViGEmBusDriverVersion "1.21.442.0"
#define ViGEmBusInstaller "ViGEmBus_1.22.0_x64_x86_arm64.exe"

; --- Bundled HIDMaestro helper (see redist/README.md; built by
;     `dotnet publish helper/hidmaestro` from the pinned SDK release) ---
#define HmVersion "2.4.3"
#define HmDriverVersion "2.4.3.2031"
#define HmHelperExe "satellite-hm-helper.exe"
#define HmHelperDir "helper\hidmaestro\bin\Release\net10.0-windows10.0.26100.0\win-x64\publish"
#define HmHelperSource HmHelperDir + "\" + HmHelperExe
#define HmProfilesDir "hidmaestro-profiles"

#ifdef UiAccess
#define UiAccessFlag "True"
#else
#define UiAccessFlag "False"
#endif

[Setup]
; Stable AppId: never change this without a migration plan; it's how
; Windows recognises in-place upgrades.
AppId={{B8F3A2E1-7D4C-4E5F-9A1B-3C6D8E0F2A4B}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}/issues
AppUpdatesURL={#MyAppURL}/releases
AppCopyright={#MyAppCopyright}
AppContact={#MyAppURL}/issues
AppComments=Low-latency Xbox controller forwarding over the network. Tray app + web UI at http://localhost:9877.
AppReadmeFile={#MyAppURL}#readme

DefaultDirName={autopf}\{#MyAppName}
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
#ifdef UiAccess
DisableDirPage=no
#endif
OutputDir=dist
OutputBaseFilename=SatelliteSetup
SetupIconFile=icon.ico
UninstallDisplayIcon={app}\{#MyAppExeName}
UninstallDisplayName={#MyAppName} {#MyAppVersion}
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern

; Admin is required to write to Program Files, add firewall rules, and
; install ViGEmBus, but the installed binary runs asInvoker (see
; satellite.manifest.in; signed builds add uiAccess="true", which needs no
; prompt either). One UAC prompt at install, none at runtime.
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0

; Embed version info into SatelliteSetup.exe (Properties > Details).
VersionInfoVersion={#MyAppVersion}
VersionInfoCompany={#MyAppPublisher}
VersionInfoCopyright={#MyAppCopyright}
VersionInfoDescription={#MyAppName} Setup
VersionInfoProductName={#MyAppName}
VersionInfoProductVersion={#MyAppVersion}

; Restart Manager: if satellite.exe is running, ask the OS to close it
; gracefully (sends WM_QUERYENDSESSION; tray.cpp returns TRUE and saves
; config on WM_ENDSESSION). RestartApplications=yes brings the app back up
; after install finishes, replacing the hand-rolled /OTA relaunch.
; force keeps the graceful attempt and adds a terminate for an app that
; never answers it, which is otherwise a failed install (Inno exit 5).
CloseApplications=force
CloseApplicationsFilter=*.exe,*.dll
RestartApplications=yes
; SetupMutex is created and checked by Setup itself, so a second installer
; instance stops instead of racing this one. AppMutex is deliberately not
; set: it only asks the user to close the app by hand, which is what
; CloseApplications does for us.
SetupMutex=TinkerNorth.Satellite.Setup.v1,Global\TinkerNorth.Satellite.Setup.v1

; Log every install/uninstall to %TEMP%\Setup Log YYYY-MM-DD #NNN.txt.
SetupLogging=yes

; PrivilegesRequired=admin combined with the HKCU autostart entry would
; normally trigger a "you're writing to HKCU as an elevated user"
; warning. We suppress it because:
;   (a) we ALSO self-heal at app launch via lifecycle::reconcileAutoStart,
;       which runs asInvoker and so always lands in the right hive; and
;   (b) the common case (user elevates themselves via UAC consent) puts
;       HKCU in the right place anyway. The OTS-elevation edge case is
;       covered by (a).
UsedUserAreasWarning=no

; Code signing (Authenticode). Activated only when iscc is invoked with
; /Ssigntool=... defining the named tool. Example:
;   iscc /Ssigntool=$qsigntool sign /a /fd SHA256 /tr http://timestamp.digicert.com /td SHA256 $f$q installer.iss
; scripts/sign.ps1 wraps that. If $signtool is not defined at iscc-time, the
; SignTool= line below is treated as documentation and the installer is built
; unsigned (which SmartScreen will warn about).
;SignTool=signtool
;SignedUninstaller=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Types]
Name: "full";   Description: "Full installation"
Name: "custom"; Description: "Custom installation"; Flags: iscustom

[Components]
Name: "main";  Description: "Satellite (required)"; Types: full custom; Flags: fixed
Name: "vigem"; Description: "ViGEmBus driver: virtual gamepads, rumble and controller motion (gyro/accelerometer)"; Types: full
Name: "hidmaestro"; Description: "HIDMaestro driver: adds virtual DualSense and Switch Pro controllers (user-mode, no reboot; controller audio later adds a signed kernel USB transport on first use)"; Types: full

[Tasks]
; Autostart is opt-in, matching the Settings > Apps > Startup model.
; ShouldShowAutostartTask hides the task on the OTA path so the user's prior
; choice (stored via SetPreviousData) is preserved.
Name: "autostart"; Description: "Start {#MyAppName} automatically when I sign in"; GroupDescription: "Startup:"; Flags: unchecked; Check: ShouldShowAutostartTask
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked; Check: ShouldShowDesktopIconTask

[Files]
Source: "satellite.exe"; DestDir: "{app}"; Flags: ignoreversion sign; Components: main
; Native C++20 LocalSystem virtual display broker (zero .NET dependency); staged when built.
Source: "satellite-vdisplay-broker.exe"; DestDir: "{app}"; Flags: ignoreversion sign skipifsourcedoesntexist; Components: main
; Optional signed SatelliteVDisplay UMDF2 IddCx driver package (populated when WDK-signed bundle is present).
Source: "redist\vdisplay\*"; DestDir: "{app}\vdisplay"; Flags: ignoreversion recursesubdirs createallsubdirs skipifsourcedoesntexist; Components: main
; Sentry's crash handler is a separate process and its Windows Error Reporting
; module a DLL; only MSVC (vcpkg) builds stage them.
Source: "crashpad_handler.exe"; DestDir: "{app}"; Flags: ignoreversion sign skipifsourcedoesntexist; Components: main
Source: "crashpad_wer.dll"; DestDir: "{app}"; Flags: ignoreversion sign skipifsourcedoesntexist; Components: main
Source: "web\*"; DestDir: "{app}\web"; Flags: ignoreversion recursesubdirs createallsubdirs; Components: main
; LICENSE + README give Programs & Features something to link to and let
; the user open them from the Start Menu without internet.
Source: "LICENSE"; DestDir: "{app}"; Flags: ignoreversion; Components: main
Source: "README.md"; DestDir: "{app}"; Flags: ignoreversion; Components: main
; ViGEmBus prerequisite: only extracted when we'll run it (see ShouldRunViGEm).
Source: "redist\{#ViGEmBusInstaller}"; DestDir: "{tmp}"; Flags: deleteafterinstall; Components: vigem; Check: ShouldRunViGEm
; HIDMaestro helper: installed beside satellite.exe (the app spawns it for
; controller lifecycle), and also runs the driver deploy at ssPostInstall.
Source: "{#HmHelperSource}"; DestDir: "{app}"; DestName: "{#HmHelperExe}"; Flags: ignoreversion sign; Components: hidmaestro
; Satellite's copies of seven HIDMaestro catalog profiles, cut at the helper's
; publish from the pinned catalog files; the helper loads them from this folder.
Source: "{#HmHelperDir}\{#HmProfilesDir}\*.json"; DestDir: "{app}\{#HmProfilesDir}"; Flags: ignoreversion; Components: hidmaestro
Source: "redist\hidmaestro\LICENSE"; DestDir: "{app}"; DestName: "LICENSE-HIDMaestro.txt"; Flags: ignoreversion; Components: hidmaestro
Source: "redist\hidmaestro\THIRD-PARTY-NOTICES.txt"; DestDir: "{app}"; DestName: "THIRD-PARTY-NOTICES-HIDMaestro.txt"; Flags: ignoreversion; Components: hidmaestro

[Dirs]
; Pre-create the LocalAppData tree the app uses for dumps + logs, with
; the user's standard ACLs (no special permissions needed since the
; app runs asInvoker). Inno Setup's {localappdata} resolves to the
; user being installed-for, which is correct here.
Name: "{localappdata}\TinkerNorth\Satellite\dumps"; Flags: uninsneveruninstall
Name: "{localappdata}\TinkerNorth\Satellite\logs";  Flags: uninsneveruninstall

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Comment: "Start {#MyAppName} (system tray app, web UI at http://localhost:9877)"
Name: "{group}\{#MyAppName} Web UI"; Filename: "http://localhost:9877"; Comment: "Open the Satellite web UI in your default browser"
Name: "{group}\{cm:UninstallProgram,{#MyAppName}}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Comment: "Start {#MyAppName} (system tray app, web UI at http://localhost:9877)"; Tasks: desktopicon

[Registry]
; Autostart entry. Quoted path mitigates the classic C:\Program.exe
; planting attack. Value name "Satellite" matches the constant in
; src/platform/windows/config.cpp::kRunValueName: if you change one,
; change the other (and add a migration). uninsdeletevalue cleans it
; up on uninstall; the app's setAutoStart(false) cleans it up on
; user opt-out.
Root: HKCU; Subkey: "SOFTWARE\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "{#MyAppName}"; ValueData: """{app}\{#MyAppExeName}"""; Flags: uninsdeletevalue; Tasks: autostart
; Windows Error Reporting keeps its own minidump for the crashes that never
; reach the app's in-process handlers (fast-fails), in the same folder and
; under the same cap as the app's own dumps.
Root: HKLM; Subkey: "SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\{#MyAppExeName}"; ValueType: expandsz; ValueName: "DumpFolder"; ValueData: "%LOCALAPPDATA%\TinkerNorth\Satellite\dumps"; Flags: uninsdeletekey
Root: HKLM; Subkey: "SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\{#MyAppExeName}"; ValueType: dword; ValueName: "DumpType"; ValueData: 1; Flags: uninsdeletekey
Root: HKLM; Subkey: "SOFTWARE\TinkerNorth\Satellite\InstallDefaults"; ValueType: none; Flags: uninsdeletekey; Check: WritesInstallDefaults
Root: HKLM; Subkey: "SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\{#MyAppExeName}"; ValueType: dword; ValueName: "DumpCount"; ValueData: 10; Flags: uninsdeletekey

[Run]
; Firewall rules apply to private + domain profiles. Public is excluded so
; the LAN-discovery beacon doesn't broadcast on untrusted Wi-Fi. The
; add-then-delete pattern keeps the rule list idempotent across upgrades.

; The admin web UI (TCP 9877) binds loopback only (webserver.cpp), so no
; inbound rule is ADDED. The delete stays: upgrades must drop the allow rule
; older installers created.
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite HTTP"""; Flags: runhidden; StatusMsg: "Removing stale HTTP firewall rule..."

Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite UDP"""; Flags: runhidden; StatusMsg: "Resetting firewall (UDP)..."
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall add rule name=""Satellite UDP"" dir=in action=allow protocol=UDP localport=9876 program=""{app}\{#MyAppExeName}"" profile=private,domain"; Flags: runhidden; StatusMsg: "Configuring firewall (UDP)..."

; The screen and its sound. The app opens the port only while the operator allows
; the screen, which is off until they switch it on.
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite Screen"""; Flags: runhidden; StatusMsg: "Resetting firewall (Screen)..."
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall add rule name=""Satellite Screen"" dir=in action=allow protocol=UDP localport=9880 program=""{app}\{#MyAppExeName}"" profile=private,domain"; Flags: runhidden; StatusMsg: "Configuring firewall (Screen)..."

; Protocol-0's plaintext pairing listener (TCP 9878) is gone — pairing rides
; the HTTPS client API (9443) — so no rule is ADDED for it anymore. The delete
; stays: upgrades over pre-protocol-1 installs must close the stale hole.
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite Pairing"""; Flags: runhidden; StatusMsg: "Removing stale pairing firewall rule..."

Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite Discovery"""; Flags: runhidden; StatusMsg: "Resetting firewall (Discovery)..."
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall add rule name=""Satellite Discovery"" dir=in action=allow protocol=UDP localport=9879 program=""{app}\{#MyAppExeName}"" profile=private,domain"; Flags: runhidden; StatusMsg: "Configuring firewall (Discovery)..."

Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite mDNS"""; Flags: runhidden; StatusMsg: "Resetting firewall (mDNS)..."
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall add rule name=""Satellite mDNS"" dir=in action=allow protocol=UDP localport=5353 program=""{app}\{#MyAppExeName}"" profile=private,domain"; Flags: runhidden; StatusMsg: "Configuring firewall (mDNS discovery)..."

Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite Client TLS"""; Flags: runhidden; StatusMsg: "Resetting firewall (Client TLS)..."
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall add rule name=""Satellite Client TLS"" dir=in action=allow protocol=TCP localport=9443 program=""{app}\{#MyAppExeName}"" profile=private,domain"; Flags: runhidden; StatusMsg: "Configuring firewall (Client TLS)..."

; Interactive install: normal "Launch Satellite?" tickbox on the finish page.
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#MyAppName}}"; Flags: shellexec nowait postinstall skipifsilent
; In-app update (/OTA): the finish-page entry above is skipped because Setup
; is silent, and RestartApplications only restarts what Restart Manager
; closed -- the app closed itself before Setup started. runasoriginaluser
; keeps the relaunched app at the invoking user's integrity, matching how
; the autostart entry runs it (see satellite.manifest.in: asInvoker, plus
; uiAccess="true" in signed builds).
Filename: "{app}\{#MyAppExeName}"; Flags: shellexec nowait runasoriginaluser; Check: WantsOTARelaunch

[UninstallRun]
; Best-effort graceful shutdown first (WM_CLOSE via taskkill), then
; force-kill as fallback after 3 seconds. Replaces the prior
; unconditional /F which skipped saveConfig.
Filename: "{sys}\taskkill.exe"; Parameters: "/IM {#MyAppExeName}"; Flags: runhidden; RunOnceId: "CloseSatellite"
Filename: "{sys}\timeout.exe"; Parameters: "/T 3 /NOBREAK"; Flags: runhidden; RunOnceId: "WaitSatellite"
Filename: "{sys}\taskkill.exe"; Parameters: "/F /IM {#MyAppExeName}"; Flags: runhidden; RunOnceId: "ForceSatellite"

Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite HTTP"""; Flags: runhidden; RunOnceId: "FwHTTP"
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite UDP"""; Flags: runhidden; RunOnceId: "FwUDP"
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite Screen"""; Flags: runhidden; RunOnceId: "FwScreen"
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite Pairing"""; Flags: runhidden; RunOnceId: "FwPair"
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite Discovery"""; Flags: runhidden; RunOnceId: "FwDisc"
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite mDNS"""; Flags: runhidden; RunOnceId: "FwMDNS"
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""Satellite Client TLS"""; Flags: runhidden; RunOnceId: "FwClientTLS"
; Do NOT uninstall ViGEmBus here. Other apps (DS4Windows, BetterJoy,
; MoonDeck-Buddy, etc.) share the driver and would break. Users who want to
; remove it can opt in via the wizard's confirmation dialog (see
; CurUninstallStepChanged).

[UninstallDelete]
; Don't leave behind empty %APPDATA% / %LOCALAPPDATA% trees. Logs and
; dumps under LocalAppData stick around (uninsneveruninstall on [Dirs]) so
; a user reinstalling after a crash still has the dump file.
Type: files;          Name: "{userappdata}\satellite\config.json"
Type: dirifempty;     Name: "{userappdata}\satellite"

[Code]
// OTA relaunch flag: satellite.exe spawns this installer with
// `/VERYSILENT /OTA` for an in-app update and closes itself, so nothing
// else would bring it back. Gates the [Run] relaunch and suppresses the
// driver notices, which have no operator to read them.

function WantsOTARelaunch: Boolean;
var
    i: Integer;
    Up: String;
begin
    Result := False;
    for i := 1 to ParamCount do begin
        Up := Uppercase(ParamStr(i));
        if (Up = '/OTA') or (Up = '-OTA') then begin
            Result := True;
            Exit;
        end;
    end;
end;

// Previous-install awareness.
// On upgrade (OTA or manual re-run), the "Start with Windows" and "Desktop
// icon" toggles preserve the prior choice instead of resetting to the
// unchecked default. Inno Setup gives two hooks:
//   1. RegisterPreviousData writes a string into the installer's metadata
//      under the AppId, persisted across runs.
//   2. GetPreviousData reads it back at the start of the next install.
// They remember which optional tasks the user enabled, then those tasks are
// hidden from the Tasks page on upgrade so the Flags: unchecked default
// doesn't silently reset them. The user can still toggle them from the app's
// UI / Programs & Features.

var
    PreviousAutostart: Boolean;
    PreviousDesktopIcon: Boolean;
    IsFirstInstall: Boolean;

const
    BrokerServiceName = 'SatelliteHmBroker';
    BrokerPipeName = 'satellite-hm-broker';
    BrokerServiceSddl = 'D:(A;;CCLCSWRPWPDTLOCRRC;;;SY)(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;BA)(A;;CCLCSWRPLOCRRC;;;IU)(A;;CCLCSWLOCRRC;;;SU)S:(AU;FA;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;WD)';

function BrokerServiceExists: Boolean;
begin
    Result := RegKeyExists(HKEY_LOCAL_MACHINE, 'SYSTEM\CurrentControlSet\Services\' + BrokerServiceName);
end;

procedure RunSc(const Args: String);
var
    ResultCode: Integer;
begin
    Exec(ExpandConstant('{sys}\sc.exe'), Args, '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Log('sc.exe ' + Args + ' -> ' + IntToStr(ResultCode));
end;

procedure StopBrokerService;
var
    ResultCode: Integer;
begin
    if BrokerServiceExists then begin
        RunSc('stop ' + BrokerServiceName);
        Sleep(1500);
    end;
    Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM satellite-hm-helper.exe', '', SW_HIDE,
         ewWaitUntilTerminated, ResultCode);
end;

procedure RemoveBrokerService;
begin
    if not BrokerServiceExists then Exit;
    StopBrokerService;
    RunSc('delete ' + BrokerServiceName);
end;

procedure RegisterBrokerService;
var
    BinPath: String;
begin
    BinPath := '"\"' + ExpandConstant('{app}\satellite-hm-helper.exe') + '\" service"';
    if BrokerServiceExists then
        RunSc('config ' + BrokerServiceName + ' binPath= ' + BinPath + ' start= demand obj= LocalSystem DisplayName= "Satellite Controller Broker"')
    else
        RunSc('create ' + BrokerServiceName + ' binPath= ' + BinPath + ' start= demand obj= LocalSystem DisplayName= "Satellite Controller Broker"');
    RunSc('description ' + BrokerServiceName + ' "Creates Satellite''s virtual HIDMaestro controllers for the signed-in user so Satellite never needs to run elevated. Starts on demand and exits when idle."');
    RunSc('sdset ' + BrokerServiceName + ' ' + BrokerServiceSddl);
    RunSc('triggerinfo ' + BrokerServiceName + ' start/namedpipe/' + BrokerPipeName);
    RunSc('failure ' + BrokerServiceName + ' reset= 86400 actions= restart/5000/restart/30000//');
end;

function ShouldShowAutostartTask: Boolean;
begin
    // Show the autostart task ONLY on a first install. On upgrade we
    // honour the user's previous decision via [Registry] persistence
    // (the HKCU\Run value either still exists or doesn't).
    Result := IsFirstInstall;
end;

function ShouldShowDesktopIconTask: Boolean;
begin
    Result := IsFirstInstall;
end;

procedure RegisterPreviousData(PreviousDataKey: Integer);
begin
    SetPreviousData(PreviousDataKey, 'Autostart',
        IntToStr(Ord(WizardIsTaskSelected('autostart') or PreviousAutostart)));
    SetPreviousData(PreviousDataKey, 'DesktopIcon',
        IntToStr(Ord(WizardIsTaskSelected('desktopicon') or PreviousDesktopIcon)));
end;

// ViGEmBus prerequisite handling.
// Auto-detect logic at wizard start, against the bundled DRIVER version
// (ViGEmBusDriverVersion) because what we probe is ViGEmBus.sys itself:
//    detected == bundled    -> skip
//    detected <  bundled    -> upgrade
//    detected >  bundled    -> keep user's (do not downgrade)
//    detected == ''         -> install bundled
// /VIGEM=skip and /VIGEM=bundled override the auto-decision. Unchecking the
// "ViGEmBus driver" component on the Components page is equivalent to
// /VIGEM=skip for that run.

const
    NefariusRegKey = 'SOFTWARE\Nefarius Software Solutions\ViGEm Bus Driver';

var
    VigemMode: String;          // 'auto' | 'bundled' | 'skip'
    HmMode: String;             // 'auto' | 'bundled' | 'skip'
    DetectedVigemVersion: String;
    DetectedHmVersion: String;
    DetectedHm: Boolean;
    RebootNeeded: Boolean;
    StatusLabel: TNewStaticText;
    PrivacyPage: TInputOptionWizardPage;
    PrivacyLink: TNewStaticText;
    PrivacyNote: TNewStaticText;
    InstallStamp: String;
    UpdateCheckSwitch: String;
    CrashReportsSwitch: String;

function ParseDriverSwitch(const Prefix: String): String;
var
    i, PrefixLen: Integer;
    P, Up: String;
begin
    Result := 'auto';
    PrefixLen := Length(Prefix);
    for i := 1 to ParamCount do begin
        P := ParamStr(i);
        Up := Uppercase(P);
        if Copy(Up, 1, PrefixLen) = Prefix then
            Result := Lowercase(Trim(Copy(P, PrefixLen + 1, MaxInt)));
    end;
    if (Result <> 'auto') and (Result <> 'bundled') and (Result <> 'skip') then
        Result := 'auto';
end;

function ParseVigemSwitch: String;
begin
    Result := ParseDriverSwitch('/VIGEM=');
end;

function ParseHmSwitch: String;
begin
    Result := ParseDriverSwitch('/HIDMAESTRO=');
end;

const
    PrivacyPolicyUrl = 'https://github.com/TinkerNorth/satellite/blob/main/PRIVACY.md';
    InstallDefaultsKey = 'SOFTWARE\TinkerNorth\Satellite\InstallDefaults';

function ParseYesNoSwitch(const Prefix: String): String;
var
    i, PrefixLen: Integer;
    P, Up: String;
begin
    Result := '';
    PrefixLen := Length(Prefix);
    for i := 1 to ParamCount do begin
        P := ParamStr(i);
        Up := Uppercase(P);
        if Copy(Up, 1, PrefixLen) = Prefix then
            Result := Lowercase(Trim(Copy(P, PrefixLen + 1, MaxInt)));
    end;
    if (Result <> 'yes') and (Result <> 'no') then
        Result := '';
end;

function WritesInstallDefaults: Boolean;
begin
    Result := (not WantsOTARelaunch) and (IsFirstInstall or (UpdateCheckSwitch <> '') or (CrashReportsSwitch <> ''));
end;

function PrivacyChoice(const SwitchValue: String; Index: Integer; DefaultValue: Boolean): Boolean;
begin
    if SwitchValue <> '' then
        Result := (SwitchValue = 'yes')
    else if PrivacyPage <> nil then
        Result := PrivacyPage.Values[Index]
    else
        Result := DefaultValue;
end;

function YesNo(Value: Boolean): String;
begin
    if Value then
        Result := 'yes'
    else
        Result := 'no';
end;

procedure OpenPrivacyPolicy(Sender: TObject);
var
    ResultCode: Integer;
begin
    ShellExecAsOriginalUser('open', PrivacyPolicyUrl, '', '', SW_SHOWNORMAL, ewNoWait, ResultCode);
end;

procedure WriteInstallDefaults;
var
    UpdateCheck, CrashReports: Boolean;
begin
    UpdateCheck := PrivacyChoice(UpdateCheckSwitch, 0, True);
    CrashReports := PrivacyChoice(CrashReportsSwitch, 1, False);
    RegWriteStringValue(HKEY_LOCAL_MACHINE, InstallDefaultsKey, 'Stamp', InstallStamp);
    RegWriteDWordValue(HKEY_LOCAL_MACHINE, InstallDefaultsKey, 'AutoCheckUpdates', Ord(UpdateCheck));
    RegWriteDWordValue(HKEY_LOCAL_MACHINE, InstallDefaultsKey, 'CrashReports', Ord(CrashReports));
    Log('Privacy: install defaults ' + InstallStamp + ': update check ' + YesNo(UpdateCheck) + ', crash reports ' + YesNo(CrashReports));
end;

procedure CreatePrivacyPage;
begin
    PrivacyPage := CreateInputOptionPage(wpSelectTasks, 'Privacy', 'What leaves this PC',
        'Satellite runs on this PC and talks to your own Dish devices over your own network. '
        + 'It sends them this PC''s screen and sound only if you turn that on later in Settings. '
        + 'It sends three things to the internet, and you can turn each off in Settings: a check against GitHub Releases for new versions, '
        + 'a check at dish.tinkernorth.com for a newer controller list, '
        + 'and, when Satellite crashes, one crash report to Sentry carrying the stack trace and the Satellite and Windows versions. '
        + 'Nothing else is sent: no telemetry, no analytics, no account.',
        False, False);
    PrivacyPage.Add('Check GitHub for new versions automatically');
    PrivacyPage.Add('Send a crash report to Sentry when Satellite crashes');
    PrivacyPage.Values[0] := True;
    PrivacyPage.Values[1] := False;
    if UpdateCheckSwitch <> '' then
        PrivacyPage.Values[0] := (UpdateCheckSwitch = 'yes');
    if CrashReportsSwitch <> '' then
        PrivacyPage.Values[1] := (CrashReportsSwitch = 'yes');

    PrivacyLink := TNewStaticText.Create(PrivacyPage);
    PrivacyLink.Parent := PrivacyPage.Surface;
    PrivacyLink.Caption := 'Full privacy policy: ' + PrivacyPolicyUrl;
    PrivacyLink.Cursor := crHand;
    PrivacyLink.Font.Color := clBlue;
    PrivacyLink.Font.Style := [fsUnderline];
    PrivacyLink.OnClick := @OpenPrivacyPolicy;
    PrivacyPage.CheckListBox.Height := PrivacyPage.CheckListBox.Height - PrivacyLink.Height - ScaleY(12);
    PrivacyLink.Left := PrivacyPage.CheckListBox.Left;
    PrivacyLink.Top := PrivacyPage.CheckListBox.Top + PrivacyPage.CheckListBox.Height + ScaleY(8);

    if not IsFirstInstall then begin
        PrivacyPage.CheckListBox.Visible := False;
        PrivacyNote := TNewStaticText.Create(PrivacyPage);
        PrivacyNote.Parent := PrivacyPage.Surface;
        PrivacyNote.AutoSize := False;
        PrivacyNote.WordWrap := True;
        PrivacyNote.Left := PrivacyPage.CheckListBox.Left;
        PrivacyNote.Top := PrivacyPage.CheckListBox.Top;
        PrivacyNote.Width := PrivacyPage.CheckListBox.Width;
        PrivacyNote.Height := ScaleY(40);
        PrivacyNote.Caption := 'This upgrade keeps your current choices. Change them any time under Settings in the Satellite dashboard.';
    end;
end;

function GetInstalledVigemVersion: String;
var
    V, SysPath: String;
begin
    Result := '';
    // The driver file is the source of truth: registry remnants from a
    // half-uninstalled ViGEmBus must not mask a missing driver.
    SysPath := ExpandConstant('{sys}\drivers\ViGEmBus.sys');
    if not FileExists(SysPath) then
        Exit;
    if GetVersionNumbersString(SysPath, V) then
        Result := V
    else if RegQueryStringValue(HKEY_LOCAL_MACHINE, NefariusRegKey, 'Version', V) then
        Result := V;
end;

function CompareVigemVersion(Installed, Bundled: String): Integer;
var
    IP, BP: Int64;
begin
    if not StrToVersion(Installed, IP) then IP := 0;
    if not StrToVersion(Bundled, BP) then BP := 0;
    Result := ComparePackedVersion(IP, BP);
end;

// HIDMaestro is UMDF2: its installed driver version lives in the DriverStore
// INF's DriverVer line, the same source satellite.exe's probe reads.
function ParseInfDriverVer(const InfPath: String): String;
var
    Lines: TArrayOfString;
    i, j, CommaPos, StartPos, EndPos, Len: Integer;
    Line, Tail, Ver: String;
    PackedVer: Int64;
begin
    Result := '';
    if not FileExists(InfPath) then
        Exit;
    if not LoadStringsFromFile(InfPath, Lines) then
        Exit;
    for i := 0 to GetArrayLength(Lines) - 1 do begin
        Line := Trim(Lines[i]);
        if (Length(Line) < 9) or (not SameText(Copy(Line, 1, 9), 'DriverVer')) then
            Continue;
        j := 10;
        Len := Length(Line);
        while (j <= Len) and ((Line[j] = ' ') or (Line[j] = #9)) do
            Inc(j);
        if (j > Len) or (Line[j] <> '=') then
            Continue;
        Tail := Copy(Line, j + 1, MaxInt);
        CommaPos := Pos(',', Tail);
        if CommaPos = 0 then
            Continue;
        StartPos := CommaPos + 1;
        Len := Length(Tail);
        while (StartPos <= Len) and ((Tail[StartPos] = ' ') or (Tail[StartPos] = #9)) do
            Inc(StartPos);
        EndPos := StartPos;
        while (EndPos <= Len) and (((Tail[EndPos] >= '0') and (Tail[EndPos] <= '9')) or (Tail[EndPos] = '.')) do
            Inc(EndPos);
        if (EndPos > StartPos) and (Tail[StartPos] <> '.') then begin
            Ver := Copy(Tail, StartPos, EndPos - StartPos);
            if StrToVersion(Ver, PackedVer) then begin
                Result := Ver;
                Exit;
            end;
        end;
    end;
end;

function GetInstalledHmDriverVersion: String;
var
    Repo, InfPath, Candidate: String;
    FindRec: TFindRec;
begin
    Result := '';
    Repo := ExpandConstant('{sys}\DriverStore\FileRepository');
    if not FindFirst(Repo + '\hidmaestro.inf_*', FindRec) then
        Exit;
    try
        repeat
            if (FindRec.Attributes and FILE_ATTRIBUTE_DIRECTORY) <> 0 then begin
                InfPath := Repo + '\' + FindRec.Name + '\hidmaestro.inf';
                Candidate := ParseInfDriverVer(InfPath);
                if (Candidate <> '') and ((Result = '') or (CompareVigemVersion(Candidate, Result) > 0)) then
                    Result := Candidate;
            end;
        until not FindNext(FindRec);
    finally
        FindClose(FindRec);
    end;
end;

// The SDK also writes HKLM\SOFTWARE\HIDMaestro after a successful deploy,
// which serves as a fallback presence check when no INF version is readable.
function IsHidMaestroInstalled: Boolean;
begin
    Result := RegKeyExists(HKEY_LOCAL_MACHINE, 'SOFTWARE\HIDMaestro');
end;

// The deploy is idempotent with a same-version fast path inside the SDK, so
// 'auto' runs it whenever the component is selected: fresh installs deploy,
// upgrades refresh the embedded driver to this build's pinned release.
function ShouldRunHidMaestro: Boolean;
begin
    Result := False;
    if HmMode = 'skip' then Exit;
    if not WizardIsComponentSelected('hidmaestro') then Exit;
    Result := True;
end;

function ShouldRegisterBroker: Boolean;
begin
    Result := ShouldRunHidMaestro;
end;

// Returns True iff we should run the bundled ViGEmBus installer.
// Used both by the [Files] Check= (gates extraction) and the post-install
// step (gates execution). Both must agree.
function ShouldRunViGEm: Boolean;
var
    Cmp: Integer;
begin
    Result := False;
    if VigemMode = 'skip' then Exit;
    if not WizardIsComponentSelected('vigem') then Exit;
    if VigemMode = 'bundled' then begin
        Result := True;
        Exit;
    end;
    // 'auto': install only if missing or older than bundled
    if DetectedVigemVersion = '' then begin
        Result := True;
        Exit;
    end;
    Cmp := CompareVigemVersion(DetectedVigemVersion, '{#ViGEmBusDriverVersion}');
    Result := (Cmp < 0);
end;

function StatusText: String;
var
    Cmp: Integer;
    Detail: String;
begin
    Result := 'ViGEmBus is the kernel driver Satellite uses to create virtual'
            + ' gamepads on this PC. It also delivers rumble and controller'
            + ' motion (gyro / accelerometer) to your games.' + #13#10;

    if DetectedVigemVersion = '' then
        Detail := 'Not detected here. The bundled v' + '{#ViGEmBusVersion}' + ' (driver v' + '{#ViGEmBusDriverVersion}' + ') will be installed.'
    else begin
        Cmp := CompareVigemVersion(DetectedVigemVersion, '{#ViGEmBusDriverVersion}');
        if Cmp < 0 then
            Detail := 'Driver v' + DetectedVigemVersion + ' detected. Will upgrade to the bundled v' + '{#ViGEmBusVersion}' + ' (driver v' + '{#ViGEmBusDriverVersion}' + '; older builds cannot pass controller motion).'
        else if Cmp = 0 then
            Detail := 'Driver v' + DetectedVigemVersion + ' already installed (the bundled v' + '{#ViGEmBusVersion}' + ' carries the same). Will skip.'
        else
            Detail := 'Driver v' + DetectedVigemVersion + ' detected, newer than the bundled v' + '{#ViGEmBusDriverVersion}' + '. Keeping yours.';
    end;
    Result := Result + Detail;

    if VigemMode = 'skip' then
        Result := Result + #13#10 + 'Override active: /VIGEM=skip. The driver will not be touched.'
    else if VigemMode = 'bundled' then
        Result := Result + #13#10 + 'Override active: /VIGEM=bundled. The bundled installer runs regardless of version.'
    else
        Result := Result + #13#10 + 'Default: install or upgrade as above. To skip, uncheck the component above or pass /VIGEM=skip.';

    Result := Result + #13#10 + #13#10
            + 'HIDMaestro is a user-mode driver that adds virtual DualSense and'
            + ' Switch Pro controllers (and covers DualShock 4 / Xbox 360 when'
            + ' ViGEmBus is absent). No reboot needed. Setup also registers the'
            + ' Satellite Controller Broker service so no elevation prompt is'
            + ' needed when a controller connects.' + #13#10;
    if not DetectedHm then
        Detail := 'Not detected here. The bundled v' + '{#HmVersion}' + ' (driver v' + '{#HmDriverVersion}' + ') will be deployed.'
    else if DetectedHmVersion <> '' then begin
        Cmp := CompareVigemVersion(DetectedHmVersion, '{#HmDriverVersion}');
        if Cmp < 0 then
            Detail := 'Driver v' + DetectedHmVersion + ' detected. Will upgrade to the bundled v' + '{#HmVersion}' + ' (driver v' + '{#HmDriverVersion}' + ') without a reboot (or beside it while another program''s controllers still use it).'
        else if Cmp = 0 then
            Detail := 'Driver v' + DetectedHmVersion + ' already installed (the bundled v' + '{#HmVersion}' + ' carries the same).'
        else
            Detail := 'Driver v' + DetectedHmVersion + ' detected, newer than the bundled v' + '{#HmDriverVersion}' + '. Keeping yours.';
    end else
        Detail := 'Already deployed here; the bundled v' + '{#HmVersion}' + ' (driver v' + '{#HmDriverVersion}' + ') upgrades an older driver'
                + ' (beside it while another program''s controllers still use it) and never downgrades a newer one.';
    Result := Result + Detail;
    if HmMode = 'skip' then
        Result := Result + #13#10 + 'Override active: /HIDMAESTRO=skip. The driver will not be touched.';
    // Setup installs no kernel driver here; controller audio does, on first
    // use, and the user can turn it off before ever connecting a controller.
    Result := Result + #13#10 + #13#10
            + 'Controller audio: an emulated DualSense or DualShock 4 v2 can also'
            + ' present its own microphone and speaker to Windows. That needs'
            + ' HIDMaestro''s bundled WHLK-certified usbip-win2 kernel USB'
            + ' transport, which installs the first time such a controller is'
            + ' created, not during setup. Satellite''s Settings page can turn'
            + ' Controller audio off (it is on by default); with it off the'
            + ' transport is never installed.';
end;

const
    UiAccessBuild = {#UiAccessFlag};

var
    PreviousAppDir: String;
    RelocateFrom: String;

function IsUiAccessTrustedDir(const Dir: String): Boolean;
var
    D, Pf, Pf32: String;
begin
    D := AddBackslash(Dir);
    Pf := AddBackslash(ExpandConstant('{commonpf}'));
    Pf32 := AddBackslash(ExpandConstant('{commonpf32}'));
    Result := SameText(Copy(D, 1, Length(Pf)), Pf) or SameText(Copy(D, 1, Length(Pf32)), Pf32);
end;

function IsSameDir(const A, B: String): Boolean;
begin
    Result := SameText(AddBackslash(A), AddBackslash(B));
end;

function ReadPreviousAppDir: String;
var
    Key, Dir: String;
begin
    Key := ExpandConstant('SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{#SetupSetting("AppId")}_is1');
    Dir := '';
    if not RegQueryStringValue(HKEY_LOCAL_MACHINE, Key, 'Inno Setup: App Path', Dir) or (Dir = '') then begin
        Dir := '';
        RegQueryStringValue(HKEY_LOCAL_MACHINE, Key, 'InstallLocation', Dir);
    end;
    Result := Dir;
end;

function UiAccessDirMessage: String;
begin
    Result := 'This signed build of Satellite runs with the Windows UIAccess'
            + ' accessibility privilege, which Windows grants only to programs'
            + ' installed under Program Files. Choose a folder under Program'
            + ' Files, such as ' + ExpandConstant('{commonpf}\{#MyAppName}') + '.';
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
    Result := True;
    if UiAccessBuild then begin
        if (CurPageID = wpSelectDir) and not IsUiAccessTrustedDir(WizardDirValue) then begin
            Log('UIAccess build: refusing destination outside Program Files: ' + WizardDirValue);
            SuppressibleMsgBox(UiAccessDirMessage, mbError, MB_OK, IDOK);
            Result := False;
        end;
    end;
end;

function ShouldSkipPage(PageID: Integer): Boolean;
begin
    Result := False;
    if UiAccessBuild then
        Result := (PageID = wpSelectDir) and (PreviousAppDir <> '') and (RelocateFrom = '');
end;

function InitializeSetup: Boolean;
var
    Existing: String;
begin
    // Detect prior install via the same AppId so we can hide the task page
    // knobs on upgrade (see ShouldShow*Task).
    Existing := '';
    RegQueryStringValue(HKEY_LOCAL_MACHINE,
        ExpandConstant('SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{#SetupSetting("AppId")}_is1'),
        'DisplayVersion', Existing);
    IsFirstInstall := (Existing = '');

    // Read the persisted task choices so RegisterPreviousData can re-write them.
    PreviousAutostart := (GetPreviousData('Autostart', '0') = '1');
    PreviousDesktopIcon := (GetPreviousData('DesktopIcon', '0') = '1');
    InstallStamp := GetDateTimeString('yyyymmddhhnnss', #0, #0) + '-' + IntToStr(Random(1000000));
    UpdateCheckSwitch := ParseYesNoSwitch('/UPDATECHECK=');
    CrashReportsSwitch := ParseYesNoSwitch('/CRASHREPORTS=');

    if UiAccessBuild then begin
        PreviousAppDir := ReadPreviousAppDir;
        if (PreviousAppDir <> '') and not IsUiAccessTrustedDir(PreviousAppDir) then begin
            RelocateFrom := PreviousAppDir;
            Log('UIAccess build: previous install is outside Program Files, relocating from ' + RelocateFrom);
        end;
    end;
    Result := True;
end;

procedure InitializeWizard;
begin
    VigemMode := ParseVigemSwitch;
    HmMode := ParseHmSwitch;
    DetectedVigemVersion := GetInstalledVigemVersion;
    DetectedHmVersion := GetInstalledHmDriverVersion;
    DetectedHm := (DetectedHmVersion <> '') or IsHidMaestroInstalled;
    RebootNeeded := False;
    Log('ViGEmBus: detected driver "' + DetectedVigemVersion + '", bundled driver ' + '{#ViGEmBusDriverVersion}' + ', mode ' + VigemMode);
    Log('HIDMaestro: deployed=' + IntToStr(Ord(DetectedHm)) + ', detected driver "' + DetectedHmVersion + '", bundled SDK ' + '{#HmVersion}' + ' (driver ' + '{#HmDriverVersion}' + '), mode ' + HmMode);

    // Two driver paragraphs now share the caption; shrink the list a little
    // so the taller label still fits the components page.
    WizardForm.ComponentsList.Height := WizardForm.ComponentsList.Height - ScaleY(48);
    StatusLabel := TNewStaticText.Create(WizardForm);
    StatusLabel.Parent := WizardForm.SelectComponentsPage;
    StatusLabel.AutoSize := False;
    StatusLabel.WordWrap := True;
    StatusLabel.Left := WizardForm.ComponentsList.Left;
    StatusLabel.Width := WizardForm.ComponentsList.Width;
    StatusLabel.Top := WizardForm.ComponentsList.Top + WizardForm.ComponentsList.Height + ScaleY(8);
    StatusLabel.Height := ScaleY(120);
    StatusLabel.Caption := StatusText;

    if RelocateFrom <> '' then begin
        if IsSameDir(WizardForm.DirEdit.Text, RelocateFrom) then
            WizardForm.DirEdit.Text := ExpandConstant('{autopf}\{#MyAppName}');
        Log('UIAccess build: proposed destination for the relocation: ' + WizardForm.DirEdit.Text);
    end;
    CreatePrivacyPage;
end;

const
    VigemBusyCode = 1618;
    VigemMaxAttempts = 4;
    VigemRetryDelayMs = 8000;

procedure DriverNotice(const Msg: String; Typ: TMsgBoxType);
begin
    if WantsOTARelaunch then
        Log('driver notice (OTA, suppressed): ' + Msg)
    else
        MsgBox(Msg, Typ, MB_OK);
end;

procedure RunBundledViGEm;
var
    InstallerPath: String;
    ResultCode: Integer;
    Msg: String;
    Attempt: Integer;
begin
    InstallerPath := ExpandConstant('{tmp}\{#ViGEmBusInstaller}');
    WizardForm.StatusLabel.Caption := 'Installing ViGEmBus driver (this can take a minute)...';
    WizardForm.FilenameLabel.Caption := '{#ViGEmBusInstaller}';

    Attempt := 0;
    repeat
        Inc(Attempt);
        if not Exec(InstallerPath, '/quiet /norestart', '', SW_HIDE, ewWaitUntilTerminated, ResultCode) then begin
            DriverNotice('Could not launch the bundled ViGEmBus installer. Satellite ' +
                   'will still install, but you must install ViGEmBus manually ' +
                   'before connecting a sender.' + #13#10 + #13#10 +
                   'Get it from: https://github.com/nefarius/ViGEmBus/releases',
                   mbInformation);
            Exit;
        end;
        if ResultCode <> VigemBusyCode then
            Break;
        if Attempt < VigemMaxAttempts then begin
            WizardForm.StatusLabel.Caption := 'Another Windows install is busy; waiting to install ViGEmBus...';
            Sleep(VigemRetryDelayMs);
        end;
    until Attempt >= VigemMaxAttempts;
    Log('ViGEmBus installer exit code ' + IntToStr(ResultCode));

    case ResultCode of
        0, 1638, 3011:
            ; // success
        1641, 3010:
            RebootNeeded := True;
        1602:
            DriverNotice('ViGEmBus installation was cancelled. Install it manually ' +
                   'before using virtual gamepads, or re-run the Satellite ' +
                   'installer.', mbInformation);
        1603:
            DriverNotice('ViGEmBus installation failed (fatal error). Check the ' +
                   'installer log under %TEMP% and install manually before ' +
                   'using virtual gamepads.', mbError);
        VigemBusyCode:
            DriverNotice('Another installation (often Windows Update) was still in ' +
                   'progress, so ViGEmBus could not be installed right now. ' +
                   'Let any pending updates finish, then re-run the Satellite ' +
                   'installer to add the driver.', mbInformation);
        else begin
            Msg := 'ViGEmBus installer returned exit code ' + IntToStr(ResultCode) + '.' + #13#10 +
                   'Satellite will still install, but virtual gamepad output ' +
                   'may not work until ViGEmBus is installed manually.';
            DriverNotice(Msg, mbError);
        end;
    end;
end;

procedure RunHidMaestroDeploy;
var
    HelperPath: String;
    ResultCode: Integer;
begin
    HelperPath := ExpandConstant('{app}\{#HmHelperExe}');
    WizardForm.StatusLabel.Caption := 'Deploying the HIDMaestro driver (no reboot needed)...';
    WizardForm.FilenameLabel.Caption := '{#HmHelperExe}';

    if not Exec(HelperPath, 'install-driver', '', SW_HIDE, ewWaitUntilTerminated, ResultCode) then begin
        DriverNotice('Could not launch the HIDMaestro helper. Satellite will still ' +
               'install; DualSense / Switch Pro controller types stay ' +
               'unavailable until the driver is deployed (re-run this ' +
               'installer to retry).', mbInformation);
        Exit;
    end;
    Log('satellite-hm-helper install-driver exit code ' + IntToStr(ResultCode));
    if ResultCode = 3010 then
        RebootNeeded := True
    else if ResultCode <> 0 then
        DriverNotice('HIDMaestro driver deployment returned exit code ' +
               IntToStr(ResultCode) + '. Satellite will still install; ' +
               'DualSense / Switch Pro controller types stay unavailable ' +
               'until the driver is deployed (check the setup log under ' +
               '%TEMP% and re-run this installer to retry).', mbInformation);
end;

procedure CloseRelocatedApp;
var
    ResultCode: Integer;
begin
    Exec(ExpandConstant('{sys}\taskkill.exe'), '/IM {#MyAppExeName}', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Log('UIAccess relocation: taskkill /IM {#MyAppExeName} -> ' + IntToStr(ResultCode));
    if ResultCode = 0 then
        Sleep(3000);
    Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM {#MyAppExeName}', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Log('UIAccess relocation: taskkill /F /IM {#MyAppExeName} -> ' + IntToStr(ResultCode));
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
    Dir: String;
begin
    Result := '';
    if UiAccessBuild then begin
        Dir := ExpandConstant('{app}');
        if not IsUiAccessTrustedDir(Dir) then begin
            Log('UIAccess build: refusing install dir outside Program Files: ' + Dir);
            Result := UiAccessDirMessage;
            Exit;
        end;
        Log('UIAccess build: install dir is under Program Files: ' + Dir);
        if RelocateFrom <> '' then
            CloseRelocatedApp;
    end;
    StopBrokerService;
end;

procedure DeleteRelocatedFile(const Path: String);
begin
    if not FileExists(Path) then Exit;
    if DeleteFile(Path) then
        Log('UIAccess relocation: deleted ' + Path)
    else
        Log('UIAccess relocation: could not delete ' + Path);
end;

procedure RemoveRelocatedCopy;
var
    Dir: String;
begin
    Dir := AddBackslash(RelocateFrom);
    if not DirExists(RemoveBackslashUnlessRoot(Dir)) then begin
        Log('UIAccess relocation: previous folder is already gone: ' + RelocateFrom);
        Exit;
    end;
    DeleteRelocatedFile(Dir + '{#MyAppExeName}');
    DeleteRelocatedFile(Dir + 'crashpad_handler.exe');
    DeleteRelocatedFile(Dir + 'crashpad_wer.dll');
    DeleteRelocatedFile(Dir + 'LICENSE');
    DeleteRelocatedFile(Dir + 'README.md');
    DeleteRelocatedFile(Dir + '{#HmHelperExe}');
    DeleteRelocatedFile(Dir + 'LICENSE-HIDMaestro.txt');
    DeleteRelocatedFile(Dir + 'THIRD-PARTY-NOTICES-HIDMaestro.txt');
    if DirExists(Dir + '{#HmProfilesDir}') then begin
        if DelTree(Dir + '{#HmProfilesDir}', True, True, True) then
            Log('UIAccess relocation: deleted ' + Dir + '{#HmProfilesDir}')
        else
            Log('UIAccess relocation: could not fully delete ' + Dir + '{#HmProfilesDir}');
    end;
    DeleteRelocatedFile(Dir + 'unins000.exe');
    DeleteRelocatedFile(Dir + 'unins000.dat');
    DeleteRelocatedFile(Dir + 'unins000.msg');
    if DirExists(Dir + 'web') then begin
        if DelTree(Dir + 'web', True, True, True) then
            Log('UIAccess relocation: deleted ' + Dir + 'web')
        else
            Log('UIAccess relocation: could not fully delete ' + Dir + 'web');
    end;
    if RemoveDir(RemoveBackslashUnlessRoot(Dir)) then
        Log('UIAccess relocation: removed the empty folder ' + RelocateFrom)
    else
        Log('UIAccess relocation: kept ' + RelocateFrom + ' (not empty)');
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
    if CurStep <> ssPostInstall then Exit;
    if ShouldRunViGEm then
        RunBundledViGEm
    else
        Log('ViGEmBus: install skipped');
    if ShouldRunHidMaestro then
        RunHidMaestroDeploy
    else
        Log('HIDMaestro: deploy skipped');
    if ShouldRegisterBroker then
        RegisterBrokerService
    else
        RemoveBrokerService;
    if (RelocateFrom <> '') and not IsSameDir(RelocateFrom, ExpandConstant('{app}')) then
        RemoveRelocatedCopy;
    if WritesInstallDefaults then
        WriteInstallDefaults;
end;

function NeedRestart: Boolean;
begin
    Result := RebootNeeded;
end;

// Uninstall: optional driver removal, per driver.
// Opt-in on uninstall: many apps (DS4Windows, BetterJoy, MoonDeck-Buddy for
// ViGEmBus; PadForge and other HIDMaestro consumers) share the drivers, and
// a default-yes would break them.
//    /REMOVEVIGEM=auto        (default)  prompt the user, default No;
//                                        silent uninstalls do not remove it
//    /REMOVEVIGEM=yes|no                 remove / keep ViGEmBus
//    /REMOVEHIDMAESTRO=auto|yes|no       same contract for HIDMaestro (runs
//                                        at usUninstall, while the bundled
//                                        helper still exists on disk)

const
    UninstallKeyRoot = 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall';

function ParseRemoveSwitch(const Prefix: String): String;
var
    i, PrefixLen: Integer;
    P, Up: String;
begin
    Result := 'auto';
    PrefixLen := Length(Prefix);
    for i := 1 to ParamCount do begin
        P := ParamStr(i);
        Up := Uppercase(P);
        if Copy(Up, 1, PrefixLen) = Prefix then
            Result := Lowercase(Trim(Copy(P, PrefixLen + 1, MaxInt)));
    end;
    if (Result <> 'yes') and (Result <> 'no') then
        Result := 'auto';
end;

function ParseRemoveVigemSwitch: String;
begin
    Result := ParseRemoveSwitch('/REMOVEVIGEM=');
end;

function ParseRemoveHmSwitch: String;
begin
    Result := ParseRemoveSwitch('/REMOVEHIDMAESTRO=');
end;

function FindVigemUninstallString: String;
var
    Names: TArrayOfString;
    i: Integer;
    DisplayName, UninstallStr, KeyPath: String;
begin
    Result := '';
    if not RegGetSubkeyNames(HKEY_LOCAL_MACHINE, UninstallKeyRoot, Names) then
        Exit;
    for i := 0 to GetArrayLength(Names) - 1 do begin
        KeyPath := UninstallKeyRoot + '\' + Names[i];
        if not RegQueryStringValue(HKEY_LOCAL_MACHINE, KeyPath, 'DisplayName', DisplayName) then
            Continue;
        if (Pos('ViGEm Bus Driver', DisplayName) = 0) and (Pos('ViGEmBus', DisplayName) = 0) then
            Continue;
        if RegQueryStringValue(HKEY_LOCAL_MACHINE, KeyPath, 'QuietUninstallString', UninstallStr) then begin
            Result := UninstallStr;
            Exit;
        end;
        if RegQueryStringValue(HKEY_LOCAL_MACHINE, KeyPath, 'UninstallString', UninstallStr) then begin
            Result := UninstallStr + ' /quiet /norestart';
            Exit;
        end;
    end;
end;

procedure SplitCmdLine(const CmdLine: String; var Exe, Args: String);
var
    i, Len: Integer;
begin
    Exe := '';
    Args := '';
    Len := Length(CmdLine);
    if Len = 0 then Exit;
    i := 1;
    while (i <= Len) and (CmdLine[i] = ' ') do Inc(i);
    if i > Len then Exit;
    if CmdLine[i] = '"' then begin
        Inc(i);
        while (i <= Len) and (CmdLine[i] <> '"') do begin
            Exe := Exe + CmdLine[i];
            Inc(i);
        end;
        if (i <= Len) and (CmdLine[i] = '"') then Inc(i);
    end else begin
        while (i <= Len) and (CmdLine[i] <> ' ') do begin
            Exe := Exe + CmdLine[i];
            Inc(i);
        end;
    end;
    while (i <= Len) and (CmdLine[i] = ' ') do Inc(i);
    if i <= Len then
        Args := Copy(CmdLine, i, MaxInt);
end;

procedure RunVigemUninstall;
var
    CmdLine, Exe, Args: String;
    ResultCode: Integer;
begin
    CmdLine := FindVigemUninstallString;
    if CmdLine = '' then begin
        if not UninstallSilent then
            MsgBox('Could not locate the ViGEmBus uninstaller in the registry.' + #13#10 +
                   'Remove it manually via Settings > Apps if you no longer need it.',
                   mbInformation, MB_OK);
        Exit;
    end;
    SplitCmdLine(CmdLine, Exe, Args);
    if Exe = '' then Exit;
    Exec(Exe, Args, '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
end;

// HIDMaestro removal runs at usUninstall so the bundled helper (which is the
// uninstaller for the driver packages) is still on disk.
procedure MaybeRemoveHidMaestro;
var
    Mode, HelperPath: String;
    ShouldRemove: Boolean;
    ResultCode: Integer;
begin
    if not RegKeyExists(HKEY_LOCAL_MACHINE, 'SOFTWARE\HIDMaestro') then Exit;
    HelperPath := ExpandConstant('{app}\{#HmHelperExe}');
    if not FileExists(HelperPath) then Exit;

    Mode := ParseRemoveHmSwitch;
    ShouldRemove := False;
    if Mode = 'yes' then
        ShouldRemove := True
    else if Mode = 'no' then
        ShouldRemove := False
    else if UninstallSilent then
        ShouldRemove := False
    else
        ShouldRemove := MsgBox(
            'Also remove the HIDMaestro driver?' + #13#10 + #13#10 +
            'Other apps (PadForge and other HIDMaestro consumers) may share ' +
            'this driver. The removal is refused while one of them is running, ' +
            'and the others install the driver again the next time they need ' +
            'it.' + #13#10 + #13#10 +
            'Click No if you''re unsure.',
            mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES;

    if not ShouldRemove then Exit;
    if not Exec(HelperPath, 'remove-driver', '', SW_HIDE, ewWaitUntilTerminated, ResultCode) then begin
        Log('satellite-hm-helper remove-driver could not be started');
        Exit;
    end;
    Log('satellite-hm-helper remove-driver exit code ' + IntToStr(ResultCode));
    if UninstallSilent then Exit;
    if ResultCode = 2 then
        MsgBox('Another program that uses HIDMaestro is running, so the driver was ' +
               'left in place. Close that program and run HIDMaestroUninstall.exe ' +
               'from the HIDMaestro release, or reinstall Satellite and uninstall ' +
               'it again.', mbInformation, MB_OK)
    else if (ResultCode <> 0) and (ResultCode <> 3) then
        MsgBox('HIDMaestro removal did not finish (exit code ' + IntToStr(ResultCode) +
               '). The uninstall log under %TEMP% has the details.', mbInformation, MB_OK);
end;

procedure MaybeRemoveVigem;
var
    Mode: String;
    ShouldRemove: Boolean;
begin
    if not FileExists(ExpandConstant('{sys}\drivers\ViGEmBus.sys')) then Exit;

    Mode := ParseRemoveVigemSwitch;
    ShouldRemove := False;
    if Mode = 'yes' then
        ShouldRemove := True
    else if Mode = 'no' then
        ShouldRemove := False
    else if UninstallSilent then
        ShouldRemove := False
    else
        ShouldRemove := MsgBox(
            'Also uninstall the ViGEmBus driver?' + #13#10 + #13#10 +
            'Other apps (DS4Windows, BetterJoy, MoonDeck-Buddy, etc.) commonly ' +
            'share this driver. Removing it will break them until they ' +
            'reinstall it themselves.' + #13#10 + #13#10 +
            'Click No if you''re unsure. You can always remove ViGEmBus later ' +
            'from Settings > Apps.',
            mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES;

    if ShouldRemove then
        RunVigemUninstall;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
    if CurUninstallStep = usUninstall then begin
        RemoveBrokerService;
        MaybeRemoveHidMaestro;
    end else if CurUninstallStep = usPostUninstall then
        MaybeRemoveVigem;
end;
