// paperclip/src/agent/file_tools.cpp
// Auditable, bounded filesystem tools: stat / mkdir / copy_file.
//
// Registered from ToolRegistry::registerBuiltins() only — this module owns the
// handlers and its own path/safety helpers so file behaviour stays reviewable
// without touching the click/UI paths in tools.cpp.
#include "paperclip/agent/file_tools.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

#include "json.hpp"
#include "paperclip/agent/diag.h"
#include "paperclip/agent/tools.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"

namespace pc {

namespace {

using Json = nlohmann::json;

constexpr int kDefaultMaxCopyBytes = 8 * 1024 * 1024;   // 8 MiB
constexpr int kHardMaxCopyBytes = 64 * 1024 * 1024;     // 64 MiB hard cap
constexpr size_t kMaxPathBytes = 4096;

ToolResult fileFail(const std::string& observation, const std::string& error = "") {
    ToolResult r;
    r.ok = false;
    r.observation = observation;
    r.error = error;
    return r;
}

ToolResult fileOk(const std::string& observation) {
    ToolResult r;
    r.ok = true;
    r.observation = observation;
    return r;
}

ToolResult fileDryRun(const std::string& what) {
    return fileOk("[dry-run] 未执行真实操作: " + what);
}

void audit(const char* op, const std::string& detail) {
    RuntimeLog::instance().session("file %s %s", op, detail.c_str());
}

std::string normalizeSlashes(std::string s) {
    for (auto& c : s)
        if (c == '/') c = '\\';
    return s;
}

std::string currentDirPath() {
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetCurrentDirectoryW((DWORD)buf.size(), buf.data());
    if (n == 0 || n >= buf.size()) return std::string();
    return wideToUtf8(std::wstring(buf.data(), n));
}

bool isAbsolutePath(const std::string& s) {
    if (s.size() >= 2 && std::isalpha((unsigned char)s[0]) && s[1] == ':') return true;
    return s.size() >= 2 && s[0] == '\\' && s[1] == '\\';
}

// Same semantics as the CLI-first file tools: relative paths resolve against the
// process working directory (the workspace the user launched us from).
std::string absolutePath(const std::string& p, bool* wasRelative) {
    const std::string clean = normalizeSlashes(trim(p.empty() ? std::string(".") : p));
    if (clean.empty() || clean == ".") {
        if (wasRelative) *wasRelative = true;
        return currentDirPath();
    }
    if (isAbsolutePath(clean)) {
        if (wasRelative) *wasRelative = false;
        return clean;
    }
    std::string dir = currentDirPath();
    if (dir.empty()) return clean;
    if (dir.back() != '\\') dir += '\\';
    if (wasRelative) *wasRelative = true;
    return dir + clean;
}

// Re-encode through UTF-16 so logs/JSON always carry valid UTF-8.
std::string safePath(const std::string& path) {
    return wideToUtf8(utf8ToWide(normalizeSlashes(path)));
}

std::string pathNote(bool wasRelative) {
    return wasRelative ? "（相对路径，按当前工作目录解析）" : "（绝对路径）";
}

std::string outsideWorkspaceNote(const std::string& abs) {
    const std::string cwd = toLower(normalizeSlashes(currentDirPath()));
    const std::string target = toLower(normalizeSlashes(abs));
    if (cwd.empty()) return "";
    if (target == cwd) return "";
    if (target.size() > cwd.size() && target.compare(0, cwd.size() + 1, cwd + "\\") == 0)
        return "";
    return " ⚠ 该路径在工作区外，已按用户请求执行，请确认符合意图。";
}

std::string parentDir(const std::string& abs) {
    std::string p = abs;
    while (p.size() > 3 && (p.back() == '\\' || p.back() == '/')) p.pop_back();
    const size_t slash = p.find_last_of("\\/");
    if (slash == std::string::npos) return std::string();
    if (slash == 2 && p.size() >= 3 && p[1] == ':') return p.substr(0, 3);  // "C:\"
    return p.substr(0, slash);
}

std::string fileTimeText(const FILETIME& ft) {
    SYSTEMTIME utc{}, local{};
    if (!FileTimeToSystemTime(&ft, &utc)) return "?";
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) return "?";
    char buf[40];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", local.wYear, local.wMonth,
             local.wDay, local.wHour, local.wMinute, local.wSecond);
    return buf;
}

struct PathInfo {
    bool exists = false;
    bool dir = false;
    bool reparse = false;
    bool regularFile = false;
    DWORD attrs = 0;
    uint64_t size = 0;
    FILETIME mtime{};
};

