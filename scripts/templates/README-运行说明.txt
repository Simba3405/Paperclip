Paperclip v0.5.0（Qt 6 可视化工作台 + 云端视觉 API + 插件/MCP）
============================================================

Paperclip 便携版 v2 — 运行说明
================================================

默认使用云端视觉 API（设置 → API 添加 DeepSeek/其它 OpenAI 兼容 key，即可看图/识屏）。
本地视觉模型是可选下载：双击 download_models.bat，或在设置 → 本地模型里下载/切换档位。
v0.5.0 起桌面工作台默认是 Qt 6 版（paperclip_qt_studio.exe）；旧版 ImGui 工作台仅在
使用 -WithLegacyStudio 打包时才附带（run_studio_legacy.bat），普通发布包不含。

  安装包向导可选择简体中文或 English（安装时的语言下拉框），随包文档中英文都有。
【最重要】请把整个文件夹一起拷贝，不要只拷 exe！
  必需内容：paperclip*.exe + Public\config.txt + UserData\ + 其它 DLL/子目录
  （Qt 版界面还需要 Qt6Core/Qt6Gui/Qt6Widgets.dll 和 platforms\qwindows.dll 等，
  都由 windeployqt 打进本包；缺少这些文件界面会打不开）。
  主程序已静态链接 MinGW 运行时（libwinpthread/libstdc++/libgcc 已内置），
  Qt 版界面的 Qt DLL 需要随包附带 libgcc_s_seh-1.dll / libstdc++-6.dll / libwinpthread-1.dll，
  这些也已放在包内，不要单独删掉。
  如果打不开或提示缺 DLL：双击 run_doctor.bat（或命令行运行 paperclip_doctor.exe），
  它会逐项检查依赖并给出修复建议。

许可与文档（本包已全部附带，可离线阅读）
  LICENSE                  MIT 协议全文（Paperclip 以 MIT 开源）
  THIRD_PARTY_NOTICES.md   第三方组件许可：curl / Dear ImGui / nlohmann json / SQLite / stb，
                           以及 Qt 6 的 LGPL-3.0 动态链接说明（Qt DLL 保持可替换）
  CONTRIBUTING.md          参与开发的流程、编译环境与四条合并门槛
  README.md                简体中文完整说明（功能、实测数据、工程结构、工具协议）
  README.en.md             English README（与中文版同内容）
  docs\                    全部技术文档，按主题划分：
    RELEASE_0.5.0.md          本版本的变更与交付物说明
    RELEASE_0.4.8.md 等       历史版本的发布说明（0.2.3 / 0.3.0 / 0.4.0_RC1 / 0.4.3 - 0.4.8）
    LOCAL_MODEL.md            本地模型：档位、镜像、调优、常见错误
    VISION_GUIDE.md           视觉引擎与各层性能
    VISION_ENGINE.md          视觉引擎设计
    LOCAL_VLM_PROMPTS.md      本地 VLM 提示词与调优
    PLUGINS.md                插件与 MCP 接入
    CODING_WORKFLOW.md        编码工作流：权限档、工作区、结构性拒绝
    DESKTOP_OPERATION_SKILL.md  桌面操作 Skill
    ARCHITECTURE.md           架构总览与分层
    BROWSER.md                浏览器自动化
    WORKFLOWS.md              长任务/工作流编排
    HISTORY_RECOVERY.md / HISTORY_SCALE.md   会话历史与规模
    VIRTUAL_DESKTOP.md        虚拟桌面
    IME_TEST.md / WEBUI_TEST.md / PRACTICAL_ACCEPTANCE.md   测试与验收手册
    STATUS.md                 完整的开发状态记录（很长，按日期分节）
  以上文档与仓库 docs\ 目录内容一致，安装包内全部附带，可离线阅读。

0) 开箱即用（Paperclip-v0.5.0-full 内置模型版）
   本包已内置完整本地视觉模型（Qwen2.5-VL-3B + mmproj，约 3.1GB）与 llama.cpp 运行时，
   **不需要下载任何模型/工具，拷贝过去就能用**：
   - 首次运行 run_cli.bat / run_studio.bat 会自动启动本地视觉服务（8081，约 4.6GB 内存，首次加载约 5-10s）；
   - 语言（规划/对话）仍走云 API，只需编辑 Public\config.txt 把 sk-REPLACE_ME 换成自己的 key；
   - 离线也能用：视觉理解走内置 Qwen2.5-VL-3B（<vlm>），高频 UI 定位走本地 CV/OCR（毫秒级）；
   - 多出来的 local_ai\ 目录就是内置模型（local_ai\bin\llama-server.exe 及全部运行 DLL + local_ai\models\Qwen2.5-VL-3B...），
     不要删除；手动控制：scripts\local_model.ps1 -Action start -Mode hybrid / status / stop（PowerShell 运行）。
   - 内置包已把 `option vlm_max_width` 设为 800（CPU 上 <vlm> 一次约 5-7s；1280 会到 ~26s）。
   - 想完全离线（不填云 key）：需要再下载文本小模型，见下面第 7) 节。
   - 视觉档位可按电脑性能切换（默认内置 Qwen2.5-VL-3B）：见第 8) 节。

