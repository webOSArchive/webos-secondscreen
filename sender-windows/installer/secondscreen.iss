; webOS Second Screen for Windows — installer (Inno Setup 6).
;
; One admin prompt does everything that needs admin rights, once:
;   - installs the sender, a Start-menu entry and (optionally) a sign-in entry
;   - adds 1024x768 to the Virtual Display Driver's settings, which stay
;     writable by the signed-in user so the app can manage them unelevated
;   - installs the Virtual Display Driver (VDD, MIT, signed by its authors),
;     unless the user already has it, in which case it is theirs and left alone
;   - opens TCP 5959 in Windows Firewall for the sender
; Uninstall reverses each step, and removes the driver only if this
; installer put it there.
;
; Build: ..\build.ps1 -Installer  (or ISCC /DSenderExe=<path to exe> secondscreen.iss)

#define AppName "webOS Second Screen"
; The version comes from ..\VERSION (build.ps1 passes it as /DAppVersion;
; a bare ISCC run reads the file itself).
#ifndef AppVersion
  #define VerFile FileOpen(AddBackslash(SourcePath) + "..\VERSION")
  #define AppVersion Trim(FileRead(VerFile))
  #expr FileClose(VerFile)
#endif
#define ExeName "secondscreen-sender.exe"
#ifndef SenderExe
  #define SenderExe "..\build\secondscreen-sender.exe"
#endif

