; SPDX-License-Identifier: GPL-3.0-only
; Per-user installer: no administrator rights, nothing outside the user's profile.
; Build: ISCC.exe /DAppVersion=0.2.0 /DExe=<path to frame_blood.exe> /O<output folder> frame-blood.iss

#ifndef AppVersion
  #error Pass /DAppVersion=x.y.z
#endif
#ifndef Exe
  #define Exe "..\frame_blood.exe"
#endif

[Setup]
AppId={{7B0B6A52-3C1E-4B57-9C0D-2F4E8A61D3B7}
AppName=frame-blood
AppVersion={#AppVersion}
AppPublisher=frame-blood contributors
AppPublisherURL=https://github.com/diegoreyeszep99/frame-blood
DefaultDirName={localappdata}\Programs\frame-blood
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
LicenseFile=..\LICENSE
SetupIconFile=..\app.ico
UninstallDisplayIcon={app}\frame_blood.exe
OutputBaseFilename=frame-blood-{#AppVersion}-win64-setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
; Asks the user to quit frame-blood from the tray before replacing or removing it.
#ifndef NoMutex
AppMutex=Local\frame-blood-manager,Local\frame-blood-library
#endif

[Tasks]
Name: desktopicon; Description: "{cm:CreateDesktopIcon}"; Flags: unchecked

[Files]
Source: "{#Exe}"; DestDir: "{app}"; DestName: "frame_blood.exe"; Flags: ignoreversion
Source: "..\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\THIRD_PARTY_NOTICES.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\README.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\licenses\*"; DestDir: "{app}\licenses"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\frame-blood"; Filename: "{app}\frame_blood.exe"
Name: "{autodesktop}\frame-blood"; Filename: "{app}\frame_blood.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\frame_blood.exe"; Description: "{cm:LaunchProgram,frame-blood}"; Flags: nowait postinstall skipifsilent

[Code]
const RunKey = 'Software\Microsoft\Windows\CurrentVersion\Run';

// Remove "Start with Windows" only when it points at this installation.
procedure CurUninstallStepChanged(Step: TUninstallStep);
var
  Value: String;
begin
  if (Step = usUninstall) and RegQueryStringValue(HKCU, RunKey, 'frame-blood', Value) then
    if CompareText(RemoveQuotes(Value), ExpandConstant('{app}\frame_blood.exe')) = 0 then
      RegDeleteValue(HKCU, RunKey, 'frame-blood');
end;
