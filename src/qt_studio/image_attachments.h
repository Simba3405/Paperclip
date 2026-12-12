// paperclip/src/qt_studio/image_attachments.h
//
// Image attachment strip for the Qt Studio composer.
//
// Scope
// -----
//   * Local files and raw byte payloads are PNG / JPEG only. Drag/drop
//     pre-filters local paths by suffix, then the bytes are content-sniffed with
//     QImageReader and only PNG/JPEG is decoded. Non-file URLs are ignored and
//     never opened; only file:// paths reach QFile, so this component makes no
//     HTTP request of its own. A clipboard QImage is already decoded by Qt; it
//     is accepted as pixels and re-encoded, with the same pixel bound.
//   * In-memory only: no QSettings, no temp files, no upload, no logging and no
//     persistence of any kind.
//   * Bounded decode: the compressed source size and the source pixel count are
//     checked before/while decoding; the long edge is scaled to maxEdge and the
//     decoded image is re-encoded as PNG (when it has transparency) or as the
//     smaller of PNG / JPEG.
//   * The transport payload is ImageAttachment::data + mimeType. Only a
//     basename (or a neutral "Pasted N" / "Dropped N" label) is retained; a
//     local path is never stored in the payload.
//
// Integration (Lead)
// ------------------
//   1. Add src/qt_studio/image_attachments.cpp to the paperclip_qt_studio
//      target. It needs Qt6::Widgets and paper_theme.cpp but no AUTOMOC /
//      Q_OBJECT (all connections are lambdas). Deploy Qt's JPEG image-format
//      plugin (qjpeg) alongside the app; PNG support is built into QtGui.
//   2. Place the widget above (or below) the prompt input:
//        auto* images = new pc::qtstudio::ImageAttachments(composer);
//        composerLayout->insertWidget(0, images);
//   3. Forward window-level drop / paste:
//        dragEnterEvent: if (images->acceptsMimeData(e->mimeData()))
//                            e->acceptProposedAction();
//        dropEvent:      if (images->acceptDrop(e->mimeData()))
//                            e->acceptProposedAction();
//                        else e->ignore();
//        paste shortcut: if (images->acceptsMimeData(clipboard->mimeData()))
//                            images->acceptPaste(clipboard->mimeData());
//                        else /* fall through so the prompt pastes text */;
//      Both calls return true only when an image was actually attached. A
//      plain-text mime payload is rejected quietly, so the fallthrough does not
//      leave an image error in the status line.
//      The widget also accepts drops and Ctrl+V when it has focus, so the host
//      hooks are optional but recommended for the whole composer.
//   4. Send: copy attachments(), base64-encode each .data and carry .mimeType and
//      .name. Call clear() once the transport has accepted the payload.
//
// Threading: GUI thread only. No network, no persistence, no path serialization.
#pragma once

#include "paper_theme.h"

#include <QByteArray>
#include <QSize>
#include <QString>
#include <QVector>
#include <QWidget>
#include <QtGlobal>

#include <functional>
#include <memory>

class QDragEnterEvent;
class QDragLeaveEvent;
class QDragMoveEvent;
class QDropEvent;
class QKeyEvent;
class QMimeData;
class QPaintEvent;

namespace pc::qtstudio {

// Deliberately small defaults: three images, a 1600 px long edge and a 10 MB
// normalized total. Numeric fields are clamped by setLimits().
struct ImageAttachmentLimits {
    int maxImages = 3;
    int maxEdge = 1600;                       // longest decoded edge, in pixels
    qint64 maxSourceBytes = 16 * 1024 * 1024;  // compressed bytes read per image
    qint64 maxSourcePixels = 32'000'000;       // decoded source pixels (bomb guard)
    qint64 maxEncodedBytes = 4 * 1024 * 1024;  // normalized bytes per image
    qint64 maxTotalEncodedBytes = 10 * 1024 * 1024;
    int jpegQuality = 82;
    // Force PNG output for transports that cannot carry JPEG. Existing
    // attachments are unaffected; this applies to newly added images.
    bool pngOnly = false;
};

// One normalized, transport-ready image. `name` is a basename like
// "photo.png", or a neutral label like "Pasted 1"/"Dropped 1"; never a path.
// `data` is always a self-contained PNG or JPEG.
struct ImageAttachment {
    QString name;
    QString mimeType;  // "image/png" or "image/jpeg"
    QSize pixelSize;   // dimensions of the encoded image
    QByteArray data;

    qint64 byteSize() const { return static_cast<qint64>(data.size()); }
};

class ImageAttachments final : public QWidget {
public:
    using ChangeCallback = std::function<void()>;
    using MessageCallback = std::function<void(const QString& message, bool isError)>;

    explicit ImageAttachments(QWidget* parent = nullptr);
    ~ImageAttachments() override;

    ImageAttachments(const ImageAttachments&) = delete;
    ImageAttachments& operator=(const ImageAttachments&) = delete;

    // Clamped to safe ranges; maxImages is capped at 3 because the compact
    // strip fits three tiles. Lowering a limit never evicts an existing image;
    // it only prevents further additions until the count/budget fits again.
    void setLimits(const ImageAttachmentLimits& limits);
    const ImageAttachmentLimits& limits() const;

    // Defaults to the application palette (light or dark paper).
    void setTheme(const PaperTheme& theme);
    const PaperTheme& theme() const;

    // Drag / drop / paste hooks for the main window. acceptsMimeData() reports
    // whether the payload *contains* supported content; the count and byte
    // limits are enforced when the image is actually accepted.
    bool acceptsMimeData(const QMimeData* mime) const;
    bool acceptDrop(const QMimeData* mime);
    bool acceptPaste(const QMimeData* mime);
    bool pasteFromClipboard();
    int chooseFiles(QWidget* dialogParent = nullptr);

    // Copies of the normalized payloads, in display order. Never contains paths.
    QVector<ImageAttachment> attachments() const;
    int count() const;
    bool isFull() const;
    qint64 totalBytes() const;

    void removeAt(int index);
    void clear();

    // Called after every successful add / remove / clear. Use it to refresh the
    // host's send button; it is not called for rejected input.
    void setChangeCallback(ChangeCallback callback);
    // Optional status sink for the host status bar. Also shown inline.
    void setMessageCallback(MessageCallback callback);
    // Empty after a fully successful add / remove / clear. A partial add (some
    // files accepted, one rejected) keeps the rejection message here.
    QString lastError() const;

    // Lets a host paint the same drop highlight while it owns the drag events.
    void setDropHighlight(bool active);
    bool dropHighlight() const;

protected:
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dragLeaveEvent(QDragLeaveEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pc::qtstudio
