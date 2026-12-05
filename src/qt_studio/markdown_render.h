#pragma once

#include <QColor>
#include <QString>

class QTextCursor;

namespace pc::qtstudio {

// Visual parameters for the transcript renderer. The caller owns the palette;
// this module never guesses colours from widget state.
struct MarkdownStyle {
    QColor ink;
    QColor secondary;
    QColor accent;
    QColor codeBackground;
    QColor codeText;
    QColor rule;
    QColor quoteBar;
    QString bodyFamily = QStringLiteral("Microsoft YaHei UI");
    QString monoFamily = QStringLiteral("Cascadia Mono");
    int bodyPointSize = 10;
};

// Inserts `text` (GitHub flavoured Markdown) at `cursor` and restyles only the
// blocks and spans that were just inserted: headings, code fences, inline code,
// links, quotes, list indents and table rules. Nothing outside the inserted
// range is touched, so the transcript keeps earlier styling intact.
void insertMarkdown(QTextCursor& cursor, const QString& text, const MarkdownStyle& style);

} // namespace pc::qtstudio
