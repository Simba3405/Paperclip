// paperclip/include/paperclip/agent/settings.h
// Settings backend for the Studio settings panel: load / edit / save the v2 config
// (providers, tier bindings, vision options) while keeping config.txt compatible.
//
// Typical Studio flow:
//   Config cfg; ConfigStore store(cfg); store.load();
//   cfg.setProvider(...); cfg.setTier("planner", "deepseek", "deepseek-chat");
//   store.save();          // atomically writes Public/config.json
//   store.reload();        // re-read files + env overrides
#pragma once

#include <string>

#include "paperclip/core/config.h"

namespace pc {

class ConfigStore {
public:
    // jsonPath is where save() writes ("Public/config.json" by default). The
    // matching .txt (same basename) is loaded first for v1 compatibility.
    explicit ConfigStore(Config& config, const std::string& jsonPath = "Public/config.json");

    // Load config.txt (legacy) -> config.json (v2) -> environment overrides.
    // Returns true when any source contained something usable.
    //
    // applyEnvironmentOverrides=false skips the PC_PROVIDER_*/PC_TIER_*/
    // PC_BROWSER_*/PC_WEB_SEARCH_* environment layer. Settings UIs must pass
    // false: they edit the file-backed document and save it back, so an
    // environment-only key must never be displayed as if it were stored, nor be
    // persisted into config.json. The default keeps the CLI/runtime behaviour.
    bool load(bool applyEnvironmentOverrides = true);

    // Atomically write the v2 JSON document (providers/tiers/vision/agent/studio/
    // routes/options + legacy models). Returns false + lastError() on failure.
    bool save() const;

    // Replace the live config with `next` (env overrides re-applied) and save it.
    bool apply(const Config& next);

    // Reload from disk (discarding unsaved edits). The flag has the same meaning
    // as load(): settings UIs pass false so environment-only values stay out.
    bool reload(bool applyEnvironmentOverrides = true);

    // Serialize the current config as the v2 JSON document (for previews/tests).
    std::string exportJson() const;

    const std::string& path() const { return path_; }
    const std::string& textPath() const { return textPath_; }
    const std::string& lastError() const { return lastError_; }

    // Resolve a possibly relative config path: cwd first, then the exe directory.
    static std::string resolvePath(const std::string& relative);

private:
    Config& config_;
    std::string path_;
    std::string textPath_;
    mutable std::string lastError_;
    // Unknown top-level JSON keys from the last load: re-emitted by save() so older
    // Paperclip builds (or Studio panels we do not know about yet) keep their data.
    mutable std::string passthroughJson_;
};

}  // namespace pc
