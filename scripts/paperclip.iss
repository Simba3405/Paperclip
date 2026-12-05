; Paperclip v0.5.0 安装包（Inno Setup 6，Qt 6 Studio 默认）
; 用法: & "<Inno Setup 6>\ISCC.exe" scripts\paperclip.iss
; 先运行: .\scripts\package.ps1 -SkipProbes   (产出 dist\Paperclip-v0.5.0)
; 默认压缩 lzma2/fast（快优先）；若要最小体积改 lzma2/ultra64（慢）。
; 发布内容以 scripts\package.ps1 为准：默认 Qt Studio；旧版 ImGui Studio 仅在
; package.ps1 -WithLegacyStudio 时才存在（本脚本用 Check 自动决定是否创建快捷方式）。

#define MyAppName "Paperclip"
#define MyAppVersion "0.5.0"
#define MyAppPublisher "Paperclip"
#ifndef ReleaseSuffix
  #define ReleaseSuffix ""
#endif
#ifndef DistDir
  #define DistDir AddBackslash(SourcePath) + "..\dist\Paperclip-v" + MyAppVersion + ReleaseSuffix
#endif
#define ReleaseAppId "Paperclip-v" + MyAppVersion + ReleaseSuffix

[Setup]

SetupIconFile=..\assets\branding\logo.ico
AppId={#ReleaseAppId}
UsePreviousAppDir=no
UsePreviousGroup=no
AppName={#MyAppName}
AppVersion={#MyAppVersion}{#ReleaseSuffix}
AppVerName={#MyAppName} {#MyAppVersion}{#ReleaseSuffix}
AppPublisher={#MyAppPublisher}
DefaultDirName={autopf}\Paperclip v{#MyAppVersion}{#ReleaseSuffix}
; Keep the destination-folder page so the user can pick another drive/folder.
DisableDirPage=no
DefaultGroupName=Paperclip v{#MyAppVersion}{#ReleaseSuffix}
DisableProgramGroupPage=yes
OutputDir=..\dist
OutputBaseFilename=Paperclip-v{#MyAppVersion}{#ReleaseSuffix}-Setup
Compression=lzma2/fast
SolidCompression=no
WizardStyle=modern
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=lowest
UninstallDisplayIcon={app}\paperclip.exe
MinVersion=10.0

[Tasks]
Name: "desktopicon"; Description: "创建桌面快捷方式（Studio / CLI）"; GroupDescription: "附加快捷方式:"; Flags: unchecked

[Files]
Source: "{#DistDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\Paperclip Studio（可视化工作台）"; Filename: "{app}\run_studio.bat"; WorkingDir: "{app}"; IconFilename: "{app}\paperclip_qt_studio.exe"
Name: "{group}\Paperclip CLI（命令行）"; Filename: "{app}\run_cli.bat"; WorkingDir: "{app}"; IconFilename: "{app}\paperclip.exe"
Name: "{group}\环境自检 Doctor"; Filename: "{app}\run_doctor.bat"; WorkingDir: "{app}"
Name: "{group}\下载本地模型（可选，download_models.bat）"; Filename: "{app}\download_models.bat"; WorkingDir: "{app}"
Name: "{group}\README-运行说明"; Filename: "{app}\README-运行说明.txt"
Name: "{group}\旧版 Studio（ImGui，可选）"; Filename: "{app}\run_studio_legacy.bat"; WorkingDir: "{app}"; Check: FileExists(ExpandConstant('{app}\run_studio_legacy.bat'))
Name: "{group}\卸载 Paperclip"; Filename: "{uninstallexe}"
Name: "{autodesktop}\Paperclip Studio"; Filename: "{app}\run_studio.bat"; WorkingDir: "{app}"; IconFilename: "{app}\paperclip_qt_studio.exe"; Tasks: desktopicon
Name: "{autodesktop}\Paperclip CLI"; Filename: "{app}\run_cli.bat"; WorkingDir: "{app}"; IconFilename: "{app}\paperclip.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\run_doctor.bat"; Description: "运行环境自检（推荐，离线）"; Flags: postinstall nowait skipifsilent
