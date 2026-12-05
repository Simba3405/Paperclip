// paperclip/src/qt_studio/i18n.cpp
//
// See i18n.h. Kept deliberately small: a process-wide enum, the persisted token in
// Public/config.txt (`option ui_language zh|en`), and the tr() pair lookup.
#include "i18n.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QTextStream>

namespace pc::qtstudio {
namespace {

Lang g_lang = Lang::Zh;

QString configPath() {
    // Studio runs from <root>/paperclip_qt_studio.exe with Public/config.txt beside it;
    // fall back to the working directory for build-tree runs.
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates{
        appDir + QStringLiteral("/Public/config.txt"),
        QFileInfo(QStringLiteral("Public/config.txt")).absoluteFilePath(),
    };
    for (const QString& path : candidates) {
        if (QFileInfo::exists(path)) return path;
    }
    return candidates.front();
}

}  // namespace

Lang lang() { return g_lang; }

void setLang(Lang value) { g_lang = value; }

void loadFromConfig() {
    QFile in(configPath());
    if (!in.open(QIODevice::ReadOnly | QIODevice::Text)) return;
    QTextStream stream(&in);
    stream.setEncoding(QStringConverter::Utf8);
    while (!stream.atEnd()) {
        const QString line = stream.readLine().trimmed();
        // Accept both `option ui_language en` and `option ui_language=en`.
        if (!line.startsWith(QStringLiteral("option")) &&
            !line.startsWith(QStringLiteral("ui_language"))) {
            continue;
        }
        const int at = line.indexOf(QStringLiteral("ui_language"));
        if (at < 0) continue;
        const QString rest = line.mid(at + int(QStringLiteral("ui_language").size()))
                                 .trimmed();
        if (rest.isEmpty()) continue;
        // Tolerate `ui_language = en` / `ui_language: en` spellings.
        g_lang = langFromLabelOrKey(rest.startsWith(QLatin1Char('=')) ||
                                            rest.startsWith(QLatin1Char(':'))
                                        ? rest.mid(1).trimmed()
                                        : rest);
        return;
    }
}

QString langConfigValue() { return g_lang == Lang::En ? QStringLiteral("en") : QStringLiteral("zh"); }

void persistLang(Lang value) {
    g_lang = value;
    const QString path = configPath();
    QStringList lines;
    bool seen = false;
    QFile in(path);
    if (in.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QTextStream stream(&in);
        stream.setEncoding(QStringConverter::Utf8);
        while (!stream.atEnd()) {
            QString line = stream.readLine();
            if (line.trimmed().startsWith(QStringLiteral("option ui_language"))) {
                if (seen) continue;
                line = QStringLiteral("option ui_language ") + langConfigValue();
                seen = true;
            }
            lines.push_back(line);
        }
        in.close();
    }
    if (!seen) lines.push_back(QStringLiteral("option ui_language ") + langConfigValue());
    QFile out(path);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) return;
    QTextStream stream(&out);
    stream.setEncoding(QStringConverter::Utf8);
    for (const QString& line : lines) stream << line << '\n';
}

QString tr(const char* zh, const char* en) {
    if (g_lang == Lang::En && en != nullptr && en[0] != '\0') return QString::fromUtf8(en);
    return QString::fromUtf8(zh == nullptr ? "" : zh);
}

QString trs(const QString& zh, const QString& en) {
    if (g_lang == Lang::En && !en.isEmpty()) return en;
    return zh;
}

QStringList langOptionLabels() {
    return {QStringLiteral("简体中文"), QStringLiteral("English")};
}

Lang langFromLabelOrKey(const QString& value) {
    const QString token = value.trimmed().toLower();
    if (token == QStringLiteral("en") || token == QStringLiteral("english") ||
        token == QStringLiteral("英文") || token.startsWith(QStringLiteral("en-"))) {
        return Lang::En;
    }
    return Lang::Zh;
}

}  // namespace pc::qtstudio