bool queryPathInfo(const std::string& abs, PathInfo& info, std::string& error) {
    info = PathInfo{};
    const std::wstring wide = utf8ToWide(normalizeSlashes(abs));
    const DWORD attrs = GetFileAttributesW(wide.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND || err == ERROR_INVALID_NAME) {
            info.exists = false;
            return true;
        }
        error = "无法读取路径属性（Win32 错误 " + std::to_string((long long)err) + "）: " +
                safePath(abs);
        return false;
    }
    info.exists = true;
    info.attrs = attrs;
    info.reparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    info.dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!info.dir) {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (GetFileAttributesExW(wide.c_str(), GetFileExInfoStandard, &data)) {
            info.size = ((uint64_t)data.nFileSizeHigh << 32) | data.nFileSizeLow;
            info.mtime = data.ftLastWriteTime;
        }
        info.regularFile = !info.reparse;
    }
    return true;
}

std::string attrsText(const PathInfo& info) {
    std::vector<std::string> flags;
    if (info.attrs & FILE_ATTRIBUTE_READONLY) flags.push_back("只读");
    if (info.attrs & FILE_ATTRIBUTE_HIDDEN) flags.push_back("隐藏");
    if (info.attrs & FILE_ATTRIBUTE_SYSTEM) flags.push_back("系统");
    if (info.attrs & FILE_ATTRIBUTE_REPARSE_POINT) flags.push_back("重解析点");
    if (info.attrs & FILE_ATTRIBUTE_DIRECTORY) flags.push_back("目录");
    return flags.empty() ? "普通" : join(flags, "|");
}

bool validatePathLength(const std::string& abs, ToolResult& out) {
    if (abs.size() > kMaxPathBytes) {
        out = fileFail("路径过长（限制 " + std::to_string(kMaxPathBytes) + " 字节），未执行。",
                       "path_too_long");
        return false;
    }
    return true;
}

// ------------------------------------------------------------------ stat
ToolResult toolStatFile(const ToolCall& call, ToolContext& ctx) {
    std::string path = ToolRegistry::argOf(call, "path");
    if (path.empty()) path = ToolRegistry::argOf(call, "file");
    if (path.empty()) return fileFail("stat 需要 path 参数，例如 <stat path=\"src/main.cpp\"/>");
    bool wasRelative = false;
    const std::string abs = absolutePath(path, &wasRelative);
    ToolResult bad;
    if (!validatePathLength(abs, bad)) return bad;
    if (ctx.dryRun) return fileDryRun("查看元数据 " + safePath(abs) + " " + pathNote(wasRelative));

    PathInfo info;
    std::string error;
    if (!queryPathInfo(abs, info, error)) return fileFail(error + "\n建议: 检查路径/权限后重试。", "stat_failed");
    if (!info.exists)
        return fileFail("路径不存在: " + safePath(abs) +
                            "\n建议: 先用 <ls path=\"...\"/> 确认目录或检查拼写。",
                        "file_not_found");

    const std::string type = info.dir ? "目录" : (info.reparse ? "重解析点（未跟随目标）" : "文件");
    std::ostringstream os;
    os << "stat " << type << ": " << safePath(abs) << " " << pathNote(wasRelative) << "\n";
    if (!info.dir) os << "大小: " << formatBytes(info.size) << " (" << info.size << " 字节)\n";
    if (!info.mtime.dwHighDateTime && !info.mtime.dwLowDateTime)
        os << "修改时间: ?\n";
    else
        os << "修改时间: " << fileTimeText(info.mtime) << "\n";
    os << "属性: " << attrsText(info) << "\n";
    if (info.reparse)
        os << "安全: 这是符号链接/junction（重解析点），已只统计链接本身，未跟随目标。\n";
    os << outsideWorkspaceNote(abs);

    ToolResult r = fileOk(os.str());
    Json data;
    data["path"] = safePath(abs);
    data["exists"] = true;
    data["type"] = info.dir ? "dir" : (info.reparse ? "reparse" : "file");
    data["bytes"] = (unsigned long long)info.size;
    data["reparse"] = info.reparse;
    // bounded stat: no recursion, no directory size calculation, no file content.
    data["bounded"] = (const char*)"metadata-only";
    r.dataJson = data.dump();
    audit("stat", "path=" + safePath(abs) + " type=" + type);
    return r;
}

