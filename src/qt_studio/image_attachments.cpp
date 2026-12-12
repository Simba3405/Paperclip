#include "image_attachments.h"

#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QImageReader>
#include <QImageWriter>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QMimeData>
#include <QPainter>
#include <QPixmap>
#include <QPushButton>
#include <QStyle>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include <utility>

namespace pc::qtstudio {
namespace {

constexpr qint64 kKib = 1024;
constexpr qint64 kMib = 1024 * kKib;
constexpr int kThumbnailCacheEdge = 160;
constexpr int kMinEncodedEdge = 64;
constexpr int kTileWidth = 130;
constexpr int kTileHeight = 58;

QString formatBytes(qint64 bytes) {
    if (bytes >= kMib) {
        const double value = static_cast<double>(bytes) / static_cast<double>(kMib);
        return QStringLiteral("%1 MB").arg(QString::number(value, 'f', bytes % kMib == 0 ? 0 : 1));
    }
    if (bytes >= kKib) {
        return QStringLiteral("%1 KB").arg(
            QString::number(static_cast<double>(bytes) / static_cast<double>(kKib), 'f', 0));
    }
    return QStringLiteral("%1 B").arg(bytes);
}

QString formatMegapixels(qint64 pixels) {
    return QString::number(static_cast<double>(pixels) / 1'000'000.0, 'f', 1);
}

// The only name that ever reaches the payload or a status message.
QString safeBaseName(QString name) {
    name.replace(QLatin1Char('\\'), QLatin1Char('/'));
    const int slash = name.lastIndexOf(QLatin1Char('/'));
    if (slash >= 0) name = name.mid(slash + 1);
    for (int i = 0; i < name.size(); ++i) {
        const QChar::Category category = name.at(i).category();
        // Strip controls, bidi overrides and line separators so a filename
        // cannot disguise its extension or break the compact label.
        if (category == QChar::Other_Control || category == QChar::Other_Format
            || category == QChar::Separator_Line || category == QChar::Separator_Paragraph) {
            name[i] = QLatin1Char(' ');
        }
    }
    name = name.trimmed();
    if (name.isEmpty()) name = QStringLiteral("Image");
    constexpr int kMaxName = 120;
    if (name.size() > kMaxName) {
        int cut = kMaxName - 1;
        if (cut > 0 && name.at(cut - 1).isHighSurrogate()) --cut;
        name = name.left(cut) + QChar(0x2026);
    }
    return name;
}

// QLabel / tooltips must never interpret a filename as rich text.
QString plainTooltip(const QString& text) {
    return QStringLiteral("<qt>%1</qt>").arg(text.toHtmlEscaped());
}

bool hasImageSuffix(const QString& path) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    return suffix == QLatin1String("png") || suffix == QLatin1String("jpg")
        || suffix == QLatin1String("jpeg") || suffix == QLatin1String("jpe")
        || suffix == QLatin1String("jfif");
}

QSize boundedSize(const QSize& size, int edge) {
    if (!size.isValid() || size.isEmpty()) return size;
    if (size.width() <= edge && size.height() <= edge) return size;
    return size.scaled(edge, edge, Qt::KeepAspectRatio);
}

bool hasTransparency(const QImage& image) {
    if (!image.hasAlphaChannel()) return false;
    const QImage argb = image.format() == QImage::Format_ARGB32
        ? image
        : image.convertToFormat(QImage::Format_ARGB32);
    if (argb.isNull()) return false;
    for (int y = 0; y < argb.height(); ++y) {
        const QRgb* line = reinterpret_cast<const QRgb*>(argb.constScanLine(y));
        for (int x = 0; x < argb.width(); ++x) {
            if (qAlpha(line[x]) != 255) return true;
        }
    }
    return false;
}

QByteArray encodeImage(const QImage& image, const QByteArray& format, int quality) {
    if (image.isNull()) return {};
    QByteArray bytes;
    QBuffer buffer(&bytes);
    if (!buffer.open(QIODevice::WriteOnly)) return {};
    QImageWriter writer(&buffer, format);
    writer.setQuality(quality);
    if (format == QByteArrayLiteral("png")) writer.setCompression(6);
    if (format == QByteArrayLiteral("jpeg")) writer.setOptimizedWrite(true);
    if (!writer.write(image)) return {};
    buffer.close();
    return bytes;
}

struct NormalizedImage {
    QByteArray data;
    QString mimeType;
    QSize pixelSize;
    QImage thumbnail;
};

// Decode a local PNG/JPEG blob with hard byte, pixel and edge bounds.
bool decodeLocalImage(const QByteArray& bytes, const QString& name,
                      const ImageAttachmentLimits& limits, QImage* image,
                      QString* error) {
    if (bytes.isEmpty()) {
        *error = QStringLiteral("'%1' is empty.").arg(name);
        return false;
    }
    if (bytes.size() > limits.maxSourceBytes) {
        *error = QStringLiteral("'%1' is %2; the per-image limit is %3.")
                     .arg(name, formatBytes(bytes.size()), formatBytes(limits.maxSourceBytes));
        return false;
    }

    QBuffer buffer;
    buffer.setData(bytes);
    if (!buffer.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("'%1' could not be read.").arg(name);
        return false;
    }

    QImageReader reader(&buffer);
    reader.setDecideFormatFromContent(true);
    reader.setAutoTransform(true);
    if (!reader.canRead()) {
        *error = QStringLiteral("'%1' is not a readable image.").arg(name);
        return false;
    }

    const QByteArray format = reader.format().toLower();
    if (format != QByteArrayLiteral("png") && format != QByteArrayLiteral("jpeg")
        && format != QByteArrayLiteral("jpg")) {
        *error = QStringLiteral("'%1' is not a PNG or JPEG image.").arg(name);
        return false;
    }

    const QSize source = reader.size();
    if (!source.isValid() || source.width() <= 0 || source.height() <= 0) {
        *error = QStringLiteral("'%1' has invalid dimensions.").arg(name);
        return false;
    }
    const qint64 pixels = static_cast<qint64>(source.width()) * static_cast<qint64>(source.height());
    if (pixels > limits.maxSourcePixels) {
        *error = QStringLiteral("'%1' is %2 MP; the limit is %3 MP.")
                     .arg(name, formatMegapixels(pixels), formatMegapixels(limits.maxSourcePixels));
        return false;
    }

    const QSize target = boundedSize(source, limits.maxEdge);
    if (target != source) reader.setScaledSize(target);

    QImage decoded = reader.read();
    if (decoded.isNull()) {
        *error = QStringLiteral("'%1' could not be decoded.").arg(name);
        return false;
    }
    *image = std::move(decoded);
    return true;
}

bool encodeNormalized(const QImage& source, const ImageAttachmentLimits& limits,
                      qint64 budget, NormalizedImage* out, QString* reason) {
    if (source.isNull() || source.width() <= 0 || source.height() <= 0) {
        *reason = QStringLiteral("the image is empty.");
        return false;
    }

    QImage working = source.hasAlphaChannel()
        ? source.convertToFormat(QImage::Format_ARGB32)
        : source.convertToFormat(QImage::Format_RGB32);
    const QSize initial = boundedSize(working.size(), limits.maxEdge);
    if (initial != working.size()) {
        working = working.scaled(initial, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }

    // Re-encode, shrinking progressively until the payload fits the remaining
    // budget. Three attempts are usually enough; the cap bounds pathological
    // images.
    for (int attempt = 0; attempt < 24; ++attempt) {
        if (working.isNull() || working.width() <= 0 || working.height() <= 0) break;

        const bool alpha = hasTransparency(working);
        QImage rgb;
        if (!alpha && !limits.pngOnly) rgb = working.convertToFormat(QImage::Format_RGB32);

        QByteArray best;
        QString bestMime;
        const auto consider = [&best, &bestMime](QByteArray candidate, const QString& mime) {
            if (candidate.isEmpty()) return;
            const qsizetype candidateSize = candidate.size();
            if (best.isEmpty() || candidateSize < best.size()) {
                best = std::move(candidate);
                bestMime = mime;
            }
        };

        consider(encodeImage(working, QByteArrayLiteral("png"), 90), QStringLiteral("image/png"));
        if (!alpha && !limits.pngOnly) {
            consider(encodeImage(rgb, QByteArrayLiteral("jpeg"), limits.jpegQuality),
                     QStringLiteral("image/jpeg"));
            // A lossless PNG that is still too large may be beaten by a stronger
            // JPEG. Stop at the first quality that fits.
            if (best.isEmpty() || best.size() > budget) {
                for (int quality = limits.jpegQuality - 10; quality >= 40; quality -= 10) {
                    QByteArray lower = encodeImage(rgb, QByteArrayLiteral("jpeg"), quality);
                    if (lower.isEmpty()) continue;
                    const qsizetype lowerSize = lower.size();
                    consider(std::move(lower), QStringLiteral("image/jpeg"));
                    if (lowerSize <= budget) break;
                }
            }
        }

        if (!best.isEmpty() && best.size() <= budget) {
            out->data = std::move(best);
            out->mimeType = bestMime;
            out->pixelSize = working.size();
            out->thumbnail = working;
            if (out->thumbnail.width() > kThumbnailCacheEdge
                || out->thumbnail.height() > kThumbnailCacheEdge) {
                out->thumbnail = out->thumbnail.scaled(
                    kThumbnailCacheEdge, kThumbnailCacheEdge,
                    Qt::KeepAspectRatio, Qt::SmoothTransformation);
            }
            return true;
        }

        const int longEdge = qMax(working.width(), working.height());
        if (longEdge <= kMinEncodedEdge) break;
        const int nextEdge = qMax(kMinEncodedEdge, qRound(static_cast<double>(longEdge) * 0.8));
        if (nextEdge >= longEdge) break;
        working = working.scaled(nextEdge, nextEdge, Qt::KeepAspectRatio,
                                 Qt::SmoothTransformation);
    }

    *reason = QStringLiteral("the image is too large for the remaining budget (%1).")
                  .arg(formatBytes(budget));
    return false;
}

}  // namespace

class ImageAttachments::Impl {
public:
    explicit Impl(ImageAttachments* owner) : q(owner) {}