[Setup]
AppId={{3530ECBA-5E93-45DD-8989-30BA212A4DE6}
AppName={#AppName}
AppVersion={#AppVersion}
AppPublisher=webOS Archive
AppPublisherURL=https://github.com/webOSArchive/webos-secondscreen
AppSupportURL=https://github.com/webOSArchive/webos-secondscreen/issues
DefaultDirName={autopf}\{#AppName}
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; Windows 10 1703: per-monitor DPI awareness v2 and DuplicateOutput1
MinVersion=10.0.15063
OutputDir=..\build\installer
OutputBaseFilename=webOS-SecondScreen-Setup-{#AppVersion}
SetupIconFile=..\res\app.ico
UninstallDisplayIcon={app}\{#ExeName}
UninstallDisplayName={#AppName}
WizardStyle=modern
Compression=lzma2
SolidCompression=yes

[Tasks]
Name: startup; Description: "Start {#AppName} when Windows starts"; Flags: unchecked

[Dirs]
; The app adds display modes to the driver's settings without admin rights.
Name: "C:\VirtualDisplayDriver"; Permissions: authusers-modify; Flags: uninsneveruninstall

[Files]
Source: "{#SenderExe}"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\README.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\third_party\vdd\MttVDD.inf"; DestDir: "{app}\driver"; Flags: ignoreversion
Source: "..\third_party\vdd\mttvdd.cat"; DestDir: "{app}\driver"; Flags: ignoreversion
Source: "..\third_party\vdd\MttVDD.dll"; DestDir: "{app}\driver"; Flags: ignoreversion
Source: "..\third_party\vdd\LICENSE.txt"; DestDir: "{app}\licenses"; DestName: "Virtual-Display-Driver-LICENSE.txt"; Flags: ignoreversion
Source: "..\..\LICENSE"; DestDir: "{app}\licenses"; DestName: "webOS-Second-Screen-LICENSE.txt"; Flags: ignoreversion
; VDD's own default settings, only where there are none yet; --configure-vdd
; then adds 1024x768. Never removed: a VDD the user keeps still needs them.
Source: "..\third_party\vdd\vdd_settings.default.xml"; DestDir: "C:\VirtualDisplayDriver"; DestName: "vdd_settings.xml"; Permissions: authusers-modify; Flags: onlyifdoesntexist uninsneveruninstall

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#ExeName}"

[Registry]
Root: HKA; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "{#AppName}"; ValueData: """{app}\{#ExeName}"""; Flags: uninsdeletevalue; Tasks: startup

[UninstallDelete]
; The installer steps' log (--install-driver etc.), written by the uninstall too.
Type: filesandordirs; Name: "{commonappdata}\webOSSecondScreen"

[Run]
Filename: "{app}\{#ExeName}"; Description: "Start {#AppName} now"; Flags: postinstall nowait skipifsilent runasoriginaluser

[Code]
const
  StateKey = 'Software\webOSArchive\webOS Second Screen';
  FirewallRule = 'webOS Second Screen';
  // secondscreen-sender --install-driver exit codes (src/driver.h)
  DriverInstalled = 0;
  DriverAlreadyPresent = 3;
  DriverInstalledReboot = 4;

var
  RebootNeeded: Boolean;

function RunHidden(const Exe, Params: String; var Code: Integer): Boolean;
begin
  Result := Exec(Exe, Params, '', SW_HIDE, ewWaitUntilTerminated, Code);
end;

function RunSender(const Params: String; var Code: Integer): Boolean;
begin
  Result := RunHidden(ExpandConstant('{app}\{#ExeName}'), Params, Code);
end;

procedure StopSender;
var
  Code: Integer;
begin
  RunHidden(ExpandConstant('{sys}\taskkill.exe'), '/F /IM {#ExeName}', Code);
end;

procedure SetFirewall(Add: Boolean);
var
  Code: Integer;
  Netsh: String;
begin
  Netsh := ExpandConstant('{sys}\netsh.exe');
  RunHidden(Netsh, 'advfirewall firewall delete rule name="' + FirewallRule + '"', Code);
  if Add then
    RunHidden(Netsh, 'advfirewall firewall add rule name="' + FirewallRule + '" dir=in action=allow ' +
      'protocol=TCP localport=5959 profile=private,public enable=yes ' +
      'program="' + ExpandConstant('{app}\{#ExeName}') + '"', Code);
end;

procedure DriverFailed(const What: String);
begin
  Log('virtual display driver install ' + What);
  // The elevated steps log machine-wide (they may run as a different
  // account from the user's), so this path is the same for everyone.
  MsgBox('The virtual display driver could not be installed, so webOS Second Screen will mirror ' +
    'your main display instead of adding a second one.' + #13#10#13#10 +
    'Details are in ' + ExpandConstant('{commonappdata}\webOSSecondScreen\install.log') + '.',
    mbError, MB_OK);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  StopSender;  // an upgrade replaces the running exe
  Result := '';
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Code: Integer;
begin
  if CurStep <> ssPostInstall then Exit;

  // The mode goes into the settings before the driver first reads them.
  RunSender('--configure-vdd', Code);

  WizardForm.StatusLabel.Caption := 'Installing the virtual display driver…';
  if RunSender('--install-driver "' + ExpandConstant('{app}\driver\MttVDD.inf') + '"', Code) then
  begin
    if (Code = DriverInstalled) or (Code = DriverInstalledReboot) then
      RegWriteDWordValue(HKLM, StateKey, 'DriverInstalledByUs', 1)
    else if Code <> DriverAlreadyPresent then
      // Already present: the user's own, or ours from an earlier install
      // (the flag from then stays as it was).
      DriverFailed('failed (exit code ' + IntToStr(Code) + ')');
    if Code = DriverInstalledReboot then RebootNeeded := True;
  end
  else
    DriverFailed('could not be started (' + SysErrorMessage(Code) + ')');

  SetFirewall(True);
end;

function NeedRestart(): Boolean;
begin
  Result := RebootNeeded;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Code: Integer;
  Ours: Cardinal;
begin
  if CurUninstallStep <> usUninstall then Exit;  // before {app} is deleted
  StopSender;
  SetFirewall(False);
  if RegQueryDWordValue(HKLM, StateKey, 'DriverInstalledByUs', Ours) and (Ours = 1) then
    RunSender('--uninstall-driver', Code);
  RegDeleteKeyIncludingSubkeys(HKLM, StateKey);
end;
