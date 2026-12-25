; iscc /DStageDir=<staged tree> /DAppVersion=<x.y.z> vicinae.iss

#ifndef StageDir
  #error Pass /DStageDir=<path to a tree staged with cmake --install>
#endif
#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef Arch
  #define Arch "x64"
#endif
#if Arch == "arm64"
  #define ArchAllowed "arm64"
#else
  #define ArchAllowed "x64compatible"
#endif

[Setup]
AppId={{C698C8E4-B6C9-4C86-A9AA-520A6D2E45A1}
AppName=Vicinae
AppVersion={#AppVersion}
; the self updater checks this against the version announced by the release feed
VersionInfoVersion={#AppVersion}
AppPublisher=Vicinae
AppPublisherURL=https://vicinae.com
AppSupportURL=https://github.com/vicinaehq/vicinae
DefaultDirName={autopf}\Vicinae
DefaultGroupName=Vicinae
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed={#ArchAllowed}
ArchitecturesInstallIn64BitMode={#ArchAllowed}
OutputBaseFilename=vicinae-{#Arch}-setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
SetupIconFile=vicinae.ico
CloseApplications=force
RestartApplications=no
UninstallDisplayName=Vicinae
UninstallDisplayIcon={app}\bin\vicinae-server.exe

[Tasks]
Name: "autostart"; Description: "Start Vicinae when you log in"

[Files]
Source: "{#StageDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Registry]
; URL scheme handlers. Also self-registered by the server at startup; declared
; here so uninstall cleans them up.
Root: HKCU; Subkey: "Software\Classes\vicinae"; ValueType: string; ValueData: "URL:vicinae"; Flags: uninsdeletekey
Root: HKCU; Subkey: "Software\Classes\vicinae"; ValueType: string; ValueName: "URL Protocol"; ValueData: ""
Root: HKCU; Subkey: "Software\Classes\vicinae\DefaultIcon"; ValueType: string; ValueData: "{app}\bin\vicinae-server.exe,0"
Root: HKCU; Subkey: "Software\Classes\vicinae\shell\open\command"; ValueType: string; ValueData: """{app}\bin\vicinae-url-handler.exe"" ""%1"""
Root: HKCU; Subkey: "Software\Classes\raycast"; ValueType: string; ValueData: "URL:raycast"; Flags: uninsdeletekey
Root: HKCU; Subkey: "Software\Classes\raycast"; ValueType: string; ValueName: "URL Protocol"; ValueData: ""
Root: HKCU; Subkey: "Software\Classes\raycast\DefaultIcon"; ValueType: string; ValueData: "{app}\bin\vicinae-server.exe,0"
Root: HKCU; Subkey: "Software\Classes\raycast\shell\open\command"; ValueType: string; ValueData: """{app}\bin\vicinae-url-handler.exe"" ""%1"""
Root: HKCU; Subkey: "Software\Classes\com.raycast"; ValueType: string; ValueData: "URL:com.raycast"; Flags: uninsdeletekey
Root: HKCU; Subkey: "Software\Classes\com.raycast"; ValueType: string; ValueName: "URL Protocol"; ValueData: ""
Root: HKCU; Subkey: "Software\Classes\com.raycast\DefaultIcon"; ValueType: string; ValueData: "{app}\bin\vicinae-server.exe,0"
Root: HKCU; Subkey: "Software\Classes\com.raycast\shell\open\command"; ValueType: string; ValueData: """{app}\bin\vicinae-url-handler.exe"" ""%1"""

[Icons]
Name: "{autoprograms}\Vicinae"; Filename: "{app}\bin\vicinae-server.exe"
Name: "{userstartup}\Vicinae"; Filename: "{app}\bin\vicinae-server.exe"; Tasks: autostart

[Run]
Filename: "{app}\bin\vicinae-server.exe"; Description: "Launch Vicinae"; Flags: nowait postinstall skipifsilent
; relaunch after a self update (the server runs setup with /AUTOUPDATE=1)
Filename: "{app}\bin\vicinae-server.exe"; Flags: nowait; Check: IsAutoUpdate

[UninstallRun]
Filename: "{sys}\taskkill.exe"; Parameters: "/f /im vicinae-server.exe"; Flags: runhidden; RunOnceId: "KillServer"

[Code]
// A running program can't be opened for writing.
function ServerRunning: Boolean;
var
  Stream: TFileStream;
begin
  Result := False;
  if not FileExists(ExpandConstant('{app}\bin\vicinae-server.exe')) then
    Exit;
  try
    Stream := TFileStream.Create(ExpandConstant('{app}\bin\vicinae-server.exe'), fmOpenReadWrite);
    Stream.Free;
  except
    Result := True;
  end;
end;

// Setup isn't elevated, so it can't close a server that is: ask it to quit instead.
procedure QuitServer;
var
  Code, I: Integer;
begin
  if not ServerRunning then
    Exit;
  if not Exec(ExpandConstant('{app}\bin\vicinae-url-handler.exe'), 'vicinae://kill', '', SW_HIDE, ewWaitUntilTerminated, Code) or (Code <> 0) then
    Exit;
  for I := 1 to 100 do begin
    if not ServerRunning then
      Exit;
    Sleep(100);
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  QuitServer;
  Result := '';
end;

// The "Run as administrator" setting's task, named in win-elevation.cpp. Removing it takes an UAC prompt.
procedure RemoveAdminTask;
var
  Code: Integer;
  Task: String;
begin
  Task := '"Vicinae as administrator (' + GetUserNameString + ')"';
  if Exec(ExpandConstant('{sys}\schtasks.exe'), '/Query /TN ' + Task, '', SW_HIDE, ewWaitUntilTerminated, Code) and (Code = 0) then
    ShellExec('runas', ExpandConstant('{sys}\schtasks.exe'), '/Delete /F /TN ' + Task, '', SW_HIDE, ewWaitUntilTerminated, Code);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then begin
    QuitServer;
    RemoveAdminTask;
  end;
end;

function IsAutoUpdate: Boolean;
begin
  Result := ExpandConstant('{param:AUTOUPDATE|0}') = '1';
end;