    struct Entry {
        ImageAttachment attachment;
        QImage thumbnail;
    };

    ImageAttachments* q = nullptr;
    ImageAttachmentLimits limits;
    PaperTheme theme;
    QVector<Entry> entries;
    ChangeCallback changeCallback;
    MessageCallback messageCallback;
    QString lastError;
    bool highlight = false;
    int pastedSerial = 0;
    int droppedSerial = 0;

    QLabel* title = nullptr;
    QLabel* countLabel = nullptr;
    QPushButton* addButton = nullptr;
    QFrame* emptyFrame = nullptr;
    QLabel* hintSub = nullptr;
    QWidget* strip = nullptr;
    QHBoxLayout* stripLayout = nullptr;
    QLabel* status = nullptr;

    void buildUi();
    void applyStyle();
    void refresh();
    void rebuildStrip();
    QFrame* makeTile(int index);
    void setMessage(const QString& text, bool isError);
    void notifyChanged();

    bool acceptMime(const QMimeData* mime, bool pasted);
    bool addFile(const QString& path, QString* error);
    bool addImage(const QImage& image, const QString& rawName, QString* error);
    QString syntheticName(bool pasted) {
        return pasted ? QStringLiteral("Pasted %1").arg(++pastedSerial)
                      : QStringLiteral("Dropped %1").arg(++droppedSerial);
    }
    qint64 totalBytes() const;
    void finishAdd(int added, const QString& failure);
    QString countError() const;
    QString budgetError() const;
};

void ImageAttachments::Impl::buildUi() {
    auto* column = new QVBoxLayout(q);
    column->setContentsMargins(9, 8, 9, 8);
    column->setSpacing(5);

    auto* header = new QHBoxLayout;
    header->setSpacing(7);

    title = new QLabel(QStringLiteral("Images"), q);
    title->setObjectName(QStringLiteral("imageTitle"));
    title->setTextFormat(Qt::PlainText);
    header->addWidget(title);

    countLabel = new QLabel(q);
    countLabel->setObjectName(QStringLiteral("imageCount"));
    countLabel->setTextFormat(Qt::PlainText);
    header->addWidget(countLabel);
    header->addStretch(1);

    addButton = new QPushButton(QStringLiteral("Add"), q);
    addButton->setObjectName(QStringLiteral("imageAdd"));
    addButton->setCursor(Qt::PointingHandCursor);
    addButton->setFixedHeight(22);
    addButton->setToolTip(plainTooltip(
        QStringLiteral("Choose local PNG or JPEG images")));
    header->addWidget(addButton);
    column->addLayout(header);

    emptyFrame = new QFrame(q);
    emptyFrame->setObjectName(QStringLiteral("imageEmpty"));
    emptyFrame->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    auto* emptyLayout = new QVBoxLayout(emptyFrame);
    emptyLayout->setContentsMargins(8, 6, 8, 6);
    emptyLayout->setSpacing(1);
    auto* hintTitle = new QLabel(QStringLiteral("Drop or paste an image"), emptyFrame);
    hintTitle->setObjectName(QStringLiteral("imageHintTitle"));
    hintTitle->setTextFormat(Qt::PlainText);
    emptyLayout->addWidget(hintTitle);
    hintSub = new QLabel(emptyFrame);
    hintSub->setObjectName(QStringLiteral("imageHintSub"));
    hintSub->setTextFormat(Qt::PlainText);
    emptyLayout->addWidget(hintSub);
    column->addWidget(emptyFrame);

    strip = new QWidget(q);
    strip->setObjectName(QStringLiteral("imageStrip"));
    strip->setAttribute(Qt::WA_TranslucentBackground);
    strip->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    stripLayout = new QHBoxLayout(strip);
    stripLayout->setContentsMargins(0, 0, 0, 0);
    stripLayout->setSpacing(6);
    stripLayout->addStretch(1);
    column->addWidget(strip, 0, Qt::AlignLeft);

    status = new QLabel(q);
    status->setObjectName(QStringLiteral("imageStatus"));
    status->setTextFormat(Qt::PlainText);
    status->setWordWrap(true);
    status->setMaximumHeight(42);
    status->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    status->hide();
    column->addWidget(status);
    // Extra height belongs below the compact strip, never inside the empty hint.
    column->addStretch(1);

    QObject::connect(addButton, &QPushButton::clicked, q, [this] { q->chooseFiles(); });
}

void ImageAttachments::Impl::applyStyle() {
    const QString style = QStringLiteral(R"QSS(
        QLabel#imageTitle { color: %1; font-weight: 600; font-size: 10pt; }
        QLabel#imageCount { color: %2; font-size: 9pt; }
        QPushButton#imageAdd { background: %3; color: %4; border: 1px solid %3; border-radius: 5px; padding: 2px 10px; font-size: 9pt; font-weight: 600; }
        QPushButton#imageAdd:hover { background: %1; border-color: %1; }
        QPushButton#imageAdd:pressed { background: %8; color: %1; border-color: %3; }
        QPushButton#imageAdd:disabled { background: %5; color: %2; border-color: %7; }
        QFrame#imageEmpty { background: %5; border: 1px dashed %7; border-radius: 6px; }
        QLabel#imageHintTitle { color: %1; font-size: 9pt; }
        QLabel#imageHintSub { color: %2; font-size: 8pt; }
        QFrame#imageTile { background: %5; border: 1px solid %7; border-radius: 6px; }
        QFrame#imageTile:hover { border-color: %3; }
        QLabel#imageThumb { background: %6; border: 1px solid %7; border-radius: 4px; }
        QLabel#imageName { color: %1; font-size: 8pt; }
        QLabel#imageMeta { color: %2; font-size: 7pt; }
        QToolButton#imageRemove { color: %2; background: transparent; border: none; border-radius: 3px; padding: 0; font-size: 12pt; font-weight: 600; }
        QToolButton#imageRemove:hover { color: %4; background: %9; }
        QLabel#imageStatus { color: %2; font-size: 8pt; }
        QLabel#imageStatus[error="true"] { color: %9; }
    )QSS")
        .arg(theme.ink.name(), theme.secondary.name(), theme.accent.name(),
             theme.onAccent.name(), theme.tray.name(), theme.sheet.name(),
             theme.rule.name(), theme.selection.name(), theme.toolFailure.name());
    q->setStyleSheet(style);
}

void ImageAttachments::Impl::refresh() {
    const int attached = entries.size();
    countLabel->setText(QStringLiteral("%1 / %2").arg(attached).arg(limits.maxImages));
    addButton->setEnabled(attached < limits.maxImages && totalBytes() < limits.maxTotalEncodedBytes);
    emptyFrame->setVisible(attached == 0);
    strip->setVisible(attached != 0);
    const QString formats = limits.pngOnly ? QStringLiteral("PNG") : QStringLiteral("PNG or JPEG");
    addButton->setToolTip(plainTooltip(
        limits.pngOnly ? QStringLiteral("Choose a local PNG image")
                       : QStringLiteral("Choose local PNG or JPEG images")));
    hintSub->setText(
        QStringLiteral("%1 \u00B7 edge \u2264 %2 px \u00B7 %3 total")
            .arg(formats)
            .arg(limits.maxEdge)
            .arg(formatBytes(limits.maxTotalEncodedBytes)));
    q->setAccessibleDescription(
        QStringLiteral("Up to %1 local %2 image%3. Drop, paste or use Add.")
            .arg(limits.maxImages)
            .arg(formats)
            .arg(limits.maxImages == 1 ? QString() : QStringLiteral("s")));
    q->updateGeometry();
    q->update();
}

void ImageAttachments::Impl::rebuildStrip() {
    if (!stripLayout) return;
    while (QLayoutItem* item = stripLayout->takeAt(0)) {
        if (QWidget* widget = item->widget()) {
            widget->hide();
            widget->deleteLater();
        }
        delete item;
    }
    for (int i = 0; i < entries.size(); ++i) {
        stripLayout->addWidget(makeTile(i));
    }
    stripLayout->addStretch(1);
}

QFrame* ImageAttachments::Impl::makeTile(int index) {
    const Entry& entry = entries.at(index);
    const ImageAttachment& attachment = entry.attachment;

    auto* tile = new QFrame(strip);
    tile->setObjectName(QStringLiteral("imageTile"));
    tile->setFixedSize(kTileWidth, kTileHeight);

    auto* grid = new QGridLayout(tile);
    grid->setContentsMargins(4, 4, 4, 4);
    grid->setHorizontalSpacing(4);
    grid->setVerticalSpacing(1);

    auto* thumb = new QLabel(tile);
    thumb->setObjectName(QStringLiteral("imageThumb"));
    thumb->setFixedSize(46, 46);
    thumb->setAlignment(Qt::AlignCenter);
    thumb->setAccessibleName(QStringLiteral("Attached image %1").arg(attachment.name));
    const qreal dpr = q->devicePixelRatioF() > 0.0 ? q->devicePixelRatioF() : 1.0;
    const QSize target(qRound(46.0 * dpr), qRound(46.0 * dpr));
    if (!entry.thumbnail.isNull()) {
        QImage preview = entry.thumbnail.scaled(
            target, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        QPixmap pixmap = QPixmap::fromImage(preview);
        pixmap.setDevicePixelRatio(dpr);
        thumb->setPixmap(pixmap);
    }
    grid->addWidget(thumb, 0, 0, 2, 1);

    auto* name = new QLabel(tile);
    name->setObjectName(QStringLiteral("imageName"));
    name->setTextFormat(Qt::PlainText);
    name->setFixedWidth(52);
    const Qt::TextElideMode elide = attachment.name.contains(QLatin1Char('.'))
        ? Qt::ElideMiddle
        : Qt::ElideRight;
    name->setText(name->fontMetrics().elidedText(attachment.name, elide, 52));
    name->setToolTip(plainTooltip(attachment.name));
    grid->addWidget(name, 0, 1);

    auto* remove = new QToolButton(tile);
    remove->setObjectName(QStringLiteral("imageRemove"));
    remove->setText(QStringLiteral("\u00D7"));
    remove->setFixedSize(16, 16);
    remove->setCursor(Qt::PointingHandCursor);
    remove->setToolTip(plainTooltip(QStringLiteral("Remove %1").arg(attachment.name)));
    remove->setAccessibleName(QStringLiteral("Remove %1").arg(attachment.name));
    grid->addWidget(remove, 0, 2);

    auto* meta = new QLabel(tile);
    meta->setObjectName(QStringLiteral("imageMeta"));
    meta->setTextFormat(Qt::PlainText);
    const QString kind = attachment.mimeType == QLatin1String("image/png")
        ? QStringLiteral("PNG")
        : QStringLiteral("JPEG");
    meta->setText(QStringLiteral("%1 \u00B7 %2").arg(kind, formatBytes(attachment.byteSize())));
    meta->setToolTip(plainTooltip(
        QStringLiteral("%1 \u00D7 %2 px \u00B7 %3")
            .arg(attachment.pixelSize.width())
            .arg(attachment.pixelSize.height())
            .arg(formatBytes(attachment.byteSize()))));
    grid->addWidget(meta, 1, 1, 1, 2);
    grid->setColumnStretch(1, 1);

    QObject::connect(remove, &QToolButton::clicked, q, [this, index] { q->removeAt(index); });
    return tile;
}

void ImageAttachments::Impl::setMessage(const QString& text, bool isError) {
    lastError = isError ? text : QString();
    if (!status) return;
    status->setText(text);
    status->setToolTip(text.isEmpty() ? QString() : plainTooltip(text));
    status->setProperty("error", isError);
    status->style()->unpolish(status);
    status->style()->polish(status);
    status->setVisible(!text.isEmpty());
    if (messageCallback && !text.isEmpty()) messageCallback(text, isError);
}

void ImageAttachments::Impl::notifyChanged() {
    if (changeCallback) changeCallback();
}

qint64 ImageAttachments::Impl::totalBytes() const {
    qint64 total = 0;
    for (const Entry& entry : entries) {
        total += entry.attachment.byteSize();
    }
    return total;
}

QString ImageAttachments::Impl::countError() const {
    return limits.maxImages == 1
        ? QStringLiteral("Only one image can be attached.")
        : QStringLiteral("Up to %1 images can be attached.").arg(limits.maxImages);
}

QString ImageAttachments::Impl::budgetError() const {
    return QStringLiteral("The image budget is full (%1). Remove an image first.")
        .arg(formatBytes(limits.maxTotalEncodedBytes));
}

bool ImageAttachments::Impl::addFile(const QString& path, QString* error) {
    const QFileInfo info(path);
    const QString name = safeBaseName(info.fileName());
    if (!info.exists() || !info.isFile()) {
        *error = QStringLiteral("'%1' is not a local file.").arg(name);
        return false;
    }
    if (entries.size() >= limits.maxImages) {
        *error = countError();
        return false;
    }
    if (info.size() <= 0) {
        *error = QStringLiteral("'%1' is empty.").arg(name);
        return false;
    }
    if (info.size() > limits.maxSourceBytes) {
        *error = QStringLiteral("'%1' is %2; the per-image limit is %3.")
                     .arg(name, formatBytes(info.size()), formatBytes(limits.maxSourceBytes));
        return false;
    }

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("'%1' could not be read.").arg(name);
        return false;
    }
    // Read at most one byte past the limit so a lying file size cannot force a
    // huge allocation.
    const QByteArray bytes = file.read(limits.maxSourceBytes + 1);
    const bool exceeded = bytes.size() > limits.maxSourceBytes || file.bytesAvailable() > 0;
    file.close();
    if (exceeded) {
        *error = QStringLiteral("'%1' exceeds the per-image limit of %2.")
                     .arg(name, formatBytes(limits.maxSourceBytes));
        return false;
    }

    QImage image;
    QString decodeError;
    if (!decodeLocalImage(bytes, name, limits, &image, &decodeError)) {
        *error = decodeError;
        return false;
    }
    return addImage(image, name, error);
}

bool ImageAttachments::Impl::addImage(const QImage& image, const QString& rawName, QString* error) {
    const QString name = safeBaseName(rawName);
    if (entries.size() >= limits.maxImages) {
        *error = countError();
        return false;
    }
    if (image.isNull() || image.width() <= 0 || image.height() <= 0) {
        *error = QStringLiteral("'%1' is not a readable image.").arg(name);
        return false;
    }
    const qint64 pixels = static_cast<qint64>(image.width())
        * static_cast<qint64>(image.height());
    if (pixels > limits.maxSourcePixels) {
        *error = QStringLiteral("'%1' is %2 MP; the limit is %3 MP.")
                     .arg(name, formatMegapixels(pixels), formatMegapixels(limits.maxSourcePixels));
        return false;
    }

    const qint64 used = totalBytes();
    const qint64 remaining = limits.maxTotalEncodedBytes - used;
    if (remaining <= 0) {
        *error = budgetError();
        return false;
    }
    const qint64 budget = qMin(limits.maxEncodedBytes, remaining);

    NormalizedImage normalized;
    QString reason;
    if (!encodeNormalized(image, limits, budget, &normalized, &reason)) {
        *error = QStringLiteral("Could not attach '%1': %2").arg(name, reason);
        return false;
    }
    if (normalized.data.isEmpty() || normalized.pixelSize.isEmpty()) {
        *error = QStringLiteral("Could not attach '%1': the encoder produced no data.").arg(name);
        return false;
    }
    // Defense in depth: the encoder is budgeted, but never trust it blindly.
    if (used + normalized.data.size() > limits.maxTotalEncodedBytes) {
        *error = budgetError();
        return false;
    }

    ImageAttachment attachment;
    attachment.name = name;
    attachment.mimeType = normalized.mimeType;
    attachment.pixelSize = normalized.pixelSize;
    attachment.data = std::move(normalized.data);

    Entry entry;
    entry.attachment = std::move(attachment);
    entry.thumbnail = std::move(normalized.thumbnail);
    entries.append(std::move(entry));
    return true;
}

bool ImageAttachments::Impl::acceptMime(const QMimeData* mime, bool pasted) {
    if (!q->isEnabled()) {
        setMessage(QStringLiteral("Image attachments are disabled."), true);
        return false;
    }
    if (!mime) {
        setMessage(QStringLiteral("Nothing to attach."), true);
        return false;
    }

    const bool hasRaw = mime->hasFormat(QStringLiteral("image/png"))
        || mime->hasFormat(QStringLiteral("image/jpeg"))
        || mime->hasFormat(QStringLiteral("image/jpg"));
    // A plain-text clipboard is not an image request: return quietly so a host
    // forwarding Ctrl+V can fall through to its text editor without an error.
    if (!mime->hasImage() && !mime->hasUrls() && !hasRaw) return false;

    QStringList files;
    bool sawRemote = false;
    if (mime->hasUrls()) {
        for (const QUrl& url : mime->urls()) {
            if (!url.isLocalFile()) {
                sawRemote = true;
                continue;
            }
            const QString path = url.toLocalFile();
            if (hasImageSuffix(path) && !files.contains(path)) files.append(path);
        }
    }

    int added = 0;
    QString failure;
    if (!files.isEmpty()) {
        for (const QString& path : files) {
            if (entries.size() >= limits.maxImages) {
                failure = countError();
                break;
            }
            QString error;
            if (addFile(path, &error)) ++added;
            else if (!error.isEmpty()) failure = error;
        }
    } else if (mime->hasImage()) {
        const QVariant imageData = mime->imageData();
        QImage image = qvariant_cast<QImage>(imageData);
        if (image.isNull() && imageData.canConvert<QPixmap>()) {
            image = qvariant_cast<QPixmap>(imageData).toImage();
        }
        QString error;
        const QString name = syntheticName(pasted);
        if (addImage(image, name, &error)) ++added;
        else if (!error.isEmpty()) failure = error;
    } else if (mime->hasFormat(QStringLiteral("image/png"))
               || mime->hasFormat(QStringLiteral("image/jpeg"))
               || mime->hasFormat(QStringLiteral("image/jpg"))) {
        // Browsers often expose the encoded bytes instead of a QImage. They are
        // decoded locally with the same byte/pixel/edge bounds; no URL is used.
        const QString format = mime->hasFormat(QStringLiteral("image/png"))
            ? QStringLiteral("image/png")
            : (mime->hasFormat(QStringLiteral("image/jpeg"))
                   ? QStringLiteral("image/jpeg")
                   : QStringLiteral("image/jpg"));
        const QByteArray bytes = mime->data(format);
        const QString name = syntheticName(pasted);
        QImage image;
        QString decodeError;
        if (decodeLocalImage(bytes, name, limits, &image, &decodeError)) {
            QString error;
            if (addImage(image, name, &error)) ++added;
            else if (!error.isEmpty()) failure = error;
        } else {
            failure = decodeError;
        }
    }

    if (added == 0 && failure.isEmpty()) {
        if (sawRemote) {
            failure = QStringLiteral("Remote images are not supported; use a local PNG or JPEG file.");
        } else if (mime->hasUrls()) {
            failure = QStringLiteral("No local PNG or JPEG file was found.");
        } else {
            failure = QStringLiteral("No PNG or JPEG image was found.");
        }
    }

    finishAdd(added, failure);
    return added > 0;
}

void ImageAttachments::Impl::finishAdd(int added, const QString& failure) {
    if (added <= 0) {
        setMessage(failure.isEmpty() ? QStringLiteral("No image was attached.") : failure, true);
        return;
    }
    rebuildStrip();
    refresh();
    const QString success = QStringLiteral("%1 of %2 image%3 attached.")
        .arg(entries.size())
        .arg(limits.maxImages)
        .arg(limits.maxImages == 1 ? QString() : QStringLiteral("s"));
    if (failure.isEmpty()) setMessage(success, false);
    else setMessage(QStringLiteral("%1 %2").arg(success, failure), true);
    notifyChanged();
}

ImageAttachments::ImageAttachments(QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>(this)) {
    setObjectName(QStringLiteral("imageAttachments"));
    setAccessibleName(QStringLiteral("Image attachments"));
    setAcceptDrops(true);
    setFocusPolicy(Qt::StrongFocus);
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);

