// paperclip/apps/paperclip_doctor.cpp
// Portable environment doctor: run this on a new machine when Paperclip does not
// start or a feature misbehaves. It checks OS/arch, every runtime DLL, vision
// (DXGI/GDI/UIA/OCR), audio (loopback + recognizer), config (placeholder keys,
// model URLs), write access and local models (recommended hybrid: local strong
// vision + cloud LLM; also supports full-local): llama-server.exe, vision model
// pairs, 8080/8081 health and the configured routing mode.
// Output: PASS / WARN / FAIL with fix hints.
//
// Exit code: 0 = no FAIL (WARNs are allowed), 1 = at least one FAIL.
//
// Usage:
//   paperclip_doctor.exe            full check
//   paperclip_doctor.exe --quick    skip the slow UIA/OCR/audio probes

#include <windows.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "json.hpp"
#include "paperclip/audio/listen.h"
#include "paperclip/core/config.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/net/http.h"
#include "paperclip/platform/process.h"
#include "paperclip/platform/screen.h"
#include "paperclip/vision/capture.h"
#include "paperclip/vision/image.h"
#include "paperclip/vision/ocr.h"
#include "paperclip/vision/uia.h"

using namespace pc;

namespace {

int g_pass = 0;
int g_warn = 0;
int g_fail = 0;
bool g_quick = false;

void section(const char* title) { printf("\n-- %s --\n", title); }

// printf-style string helper (keeps every formatted message readable).
std::string fstr(const char* fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
std::string fstr(const char* fmt, ...) {
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    return std::string(buf);
}

// status: "PASS" / "WARN" / "FAIL"; hint is printed as a fix suggestion line.
void report(const char* status, const std::string& message, const std::string& hint = "") {
    if (status[0] == 'P') {
        g_pass++;
    } else if (status[0] == 'W') {
        g_warn++;
    } else {
        g_fail++;
    }
    printf("  [%s] %s\n", status, message.c_str());
    if (!hint.empty()) printf("         -> %s\n", hint.c_str());
}

std::string currentDir() {
    wchar_t buf[MAX_PATH * 2] = {0};
    DWORD n = GetCurrentDirectoryW((DWORD)(sizeof(buf) / sizeof(wchar_t)), buf);
    if (n == 0) return std::string();
    return wideToUtf8(std::wstring(buf, (size_t)n));
}

// ---------------------------------------------------------------- system info
struct OsInfo {
    DWORD major = 0;
    DWORD minor = 0;
    DWORD build = 0;
    std::string product;
    bool win10 = false;
    bool x64 = false;
};

using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOEXW*);

OsInfo probeOs() {
    OsInfo info;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto rtlGetVersion =
        ntdll ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    OSVERSIONINFOEXW osv{};
    osv.dwOSVersionInfoSize = sizeof(osv);
    if (rtlGetVersion && rtlGetVersion(&osv) == 0) {
        info.major = osv.dwMajorVersion;
        info.minor = osv.dwMinorVersion;
        info.build = osv.dwBuildNumber;
        info.win10 = (info.major >= 10);
        info.product = fstr("Windows %lu.%lu build %lu", (unsigned long)info.major,
                            (unsigned long)info.minor, (unsigned long)info.build);
    }
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    info.x64 = (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64);
    return info;
}

// ------------------------------------------------------------------ DLL check
struct DllProbe {
    const wchar_t* name;
    bool required;
    const char* purpose;
};

HMODULE loadSystemDll(const wchar_t* name) {
    HMODULE mod = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) mod = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    return mod;
}

std::string modulePathOf(HMODULE mod) {
    wchar_t buf[MAX_PATH * 2] = {0};
    DWORD n = GetModuleFileNameW(mod, buf, (DWORD)(sizeof(buf) / sizeof(wchar_t)));
    if (n == 0) return std::string();
    return wideToUtf8(std::wstring(buf, (size_t)n));
}

