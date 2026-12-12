// paperclip/src/studio/panels_ops.cpp
// Panels: Agent console, Recorder/replay, Benchmark and Settings.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "imgui.h"
#include "paperclip/agent/loop.h"
#include "paperclip/agent/tools.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/studio/app.h"
#include "paperclip/vision/engine.h"
#include "paperclip/vision/memory.h"
#include "paperclip/vision/recorder.h"

#include "studio_ui.h"

namespace pc {
namespace {

double opsNowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// =============================================================== Agent =====
class AgentPanel : public StudioPanels {
public:
    const char* name() const override { return "Agent"; }

    ~AgentPanel() override {
        stop_.store(true);
        if (agent_) agent_->requestStop();
        if (thread_.joinable()) thread_.join();
    }

    void draw(StudioApp& app) override {
        if (finished_.exchange(false) && thread_.joinable()) thread_.join();

        ImGui::TextDisabled("自主 Agent：perceive → decide → act → verify（回调实时显示）");
        ImGui::SetNextItemWidth(-108.0f);
        bool submitted = ImGui::InputTextWithHint("##agent_goal", "任务目标，例如：打开设置并关闭高对比度",
                                                  goal_, sizeof(goal_),
                                                  ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        bool isRunning = running_.load();
        if (isRunning) {
            if (ImGui::Button("Stop", ImVec2(96.0f, 0.0f))) {
                stop_.store(true);
                if (agent_) agent_->requestStop();
                PC_LOGI("studio", "agent stop requested");
            }
        } else {
            if (ImGui::Button("Start", ImVec2(96.0f, 0.0f)) || submitted) start(app);
        }

        ImGui::SetNextItemWidth(90.0f);
        ImGui::InputInt("最大步数", &maxSteps_);
        maxSteps_ = std::max(1, std::min(500, maxSteps_));
        ImGui::SameLine();
        ImGui::BeginDisabled(isRunning);
        ImGui::Checkbox("dry-run", &dryRun_);
        ImGui::SameLine();
        ImGui::Checkbox("自动验证", &autoVerify_);
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("dry-run 下 Agent 只感知/推理，不会向桌面注入输入（安全默认）");

        // model availability hint
        const ModelConfig* model = app.config().route("vision");
        if (!model) model = app.config().anyVision();
        if (!model) model = app.config().anyText();
        if (model) {
            ImGui::Text("模型: %s (%s)", model->model.c_str(), model->baseUrl.c_str());
        } else {
            textColored(IM_COL32(240, 190, 70, 255),
                        "未配置模型：Public/config.txt 里没有 vision/text 路由，Agent 无法推理");
        }

        AgentState state = AgentState::Idle;
        std::string lastStatus;
        int steps = 0;
        int toolCalls = 0;
        double elapsed = elapsedMs_;
        bool hasResult = false;
        AgentRunResult result;
        std::vector<TranscriptRow> transcript;
        std::vector<ToolRow> tools;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state = state_;
            lastStatus = lastStatus_;
            steps = steps_;
            toolCalls = toolCalls_;
            hasResult = hasResult_;
            result = result_;
            transcript = transcript_;
            tools = toolRows_;
            if (!isRunning && hasResult) elapsed = result.elapsedMs;
        }
        if (isRunning) elapsed = opsNowMs() - startedMs_;
        ImU32 stateColor = state == AgentState::Running ? IM_COL32(90, 220, 255, 255)
                          : state == AgentState::Done ? IM_COL32(90, 230, 120, 255)
                          : state == AgentState::Failed ? IM_COL32(255, 95, 95, 255)
                          : state == AgentState::Stopped ? IM_COL32(240, 190, 70, 255)
                                                         : IM_COL32(170, 170, 180, 255);
        textColored(stateColor, "状态 %s", agentStateName(state));
        ImGui::SameLine();
        ImGui::Text("| 步 %d  工具 %d  用时 %.1fs", steps, toolCalls, elapsed / 1000.0);
        if (!lastStatus.empty()) {
            ImGui::SameLine();
            ImGui::TextDisabled("| %s", truncateUtf8(lastStatus, 60).c_str());
        }
        if (hasResult && !result.summary.empty()) {
            ImGui::PushTextWrapPos(0.0f);
            textColored(IM_COL32(160, 220, 255, 255), "%s", truncateUtf8(result.summary, 400).c_str());
            ImGui::PopTextWrapPos();
        }

        float avail = ImGui::GetContentRegionAvail().y;
        float transcriptHeight = std::max(120.0f, avail * 0.52f);
        ImGui::Separator();
        ImGui::TextDisabled("Transcript");
        ImGui::BeginChild("##agent_transcript", ImVec2(0, transcriptHeight), true);
        if (transcript.empty()) {
            ImGui::TextDisabled("尚无对话（Start 后由 AgentRuntime 回调填充）");
        }
        for (const TranscriptRow& row : transcript) {
            ImU32 color = IM_COL32(220, 220, 225, 255);
            if (row.role == "user") color = IM_COL32(110, 220, 255, 255);
            else if (row.role == "assistant") color = IM_COL32(230, 230, 235, 255);
            else if (row.role == "tool") color = IM_COL32(255, 200, 90, 255);
            else if (row.role == "system") color = IM_COL32(190, 140, 255, 255);
            ImGui::PushStyleColor(ImGuiCol_Text, color);
            ImGui::TextUnformatted(row.role.c_str());
            ImGui::SameLine();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextWrapped("%s", truncateUtf8(row.text, 2000).c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
        if (isRunning && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 8.0f)
            ImGui::SetScrollHereY(1.0f);
        ImGui::EndChild();

        ImGui::TextDisabled("工具调用 (%d)", (int)tools.size());
        float tableHeight = std::max(100.0f, ImGui::GetContentRegionAvail().y - 24.0f);
        if (ImGui::BeginTable("##agent_tools", 4,
                              ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                              ImVec2(0, tableHeight))) {
            ImGui::TableSetupColumn("step", ImGuiTableColumnFlags_WidthFixed, 44.0f);
            ImGui::TableSetupColumn("tool", ImGuiTableColumnFlags_WidthFixed, 110.0f);
            ImGui::TableSetupColumn("ok", ImGuiTableColumnFlags_WidthFixed, 36.0f);
            ImGui::TableSetupColumn("observation", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            for (const ToolRow& row : tools) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.step);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.name.c_str());
                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text, row.ok ? ImVec4(0.35f, 0.9f, 0.5f, 1.0f)
                                                            : ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                ImGui::TextUnformatted(row.ok ? "ok" : "fail");
                ImGui::PopStyleColor();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.observation.c_str());
            }
            ImGui::EndTable();
        }
    }

private:
    struct TranscriptRow {
        std::string role;
        std::string text;
    };
    struct ToolRow {
        int step = 0;
        std::string name;
        bool ok = true;
        std::string observation;
    };