    const bool dark = QApplication::palette().color(QPalette::Window).lightness() < 128;
    impl_->theme = PaperTheme::forMode(dark);
    impl_->buildUi();
    impl_->applyStyle();
    impl_->refresh();
}

ImageAttachments::~ImageAttachments() = default;

void ImageAttachments::setLimits(const ImageAttachmentLimits& limits) {
    ImageAttachmentLimits clamped = limits;
    clamped.maxImages = qBound(1, clamped.maxImages, 3);
    clamped.maxEdge = qBound(64, clamped.maxEdge, 4096);
    clamped.maxSourceBytes = qBound<qint64>(64 * kKib, clamped.maxSourceBytes, 256 * kMib);
    clamped.maxSourcePixels = qBound<qint64>(256 * kKib, clamped.maxSourcePixels, 200'000'000);
    clamped.maxEncodedBytes = qBound<qint64>(32 * kKib, clamped.maxEncodedBytes, 64 * kMib);
    clamped.maxTotalEncodedBytes = qBound<qint64>(64 * kKib, clamped.maxTotalEncodedBytes, 128 * kMib);
    clamped.jpegQuality = qBound(40, clamped.jpegQuality, 95);
    impl_->limits = clamped;
    impl_->refresh();
}

const ImageAttachmentLimits& ImageAttachments::limits() const {
    return impl_->limits;
}

