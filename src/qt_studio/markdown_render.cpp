#include "markdown_render.h"

#include <QFont>
#include <QFontInfo>
#include <QSet>
#include <QTextBlock>
#include <QTextBlockFormat>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextFormat>
#include <QTextFragment>

namespace pc::qtstudio {
namespace {

QFont bodyFont(const MarkdownStyle& style, qreal pointSize) {
    QFont font(style.bodyFamily);
    font.setPointSizeF(pointSize);
    font.setStyleStrategy(QFont::PreferAntialias);
    return font;
}

QFont monoFont(const MarkdownStyle& style, qreal pointSize) {
    QFont font(style.monoFamily);
    if (!QFontInfo(font).family().compare(style.monoFamily, Qt::CaseInsensitive))
        font.setFamily(style.monoFamily);
    font.setPointSizeF(pointSize);
    font.setStyleHint(QFont::Monospace);
    font.setFixedPitch(true);
    return font;
}

bool blockIsFence(const QTextBlock& block) {
    return block.blockFormat().hasProperty(QTextFormat::BlockCodeFence);
}

// Collects the inner text of every backtick code span. Qt's importer marks most
// spans with a fixed-pitch format, but not all dialects/paths do, so the renderer
// styles these exact strings itself instead of trusting the marker.
QSet<QString> inlineCodeSpans(const QString& text) {
    QSet<QString> spans;
    int index = 0;
    while (index < text.size()) {
        if (text.at(index) != QLatin1Char('`')) {
            ++index;
            continue;
        }
        int openEnd = index;
        while (openEnd < text.size() && text.at(openEnd) == QLatin1Char('`')) ++openEnd;
        const int ticks = openEnd - index;
        int scan = openEnd;
        int closeStart = -1;
        while (scan < text.size()) {
            if (text.at(scan) != QLatin1Char('`')) {
                ++scan;
                continue;
            }
            int runEnd = scan;
            while (runEnd < text.size() && text.at(runEnd) == QLatin1Char('`')) ++runEnd;
            if (runEnd - scan == ticks) {
                closeStart = scan;
                break;
            }
            scan = runEnd;
        }
        if (closeStart < 0) {
            index = openEnd;
            continue;
        }
        const QString span = text.mid(openEnd, closeStart - openEnd).trimmed();
        if (!span.isEmpty() && !span.contains(QLatin1Char('\n'))) spans.insert(span);
        index = closeStart + ticks;
    }
    return spans;
}

int blockQuoteLevel(const QTextBlock& block) {
    return block.blockFormat().intProperty(QTextFormat::BlockQuoteLevel);
}

void styleBlock(const QTextBlock& block, const MarkdownStyle& style, bool lastOfFence, bool firstOfFence) {
    QTextBlockFormat format = block.blockFormat();
    const int heading = format.headingLevel();
    const bool fence = blockIsFence(block);
    const bool quote = blockQuoteLevel(block) > 0;
    const bool list = block.textList() != nullptr;

    if (heading > 0) {
        const qreal size = heading == 1 ? style.bodyPointSize + 6.0
                          : heading == 2 ? style.bodyPointSize + 3.0
                                         : style.bodyPointSize + 1.0;
        QTextCharFormat patch;
        QFont font = bodyFont(style, size);
        font.setWeight(QFont::DemiBold);
        patch.setFont(font);
        patch.setForeground(style.ink);
        format.setTopMargin(heading == 1 ? 14 : 11);
        format.setBottomMargin(5);
        format.setLineHeight(128, QTextBlockFormat::ProportionalHeight);
        QTextCursor cursor(block);
        cursor.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
        cursor.mergeCharFormat(patch);
    } else if (fence) {
        QTextCharFormat patch;
        patch.setFont(monoFont(style, style.bodyPointSize - 0.5));
        patch.setForeground(style.codeText);
        format.setBackground(style.codeBackground);
        format.setLeftMargin(14);
        format.setRightMargin(14);
        format.setTopMargin(firstOfFence ? 8 : 1);
        format.setBottomMargin(lastOfFence ? 8 : 1);
        format.setLineHeight(118, QTextBlockFormat::ProportionalHeight);
        QTextCursor cursor(block);
        cursor.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
        cursor.mergeCharFormat(patch);
    } else if (quote) {
        QTextCharFormat patch;
        patch.setForeground(style.secondary);
        QColor band = style.quoteBar;
        band.setAlpha(28);
        format.setBackground(band);
        format.setLeftMargin(16 + 10 * blockQuoteLevel(block));
        format.setTopMargin(3);
        format.setBottomMargin(3);
        format.setLineHeight(140, QTextBlockFormat::ProportionalHeight);
        QTextCursor cursor(block);
        cursor.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
        cursor.mergeCharFormat(patch);
    } else {
        format.setTopMargin(2);
        format.setBottomMargin(3);
        format.setLineHeight(146, QTextBlockFormat::ProportionalHeight);
        if (list) format.setLeftMargin(qMax<qreal>(format.leftMargin(), 18));
    }

    QTextCursor blockCursor(block);
    blockCursor.setBlockFormat(format);
}

} // namespace

void insertMarkdown(QTextCursor& cursor, const QString& text, const MarkdownStyle& style) {
    QTextDocument* document = cursor.document();
    if (document == nullptr || text.isEmpty()) return;
    QTextCharFormat base;
    base.setForeground(style.ink);
    base.setFont(bodyFont(style, style.bodyPointSize));
    cursor.setCharFormat(base);
    const int insertPos = cursor.position();
    cursor.insertMarkdown(text,
                          QTextDocument::MarkdownFeatures(QTextDocument::MarkdownDialectGitHub) |
                              QTextDocument::MarkdownNoHTML);
    const int endPos = cursor.position();
    if (endPos <= insertPos) return;

    const QSet<QString> codeSpans = inlineCodeSpans(text);

    // Inline spans: inline code and links.
    QTextBlock first = document->findBlock(insertPos);
    if (!first.isValid()) first = document->begin();
    QVector<int> blockPositions;
    for (QTextBlock block = first; block.isValid() && block.position() <= endPos; block = block.next())
        blockPositions.append(block.position());
    for (int i = 0; i < blockPositions.size(); ++i) {
        QTextBlock block = document->findBlock(blockPositions.at(i));
        if (!block.isValid()) continue;
        for (auto it = block.begin(); !it.atEnd(); ++it) {
            const QTextFragment fragment = it.fragment();
            if (!fragment.isValid() || fragment.length() <= 0) continue;
            const QTextCharFormat format = fragment.charFormat();
            QTextCharFormat patch;
            bool patchIt = false;
            if (format.fontFixedPitch() || format.font().fixedPitch() ||
                codeSpans.contains(fragment.text()) ||
                (format.hasProperty(QTextFormat::FontFamilies) &&
                 format.property(QTextFormat::FontFamilies).toStringList().contains(style.monoFamily))) {
                patch.setFont(monoFont(style, style.bodyPointSize - 0.5));
                patch.setForeground(style.codeText);
                patch.setBackground(style.codeBackground);
                patchIt = true;
            } else if (format.isAnchor()) {
                patch.setForeground(style.accent);
                patch.setFontUnderline(false);
                patchIt = true;
            }
            if (!patchIt) continue;
            QTextCursor span(block);
            span.setPosition(fragment.position());
            span.setPosition(fragment.position() + fragment.length(), QTextCursor::KeepAnchor);
            span.mergeCharFormat(patch);
        }
    }

    // Block pass: headings, fenced code, quotes, list indents.
    QVector<QTextBlock> blocks;
    for (int position : blockPositions) {
        QTextBlock block = document->findBlock(position);
        if (block.isValid()) blocks.append(block);
    }
    for (int i = 0; i < blocks.size(); ++i) {
        const QTextBlock& block = blocks.at(i);
        const bool fence = blockIsFence(block);
        const bool firstFence = fence && (i == 0 || !blockIsFence(blocks.at(i - 1)));
        const bool lastFence = fence && (i + 1 >= blocks.size() || !blockIsFence(blocks.at(i + 1)));
        styleBlock(block, style, lastFence, firstFence);
    }
}

} // namespace pc::qtstudio
