// paperclip/src/qt_studio/settings_panel.h
// Independent Qt Widgets settings panels for the Qt Studio front end.
//
// Migrated from the ImGui Studio settings pages (src/studio/studio_settings.cpp):
//   * ProviderSettingsPanel - providers / API keys / base URLs / model lists,
//     custom providers, built-in templates and local providers;
//   * TierRoutingPanel     - planner / chat / coding / vision / recon / fighter /
//     synth route table plus "auto assign by configured key";
//   * BasicSettingsPanel   - appearance, browser automation, permissions,
//     web-search provider, local vision preset.
//
// Persistence goes through the existing agent-core backend:
//   pc::Config + pc::ConfigStore (Public/config.json, atomic write, forward
//   compatible passthrough of unknown top-level keys).
//
// Safety contract (task-7):
//   * Never display or log an existing API key in plain text. Key fields start
//     empty with a "leave blank to keep current" placeholder; a separate
//     checkbox clears a stored key. Failed writes report the config path only.
//   * Never call a provider endpoint from these panels (no "test connection").
//     The legacy Studio test button is intentionally not migrated; use
//     `paperclip.exe --models` for a real connectivity probe.
//   * Saving rewrites the whole v2 document through ConfigStore exactly like the
//     legacy Studio backend; unknown top-level JSON keys are preserved.
//
// Integration contract for the Lead (this task does not edit CMake/main):
//   * add src/qt_studio/settings_panel.cpp to the paperclip_qt_studio target;
//   * link the target with pc_agent (ConfigStore lives there) and Qt6::Widgets;
//   * then `auto* panel = new pc::SettingsPanel(this);` and place it in a window,
//     tab or dialog. The panel owns its own Config/ConfigStore instance; call
//     reload() to re-read Public/config.json and saveAll() to persist.
//
// No Q_OBJECT is used (the Qt Studio app is built without AUTOMOC): all signals
// are connected with lambdas and status updates use std::function callbacks.
#pragma once

#include <QString>
#include <QWidget>

#include <functional>
#include <memory>
#include <string>

#include "paperclip/agent/settings.h"
#include "paperclip/core/config.h"

namespace pc {

// Shared Config/ConfigStore pair used by the settings panels. The panels never
// own it; SettingsPanel creates one internally, and advanced integration can
// create its own to place the three panels independently in different pages.
class SettingsContext {
public:
    using StatusCallback = std::function<void(const QString& message, bool isError)>;

    explicit SettingsContext(const std::string& configPath = "Public/config.json");
    ~SettingsContext();

    SettingsContext(const SettingsContext&) = delete;
    SettingsContext& operator=(const SettingsContext&) = delete;

    // Load config.txt + config.json only (ConfigStore::load(false)): the
    // PC_PROVIDER_*/PC_TIER_*/PC_BROWSER_*/PC_WEB_SEARCH_* environment layer is
    // deliberately skipped so environment-only secrets are never shown as stored
    // values and never written back to config.json.
    bool load();
    // Atomically write Public/config.json through ConfigStore::save().
    bool save();

    Config& config() { return config_; }
    const Config& config() const { return config_; }
    ConfigStore& store() { return store_; }
    const ConfigStore& store() const { return store_; }

    // Resolved absolute-ish path shown in status messages (never contains secrets).
    std::string configPath() const;
    std::string lastError() const;

    void setStatusCallback(StatusCallback callback);
    void notify(const QString& message, bool isError = false) const;

private:
    Config config_;
    ConfigStore store_;
    StatusCallback status_;
};

// ---------------------------------------------------------------------------
// Provider / API management
// ---------------------------------------------------------------------------
class ProviderSettingsPanel : public QWidget {
public:
    explicit ProviderSettingsPanel(SettingsContext& context, QWidget* parent = nullptr);
    ~ProviderSettingsPanel() override;

    // Refresh every widget from SettingsContext::config() (no disk access).
    void reload();
    // Push widget values into the Config (no disk write).
    bool apply();
    // apply() + ConfigStore::save() + reload().
    bool save();
    QString lastError() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// Tier routing
// ---------------------------------------------------------------------------
class TierRoutingPanel : public QWidget {
public:
    explicit TierRoutingPanel(SettingsContext& context, QWidget* parent = nullptr);
    ~TierRoutingPanel() override;

    void reload();
    bool apply();
    bool save();
    QString lastError() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// Basic settings (appearance / browser / permissions / web search / local vision)
// ---------------------------------------------------------------------------
class BasicSettingsPanel : public QWidget {
public:
    explicit BasicSettingsPanel(SettingsContext& context, QWidget* parent = nullptr);
    ~BasicSettingsPanel() override;

    void reload();
    bool apply();
    bool save();
    QString lastError() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// Convenience container: tabs for the three panels above.
// ---------------------------------------------------------------------------
class SettingsPanel : public QWidget {
public:
    explicit SettingsPanel(QWidget* parent = nullptr);
    // configPath defaults to "Public/config.json". The file may not exist yet;
    // the first save creates it atomically.
    explicit SettingsPanel(const QString& configPath, QWidget* parent = nullptr);
    ~SettingsPanel() override;

    // Re-read config.txt/config.json from disk and refresh every page.
    bool reload();
    // Apply every visible field and write Public/config.json once.
    bool saveAll();
    QString lastError() const;
    QString configPath() const;

    SettingsContext& context();
    const SettingsContext& context() const;

    ProviderSettingsPanel* providerPanel() const;
    TierRoutingPanel* tierPanel() const;
    BasicSettingsPanel* basicPanel() const;

    // Optional external status sink (the built-in status bar is always updated).
    void setStatusCallback(SettingsContext::StatusCallback callback);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pc
