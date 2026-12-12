// paperclip/src/qt_studio/interaction_extras.cpp
#include "interaction_extras.h"

#include <QAbstractTextDocumentLayout>
#include <QComboBox>
#include <QFont>
#include <QFontMetrics>
#include <QFontMetricsF>
#include <QIcon>
#include <QLineEdit>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPushButton>
#include <QSplitter>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QTextBrowser>
#include <QTextCursor>
#include <QTextDocument>
#include <QToolButton>

namespace pc::qtstudio {
namespace {

QPixmap canvas(const QSize& size, qreal dpr) {
    QPixmap pix(size * dpr);
    pix.setDevicePixelRatio(dpr);
    pix.fill(Qt::transparent);
    return pix;
}

}  // namespace

QCursor paperArrowCursor(const QColor& ink, const QColor& accent) {
    const qreal dpr = 1.0;
    QPixmap pix = canvas(QSize(22, 22), dpr);
    QPainter p(&pix);
    p.setRenderHint(QPainter::Antialiasing);
    QPainterPath arrow;
    arrow.moveTo(2.6, 1.8);
    arrow.lineTo(2.6, 17.4);
    arrow.lineTo(7.0, 13.3);
    arrow.lineTo(9.9, 19.6);
    arrow.lineTo(12.6, 18.4);
    arrow.lineTo(9.7, 12.2);
    arrow.lineTo(15.4, 12.0);
    arrow.closeSubpath();
    // White backing keeps the pointer readable over paper and over the desk.
    p.setPen(QPen(QColor(255, 255, 255, 230), 3.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    p.drawPath(arrow);
    p.setPen(QPen(ink, 1.35, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(QColor(255, 255, 255, 245));
    p.drawPath(arrow);
    // A short accent stroke inside the body ties the pointer to the theme.
    p.setPen(QPen(accent, 1.0, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(QPointF(5.0, 4.6), QPointF(5.0, 9.4));
    p.end();
    return QCursor(pix, 2, 2);
}

QCursor paperTextCursor(const QColor& ink, const QColor& accent) {
    QPixmap pix = canvas(QSize(16, 24), 1.0);
    QPainter p(&pix);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(QPen(accent, 1.5, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(QPointF(8.0, 5.0), QPointF(8.0, 19.0));
    p.setPen(QPen(ink, 1.4, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(QPointF(4.6, 4.2), QPointF(11.4, 4.2));
    p.drawLine(QPointF(4.6, 19.8), QPointF(11.4, 19.8));
    p.drawLine(QPointF(8.0, 4.2), QPointF(8.0, 5.6));
    p.drawLine(QPointF(8.0, 18.4), QPointF(8.0, 19.8));
    p.end();
    return QCursor(pix, 8, 12);
}

QCursor paperHandCursor(const QColor& ink, const QColor& accent) {
    QPixmap pix = canvas(QSize(20, 20), 1.0);
    QPainter p(&pix);
    p.setRenderHint(QPainter::Antialiasing);
    QPainterPath hand;
    hand.moveTo(6.0, 17.2);
    hand.cubicTo(3.2, 14.2, 2.6, 11.4, 4.4, 10.0);
    hand.cubicTo(5.6, 9.0, 7.0, 9.6, 7.6, 11.0);
    hand.lineTo(7.6, 4.6);
    hand.cubicTo(7.6, 3.2, 9.8, 3.2, 9.8, 4.6);
    hand.lineTo(9.8, 8.6);
    hand.cubicTo(10.2, 7.8, 12.0, 8.0, 12.0, 9.2);
    hand.lineTo(12.0, 9.8);
    hand.cubicTo(12.6, 9.2, 14.2, 9.6, 14.2, 10.8);
    hand.lineTo(14.2, 11.6);
    hand.cubicTo(15.0, 11.2, 16.2, 11.8, 16.2, 13.0);
    hand.lineTo(16.2, 14.4);
    hand.cubicTo(16.2, 16.6, 14.8, 18.0, 13.6, 18.4);
    p.setPen(QPen(QColor(255, 255, 255, 220), 3.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    p.drawPath(hand);
    p.setPen(QPen(ink, 1.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(QColor(255, 255, 255, 235));
    p.drawPath(hand);
    p.setPen(QPen(accent, 1.0, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(QPointF(5.6, 12.6), QPointF(7.0, 13.6));
    p.end();
    return QCursor(pix, 7, 4);
}

PromptEdit::PromptEdit(QWidget* parent) : QPlainTextEdit(parent) {
    setFrameShape(QFrame::NoFrame);
}

void PromptEdit::setPaperPlaceholder(const QString& text) {
    placeholder_ = text;
    setPlaceholderText(QString());  // never let Qt draw a second copy
    viewport()->update();
}

void PromptEdit::setPlaceholderColor(const QColor& color) {
    placeholderColor_ = color;
    viewport()->update();
}

void PromptEdit::paintEvent(QPaintEvent* event) {
    QPlainTextEdit::paintEvent(event);
    if (placeholder_.isEmpty() || !document() || !document()->isEmpty()) return;
    QPainter painter(viewport());
    painter.setRenderHint(QPainter::TextAntialiasing);
    QFont hintFont = document()->defaultFont();
    painter.setFont(hintFont);
    painter.setPen(placeholderColor_);
    QRect anchor = cursorRect(QTextCursor(document()));
    const QFontMetricsF metrics(hintFont);
    const qreal available = viewport()->width() - anchor.left() - 4.0;
    if (available <= 8.0) return;
    const QString elided = metrics.elidedText(placeholder_, Qt::ElideRight, available);
    painter.drawText(QPointF(anchor.left() + 1.0, anchor.top() + metrics.ascent()),
                     elided);
}

void applyPaperCursors(QWidget* root, const QColor& ink, const QColor& accent) {
    if (!root) return;
    const QCursor arrow = paperArrowCursor(ink, accent);
    const QCursor beam = paperTextCursor(ink, accent);
    const QCursor hand = paperHandCursor(ink, accent);
    root->setCursor(arrow);
    const auto widgets = root->findChildren<QWidget*>();
    for (QWidget* widget : widgets) {
        if (!widget) continue;
        if (auto* edit = qobject_cast<QLineEdit*>(widget)) {
            if (edit->isReadOnly()) {
                edit->setCursor(arrow);
            } else {
                edit->setCursor(beam);
            }
            continue;
        }
        if (auto* plain = qobject_cast<QPlainTextEdit*>(widget)) {
            if (plain->isReadOnly()) {
                plain->setCursor(arrow);
                plain->viewport()->setCursor(arrow);
            } else {
                plain->setCursor(beam);
                plain->viewport()->setCursor(beam);
            }
            continue;
        }
        if (qobject_cast<QPushButton*>(widget) || qobject_cast<QToolButton*>(widget) ||
            qobject_cast<QComboBox*>(widget)) {
            widget->setCursor(hand);
            continue;
        }
        if (auto* handle = qobject_cast<QSplitterHandle*>(widget)) {
            const QSplitter* splitter = handle->splitter();
            handle->setCursor(splitter && splitter->orientation() == Qt::Vertical ? Qt::SplitVCursor
                                                                                  : Qt::SplitHCursor);
            continue;
        }
        if (auto* browser = qobject_cast<QTextBrowser*>(widget)) {
            browser->setCursor(arrow);
            browser->viewport()->setCursor(arrow);
            continue;
        }
        widget->setCursor(arrow);
    }
}

QColor providerBrandColor(const QString& providerId) {
    const QString key = providerId.toLower();
    const struct {
        const char* needle;
        const char* color;
    } brands[] = {
        {"deepseek", "#4D6BFE"}, {"openai", "#10A37F"}, {"anthropic", "#D97757"},
        {"claude", "#D97757"},   {"zhipu", "#4B5BD6"},  {"bigmodel", "#4B5BD6"},
        {"qwen", "#615CED"},     {"dashscope", "#615CED"}, {"gemini", "#4285F4"},
        {"google", "#4285F4"},   {"openrouter", "#6467F2"}, {"moonshot", "#111827"},
        {"kimi", "#111827"},     {"ollama", "#1F2937"},  {"local", "#6B7280"},
    };
    for (const auto& brand : brands)
        if (key.contains(QLatin1String(brand.needle))) return QColor(QLatin1String(brand.color));
    return QColor(QStringLiteral("#5B6472"));
}

QPixmap providerMark(const QString& providerId, const QString& label, int size) {
    QPixmap pixmap(size, size);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(Qt::NoPen);
    painter.setBrush(providerBrandColor(providerId));
    painter.drawRoundedRect(QRectF(0, 0, size, size), size * 0.28, size * 0.28);
    QString initial = label.trimmed();
    if (initial.isEmpty()) initial = providerId.trimmed();
    initial = initial.left(1).toUpper();
    QFont font = painter.font();
    font.setPointSizeF(size * 0.46);
    font.setBold(true);
    painter.setFont(font);
    painter.setPen(QColor(QStringLiteral("#FFFFFF")));
    painter.drawText(QRectF(0, 0, size, size), Qt::AlignCenter, initial);
    return pixmap;
}

QIcon providerMarkIcon(const QString& providerId, const QString& label, int size) {
    return QIcon(providerMark(providerId, label, size));
}

ModelPickerDelegate::ModelPickerDelegate(const QColor& ink, const QColor& accent, const QColor& wash,
                                         QObject* parent)
    : QStyledItemDelegate(parent), ink_(ink), accent_(accent), wash_(wash) {}

QSize ModelPickerDelegate::sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const {
    QSize size = QStyledItemDelegate::sizeHint(option, index);
    size.setHeight(qMax(size.height() + 12, 28));
    return size;
}

void ModelPickerDelegate::paint(QPainter* painter, const QStyleOptionViewItem& option,
                                const QModelIndex& index) const {
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    const QRect rect = option.rect.adjusted(2, 1, -2, -1);
    const bool selected = (option.state & QStyle::State_Selected) != 0;
    const bool hovered = (option.state & QStyle::State_MouseOver) != 0;
    if (selected || hovered) {
        QColor wash = accent_;
        wash.setAlphaF(selected ? 0.14 : 0.07);
        painter->setPen(Qt::NoPen);
        painter->setBrush(wash);
        painter->drawRoundedRect(rect, 6, 6);
    }
    const int markSize = 16;
    const QRect markRect(rect.left() + 6, rect.center().y() - markSize / 2 + 1, markSize, markSize);
    const QIcon icon = qvariant_cast<QIcon>(index.data(Qt::DecorationRole));
    if (!icon.isNull()) icon.paint(painter, markRect, Qt::AlignCenter, selected ? QIcon::Selected : QIcon::Normal);
    QFont font = option.font;
    font.setPointSizeF(option.font.pointSizeF() * 0.95);
    painter->setFont(font);
    const QString detail = index.data(Qt::UserRole + 2).toString();
    QFont small = option.font;
    small.setPointSizeF(option.font.pointSizeF() * 0.82);
    const int detailWidth = detail.isEmpty() ? 0 : QFontMetrics(small).horizontalAdvance(detail) + 10;
    const int textLeft = markRect.right() + 8;
    const QRect textRect(textLeft, rect.top(), qMax(24, rect.right() - textLeft - detailWidth - 4), rect.height());
    painter->setPen(selected ? accent_ : ink_);
    const QString text = QFontMetrics(font).elidedText(index.data(Qt::DisplayRole).toString(), Qt::ElideRight,
                                                       textRect.width());
    painter->drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft, text);
    if (!detail.isEmpty()) {
        painter->setFont(small);
        painter->setPen(QColor(ink_.red(), ink_.green(), ink_.blue(), 155));
        painter->drawText(QRect(textRect.right() + 4, rect.top(), detailWidth, rect.height()),
                          Qt::AlignVCenter | Qt::AlignRight, detail);
    }
    painter->restore();
}

}  // namespace pc::qtstudio