void checkDlls() {
    section("2. 运行时依赖 DLL");
    const std::string exeDir = moduleDir();
    printf("  exe 目录: %s\n", exeDir.c_str());

    // App-local DLLs that MUST be shipped next to the exe.
    struct LocalDll {
        const char* file;
        const char* purpose;
    } localDlls[] = {
        {"libcurl-x64.dll", "HTTP / 模型 API 调用（唯一需要随包的非系统 DLL）"},
    };
    for (const auto& d : localDlls) {
        const std::string path = exeDir + d.file;
        if (!fileExists(path)) {
            report("FAIL", fstr("缺少 %s（%s）", d.file, d.purpose),
                   "便携包不完整：必须把整个文件夹一起拷贝/重新解压（不要只拷 exe）");
            continue;
        }
        HMODULE mod =
            LoadLibraryExW(utf8ToWide(path).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!mod) {
            report("FAIL", fstr("%s 无法加载（文件损坏/架构不符/缺少依赖）", d.file),
                   "重新解压完整便携包；仍失败请把本行输出发给开发者");
            continue;
        }
        report("PASS", fstr("%s 可加载: %s", d.file, modulePathOf(mod).c_str()));
        FreeLibrary(mod);
    }

    // Windows system DLLs (System32 only; deliberately not searched in the app dir).
    static const DllProbe kSystemDlls[] = {
        {L"d3d11.dll", true, "Direct3D 11（DXGI 桌面复制采集）"},
        {L"dxgi.dll", true, "DXGI 桌面复制"},
        {L"d3dcompiler_47.dll", true, "D3D 着色器编译（Studio / 图像管线）"},
        {L"uiautomationcore.dll", true, "UIAutomation 元素树（grounding 权威元素源）"},
        {L"ksuser.dll", true, "WASAPI 音频采集（听力）"},
        {L"winmm.dll", true, "多媒体计时/音频"},
        {L"bcrypt.dll", true, "libcurl TLS/加密"},
        {L"crypt32.dll", true, "libcurl 根证书"},
        {L"runtimeobject.dll", false, "WinRT 运行时（可选；OCR/音频可选路径）"},
        {L"windowsapp.dll", false, "WinRT API 转发（可选；MinGW 已转 api-ms-win-*）"},
    };
    for (const auto& d : kSystemDlls) {
        HMODULE mod = loadSystemDll(d.name);
        const std::string name = wideToUtf8(d.name);
        if (mod) {
            report("PASS", fstr("%s -> %s", name.c_str(), modulePathOf(mod).c_str()));
            FreeLibrary(mod);
        } else if (d.required) {
            report("FAIL", fstr("缺少系统 DLL: %s（%s）", name.c_str(), d.purpose),
                   "需要 Windows 10/11 x64（这些 DLL 在 System32）；系统过旧请升级，"
                   "或确认不是被杀软隔离了系统文件");
        } else {
            report("WARN", fstr("系统未提供 %s（可选：不影响启动）", name.c_str()),
                   fstr("%s；只有使用 Windows Runtime 的 OCR/音频路径时才需要", d.purpose));
        }
    }
}