    void start(StudioApp& app) {
        if (running_.load()) return;
        if (goal_[0] == '\0') {
            PC_LOGW("studio", "agent start ignored: empty goal");
            return;
        }
        if (!app.visionOrNull()) return;
        if (!tools_) {
            tools_ = std::make_unique<ToolRegistry>();
            ToolRegistry::registerBuiltins(*tools_);
            PC_LOGI("studio", "agent tool registry ready (%d tools)", (int)tools_->specs().size());
        }
        agent_ = std::make_unique<AgentRuntime>(app.config(), *tools_, app.visionOrNull());
        AgentRuntime* runtime = agent_.get();
        runtime->callbacks().onMessage = [this](const std::string& role, const std::string& text) {
            std::lock_guard<std::mutex> lock(mutex_);
            transcript_.push_back({role, text});
            while (transcript_.size() > 400) transcript_.erase(transcript_.begin());
        };
        runtime->callbacks().onTool = [this](int step, const ToolCall& call,
                                             const ToolResult& result) {
            std::lock_guard<std::mutex> lock(mutex_);
            ToolRow row;
            row.step = step;
            row.name = call.name;
            row.ok = result.ok;
            row.observation = truncateUtf8(result.observation.empty() ? result.error
                                                                     : result.observation,
                                           180);
            toolRows_.push_back(row);
            while (toolRows_.size() > 500) toolRows_.erase(toolRows_.begin());
            ++toolCalls_;
            if (step > steps_) steps_ = step;
        };
        runtime->callbacks().onState = [this](AgentState state, const std::string& note) {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = state;
            lastStatus_ = note;
        };
        runtime->callbacks().onStatus = [this](const std::string& line) {
            std::lock_guard<std::mutex> lock(mutex_);
            lastStatus_ = line;
        };
        runtime->callbacks().shouldStop = [this]() { return stop_.load(); };

        AgentOptions options;
        options.maxSteps = maxSteps_;
        options.dryRun = dryRun_;
        options.autoVerify = autoVerify_;
        options.useLocalVision = true;
        options.useGrounding = true;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            transcript_.clear();
            toolRows_.clear();
            steps_ = 0;
            toolCalls_ = 0;
            state_ = AgentState::Running;
            lastStatus_ = "启动中";
            hasResult_ = false;
            result_ = AgentRunResult();
        }
        std::string goal = goal_;
        perceptionWasRunning_ = studioUi().perceptionRunning;
        studioUi().agentBusy = true;
        studioSetPerceptionPaused(app, true);
        stop_.store(false);
        finished_.store(false);
        running_.store(true);
        startedMs_ = opsNowMs();
        PC_LOGI("studio", "agent start: \"%s\" (dryRun=%d maxSteps=%d)", goal.c_str(),
                dryRun_ ? 1 : 0, maxSteps_);
        thread_ = std::thread([this, runtime, goal, options, &app]() {
            // The agent drives the engine itself: hold the engine lock so the
            // perception worker cannot interleave, then hand it back.
            {
                std::lock_guard<std::mutex> engineLock(studioEngineMutex());
                AgentRunResult result = runtime->run(goal, options);
                std::lock_guard<std::mutex> lock(mutex_);
                result_ = result;
                hasResult_ = true;
                state_ = result.state;
            }
            running_.store(false);
            finished_.store(true);
            studioUi().agentBusy = false;
            if (perceptionWasRunning_) studioSetPerceptionPaused(app, false);
        });
    }

