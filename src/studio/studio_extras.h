// paperclip/src/studio/studio_extras.h
// Declarations for the "second UI round" modules: full settings panel, plugins
// panel, floating HUD (second top-most Win32 window) and the tool-details pane.
#pragma once

#include <memory>
#include <string>

#include "paperclip/studio/app.h"

namespace pc {

// Settings tab (providers / API keys / tiers / local vision model / hot reload)
std::unique_ptr<StudioPanels> createStudioSettingsPanel();
// Plugins tab (manifest list, enable toggles, install/reload, skills preview)
std::unique_ptr<StudioPanels> createPluginsPanel();
// Tool details tab (right side): current execution + last tool card payloads
std::unique_ptr<StudioPanels> createDetailsPanel();

// Full-window settings modal (Ctrl+,): left categories / right detail.
void studioOpenSettingsModal(int tab = -1);
bool studioSettingsModalOpen();
void studioCloseSettingsModal();
void studioDrawSettingsModal(StudioApp& app);
// Plugin manager content (reused by the modal "plugins" category).
void studioDrawPluginsContent(StudioApp& app);
// Realtime Activity stream content (also embedded in the collapsed Vision panel).
void studioDrawActivityContent(StudioApp& app);
// Scan plugins (if needed) and register their tools into the shared registry.
// agent-core: call after builtins are registered, before AgentRuntime/Container.
void studioPluginsRegisterTools(class ToolRegistry& tools, class VisionEngine* vision);

// Floating HUD: a second top-most Win32 window drawn with its own ImGui context.
bool studioHudInit(void* ownerHwnd);
void studioHudShutdown();
// Called once per frame from the main loop. Shows/hides based on foreground or
// the forced env (PC_STUDIO_HUD=1 for the probe screenshot).
void studioHudTick();
bool studioHudIsOpen();
void studioHudSetVisible(bool visible);
void studioHudRequestAutoHide(bool autoHide);

}  // namespace pc