// ------------------------------------------------------------------- vision
void checkVision() {
    section("3. 视觉（采集 / UIA / OCR）");
    platform::enableDpiAwareness();

    // --- DXGI desktop duplication (primary backend) ---
    {
        ScreenCapture capture;
        CaptureConfig cfg;
        cfg.backend = CaptureBackend::Dxgi;
        cfg.includeCursor = false;
        const double t0 = nowMs();
        const bool ok = capture.initialize(cfg);
        const double ms = nowMs() - t0;
        if (ok) {
            Frame frame;
            const bool grabbed = capture.grab(frame, 800);
            const RectI bounds = capture.desktopBounds();
            report("PASS", fstr("DXGI 桌面复制初始化 %.0f ms，输出 %d 个，桌面 %s，首帧 %s", ms,
                                capture.outputCount(), bounds.toString().c_str(),
                                grabbed && frame.valid() ? "OK" : "超时/复用兜底帧"));
        } else {
            report("WARN", "DXGI 桌面复制不可用（将自动回退 GDI）: " + capture.lastError(),
                   "常见原因：远程桌面/虚拟机会话、显卡驱动不完整、或已有 4 个以上采集程序占用。"
                   "GDI 兜底仍可截图，只是帧率较低");
        }
    }

    // --- GDI screenshot fallback ---
    {
        const RectI screen = platform::primaryMonitorBounds();
        const double t0 = nowMs();
        Image shot = platform::captureGdi(screen);
        const double ms = nowMs() - t0;
        if (!shot.empty()) {
            report("PASS", fstr("GDI 截图 %dx%d 用时 %.0f ms", shot.width(), shot.height(), ms));
        } else {
            report("FAIL", "GDI 截图失败（屏幕无法读取）",
                   "检查是否处于 UAC 安全桌面/锁屏；远程桌面会话可能限制截图");
        }
    }

    if (g_quick) {
        report("WARN", "已跳过 UIA / OCR 探测（--quick）");
        return;
    }

    // --- UIA ---
    {
        if (!UiaModel::available()) {
            report("WARN", "UIAutomation 运行时不可用（将只用 Win32 子窗口 + CV + OCR）",
                   "UIAutomationCore.dll 是 Windows 10 自带的；若缺失请升级/修复系统");
        } else {
            UiaModel uia;
            const double t0 = nowMs();
            const bool ok = uia.initialize();
            const double initMs = nowMs() - t0;
            if (!ok) {
                report("WARN", "UIA 初始化失败（将降级到其他元素源）", "系统更新后重试");
            } else {
                UiaOptions opt;
                opt.fullDesktop = false;
                opt.foregroundOnly = true;
                opt.maxElements = 120;
                const double t1 = nowMs();
                const int n = uia.refresh(opt);
                const double refreshMs = nowMs() - t1;
                if (n > 0) {
                    report("PASS", fstr("UIA 刷新 %d 个元素（初始化 %.0f ms / 刷新 %.0f ms）", n,
                                        initMs, refreshMs));
                } else if (refreshMs > 1500.0) {
                    report("WARN", fstr("UIA 元素树为空且刷新很慢（%.0f ms）", refreshMs),
                           "前台窗口可能没有 UIA 提供程序；引擎会自动降级到 Win32/CV/OCR");
                } else {
                    report("WARN", fstr("UIA 元素树为空（%.0f ms）", refreshMs),
                           "当前前台窗口可能无可访问元素（游戏/canvas 属正常）；"
                           "若所有窗口都为空请升级系统");
                }
                uia.shutdown();
            }
        }
    }

    // --- OCR ---
    {
        if (!OcrEngine::available()) {
            report("WARN", "系统无 Windows.Media.Ocr（需要 Win10 1809+；OCR 功能不可用）",
                   "升级 Windows 10/11；OCR 不可用时 UIA/CV 仍可工作");
        } else {
            OcrEngine ocr;
            const double t0 = nowMs();
            const bool ok = ocr.initialize("zh-Hans-CN");
            const double ms = nowMs() - t0;
            if (ok) {
                report("PASS", fstr("OCR 初始化 %.0f ms（语言=%s 后端=%s）", ms,
                                    ocr.language().c_str(), ocr.backendName().c_str()));
            } else {
                report("WARN",
                       "OCR 初始化失败: " +
                           (ocr.lastError().empty() ? std::string("未知错误") : ocr.lastError()),
                       "安装中文语言包：设置 → 时间和语言 → 语言 → 添加语言 → 中文(简体)；"
                       "OCR 不可用时 UIA/CV 仍可工作");
            }
            ocr.shutdown();
        }
    }
}

// -------------------------------------------------------------------- audio
void checkAudio() {
    section("4. 听力（WASAPI 环回 / 语音识别）");
    if (g_quick) {
        report("WARN", "已跳过音频探测（--quick）");
        return;
    }
    AudioEngine audio;
    ListenConfig cfg;
    cfg.source = AudioSource::Loopback;
    cfg.language = "zh-CN";
    const double t0 = nowMs();
    const bool ok = audio.initialize(cfg);
    const double ms = nowMs() - t0;
    if (!ok) {
        report("WARN",
               "音频采集初始化失败: " +
                   (audio.lastError().empty() ? std::string("未知错误") : audio.lastError()),
               "检查默认播放设备（扬声器/耳机）与 Windows 音频服务(Audiosrv)；"
               "听力是可选能力，不影响视觉操作");
    } else {
        AudioLevel level = audio.probeLevel(120);
        report("PASS", fstr("音频环回初始化 %.0f ms，电平 rms=%.3f peak=%.3f", ms, level.rms,
                            level.peak));
        const SpeechRecognizer& rec = audio.recognizer();
        if (rec.ready()) {
            report("PASS", fstr("语音识别后端=%s 语言=%s", rec.backendName().c_str(),
                                rec.language().c_str()));
        } else {
            report("WARN",
                   "语音识别不可用: " +
                       (rec.lastError().empty() ? std::string("未知错误") : rec.lastError()),
                   "需要 Windows 中文语音识别组件（设置 → 时间和语言 → 语音）；听写是可选能力");
        }
        audio.shutdown();
    }
}

// ------------------------------------------------------------------- config
bool looksLikePlaceholderKey(const std::string& key) {
    if (key.empty()) return true;
    if (containsIgnoreCase(key, "REPLACE_ME")) return true;
    if (key.find("***") != std::string::npos) return true;
    return false;
}

// Local llama.cpp servers ignore Authorization; `no-key` is the documented
// placeholder in config.txt for fully-offline models (not a missing cloud key).
bool looksLikeLocalKey(const std::string& key) {
    const std::string lower = toLower(trim(key));
    return lower == "no-key" || lower == "nokey" || lower == "none" || lower == "local";
}