    char goal_[512] = "";
    int maxSteps_ = 20;
    bool dryRun_ = true;
    bool autoVerify_ = true;

    std::unique_ptr<ToolRegistry> tools_;
    std::unique_ptr<AgentRuntime> agent_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_{false};
    std::atomic<bool> finished_{false};
    bool perceptionWasRunning_ = true;
    StudioApp* app_ = nullptr;

    std::mutex mutex_;
    AgentState state_ = AgentState::Idle;
    std::string lastStatus_;
    int steps_ = 0;
    int toolCalls_ = 0;
    double startedMs_ = 0;
    double elapsedMs_ = 0;
    bool hasResult_ = false;
    AgentRunResult result_;
    std::vector<TranscriptRow> transcript_;
    std::vector<ToolRow> toolRows_;
};

// ============================================================ Recorder =====
class RecorderPanel : public StudioPanels {
public:
    const char* name() const override { return "Recorder"; }

    ~RecorderPanel() override {
        abort_.store(true);
        if (replayThread_.joinable()) replayThread_.join();
    }

    void draw(StudioApp& app) override {
        VisionEngine* vision = app.visionOrNull();
        bool engineReady = vision != nullptr && studioEngineStatus(app).ready;

        ImGui::TextDisabled("录制 / 回放输入宏（用于重复性 UI 流程与游戏操作）");
        ImGui::SetNextItemWidth(180.0f);
        ImGui::InputText("宏名称", name_, sizeof(name_));
        ImGui::SameLine();
        if (!recording_) {
            ImGui::BeginDisabled(!engineReady);
            if (ImGui::Button("开始录制", ImVec2(100.0f, 0.0f)) && vision) {
                std::unique_lock<std::mutex> lock(studioEngineMutex(), std::try_to_lock);
                if (!lock.owns_lock()) {
                    status_ = "引擎忙，稍后重试";
                } else {
                    RecordOptions options;
                    options.sampleHz = sampleHz_;
                    options.captureKeys = captureKeys_;
                    options.captureMouse = captureMouse_;
                    options.captureText = captureText_;
                    options.name = name_;
                    recording_ = vision->recorder().start(options);
                    recStartMs_ = opsNowMs();
                    status_ = recording_ ? "录制中…（结束后自动保存宏）" : "开始录制失败";
                    PC_LOGI("studio", "recorder start: %s", recording_ ? "ok" : "failed");
                }
            }
            ImGui::EndDisabled();
        } else {
            if (ImGui::Button("停止录制", ImVec2(100.0f, 0.0f)) && vision) {
                stopRecording(app);
            }
            ImGui::SameLine();
            ImGui::Text("已录 %.1fs  %d 事件", (opsNowMs() - recStartMs_) / 1000.0,
                        vision ? (int)vision->recorder().eventCount() : 0);
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(80.0f);
        ImGui::InputInt("采样Hz", &sampleHz_);
        sampleHz_ = std::max(10, std::min(500, sampleHz_));
        ImGui::SameLine();
        ImGui::Checkbox("键", &captureKeys_);
        ImGui::SameLine();
        ImGui::Checkbox("鼠标", &captureMouse_);

        ImGui::Separator();
        ImGui::TextDisabled("宏列表 (%d)", (int)macros_.size());
        ImGui::SameLine();
        if (ImGui::Button("刷新")) refreshMacros(app);
        ImGui::SameLine();
        if (ImGui::Button("删除选中") && vision && selectedMacro_ >= 0 &&
            selectedMacro_ < (int)macros_.size()) {
            std::unique_lock<std::mutex> lock(studioEngineMutex(), std::try_to_lock);
            if (lock.owns_lock()) {
                vision->memory().deleteMacro(macros_[(size_t)selectedMacro_]);
                PC_LOGI("studio", "macro deleted: %s", macros_[(size_t)selectedMacro_].c_str());
                refreshMacros(app);
            } else {
                status_ = "引擎忙，稍后重试";
            }
        }
        float listHeight = std::max(70.0f, ImGui::GetContentRegionAvail().y * 0.26f);
        ImGui::BeginChild("##macro_list", ImVec2(0, listHeight), true);
        if (macros_.empty()) ImGui::TextDisabled("暂无宏（录制结束后自动保存）");
        for (int i = 0; i < (int)macros_.size(); ++i) {
            ImGui::PushID(i);
            if (ImGui::Selectable(macros_[(size_t)i].c_str(), selectedMacro_ == i)) {
                selectedMacro_ = i;
                loadMacroDetail(app, macros_[(size_t)i]);
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
        if (hasDetail_) {
            ImGui::Text("宏: %s  时长 %.0f ms  事件 %d  检查点 %d", detail_.name.c_str(),
                        detail_.durationMs, (int)detail_.events.size(),
                        (int)detail_.checkpoints.size());
            if (!detail_.appContext.empty())
                ImGui::TextDisabled("上下文: %s", truncateUtf8(detail_.appContext, 90).c_str());
        }

        ImGui::Separator();
        ImGui::TextDisabled("回放（默认 dry-run / 需显式确认才会注入真实输入）");
        ImGui::SetNextItemWidth(160.0f);
        ImGui::SliderFloat("速度倍率", &speed_, 0.25f, 4.0f, "%.2fx");
        ImGui::Checkbox("验证检查点", &verifyCheckpoints_);
        ImGui::SameLine();
        ImGui::Checkbox("用户输入即停止", &stopOnUserInput_);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.6f, 0.4f, 1.0f));
        ImGui::Checkbox("我确认回放会注入真实输入", &confirmReplay_);
        ImGui::PopStyleColor();
        bool canReplay = engineReady && hasDetail_ && confirmReplay_ && !replayRunning_.load() &&
                         !recording_;
        ImGui::BeginDisabled(!canReplay);
        if (ImGui::Button("回放选中宏", ImVec2(120.0f, 0.0f))) startReplay(app);
        ImGui::EndDisabled();
        if (replayRunning_.load()) {
            ImGui::SameLine();
            if (ImGui::Button("中止回放")) abort_.store(true);
            ImGui::SameLine();
            ImGui::TextDisabled("回放中…");
        }
        if (hasReplayResult_) {
            ImGui::PushTextWrapPos(0.0f);
            textColored(replayResult_.completed ? IM_COL32(120, 230, 140, 255)
                                                : IM_COL32(255, 130, 110, 255),
                        "回放结果: completed=%d steps=%d abortedByUser=%d checkpointFailed=%d %.0fms %s",
                        replayResult_.completed ? 1 : 0, replayResult_.stepsPlayed,
                        replayResult_.abortedByUser ? 1 : 0,
                        replayResult_.checkpointFailed ? 1 : 0, replayResult_.elapsedMs,
                        truncateUtf8(replayResult_.failureReason, 120).c_str());
            ImGui::PopTextWrapPos();
        }
        if (!status_.empty()) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("%s", status_.c_str());
            ImGui::PopTextWrapPos();
        }
    }

private:
    void refreshMacros(StudioApp& app) {
        VisionEngine* vision = app.visionOrNull();
        macros_.clear();
        selectedMacro_ = -1;
        if (!vision) return;
        std::unique_lock<std::mutex> lock(studioEngineMutex(), std::try_to_lock);
        if (!lock.owns_lock()) {
            status_ = "引擎忙，宏列表稍后刷新";
            return;
        }
        macros_ = vision->memory().listMacros();
    }