void ImageAttachments::setTheme(const PaperTheme& theme) {
    impl_->theme = theme;
    impl_->applyStyle();
    update();
}

const PaperTheme& ImageAttachments::theme() const {
    return impl_->theme;
}

bool ImageAttachments::acceptsMimeData(const QMimeData* mime) const {
    if (!mime || !isEnabled()) return false;
    if (mime->hasUrls()) {
        for (const QUrl& url : mime->urls()) {
            if (url.isLocalFile() && hasImageSuffix(url.toLocalFile())) return true;
        }
    }
    if (mime->hasImage()) return true;
    return mime->hasFormat(QStringLiteral("image/png"))
        || mime->hasFormat(QStringLiteral("image/jpeg"))
        || mime->hasFormat(QStringLiteral("image/jpg"));
}

bool ImageAttachments::acceptDrop(const QMimeData* mime) {
    return impl_->acceptMime(mime, false);
}

bool ImageAttachments::acceptPaste(const QMimeData* mime) {
    return impl_->acceptMime(mime, true);
}

bool ImageAttachments::pasteFromClipboard() {
    if (!isEnabled()) {
        impl_->setMessage(QStringLiteral("Image attachments are disabled."), true);
        return false;
    }
    const QMimeData* mime = QApplication::clipboard()->mimeData();
    if (!mime) {
        impl_->setMessage(QStringLiteral("The clipboard is empty."), true);
        return false;
    }
    if (!acceptsMimeData(mime)) {
        impl_->setMessage(QStringLiteral("The clipboard does not contain a PNG or JPEG image."), true);
        return false;
    }
    return acceptPaste(mime);
}