8) 视觉模型档位（按电脑性能选择；内置包默认 Qwen2.5-VL-3B）
   本包内置的是“我们这一款”推荐档位；用户可换成更省内存或更强的视觉模型：
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action list-models
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action download-models -ModelSet vl7b
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action stop
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action start -Mode hybrid -ModelSet vl7b
   档位（数字为视觉模型部分）：
     tiny      SmolVLM2-500M    约 0.5GB   建议内存 ≥2GB    最快，只适合简单画面
     balanced  SmolVLM2-2.2B    约 1.6GB   建议内存 ≥3GB    轻量省内存
     vl3b      Qwen2.5-VL-3B    约 3.0GB   建议内存 ≥6GB    ★默认（内置）/中文 UI/验证码准
     vl7b      Qwen2.5-VL-7B    约 5.6GB   建议内存 ≥12GB   更强但更慢，建议总内存 ≥16GB
     minicpm   MiniCPM-V 2.6    约 5.3GB   建议内存 ≥10GB   仅标注/离线 OCR（CPU 很慢）
   `-Action download-models` 只下载不启动（ModelScope 国内快源、.part 原子改名、单实例锁）；
   `-Action status`/`list-models` 会显示“内置/已下载/未下载”和建议内存，内存不足时给 WARN。

9) 插件目录（plugins\，可选）
   把 Paperclip 插件（.pcplugin 解压后的目录，或含 pcplugin.json 的目录）放到 plugins\ 下，
   程序启动时会自动扫描加载；包内 plugins\ 初始只有 README.txt 占位，没有插件不影响使用。

1) 第一次使用
   - 编辑 Public\config.txt：把里面的 sk-REPLACE_ME 替换成你自己的 API key。
     （DeepSeek 控制台 https://platform.deepseek.com/ ，或任意 OpenAI 兼容端点）
   - 没有 key 也可以先用 run_cli.bat 做离线自检，本地视觉/Office 工具不需要 key。
   - 不要把 config.txt 发到公开仓库/群里（里面是 key）。

2) 运行
   - run_cli.bat      命令行自检（paperclip.exe --selftest，离线，不联网）
   - run_studio.bat   Qt 6 可视化工作台（默认；画面预览需要显卡支持 D3D11，无独显会回退软件渲染）
   - run_studio_legacy.bat  旧版 ImGui 工作台（仅当包内附带 paperclip_studio.exe 时存在）
   - paperclip.exe --help          查看全部命令行参数
   - paperclip.exe "帮我做的事"    执行真实任务（需要 API key）
   - paperclip_doctor.exe          环境自检（PASS/WARN/FAIL + 修复建议）
   - paperclip_benchmark.exe       端到端验收（会创建自己的目标窗口，不点真实桌面）

3) 常见问题
   - 提示缺少 libcurl-x64.dll：
     拷贝不完整。重新解压整个 zip，确保 libcurl-x64.dll 和 paperclip.exe 在同一目录。
   - 双击 run_studio.bat 提示缺少 Qt6Core.dll / Qt6Gui.dll / Qt6Widgets.dll，
     或报错 “could not find or load the Qt platform plugin windows”：
     Qt 版必须保留 Qt6*.dll 与 platforms\、styles\、imageformats\、tls\ 等子目录，
     请整目录重新解压，不要只拷 exe，也不要把子目录挪走。
   - 提示缺少 libwinpthread-1.dll / libstdc++-6.dll / libgcc_s_*.dll：
     本包 Qt 版界面确实需要这三个运行时 DLL（已随包附带，供 Qt6*.dll 使用）；
     缺了说明只拷了 exe、没拷完整目录。请整目录重新解压，不要只拷 exe。
   - 提示找不到 Public/config.txt 或解析失败：
     确认整个 Public 文件夹在 exe 同级；格式为每行一条 `text <别名> <base_url> <api_key> <model_id>`。
   - UIA 不可用（grounding 变慢/降级）：
     Windows 10/11 自带 UIAutomation；若 doctor 报缺失，请升级系统或修复系统文件。
     引擎会自动降级到 Win32 子窗口 + CV + OCR，仍能正常操作经典应用。
   - OCR 不可用：
     设置 → 时间和语言 → 语言 → 添加语言 → 中文(简体)；安装后重启程序。
   - 放在 Program Files 下无法写 UserData：
     把整个文件夹放到用户可写目录（例如 D:\Paperclip），不要放 Program Files。
   - SmartScreen / 杀毒软件拦截：程序未签名，选择“更多信息 → 仍要运行”，或添加信任。
   - 远程桌面/虚拟机会话里 DXGI 采集不可用：会自动回退 GDI 截图（帧率较低但可用）。

