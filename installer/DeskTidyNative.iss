; DeskTidy Native (C++ greenfield) standalone installer
; Build: scripts\build_native_installer.bat

#ifndef MyAppVersion
#define MyAppVersion "5.0.9"
#endif

#define MyAppName "DeskTidy Native"
#define MyAppPublisher "DeskTidy"
#define MyAppExeName "desktidy_native.exe"
#define SourceDir ".."

[Setup]
AppId={{B8C4D0E2-9F3A-4B6C-8D1E-2F3A4B5C6D7E}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion}
AppPublisher={#MyAppPublisher}
DefaultDirName={localappdata}\Programs\DeskTidyNative
DefaultGroupName={#MyAppName}
AllowNoIcons=yes
OutputDir=..\dist
OutputBaseFilename=DeskTidyNative_Setup_{#MyAppVersion}
Compression=lzma2/fast
SolidCompression=no
WizardStyle=modern
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
UninstallDisplayIcon={app}\{#MyAppExeName}
DisableProgramGroupPage=yes
ShowLanguageDialog=no
LanguageDetectionMethod=locale
VersionInfoVersion={#MyAppVersion}
VersionInfoCompany={#MyAppPublisher}
VersionInfoDescription=DeskTidy Native
VersionInfoProductName={#MyAppName}
VersionInfoProductVersion={#MyAppVersion}
CloseApplications=yes
CloseApplicationsFilter=desktidy_native.exe,deskNote.exe,deskTerm.exe

[Languages]
Name: "chinesesimplified"; MessagesFile: "languages\ChineseSimplified.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: checkedonce
Name: "startup"; Description: "开机自动启动 {#MyAppName}"; GroupDescription: "启动选项:"; Flags: checkedonce

[InstallDelete]
Type: files; Name: "{app}\desktidy_dev.marker"

[Files]
Source: "{#SourceDir}\native\build\Release\desktidy_native.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\native\build\Release\deskNote.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\native\build\Release\deskTerm.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\native\build\Release\assets\*"; DestDir: "{app}\assets"; Excludes: "笔记\*,录屏\*,纪要\*,邮件\*,logs\*"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#SourceDir}\assets\fd\fd.exe"; DestDir: "{app}\assets\fd"; Flags: ignoreversion nocompression skipifsourcedoesntexist
Source: "{#SourceDir}\config\default_settings.json"; DestDir: "{app}\config"; Flags: ignoreversion onlyifdoesntexist skipifsourcedoesntexist
Source: "{#SourceDir}\docs\desktidy.html"; DestDir: "{app}\docs"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#SourceDir}\docs\desknote.html"; DestDir: "{app}\docs"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#SourceDir}\docs\images\*"; DestDir: "{app}\docs\images"; Flags: ignoreversion recursesubdirs createallsubdirs skipifsourcedoesntexist
Source: "{#SourceDir}\native\README.md"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#SourceDir}\docs\cpp-greenfield.md"; DestDir: "{app}\docs"; Flags: ignoreversion skipifsourcedoesntexist
; Third-party license notices must ship with the bundled components
; (audit #19) — no skipifsourcedoesntexist: a missing notice fails the build.
Source: "{#SourceDir}\THIRD_PARTY_NOTICES.md"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{group}\卸载 {#MyAppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon
Name: "{userstartup}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: startup

[Run]
Filename: "{app}\{#MyAppExeName}"; Description: "启动 {#MyAppName}"; Flags: nowait postinstall

[UninstallRun]
; Headless cleanup: stop other instances, restore desktop/namespace icons,
; remove autostart + shell verbs + Run values, purge config/cache/logs while
; preserving user 笔记/录屏/纪要 document folders.
Filename: "{app}\{#MyAppExeName}"; Parameters: "--uninstall-cleanup"; Flags: runhidden waituntilterminated; RunOnceId: "DeskTidyNativeUninstallCleanup"

[UninstallDelete]
Type: files; Name: "{userstartup}\{#MyAppName}.lnk"
Type: files; Name: "{userstartup}\DeskTidy Native.lnk"
; Runtime caches beside the exe. Never list 笔记/录屏/纪要 (user documents).
Type: filesandordirs; Name: "{app}\assets"
Type: filesandordirs; Name: "{app}\logs"