int ImageAttachments::chooseFiles(QWidget* dialogParent) {
    if (!isEnabled()) return 0;
    if (impl_->entries.size() >= impl_->limits.maxImages) {
        impl_->setMessage(impl_->countError(), true);
        return 0;
    }
    if (impl_->totalBytes() >= impl_->limits.maxTotalEncodedBytes) {
        impl_->setMessage(impl_->budgetError(), true);
        return 0;
    }

    const QStringList files = QFileDialog::getOpenFileNames(
        dialogParent ? dialogParent : this,
        QStringLiteral("Attach images"),
        QString(),
        QStringLiteral("PNG or JPEG images (*.png *.jpg *.jpeg *.jpe *.jfif);;All files (*)"));
    if (files.isEmpty()) return 0;

    int added = 0;
    QString failure;
    for (const QString& path : files) {
        if (impl_->entries.size() >= impl_->limits.maxImages) {
            failure = impl_->countError();
            break;
        }
        QString error;
        if (impl_->addFile(path, &error)) ++added;
        else if (!error.isEmpty()) failure = error;
    }
    impl_->finishAdd(added, failure);
    return added;
}

QVector<ImageAttachment> ImageAttachments::attachments() const {
    QVector<ImageAttachment> out;
    out.reserve(impl_->entries.size());
    for (const Impl::Entry& entry : impl_->entries) out.append(entry.attachment);
    return out;
}