// ------------------------------------------------------------------ mkdir
ToolResult toolMkdir(const ToolCall& call, ToolContext& ctx) {
    std::string path = ToolRegistry::argOf(call, "path");
    if (path.empty()) path = ToolRegistry::argOf(call, "dir");
    if (path.empty()) return fileFail("mkdir 需要 path 参数，例如 <mkdir path=\"build/out\"/>");
    bool wasRelative = false;
    const std::string abs = absolutePath(path, &wasRelative);
    ToolResult bad;
    if (!validatePathLength(abs, bad)) return bad;
    if (ctx.dryRun) return fileDryRun("创建目录 " + safePath(abs) + " " + pathNote(wasRelative));
    if (!ctx.policy.allowFileWrite)
        return fileFail("文件写入被权限策略禁用（allowFileWrite=false），mkdir 未执行。",
                        "policy_denied");

    PathInfo info;
    std::string error;
    if (!queryPathInfo(abs, info, error)) return fileFail(error, "mkdir_failed");
    if (info.exists) {
        if (info.dir)
            return fileFail("目录已存在，未做任何修改: " + safePath(abs) +
                                "\n如需在已有目录内继续，直接使用已有路径。",
                            "directory_exists");
        if (info.reparse)
            return fileFail("路径是重解析点（符号链接/junction），拒绝覆盖或跟随: " + safePath(abs),
                            "reparse_refused");
        return fileFail("同名文件已存在，未覆盖: " + safePath(abs), "path_exists");
    }
    // One level only: no recursive creation and no following reparse parents.
    const std::string parent = parentDir(abs);
    if (parent.empty() || parent == abs)
        return fileFail("无法确定父目录，未创建: " + safePath(abs), "mkdir_failed");
    PathInfo pinfo;
    if (!queryPathInfo(parent, pinfo, error)) return fileFail(error, "mkdir_failed");
    if (!pinfo.exists || !pinfo.dir)
        return fileFail("父目录不存在或不是目录，未创建（mkdir 不递归）: " + safePath(parent) +
                            "\n建议: 先创建父目录，或改用已存在的目录。",
                        "parent_missing");
    if (pinfo.reparse)
        return fileFail("父目录是重解析点（符号链接/junction），拒绝跟随: " + safePath(parent),
                        "reparse_refused");

    const std::wstring wide = utf8ToWide(abs);
    if (!CreateDirectoryW(wide.c_str(), nullptr)) {
        const DWORD err = GetLastError();
        if (err == ERROR_ALREADY_EXISTS)
            return fileFail("目录已存在（并发创建？），未做修改: " + safePath(abs),
                            "directory_exists");
        return fileFail("创建目录失败（Win32 错误 " + std::to_string((long long)err) +
                            "）: " + safePath(abs),
                        "mkdir_failed");
    }
    ToolResult r = fileOk("已创建目录: " + safePath(abs) + " " + pathNote(wasRelative) +
                          outsideWorkspaceNote(abs));
    Json data;
    data["path"] = safePath(abs);
    data["created"] = true;
    r.dataJson = data.dump();
    audit("mkdir", "path=" + safePath(abs) + " result=created");
    return r;
}

