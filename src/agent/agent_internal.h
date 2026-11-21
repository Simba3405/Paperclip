// paperclip/src/agent/agent_internal.h
// Private helpers shared by the agent translation units (not a public header).
//
// Two concepts live here:
//   1. Focus region: a sub-agent is told "your observation area is x,y,w,h" via a
//      `[focus region=...; model=...]` marker appended to its goal. The loop parses
//      that marker once and stores the region per-thread, so <see>/<describe>/
//      <watch>/<vlm>/<find> default to the agent's own slice of the screen.
//   2. Active container: the process keeps a pointer to the most recently created
//      AgentContainer so generic tools (<team/>, <wait name=.../>) can reach the
//      agent roster without changing the frozen AgentRuntime API.
#pragma once

#include <string>

#include "paperclip/vision/image.h"

namespace pc {

class AgentContainer;

// ---- focus region (per worker thread) ----
void setThreadFocusRegion(const RectI& region);
RectI threadFocusRegion();

// Serialise / parse the goal marker: "[focus region=x,y,w,h; model=recon]".
std::string focusMarker(const RectI& region, const std::string& modelTask);
// Returns true when a marker was found; `cleanGoal` gets the goal without it.
bool parseFocusMarker(const std::string& goal, RectI* region, std::string* modelTask,
                      std::string* cleanGoal);

// ---- active container registry ----
void registerActiveContainer(AgentContainer* container);
void unregisterActiveContainer(AgentContainer* container);
AgentContainer* activeContainer();

// ---- <ask_vision> intent classification (exposed for unit tests) ----
// Deterministic keyword classification: no model call, no vision engine needed.
enum class VisionIntent {
    Unknown = 0,
    Captcha,   // 验证码 / captcha / 识别码 ...
    Text,      // 读文字 / 写着 / 标题 / 按钮上 ...
    Presence,  // 有没有 / 是否 / 出现 / 找到 / 在不在
    Scene,     // 什么画面 / 颜色 / 图标 / 敌人 / 血条 / 场景
};
const char* visionIntentName(VisionIntent intent);
VisionIntent classifyVisionIntent(const std::string& query);

}  // namespace pc