    void loadMacroDetail(StudioApp& app, const std::string& name) {
        VisionEngine* vision = app.visionOrNull();
        hasDetail_ = false;
        if (!vision) return;
        std::unique_lock<std::mutex> lock(studioEngineMutex(), std::try_to_lock);
        if (!lock.owns_lock()) {
            status_ = "引擎忙，稍后加载宏";
            return;
        }
        hasDetail_ = vision->memory().loadMacro(name, detail_);
        if (hasDetail_) PC_LOGI("studio", "macro loaded: %s (%d events)", name.c_str(),
                                (int)detail_.events.size());
    }

    void stopRecording(StudioApp& app) {
        VisionEngine* vision = app.visionOrNull();
        if (!vision) return;
        Macro macro;
        {
            std::unique_lock<std::mutex> lock(studioEngineMutex(), std::try_to_lock);
            if (!lock.owns_lock()) {
                status_ = "引擎忙，稍后重试停止录制";
                return;
            }
            macro = vision->recorder().stop();
            recording_ = false;
            if (!macro.name.empty()) {
                if (macro.name != name_) macro.name = name_;
                vision->memory().saveMacro(macro);
                status_ = "宏已保存: " + macro.name;
                PC_LOGI("studio", "macro saved: %s (%d events, %.0fms)", macro.name.c_str(),
                        (int)macro.events.size(), macro.durationMs);
            } else {
                status_ = "录制为空，未保存";
            }
        }
        refreshMacros(app);
    }

