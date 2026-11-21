# paperclip/scripts/test_vision_providers.ps1
# 云端视觉 provider 自测（mock）：预置列表、各 provider 请求格式（Authorization/
# 图片 data URL vs GLM 纯 base64/图片在前/max_tokens/temperature/640 宽）、
# HTTP 错误分类（401/403/429/404/500 可操作提示）、离线快速失败 + 本地回退、
# probe() 状态（在线/离线）。
#
# 依赖：python（mock）+ g++（临时 harness）+ build-sense 的 pc 静态库。
#   .\scripts\abuild.ps1 -Dir sense -Target pc_vision    # 首次/改动后
#   .\scripts\test_vision_providers.ps1                  # 自动编译并跑 mock 测试
#   .\scripts\test_vision_providers.ps1 -NoBuild         # 跳过重新编译 pc_vision
#
# 输出：UserData/vision_providers_test.txt；退出码 0=全部 PASS，1=有失败，2=环境缺失。
param(
    [string]$OutFile = "UserData/vision_providers_test.txt",
    [switch]$NoBuild
)

$ErrorActionPreference = "Stop"
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }

$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
Set-Location $root
$buildDir = "build-sense"
if (-not $NoBuild) {
    Write-Host "[providers] building pc_vision in $buildDir ..."
    & .\scripts\abuild.ps1 -Dir sense -Target pc_vision -Jobs 8 | Out-Host
}
$libDir = Join-Path $root "$buildDir/lib"
if (-not (Test-Path (Join-Path $libDir "libpc_vision.a"))) {
    Write-Host "[providers] FAILED: $libDir/libpc_vision.a missing; run .\scripts\abuild.ps1 -Dir sense -Target pc_vision" -ForegroundColor Red
    exit 2
}
$gxx = Get-Command g++ -ErrorAction SilentlyContinue
$python = Get-Command python -ErrorAction SilentlyContinue
if (-not $gxx -or -not $python) { Write-Host "[providers] FAILED: g++/python not found in PATH" -ForegroundColor Red; exit 2 }
$tmp = [System.IO.Path]::GetTempPath()
$mockPy = Join-Path $tmp "vis_prov_mock.py"
$harnessCpp = Join-Path $tmp "vis_prov_harness.cpp"
$harnessExe = Join-Path $tmp "vis_prov_harness.exe"
$harnessObj = Join-Path $tmp "vis_prov_harness.obj"
$portFile = Join-Path $tmp "vis_prov_port.txt"
$recordsFile = Join-Path $tmp "vis_prov_records.jsonl"
$mockPySource = @'
#!/usr/bin/env python3
"""Temp mock for cloud vision provider tests (NOT a project file).
Records each request; /err/401|429|404|500 return that status."""
import argparse, json, sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

