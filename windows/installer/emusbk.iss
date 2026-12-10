; Copyright (C) 2026 bouncyball
; Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
; SPDX-License-Identifier: GPL-3.0-or-later

; emusbk.iss - the packaged installer for the E-mu USB Audio NG suite.
;
; Built by installer/build-installer.ps1, which stages the payload and passes every
; #define below on the ISCC command line. Do not compile this by hand: the
; versions and paths come from the build, and a hand build would package
; whatever happened to be in the stage directory.
;
; WHAT INNO DOES AND WHAT IT DOES NOT. Inno copies the files, shows the
; components, writes the uninstall entry and the shortcut. Everything that
; touches drivers, the registry's ASIO entries or the hub service is done
; by setup-actions.ps1, which calls EmuSetup.psm1 - the SAME steps the development
; scripts run. That module carries the lessons (the transport's
; byte-identical skip: a rebind is a power event for a bus-powered box;
; the bridge's stale-SCM clear; the ASIO slot checks), and a second copy
; in Pascal would drift from them.
;
; WHAT IS INSTALLED: COMPONENTS, with an install type for each common
; choice (the owner, 2026-12-09; CLAUDE2.md, "Inno Setup package"). ONE
; folder for all of them, so the hub and the Netplay share one ASIO helper:
;   core         routing: the hub service, the panel, the ASIO driver
;                (emusbk_asio.dll - the virtual endpoints' ASIO entries,
;                and a box's once the E-MU driver sees it) and the ASIO
;                helper. For a computer without E-MU hardware too.
;   core\bridge  the system-audio bridge driver and its node helper
;                (emusbk_bridgedev.exe), and Bridge1 if there is no bridge
;                yet. Unsigned: needs test signing.
;   core\emu     the E-MU USB transport driver; the factory E-MU driver is
;                removed first. Unsigned: needs test signing.
;   netplay      the Netplay (emusbk_netplayd.exe), with the ASIO helper.
;                Alone, for a computer that only plays what a Vaux sends.
;                It had a setup of its own until 2026-12-09 (netplay.iss,
;                retired): choosing it removes that install first, keeping
;                its settings and its start at logon.
; Either driver chosen and test signing off, the components page says what
; an unsigned driver costs before going on. A component unticked on a
; repair is REMOVED (setup-actions.ps1 -Action Install): Inno never deletes
; a deselected component's files itself.
;
; Components were tried once before and lost a choice: a bridge ticked FROM
; CODE was installed, but Inno recorded the setup type ("full", which left
; it out), so the next upgrade removed it (2026-10-15). Here nothing is
; ticked from code: an install from before the components gets its record
; written as "custom" with what it has (MigrateTasksRecord), and a removed
; bridge is taken out of the record the same way (ForgetBridgeComponent).
;
; TASKS (actions):
;   asio         the DLL's ASIO REGISTRATION - the entries every DAW lists.
;   firewall     an inbound rule for emusbk_hubd.exe, so a Vaux on
;                another computer reaches a listening one here; ticked,
;                every network unless its child narrows it. Removed when
;                unticked and by the uninstall (Set-/Remove-EmuHubdFirewall).
;   netfirewall  the same for the Netplay (Set-/Remove-EmuNetplayFirewall).
;   autostart    the Netplay starts at logon - the FIRST time it is
;                installed only; after that its tray menu is the one writer.
;
; ALREADY INSTALLED? The first page asks what to do (the owner, 2026-10-15):
;   repair / update  the ordinary install, previous choices preselected
;   remove bridge    the bridge only; the rest stays
;   uninstall        the whole suite, through the installed uninstaller
; with "also remove my settings" for the two removals. A silent run is a
; repair, as before; /MAINT=removebridge|uninstall [/REMOVESETTINGS=1]
; picks a removal instead (scripts, tests). The uninstaller itself takes
; /REMOVESETTINGS=0|1 too, in place of its question.
;
; PROGRAMS AND FEATURES opens the same page (the owner, 2026-10-15): setup
; keeps a copy of itself in {app}\setup, and the uninstall entry's
; UninstallString runs that copy with /ARP (Uninstall preselected) instead
; of the bare uninstaller. QuietUninstallString stays Inno's own - the real
; uninstaller, which the page itself runs.

#ifndef SuiteVersion
  #error Build with installer/build-installer.ps1 - SuiteVersion is not defined
#endif
#ifndef SuiteDate
  #error Build with installer/build-installer.ps1 - SuiteDate is not defined
#endif

#define AppName      "E-mu USB Audio NG"
; Setup's own copy in {app}\setup, which Programs and Features and the
; Start menu's Uninstall run (RegisterArpSetup).
#define KeptSetup    "EmuUsbAudioNG-Setup.exe"
#define AppPublisher "Emu USB Audio Opensource Project"
; AppIdGuid comes from the build: EMUSBK_SUITE_APPID in emusbk_version.h,
; the one copy (the panel's About page reads the installed version under it).
#ifndef AppIdGuid
  #error Build with installer/build-installer.ps1 - AppIdGuid is not defined
#endif
; The retired Netplay setup's AppId (EMUSBK_NETPLAYD_APPID): an install of
; it is removed when the Netplay is chosen here (RemoveOldNetplay).
#ifndef NetplayAppIdGuid
  #error Build with installer/build-installer.ps1 - NetplayAppIdGuid is not defined
#endif

[Setup]
AppId={{{#AppIdGuid}}
AppName={#AppName}
AppVersion={#SuiteVersion}
AppVerName={#AppName} {#SuiteVersion}
AppPublisher={#AppPublisher}
AppPublisherURL=https://github.com/bouncyball-git/Emu-USB-Audio-NG
AppSupportURL=https://github.com/bouncyball-git/Emu-USB-Audio-NG
VersionInfoVersion={#SuiteVersion}
; The day this suite number was set (EMUSBK_SUITE_VERSION_DATE): it moves
; with the number, like every binary's date (engine/emusbk_version.h, DATES).
VersionInfoProductTextVersion={#SuiteVersion} ({#SuiteDate})
VersionInfoProductName={#AppName}
; FIXED, not chosen: the hub service's Run entry, Start-EmuHubd and the
; panel's own lookups all name this directory (Get-EmuDeployDir).
DefaultDirName={commonpf64}\Emu USB Audio NG
DisableDirPage=yes
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; Any Windows 10: the Netplay's floor, as its own setup had. Routing and
; its drivers keep the suite's, per component (CoreMin below).
MinVersion=10.0
LicenseFile={#RepoRoot}\LICENSE
SetupIconFile={#RepoRoot}\windows\panel\emusbk_panel.ico
; The project icon in the wizard too, rendered from its vector source by
; build-installer.ps1 at each size Inno chooses from by the screen's DPI
; (100% .. 250%): the small picture top right of every page, the large one
; on the left of the Finished page. NOT stretched: Inno stretches a picture
; to its box by default, the box is not the picture's proportions, and the
; square icon came out 160 x 150 (measured, 125% DPI). Unstretched, the
; picture is centred in its box, and the white around the icon blends in.
WizardImageStretch=no
WizardSmallImageFile={#StageDir}\wizard\small-55.png,{#StageDir}\wizard\small-64.png,{#StageDir}\wizard\small-83.png,{#StageDir}\wizard\small-92.png,{#StageDir}\wizard\small-110.png,{#StageDir}\wizard\small-119.png,{#StageDir}\wizard\small-138.png
WizardImageFile={#StageDir}\wizard\large-164.png,{#StageDir}\wizard\large-192.png,{#StageDir}\wizard\large-246.png,{#StageDir}\wizard\large-273.png,{#StageDir}\wizard\large-328.png,{#StageDir}\wizard\large-355.png,{#StageDir}\wizard\large-410.png
; The uninstaller carries SetupIconFile's icon, and is there whatever was
; chosen (the panel is not, with the Netplay alone).
UninstallDisplayIcon={uninstallexe}
UninstallDisplayName={#AppName}
OutputDir={#OutDir}
OutputBaseFilename=EmuUsbAudioNG-Setup-{#SuiteVersion}
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
SetupLogging=yes
; A DAW or media player holding emusbk_asio.dll is named on the
; "applications are using files" page. The hub service and the panel are
; stopped properly by setup-actions.ps1 -Action Prepare before that check.
; So is one holding the FACTORY driver's ASIO DLL (emasio.dll; see
; RegisterExtraCloseApplicationsResources): its box cannot be released
; while it runs, and the factory driver would go only at a restart.
CloseApplications=yes
CloseApplicationsFilter=*.exe,*.dll
RestartApplications=no

; Routing and its drivers: Windows 10 version 2004 (build 19041), the
; suite's floor since its first setup. It is the bridge INF's
; (NTamd64.10.0...19041) and the first Windows with ACX 1.1 and KMDF 1.31,
; which the bridge driver is built against (Microsoft's "ACX version
; information" table). It used to be Windows 11 22H2 on a wrong belief about
; where ACX 1.1 shipped, which silently left Windows 10 without the bridge
; (2026-10-15). The Netplay alone runs on any Windows 10.
#define CoreMin "10.0.19041"

; The first type is the default of a first install. The order is the
; owner's list (2026-12-09), All first.
[Types]
Name: "full";     Description: "All: routing, the Windows audio bridge, the E-MU driver and the Netplay"
Name: "routing";  Description: "Routing only (for a computer without E-MU hardware)"
Name: "winaudio"; Description: "Routing and the Windows audio bridge"
Name: "emu";      Description: "Routing and the E-MU driver"
Name: "netplay";  Description: "Netplay only (plays what a Vaux on another computer sends)"
Name: "custom";   Description: "Custom"; Flags: iscustom

; A child needs its parent: Inno ticks the parent with it. checkablealone:
; routing ticked with neither driver is a choice of its own (without the
; flag Inno unticks a parent whose children are all unticked).
[Components]
Name: "core";        Description: "Routing: the hub service, the control panel, the ASIO driver for the virtual endpoints, the ASIO helper"; Types: full routing winaudio emu; MinVersion: {#CoreMin}; Flags: checkablealone
Name: "core\bridge"; Description: "Windows audio bridge: Windows playback and recording devices (unsigned driver: needs test mode)"; Types: full winaudio; MinVersion: {#CoreMin}
Name: "core\emu";    Description: "E-MU hardware: the USB driver for the E-MU boxes (unsigned driver: needs test mode)"; Types: full emu; MinVersion: {#CoreMin}
Name: "netplay";     Description: "Netplay: plays what a Vaux on another computer sends"; Types: full netplay

[Tasks]
Name: "asio";   Description: "Register ASIO drivers (the virtual endpoints and the E-mu boxes in your DAW)"; Components: core
; The hub's inbound rule (docs/vaux-plan.md, 8c): a Vaux on another computer
; reaches a listening Vaux here. EVERY network by default (owner,
; 2026-12-06: Windows calls most new networks Public); the child narrows
; it. Only the knock: the hub listens while a Vaux listens, and its allowed
; list decides who connects. Unticked, a repair removes the rule.
; checkablealone: without it Inno unticks a parent whose only child is
; unticked, and the parent was never chosen (measured on the Netplay's setup).
Name: "firewall"; Description: "Let a Vaux on another computer reach this one through Windows Firewall (for a listening Vaux; its allowed list decides who may connect)"; Components: core; Flags: checkablealone
Name: "firewall\private"; Description: "Only on private and domain networks"; Components: core; Flags: unchecked dontinheritcheck
; The Netplay's, the same way.
Name: "netfirewall"; Description: "Let other computers reach the Netplay through Windows Firewall (its allowed list decides who may connect)"; Components: netplay; Flags: checkablealone
Name: "netfirewall\private"; Description: "Only on private and domain networks"; Components: netplay; Flags: unchecked dontinheritcheck
; The first time the Netplay is installed only (NetplayFirstInstall): then
; its tray menu owns the choice, and an upgrade does not undo it.
Name: "autostart"; Description: "Start the Netplay when I log on"; Components: netplay; Check: NetplayFirstInstall

; Staged by build-installer.ps1, one directory per component. The ASIO
; helper once, for whichever of the two that use it is chosen.
[Files]
Source: "{#StageDir}\core\*";      DestDir: "{app}";         Components: core;        Flags: ignoreversion
Source: "{#StageDir}\bridge\*";    DestDir: "{app}";         Components: core\bridge; Flags: ignoreversion
Source: "{#StageDir}\netplay\*";   DestDir: "{app}";         Components: netplay;     Flags: ignoreversion
Source: "{#StageDir}\shared\*";    DestDir: "{app}";         Components: core netplay; Flags: ignoreversion
Source: "{#StageDir}\transport\*"; DestDir: "{app}\drivers\transport"; Components: core\emu;    Flags: ignoreversion
Source: "{#StageDir}\bridgedrv\*"; DestDir: "{app}\drivers\bridge";    Components: core\bridge; Flags: ignoreversion
Source: "{#StageDir}\cert\*";      DestDir: "{app}\drivers"; Components: core\emu core\bridge; Flags: ignoreversion
Source: "{#StageDir}\setup\*";     DestDir: "{app}\setup";   Flags: ignoreversion
Source: "{#StageDir}\setup-emu\*"; DestDir: "{app}\setup";   Components: core\emu;    Flags: ignoreversion

; A Start menu folder (owner, 2026-10-16). Uninstall opens the maintenance
; page, as Programs and Features does: the setup copy RegisterArpSetup keeps.
; The factory driver removal asks for administrator rights itself (a
; shortcut cannot) and waits for Enter so its result can be read.
[Icons]
Name: "{autoprograms}\{#AppName}\{#AppName} Control Panel"; Filename: "{app}\emusbk_panel.exe"; Components: core
Name: "{autoprograms}\{#AppName}\Help"; Filename: "{app}\help.html"; Components: core
Name: "{autoprograms}\{#AppName}\Clean the factory E-MU driver"; Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -File ""{app}\setup\remove-factory-driver.ps1"" -Pause"; WorkingDir: "{app}\setup"; IconFilename: "{sys}\shell32.dll"; IconIndex: 31; Components: core\emu
Name: "{autoprograms}\{#AppName}\Netplay"; Filename: "{app}\emusbk_netplayd.exe"; Components: netplay
Name: "{autoprograms}\{#AppName}\Uninstall {#AppName}"; Filename: "{app}\setup\{#KeptSetup}"; Parameters: "/ARP"

[Run]
; Only OPENS the panel's window: setup has already started it in the tray
; (CurStepChanged), and this second launch surfaces that instance.
Filename: "{app}\emusbk_panel.exe"; Description: "Open the control panel"; Flags: postinstall nowait skipifsilent runasoriginaluser; Components: core
; Also when silent: an upgrade quit the Netplay that was running (Prepare).
Filename: "{app}\emusbk_netplayd.exe"; Description: "Start the Netplay now"; Flags: postinstall nowait runasoriginaluser; Components: netplay

[InstallDelete]
; The shortcuts of a component unticked on a repair (its files go in
; setup-actions.ps1 -Action Install, after its removal step).
Type: files; Name: "{autoprograms}\{#AppName}\{#AppName} Control Panel.lnk"; Components: not core
Type: files; Name: "{autoprograms}\{#AppName}\Help.lnk"; Components: not core
Type: files; Name: "{autoprograms}\{#AppName}\Clean the factory E-MU driver.lnk"; Components: not core\emu
Type: files; Name: "{autoprograms}\{#AppName}\Netplay.lnk"; Components: not netplay
; The packaged script was called setup.ps1 in suite 1.0.0.1 (renamed
; setup-actions.ps1, 2026-10-15); an upgrade would leave the old copy.
Type: files; Name: "{app}\setup\setup.ps1"
; The panel's shortcut sat in Programs itself before the Start menu folder.
Type: files; Name: "{autoprograms}\{#AppName} Control Panel.lnk"
; Its first name, in a build of the same suite number.
Type: files; Name: "{autoprograms}\{#AppName}\Remove the factory E-MU driver.lnk"

[UninstallDelete]
Type: filesandordirs; Name: "{app}\logs"
Type: files;          Name: "{app}\setup\reboot-required"
; What setup removed of the factory E-MU driver (Remove-EmuFactoryDriver).
Type: filesandordirs; Name: "{app}\factory-backup"
; Inno removes only the directories it CREATED. One made earlier by the
; development install.ps1 was left behind empty (measured 2026-10-15), so
; it is named here - and only if empty: never anything the user put there.
Type: dirifempty;     Name: "{app}"

[Code]
var
  SetupFailed: Boolean;
  // The maintenance page: created only when the suite is installed.
  MaintPage: TWizardPage;
  RbRepair, RbBridge, RbUninstall: TNewRadioButton;
  CbSettings: TNewCheckBox;
  LblSettings: TNewStaticText;
  CloseQuietly: Boolean;    // a removal is done: close without "Exit Setup?"
  MaintNothing: Boolean;    // /MAINT asked for a removal there is nothing to do for
  CleanupApp: String;       // uninstalled from the kept setup copy: delete it once setup exits

  RaiseTimer, RaiseTicks: Cardinal;

const
  // Setup's own copy in {app}\setup, which Programs and Features runs.
  KeptSetupName = '{#KeptSetup}';
  HWND_TOPMOST = -1;
  HWND_NOTOPMOST = -2;
  SWP_NOSIZE = $0001;
  SWP_NOMOVE = $0002;

// Setup is a 32-bit process: HWND and a callback are 4 bytes.
function IsWindowVisible(Wnd: HWND): Boolean; external 'IsWindowVisible@user32.dll stdcall';
function SetWindowPos(Wnd: HWND; InsertAfter: Integer; X, Y, CX, CY: Integer; Flags: Cardinal): Boolean; external 'SetWindowPos@user32.dll stdcall';
function SetForegroundWindow(Wnd: HWND): Boolean; external 'SetForegroundWindow@user32.dll stdcall';
function SetTimer(Wnd: HWND; IDEvent, Elapse: Cardinal; TimerFunc: LongWord): Cardinal; external 'SetTimer@user32.dll stdcall';
function KillTimer(Wnd: HWND; IDEvent: Cardinal): Boolean; external 'KillTimer@user32.dll stdcall';

{ After the UAC prompt (its secure desktop) the wizard came up BEHIND the
  Explorer window setup was started from, every time, on the Windows 10
  notebook (owner, 2026-10-15): Windows hands the foreground back to
  Explorer, not to the elevated process. Once the wizard is visible it is
  put at the top of the Z-order - a topmost round trip, which the
  foreground lock does not refuse - and asked for the foreground, which it
  may (the taskbar button flashes then). The log says which. }
procedure RaiseWizard(Wnd: HWND; Msg, IdEvent, Time: Cardinal);
begin
  RaiseTicks := RaiseTicks + 1;
  // Every 100 ms until it shows - for five seconds at most.
  if (not IsWindowVisible(WizardForm.Handle)) and (RaiseTicks < 50) then Exit;
  KillTimer(0, RaiseTimer);
  SetWindowPos(WizardForm.Handle, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE or SWP_NOSIZE);
  SetWindowPos(WizardForm.Handle, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE or SWP_NOSIZE);
  Log('wizard raised after ' + IntToStr(RaiseTicks * 100) + ' ms; foreground granted: ' +
      IntToStr(Ord(SetForegroundWindow(WizardForm.Handle))));
end;

{ Is the machine booted with test signing on? The drivers carry the
  project's own signature, which a 64-bit Windows loads only then. Read
  from the options THIS boot started with, like Test-EmuTestSigning. }
function TestSigningOn(): Boolean;
var
  S: String;
begin
  Result := False;
  if RegQueryStringValue(HKLM64, 'SYSTEM\CurrentControlSet\Control',
                         'SystemStartOptions', S) then
    Result := Pos('TESTSIGNING', Uppercase(S)) > 0;
end;

{ The factory E-MU driver, installed or left by its own uninstaller (which
  keeps the emusba10 service entry): Install removes it, and the Ready page
  says so. Only the notice is decided here - Remove-EmuFactoryDriver finds
  everything itself. }
function FactoryDriverFound(): Boolean;
begin
  Result := RegKeyExists(HKLM64, 'SYSTEM\CurrentControlSet\Services\emusba10') or
            RegKeyExists(HKLM64, 'SYSTEM\CurrentControlSet\Services\emaudsv') or
            RegKeyExists(HKLM32, 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{1C99893D-BC98-4456-AA3E-B67AB42301A6}');
end;

{ The factory driver's ASIO DLL, 64- and 32-bit, joins Inno's in-use
  check: a program streaming through it holds its box open, and
  Remove-EmuFactoryDriver cannot unload the driver under it (pnputil then
  defers the device to the next restart). Named on the same page as a
  program holding our own files, and closed only if the user says so. }
procedure RegisterExtraCloseApplicationsResources();
begin
  // Only the E-MU component removes the factory driver.
  if not WizardIsComponentSelected('core\emu') then Exit;
  if FileExists(ExpandConstant('{sys}\emasio.dll')) then
    RegisterExtraCloseApplicationsResource(True, ExpandConstant('{sys}\emasio.dll'));
  if FileExists(ExpandConstant('{syswow64}\emasio.dll')) then
    RegisterExtraCloseApplicationsResource(False, ExpandConstant('{syswow64}\emasio.dll'));
end;

function BridgeInstalledNow(): Boolean;
begin
  Result := RegKeyExists(HKLM64, 'SYSTEM\CurrentControlSet\Services\emusbk_bridge');
end;

function UninstKey(): String;
begin
  Result := 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{{#AppIdGuid}}_is1';
end;

function IsUpgrade(): Boolean;
begin
  Result := RegKeyExists(HKLM64, UninstKey());
end;

// A value of the installed suite's uninstall entry, or ''.
function InstalledValue(Name: String): String;
begin
  if not RegQueryStringValue(HKLM64, UninstKey(), Name, Result) then Result := '';
end;

// The installed suite's directory, from its own entry: the maintenance
// actions act on what IS installed, before the wizard knows any app dir.
function InstalledApp(): String;
begin
  Result := RemoveBackslashUnlessRoot(InstalledValue('Inno Setup: App Path'));
  if Result = '' then Result := ExpandConstant('{commonpf64}\Emu USB Audio NG');
end;

// Was this switch on the command line? (A bare /ARP has no value for
// {param:...} to read.)
function HasSwitch(Name: String): Boolean;
var
  I: Integer;
begin
  Result := False;
  for I := 1 to ParamCount do
    if CompareText(ParamStr(I), Name) = 0 then Result := True;
end;

// The installed suite's real uninstaller. QuietUninstallString is Inno's
// own ("...\unins000.exe" /SILENT); UninstallString runs the kept setup
// copy since suite 1.0.0.5 (RegisterArpSetup), so it is not read here.
function RealUninstaller(): String;
var
  S: String;
begin
  Result := '';
  S := InstalledValue('QuietUninstallString');
  if (Length(S) > 1) and (S[1] = '"') then
  begin
    Delete(S, 1, 1);
    if Pos('"', S) > 0 then Result := Copy(S, 1, Pos('"', S) - 1);
  end;
  if Result = '' then Result := AddBackslash(InstalledApp()) + 'unins000.exe';
end;

function PowerShellExe(): String;
begin
  Result := ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe');
end;

// Is Item in the comma list List? (Inno's recorded components and tasks.)
function InList(List, Item: String): Boolean;
begin
  Result := Pos(',' + Lowercase(Item) + ',', ',' + Lowercase(List) + ',') > 0;
end;

{ ---- the Netplay's own setup, retired 2026-12-09 ---------------------- }
{ Until then the Netplay had a setup of its own (netplay.iss): AppId
  EMUSBK_NETPLAYD_APPID, in Program Files\emusbk Netplay, with its own copy
  of the ASIO helper. Choosing the Netplay here removes that install first
  (RemoveOldNetplay), so one folder holds one helper. }
const
  OldNetplayUninstKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{{#NetplayAppIdGuid}}_is1';
  NetplayRunValue = 'emusbk Netplay';

var
  OldNetplayRoot: Integer;        // where its entry is, once OldNetplayFound said so
  NetplayWasAutostart: Boolean;   // it started at logon before it was removed

function OldNetplayFound(): Boolean;
begin
  Result := True;
  if RegKeyExists(HKLM64, OldNetplayUninstKey) then OldNetplayRoot := HKLM64
  else if RegKeyExists(HKLM32, OldNetplayUninstKey) then OldNetplayRoot := HKLM32
  else Result := False;
end;

// The Netplay was installed before, by this setup or by its own: then its
// tray menu owns "start at logon", and the task is not offered.
function NetplayFirstInstall(): Boolean;
var
  Sel: String;
begin
  if not RegQueryStringValue(HKLM64, 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{{#AppIdGuid}}_is1',
                             'Inno Setup: Selected Components', Sel) then Sel := '';
  Result := not InList(Sel, 'netplay') and not OldNetplayFound();
end;

function Bit(B: Boolean): String;
begin
  if B then Result := '1' else Result := '0';
end;

// A firewall task ("firewall", the hub's; "netfirewall", the Netplay's), as
// setup-actions.ps1's -Firewall and -NetplayFirewall take it.
function FirewallChoice(Task: String): String;
begin
  if not WizardIsTaskSelected(Task) then Result := 'off'
  else if WizardIsTaskSelected(Task + '\private') then Result := 'private'
  else Result := 'any';
end;

// powershell.exe's command line for setup-actions.ps1 in Dir, one action
// against the suite in App; logged.
function SetupPsParams(Dir, App, Action, Extra, LogFile: String): String;
begin
  Result := '-NoProfile -ExecutionPolicy Bypass -File "' + Dir + '\setup-actions.ps1"' +
            ' -Action ' + Action +
            ' -App "' + App + '"';
  if LogFile <> '' then Result := Result + ' -Log "' + LogFile + '"';
  if Extra <> '' then Result := Result + ' ' + Extra;
  Log('setup-actions.ps1: ' + Result);
end;

{ Run setup-actions.ps1 from Dir with an action, against the suite in App.
  Hidden window; waits; True only when it exited 0. }
function RunSetupPsIn(Dir, App, Action, Extra, LogFile: String; var Code: Integer): Boolean;
var
  Params: String;
begin
  Params := SetupPsParams(Dir, App, Action, Extra, LogFile);
  Result := Exec(PowerShellExe(), Params, '', SW_HIDE, ewWaitUntilTerminated, Code)
            and (Code = 0);
  Log('setup-actions.ps1 ' + Action + ' exit ' + IntToStr(Code));
end;

function RunSetupPs(Dir, Action, Extra, LogFile: String; var Code: Integer): Boolean;
begin
  Result := RunSetupPsIn(Dir, ExpandConstant('{app}'), Action, Extra, LogFile, Code);
end;

{ ---- the progress bar ------------------------------------------------- }
{ Inno's bar measures the file copy, which takes a second; the drivers,
  the ASIO registration and the hub come AFTER it, and the bar used to sit
  full while they ran (owner, 2026-10-15). So the copy is held to the
  first GaugeFiles of it, and setup-actions.ps1's "@@progress" lines move
  the rest, read as they are printed (ExecAndLogOutput). }
const
  GaugeMax     = 1000;
  GaugeFiles   = 150;     // the file copy: 0 .. 15%
  GaugeInstall = 880;     // -Action Install: 15 .. 88%; then the hub, the rest

var
  GaugeFrom, GaugeTo: Integer;   // the part the running action moves through
  // The maintenance page's own bar, status and detail (CreateMaintPage),
  // shown while a removal runs: then MaintBusy, and the progress goes there
  // instead of to the installing page.
  MaintBar: TNewProgressBar;
  MaintStatus, MaintDetail: TNewStaticText;
  MaintBusy: Boolean;
  MaintDone: Boolean;            // a removal has finished: Next reads Finish

procedure GaugeSet(Pos: Integer);
begin
  if MaintBusy then
    MaintBar.Position := Pos
  else begin
    WizardForm.ProgressGauge.Max := GaugeMax;
    WizardForm.ProgressGauge.Position := Pos;
  end;
end;

procedure GaugeStatus(const S: String);
begin
  if MaintBusy then MaintStatus.Caption := S else WizardForm.StatusLabel.Caption := S;
end;

procedure GaugeDetail(const S: String);
begin
  if MaintBusy then MaintDetail.Caption := S else WizardForm.FilenameLabel.Caption := S;
end;

procedure CurInstallProgressChanged(CurProgress, MaxProgress: Integer);
begin
  if MaxProgress > 0 then GaugeSet(CurProgress * GaugeFiles div MaxProgress);
end;

// One line of the running action's output: "@@progress <percent> <what>"
// moves the bar and the status; any other indented line (Write-EmuStep) is
// the detail under it.
procedure ActionOutput(const S: String; const Error, FirstLine: Boolean);
var
  Rest: String;
  P: Integer;
begin
  if Copy(S, 1, 11) = '@@progress ' then
  begin
    Log(S);
    Rest := Copy(S, 12, Length(S));
    P := Pos(' ', Rest);
    if P = 0 then Exit;
    GaugeStatus(Copy(Rest, P + 1, Length(Rest)));
    GaugeDetail('');
    GaugeSet(GaugeFrom + (GaugeTo - GaugeFrom) * StrToIntDef(Copy(Rest, 1, P - 1), 0) div 100);
  end
  else if (Copy(S, 1, 2) = '  ') and (Trim(S) <> '') then
    GaugeDetail(Trim(S));
end;

{ RunSetupPsIn, with the bar moving through From .. To as it goes. }
function RunSetupPsLive(Dir, App, Action, Extra, LogFile: String; From, To_: Integer;
                        var Code: Integer): Boolean;
var
  Params: String;
begin
  GaugeFrom := From;
  GaugeTo := To_;
  GaugeSet(From);
  Params := SetupPsParams(Dir, App, Action, Extra, LogFile);
  Result := ExecAndLogOutput(PowerShellExe(), Params, '', SW_HIDE, ewWaitUntilTerminated,
                             Code, @ActionOutput) and (Code = 0);
  Log('setup-actions.ps1 ' + Action + ' exit ' + IntToStr(Code));
  GaugeDetail('');
  GaugeSet(To_);
end;

{ As the user who started setup: the hub service's logon entry goes in
  THEIR HKCU, and the service runs as them; so does the Netplay's. The
  INSTALLED script, which every version of it has - so Extra is given only
  right after this package installed it (an older one does not know the
  switches; without them it starts the hub, as it always did). }
function RunUserSetup(App, Extra: String; var Code: Integer): Boolean;
var
  Params: String;
begin
  Params := '-NoProfile -ExecutionPolicy Bypass -File "' + App +
            '\setup\setup-actions.ps1" -Action UserSetup -App "' + App + '"';
  if Extra <> '' then Params := Params + ' ' + Extra;
  Log('setup-actions.ps1 (as the user): ' + Params);
  Result := ExecAsOriginalUser(PowerShellExe(), Params,
              '', SW_HIDE, ewWaitUntilTerminated, Code) and (Code = 0);
  if not Result then Log('setup-actions.ps1 UserSetup exit ' + IntToStr(Code));
end;

{ ---- maintenance: the suite is already installed --------------------- }

// Comma list Tasks with Task taken out, and put back at the end if Add.
function TaskListEdit(Tasks, Task: String; Add: Boolean): String;
var
  Rest, T: String;
  P: Integer;
begin
  Result := '';
  Rest := Tasks;
  while Rest <> '' do
  begin
    P := Pos(',', Rest);
    if P = 0 then
    begin
      T := Rest;
      Rest := '';
    end else begin
      T := Copy(Rest, 1, P - 1);
      Rest := Copy(Rest, P + 1, Length(Rest));
    end;
    T := Trim(T);
    if (T <> '') and (CompareText(T, Task) <> 0) then
    begin
      if Result <> '' then Result := Result + ',';
      Result := Result + T;
    end;
  end;
  if Add then
  begin
    if Result <> '' then Result := Result + ',';
    Result := Result + Task;
  end;
end;

// A removed bridge must STAY removed: the next repair or update preselects
// the components Inno recorded, and would install it again. Recorded as
// "custom", not as the type it was: a type would bring the bridge back
// (the very way components lost a choice before, 2026-10-15).
procedure ForgetBridgeComponent();
begin
  RegWriteStringValue(HKLM64, UninstKey(), 'Inno Setup: Setup Type', 'custom');
  RegWriteStringValue(HKLM64, UninstKey(), 'Inno Setup: Selected Components',
    TaskListEdit(InstalledValue('Inno Setup: Selected Components'), 'core\bridge', False));
  RegWriteStringValue(HKLM64, UninstKey(), 'Inno Setup: Deselected Components',
    TaskListEdit(InstalledValue('Inno Setup: Deselected Components'), 'core\bridge', True));
end;

// An install from before the components (suite 1.0.0.13 and older) has no
// component record, and Inno would preselect the first type - All -
// whatever it holds. Written once, as "custom" with what IS there: routing
// and the E-MU driver (it always had both), the bridge if its driver is
// installed, the Netplay if its own setup is (it is then replaced here).
// Before the wizard exists, so Inno reads it as the previous choice.
procedure MigrateTasksRecord();
var
  Sel, Desel: String;
begin
  if not IsUpgrade() then Exit;
  Sel := InstalledValue('Inno Setup: Selected Components');
  if InList(Sel, 'core') or InList(Sel, 'netplay') then Exit;
  Sel := 'core,core\emu';
  Desel := '';
  if BridgeInstalledNow() then Sel := Sel + ',core\bridge' else Desel := 'core\bridge';
  if OldNetplayFound() then Sel := Sel + ',netplay'
  else begin
    if Desel <> '' then Desel := Desel + ',';
    Desel := Desel + 'netplay';
  end;
  RegWriteStringValue(HKLM64, UninstKey(), 'Inno Setup: Setup Type', 'custom');
  RegWriteStringValue(HKLM64, UninstKey(), 'Inno Setup: Selected Components', Sel);
  RegWriteStringValue(HKLM64, UninstKey(), 'Inno Setup: Deselected Components', Desel);
  Log('an install from before the components: recorded as custom, ' + Sel);
end;

// Remove the bridge, and with RemoveSettings its endpoints and their
// routing. THIS package's scripts and hub do the work, never the
// installed ones: an older hub does not know --purge-bridge-routing and
// would start the whole hub instead - and setup would wait on it forever.
function DoRemoveBridge(RemoveSettings: Boolean; var LogFile: String): Boolean;
var
  App, Purger, Marker: String;
  Code, BridgeTo: Integer;
begin
  App := InstalledApp();
  LogFile := App + '\logs\remove-bridge.log';
  ExtractTemporaryFile('setup-actions.ps1');
  ExtractTemporaryFile('EmuSetup.psm1');
  // The bar: the bridge itself, then (with the settings) its endpoints,
  // then the hub coming back.
  if RemoveSettings then BridgeTo := 700 else BridgeTo := 850;
  Result := RunSetupPsLive(ExpandConstant('{tmp}'), App, 'RemoveBridge', '', LogFile,
                           0, BridgeTo, Code);
  if Result then ForgetBridgeComponent();

  if Result and RemoveSettings then
  begin
    // The routing is per user: purged AS the user, by the model's own rule
    // (BridgesPurgeRouting), before the slots naming it go. Run from the
    // app directory, not from setup's temporary one: a user who had an
    // administrator elevate setup cannot read the administrator's temp.
    GaugeStatus('Removing your routing and mixer settings for the bridge...');
    ExtractTemporaryFile('emusbk_hubd.exe');
    Purger := App + '\setup\emusbk_hubd_purge.exe';
    if not CopyFile(ExpandConstant('{tmp}\emusbk_hubd.exe'), Purger, False) then
    begin
      Log('could not copy the hub to ' + Purger);
      Result := False;
    end else begin
      if not ExecAsOriginalUser(Purger, '--purge-bridge-routing', '', SW_HIDE,
                                ewWaitUntilTerminated, Code) or (Code <> 0) then
      begin
        Log('emusbk_hubd --purge-bridge-routing exit ' + IntToStr(Code));
        Result := False;
      end;
      DeleteFile(Purger);
    end;
    GaugeSet(780);
    if Result then
      Result := RunSetupPsLive(ExpandConstant('{tmp}'), App, 'RemoveBridgeSlots', '', LogFile,
                               780, 850, Code);
  end;

  // The hub comes back whatever happened above, and the panel if one ran.
  GaugeStatus('Starting the hub service...');
  if not RunUserSetup(App, '', Code) then Result := False;
  GaugeSet(970);
  Marker := App + '\setup\restart-panel';
  if FileExists(Marker) then
  begin
    GaugeStatus('Starting the control panel...');
    DeleteFile(Marker);
    ExecAsOriginalUser(App + '\emusbk_panel.exe', '--tray', App, SW_SHOWNORMAL, ewNoWait, Code);
  end;
  GaugeSet(GaugeMax);
end;

// Wait for the uninstall entry to go - the uninstaller hands over to a copy
// of itself and returns at once, so that is how its end shows. Five minutes,
// then it counts as failed. In a waiting PowerShell rather than a Sleep loop
// here: Inno keeps the window painting while it waits on a process, and a
// Sleep loop froze it for the whole uninstall.
function WaitUninstalled(): Boolean;
var
  Code: Integer;
begin
  ExecAndLogOutput(PowerShellExe(),
    '-NoProfile -ExecutionPolicy Bypass -Command "$k = ''Registry::HKEY_LOCAL_MACHINE\' +
    UninstKey() + '''; $end = (Get-Date).AddMinutes(5); ' +
    'while ((Test-Path -LiteralPath $k) -and ((Get-Date) -lt $end)) { Start-Sleep -Milliseconds 250 }"',
    '', SW_HIDE, ewWaitUntilTerminated, Code, @ActionOutput);
  Result := not IsUpgrade();
end;

// Uninstall the whole suite with its progress on THIS page (the owner,
// 2026-10-15), in two halves:
//   1. everything the uninstaller's own step would do - the hub, ASIO, the
//      bridge, the USB driver, the certificate, the settings if chosen -
//      run from here by this package's script, so its "@@progress" lines
//      move the page's bar;
//   2. the installed uninstaller, very silent, told that is done
//      (/ACTIONSDONE=1): the files and the uninstall entry are what is
//      left. One older than that switch repeats step 1, which then finds
//      nothing to remove.
function DoUninstall(RemoveSettings: Boolean; var LogFile: String): Boolean;
var
  App, Uninst, Params, Kept: String;
  Code: Integer;
begin
  App := InstalledApp();
  LogFile := AddBackslash(GetTempDir()) + 'EmuUsbAudioNG-uninstall.log';
  ExtractTemporaryFile('setup-actions.ps1');
  ExtractTemporaryFile('EmuSetup.psm1');
  Result := RunSetupPsLive(ExpandConstant('{tmp}'), App, 'Uninstall',
                           '-RemoveSettings ' + Bit(RemoveSettings), LogFile, 0, 850, Code);

  // Whatever step 1 left, the files and the entry go: an uninstall that
  // stopped half way is the worse state.
  GaugeStatus('Removing the program files...');
  Uninst := RealUninstaller();
  Params := '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /ACTIONSDONE=1 /REMOVESETTINGS=' +
            Bit(RemoveSettings);
  Log('uninstaller: ' + Uninst + ' ' + Params);
  if not Exec(Uninst, Params, '', SW_HIDE, ewWaitUntilTerminated, Code) then Result := False;
  if not WaitUninstalled() then
  begin
    Log('the uninstall entry is still there');
    Result := False;
  end;
  GaugeSet(GaugeMax);

  // The kept setup copy is not the uninstaller's to delete. Run from
  // Programs and Features, it is THIS setup, still running: deleted once
  // it exits (ScheduleKeptSetupCleanup, from DeinitializeSetup).
  if not IsUpgrade() then
  begin
    Kept := App + '\setup\' + KeptSetupName;
    if FileExists(Kept) and not DeleteFile(Kept) then
      CleanupApp := App
    else begin
      RemoveDir(App + '\setup');
      RemoveDir(App);
    end;
  end;
end;

// The kept setup copy that ran this uninstall, and the directories it
// keeps alive: removed by a hidden cmd once this process has exited
// (retried for up to half a minute). rd without /s removes only an
// EMPTY directory - never anything the user put there.
procedure ScheduleKeptSetupCleanup();
var
  Kept, Params: String;
  Code: Integer;
begin
  if CleanupApp = '' then Exit;
  Kept := CleanupApp + '\setup\' + KeptSetupName;
  Params := '/c (for /l %i in (1,1,30) do @if exist "' + Kept + '" (del /f /q "' + Kept +
            '" 2>nul & if exist "' + Kept + '" ping -n 2 127.0.0.1 >nul)) & rd "' +
            CleanupApp + '\setup" 2>nul & rd "' + CleanupApp + '" 2>nul';
  Log('cleanup: cmd ' + Params);
  Exec(ExpandConstant('{cmd}'), Params, '', SW_HIDE, ewNoWait, Code);
  CleanupApp := '';
end;

// Programs and Features opens the maintenance page: it runs a copy of this
// setup kept beside the app, not the bare uninstaller. Beside the app and
// not in ProgramData: what an elevated Uninstall runs must be writable by
// administrators only. QuietUninstallString stays the real uninstaller.
// Called after Inno has written the entry (ssPostInstall).
procedure RegisterArpSetup();
var
  Kept: String;
begin
  Kept := ExpandConstant('{app}\setup\') + KeptSetupName;
  Log('uninstall entry before: ' + InstalledValue('UninstallString'));
  // A repair started from Programs and Features runs from the copy itself.
  if CompareText(ExpandConstant('{srcexe}'), Kept) <> 0 then
    if not CopyFile(ExpandConstant('{srcexe}'), Kept, False) then
    begin
      Log('could not keep a copy of setup as ' + Kept +
          ' - Programs and Features runs the bare uninstaller');
      Exit;
    end;
  RegWriteStringValue(HKLM64, UninstKey(), 'UninstallString', '"' + Kept + '" /ARP');
end;

procedure UpdateMaintPage();
begin
  // Checking a radio button fires its OnClick: during CreateMaintPage that
  // can come before the controls below exist.
  if (CbSettings = nil) or (LblSettings = nil) or (RbRepair = nil) then Exit;
  CbSettings.Enabled := not RbRepair.Checked;
  LblSettings.Enabled := CbSettings.Enabled;
  if RbRepair.Checked then
  begin
    LblSettings.Caption := 'Repair and update always keep your settings.';
    WizardForm.NextButton.Caption := SetupMessage(msgButtonNext);
  end else if (RbBridge <> nil) and RbBridge.Checked then
  begin
    LblSettings.Caption := 'The bridge endpoints themselves, with your routing and ' +
      'mixer settings for them. (Other accounts on this computer keep theirs, unused.)';
    WizardForm.NextButton.Caption := '&Remove';
  end else begin
    LblSettings.Caption := 'Routing, mixer settings, presets, endpoint and bridge names, ' +
      'the ASIO slot each E-mu box holds, and the Netplay''s port and allowed ' +
      'computers, for every account on this computer.';
    WizardForm.NextButton.Caption := '&Uninstall';
  end;
end;

procedure MaintChoiceClick(Sender: TObject);
begin
  UpdateMaintPage();
end;

// One choice: a bold radio button with a line of explanation under it.
function AddChoice(Caption, Note: String; var Y: Integer): TNewRadioButton;
var
  L: TNewStaticText;
begin
  Result := TNewRadioButton.Create(MaintPage);
  Result.Parent := MaintPage.Surface;
  Result.Left := 0;
  Result.Top := Y;
  Result.Width := MaintPage.SurfaceWidth;
  Result.Caption := Caption;
  Result.Font.Style := [fsBold];
  Result.OnClick := @MaintChoiceClick;
  Y := Y + Result.Height + ScaleY(2);
  L := TNewStaticText.Create(MaintPage);
  L.Parent := MaintPage.Surface;
  L.Left := ScaleX(18);
  L.Top := Y;
  L.Width := MaintPage.SurfaceWidth - ScaleX(18);
  L.WordWrap := True;
  L.Caption := Note;
  Y := Y + L.Height + ScaleY(10);
end;

procedure CreateMaintPage();
var
  Installed, Mode: String;
  Y: Integer;
begin
  Installed := InstalledValue('DisplayVersion');
  MaintPage := CreateCustomPage(wpWelcome, '{#AppName} is already installed',
    'Version ' + Installed + ' is on this computer. What do you want to do?');
  Y := 0;
  if Installed = '{#SuiteVersion}' then
    RbRepair := AddChoice('Repair',
      'Install version {#SuiteVersion} again over itself, with the same choices. ' +
      'The next pages let you change which parts are installed.', Y)
  else
    RbRepair := AddChoice('Install version {#SuiteVersion}',
      'Replace version ' + Installed + ' with this one, with the same choices. ' +
      'The next pages let you change which parts are installed.', Y);
  if BridgeInstalledNow() then
    RbBridge := AddChoice('Remove the system-audio bridge',
      'Removes the bridge driver and its Windows audio devices. Everything else ' +
      'stays.', Y);
  RbUninstall := AddChoice('Uninstall {#AppName}',
    'Removes everything this setup installed: the drivers, the control panel, ' +
    'the hub service, the ASIO registration and the Netplay.', Y);

  CbSettings := TNewCheckBox.Create(MaintPage);
  CbSettings.Parent := MaintPage.Surface;
  CbSettings.Left := 0;
  CbSettings.Top := Y + ScaleY(4);
  CbSettings.Width := MaintPage.SurfaceWidth;
  CbSettings.Caption := 'Also remove my &settings';
  Y := CbSettings.Top + CbSettings.Height + ScaleY(2);
  LblSettings := TNewStaticText.Create(MaintPage);
  LblSettings.Parent := MaintPage.Surface;
  LblSettings.Left := ScaleX(18);
  LblSettings.Top := Y;
  LblSettings.Width := MaintPage.SurfaceWidth - ScaleX(18);
  LblSettings.WordWrap := True;

  // A removal's progress, at the foot of the page: hidden until one runs
  // (MaintBegin). From the bottom up, so the choices above keep their room.
  MaintDetail := TNewStaticText.Create(MaintPage);
  MaintDetail.Parent := MaintPage.Surface;
  MaintDetail.AutoSize := False;
  MaintDetail.ShowAccelChar := False;
  MaintDetail.SetBounds(0, MaintPage.SurfaceHeight - ScaleY(16), MaintPage.SurfaceWidth, ScaleY(16));
  MaintDetail.Visible := False;
  MaintBar := TNewProgressBar.Create(MaintPage);
  MaintBar.Parent := MaintPage.Surface;
  MaintBar.SetBounds(0, MaintDetail.Top - ScaleY(22), MaintPage.SurfaceWidth, ScaleY(16));
  MaintBar.Min := 0;
  MaintBar.Max := GaugeMax;
  MaintBar.Visible := False;
  MaintStatus := TNewStaticText.Create(MaintPage);
  MaintStatus.Parent := MaintPage.Surface;
  MaintStatus.AutoSize := False;
  MaintStatus.ShowAccelChar := False;
  MaintStatus.SetBounds(0, MaintBar.Top - ScaleY(20), MaintPage.SurfaceWidth, ScaleY(16));
  MaintStatus.Visible := False;

  RbRepair.Checked := True;
  // From Programs and Features' Uninstall button: that is what was asked.
  if HasSwitch('/ARP') then RbUninstall.Checked := True;

  // /MAINT and /REMOVESETTINGS: the same choices, from the command line.
  Mode := Lowercase(ExpandConstant('{param:MAINT|}'));
  if Mode = 'removebridge' then
  begin
    if RbBridge <> nil then RbBridge.Checked := True
    else begin
      Log('/MAINT=removebridge: the bridge is not installed - nothing to do');
      MaintNothing := True;
    end;
  end else if Mode = 'uninstall' then
    RbUninstall.Checked := True
  else if (Mode <> '') and (Mode <> 'repair') then
  begin
    Log('/MAINT=' + Mode + ': unknown - nothing done');
    MaintNothing := True;
  end;
  CbSettings.Checked := ExpandConstant('{param:REMOVESETTINGS|0}') = '1';
  UpdateMaintPage();
end;

// Test signing is no longer announced here: routing alone and the Netplay
// need none. The components page says it when a driver is chosen
// (DriverCostAccepted).
function InitializeSetup(): Boolean;
begin
  Result := True;
  MigrateTasksRecord();
end;

{ An unsigned kernel driver was chosen (owner, 2026-12-09: "warn about
  unsigned driver cost"): what it costs, said before anything happens, when
  test signing is off - with it on, the cost is already paid. Yes goes on;
  No stays on the components page. A silent run takes Yes, as it always
  installed the drivers whatever test signing was. }
function DriverCostAccepted(): Boolean;
var
  What: String;
begin
  Result := True;
  if TestSigningOn() then Exit;
  What := '';
  if WizardIsComponentSelected('core\emu') then What := 'the E-MU USB driver';
  if WizardIsComponentSelected('core\bridge') then
  begin
    if What <> '' then What := What + ' and ';
    What := What + 'the Windows audio bridge driver';
  end;
  if What = '' then Exit;
  Result := SuppressibleMsgBox(
    'You chose ' + What + ', which Microsoft has not signed.' + #13#10#13#10 +
    'It carries this project''s own signature, and Windows loads such a driver ' +
    'only in test-signing mode. That costs:' + #13#10#13#10 +
    '  - Secure Boot must be off (in the computer''s firmware settings);' + #13#10 +
    '  - test signing must be on: bcdedit /set testsigning on, then a restart;' + #13#10 +
    '  - Windows shows "Test Mode" in a corner of the desktop;' + #13#10 +
    '  - some programs refuse to run in test mode (some games'' anti-cheat, ' +
    'some company security policies).' + #13#10#13#10 +
    'Test signing is OFF on this computer now. Setup installs the driver, but it ' +
    'will not start until test signing is on.' + #13#10#13#10 +
    'Install it anyway? (No goes back to the list.)',
    mbConfirmation, MB_YESNO, IDYES) = IDYES;
end;

{ The small picture at the top right of every page sat hard against the
  window's right edge on the Windows 10 notebook (owner, 2026-10-15; the
  desktop showed a few pixels): moved left by SmallPicShift, and the page
  titles beside it narrowed by as much, so the two never overlap. Logged,
  with the box's size, as the box is not the same on every machine. }
const
  SmallPicShift = 10;

procedure ShiftSmallPicture();
var
  D: Integer;
  Pic: TBitmapImage;
begin
  Pic := WizardForm.WizardSmallBitmapImage;
  D := ScaleX(SmallPicShift);
  // (No line may START with "[": Inno takes it for a section header.)
  Log(Format('small picture box: %dx%d at x %d (window client %d wide); moved left by %d', [
    Pic.Width, Pic.Height, Pic.Left, WizardForm.ClientWidth, D]));
  Pic.Left := Pic.Left - D;
  if WizardForm.PageNameLabel.Left + WizardForm.PageNameLabel.Width > Pic.Left then
    WizardForm.PageNameLabel.Width := Pic.Left - WizardForm.PageNameLabel.Left;
  if WizardForm.PageDescriptionLabel.Left + WizardForm.PageDescriptionLabel.Width > Pic.Left then
    WizardForm.PageDescriptionLabel.Width := Pic.Left - WizardForm.PageDescriptionLabel.Left;
end;

procedure InitializeWizard();
begin
  ShiftSmallPicture();
  if IsUpgrade() then CreateMaintPage();
  // InitializeWizard and the first CurPageChanged both run before the
  // wizard is shown: a timer catches it once it is.
  if not WizardSilent() then
    RaiseTimer := SetTimer(0, 0, 100, CreateCallback(@RaiseWizard));
end;

// The license was accepted at the first install.
function ShouldSkipPage(PageID: Integer): Boolean;
begin
  Result := (MaintPage <> nil) and (PageID = wpLicense);
end;

// Inno sets the Next caption back on every page change.
procedure CurPageChanged(CurPageID: Integer);
begin
  if (MaintPage <> nil) and (CurPageID = MaintPage.ID) then UpdateMaintPage();
end;

// A removal happens HERE, on the maintenance page's button, and setup
// closes after it: nothing is copied. On a silent run Inno "clicks" Next
// itself, so the same path serves /MAINT; a False return ends that run.
function NextButtonClick(CurPageID: Integer): Boolean;
var
  Ok, Settings, Bridge: Boolean;
  What, LogFile: String;
begin
  Result := True;
  if CurPageID = wpSelectComponents then
  begin
    // The ASIO helper, setup-actions.ps1 and the uninstaller are not a
    // product on their own.
    if not (WizardIsComponentSelected('core') or WizardIsComponentSelected('netplay')) then
    begin
      SuppressibleMsgBox('Choose routing, the Netplay, or both.', mbError, MB_OK, IDOK);
      Result := False;
      Exit;
    end;
    Result := DriverCostAccepted();
    Exit;
  end;
  if (MaintPage = nil) or (CurPageID <> MaintPage.ID) then Exit;
  if MaintNothing then
  begin
    Result := False;
    Exit;
  end;
  // After a removal Next is hidden and Cancel is the Finish button; should
  // Next still be reached (the Enter key), it closes too. Inno refuses
  // WizardForm.Close while Cancel is disabled or hidden.
  if MaintDone then
  begin
    Result := False;
    CloseQuietly := True;
    WizardForm.CancelButton.Enabled := True;
    WizardForm.CancelButton.Visible := True;
    WizardForm.Close;
    Exit;
  end;
  if RbRepair.Checked then Exit;

  Settings := CbSettings.Checked;
  Bridge := (RbBridge <> nil) and RbBridge.Checked;
  if Bridge then What := 'Remove the system-audio bridge'
  else What := 'Uninstall {#AppName}';
  if Settings then What := What + ', and remove the settings listed';
  if not WizardSilent() then
    if MsgBox(What + '?', mbConfirmation, MB_YESNO) <> IDYES then
    begin
      Result := False;
      Exit;
    end;

  WizardForm.NextButton.Enabled := False;
  WizardForm.BackButton.Enabled := False;
  WizardForm.CancelButton.Enabled := False;
  if Bridge then MaintPage.Description := 'Removing the system-audio bridge...'
  else MaintPage.Description := 'Uninstalling...';
  // The choices are made: greyed, and the progress shows below them.
  RbRepair.Enabled := False;
  if RbBridge <> nil then RbBridge.Enabled := False;
  RbUninstall.Enabled := False;
  CbSettings.Enabled := False;
  LblSettings.Enabled := False;
  MaintBusy := True;
  MaintStatus.Caption := '';
  MaintDetail.Caption := '';
  MaintBar.Position := 0;
  MaintStatus.Visible := True;
  MaintBar.Visible := True;
  MaintDetail.Visible := True;
  WizardForm.Repaint;

  if Bridge then Ok := DoRemoveBridge(Settings, LogFile)
  else Ok := DoUninstall(Settings, LogFile);

  // The outcome is said HERE, on the page, not in a message box (the
  // owner, 2026-10-15), and the page stays until Finish.
  MaintBusy := False;
  if Ok then
  begin
    MaintPage.Description := 'Done.';
    MaintBar.Position := GaugeMax;
    if Bridge then MaintStatus.Caption := 'The system-audio bridge is removed.'
    else MaintStatus.Caption := '{#AppName} is uninstalled.';
    MaintDetail.Caption := '';
  end else begin
    MaintPage.Description := 'Part of the removal did not complete.';
    MaintStatus.Caption := 'Part of the removal did not complete. The details are in:';
    MaintDetail.Caption := LogFile;
  end;
  Log('maintenance: ' + MaintStatus.Caption);
  Result := False;
  CloseQuietly := True;
  // A silent run (/MAINT) ends on this False; no one presses Finish.
  if WizardSilent() then Exit;
  MaintDone := True;
  // ONE button, and it is CANCEL, captioned Finish: Inno closes the wizard
  // only through Cancel, and refuses to while Cancel cannot take the focus
  // - disabled OR HIDDEN. A hidden Cancel beside a Finish on Next left both
  // Finish and the window's X dead (suite 1.0.0.10; measured both ways).
  WizardForm.NextButton.Visible := False;
  WizardForm.BackButton.Visible := False;
  WizardForm.CancelButton.Caption := SetupMessage(msgButtonFinish);
  WizardForm.CancelButton.Enabled := True;
  WizardForm.CancelButton.Visible := True;
end;

procedure CancelButtonClick(CurPageID: Integer; var Cancel, Confirm: Boolean);
begin
  if CloseQuietly then Confirm := False;
end;

// The kept setup copy that ran an uninstall is deleted once this process
// has gone: at exit, however setup ends - Finish, the close box, a silent
// run - so its 30 s of retries start when it can actually succeed.
procedure DeinitializeSetup();
begin
  ScheduleKeptSetupCleanup();
end;

function UpdateReadyMemo(Space, NewLine, MemoUserInfoInfo, MemoDirInfo,
  MemoTypeInfo, MemoComponentsInfo, MemoGroupInfo, MemoTasksInfo: String): String;
var
  Core, Emu, Bridge, Netplay: Boolean;
begin
  Core := WizardIsComponentSelected('core');
  Emu := WizardIsComponentSelected('core\emu');
  Bridge := WizardIsComponentSelected('core\bridge');
  Netplay := WizardIsComponentSelected('netplay');
  Result := MemoDirInfo + NewLine + NewLine + MemoTypeInfo + NewLine + NewLine +
    MemoComponentsInfo + NewLine + NewLine;
  if MemoTasksInfo <> '' then Result := Result + MemoTasksInfo + NewLine + NewLine;
  // The versions of what THIS choice installs.
  Result := Result + 'Versions in this package:' + NewLine;
  if Emu then
    Result := Result + Space + 'emusbk_usb.sys        {#VerUsb}' + NewLine;
  if Bridge then
    Result := Result + Space + 'emusbk_bridge.sys     {#VerBridge}' + NewLine;
  if Core then
    Result := Result +
      Space + 'emusbk_asio.dll       {#VerAsio}' + NewLine +
      Space + 'emusbk_panel.exe      {#VerPanel}' + NewLine +
      Space + 'emusbk_hubd.exe       {#VerHubd}' + NewLine;
  if Bridge then
    Result := Result + Space + 'emusbk_bridgedev.exe  {#VerBridgedev}' + NewLine;
  if Netplay then
    Result := Result + Space + 'emusbk_netplayd.exe   {#VerNetplay}' + NewLine;
  Result := Result + Space + 'emusbk_asiohelper.exe {#VerAsiohelper}';
  if Emu then
    Result := Result + NewLine + NewLine +
      'Connect your E-mu devices before continuing: each connected box gets ' +
      'its ASIO entry now. A box connected later works at once, and gets its ' +
      'ASIO entry from "Refresh ASIO registrations" on the control panel''s ' +
      'Devices tab.';
  if Emu and FactoryDriverFound() then
    Result := Result + NewLine + NewLine +
      'The factory E-MU driver and control panel are on this computer: they ' +
      'are removed first, with what their own uninstaller leaves behind ' +
      '(kept in ' + ExpandConstant('{app}') + '\factory-backup).';
  if Netplay and OldNetplayFound() then
    Result := Result + NewLine + NewLine +
      'The Netplay installed by its own setup is removed first; its settings ' +
      'and its start at logon are kept.';
  if (Emu or Bridge) and not TestSigningOn() then
    Result := Result + NewLine + NewLine +
      'WARNING: test signing is off - the drivers will not start until it is on.';
end;

// The real uninstaller named by an uninstall entry's QuietUninstallString
// ("...\unins000.exe" /SILENT), or ''.
function UninstallerIn(Root: Integer; Key: String): String;
var
  S: String;
begin
  Result := '';
  if not RegQueryStringValue(Root, Key, 'QuietUninstallString', S) then
    if not RegQueryStringValue(Root, Key, 'UninstallString', S) then Exit;
  if (Length(S) > 1) and (S[1] = '"') then
  begin
    Delete(S, 1, 1);
    if Pos('"', S) > 0 then Result := Copy(S, 1, Pos('"', S) - 1);
  end;
end;

// Remove the Netplay's own setup (the retired one, OldNetplayFound): its
// uninstaller, very silent and keeping the settings, quits it, removes its
// logon entry, its firewall rule and its files. Whether it started at logon
// is read first and handed to UserSetup. That is the HKCU of the account
// that approved the elevation - the user's, unless an administrator's
// password was typed in for a standard user (then its tray menu sets it
// again). Its uninstaller hands over to a copy of itself and returns at
// once, so the end shows as its entry going (30 s at most). A failure is
// logged and setup goes on: the two copies then stand side by side.
procedure RemoveOldNetplay();
var
  Uninst, V, Path: String;
  Code: Integer;
begin
  if not OldNetplayFound() then Exit;
  NetplayWasAutostart := RegQueryStringValue(HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run',
                                             NetplayRunValue, V) and (V <> '');
  Log('the Netplay''s own setup is installed; it started at logon: ' + Bit(NetplayWasAutostart));
  Uninst := UninstallerIn(OldNetplayRoot, OldNetplayUninstKey);
  if (Uninst = '') or not FileExists(Uninst) then
  begin
    Log('its uninstaller is not there: ' + Uninst);
    Exit;
  end;
  if not Exec(Uninst, '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /REMOVESETTINGS=0', '',
              SW_HIDE, ewWaitUntilTerminated, Code) then
  begin
    Log('its uninstaller did not run: ' + SysErrorMessage(Code));
    Exit;
  end;
  if OldNetplayRoot = HKLM32 then Path := 'SOFTWARE\WOW6432Node\' + Copy(OldNetplayUninstKey, 10, Length(OldNetplayUninstKey))
  else Path := OldNetplayUninstKey;
  Exec(PowerShellExe(),
    '-NoProfile -ExecutionPolicy Bypass -Command "$k = ''Registry::HKEY_LOCAL_MACHINE\' + Path +
    '''; $end = (Get-Date).AddSeconds(30); ' +
    'while ((Test-Path -LiteralPath $k) -and ((Get-Date) -lt $end)) { Start-Sleep -Milliseconds 250 }"',
    '', SW_HIDE, ewWaitUntilTerminated, Code);
  if OldNetplayFound() then Log('the Netplay''s own setup is still installed after its uninstaller')
  else Log('the Netplay''s own setup is removed');
end;

// Before any file is replaced: the Netplay's own setup goes if the Netplay
// is chosen, then the hub service, the panel and the Netplay stop, which
// hold the deployed files open. setup-actions.ps1 is not in the app
// directory yet on a first install, so it runs from the temporary one,
// beside the module it imports. (Line comments here: a brace comment ends
// at the first closing brace, so it cannot mention a constant.)
function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Code: Integer;
begin
  Result := '';
  if WizardIsComponentSelected('netplay') then RemoveOldNetplay();
  ExtractTemporaryFile('setup-actions.ps1');
  ExtractTemporaryFile('EmuSetup.psm1');
  if not RunSetupPs(ExpandConstant('{tmp}'), 'Prepare', '', '', Code) then
    Result := 'Could not stop the E-mu hub service, control panel or Netplay (exit ' +
              IntToStr(Code) + '). Close them and try again.';
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Code: Integer;
  LogFile, Extra: String;
  Core, Netplay: Boolean;
begin
  if CurStep = ssInstall then
    DeleteFile(ExpandConstant('{app}\setup\reboot-required'));

  if CurStep = ssPostInstall then
  begin
    Core := WizardIsComponentSelected('core');
    Netplay := WizardIsComponentSelected('netplay');
    LogFile := ExpandConstant('{app}\logs\install.log');
    Extra := '-Core ' + Bit(Core) +
             ' -Emu ' + Bit(WizardIsComponentSelected('core\emu')) +
             ' -Bridge ' + Bit(WizardIsComponentSelected('core\bridge')) +
             ' -Netplay ' + Bit(Netplay) +
             ' -Asio ' + Bit(WizardIsTaskSelected('asio')) +
             ' -Firewall ' + FirewallChoice('firewall') +
             ' -NetplayFirewall ' + FirewallChoice('netfirewall');
    WizardForm.StatusLabel.Caption := 'Installing the drivers and registering the devices...';
    SetupFailed := not RunSetupPsLive(ExpandConstant('{app}\setup'), ExpandConstant('{app}'),
                                      'Install', Extra, LogFile, GaugeFiles, GaugeInstall, Code);

    if Core then WizardForm.StatusLabel.Caption := 'Starting the hub service...'
    else WizardForm.StatusLabel.Caption := 'Finishing the Netplay...';
    if not RunUserSetup(ExpandConstant('{app}'),
                        '-Core ' + Bit(Core) + ' -Netplay ' + Bit(Netplay) +
                        ' -NetplayAutostart ' + Bit(Netplay and
                          (WizardIsTaskSelected('autostart') or NetplayWasAutostart)),
                        Code) then SetupFailed := True;

    // The panel ALWAYS runs once setup is done (owner, 2026-10-16): in
    // the tray, as the user, ticked box or not and silent or not -
    // Prepare stopped it, and the suite without it shows nothing. The
    // Finish page's "Open the control panel" then only opens its window:
    // a second launch surfaces the running one (the panel's singleton).
    // Not with the Netplay alone: there is no panel.
    if Core then
    begin
      WizardForm.StatusLabel.Caption := 'Starting the control panel...';
      if not ExecAsOriginalUser(ExpandConstant('{app}\emusbk_panel.exe'), '--tray',
                                ExpandConstant('{app}'), SW_SHOWNORMAL, ewNoWait, Code) then
        Log('could not start the control panel: ' + SysErrorMessage(Code));
    end;
    GaugeSet(GaugeMax - 20);

    WizardForm.StatusLabel.Caption := 'Finishing...';
    RegisterArpSetup();
    GaugeSet(GaugeMax);

    if SetupFailed then
      SuppressibleMsgBox(
        'Part of the installation did not complete.' + #13#10#13#10 +
        'The files are installed, but a driver, the ASIO registration, the ' +
        'hub service or the Netplay step reported a problem. The details are in:' + #13#10#13#10 +
        '    ' + LogFile + #13#10#13#10 +
        'Running this setup again repeats every step.',
        mbError, MB_OK, IDOK);
  end;
end;

function NeedRestart(): Boolean;
begin
  { The bridge driver was still loaded when its new build was staged
    (Install-EmuBridge): the new one runs only after a restart. }
  Result := FileExists(ExpandConstant('{app}\setup\reboot-required'));
end;

{ ---- uninstall ---------------------------------------------------- }

{ The uninstaller's bar has the same problem as setup's, and Inno resets
  its own when it starts deleting files - after usUninstall, where all the
  real work runs - so a bar we moved would jump back. So Inno's is hidden
  and this one stands in its place: the "@@progress" lines move it to 90%,
  and the file deletion, under a second, is the rest. }
var
  UninstallBar: TNewProgressBar;

procedure InitializeUninstallProgressForm();
var
  B: TNewProgressBar;
begin
  B := UninstallProgressForm.ProgressBar;
  UninstallBar := TNewProgressBar.Create(UninstallProgressForm);
  UninstallBar.Parent := B.Parent;
  UninstallBar.SetBounds(B.Left, B.Top, B.Width, B.Height);
  UninstallBar.Anchors := B.Anchors;
  UninstallBar.Min := 0;
  UninstallBar.Max := GaugeMax;
  UninstallBar.Position := 0;
  B.Visible := False;
end;

procedure UninstallOutput(const S: String; const Error, FirstLine: Boolean);
var
  Rest: String;
  P: Integer;
begin
  if Copy(S, 1, 11) <> '@@progress ' then Exit;
  Log(S);
  Rest := Copy(S, 12, Length(S));
  P := Pos(' ', Rest);
  if (P = 0) or (UninstallBar = nil) then Exit;
  UninstallProgressForm.StatusLabel.Caption := Copy(Rest, P + 1, Length(Rest));
  UninstallBar.Position := (GaugeMax - 100) * StrToIntDef(Copy(Rest, 1, P - 1), 0) div 100;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Code: Integer;
  RemoveSettings, Ok: Boolean;
  LogFile, Choice: String;
begin
  // Setup's kept copy is not in the uninstall log. Deleted here when the
  // uninstaller runs on its own; when that copy is what started it, it is
  // still running and setup deletes it after (ScheduleKeptSetupCleanup).
  if CurUninstallStep = usPostUninstall then
  begin
    DeleteFile(ExpandConstant('{app}\setup\') + KeptSetupName);
    RemoveDir(ExpandConstant('{app}\setup'));
    RemoveDir(ExpandConstant('{app}'));
  end;
  if CurUninstallStep <> usUninstall then Exit;

  // Setup's maintenance page has done all of this itself, with the progress
  // on its own page (DoUninstall): the files and this entry are what is left.
  if ExpandConstant('{param:ACTIONSDONE|0}') = '1' then
  begin
    Log('the drivers, ASIO and the settings were removed by setup (/ACTIONSDONE=1)');
    Exit;
  end;

  { The owner's choice (2026-10-15): ask, and default to KEEPING them. The
    slot bindings are what keep a DAW project pointing at the same box
    after a reinstall. A silent uninstall keeps them, unless told
    otherwise: /REMOVESETTINGS=0|1 answers the question in advance (setup's
    maintenance page, scripts). }
  RemoveSettings := False;
  Choice := ExpandConstant('{param:REMOVESETTINGS|}');
  if Choice <> '' then
    RemoveSettings := Choice = '1'
  else if not UninstallSilent() then
    RemoveSettings := MsgBox(
      'Also remove your settings?' + #13#10#13#10 +
      'Routing, mixer settings, presets, endpoint and bridge names, which ' +
      'ASIO slot each E-mu box holds, and the Netplay''s port and allowed ' +
      'computers.' + #13#10#13#10 +
      'Choose No to keep them for a later reinstall.',
      mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES;

  LogFile := AddBackslash(GetTempDir()) + 'EmuUsbAudioNG-uninstall.log';
  // Read as it prints, so the bar follows (UninstallOutput).
  Ok := ExecAndLogOutput(PowerShellExe(),
          SetupPsParams(ExpandConstant('{app}\setup'), ExpandConstant('{app}'), 'Uninstall',
                        '-RemoveSettings ' + Bit(RemoveSettings), LogFile),
          '', SW_HIDE, ewWaitUntilTerminated, Code, @UninstallOutput) and (Code = 0);
  Log('setup-actions.ps1 Uninstall exit ' + IntToStr(Code));
  if UninstallBar <> nil then UninstallBar.Position := GaugeMax - 100;
  if not Ok then
    if not UninstallSilent() then
      { No line may START with a #13#10 literal: ISPP reads it as a directive. }
      MsgBox('Part of the removal did not complete. The details are in:' + #13#10#13#10 +
             '    ' + LogFile, mbError, MB_OK);
end;