    void startReplay(StudioApp& app) {
        if (!hasDetail_ || replayRunning_.load()) return;
        std::string name = detail_.name;
        ReplayOptions options;
        options.speed = speed_;
        options.verifyCheckpoints = verifyCheckpoints_;
        options.stopOnUserInput = stopOnUserInput_;
        abort_.store(false);
        replayRunning_.store(true);
        hasReplayResult_ = false;
        PC_LOGI("studio", "macro replay start: %s speed=%.2f", name.c_str(), speed_);
        replayThread_ = std::thread([this, &app, name, options]() {
            std::lock_guard<std::mutex> engineLock(studioEngineMutex());
            MacroPlayer player(app.visionOrNull());
            ReplayResult result;
            if (app.visionOrNull()) {
                result = player.playByName(app.vision().memory(), name, options);
            } else {
                result.failureReason = "引擎未就绪";
            }
            replayResult_ = result;
            hasReplayResult_ = true;
            replayRunning_.store(false);
            PC_LOGI("studio", "macro replay done: completed=%d steps=%d", result.completed ? 1 : 0,
                    result.stepsPlayed);
        });
    }

    char name_[128] = "macro1";
    int sampleHz_ = 120;
    bool captureKeys_ = true;
    bool captureMouse_ = true;
    bool captureText_ = true;
    bool recording_ = false;
    double recStartMs_ = 0;
    std::vector<std::string> macros_;
    int selectedMacro_ = -1;
    bool hasDetail_ = false;
    Macro detail_;
    float speed_ = 1.0f;
    bool verifyCheckpoints_ = true;
    bool stopOnUserInput_ = true;
    bool confirmReplay_ = false;
    std::thread replayThread_;
    std::atomic<bool> replayRunning_{false};
    std::atomic<bool> abort_{false};
    ReplayResult replayResult_;
    bool hasReplayResult_ = false;
    std::string status_;
};

// =========================================================== Benchmark =====
class BenchmarkPanel : public StudioPanels {
public:
    const char* name() const override { return "Benchmark"; }

    ~BenchmarkPanel() override {
        abort_.store(true);
        if (thread_.joinable()) thread_.join();
    }

    void draw(StudioApp& app) override {
        if (finished_.exchange(false) && thread_.joinable()) thread_.join();
        if (immediateSave_) {
            immediateSave_ = false;
            saveJson(app);
        }
        ImGui::TextDisabled("本地视觉性能基准（在后台线程运行，UI 不卡）");
        ImGui::SetNextItemWidth(120.0f);
        ImGui::InputInt("采集帧数", &captureFrames_);
        captureFrames_ = std::max(5, std::min(600, captureFrames_));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(120.0f);
        ImGui::InputInt("感知次数", &perceiveFrames_);
        perceiveFrames_ = std::max(1, std::min(200, perceiveFrames_));
        bool isRunning = running_.load();
        ImGui::BeginDisabled(isRunning);
        if (ImGui::Button("Run capture bench", ImVec2(150.0f, 0.0f))) startCapture(app);
        ImGui::SameLine();
        if (ImGui::Button("Run perceive bench", ImVec2(160.0f, 0.0f))) startPerceive(app);
        ImGui::EndDisabled();
        if (isRunning) {
            ImGui::SameLine();
            if (ImGui::Button("中止")) abort_.store(true);
            ImGui::SameLine();
            ImGui::Text("进度 %d/%d", progress_.load(), total_.load());
        }

        BenchResult result;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            result = result_;
        }
        if (!result.mode.empty()) {
            ImGui::Separator();
            if (!result.error.empty()) {
                textColored(IM_COL32(255, 120, 120, 255), "错误: %s", result.error.c_str());
            }
            ImGui::Text("mode=%s  samples capture=%d  total=%d  @ %s", result.mode.c_str(),
                        (int)result.capture.size(), (int)result.total.size(),
                        result.timestamp.c_str());
            if (ImGui::BeginTable("##bench_table", 6,
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                      ImGuiTableFlags_SizingStretchProp,
                                  ImVec2(0, 0))) {
                ImGui::TableSetupColumn("metric", ImGuiTableColumnFlags_WidthFixed, 82.0f);
                ImGui::TableSetupColumn("avg");
                ImGui::TableSetupColumn("p50");
                ImGui::TableSetupColumn("p95");
                ImGui::TableSetupColumn("min");
                ImGui::TableSetupColumn("max");
                ImGui::TableHeadersRow();
                addRow("capture", result.capture);
                addRow("uia", result.uia);
                addRow("cv", result.cv);
                addRow("ocr", result.ocr);
                addRow("total", result.total);
                ImGui::EndTable();
            }
            if (!result.savedPath.empty()) {
                ImGui::TextDisabled("JSON: %s", result.savedPath.c_str());
            }
            if (ImGui::Button("保存 JSON", ImVec2(110.0f, 0.0f))) saveJson(app);
            ImGui::SameLine();
            ImGui::TextDisabled("默认覆盖上一次结果");
        }
    }