// ------------------------------------------------------------------ copy_file
ToolResult toolCopyFile(const ToolCall& call, ToolContext& ctx) {
    std::string src = ToolRegistry::argOf(call, "src");
    if (src.empty()) src = ToolRegistry::argOf(call, "source");
    if (src.empty()) src = ToolRegistry::argOf(call, "from");
    std::string dst = ToolRegistry::argOf(call, "dst");
    if (dst.empty()) dst = ToolRegistry::argOf(call, "dest");
    if (dst.empty()) dst = ToolRegistry::argOf(call, "destination");
    if (dst.empty()) dst = ToolRegistry::argOf(call, "to");
    if (src.empty() || dst.empty())
        return fileFail("copy_file 需要 src 和 dst，例如 "
                        "<copy_file src=\"a.txt\" dst=\"backup/a.txt\"/>");
    const bool overwrite = ToolRegistry::boolArgOf(call, "overwrite", false);
    int maxBytes = ToolRegistry::intArgOf(call, "max_bytes", kDefaultMaxCopyBytes);
    maxBytes = std::max(1, std::min(maxBytes, kHardMaxCopyBytes));

    bool srcRelative = false, dstRelative = false;
    const std::string srcAbs = absolutePath(src, &srcRelative);
    const std::string dstAbs = absolutePath(dst, &dstRelative);
    ToolResult bad;
    if (!validatePathLength(srcAbs, bad)) return bad;
    if (!validatePathLength(dstAbs, bad)) return bad;
    if (ctx.dryRun)
        return fileDryRun("复制 " + safePath(srcAbs) + " -> " + safePath(dstAbs) +
                          "（大小上限 " + formatBytes((uint64_t)maxBytes) + "）");
    if (!ctx.policy.allowFileWrite)
        return fileFail("文件写入被权限策略禁用（allowFileWrite=false），copy_file 未执行。",
                        "policy_denied");
    if (toLower(normalizeSlashes(srcAbs)) == toLower(normalizeSlashes(dstAbs)))
        return fileFail("src 与 dst 是同一路径，未复制。", "same_path");

    PathInfo sinfo;
    std::string error;
    if (!queryPathInfo(srcAbs, sinfo, error)) return fileFail(error, "copy_failed");
    if (!sinfo.exists)
        return fileFail("源文件不存在: " + safePath(srcAbs) +
                            "\n建议: 先用 <ls> 或 <stat> 确认路径。",
                        "source_missing");
    if (sinfo.dir)
        return fileFail("源路径是目录，copy_file 只复制单个普通文件（不递归）: " + safePath(srcAbs),
                        "source_is_dir");
    if (sinfo.reparse)
        return fileFail("源路径是重解析点（符号链接/junction），拒绝跟随: " + safePath(srcAbs),
                        "reparse_refused");
    if (sinfo.size > (uint64_t)maxBytes) {
        std::ostringstream os;
        os << "源文件 " << formatBytes(sinfo.size) << " 超过本次上限 " << formatBytes((uint64_t)maxBytes)
           << "（max_bytes=" << maxBytes << "），未复制。\n建议: 显式提高 max_bytes（硬上限 "
           << formatBytes((uint64_t)kHardMaxCopyBytes) << "）或分块处理。";
        return fileFail(os.str(), "copy_too_big");
    }

    PathInfo dinfo;
    if (!queryPathInfo(dstAbs, dinfo, error)) return fileFail(error, "copy_failed");
    if (dinfo.exists) {
        if (dinfo.dir)
            return fileFail("目标路径是目录，copy_file 不会覆盖目录: " + safePath(dstAbs),
                            "destination_is_dir");
        if (dinfo.reparse)
            return fileFail("目标路径是重解析点（符号链接/junction），拒绝覆盖: " + safePath(dstAbs),
                            "reparse_refused");
        if (!overwrite)
            return fileFail("目标文件已存在，未覆盖: " + safePath(dstAbs) +
                                "\n如确实要覆盖，请显式传 overwrite=\"true\"。",
                            "destination_exists");
    }
    const std::string dstParent = parentDir(dstAbs);
    if (dstParent.empty())
        return fileFail("无法确定目标父目录，未复制: " + safePath(dstAbs), "copy_failed");
    PathInfo pinfo;
    if (!queryPathInfo(dstParent, pinfo, error)) return fileFail(error, "copy_failed");
    if (!pinfo.exists || !pinfo.dir)
        return fileFail("目标父目录不存在或不是目录（copy_file 不递归创建）: " + safePath(dstParent) +
                            "\n建议: 先用 <mkdir> 创建父目录。",
                        "parent_missing");
    if (pinfo.reparse)
        return fileFail("目标父目录是重解析点（符号链接/junction），拒绝跟随: " + safePath(dstParent),
                        "reparse_refused");

    const std::wstring srcW = utf8ToWide(srcAbs);
    HANDLE source = CreateFileW(srcW.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (source == INVALID_HANDLE_VALUE)
        return fileFail("无法打开源文件: " + safePath(srcAbs), "copy_read_failed");
    BY_HANDLE_FILE_INFORMATION opened{};
    if (GetFileType(source) != FILE_TYPE_DISK || !GetFileInformationByHandle(source, &opened) ||
        (opened.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        CloseHandle(source);
        return fileFail("源不是普通文件，拒绝复制。", "copy_read_failed");
    }
    const uint64_t length = (uint64_t(opened.nFileSizeHigh) << 32) | opened.nFileSizeLow;
    if (length > uint64_t(maxBytes)) {
        CloseHandle(source);
        return fileFail("源文件超过大小上限，未复制。", "copy_too_big");
    }
    std::vector<uint8_t> data(size_t(length), uint8_t{});
    DWORD read = 0, extra = 0;
    uint8_t trailing = 0;
    const bool complete = (data.empty() || (ReadFile(source, data.data(), DWORD(data.size()), &read, nullptr) &&
                         read == data.size())) && ReadFile(source, &trailing, 1, &extra, nullptr);
    CloseHandle(source);
    if (!complete || extra)
        return fileFail("源文件读取不完整或发生变化，未复制。", "copy_read_failed");

    static std::atomic<unsigned long long> tempSequence{0};
    std::wstring tmpW;
    HANDLE temp = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 16; ++attempt) {
        tmpW = utf8ToWide(dstParent + "\\.paperclip-copy-" + std::to_string(GetCurrentProcessId()) +
                           "-" + std::to_string(GetTickCount64()) + "-" + std::to_string(++tempSequence));
        temp = CreateFileW(tmpW.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (temp != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_EXISTS) break;
    }
    if (temp == INVALID_HANDLE_VALUE)
        return fileFail("无法创建专用临时文件，目标未修改。", "copy_write_failed");
    DWORD written = 0;
    const bool stored = (data.empty() || (WriteFile(temp, data.data(), DWORD(data.size()), &written, nullptr) &&
                        written == data.size())) && FlushFileBuffers(temp);
    CloseHandle(temp);
    if (!stored) {
        DeleteFileW(tmpW.c_str());
        return fileFail("写入临时文件失败，目标未修改。", "copy_write_failed");
    }
    const std::wstring dstW = utf8ToWide(dstAbs);
    const DWORD flags = overwrite ? MOVEFILE_REPLACE_EXISTING : 0;
    if (!MoveFileExW(tmpW.c_str(), dstW.c_str(), flags)) {
        const DWORD err = GetLastError();
        DeleteFileW(tmpW.c_str());
        if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS)
            return fileFail("目标文件已存在（检查后被创建），未覆盖: " + safePath(dstAbs) +
                                "\n如确实要覆盖，请显式传 overwrite=\"true\"。",
                            "destination_exists");
        return fileFail("移动临时文件到目标失败（Win32 错误 " + std::to_string((long long)err) +
                            "），目标未修改: " + safePath(dstAbs),
                        "copy_write_failed");
    }

    std::ostringstream os;
    os << "已复制 " << safePath(srcAbs) << " -> " << safePath(dstAbs) << "（" << data.size()
       << " 字节" << (overwrite ? "，显式覆盖" : "") << "）" << outsideWorkspaceNote(dstAbs);
    ToolResult r = fileOk(os.str());
    Json out;
    out["src"] = safePath(srcAbs);
    out["dst"] = safePath(dstAbs);
    out["bytes"] = (unsigned long long)data.size();
    out["overwritten"] = overwrite && dinfo.exists;
    r.dataJson = out.dump();
    audit("copy_file", "src=" + safePath(srcAbs) + " dst=" + safePath(dstAbs) +
                            " bytes=" + std::to_string(data.size()) +
                            " overwrite=" + (overwrite ? "true" : "false"));
    return r;
}

}  // namespace

