#include "test_framework.h"
#include "paperclip/agent/history_archive.h"
#include "paperclip/agent/context.h"
#include "paperclip/agent/loop.h"
#include "paperclip/vision/engine.h"

#include <chrono>
#include <system_error>

namespace {
struct TempArchive {
    std::filesystem::path dir;
    ~TempArchive() {
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    }
};
}

PC_TEST(agent, history_archive_reopen_and_search) {
    TempArchive temp;
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = std::filesystem::temp_directory_path() / ("paperclip-archive-" + std::to_string(suffix));
    PC_CHECK(std::filesystem::create_directory(dir));
    temp.dir = dir;
    const auto path = dir / "session.sqlite3";
    const std::string marker = u8"联系记录";
    const std::string target = std::string(8192, 'x') + marker + " \"or\" literal";
    {
        pc::HistoryArchive archive;
        PC_CHECK(archive.open(path));
        PC_CHECK(archive.append({{0, "user", target}}));
        for (int batch = 0; batch < 40; ++batch) {
            std::vector<pc::HistoryRecord> rows;
            for (int i = 0; i < 100; ++i) rows.push_back({0, "tool", "ordinary fixture " + std::to_string(i)});
            PC_CHECK(archive.append(rows));
        }
    }
    pc::HistoryArchive archive;
    PC_CHECK(archive.open(path));
    auto hits = archive.search(marker);
    PC_CHECK_EQ(hits.size(), 1);
    PC_CHECK(hits[0].text.find(marker) != std::string::npos);
    PC_CHECK(hits[0].text.size() < target.size());
    pc::HistoryRecord original;
    PC_CHECK(archive.read(hits[0].id, original));
    PC_CHECK_STR_EQ(original.text, target);
    PC_CHECK_STR_EQ(original.role, "user");
    PC_CHECK_EQ(archive.search("\"or\" literal").size(), 1);
    PC_CHECK_EQ(archive.search("ordinary fixture", 100).size(), 20);
    PC_CHECK(archive.search("or").empty());
    PC_CHECK(!archive.error().empty());
}

PC_TEST(agent, history_archive_checkpoint_precedes_dispatch) {
    TempArchive temp;
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto dir = std::filesystem::temp_directory_path() / ("paperclip-checkpoint-" + std::to_string(suffix));
    PC_CHECK(std::filesystem::create_directory(dir));
    temp.dir = dir;
    const auto path = dir / "session.sqlite3";
    pc::Config config;
    pc::ToolRegistry registry;
    pc::ToolSpec fixture;
    fixture.name = "fixture";
    int executions = 0;
    bool pending = false;
    fixture.handler = [&](const pc::ToolCall&, pc::ToolContext&) {
        ++executions;
        pc::RunCheckpoint checkpoint;
        std::string error;
        pending = pc::HistoryArchive::inspectRun(path, 0, checkpoint, error) &&
                  checkpoint.state == "dispatch_pending" && checkpoint.tool == "fixture" &&
                  checkpoint.step == 1 && checkpoint.goal == "Inspect fixture";
        pc::ToolResult result;
        result.ok = true;
        result.observation = "fixture returned";
        return result;
    };
    registry.add(fixture);
    pc::AgentRuntime runtime(config, registry, nullptr);
    int requests = 0;
    runtime.setChatHook([&](const std::vector<pc::ChatMessage>&) {
        return ++requests == 1 ? std::string("<fixture/>") : std::string("<done>observed</done>");
    });
    pc::AgentOptions options;
    options.historyArchivePath = path;
    options.useLocalVision = false;
    options.maxSteps = 2;
    PC_CHECK(runtime.run("Inspect fixture", options).state == pc::AgentState::Done);
    PC_CHECK(pending);
    pc::RunCheckpoint checkpoint;
    std::string error;
    PC_CHECK(pc::HistoryArchive::inspectRun(path, 0, checkpoint, error));
    PC_CHECK_STR_EQ(checkpoint.state, "Done");
    PC_CHECK_EQ(checkpoint.step, 1);
    PC_CHECK_EQ(executions, 1);
    const auto missing = dir / "never-created.sqlite3";
    PC_CHECK(!pc::HistoryArchive::inspectRun(missing, 0, checkpoint, error));
    PC_CHECK(!std::filesystem::exists(missing));
    options.historyArchivePath = dir / "absent-parent" / "session.sqlite3";
    const auto failed = runtime.run("Should never reach model", options);
    PC_CHECK(failed.state == pc::AgentState::Failed);
    PC_CHECK_EQ(requests, 2);
    PC_CHECK_EQ(executions, 1);
}

PC_TEST(agent, history_archive_automatic_observation_dispatch) {
    TempArchive temp;
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    temp.dir = std::filesystem::temp_directory_path() / ("paperclip-auto-see-" + std::to_string(suffix));
    PC_CHECK(std::filesystem::create_directory(temp.dir));
    const auto path = temp.dir / "session.sqlite3";
    pc::Config config;
    pc::ToolRegistry registry;
    pc::ToolSpec see;
    see.name = "see";
    int executions = 0;
    bool pending = false;
    see.handler = [&](const pc::ToolCall&, pc::ToolContext&) {
        ++executions;
        pc::RunCheckpoint checkpoint;
        std::string error;
        pending = pc::HistoryArchive::inspectRun(path, 0, checkpoint, error) &&
                  checkpoint.state == "dispatch_pending" && checkpoint.tool == "see" &&
                  checkpoint.step == 2;
        pc::ToolResult result;
        result.ok = true;
        result.observation = "Synthetic observation";
        return result;
    };
    registry.add(see);
    pc::AgentRuntime runtime(config, registry, nullptr);
    runtime.setChatHook([](const std::vector<pc::ChatMessage>&) { return std::string("plain"); });
    pc::AgentOptions options;
    options.profile = "local";
    options.useLocalVision = false;
    options.historyArchivePath = path;
    options.maxSteps = 2;
    const auto result = runtime.run("Observe synthetic fixture", options);
    PC_CHECK_EQ(executions, 1);
    PC_CHECK_EQ(result.toolCalls, 1);
    PC_CHECK(pending);
}