int ImageAttachments::count() const {
    return impl_->entries.size();
}

bool ImageAttachments::isFull() const {
    return impl_->entries.size() >= impl_->limits.maxImages;
}

qint64 ImageAttachments::totalBytes() const {
    return impl_->totalBytes();
}

void ImageAttachments::removeAt(int index) {
    if (index < 0 || index >= impl_->entries.size()) return;
    const QString name = impl_->entries.at(index).attachment.name;
    impl_->entries.removeAt(index);
    impl_->rebuildStrip();
    impl_->refresh();
    impl_->setMessage(QStringLiteral("Removed '%1'.").arg(name), false);
    impl_->notifyChanged();
}

void ImageAttachments::clear() {
    if (impl_->entries.isEmpty()) return;
    impl_->entries.clear();
    impl_->rebuildStrip();
    impl_->refresh();
    impl_->setMessage(QString(), false);
    impl_->notifyChanged();
}

void ImageAttachments::setChangeCallback(ChangeCallback callback) {
    impl_->changeCallback = std::move(callback);
}

void ImageAttachments::setMessageCallback(MessageCallback callback) {
    impl_->messageCallback = std::move(callback);
}

QString ImageAttachments::lastError() const {
    return impl_->lastError;
}

void ImageAttachments::setDropHighlight(bool active) {
    if (impl_->highlight == active) return;
    impl_->highlight = active;
    update();
}