void registerFileTools(ToolRegistry& registry) {
    auto add = [&registry](ToolSpec spec) {
        if (!registry.find(spec.name)) registry.add(std::move(spec));
    };
    {
        ToolSpec s;
        s.name = "stat";
        s.summary = "查看文件/目录元数据（类型/大小/修改时间/属性/重解析点）。只读：不读内容、不递归、"
                    "不跟随符号链接；dry-run 可用。";
        s.usage = "<stat path=\"src/main.cpp\"/>";
        s.params = {"path:string"};
        s.handler = toolStatFile;
        add(std::move(s));
    }
    {
        ToolSpec s;
        s.name = "mkdir";
        s.summary = "创建单个目录（父目录必须已存在；不递归、不覆盖/合并已有路径、不跟随重解析点）；"
                    "受 allowFileWrite 权限控制，dry-run 不创建。";
        s.usage = "<mkdir path=\"build/out\"/>";
        s.params = {"path:string"};
        s.handler = toolMkdir;
        add(std::move(s));
    }
    {
        ToolSpec s;
        s.name = "copy_file";
        s.summary = "复制单个普通文件（默认大小上限 8MB，可 max_bytes 调整；目标已存在必须显式 "
                    "overwrite=\"true\"；不复制目录、不跟随符号链接/junction、不递归创建父目录）；"
                    "受 allowFileWrite 权限控制。";
        s.usage = "<copy_file src=\"a.txt\" dst=\"backup/a.txt\" max_bytes=\"8388608\"/>";
        s.params = {"src:string", "dst:string", "max_bytes:int=8388608",
                    "overwrite:bool=false"};
        s.heavy = true;
        s.handler = toolCopyFile;
        add(std::move(s));
    }
    PC_LOGI("file", "auditable file tools registered (stat/mkdir/copy_file)");
}

}  // namespace pc
