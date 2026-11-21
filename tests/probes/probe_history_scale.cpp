#include "paperclip/agent/context.h"
#include "paperclip/agent/history_archive.h"
#include "paperclip/agent/loop.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <iostream>
#include <stdexcept>

namespace {
using Clock = std::chrono::steady_clock;
double ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}
void require(bool ok, const std::string& reason) {
    if (!ok) throw std::runtime_error(reason);
}
struct Scratch {
    std::filesystem::path dir;
    ~Scratch() {
        if (dir.empty()) return;
        std::error_code ec;
        std::filesystem::remove(dir / "archive.sqlite3", ec);
        std::filesystem::remove(dir, ec);
    }
};

std::string body(int index) {
    static const char* phrases[] = {
        "Opened a synthetic contact list and read the visible entries. ",
        "Search result count was captured as evidence for the current task. ",
        "Only inspect the selected fixture, do not modify its settings. ",
        "The selected row displays a name, timestamp, and status label. ",
        "Verification checks whether the expected result became visible. "};
    std::string text = "fixture-message " + std::to_string(index) + " ";
    for (int i = 0; i < 7; ++i) text += phrases[(index + i) % 5];
    if (index == 0) text += " oldest-unique-needle";
    return text;
}

void measure(pc::HistoryArchive& archive, const char* label, const std::string& query,
             size_t expected, int64_t firstId) {
    std::vector<double> samples;
    for (int i = 0; i < 50; ++i) {
        const auto start = Clock::now();
        const auto matches = archive.search(query, 3);
        samples.push_back(ms(start));
        require(archive.error().empty(), archive.error());
        require(matches.size() == expected, "Wrong result count");
        if (expected) require(matches.front().id == firstId, "Wrong result order");
    }
    const auto first = samples.front();
    std::sort(samples.begin(), samples.end());
    std::cout << label << " first_ms=" << first << " p50_ms=" << samples[24]
              << " p95_ms=" << samples[47] << '\n';
}
}  // namespace

int main(int argc, char** argv) try {
    int count = 100000;
    if (argc == 2) {
        const std::string arg = argv[1];
        const auto parsed = std::from_chars(arg.data(), arg.data() + arg.size(), count);
        require(parsed.ec == std::errc() && parsed.ptr == arg.data() + arg.size() &&
                count >= 1000 && count <= 1000000, "record count must be 1000..1000000");
    } else require(argc == 1, "Usage: probe_history_scale [record_count]");
    Scratch scratch;
    const auto dir = std::filesystem::temp_directory_path() /
        ("paperclip-scale-" + std::to_string(Clock::now().time_since_epoch().count()));
    require(std::filesystem::create_directory(dir), "Cannot create scratch directory");
    scratch.dir = dir;
    const auto path = dir / "archive.sqlite3";
    int64_t bytes = 0, estimatedTokens = 0;
    const auto start = Clock::now();
    {
        pc::HistoryArchive archive;
        require(archive.open(path), "Cannot create archive");
        for (int base = 0; base < count; base += 500) {
            std::vector<pc::HistoryRecord> batch;
            for (int i = base; i < std::min(count, base + 500); ++i) {
                auto text = body(i);
                bytes += text.size();
                estimatedTokens += pc::estimateTokens(text);
                batch.push_back({0, "tool", std::move(text)});
            }
            if (!archive.append(batch)) throw std::runtime_error(archive.error());
        }
    }
    std::cout << "records=" << count << " text_bytes=" << bytes << " database_bytes="
              << std::filesystem::file_size(path) << " estimated_tokens=" << estimatedTokens
              << " populate_ms=" << ms(start) << '\n';
    {
        pc::HistoryArchive archive;
        require(archive.open(path), "Cannot reopen archive");
        measure(archive, "rare", "oldest-unique-needle", 1, 1);
        measure(archive, "common", "fixture-message", 3, count);
        measure(archive, "miss", "absent-unique-needle", 0, 0);
        pc::HistoryRecord record;
        require(archive.read(1, record) && record.text == body(0), "Original text not recoverable");
    }
    pc::Config config;
    pc::ToolRegistry registry;
    pc::AgentRuntime runtime(config, registry, nullptr);
    int sentTokens = 0, sentCalls = 0;
    runtime.setChatHook([&](const std::vector<pc::ChatMessage>& messages) {
        ++sentCalls;
        sentTokens = pc::estimateTokens(messages);
        std::string input;
        for (const auto& message : messages) input += message.text;
        require(input.find("fixture-message " + std::to_string(count - 1)) != std::string::npos,
                "Latest matching evidence omitted");
        require(input.find("oldest-unique-needle") == std::string::npos, "Unrequested history exposed");
        require(input.find("fixture-message " + std::to_string(count - 4)) == std::string::npos,
                "More than three matching records sent");
        return std::string("<done>finished benchmark</done>");
    });
    pc::AgentOptions options;
    options.dryRun = true;
    options.useLocalVision = false;
    options.maxSteps = 1;
    options.historyTokenBudget = 2400;
    options.historyArchivePath = path;
    options.historyRecallQuery = "fixture-message";
    const auto result = runtime.run("Inspect synthetic reference", options);
    require(result.state == pc::AgentState::Done && sentCalls == 1 && sentTokens <= 2400,
            "Runtime exceeded estimated text budget or did not finish");
    std::cout << "model_requests=" << sentCalls << " estimated_request_tokens=" << sentTokens
              << " estimated_request_budget=2400\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
