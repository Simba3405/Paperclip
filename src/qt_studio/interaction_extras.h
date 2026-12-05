// paperclip/src/qt_studio/interaction_extras.h
//
// Small, dependency-free interaction pieces used by the Qt Studio shell:
//   * paper cursors (arrow / text beam) drawn in the theme ink + accent so the
//     pointer belongs to the same visual language as the rest of the UI,
//   * PromptEdit, a QPlainTextEdit that paints its own placeholder so the hint
//     can never overlap typed text and can use a dedicated muted colour.
//
// Both are deliberately free of Q_OBJECT: everything is driven by painting, so
// the app target does not need AUTOMOC.
#pragma once

#include <QCursor>
#include <QColor>
#include <QIcon>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QString>
#include <QStyledItemDelegate>

namespace pc::qtstudio {

// Arrow cursor: 2px ink outline with an accent core on a white backing so it
// stays legible over both the paper sheet and the darker desk areas.
QCursor paperArrowCursor(const QColor& ink, const QColor& accent);

// Text beam cursor: a slim accent I-beam with ink end caps.
QCursor paperTextCursor(const QColor& ink, const QColor& accent);

// Hand cursor for links / clickable rows.
QCursor paperHandCursor(const QColor& ink, const QColor& accent);

// QPlainTextEdit with an explicitly painted placeholder. The hint is drawn only
// while the document is empty, so it disappears the moment the user types and a
// template inserted later in the document never collides with it.
class PromptEdit : public QPlainTextEdit {
public:
    explicit PromptEdit(QWidget* parent = nullptr);

    void setPaperPlaceholder(const QString& text);
    QString paperPlaceholder() const { return placeholder_; }
    void setPlaceholderColor(const QColor& color);

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    QString placeholder_;
    QColor placeholderColor_{0x7A, 0x84, 0x80};
};

// Applies the paper cursors across a widget tree: text-entry widgets get the
// beam, buttons and clickable labels get the hand, everything else the arrow.
// Call once after the UI is built (and again after dynamically creating forms).
void applyPaperCursors(QWidget* root, const QColor& ink, const QColor& accent);

// Vendor colour + monogram tile, drawn locally (no bundled artwork, no network).
// Used for provider cards in settings and for the model picker rows so a model
// id is always paired with the brand it comes from.
QColor providerBrandColor(const QString& providerId);
QPixmap providerMark(const QString& providerId, const QString& label, int size);
QIcon providerMarkIcon(const QString& providerId, const QString& label, int size);

// Row painter for model pickers: mark, model id, and a right-aligned muted
// provider name (Qt::UserRole + 2), with a paper selection wash instead of the
// platform highlight.
class ModelPickerDelegate : public QStyledItemDelegate {
public:
    explicit ModelPickerDelegate(const QColor& ink, const QColor& accent, const QColor& wash,
                                 QObject* parent = nullptr);

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override;
    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override;

private:
    QColor ink_;
    QColor accent_;
    QColor wash_;
};

}  // namespace pc::qtstudio