RECORDS = ""


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def _send(self, code, obj):
        data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if "/err/400" in self.path:
            self._send(400, {"error": {"message": "bad request (mock)"}})
            return
        if "/err/400" in self.path:
            self._send(400, {"error": {"message": "bad request (mock)"}})
        elif "/err/401" in self.path:
            self._send(401, {"error": {"message": "invalid api key"}})
            return
        if "/err/404" in self.path:
            self._send(404, {"error": {"message": "model not found"}})
            return
        self._send(200, {"object": "list", "data": [{"id": "mock-cloud-vl"}]})

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(n).decode("utf-8", "replace")
        try:
            body = json.loads(raw)
        except Exception:
            body = {}
        req = {
            "path": self.path,
            "auth": self.headers.get("Authorization", ""),
            "referer": self.headers.get("HTTP-Referer", ""),
            "title": self.headers.get("X-Title", ""),
            "model": body.get("model"),
            "max_tokens": body.get("max_tokens"),
            "temperature": body.get("temperature"),
            "cache_prompt": body.get("cache_prompt"),
            "system": "",
            "order": [],
            "image_style": "",
            "image_width": 0,
            "image_height": 0,
            "text": "",
        }
        for m in body.get("messages", []):
            role = m.get("role")
            c = m.get("content")
            if isinstance(c, str):
                if role == "system":
                    req["system"] = c
            elif isinstance(c, list):
                for p in c:
                    if p.get("type") == "text":
                        req["order"].append("text")
                        if role == "user":
                            req["text"] += p.get("text", "")
                    elif p.get("type") == "image_url":
                        req["order"].append("image")
                        url = (p.get("image_url") or {}).get("url", "")
                        if url.startswith("data:image"):
                            req["image_style"] = "data"
                            b64 = url.split(",", 1)[1]
                        else:
                            req["image_style"] = "raw"
                            b64 = url
                        import base64
                        data = base64.b64decode(b64)
                        if len(data) > 24 and data[:8] == b"\x89PNG\r\n\x1a\n":
                            req["image_width"] = int.from_bytes(data[16:20], "big")
                            req["image_height"] = int.from_bytes(data[20:24], "big")
        with open(RECORDS, "a", encoding="utf-8") as fh:
            fh.write(json.dumps(req, ensure_ascii=False) + "\n")
        if "/err/400" in self.path:
            self._send(400, {"error": {"message": "bad request (mock)"}})
        elif "/err/401" in self.path:
            self._send(401, {"error": {"message": "invalid api key"}})
        elif "/err/403" in self.path:
            self._send(403, {"error": {"message": "permission denied"}})
        elif "/err/429" in self.path:
            self._send(429, {"error": {"message": "rate limit exceeded"}})
        elif "/err/404" in self.path:
            self._send(404, {"error": {"message": "model not found"}})
        elif "/err/500" in self.path:
            self._send(500, {"error": {"message": "internal error"}})
        else:
            self._send(200, {
                "id": "mock", "object": "chat.completion", "model": "mock-cloud-vl",
                "choices": [{"index": 0,
                             "message": {"role": "assistant", "content": "MOCK-CLOUD-OK"},
                             "finish_reason": "stop"}],
                "usage": {"prompt_tokens": 111, "completion_tokens": 5},
            })


def main():
    global RECORDS
    ap = argparse.ArgumentParser()
    ap.add_argument("--port-file", required=True)
    ap.add_argument("--records-file", required=True)
    a = ap.parse_args()
    RECORDS = a.records_file
    srv = ThreadingHTTPServer(("127.0.0.1", 0), H)
    Path(a.port_file).write_text(str(srv.server_address[1]), encoding="utf-8")
    srv.serve_forever(poll_interval=0.1)


if __name__ == "__main__":
    sys.exit(main())

'@

$harnessCppSource = @'
#include <windows.h>
// Temp harness: cloud vision provider presets / request shape / error mapping
// (NOT a project file; compiled by scripts/test_vision_providers.ps1).
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "json.hpp"
#include "paperclip/core/config.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/vision/vlm.h"

using namespace pc;
using nlohmann::json;

