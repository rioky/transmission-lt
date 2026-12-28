; Inno Setup script for transmission-lt (libtorrent RPC daemon).
; Build with:  ISCC /DAppVersion=0.1.6 setup\windows\setup.iss
; (make_installer.bat does this, reading the version from
; packaging/arch/PKGBUILD.) Output: dist\transmission-lt-<version>-setup_64bit.exe
; Single self-contained exe (static libtorrent, no DLLs), so the
; installer is just the exe plus a shortcut and an optional
; start-at-login task. Per-user install (PrivilegesRequired=lowest).
; The daemon uses %APPDATA%\transmission\daemon by default, the
; same config dir as upstream transmission-daemon.

#ifndef AppVersion
  #error "Pass /DAppVersion=x.y.z to ISCC (make_installer.bat does this)"
#endif

#define AppName "transmission-lt"
#define AppVerName AppName + " " + AppVersion
#define AppPublisher "Reki"
#define AppURL "https://git.rioky.net/Reki/transmission-lt"
#define AppExeName "transmission-lt.exe"
#define AppId "{{7C41E2A8-5B3D-4F90-9A1E-2D6C8F4B5A10}}"

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "russian"; MessagesFile: "compiler:Languages\Russian.isl"

[Setup]
AppId={#AppId}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppVerName}
AppCopyright=Copyright (c) 2026 {#AppPublisher}
AppPublisher={#AppPublisher}
AppPublisherURL={#AppURL}
AppSupportURL={#AppURL}
AppUpdatesURL={#AppURL}
UninstallDisplayIcon={app}\{#AppExeName}
UninstallDisplayName={#AppName}
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible

DefaultDirName={localappdata}\Programs\transmission-lt
DefaultGroupName={#AppName}
AllowNoIcons=yes
PrivilegesRequired=lowest
CloseApplications=yes
RestartApplications=no
DisableProgramGroupPage=yes

OutputDir=..\..\dist
OutputBaseFilename=transmission-lt-{#AppVersion}-setup_64bit

Compression=lzma2/max
SolidCompression=yes

VersionInfoVersion={#AppVersion}.0
VersionInfoTextVersion={#AppVersion}
VersionInfoCompany={#AppPublisher}
VersionInfoDescription={#AppName} installer
VersionInfoProductName={#AppName}
VersionInfoProductVersion={#AppVersion}.0

WizardStyle=modern
ShowLanguageDialog=yes
LanguageDetectionMethod=locale

[Tasks]
Name: autostart; Description: "Start {#AppName} when Windows starts"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "..\..\{#AppExeName}"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\README.md"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\{#AppName}"; Filename: "{app}\{#AppExeName}"; WorkingDir: "{app}"
Name: "{group}\{cm:UninstallProgram,{#AppName}}"; Filename: "{uninstalexe}"; WorkingDir: "{app}"
Name: "{group}\Read me"; Filename: "{app}\README.md"; WorkingDir: "{app}"
Name: "{group}\Home page"; Filename: "{#AppURL}"; WorkingDir: "{app}"

[Registry]
; Start at login: HKCU Run key, per-user, no admin needed.
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "{#AppName}"; ValueData: """{app}\{#AppExeName}"""; Flags: uninsdeletevalue; Tasks: autostart

[Run]
Filename: "{app}\{#AppExeName}"; Description: "{cm:LaunchProgram,{#AppName}}"; Flags: nowait postinstall skipifsilent
