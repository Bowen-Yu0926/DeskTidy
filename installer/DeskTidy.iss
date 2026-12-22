; DeskTidy (native / C++) product installer — the ONLY installer.
; (DeskTidyNative.iss was removed in AUDIT3: a second AppId/install
; dir sharing the same data dir, scheduled task, shell verbs and
; file associations meant installing/uninstalling one copy broke the
; other. Do not reintroduce a parallel .iss.)
; Build: scripts\build_native_installer.bat
; Version: VERSION (+ /DMyAppVersion) — bump via scripts\bump_version.py --bump
;
; Runtime prerequisites (AUDIT3 P1-2):
;   * Windows 10 1809+ / 11 x64 — enforced by MinVersion below
;     (ConPTY + OpenSSH client + WebView2 baseline).
;   * VC++ runtime: NOT required — the three exes link the CRT
;     statically (/MT, native/CMakeLists.txt), no redist is shipped.
;   * WebView2 Evergreen Runtime: detected in InitializeSetup;
;     interactive installs are offered the official bootstrapper,
;     silent installs only log (the in-app updater must not break).
;   * FFmpeg is NOT bundled: first screen recording offers an
;     ~80MB download (or uses a system FFmpeg). fd.exe IS bundled.
;
; Setup/uninstall guards ([Code] below):
;   * Downgrade block: installing over a newer installed version
;     aborts (override: /ALLOWDOWNGRADE).
;   * Setup mutex: a second setup/uninstall instance aborts instead
;     of racing file/registry writes.
;   * Uninstall asks about local data (default: purge config/cache
;     + all sensitive material, keep note snapshots; Yes = wipe the
;     whole data dir to the Recycle Bin; silent default is the
;     former, /WIPEDATA forces the latter).

#ifndef MyAppVersion
#define MyAppVersion "5.0.11"
#endif

#define MyAppName "DeskTidy"
#define MyAppPublisher "DeskTidy"
#define MyAppURL "https://github.com/Bowen-Yu0926/DeskTidy"
#define MyAppExeName "desktidy_native.exe"
#define SourceDir ".."