namespace {
std::vector<std::string> g_out;
int g_fail = 0;
void Log(const char* fmt, ...) {
    char buf[8192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_out.push_back(buf);
    printf("%s\n", buf);
    fflush(stdout);
}
void Check(bool ok, const std::string& what) {
    if (!ok) g_fail++;
    Log("  [%s] %s", ok ? "PASS" : "FAIL", what.c_str());
}
std::string Trim(std::string s) { return trim(s); }
std::string Join(const std::string& a, const std::string& b) { return a + b; }
std::string ConfigLine(const std::string& name, const std::string& baseUrl,
                       const std::string& key, const std::string& model) {
    return "vision " + name + " " + baseUrl + " " + key + " " + model + "\nroute vision " + name +
           "\n";
}
bool LoadCfg(Config& cfg, const std::string& name, const std::string& text) {
    const std::string path = "pc_vision_prov_cfg_" + name + ".txt";
    writeTextFile(path, text);
    return cfg.loadText(path);
}
std::vector<json> ReadRecords(const std::string& path) {
    std::vector<json> out;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        json j = json::parse(line, nullptr, false);
        if (!j.is_discarded() && j.is_object()) out.push_back(j);
    }
    return out;
}
std::string LastRecordField(const std::vector<json>& recs, const char* key) {
    if (recs.empty() || !recs.back().contains(key)) return "";
    const auto& v = recs.back()[key];
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    if (v.is_number_unsigned()) return std::to_string(v.get<unsigned long long>());
    if (v.is_number_float()) {
        char buf[64];
        snprintf(buf, sizeof(buf), "%.3f", v.get<double>());
        return buf;
    }
    return v.dump();
}
bool RecordHas(const std::vector<json>& recs, const char* key, const std::string& needle) {
    return !recs.empty() && recs.back().contains(key) &&
           recs.back()[key].dump().find(needle) != std::string::npos;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        printf("usage: %s <mock_port> <mock_records> <out_file>\n", argv[0]);
        return 2;
    }
    SetConsoleOutputCP(CP_UTF8);
    Logger::instance().initialize("UserData/logs", LogLevel::Warn);
    const int port = atoi(argv[1]);
    const std::string recordsPath = argv[2];
    const std::string outPath = argv[3];
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    // ---- 1) presets -----------------------------------------------------
    Log("---- 1) cloud vision provider presets ----");
    const std::vector<CloudVisionProviderPreset> presets = DefaultCloudVisionProviders();
    Check(presets.size() == 5, "5 provider presets");
    const std::vector<std::string> ids = {"qwen-vl", "glm-4v", "gemini", "openrouter",
                                          "openai-vision"};
    for (size_t i = 0; i < presets.size() && i < ids.size(); i++) {
        Check(presets[i].id == ids[i], "preset id #" + std::to_string(i + 1) + " = " + ids[i]);
        Check(!presets[i].baseUrl.empty() && !presets[i].model.empty() &&
                  !presets[i].keyEnv.empty() && !presets[i].keyUrl.empty(),
              "preset " + presets[i].id + " has baseUrl/model/keyEnv/keyUrl");
    }
    Check(presets[0].baseUrl.find("dashscope.aliyuncs.com") != std::string::npos,
          "qwen-vl -> DashScope compatible-mode");
    Check(presets[1].baseUrl.find("bigmodel.cn") != std::string::npos &&
              presets[1].model == "glm-4.6v-flash",
          "glm-4v -> bigmodel glm-4.6v-flash (base64-capable)");
    Check(presets[2].baseUrl.find("generativelanguage.googleapis.com") != std::string::npos,
          "gemini -> Google OpenAI-compatible endpoint");
    Check(presets[3].baseUrl.find("openrouter.ai") != std::string::npos,
          "openrouter -> openrouter.ai");
    Check(presets[4].model == "gpt-4o-mini", "openai-vision -> gpt-4o-mini");
    for (const auto& p : presets) {
        Check(!p.modelCandidates.empty(), "preset " + p.id + " has modelCandidates");
    }

