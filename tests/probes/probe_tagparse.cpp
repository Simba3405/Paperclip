// paperclip/tests/probes/probe_tagparse.cpp
// Diagnostic probe for the tolerant tool-tag parser (ToolRegistry::parse).
//
// Motivation (2026-11-26 team run): a model answered with a decorative
// `<spawn>` placeholder followed by real <spawn ...> blocks. The parser turned
// the placeholder into a real spawn whose *body* swallowed the plan text, and
// the runtime created a bogus ui=1 sub-agent named "sub".
//
// This probe prints, for a set of realistic model outputs, which calls the
// parser extracts (name + selected args + body head) so the behaviour can be
// compared against expectations without spending LLM time.
#include <cstdio>
#include <string>
#include <vector>

#include "paperclip/agent/tools.h"

namespace {

const char* argOr(const pc::ToolCall& c, const char* key) {
    static std::string tmp;
    tmp = pc::ToolRegistry::argOf(c, key);
    return tmp.c_str();
}

void show(const char* label, const std::string& modelOutput) {
    const std::vector<pc::ToolCall> calls = pc::ToolRegistry::parse(modelOutput, 6);
    std::printf("\n=== %s ===\ncalls=%zu\n", label, calls.size());
    for (size_t i = 0; i < calls.size(); ++i) {
        const pc::ToolCall& c = calls[i];
        std::string body = c.body;
        for (auto& ch : body)
            if (ch == '\n') ch = '/';
        std::printf("  [%zu] name=%-10s name=%s role=%s ui=%s body=%s\n", i, c.name.c_str(),
                    argOr(c, "name"), argOr(c, "role"), argOr(c, "ui"), body.substr(0, 90).c_str());
    }
}

}  // namespace

int main() {
    // 1. Decorative empty tag followed by real spawns (the 2026-11-26 failure).
    show("decorative placeholder + real spawns",
         "我先制定计划：\n1. 用 `<spawn>`\n并行启动 alpha 和 beta。\n2. 用 `<wait>` 收集结果。\n"
         "<spawn name=alpha role=worker ui=false>统计 src/agent 的 cpp 数量</spawn>\n"
         "<spawn name=beta role=worker ui=false>统计 tests 的 cpp 数量</spawn>");

    // 2. Same message without the decorative placeholder (control).
    show("two real spawns",
         "<spawn name=alpha role=worker ui=false>统计 src 的 cpp 数量</spawn>\n"
         "<spawn name=beta role=worker ui=false>统计 tests 的 cpp 数量</spawn>");

    // 3. Unclosed spawn tag (model truncated mid-tag).
    show("unclosed spawn",
         "<spawn name=alpha>统计 cpp 数量\n<wait name=alpha timeout=5000/>");

    // 4. Quoted attributes, nested self-closing tool inside the body.
    show("nested tool in body",
         "<spawn name=\"alpha\" role=\"worker\" ui=\"false\">用 <run cmd=\"dir /b\"/> 数文件，然后 "
         "<send to=\"lead\" text=\"alpha 结果: N\"/></spawn>");

    // 5. Attribute value containing a '>' (shell redirect).
    show("shell redirect in attr",
         "<run cmd=\"dir /b 2>nul\" timeout=\"5000\"/>");

    // 6. Tag inside a fenced code block (should ideally be ignored).
    show("fenced code block",
         "示例：\n```\n<spawn name=demo role=worker ui=false>x</spawn>\n```\n结束。");

    return 0;
}