4) 系统要求
   - Windows 10 / 11，64 位（x64）
   - DXGI 桌面复制需要 Win8+（建议 Win10）；OCR 需要 Win10 1809+
   - 显卡支持 D3D11 for Studio；无独显也可用（会回退 WARP/GDI）

5) 目录说明
   Public\config.txt   配置（API key 在这里填）
   UserData\           运行数据：日志、记忆数据库、截图、录制的脚本（可随包迁移）
   libcurl-x64.dll      HTTP 库（命令行程序只依赖这一个第三方 DLL）
   Qt6Core/Gui/Widgets.dll  Qt 6 运行时（Qt 版工作台必需；Qt6Network.dll 供插件使用）
   libgcc_s_seh-1.dll / libstdc++-6.dll / libwinpthread-1.dll  Qt 版所需的 MinGW 运行时
   platforms\           Qt 平台插件（qwindows.dll，Qt 版必需，缺了界面打不开）
   styles\ imageformats\ tls\ generic\ networkinformation\   Qt 插件目录（windeployqt 生成）
   scripts\local_model.ps1  本地模型管理器（启动/停止/状态/基准/切路由）
   docs\LOCAL_MODEL.md      本地模型说明（模型档位/镜像/调优/常见错误）
   local_ai\bin\       内置 llama.cpp 运行时（仅 Paperclip-v0.5.0-full 完整包；llama-server.exe + DLL）
   local_ai\models\    内置视觉模型（仅完整包；Qwen2.5-VL-3B-Instruct-Q4_K_M + mmproj f16，约 3.1GB）

6) 推荐：本地强视觉 + 云端语言（hybrid 混合模式）
   为什么推荐：语言规划/对话用云端大模型（DeepSeek flash/pro）——更强更快；视觉理解用本地强模型
   （Qwen2.5-VL-3B）——省 token、隐私好、离线也能识别画面（中文 OCR/UI/游戏画面）。内存只要约 4GB。

   第一次部署（需要联网下载 llama.cpp 预编译包 + Qwen2.5-VL-3B 模型约 3.1GB；下载默认关闭，
   必须显式加 -Download）：
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action setup -Mode hybrid -Download
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action start -Mode hybrid
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action config -Mode hybrid

   注意：**Paperclip-v0.5.0-full 完整包已内置上述模型与运行时，不需要第 1 步下载**，直接
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action start -Mode hybrid
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action config -Mode hybrid
   （run_cli.bat / run_studio.bat 也会在 8081 未启动时自动帮你 start，无需手动操作）。

   之后正常运行（语言走云，需要 Public\config.txt 里填好 DeepSeek key）：
     paperclip.exe "用命令行列出当前目录里的文件"
     paperclip.exe --profile local "看一下屏幕上是什么"
     scripts\local_model.ps1 -Action status        （端口/模型/RSS/可用内存/配置模式）
     scripts\local_model.ps1 -Action bench -Mode hybrid   （本地视觉 ttft / tok/s 基准）
     scripts\local_model.ps1 -Action stop          （停止本地视觉服务）

   纯云 / 全本地：
     -Action config -Mode cloud       删除本地路由块（纯云 API）
     -Action start -Mode full-local + -Action config -Mode full-local   文本+视觉都本地（约 5.8GB RAM）

7) 全本地模式（无云 API，可选，适合完全离线）
   用 llama.cpp（CPU 推理）+ 小模型替代云 API（文本 Qwen2.5-1.5B + 视觉 SmolVLM2-2.2B，约 5.8GB RAM）：
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action setup -Mode full-local -Download
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action start -Mode full-local
     powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action config -Mode full-local
     paperclip.exe --profile local "用命令行列出当前目录里的文件"

   说明：
   - 内存紧张时只起文本服务（视觉查询自动回退到本地 CV/OCR）：
       powershell -ExecutionPolicy Bypass -File scripts\local_model.ps1 -Action start -Mode full-local -SkipVision
   - -Action config 会先备份 Public\config.txt → config.txt.bak_local，只替换标记块；本地模型用 no-key
     （不需要 API key），云端模型行保留可随时切回。
   - 小模型能力有限：规划更慢、复杂任务需要更多步；中文文字识别请用本地 OCR（很准），
     VLM 更适合回答"画面里是什么"。详见 docs\LOCAL_MODEL.md。

本地视觉模型下载入口
--------------------
- 内置版（Paperclip-v0.5.0-full）已带 Qwen2.5-VL-3B，开箱即用。
- 标准版/想换更强档位：双击 download_models.bat 查看档位并下载（tiny/balanced/vl3b/vl7b/minicpm）。
- 或在 Studio「设置 → 视觉模型（本地）」里选档位、点下载/启动；顶栏也有「视觉模型」「视觉 API」入口。