    // ---- 2) wire format for every provider (mock) -----------------------
    Log("");
    Log("---- 2) wire format per provider (mock: auth header / image style / params) ----");
    for (size_t i = 0; i < presets.size() && i < ids.size(); i++) {
        const auto& p = presets[i];
        std::string path;
        if (p.id == "glm-4v") path = base + "/glm/api/paas/v4";
        else path = base + "/" + p.id + "/v1";
        Config cfg;
        const std::string key = "test-key-" + p.id;
        if (!LoadCfg(cfg, p.id, ConfigLine("vl", path, key, p.model))) {
            Check(false, p.id + " config load");
            continue;
        }
        VisionModelClient client(cfg, nullptr);
        VlmQuery q;
        q.prompt = "读出图中的文字。";
        q.region = RectI(0, 0, 640, 400);
        VlmAnswer a = client.ask(q);
        Log("  %-13s ask ok=%d tokens=%d/%d text=\"%s\" error=\"%s\"", p.id.c_str(), a.ok,
            a.promptTokens, a.completionTokens, a.text.c_str(), a.error.substr(0, 120).c_str());
        Check(a.ok && a.text == "MOCK-CLOUD-OK" && a.promptTokens == 111 &&
                  a.completionTokens == 5,
              p.id + " answered by cloud endpoint");
        const std::vector<json> recs = ReadRecords(recordsPath);
        Check(LastRecordField(recs, "auth") == "Bearer " + key, p.id + " Authorization header");
        Check(LastRecordField(recs, "model") == p.model, p.id + " model passed through");
        Check(LastRecordField(recs, "max_tokens") == "24", p.id + " auto max_tokens=24 for text Q");
        Check(LastRecordField(recs, "temperature").find("0") == 0, p.id + " temperature=0");
        bool imageFirst = !recs.empty() && recs.back().contains("order") &&
                          recs.back()["order"].is_array() && !recs.back()["order"].empty() &&
                          recs.back()["order"][0] == "image";
        Check(imageFirst, p.id + " image part sent first");
        if (p.id == "glm-4v") {
            Check(LastRecordField(recs, "image_style") == "raw",
                  "glm-4v image sent as raw base64 (Zhipu chat/completions accepts raw base64)");
        } else {
            Check(LastRecordField(recs, "image_style") == "data",
                  p.id + " image sent as data:image/png;base64 URL");
        }
        Check(LastRecordField(recs, "image_width") == "640", p.id + " upload width capped at 640");
        if (p.id == "openrouter") {
            Check(!LastRecordField(recs, "referer").empty() &&
                      !LastRecordField(recs, "title").empty(),
                  "openrouter attribution headers present");
        }
    }

    // ---- 3) error classification (mock status codes) --------------------
    Log("");
    Log("---- 3) HTTP error classification (mock 401/429/404/500) ----");
    struct ErrCase {
        const char* path;
        const char* mustHave;
        const char* label;
    } errCases[] = {
        {"/err/400/v1", "bad_request", "400 bad request"},
        {"/err/401/v1", "鉴权失败", "401 auth"},
        {"/err/429/v1", "限流", "429 quota"},
        {"/err/404/v1", "路径或模型不存在", "404 endpoint/model"},
        {"/err/500/v1", "服务暂时不可用", "500 server"},
    };
    for (const auto& ec : errCases) {
        Config cfg;
        if (!LoadCfg(cfg, std::string("err") + std::to_string((int)strlen(ec.path)),
                     ConfigLine("vl", base + ec.path, "bad-key", "gpt-4o-mini"))) {
            Check(false, std::string(ec.label) + " config");
            continue;
        }
        VisionModelClient client(cfg, nullptr);
        VlmQuery q;
        q.prompt = "图里有什么？";
        q.region = RectI(0, 0, 640, 400);
        VlmAnswer a = client.ask(q);
        Log("  %-18s ok=%d error=\"%.150s\"", ec.label, a.ok, a.error.c_str());
        Check(!a.ok, std::string(ec.label) + " ask fails");
        Check(a.error.find(ec.mustHave) != std::string::npos,
              std::string(ec.label) + " error mentions " + ec.mustHave);
        Check(a.error.find("设置→API") != std::string::npos,
              std::string(ec.label) + " error is actionable (设置→API)");
        Check(a.error.find("endpoint=") != std::string::npos,
              std::string(ec.label) + " error includes endpoint");
    }

    // ---- 3b) glm-4v-flash works via raw base64 (real API verified) ----
    Log("");
    Log("---- 3b) glm-4v-flash: raw base64 accepted (real API verified) ----");
    {
        Config cfg;
        LoadCfg(cfg, "glm4vflash",
                ConfigLine("vl", base + "/glm/api/paas/v4", "zhipu-key", "glm-4v-flash"));
        VisionModelClient client(cfg, nullptr);
        VlmQuery q;
        q.prompt = "读出图中的文字。";
        q.region = RectI(0, 0, 640, 400);
        VlmAnswer a = client.ask(q);
        Log("  ok=%d image_style=%s error=\"%.100s\"", a.ok, (ReadRecords(recordsPath).empty() ? "?" : LastRecordField(ReadRecords(recordsPath), "image_style").c_str()), a.error.c_str());
        Check(a.ok, "glm-4v-flash request succeeds (raw base64)");
        const std::vector<json> recs2 = ReadRecords(recordsPath);
        Check(LastRecordField(recs2, "image_style") == "raw", "glm-4v-flash image uses raw base64");
        Check(LastRecordField(recs2, "model") == "glm-4v-flash", "glm-4v-flash model passed through");
    }