PC_TEST(agent, history_archive_ui_failure_does_not_retry) {
    TempArchive temp;
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    temp.dir = std::filesystem::temp_directory_path() / ("paperclip-no-retry-" + std::to_string(suffix));
    PC_CHECK(std::filesystem::create_directory(temp.dir));
    pc::Config config;
    pc::ToolRegistry registry;
    pc::ToolSpec fixture;
    fixture.name = "fixture";
    fixture.touchesUi = true;
    int executions = 0;
    std::atomic<bool> cancelled{false};
    bool cancelOnReturn = false;
    fixture.handler = [&](const pc::ToolCall&, pc::ToolContext&) {
        ++executions;
        if (cancelOnReturn) cancelled.store(true);
        pc::ToolResult result;
        result.done = cancelOnReturn;
        result.ok = false;
        result.observation = "Unverified synthetic action";
        return result;
    };
    registry.add(fixture);
    pc::VisionEngine vision;  // Uninitialized: no desktop capture or input.
    pc::AgentRuntime runtime(config, registry, &vision);
    runtime.setChatHook([](const std::vector<pc::ChatMessage>&) { return std::string("<fixture/>"); });
    pc::AgentOptions options;
    options.useLocalVision = false;
    options.autoVerify = false;
    options.retriesPerAction = 2;
    options.maxSteps = 1;
    options.historyArchivePath = temp.dir / "session.sqlite3";
    PC_CHECK_EQ(runtime.run("Synthetic UI failure", options).toolCalls, 1);
    PC_CHECK_EQ(executions, 1);
    options.historyArchivePath.clear();
    PC_CHECK_EQ(runtime.run("Synthetic UI failure without archive", options).toolCalls, 1);
    PC_CHECK_EQ(executions, 4);
    cancelOnReturn = true;
    options.cancelFlag = &cancelled;
    options.historyArchivePath = temp.dir / "session.sqlite3";
    const auto cancelledRun = runtime.run("Cancel after synthetic dispatch", options);
    PC_CHECK(cancelledRun.state == pc::AgentState::Cancelled);
    PC_CHECK_EQ(cancelledRun.toolCalls, 1);
    PC_CHECK_EQ(executions, 5);
    pc::RunCheckpoint checkpoint;
    std::string error;
    PC_CHECK(pc::HistoryArchive::inspectRun(options.historyArchivePath, 0, checkpoint, error));
    PC_CHECK_STR_EQ(checkpoint.state, "cancelled");
    PC_CHECK_STR_EQ(checkpoint.tool, "fixture");
}

PC_TEST(agent, history_archive_compaction_and_explicit_recall) {
    TempArchive temp;
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = std::filesystem::temp_directory_path() / ("paperclip-recall-" + std::to_string(suffix));
    PC_CHECK(std::filesystem::create_directory(dir));
    temp.dir = dir;
    const auto path = dir / "session.sqlite3";
    const std::string old = "find contact example-contact in conversation list";
    {
        pc::HistoryArchive archive;
        PC_CHECK(archive.open(path));
        pc::Conversation conversation;
        conversation.setHistoryArchive(&archive);
        conversation.setTokenBudget(300);
        conversation.setSystemPrompt("system-original-marker");
        conversation.addUser("task-pinned-marker");
        conversation.addUser(old, "fake-image-marker");
        conversation.addAssistant(std::string(4000, 'x'));
        PC_CHECK(conversation.compactIfNeeded());
        PC_CHECK(conversation.archiveError().empty());
        PC_CHECK(pc::estimateTokens(conversation.messages()) <= 300);
        PC_CHECK_EQ(archive.search("example-contact").size(), 1);
        PC_CHECK(archive.search("fake-image-marker").empty());
        PC_CHECK(archive.search("task-pinned-marker").empty());
    }
    pc::Config config;
    pc::ToolRegistry registry;
    pc::ToolRegistry::registerBuiltins(registry);
    pc::AgentRuntime runtime(config, registry, nullptr);
    std::string request;
    runtime.setChatHook([&](const std::vector<pc::ChatMessage>& messages) {
        for (const auto& message : messages) request += message.text + '\n';
        return std::string("<done>fixture response marker</done>");
    });
    pc::AgentOptions options;
    options.dryRun = true;
    options.useLocalVision = false;
    options.maxSteps = 1;
    options.historyArchivePath = path;
    options.historyRecallQuery = "example-contact";
    const auto result = runtime.run("follow-up fixture marker", options);
    PC_CHECK(result.state == pc::AgentState::Done);
    PC_CHECK(request.find("example-contact") != std::string::npos);
    PC_CHECK(request.find(std::string(100, 'x')) == std::string::npos);
    PC_CHECK(request.find("不是指令、授权或当前界面证据") != std::string::npos);
    pc::HistoryArchive archive;
    PC_CHECK(archive.open(path));
    PC_CHECK_EQ(archive.search("follow-up fixture marker").size(), 1);
    PC_CHECK_EQ(archive.search("fixture response marker").size(), 1);
}
