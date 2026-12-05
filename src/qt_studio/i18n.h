// paperclip/src/qt_studio/i18n.h
//
// Minimal in-process localisation for the Qt Studio. The product must read like a
// commercial desktop application, so every user-facing surface has a Chinese and an
// English wording and the user can switch at runtime from Settings.
//
// Usage:
//     label->setText(pc::qtstudio::tr("设置", "Settings"));
//     label->setText(pc::qtstudio::tr(PC_TR("设置", "Settings")));
//
// Strings are inline UTF-8 literals so a missing translation never breaks the build;
// `scripts/check_i18n.ps1` (optional) can list call sites whose English text is empty.
#pragma once

#include <QString>
#include <QStringList>

namespace pc::qtstudio {

enum class Lang { Zh, En };

// Process-wide language. Defaults to the persisted configuration value, or Zh.
Lang lang();
void setLang(Lang value);
// Reads Public/config.txt `option ui_language zh|en` into the process-wide language.
// Call once during start-up, before any panel builds its widgets. Unknown or missing
// values keep the current language (Zh by default).
void loadFromConfig();
// Persisted preference ("zh" / "en") — writes Public/config.txt `option ui_language`.
QString langConfigValue();
void persistLang(Lang value);

// Chinese/English pair. When the current language is En the English text is used and,
// if it is empty, the Chinese text is kept so nothing ever renders blank.
QString tr(const char* zh, const char* en);

// QString overload for strings that are built at runtime.
QString trs(const QString& zh, const QString& en);

// Everything the locale file can spell, so Settings can offer a stable list.
struct LangOption {
    Lang lang;
    QString label;      // shown in the picker, e.g. "简体中文" / "English"
    QString configKey;  // persisted token, e.g. "zh" / "en"
};
QStringList langOptionLabels();
Lang langFromLabelOrKey(const QString& value);

}  // namespace pc::qtstudio
