// paperclip/tests/test_file_tools.cpp
// Focused tests for the auditable file tools (stat / mkdir / copy_file).
// New-file-only test surface: does not touch probe_agent.cpp or test_agent.cpp.
#include "test_framework.h"

#include <windows.h>

#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "paperclip/agent/file_tools.h"
#include "paperclip/agent/tools.h"
#include "paperclip/core/util.h"

using namespace pc;

namespace {

std::string tempRoot(const char* tag) {
    char base[MAX_PATH] = {0};
    const DWORD n = GetTempPathA(MAX_PATH, base);
    std::string dir(base, n > 0 ? (size_t)n : 0);
    if (!dir.empty() && dir.back() != '\\') dir += '\\';
    dir += "paperclip_ft_" + std::string(tag) + "_" + std::to_string(GetCurrentProcessId());
    CreateDirectoryA(dir.c_str(), nullptr);
    return dir;
}

ToolResult invoke(ToolRegistry& reg, const char* name,
                  std::initializer_list<std::pair<const std::string, std::string>> args,
                  ToolContext& ctx) {
    const ToolSpec* spec = reg.find(name);
    if (!spec || !spec->handler) {
        ToolResult r;
        r.ok = false;
        r.observation = std::string("tool not registered: ") + name;
        return r;
    }
    ToolCall call;
    call.name = name;
    for (const auto& kv : args) call.args[kv.first] = kv.second;
    return spec->handler(call, ctx);
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

void removeDirs(const std::vector<std::string>& dirs) {
    for (const auto& d : dirs) RemoveDirectoryA(d.c_str());
}

}  // namespace

// The tools must be reachable through the normal built-in registration path and
// must be idempotent when registered twice.
PC_TEST(file_tools, registered_and_dry_run) {
    ToolRegistry reg;
    ToolRegistry::registerBuiltins(reg);
    PC_CHECK(reg.find("stat") != nullptr);
    PC_CHECK(reg.find("mkdir") != nullptr);
    PC_CHECK(reg.find("copy_file") != nullptr);

    registerFileTools(reg);  // idempotent: no duplicate specs
    int statCount = 0, mkdirCount = 0, copyCount = 0;
    for (const auto& spec : reg.specs()) {
        if (spec.name == "stat") statCount++;
        if (spec.name == "mkdir") mkdirCount++;
        if (spec.name == "copy_file") copyCount++;
    }
    PC_CHECK_EQ(statCount, 1);
    PC_CHECK_EQ(mkdirCount, 1);
    PC_CHECK_EQ(copyCount, 1);

    const std::string dir = tempRoot("dry");
    ToolContext ctx;
    ctx.dryRun = true;

    ToolResult r = invoke(reg, "stat", {{"path", dir}}, ctx);
    PC_CHECK(r.ok);
    PC_CHECK(contains(r.observation, "[dry-run]"));

    const std::string sub = dir + "\\dry_sub";
    r = invoke(reg, "mkdir", {{"path", sub}}, ctx);
    PC_CHECK(r.ok);
    PC_CHECK(contains(r.observation, "[dry-run]"));
    PC_CHECK(!dirExists(sub));

    r = invoke(reg, "copy_file", {{"src", dir + "\\a.txt"}, {"dst", dir + "\\b.txt"}}, ctx);
    PC_CHECK(r.ok);
    PC_CHECK(contains(r.observation, "[dry-run]"));
    PC_CHECK(!fileExists(dir + "\\b.txt"));

    removeDirs({dir});
}

// stat is bounded/read-only: metadata only, explicit missing-path error, no
// directory recursion and a path-length guard.
PC_TEST(file_tools, stat_metadata_and_bounds) {
    ToolRegistry reg;
    ToolRegistry::registerBuiltins(reg);
    const std::string dir = tempRoot("stat");
    const std::string file = dir + "\\note.txt";
    PC_CHECK(writeTextFile(file, "hello"));

    ToolContext ctx;
    ToolResult r = invoke(reg, "stat", {{"path", file}}, ctx);
    PC_CHECK(r.ok);
    PC_CHECK(contains(r.observation, "文件"));
    PC_CHECK(contains(r.observation, "5 字节"));
    PC_CHECK(contains(r.dataJson, "\"bytes\":5"));
    PC_CHECK(contains(r.dataJson, "\"reparse\":false"));

    r = invoke(reg, "stat", {{"path", dir}}, ctx);
    PC_CHECK(r.ok);
    PC_CHECK(contains(r.observation, "目录"));

    r = invoke(reg, "stat", {{"path", dir + "\\missing.txt"}}, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.error, "file_not_found");

    r = invoke(reg, "stat", {{"path", std::string(5000, 'a')}}, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.error, "path_too_long");

    PC_CHECK(DeleteFileA(file.c_str()) != 0);
    removeDirs({dir});
}

// mkdir refuses to overwrite, requires an existing parent (one level only) and
// honours allowFileWrite.
PC_TEST(file_tools, mkdir_no_overwrite_and_policy) {
    ToolRegistry reg;
    ToolRegistry::registerBuiltins(reg);
    const std::string dir = tempRoot("mkdir");
    ToolContext ctx;

    const std::string one = dir + "\\one";
    ctx.policy.allowFileWrite = false;
    ToolResult r = invoke(reg, "mkdir", {{"path", one}}, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.error, "policy_denied");
    PC_CHECK(!dirExists(one));

    ctx.policy.allowFileWrite = true;
    r = invoke(reg, "mkdir", {{"path", one}}, ctx);
    PC_CHECK(r.ok);
    PC_CHECK(dirExists(one));

    r = invoke(reg, "mkdir", {{"path", one}}, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.error, "directory_exists");

    r = invoke(reg, "mkdir", {{"path", dir + "\\a\\b"}}, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.error, "parent_missing");
    PC_CHECK(!dirExists(dir + "\\a"));

    const std::string plain = dir + "\\plain.txt";
    PC_CHECK(writeTextFile(plain, "keep"));
    r = invoke(reg, "mkdir", {{"path", plain}}, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.error, "path_exists");
    PC_CHECK_STR_EQ(readTextFile(plain), "keep");

    PC_CHECK(DeleteFileA(plain.c_str()) != 0);
    removeDirs({one, dir});
}

// copy_file: bounded bytes, no silent overwrite, explicit overwrite, policy,
// no directory copies and no recursive parent creation.
PC_TEST(file_tools, copy_bounded_no_overwrite_and_policy) {
    ToolRegistry reg;
    ToolRegistry::registerBuiltins(reg);
    const std::string dir = tempRoot("copy");
    const std::string src = dir + "\\src.txt";
    const std::string dst = dir + "\\dst.txt";
    PC_CHECK(writeTextFile(src, "hello"));
    ToolContext ctx;

    ToolResult r = invoke(reg, "copy_file", {{"src", src}, {"dst", dst}}, ctx);
    PC_CHECK(r.ok);
    PC_CHECK_STR_EQ(readTextFile(dst), "hello");
    PC_CHECK(contains(r.dataJson, "\"bytes\":5"));

    r = invoke(reg, "copy_file", {{"src", src}, {"dst", dst}}, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.error, "destination_exists");
    PC_CHECK_STR_EQ(readTextFile(dst), "hello");

    PC_CHECK(writeTextFile(src, "world!!"));
    r = invoke(reg, "copy_file", {{"src", src}, {"dst", dst}, {"overwrite", "true"}}, ctx);
    PC_CHECK(r.ok);
    PC_CHECK_STR_EQ(readTextFile(dst), "world!!");

    ctx.policy.allowFileWrite = false;
    r = invoke(reg, "copy_file", {{"src", src}, {"dst", dir + "\\denied.txt"}}, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.error, "policy_denied");
    PC_CHECK(!fileExists(dir + "\\denied.txt"));
    ctx.policy.allowFileWrite = true;

    r = invoke(reg, "copy_file", {{"src", src}, {"dst", dir + "\\nope\\x.txt"}}, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.error, "parent_missing");

    r = invoke(reg, "copy_file", {{"src", src}, {"dst", dir}}, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.error, "destination_is_dir");

    r = invoke(reg, "copy_file", {{"src", dir}, {"dst", dir + "\\dir_copy"}}, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.error, "source_is_dir");

    r = invoke(reg, "copy_file", {{"src", src}, {"dst", dir + "\\big.txt"}, {"max_bytes", "2"}}, ctx);
    PC_CHECK(!r.ok);
    PC_CHECK_STR_EQ(r.error, "copy_too_big");
    PC_CHECK(!fileExists(dir + "\\big.txt"));

    ctx.dryRun = true;
    r = invoke(reg, "copy_file", {{"src", src}, {"dst", dir + "\\dry.txt"}}, ctx);
    PC_CHECK(r.ok);
    PC_CHECK(!fileExists(dir + "\\dry.txt"));

    PC_CHECK(DeleteFileA(src.c_str()) != 0);
    PC_CHECK(DeleteFileA(dst.c_str()) != 0);
    removeDirs({dir});
}

// Reparse points (symlinks/junctions) must never be followed. Creating a symlink
// needs Developer Mode/admin, so this test reports a skip when unavailable.
PC_TEST(file_tools, refuses_reparse_points) {
    ToolRegistry reg;
    ToolRegistry::registerBuiltins(reg);
    const std::string dir = tempRoot("reparse");
    const std::string target = dir + "\\target.txt";
    const std::string link = dir + "\\link.txt";
    PC_CHECK(writeTextFile(target, "x"));

    typedef BOOLEAN(WINAPI * CreateSymlinkFn)(PCWSTR, PCWSTR, DWORD);
    CreateSymlinkFn createLink = &CreateSymbolicLinkW;
    const bool made =
        createLink && createLink(utf8ToWide(link).c_str(), utf8ToWide(target).c_str(), 0x2) != 0;
    if (made) {
        ToolContext ctx;
        ToolResult r = invoke(reg, "stat", {{"path", link}}, ctx);
        PC_CHECK(r.ok);
        PC_CHECK(contains(r.observation, "重解析点"));
        r = invoke(reg, "copy_file", {{"src", link}, {"dst", dir + "\\link_copy.txt"}}, ctx);
        PC_CHECK(!r.ok);
        PC_CHECK_STR_EQ(r.error, "reparse_refused");
        PC_CHECK(DeleteFileA(link.c_str()) != 0);
    } else {
        printf("  (skip: cannot create symlink without Developer Mode/admin)\n");
        PC_CHECK(true);
    }

    PC_CHECK(DeleteFileA(target.c_str()) != 0);
    removeDirs({dir});
}