[Setup]
; Keep the long-standing product AppId so upgrades replace prior DeskTidy installs.
AppId={{A7B3C9D1-8E2F-4A5B-9C0D-1E2F3A4B5C6D}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}
AppUpdatesURL={#MyAppURL}
DefaultDirName={localappdata}\Programs\{#MyAppName}
DefaultGroupName={#MyAppName}
AllowNoIcons=yes
OutputDir=..\dist
OutputBaseFilename=DeskTidy_Setup_{#MyAppVersion}
#ifndef DeskTidyCompress
#define DeskTidyCompress "lzma2/fast"
#endif
Compression={#DeskTidyCompress}
SolidCompression=no
WizardStyle=modern
PrivilegesRequired=lowest
; Windows 10 1809 (17763) is the floor: ConPTY for deskTerm, the
; system OpenSSH client and WebView2 Evergreen all assume it.
; Without MinVersion the package installed happily on Win7/8 and
; only failed feature-by-feature at runtime (AUDIT3 P1-2).
MinVersion=10.0.17763
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
UninstallDisplayIcon={app}\{#MyAppExeName}
SetupIconFile=..\assets\app_icon.ico
DisableProgramGroupPage=yes
ShowLanguageDialog=no
LanguageDetectionMethod=locale
VersionInfoVersion={#MyAppVersion}
VersionInfoCompany={#MyAppPublisher}
VersionInfoDescription=DeskTidy
VersionInfoProductName=DeskTidy
VersionInfoProductVersion={#MyAppVersion}
CloseApplications=yes
CloseApplicationsFilter=desktidy_native.exe,deskNote.exe,deskTerm.exe,DeskTidy.exe
; Close negotiation (AUDIT7 F3): `CloseApplications=yes` (not `force`)
; asks the three processes to close gracefully via Restart Manager without
; force-killing them — DeskNote may hold an unsaved note and deskTerm live
; SSH sessions, so a veto must surface as a failed/blocked install, not
; silent data loss. The in-app updater additionally warns before launching
; when DeskNote/deskTerm are running (update_check.cpp). RestartApplications
; only relaunches apps that registered for restart; DeskTidy itself returns
; via the [Run] postinstall entry, DeskNote/deskTerm stay closed after an
; update until the user reopens them.
RestartApplications=yes

[Languages]
Name: "chinesesimplified"; MessagesFile: "languages\ChineseSimplified.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: checkedonce
Name: "desknote"; Description: "创建 DeskNote 快捷方式（桌面 + 开始菜单）"; GroupDescription: "{cm:AdditionalIcons}"; Flags: checkedonce
Name: "startup"; Description: "开机自动启动 {#MyAppName}"; GroupDescription: "启动选项:"; Flags: checkedonce

[InstallDelete]
; Ensure installed release directory never carries a source-tree dev marker.
Type: files; Name: "{app}\desktidy_dev.marker"

[Files]
; Native binaries + runtime assets (exclude per-user folders recreated at runtime).
Source: "{#SourceDir}\native\build\Release\desktidy_native.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\native\build\Release\deskNote.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\native\build\Release\deskTerm.exe"; DestDir: "{app}"; Flags: ignoreversion
; Release\assets\* below includes desknote_icon.ico and deskterm_icon.ico
; (CMake POST_BUILD copies both from repo assets\); deskTerm.exe also
; embeds deskterm_icon.ico as its PE icon (deskterm_icon.rc).
Source: "{#SourceDir}\native\build\Release\assets\*"; DestDir: "{app}\assets"; Excludes: "笔记\*,录屏\*,纪要\*,邮件\*,logs\*"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#SourceDir}\assets\fd\fd.exe"; DestDir: "{app}\assets\fd"; Flags: ignoreversion nocompression skipifsourcedoesntexist
Source: "{#SourceDir}\config\default_settings.json"; DestDir: "{app}\config"; Flags: ignoreversion onlyifdoesntexist
Source: "{#SourceDir}\docs\desktidy.html"; DestDir: "{app}\docs"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#SourceDir}\docs\desknote.html"; DestDir: "{app}\docs"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#SourceDir}\docs\images\*"; DestDir: "{app}\docs\images"; Flags: ignoreversion recursesubdirs createallsubdirs skipifsourcedoesntexist
; Third-party license notices must ship with the bundled components
; (audit #19) — no skipifsourcedoesntexist: a missing notice fails the build.
Source: "{#SourceDir}\THIRD_PARTY_NOTICES.md"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
; No DeskTerm shortcut: it is launched from DeskTidy settings. A manual
; shortcut to deskTerm.exe picks up its embedded deskterm_icon.ico
; (also shipped loose at {app}\assets\deskterm_icon.ico).
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{group}\DeskNote"; Filename: "{app}\deskNote.exe"; IconFilename: "{app}\assets\desknote_icon.ico"; Comment: "DeskNote 记事本"; Tasks: desknote
Name: "{group}\卸载 {#MyAppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon
Name: "{autodesktop}\DeskNote"; Filename: "{app}\deskNote.exe"; IconFilename: "{app}\assets\desknote_icon.ico"; Comment: "DeskNote 记事本"; Tasks: desknote
Name: "{userstartup}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: startup

[Registry]
Root: HKCU; Subkey: "Software\Classes\Directory\Background\shell\DeskTidy"; Flags: uninsdeletekey dontcreatekey
Root: HKCU; Subkey: "Software\Classes\Directory\Background\shell\DeskTidy.new_fence"; Flags: uninsdeletekey dontcreatekey
Root: HKCU; Subkey: "Software\Classes\Directory\Background\shell\DeskTidy.region_fence"; Flags: uninsdeletekey dontcreatekey
Root: HKCU; Subkey: "Software\Classes\Directory\Background\shell\DeskTidy.refresh_fences"; Flags: uninsdeletekey dontcreatekey
Root: HKCU; Subkey: "Software\Classes\Directory\Background\shell\DeskTidy.show_window"; Flags: uninsdeletekey dontcreatekey
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "{#MyAppName}"; Flags: uninsdeletevalue dontcreatekey
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "Desktidy"; Flags: uninsdeletevalue dontcreatekey
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run"; ValueType: binary; ValueName: "{#MyAppName}"; Flags: uninsdeletevalue dontcreatekey
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run"; ValueType: binary; ValueName: "Desktidy"; Flags: uninsdeletevalue dontcreatekey
; Fallbacks for legacy autostart names (native_cleanup DeleteRunValues
; covers these too, but only if the exe still runs at uninstall time).
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "DeskTidy Native"; Flags: uninsdeletevalue dontcreatekey
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run"; ValueType: binary; ValueName: "DeskTidy Native"; Flags: uninsdeletevalue dontcreatekey
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "桌面整理（私人版）"; Flags: uninsdeletevalue dontcreatekey
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run"; ValueType: binary; ValueName: "桌面整理（私人版）"; Flags: uninsdeletevalue dontcreatekey

[Run]
; No skipifsilent: the in-app updater installs with /SILENT and then quits, so
; the postinstall entry is the ONLY thing that brings DeskTidy back. With
; skipifsilent the update finished with no DeskTidy running at all.
Filename: "{app}\{#MyAppExeName}"; Description: "启动 {#MyAppName}"; Flags: nowait postinstall

; No [UninstallRun]: the cleanup exe is launched from
; CurUninstallStepChanged in [Code] so the user's data-disposal
; choice (--wipe-all-data) can be passed through. See below.

[UninstallDelete]
Type: files; Name: "{userstartup}\{#MyAppName}.lnk"
Type: files; Name: "{userstartup}\DeskTidy Native.lnk"
Type: files; Name: "{userstartup}\Desktidy.lnk"
; DeskNote shortcuts are (re)created at runtime, so Inno icon
; tracking alone can miss them (AUDIT3 P1-4).
Type: files; Name: "{autodesktop}\DeskNote.lnk"
Type: files; Name: "{group}\DeskNote.lnk"
Type: files; Name: "{userprograms}\DeskNote.lnk"
; onlyifdoesntexist files are not tracked by the uninstaller.
Type: files; Name: "{app}\config\default_settings.json"
Type: dirifempty; Name: "{app}\config"
Type: dirifempty; Name: "{app}\docs\images"
Type: dirifempty; Name: "{app}\docs"
Type: filesandordirs; Name: "{app}\assets"
Type: filesandordirs; Name: "{app}\logs"

[Code]
// AUDIT3 installer guards: setup/uninstall mutual exclusion,
// downgrade block, WebView2 detection, uninstall data choice.
// The AppMutex directive is deliberately NOT used for the running
// app: CloseApplications + the silent in-app updater own that flow,
// and an AppMutex prompt would abort silent updates. The mutex here
// only serializes setup vs. setup/uninstall.

var
  SetupMutexHandle: THandle;
  WipeAllData: Boolean;

function CreateMutex(lpMutexAttributes: Integer; bInitialOwner: Boolean;
  lpName: String): THandle;
  external 'CreateMutexW@kernel32.dll stdcall';
function GetLastErrorCode: Integer;
  external 'GetLastError@kernel32.dll stdcall';

function AcquireSetupMutex: Boolean;
begin
  SetupMutexHandle := CreateMutex(0, False, 'Local\DeskTidySetupMutex');
  if SetupMutexHandle = 0 then
  begin
    // Cannot enforce exclusivity; proceed rather than block installs
    // on a mutex-creation failure.
    Log('DeskTidy setup mutex creation failed; continuing without it.');
    Result := True;
    Exit;
  end;
  // ERROR_ALREADY_EXISTS (183): another setup/uninstall holds it.
  Result := GetLastErrorCode() <> 183;
  if not Result then
    Log('Another DeskTidy setup/uninstall is already running; aborting.');
end;

function HasSetupParam(const Name: String): Boolean;
var
  I: Integer;
  P: String;
begin
  Result := False;
  for I := 1 to ParamCount do
  begin
    P := ParamStr(I);
    if (CompareText(P, Name) = 0) or
       (CompareText(Copy(P, 1, Length(Name) + 1), Name + '=') = 0) then
    begin
      Result := True;
      Exit;
    end;
  end;
end;

// Compare dotted numeric versions ("5.0.9" vs "5.0.10").
// Returns 1 if A > B, -1 if A < B, 0 if equal/unparseable parts.
function CompareVersions(const A, B: String): Integer;
var
  RestA, RestB, PartA, PartB: String;
  NumA, NumB, I: Integer;
begin
  RestA := A;
  RestB := B;
  Result := 0;
  for I := 1 to 4 do
  begin
    PartA := RestA;
    if Pos('.', RestA) > 0 then
    begin
      PartA := Copy(RestA, 1, Pos('.', RestA) - 1);
      RestA := Copy(RestA, Pos('.', RestA) + 1, Length(RestA));
    end
    else
      RestA := '';
    PartB := RestB;
    if Pos('.', RestB) > 0 then
    begin
      PartB := Copy(RestB, 1, Pos('.', RestB) - 1);
      RestB := Copy(RestB, Pos('.', RestB) + 1, Length(RestB));
    end
    else
      RestB := '';
    NumA := StrToIntDef(PartA, 0);
    NumB := StrToIntDef(PartB, 0);
    if NumA > NumB then
    begin
      Result := 1;
      Exit;
    end;
    if NumA < NumB then
    begin
      Result := -1;
      Exit;
    end;
    if (RestA = '') and (RestB = '') then
      Exit;
  end;
end;

function InstalledVersion: String;
var
  V: String;
begin
  // Same AppId as [Setup]; Inno records uninstall info under
  // <AppId>_is1. Per-user install => HKCU first, HKLM for legacy.
  Result := '';
  if RegQueryStringValue(HKCU,
       'Software\Microsoft\Windows\CurrentVersion\Uninstall\' +
       '{A7B3C9D1-8E2F-4A5B-9C0D-1E2F3A4B5C6D}_is1',
       'DisplayVersion', V) then
    Result := V
  else if RegQueryStringValue(HKLM,
       'Software\Microsoft\Windows\CurrentVersion\Uninstall\' +
       '{A7B3C9D1-8E2F-4A5B-9C0D-1E2F3A4B5C6D}_is1',
       'DisplayVersion', V) then
    Result := V;
end;

function WebView2RuntimeInstalled: Boolean;
var
  V: String;
  Key: String;
begin
  // Evergreen Runtime registers under the EdgeUpdate client GUID
  // {F3017226-FE2A-4295-8BDF-00C3A9A7E4C5} with a 'pv' version value
  // (machine-wide under WOW6432Node on x64, or per-user).
  Key := 'Microsoft\EdgeUpdate\Clients\' +
         '{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}';
  Result :=
    (RegQueryStringValue(HKLM, 'SOFTWARE\WOW6432Node\' + Key, 'pv', V) and
     (V <> '') and (V <> '0.0.0.0')) or
    (RegQueryStringValue(HKLM, 'SOFTWARE\' + Key, 'pv', V) and
     (V <> '') and (V <> '0.0.0.0')) or
    (RegQueryStringValue(HKCU, 'Software\' + Key, 'pv', V) and
     (V <> '') and (V <> '0.0.0.0'));
end;

function InitializeSetup: Boolean;
var
  Installed: String;
  ErrorCode: Integer;
begin
  Result := AcquireSetupMutex;
  if not Result then
  begin
    if not WizardSilent then
      MsgBox('另一个 DeskTidy 安装或卸载程序正在运行，请等它完成后再试。',
             mbError, MB_OK);
    Exit;
  end;

  // Downgrade block: data may already be migrated to the newer
  // schema; an old package silently overwriting it (all files are
  // ignoreversion) can corrupt it. /ALLOWDOWNGRADE is the explicit
  // escape hatch for support/debugging.
  Installed := InstalledVersion;
  if (Installed <> '') and
     (CompareVersions(Installed, '{#MyAppVersion}') > 0) and
     not HasSetupParam('/ALLOWDOWNGRADE') then
  begin
    Log('Downgrade blocked: installed ' + Installed +
        ' > setup {#MyAppVersion}');
    if not WizardSilent then
      MsgBox('本机已安装更新版本的 DeskTidy（' + Installed + '），' +
             '不能用旧版本（{#MyAppVersion}）覆盖安装。' + #13#10 +
             '如确需降级，请先卸载当前版本，或使用 /ALLOWDOWNGRADE 参数。',
             mbError, MB_OK);
    Result := False;
    Exit;
  end;

  // WebView2 Evergreen Runtime: settings/help/DeskNote editing and
  // the SSH terminal render through it. Interactive installs get the
  // official bootstrapper offered; silent installs (in-app updater)
  // only log, so an update never dead-ends on a detection miss.
  if not WebView2RuntimeInstalled then
  begin
    Log('WebView2 Evergreen Runtime not detected.');
    if not WizardSilent then
    begin
      if MsgBox('未检测到 Microsoft Edge WebView2 Runtime。' + #13#10 +
                'DeskTidy 的设置、帮助、DeskNote 编辑与 SSH 终端需要它' +
                '（Windows 11 与多数 Windows 10 已自带）。' + #13#10#13#10 +
                '是 = 打开官方下载页，先装 Runtime 再重新运行本安装包' + #13#10 +
                '否 = 继续安装（上述界面可能无法显示）',
                mbConfirmation, MB_YESNO) = IDYES then
      begin
        ShellExec('open',
          'https://go.microsoft.com/fwlink/p/?LinkId=2124701',
          '', '', SW_SHOWNORMAL, ewNoWait, ErrorCode);
        Result := False;
        Exit;
      end;
    end;
  end;
  Result := True;
end;

function InitializeUninstall: Boolean;
var
  Answer: Integer;
begin
  Result := AcquireSetupMutex;
  if not Result then
  begin
    if not UninstallSilent then
      MsgBox('另一个 DeskTidy 安装或卸载程序正在运行，请等它完成后再试。',
             mbError, MB_OK);
    Exit;
  end;
  // Data disposal choice. Default (No, and every silent uninstall):
  // purge config/cache plus ALL sensitive material — SSH hosts/keys,
  // vault/TOTP sessions, local TOTP store, note sync queues, clipboard
  // pin screenshots (pins\clip_pin_*.png), elevated-save handshake
  // files, temp recording segments (%TEMP%\desktidy_rec, dtff_*.err)
  // and the downloaded FFmpeg — while keeping note snapshots for a
  // future reinstall. Yes: wipe the whole data directory to the
  // Recycle Bin. Either way the 笔记/录屏 folders beside the exe stay.
  WipeAllData := HasSetupParam('/WIPEDATA');
  if not UninstallSilent and not WipeAllData then
  begin
    Answer := MsgBox(
      '是否同时删除 DeskTidy 的全部本地数据？' + #13#10#13#10 +
      '是 = 删除整个数据目录（进回收站，可恢复）' + #13#10 +
      '否 = 只删除配置、缓存与敏感数据（SSH 主机/密钥、登录会话、' +
      '验证器、同步队列、剪贴板贴图截图、提权保存临时文件、' +
      '录屏临时分段、已下载的 FFmpeg），保留笔记快照等' + #13#10 +
      '取消 = 中止卸载' + #13#10#13#10 +
      '两种方式都不会删除安装目录旁的「笔记」与「录屏」文件夹（' +
      ExpandConstant('{app}') + ' 下）。',
      mbConfirmation, MB_YESNOCANCEL);
    if Answer = IDCANCEL then
    begin
      Result := False;
      Exit;
    end;
    WipeAllData := Answer = IDYES;
  end;
  Result := True;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Params: String;
  ResultCode: Integer;
begin
  if CurUninstallStep = usUninstall then
  begin
    // Headless cleanup in the app itself: stop instances, restore
    // desktop/namespace icons, remove autostart/shell verbs/file
    // associations, purge data per the choice above. Runs before
    // files are deleted, while the exe still exists. If the exe is
    // damaged/missing, [Registry]/[UninstallDelete] fallbacks still
    // remove shortcuts and Run values; the scheduled task and file
    // associations would need manual cleanup (logged).
    Params := '--uninstall-cleanup';
    if WipeAllData then
      Params := Params + ' --wipe-all-data';
    if not Exec(ExpandConstant('{app}\{#MyAppExeName}'), Params, '',
                SW_HIDE, ewWaitUntilTerminated, ResultCode) then
      Log('Uninstall cleanup exe could not be launched; ' +
          'registry/shortcut fallbacks only.');
  end;
end;