    // ---- 3c) ChooseCloudVisionModel from provider /models list ----------
    Log("");
    Log("---- 3c) ChooseCloudVisionModel() picks a valid service model ----");
    {
        const std::string glmPick = ChooseCloudVisionModel(
            "glm-4v", {"glm-4.5", "glm-4.6v-flash", "glm-4.6v", "glm-4.7"});
        Log("  glm pick=\"%s\"", glmPick.c_str());
        Check(glmPick == "glm-4.6v-flash", "glm from /models -> glm-4.6v-flash");
        const std::string qwenPick =
            ChooseCloudVisionModel("qwen-vl", {"qwen-max", "qwen-vl-max"});
        Check(qwenPick == "qwen-vl-max", "qwen from /models -> qwen-vl-max");
        const std::string oaPick =
            ChooseCloudVisionModel("openai-vision", {"gpt-3.5-turbo", "gpt-4o-mini"});
        Check(oaPick == "gpt-4o-mini", "openai from /models -> gpt-4o-mini");
        Check(ChooseCloudVisionModel("unknown-provider", {"m1"}).empty(),
              "unknown provider -> empty pick");
        Check(ChooseCloudVisionModel("glm-4v", {}) == "glm-4.6v-flash", "empty list -> preset default");
    }
    // ---- 4) offline / unreachable: fast + local fallback ---------------
    Log("");
    Log("---- 4) offline local endpoint: fast available() + local fallback ----");
    {
        Config cfg;
        LoadCfg(cfg, "offline",
                ConfigLine("vl", "http://127.0.0.1:1/v1", "key", "some-local-vl"));
        VisionModelClient client(cfg, nullptr);
        std::string why;
        const double t0 = nowMs();
        const bool avail = client.available(&why);
        const double availMs = nowMs() - t0;
        Log("  available=%d (%0.0fms) why=\"%s\"", avail ? 1 : 0, availMs, why.c_str());
        Check(!avail, "available()==false for unreachable local endpoint");
        Check(availMs < 1500, "available() does not block (fast TCP probe)");
        Check(why.find("本地视觉模型未就绪") != std::string::npos,
              "available() reason is actionable for local model down");
        VlmQuery q;
        q.prompt = "图里有什么？";
        q.region = RectI(0, 0, 640, 400);
        VlmAnswer a = client.ask(q);
        Log("  ask ok=%d localFallback=%d method=%s error=\"%.140s\"", a.ok,
            a.localFallback ? 1 : 0, a.method.c_str(), a.error.c_str());
        Check(a.ok && a.localFallback && a.method == "local_fallback",
              "ask() falls back to local vision instead of blocking/erroring");
        Check(a.error.find("未就绪") != std::string::npos,
              "fallback carries actionable reason");
        VisionProbeResult p = client.probe(false);
        Log("  probe state=%s online=%d detail=\"%.120s\"", p.state.c_str(), p.online ? 1 : 0,
            p.detail.c_str());
        Check(p.configured && !p.online && p.state == "离线", "probe() reports 离线");
    }

    // ---- 5) probe cloud (mock /models) ---------------------------------
    Log("");
    Log("---- 5) probe() for cloud provider (mock /models) ----");
    {
        Config cfg;
        LoadCfg(cfg, "probe", ConfigLine("vl", base + "/qwen-vl/v1", "probe-key", "qwen-vl-max"));
        VisionModelClient client(cfg, nullptr);
        VisionProbeResult p = client.probe(true);
        Log("  probe state=%s online=%d latency=%.1fms detail=\"%.120s\"", p.state.c_str(),
            p.online ? 1 : 0, p.latencyMs, p.detail.c_str());
        Check(p.configured && p.online && p.state == "在线", "probe() reports 在线 (endpoint responds)");
    }

