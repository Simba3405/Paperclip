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
; Show the MIT licence before installing. Same file the portable folder carries.
LicenseFile=..\LICENSE
; Logo in the wizard: large image on the welcome/finish pages, small one in the
; header. Each directive lists 1.0x/1.5x/2.0x renditions (Inno Setup 6 picks the
; one matching the DPI) so the mark stays crisp on scaled displays.
WizardImageFile=..\assets\branding\wizard-large.png,..\assets\branding\wizard-large@1.5x.png,..\assets\branding\wizard-large@2x.png
WizardSmallImageFile=..\assets\branding\wizard-small.png,..\assets\branding\wizard-small@1.5x.png,..\assets\branding\wizard-small@2x.png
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

[Languages]

; Chinese wizard text so the installer matches the Chinese documentation shipped in
; the package. The .isl is the upstream Inno Setup translation (see its header for
; attribution); English is the built-in Default.isl, used as the fallback.
Name: "chinesesimplified"; MessagesFile: "ChineseSimplified.isl"
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:PcTaskDesktopIcon}"; GroupDescription: "{cm:PcTaskGroup}"; Flags: unchecked

[Files]
Source: "{#DistDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\{cm:PcIconStudio}"; Filename: "{app}\run_studio.bat"; WorkingDir: "{app}"; IconFilename: "{app}\paperclip_qt_studio.exe"
Name: "{group}\{cm:PcIconCli}"; Filename: "{app}\run_cli.bat"; WorkingDir: "{app}"; IconFilename: "{app}\paperclip.exe"
Name: "{group}\{cm:PcIconDoctor}"; Filename: "{app}\run_doctor.bat"; WorkingDir: "{app}"
Name: "{group}\{cm:PcIconModels}"; Filename: "{app}\download_models.bat"; WorkingDir: "{app}"
Name: "{group}\{cm:PcIconRunZh}"; Filename: "{app}\README-运行说明.txt"
Name: "{group}\{cm:PcIconRunEn}"; Filename: "{app}\README-EN.txt"
Name: "{group}\{cm:PcIconReadmeZh}"; Filename: "{app}\README.md"
Name: "{group}\{cm:PcIconReadmeEn}"; Filename: "{app}\README.en.md"
Name: "{group}\{cm:PcIconLicense}"; Filename: "{app}\LICENSE"
Name: "{group}\{cm:PcIconNotices}"; Filename: "{app}\THIRD_PARTY_NOTICES.md"
Name: "{group}\{cm:PcIconDocs}"; Filename: "{app}\docs"
Name: "{group}\{cm:PcIconLegacy}"; Filename: "{app}\run_studio_legacy.bat"; WorkingDir: "{app}"; Check: FileExists(ExpandConstant('{app}\run_studio_legacy.bat'))
Name: "{group}\{cm:UninstallProgram,Paperclip}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\Paperclip Studio"; Filename: "{app}\run_studio.bat"; WorkingDir: "{app}"; IconFilename: "{app}\paperclip_qt_studio.exe"; Tasks: desktopicon
Name: "{autodesktop}\Paperclip CLI"; Filename: "{app}\run_cli.bat"; WorkingDir: "{app}"; IconFilename: "{app}\paperclip.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\run_doctor.bat"; Description: "{cm:PcRunDoctor}"; Flags: postinstall nowait skipifsilent

[CustomMessages]
; English is the unprefixed default; chinesesimplified.<Name> overrides it for the
; Chinese wizard. Both must define every key or the compiler refuses the script.
PcTaskDesktopIcon=Create desktop shortcuts (Studio / CLI)
PcTaskGroup=Additional shortcuts:
chinesesimplified.PcTaskDesktopIcon=创建桌面快捷方式（Studio / CLI）
chinesesimplified.PcTaskGroup=附加快捷方式:

PcIconStudio=Paperclip Studio (visual workbench)
PcIconCli=Paperclip CLI (command line)
PcIconDoctor=Environment self-check (Doctor)
PcIconModels=Download local models (optional)
PcIconRunZh=Runtime notes - Simplified Chinese
PcIconRunEn=Runtime notes - English
PcIconReadmeZh=README - Simplified Chinese (full)
PcIconReadmeEn=README - English (full)
PcIconLicense=LICENSE (MIT)
PcIconNotices=Third-party notices
PcIconDocs=Documentation folder (offline)
PcIconLegacy=Legacy Studio (ImGui, optional)
PcRunDoctor=Check the environment (recommended, offline)
chinesesimplified.PcIconStudio=Paperclip Studio（可视化工作台）
chinesesimplified.PcIconCli=Paperclip CLI（命令行）
chinesesimplified.PcIconDoctor=环境自检 Doctor
chinesesimplified.PcIconModels=下载本地模型（可选，download_models.bat）
chinesesimplified.PcIconRunZh=README-运行说明（简体中文）
chinesesimplified.PcIconRunEn=运行说明（English）
chinesesimplified.PcIconReadmeZh=README（完整说明，简体中文）
chinesesimplified.PcIconReadmeEn=README（English）
chinesesimplified.PcIconLicense=LICENSE（MIT 协议）
chinesesimplified.PcIconNotices=THIRD_PARTY_NOTICES（第三方许可）
chinesesimplified.PcIconDocs=文档目录 docs（离线阅读）
chinesesimplified.PcIconLegacy=旧版 Studio（ImGui，可选）
chinesesimplified.PcRunDoctor=运行环境自检（推荐，离线）