private:
    struct Stats {
        double avg = 0, p50 = 0, p95 = 0, min = 0, max = 0;
    };
    struct BenchResult {
        std::string mode;
        std::string error;
        std::string timestamp;
        std::string savedPath;
        std::vector<double> capture, uia, cv, ocr, total;
    };

    static Stats computeStats(const std::vector<double>& values) {
        Stats stats;
        std::vector<double> sorted;
        sorted.reserve(values.size());
        for (double value : values)
            if (value >= 0.0) sorted.push_back(value);
        if (sorted.empty()) return stats;
        std::sort(sorted.begin(), sorted.end());
        double sum = 0.0;
        for (double value : sorted) sum += value;
        stats.avg = sum / (double)sorted.size();
        stats.min = sorted.front();
        stats.max = sorted.back();
        auto percentile = [&](double p) {
            size_t index = (size_t)std::min<double>((double)sorted.size() - 1.0,
                                                    (double)(sorted.size() - 1) * p + 0.5);
            return sorted[index];
        };
        stats.p50 = percentile(0.50);
        stats.p95 = percentile(0.95);
        return stats;
    }

    void addRow(const char* label, const std::vector<double>& values) {
        Stats stats = computeStats(values);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(label);
        ImGui::TableNextColumn();
        if (values.empty()) {
            ImGui::TextDisabled("-");
            for (int i = 0; i < 4; ++i) {
                ImGui::TableNextColumn();
                ImGui::TextDisabled("-");
            }
            return;
        }
        ImGui::Text("%.2f", stats.avg);
        ImGui::TableNextColumn();
        ImGui::Text("%.2f", stats.p50);
        ImGui::TableNextColumn();
        ImGui::Text("%.2f", stats.p95);
        ImGui::TableNextColumn();
        ImGui::Text("%.2f", stats.min);
        ImGui::TableNextColumn();
        ImGui::Text("%.2f", stats.max);
    }

    void startCapture(StudioApp& app) {
        if (running_.exchange(true)) return;
        abort_.store(false);
        finished_.store(false);
        progress_.store(0);
        total_.store(captureFrames_);
        PC_LOGI("studio", "capture bench start: %d frames", captureFrames_);
        thread_ = std::thread([this, &app]() {
            std::vector<double> samples;
            std::string error;
            {
                std::lock_guard<std::mutex> engineLock(studioEngineMutex());
                VisionEngine* vision = app.visionOrNull();
                if (!vision || !vision->ready()) {
                    error = "引擎未就绪";
                } else {
                    ScreenCapture& capture = vision->capture();
                    samples.reserve((size_t)captureFrames_);
                    for (int i = 0; i < captureFrames_ && !abort_.load(); ++i) {
                        Frame frame;
                        double t0 = opsNowMs();
                        bool ok = capture.grab(frame, 0);
                        double elapsed = opsNowMs() - t0;
                        if (ok && !frame.image.empty()) samples.push_back(elapsed);
                        progress_.store(i + 1);
                    }
                }
            }
        BenchResult result;
        result.mode = "capture";
        result.capture = std::move(samples);
        result.total = result.capture;
        result.error = error;
        result.timestamp = nowString();
        const int sampleCount = (int)result.capture.size();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            result_ = result;
        }
        running_.store(false);
        finished_.store(true);
        immediateSave_.store(true);
        PC_LOGI("studio", "capture bench done: %d samples %s", sampleCount, error.c_str());
        });
    }

    void startPerceive(StudioApp& app) {
        if (running_.exchange(true)) return;
        abort_.store(false);
        finished_.store(false);
        progress_.store(0);
        total_.store(perceiveFrames_);
        PC_LOGI("studio", "perceive bench start: %d passes", perceiveFrames_);
        thread_ = std::thread([this, &app]() {
            std::vector<double> capture, uia, cv, ocr, total;
            std::string error;
            {
                std::lock_guard<std::mutex> engineLock(studioEngineMutex());
                VisionEngine* vision = app.visionOrNull();
                if (!vision || !vision->ready()) {
                    error = "引擎未就绪";
                } else {
                    for (int i = 0; i < perceiveFrames_ && !abort_.load(); ++i) {
                        Snapshot snapshot = vision->perceiveQuick();
                        capture.push_back(snapshot.captureMs);
                        uia.push_back(snapshot.uiaMs);
                        cv.push_back(snapshot.cvMs);
                        ocr.push_back(snapshot.ocrMs);
                        total.push_back(snapshot.totalMs);
                        progress_.store(i + 1);
                    }
                }
            }
            BenchResult result;
            result.mode = "perceive";
            result.capture = std::move(capture);
            result.uia = std::move(uia);
            result.cv = std::move(cv);
            result.ocr = std::move(ocr);
            result.total = std::move(total);
            result.error = error;
            result.timestamp = nowString();
            const int passCount = (int)result.total.size();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                result_ = result;
            }
            running_.store(false);
            finished_.store(true);
            immediateSave_.store(true);
            PC_LOGI("studio", "perceive bench done: %d passes %s", passCount, error.c_str());
        });
    }

    void saveJson(StudioApp& app) {
        (void)app;
        BenchResult result;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            result = result_;
        }
        if (result.mode.empty()) return;
        Stats captureStats = computeStats(result.capture);
        Stats uiaStats = computeStats(result.uia);
        Stats cvStats = computeStats(result.cv);
        Stats ocrStats = computeStats(result.ocr);
        Stats totalStats = computeStats(result.total);
        char path[192];
        std::string stamp = replaceAll(replaceAll(result.timestamp, ":", "-"), " ", "_");
        snprintf(path, sizeof(path), "UserData/bench_%s.json", stamp.c_str());
        char buffer[2048];
        snprintf(buffer, sizeof(buffer),
                 "{\n"
                 "  \"mode\": \"%s\",\n"
                 "  \"timestamp\": \"%s\",\n"
                 "  \"samples\": %d,\n"
                 "  \"capture\": {\"avg\": %.3f, \"p50\": %.3f, \"p95\": %.3f, \"min\": %.3f, \"max\": %.3f},\n"
                 "  \"uia\": {\"avg\": %.3f, \"p50\": %.3f, \"p95\": %.3f, \"min\": %.3f, \"max\": %.3f},\n"
                 "  \"cv\": {\"avg\": %.3f, \"p50\": %.3f, \"p95\": %.3f, \"min\": %.3f, \"max\": %.3f},\n"
                 "  \"ocr\": {\"avg\": %.3f, \"p50\": %.3f, \"p95\": %.3f, \"min\": %.3f, \"max\": %.3f},\n"
                 "  \"total\": {\"avg\": %.3f, \"p50\": %.3f, \"p95\": %.3f, \"min\": %.3f, \"max\": %.3f},\n"
                 "  \"error\": \"%s\"\n"
                 "}\n",
                 result.mode.c_str(), result.timestamp.c_str(),
                 (int)std::max(result.capture.size(), result.total.size()),
                 captureStats.avg, captureStats.p50, captureStats.p95, captureStats.min,
                 captureStats.max, uiaStats.avg, uiaStats.p50, uiaStats.p95, uiaStats.min,
                 uiaStats.max, cvStats.avg, cvStats.p50, cvStats.p95, cvStats.min, cvStats.max,
                 ocrStats.avg, ocrStats.p50, ocrStats.p95, ocrStats.min, ocrStats.max,
                 totalStats.avg, totalStats.p50, totalStats.p95, totalStats.min, totalStats.max,
                 result.error.c_str());
        ensureParentDir(path);
        if (writeTextFile(path, buffer)) {
            std::lock_guard<std::mutex> lock(mutex_);
            result_.savedPath = path;
            PC_LOGI("studio", "bench json saved: %s", path);
        } else {
            PC_LOGW("studio", "bench json write failed: %s", path);
        }
    }

    int captureFrames_ = 60;
    int perceiveFrames_ = 10;
    std::atomic<bool> running_{false};
    std::atomic<bool> finished_{false};
    std::atomic<bool> abort_{false};
    std::atomic<bool> immediateSave_{false};
    std::atomic<int> progress_{0};
    std::atomic<int> total_{0};
    std::thread thread_;
    std::mutex mutex_;
    BenchResult result_;
};