bool looksLikeUrl(const std::string& url) {
    const std::string lower = toLower(url);
    return startsWith(lower, "http://") || startsWith(lower, "https://");
}

void checkConfig() {
    section("5. 配置（Public/config.txt）");
    const std::string path = moduleDir() + "Public/config.txt";
    printf("  配置路径: %s\n", path.c_str());
    if (!fileExists(path)) {
        report("WARN", "未找到 Public/config.txt（真实任务需要 API key；--selftest/doctor 不需要）",
               "把 Public/config.txt 模板里的 sk-REPLACE_ME 换成你的 key（任意 OpenAI 兼容端点）");
        return;
    }
    Config config;
    if (!config.loadText(path)) {
        report("FAIL", "配置存在但无法解析",
               "每行一条：`text <name> <base_url> <api_key> <model_id>` / "
               "`route <task> <name>` / `option <key> <value>`；注释以 # 开头");
        return;
    }
    const auto& models = config.models();
    report("PASS", fstr("配置可解析: %d 个模型", (int)models.size()));

    int placeholders = 0;
    int localKeys = 0;
    int invalidUrls = 0;
    std::string firstInvalid;
    for (const auto& kv : models) {
        const ModelConfig& m = kv.second;
        if (looksLikeLocalKey(m.apiKey)) {
            localKeys++;
        } else if (looksLikePlaceholderKey(m.apiKey)) {
            placeholders++;
        }
        if (!looksLikeUrl(m.baseUrl)) {
            invalidUrls++;
            if (firstInvalid.empty()) firstInvalid = m.name + " -> " + m.baseUrl;
        }
    }
    if (placeholders > 0) {
        report("WARN", fstr("有 %d 个模型仍是模板 key（sk-REPLACE_ME）", placeholders),
               "编辑 Public/config.txt 填入真实 key；不填也能跑 --selftest 和本地视觉/Office 工具，"
               "但联网任务会失败");
    } else if (!models.empty() && localKeys == (int)models.size()) {
        report("PASS", fstr("全部为本地模型（no-key，无需云 API key；可离线运行，%d 个）",
                            (int)models.size()));
    } else if (localKeys > 0) {
        report("PASS", fstr("云 API key 已配置（%d 个模型）+ %d 个本地 no-key 模型",
                            (int)models.size() - localKeys, localKeys));
    } else {
        report("PASS", fstr("已配置真实 API key（%d 个模型，key 不回显）", (int)models.size()));
    }
    if (invalidUrls > 0) {
        report("FAIL", "base_url 非法（需要完整 http(s):// 地址）: " + firstInvalid,
               "示例: https://api.deepseek.com/v1 ；不要带引号/空格");
    } else {
        report("PASS", "模型 base_url 格式合法（未联网验证可达性）");
    }

    const ModelConfig* textModel = config.route("planner");
    if (!textModel) textModel = config.route("chat");
    if (!textModel) textModel = config.anyText();
    if (textModel) {
        report("PASS", fstr("文本模型路由: %s（model=%s）", textModel->name.c_str(),
                            textModel->model.c_str()));
    } else {
        report("WARN", "没有可用的文本模型（没有 text 模型或 route 未配置）",
               "至少配置一个 text 模型并让 route planner/chat 指向它");
    }
    printf("  配置摘要: %s\n", config.describe().c_str());
}

// ------------------------------------------------------------- write access
void checkWrites() {
    section("6. 写权限");
    const std::string exeDir = moduleDir();
    const std::string exeProbe = exeDir + ".pc_doctor_write_test";
    if (writeTextFile(exeProbe, "ok")) {
        deleteIfExists(exeProbe);
        report("PASS", "exe 目录可写");
    } else {
        report("WARN", "exe 目录不可写（便携版建议放在可写目录，如 D:\\Paperclip）",
               "Program Files 下需要管理员权限；配置/日志会受影响，建议把整个文件夹移到 D 盘");
    }

    const std::string dataDir = exeDir + "UserData\\";
    const bool dirOk = ensureDir(dataDir);
    const std::string dataProbe = dataDir + ".pc_doctor_write_test";
    if (dirOk && writeTextFile(dataProbe, "ok")) {
        deleteIfExists(dataProbe);
        report("PASS", "UserData 可写: " + dataDir);
    } else {
        report("FAIL", "UserData 不可写: " + dataDir,
               "agent 的记忆/日志/截图需要该目录；把整个文件夹放到用户可写位置"
               "（不要放 Program Files）");
    }

    const std::string lower = toLower(exeDir);
    if (lower.find("\\program files") != std::string::npos) {
        report("WARN", "程序位于 Program Files（可能需要管理员权限）",
               "建议放到 D:\\Paperclip 等用户可写目录");
    } else {
        report("PASS", "程序不在 Program Files 下");
    }
}