bool ImageAttachments::dropHighlight() const {
    return impl_->highlight;
}

void ImageAttachments::dragEnterEvent(QDragEnterEvent* event) {
    if (acceptsMimeData(event->mimeData())) {
        impl_->highlight = true;
        update();
        event->setDropAction(Qt::CopyAction);
        event->accept();
    } else {
        event->ignore();
    }
}

void ImageAttachments::dragMoveEvent(QDragMoveEvent* event) {
    if (acceptsMimeData(event->mimeData())) {
        if (!impl_->highlight) {
            impl_->highlight = true;
            update();
        }
        event->setDropAction(Qt::CopyAction);
        event->accept();
    } else {
        event->ignore();
    }
}

void ImageAttachments::dragLeaveEvent(QDragLeaveEvent* event) {
    impl_->highlight = false;
    update();
    event->accept();
}

void ImageAttachments::dropEvent(QDropEvent* event) {
    impl_->highlight = false;
    update();
    if (!acceptsMimeData(event->mimeData())) {
        event->ignore();
        return;
    }
    // We only read the source; never imply a move/delete to the drag source.
    if (acceptDrop(event->mimeData())) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
    } else {
        event->ignore();
    }
}

void ImageAttachments::keyPressEvent(QKeyEvent* event) {
    if (event->matches(QKeySequence::Paste)) {
        pasteFromClipboard();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void ImageAttachments::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    const QRectF card = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    painter.setBrush(impl_->theme.sheet);
    painter.setPen(QPen(impl_->highlight ? impl_->theme.accent : impl_->theme.rule,
                        impl_->highlight ? 2.0 : 1.0));
    painter.drawRoundedRect(card, 8.0, 8.0);
    if (impl_->highlight) {
        QColor tint = impl_->theme.selection;
        tint.setAlpha(120);
        painter.setPen(Qt::NoPen);
        painter.setBrush(tint);
        painter.drawRoundedRect(card.adjusted(1.5, 1.5, -1.5, -1.5), 7.0, 7.0);
    }
}

}  // namespace pc::qtstudio