// ============================================================ Settings =====
class SettingsPanel : public StudioPanels {
public:
    const char* name() const override { return "Settings"; }

    void draw(StudioApp& app) override {
        StudioUiState& ui = studioUi();
        if (!loaded_) {
            draft_ = app.config().vision();
            loaded_ = true;
        }
        StudioEngineStatus status = studioEngineStatus(app);
        if (status.ready) {
            textColored(IM_COL32(90, 230, 120, 255), "引擎就绪  UIA=%s  OCR=%s  采集=%s", 
                        status.uiaAvailable ? "yes" : "no", status.ocrBackend.c_str(),
                        status.captureBackend.c_str());
        } else {
            textColored(IM_COL32(255, 130, 130, 255), "引擎未就绪%s%s",
                        status.error.empty() ? "" : "：", status.error.c_str());
        }
        ImGui::Separator();

        if (sectionHeader("Vision 开关", true)) {
            ImGui::Checkbox("启用视觉引擎", &draft_.enabled);
            ImGui::SameLine();
            ImGui::Checkbox("UIA", &draft_.enableUia);
            ImGui::SameLine();
            ImGui::Checkbox("OCR", &draft_.enableOcr);
            ImGui::SameLine();
            ImGui::Checkbox("CV（矩形/文本行检测）", &draft_.enableCv);
            ImGui::Checkbox("采集包含光标", &draft_.includeCursor);
            ImGui::SameLine();
            ImGui::Checkbox("DXGI 采集", &draft_.dxgi);
            ImGui::SameLine();
            ImGui::Checkbox("OCR 按需", &draft_.ocrOnDemand);
            bool cvEnabled = studioCvEnabled();
            if (ImGui::Checkbox("在感知管线中实际运行 CV（20~40ms/次，含检测矩形与文本行）",
                                &cvEnabled)) {
                studioSetCvEnabled(cvEnabled);
                PC_LOGI("studio", "CV overlay pipeline %s", cvEnabled ? "enabled" : "disabled");
            }
        }
        if (sectionHeader("采集 / 识别参数", true)) {
            ImGui::SetNextItemWidth(180.0f);
            ImGui::SliderInt("截图宽度 (agent)", &draft_.agentShotWidth, 320, 2560);
            ImGui::SetNextItemWidth(180.0f);
            ImGui::SliderInt("OCR 最大宽度", &draft_.ocrMaxWidth, 320, 3840);
            float fps = (float)draft_.captureFps;
            ImGui::SetNextItemWidth(180.0f);
            if (ImGui::SliderFloat("感知频率 (fps)", &fps, 1.0f, 60.0f, "%.0f"))
                draft_.captureFps = (double)fps;
            ImGui::SetNextItemWidth(180.0f);
            ImGui::SliderInt("工作线程", &draft_.workerThreads, 1, 16);
            ImGui::SetNextItemWidth(180.0f);
            ImGui::InputInt("显示器索引", &draft_.outputIndex);
            draft_.outputIndex = std::max(-1, std::min(3, draft_.outputIndex));
        }
        if (sectionHeader("安全 / Agent", false)) {
            ImGui::Checkbox("允许真实输入（全局，危险）", &ui.allowRealInput);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("关闭时所有动作按钮都是 dry-run，只记录不注入。");
            bool agentDryRun = app.config().agent().dryRun;
            if (ImGui::Checkbox("Agent 默认 dry-run", &agentDryRun))
                app.config().agent().dryRun = agentDryRun;
            ImGui::TextDisabled("回放宏时仍需在 Recorder 面板显式勾选确认");
        }
        ImGui::Separator();
        if (ImGui::Button("应用到引擎", ImVec2(110.0f, 0.0f))) apply(app);
        ImGui::SameLine();
        if (ImGui::Button("保存 Public/config.json", ImVec2(180.0f, 0.0f))) {
            std::string error;
            if (studioSaveConfigJson(app.config(), "Public/config.json", &error)) {
                status_ = "已保存 Public/config.json";
            } else {
                status_ = "保存失败: " + error;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("重新加载", ImVec2(90.0f, 0.0f))) {
            app.config().loadDefault();
            draft_ = app.config().vision();
            studioSetCvEnabled(draft_.enableCv);
            status_ = "已重新加载配置（重启引擎后生效）";
        }
        ImGui::SameLine();
        if (ImGui::Button("重启引擎", ImVec2(90.0f, 0.0f))) {
            std::string error;
            if (studioRestartEngine(app, &error)) {
                status_ = "已请求重启引擎（后台线程执行，约数秒）";
            } else {
                status_ = "重启失败: " + error;
            }
        }
        if (!status_.empty()) {
            ImGui::PushTextWrapPos(0.0f);
            textColored(IM_COL32(150, 220, 255, 255), "%s", status_.c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::Separator();
        ImGui::TextDisabled("快捷键: F5 立即感知 | F6 截图 | F7 切换叠加层 | Esc 退出");
        ImGui::TextDisabled("全局热键: ctrl+alt+p 显示/隐藏窗口");
        ImGui::TextDisabled("配置: Public/config.txt + Public/config.json（保存后需重启生效）");
    }

private:
    void apply(StudioApp& app) {
        VisionEngine* vision = app.visionOrNull();
        std::unique_lock<std::mutex> lock(studioEngineMutex(), std::try_to_lock);
        if (!lock.owns_lock()) {
            status_ = "引擎忙（感知/动作中），稍后再应用";
            return;
        }
        app.config().vision() = draft_;
        if (vision) vision->updateConfig(draft_);
        studioSetCvEnabled(draft_.enableCv);
        status_ = "已应用到引擎配置（部分参数需重启引擎）";
        PC_LOGI("studio", "vision config applied: uia=%d ocr=%d cv=%d shot=%d fps=%.0f",
                draft_.enableUia ? 1 : 0, draft_.enableOcr ? 1 : 0, draft_.enableCv ? 1 : 0,
                draft_.agentShotWidth, draft_.captureFps);
    }

    VisionConfig draft_;
    bool loaded_ = false;
    std::string status_;
};

}  // namespace

std::unique_ptr<StudioPanels> createAgentPanel() { return std::make_unique<AgentPanel>(); }
std::unique_ptr<StudioPanels> createRecorderPanel() { return std::make_unique<RecorderPanel>(); }
std::unique_ptr<StudioPanels> createBenchmarkPanel() { return std::make_unique<BenchmarkPanel>(); }
std::unique_ptr<StudioPanels> createSettingsPanel() { return std::make_unique<SettingsPanel>(); }

}  // namespace pc