// ------------------------------------------------------------- local models
// Full-offline mode (llama.cpp CPU): optional, so most problems here are WARNs.
// A local route in config.txt pointing at a dead local server IS a FAIL: every
// model call would fail (planner/vision unusable).
std::string findLocalAiDir() {
    std::vector<std::string> candidates;
    const char* env = getenv("PAPERCLIP_LOCAL_AI_DIR");
    if (env && *env) candidates.push_back(std::string(env) + "\\");
    const std::string exeDir = moduleDir();
    candidates.push_back(exeDir + "local_ai\\");             // bundled portable: <dist>\local_ai next to exe
    candidates.push_back(exeDir + "..\\..\\..\\local_ai\\");  // build\bin -> repo\..\local_ai
    candidates.push_back(exeDir + "..\\..\\local_ai\\");
    const char* home = getenv("USERPROFILE");
    if (home && *home) candidates.push_back(std::string(home) + "\\Paperclip\\local_ai\\");
    for (const auto& c : candidates) {
        if (dirExists(c)) return c;
    }
    return std::string();
}

bool isLocalUrl(const std::string& url) {
    const std::string lower = toLower(url);
    return lower.find("127.0.0.1") != std::string::npos ||
           lower.find("localhost") != std::string::npos;
}

uint64_t fileSizeOf(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(utf8ToWide(path).c_str(), GetFileExInfoStandard, &fad)) return 0;
    return ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
}

// 物理内存（GB），用于"当前视觉档位建议内存"检查。
bool getMemoryGB(double& totalGB, double& freeGB) {
    MEMORYSTATUSEX st{};
    st.dwLength = sizeof(MEMORYSTATUSEX);
    if (!GlobalMemoryStatusEx(&st)) return false;
    totalGB = (double)st.ullTotalPhys / (1024.0 * 1024.0 * 1024.0);
    freeGB = (double)st.ullAvailPhys / (1024.0 * 1024.0 * 1024.0);
    return true;
}

// Returns true when /v1/models answers; fills modelId with the first model id.
bool probeLocalServer(int port, std::string& modelId) {
    Http::globalInit();
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/v1/models";
    HttpResponse resp = Http::get(url, {}, 3);
    if (!resp.ok()) return false;
    nlohmann::json j = nlohmann::json::parse(resp.body);
    if (j.is_discarded() || !j.is_object()) return false;
    if (j.contains("data") && j["data"].is_array() && !j["data"].empty()) {
        const nlohmann::json& first = j["data"][0];
        if (first.contains("id") && first["id"].is_string()) {
            modelId = first["id"].get<std::string>();
        }
    }
    return true;
}