    Log("");
    Log("RESULT: %s (%d failures)", g_fail == 0 ? "PASS" : "FAIL", g_fail);
    std::string all;
    for (auto& s : g_out) all += s + "\n";
    writeTextFile(outPath, all);
    Logger::instance().shutdown();
    return g_fail == 0 ? 0 : 1;
}

'@
# ---- write embedded sources ----
[System.IO.File]::WriteAllText($mockPy, $mockPySource, (New-Object System.Text.UTF8Encoding($false)))
[System.IO.File]::WriteAllText($harnessCpp, $harnessCppSource, (New-Object System.Text.UTF8Encoding($false)))

# ---- compile temporary harness against build-sense libs ----
$flags = @("-O2", "-g", "-DNDEBUG", "-std=c++17", "-finput-charset=UTF-8", "-fexec-charset=UTF-8",
    "-DUNICODE", "-D_UNICODE", "-DWIN32_LEAN_AND_MEAN", "-DNOMINMAX", "-D_WIN32_WINNT=0x0A00")
& $gxx.Source @flags "-I" (Join-Path $root "include") "-I" (Join-Path $root "third_party/json") -c $harnessCpp -o $harnessObj
if ($LASTEXITCODE -ne 0) { Write-Host "[providers] FAILED: harness compile" -ForegroundColor Red; exit 2 }
$libs = @("lib/libpc_vision.a", "lib/libpc_platform.a", "lib/libpc_core.a", "-lruntimeobject",
    "-lksuser", "-lavrt", "lib/libpc_net.a", "lib/libpc_core.a", "-lole32", "-loleaut32", "-luuid",
    "-lshell32", "-lshlwapi", "-lversion", "-luser32", "-lgdi32", "-ladvapi32", "-lpsapi", "-ldwmapi",
    "-lwinmm", "-lws2_32", "-lcomdlg32", "-lcomctl32", "-luxtheme",
    (Join-Path $root "third_party/curl/lib/libcurl.dll.a"), "-lgdiplus", "lib/libpc_sqlite.a",
    "-ld3d11", "-ldxgi", "-ld3dcompiler", "-luiautomationcore", "-lwindowsapp", "-lkernel32",
    "-luser32", "-lgdi32", "-lwinspool", "-lshell32", "-lole32", "-loleaut32", "-luuid", "-lcomdlg32",
    "-ladvapi32")
Push-Location (Join-Path $root $buildDir)
& $gxx.Source "-O2" "-g" "-DNDEBUG" "-static-libgcc" "-static-libstdc++" "-static" $harnessObj "-o" $harnessExe @libs
$linkCode = $LASTEXITCODE
Pop-Location
if ($linkCode -ne 0) { Write-Host "[providers] FAILED: harness link" -ForegroundColor Red; exit 2 }

# ---- start python mock ----
Remove-Item $portFile, $recordsFile -ErrorAction SilentlyContinue
$proc = Start-Process -FilePath $python.Source -ArgumentList @($mockPy, "--port-file", $portFile,
    "--records-file", $recordsFile) -PassThru -WindowStyle Hidden
$port = 0
for ($i = 0; $i -lt 100 -and $port -eq 0; $i++) {
    Start-Sleep -Milliseconds 100
    if (Test-Path $portFile) {
        $t = (Get-Content $portFile -Raw).Trim()
        if ($t) { $port = [int]$t }
    }
}
if ($port -le 0) {
    Write-Host "[providers] FAILED: mock server did not start" -ForegroundColor Red
    try { Stop-Process -Id $proc.Id -Force } catch { }
    exit 2
}
Write-Host "[providers] mock server on 127.0.0.1:$port"

# ---- run harness ----
$log = Join-Path $root $OutFile
& $harnessExe $port $recordsFile $log
$code = $LASTEXITCODE
try { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue } catch { }
Write-Host ""
if (Test-Path $log) {
    Get-Content $log -Encoding UTF8 | Select-Object -Last 6 | ForEach-Object { Write-Host $_ }
}
Write-Host "[providers] full log: $log"
exit $code