std::string llamaServerVersion(const std::string& exePath) {
    platform::ProcessResult r = platform::runCommand("\"" + exePath + "\" --version", 20000);
    std::string text = r.stdoutText + "\n" + r.stderrText;
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        const std::string line =
            trim(text.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (!line.empty()) return line;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return std::string();
}

void checkLocalModels() {
    section("7. 本地模型（推荐 hybrid：本地强视觉 + 云端语言）");
    const std::string localAi = findLocalAiDir();
    if (localAi.empty()) {
        report("WARN", "未找到 local_ai 目录（本地模型未安装，仍可用云 API）",
               "推荐 hybrid（本地强视觉+云语言）: .\\scripts\\local_model.ps1 -Action setup -Mode hybrid -Download "
               "→ start -Mode hybrid → config -Mode hybrid；自定义路径可设环境变量 PAPERCLIP_LOCAL_AI_DIR");
        return;
    }
    printf("  local_ai 目录: %s\n", localAi.c_str());
    // 内置包 = <exeDir>\local_ai 恰好就是找到的目录；dev build\bin 下的 ..\..\..\local_ai 不算。
    const std::string exeModuleDir = moduleDir();
    const bool bundledLocalAi = (!exeModuleDir.empty() && (localAi == (exeModuleDir + "local_ai\\")));
    if (bundledLocalAi) {
        report("PASS", "检测到内置本地视觉模型（便携包自带 local_ai\\models，无需下载）");
    }

    const std::string exePath = localAi + "bin\\llama-server.exe";
    if (!fileExists(exePath)) {
        report("WARN", "llama-server 未安装: " + exePath,
               "运行 .\\scripts\\local_model.ps1 -Action setup -Mode hybrid -Download");
    } else {
        const std::string ver = llamaServerVersion(exePath);
        if (!ver.empty()) {
            report("PASS", "llama-server 可运行: " + ver);
        } else {
            report("WARN", "llama-server 存在但 --version 运行失败: " + exePath,
                   "重新运行 .\\scripts\\local_model.ps1 -Action setup");
        }
    }

    // 视觉模型对（模型 + mmproj），强模型优先识别；hybrid 只需要视觉。
    const std::string modelsDir = localAi + "models\\";
    struct VisionPair {
        const char* label;
        const char* model;
        int modelMinMB;
        const char* mmproj;
        int mmprojMinMB;
    } pairs[] = {
        {"Qwen2.5-VL-3B（推荐，hybrid）", "Qwen2.5-VL-3B-Instruct-Q4_K_M.gguf", 1600,
         "mmproj-Qwen2.5-VL-3B-Instruct-f16.gguf", 1100},
        {"Qwen2.5-VL-3B（小写命名）", "qwen2.5-vl-3b-instruct-q4_k_m.gguf", 1600,
         "mmproj-qwen2.5-vl-3b-f16.gguf", 1100},
        {"Qwen2.5-VL-7B（可选，RAM 大）", "Qwen2.5-VL-7B-Instruct-Q4_K_M.gguf", 4000,
         "mmproj-Qwen2.5-VL-7B-Instruct-f16.gguf", 1150},
        {"MiniCPM-V 2.6（OCR 强，8B 慢）", "minicpm-v-2_6-q4_k_m.gguf", 4000,
         "mmproj-minicpm-v-2_6-f16.gguf", 900},
        {"SmolVLM2-2.2B（轻量）", "smolvlm2-2.2b-instruct-q4_k_m.gguf", 950,
         "mmproj-smolvlm2-2.2b-q8_0.gguf", 500},
        {"SmolVLM2-500M（tiny）", "smolvlm2-500m-video-instruct-q8_0.gguf", 370,
         "mmproj-smolvlm2-500m-video-instruct-q8_0.gguf", 90},
    };
    std::string foundVision;
    for (const auto& p : pairs) {
        const uint64_t mSize = fileSizeOf(modelsDir + p.model);
        const uint64_t pSize = fileSizeOf(modelsDir + p.mmproj);
        if (mSize >= (uint64_t)p.modelMinMB * 1024 * 1024 &&
            pSize >= (uint64_t)p.mmprojMinMB * 1024 * 1024) {
            foundVision = p.label;
            printf("  视觉模型: %s  %.0f MB + mmproj %.0f MB\n", p.label,
                   (double)mSize / (1024.0 * 1024.0), (double)pSize / (1024.0 * 1024.0));
            break;
        }
    }
    // 档位 → 建议可用内存（与 scripts\local_model.ps1 的 TierInfo 对应）
    std::string visionTier;
    int recFreeGB = 0;
    if (!foundVision.empty()) {
        if (foundVision.find("Qwen2.5-VL-7B") != std::string::npos) {
            visionTier = "vl7b";
            recFreeGB = 12;
        } else if (foundVision.find("Qwen2.5-VL-3B") != std::string::npos) {
            visionTier = "vl3b";
            recFreeGB = 6;
        } else if (foundVision.find("MiniCPM") != std::string::npos) {
            visionTier = "minicpm";
            recFreeGB = 10;
        } else if (foundVision.find("SmolVLM2-2.2B") != std::string::npos) {
            visionTier = "balanced";
            recFreeGB = 3;
        } else {
            visionTier = "tiny";
            recFreeGB = 2;
        }
        printf("  视觉档位: %s（建议可用内存 >= %d GB；换档位: .\\scripts\\local_model.ps1 -Action list-models）\n",
               visionTier.c_str(), recFreeGB);
    }
    if (foundVision.empty()) {
        bool anyPart = false;
        for (const auto& p : pairs) {
            if (fileSizeOf(modelsDir + p.model) > 0 || fileSizeOf(modelsDir + p.mmproj) > 0) {
                anyPart = true;
                break;
            }
        }
        if (anyPart) {
            report("WARN", "视觉模型文件存在但不完整（模型/mmproj 缺失或大小不足）",
                   bundledLocalAi ? std::string("内置包模型不完整，重新拷贝完整包（或 -Action setup -Mode hybrid -Download）")
                                  : std::string("重新运行 .\\scripts\\local_model.ps1 -Action setup -Mode hybrid -Download（断点续传）"));
        } else {
            report("WARN", "local_ai\\models 里没有视觉模型",
                   "推荐: .\\scripts\\local_model.ps1 -Action setup -Mode hybrid -Download（Qwen2.5-VL-3B 约 3.1GB）");
        }
    } else if (bundledLocalAi) {
        report("PASS", "已内置本地视觉模型: " + foundVision + "（便携包自带，无需下载）");
    } else {
        report("PASS", "本地强视觉模型就绪: " + foundVision);
    }
    // 内存建议：档位需要多少可用内存（7B 还建议总内存 >=16GB）
    if (!visionTier.empty()) {
        double memTotalGB = 0.0;
        double memFreeGB = 0.0;
        if (getMemoryGB(memTotalGB, memFreeGB)) {
            const bool bigTierNeedsTotal = (visionTier == "vl7b") && (memTotalGB < 16.0);
            const bool freeTooLow = (memFreeGB < (double)recFreeGB);
            if (!freeTooLow && !bigTierNeedsTotal) {
                report("PASS", fstr("内存充足（总 %.1f GB / 可用 %.1f GB，%s 档位建议 >= %d GB 可用）",
                                    memTotalGB, memFreeGB, visionTier.c_str(), recFreeGB));
            } else {
                report("WARN",
                       fstr("内存可能不足（总 %.1f GB / 可用 %.1f GB；%s 档位建议 >= %d GB 可用%s）",
                            memTotalGB, memFreeGB, visionTier.c_str(), recFreeGB,
                            bigTierNeedsTotal ? "，且 7B 建议总内存 >=16GB" : ""),
                       "换更小档位（.\\scripts\\local_model.ps1 -Action list-models 有档位表）或加内存；"
                       "也可 -Action start -SkipVision 先不用本地视觉");
            }
        }
    }
    // 文本模型只在 full-local 模式需要；有就报一下（hybrid 不需要）。
    const char* textModels[] = {"qwen2.5-1.5b-instruct-q4_k_m.gguf",
                                "qwen2.5-3b-instruct-q4_k_m.gguf",
                                "qwen2.5-0.5b-instruct-q4_k_m.gguf"};
    for (const char* t : textModels) {
        if (fileSizeOf(modelsDir + t) > 0) {
            printf("  文本模型: %s（full-local 模式用；hybrid 不需要）\n", t);
            break;
        }
    }

    // Running servers.
    std::string textModel;
    std::string visionModel;
    const bool textOk = probeLocalServer(8080, textModel);
    const bool visionOk = probeLocalServer(8081, visionModel);

    // Config routing.
    Config cfg;
    const std::string cfgPath = moduleDir() + "Public/config.txt";
    bool cfgLoaded = fileExists(cfgPath) && cfg.loadText(cfgPath);
    if (!cfgLoaded) cfgLoaded = cfg.loadText("Public/config.txt");
    const ModelConfig* chat = cfg.route("chat");
    const ModelConfig* planner = cfg.route("planner");
    const ModelConfig* vision = cfg.route("vision");
    const ModelConfig* recon = cfg.route("recon");
    const bool localChat = (chat && isLocalUrl(chat->baseUrl)) ||
                           (planner && isLocalUrl(planner->baseUrl));
    const bool localVision = (vision && isLocalUrl(vision->baseUrl)) ||
                             (recon && isLocalUrl(recon->baseUrl));
    const bool hasCloudChat = (chat && !isLocalUrl(chat->baseUrl)) ||
                              (planner && !isLocalUrl(planner->baseUrl));

    if (localVision) {
        if (visionOk) {
            report("PASS", "配置 vision/recon -> 本地；视觉服务就绪 127.0.0.1:8081（模型=" +
                               (visionModel.empty() ? std::string("unknown") : visionModel) + "）");
        } else {
            report("FAIL", "配置 vision/recon 指向本地，但 127.0.0.1:8081 没有服务（<vlm>/recon 会全部回退）",
                   "启动: .\\scripts\\local_model.ps1 -Action start -Mode hybrid");
        }
    } else if (visionOk) {
        report("WARN", "本地视觉服务在 8081 运行，但配置没有把 vision/recon 指向本地（白占内存）",
               "切换: .\\scripts\\local_model.ps1 -Action config -Mode hybrid（先备份 config.txt）");
    } else {
        report("WARN", "本地视觉服务未启动（可选；未启用时 <vlm> 用本地 CV/OCR 回退）",
               "推荐 hybrid: .\\scripts\\local_model.ps1 -Action start -Mode hybrid，然后 -Action config -Mode hybrid");
    }
    if (localChat) {
        if (textOk) {
            report("PASS", "配置语言 -> 本地；文本服务就绪 127.0.0.1:8080（模型=" +
                               (textModel.empty() ? std::string("unknown") : textModel) + "）");
        } else {
            report("FAIL", "配置把 chat/planner 指向本地，但 127.0.0.1:8080 没有服务（规划/对话会全部失败）",
                   "启动: .\\scripts\\local_model.ps1 -Action start -Mode full-local；"
                   "或 -Action config -Mode hybrid 改回云语言");
        }
    }

    if (cfgLoaded) {
        bool placeholderKey = true;
        for (const auto& kv : cfg.models()) {
            if (!kv.second.apiKey.empty() &&
                kv.second.apiKey.find("REPLACE_ME") == std::string::npos) {
                placeholderKey = false;
            }
        }
        if (localVision && localChat) {
            report("PASS", "当前配置：全本地模式（full-local：视觉+语言都在本地）");
        } else if (localVision && hasCloudChat) {
            report("PASS", "当前配置：混合模式（hybrid：本地强视觉 + 云端语言）——推荐");
        } else if (localVision && !hasCloudChat) {
            report("WARN", "视觉走本地，但没有可用的云语言模型（chat/planner 缺失或仍是模板 key）",
                   "hybrid 需要云语言模型：在 Public\\config.txt 填 API key 并保留 route chat/planner；"
                   "或 .\\scripts\\local_model.ps1 -Action config -Mode full-local");
        } else {
            report("WARN", "当前是纯云模式（视觉/语言都走云 API）",
                   "推荐启用本地强视觉: .\\scripts\\local_model.ps1 -Action start -Mode hybrid，"
                   "然后 -Action config -Mode hybrid");
        }
        if (!localChat && !localVision && placeholderKey && foundVision.empty()) {
            report("WARN", "既没有本地模型也没有云 API key（规划/视觉都不可用）",
                   "二选一: .\\scripts\\local_model.ps1 -Action setup -Mode hybrid -Download / start / config，"
                   "或在 Public\\config.txt 填真实 API key");
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
    // Keep the doctor's own PASS/WARN/FAIL report readable: engine components log
    // to console by default (debug level), which would interleave with it.
    Logger::instance().setConsoleEnabled(false);
    HANDLE stdoutHandle = GetStdHandle(STD_OUTPUT_HANDLE);
    if (stdoutHandle && stdoutHandle != INVALID_HANDLE_VALUE) {
        DWORD mode = 0;
        if (GetConsoleMode(stdoutHandle, &mode)) {
            SetConsoleMode(stdoutHandle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
    }

    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h" || arg == "/?") {
            printf("Paperclip 医生 v%s\n", PC_VERSION);
            printf("用法: paperclip_doctor.exe [--quick] [--help]\n");
            printf("  --quick   跳过较慢的 UIA/OCR/音频探测（只查系统/DLL/采集/配置/权限）\n");
            printf("退出码: 0=没有 FAIL（WARN 允许）, 1=存在 FAIL\n");
            return 0;
        }
        if (arg == "--quick" || arg == "-q") g_quick = true;
    }

    printf("=== Paperclip 便携环境自检（doctor v%s）===\n", PC_VERSION);
    printf("PASS=通过   WARN=可用但降级/需注意   FAIL=会导致功能不可用\n");
    const std::string exeDir = moduleDir();
    printf("程序目录: %s\n", exeDir.c_str());
    const OsInfo os = probeOs();
    printf("系统: %s  x64=%d\n", os.product.empty() ? "unknown" : os.product.c_str(), (int)os.x64);
    printf("工作目录: %s\n", currentDir().c_str());

    section("1. 系统环境");
    if (os.major == 0) {
        report("WARN", "无法读取 Windows 版本号（RtlGetVersion 不可用）", "通常不影响使用");
    } else if (os.win10) {
        report("PASS", "Windows 10/11 版本满足要求（" + os.product + "）");
    } else {
        report("FAIL", "系统过旧（" + os.product + "）", "需要 Windows 10 及以上（DXGI/WinRT OCR）");
    }
    if (os.x64) {
        report("PASS", "64 位系统（x64）");
    } else {
        report("FAIL", "当前不是 x64 系统", "本程序为 x64 构建，需要 64 位 Windows 10/11");
    }

    checkDlls();
    checkVision();
    checkAudio();
    checkConfig();
    checkWrites();
    checkLocalModels();

    printf("\n=== 自检结果: PASS=%d  WARN=%d  FAIL=%d ===\n", g_pass, g_warn, g_fail);
    if (g_fail == 0) {
        printf("DOCTOR OK：这台机器可以运行 Paperclip（WARN 项按提示处理即可）。\n");
        return 0;
    }
    printf("DOCTOR FAILED：请按上面 FAIL 行的 -> 建议修复后重跑。\n");
    return 1;
}
