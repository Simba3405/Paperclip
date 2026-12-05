// paperclip/src/qt_studio/run_insights.cpp
//
// See run_insights.h for the data contract and integration notes.
//
// This translation unit is self-contained: it includes only Qt and the module
// header. It has no Q_OBJECT, no AUTOMOC requirement and no build-system edits.
// Every visible tool row, duration, status and token count originates from a
// caller-supplied value; the widgets never estimate or invent one.
#include "run_insights.h"
#include "i18n.h"

#include <QAbstractItemModel>
#include <QAbstractItemView>
#include <QAbstractListModel>
#include <QByteArray>
#include <QColor>
#include <QDateTime>
#include <QEvent>
#include <QFont>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QLabel>
#include <QListView>
#include <QLocale>
#include <QModelIndex>
#include <QPainter>
#include <QPalette>
#include <QScrollBar>
#include <QSizePolicy>
#include <QStringList>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QVBoxLayout>
#include <QVariant>

#include <algorithm>
#include <utility>

// Localisation short-hand (see qt_studio/i18n.h).
namespace i18n = pc::qtstudio;

namespace pc::qtstudio {
namespace {

constexpr int kToolRowHeight = 46;
constexpr int kMaxRowsLimit = 10000;

struct InsightColors {
    bool dark = false;
    QColor card;
    QColor rule;
    QColor ink;
    QColor secondary;
    QColor muted;
    QColor accent;
    QColor selection;
    QColor running;
    QColor ok;
    QColor failed;
    QColor cancelled;
};

InsightColors colorsFor(const QPalette& palette) {
    const bool dark = palette.color(QPalette::Window).lightness() < 128;
    InsightColors c;
    c.dark = dark;
    if (dark) {
        c.card = QColor("#2A3033");
        c.rule = QColor("#414B50");
        c.ink = QColor("#EDF0EC");
        c.secondary = QColor("#BAC5C0");
        c.muted = QColor("#83918F");
        c.accent = QColor("#82D0BB");
        c.selection = QColor("#28453D");
        c.running = QColor("#E0B45C");
        c.ok = QColor("#82D0BB");
        c.failed = QColor("#FFAAA5");
        c.cancelled = QColor("#9AA6A2");
    } else {
        c.card = QColor("#FFFDF6");
        c.rule = QColor("#DBD6C9");
        c.ink = QColor("#20292B");
        c.secondary = QColor("#52605E");
        c.muted = QColor("#777B70");
        c.accent = QColor("#216457");
        c.selection = QColor("#DCECE6");
        c.running = QColor("#A9661A");
        c.ok = QColor("#27624F");
        c.failed = QColor("#A53A34");
        c.cancelled = QColor("#6F7773");
    }
    return c;
}

QColor statusColor(ToolStatus status, const InsightColors& c) {
    switch (status) {
    case ToolStatus::Running:
        return c.running;
    case ToolStatus::Succeeded:
        return c.ok;
    case ToolStatus::Failed:
        return c.failed;
    case ToolStatus::Cancelled:
        return c.cancelled;
    }
    return c.muted;
}

// Stable muted hue per tool name. Deliberately independent of the process-wide
// qHash seed so the same tool keeps the same trace colour across runs.
QColor toolHue(const QString& name, const InsightColors& c) {
    static const QColor lightHues[] = {
        QColor("#216457"), QColor("#8A5A2B"), QColor("#5B6478"),
        QColor("#7C4A6E"), QColor("#3E6B73"),
    };
    static const QColor darkHues[] = {
        QColor("#82D0BB"), QColor("#D8B36A"), QColor("#A9B6C4"),
        QColor("#C79AC0"), QColor("#8CC7CE"),
    };
    if (name.isEmpty()) return c.muted;
    quint32 hash = 2166136261u;
    const QByteArray bytes = name.toUtf8();
    for (char ch : bytes) {
        hash ^= static_cast<quint8>(ch);
        hash *= 16777619u;
    }
    return (c.dark ? darkHues : lightHues)[static_cast<int>(hash % 5u)];
}

QString displayName(const QString& name) {
    const QString simplified = name.simplified();
    return simplified.isEmpty() ? QStringLiteral("(unnamed tool)") : simplified;
}

QString singleLine(QString text) {
    text = text.simplified();
    if (text.size() > 2000) text = text.left(2000) + QChar(0x2026);
    return text;
}

QString formatDuration(qint64 ms) {
    if (ms < 0) return QStringLiteral("\u2014");
    if (ms < 1000) return QStringLiteral("%1 ms").arg(ms);
    const qint64 seconds = ms / 1000;
    if (seconds < 10) return QStringLiteral("%1 s").arg(QString::number(ms / 1000.0, 'f', 1));
    if (seconds < 60) return QStringLiteral("%1 s").arg(seconds);
    const qint64 minutes = seconds / 60;
    const qint64 remainder = seconds % 60;
    if (minutes < 60) {
        return QStringLiteral("%1m %2s").arg(minutes).arg(remainder, 2, 10, QLatin1Char('0'));
    }
    const qint64 hours = minutes / 60;
    return QStringLiteral("%1h %2m").arg(hours).arg(minutes % 60);
}

QString formatTokens(qint64 value) {
    if (value < 0) return QStringLiteral("\u2014");
    return QLocale(QLocale::English, QLocale::UnitedStates).toString(value);
}

QString stamp(qint64 epochMs) {
    if (epochMs <= 0) return QStringLiteral("\u2014");
    return QDateTime::fromMSecsSinceEpoch(epochMs).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
}

QFont monoFont(qreal pointSize, QFont::Weight weight) {
    QFont font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    font.setPointSizeF(pointSize);
    font.setWeight(weight);
    return font;
}

// A widget stylesheet (used for live re-theming) beats the host's application
// stylesheet, so restate the fixed family explicitly for token values.
QString qssFixedFamily() {
    const QString family = QFontDatabase::systemFont(QFontDatabase::FixedFont).family();
    if (family.isEmpty()) return {};
    QString escaped = family;
    escaped.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    escaped.replace(QLatin1Char('"'), QStringLiteral("\\\""));
    return QStringLiteral("font-family: \"%1\"; ").arg(escaped);
}

QString toolTipFor(const ToolTrace& trace, qint64 now);

enum TraceRole {
    IdRole = Qt::UserRole + 1,
    NameRole,
    DetailRole,
    StartRole,
    EndRole,
    StatusRole,
    DurationRole,
};

struct TraceEntry {
    ToolTrace trace;
    quint64 seq = 0;
};

class TraceModel final : public QAbstractListModel {
public:
    explicit TraceModel(QObject* parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex& parent = QModelIndex()) const override {
        return parent.isValid() ? 0 : static_cast<int>(m_entries.size());
    }

    QVariant data(const QModelIndex& index, int role) const override {
        if (!index.isValid() || index.row() < 0 ||
            index.row() >= static_cast<int>(m_entries.size())) {
            return {};
        }
        const ToolTrace& trace = m_entries.at(index.row()).trace;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        switch (role) {
        case Qt::DisplayRole:
        case Qt::AccessibleTextRole:
            return displayName(trace.name) + QStringLiteral(" \u00b7 ") +
                   toolStatusName(trace.status) + QStringLiteral(" \u00b7 ") +
                   formatDuration(trace.durationMs(now));
        case Qt::ToolTipRole:
            return toolTipFor(trace, now);
        case IdRole:
            return trace.id;
        case NameRole:
            return trace.name;
        case DetailRole:
            return trace.detail;
        case StartRole:
            return trace.startedAtMs;
        case EndRole:
            return trace.endedAtMs;
        case StatusRole:
            return static_cast<int>(trace.status);
        case DurationRole:
            return trace.durationMs(now);
        default:
            return {};
        }
    }

    Qt::ItemFlags flags(const QModelIndex& index) const override {
        if (!index.isValid()) return Qt::NoItemFlags;
        return Qt::ItemIsEnabled | Qt::ItemIsSelectable;
    }

    QString upsert(const ToolTrace& input) {
        ToolTrace trace = input;
        if (trace.id.isEmpty()) {
            do {
                trace.id = QStringLiteral("tool-%1").arg(m_nextGeneratedId++);
            } while (rowForId(trace.id) >= 0);
        }

        const int existing = rowForId(trace.id);
        if (existing >= 0) {
            TraceEntry& entry = m_entries[existing];
            const ToolTrace& old = entry.trace;
            const bool changed = old.name != trace.name || old.detail != trace.detail ||
                                 old.startedAtMs != trace.startedAtMs ||
                                 old.endedAtMs != trace.endedAtMs ||
                                 old.status != trace.status;
            if (changed) {
                entry.trace = trace;
                const QModelIndex changedIndex = index(existing, 0);
                emit dataChanged(changedIndex, changedIndex, QList<int>());
            }
            return trace.id;
        }

        TraceEntry entry;
        entry.trace = trace;
        entry.seq = m_nextSeq++;

        int row = 0;
        while (row < static_cast<int>(m_entries.size()) && !before(entry, m_entries.at(row))) {
            ++row;
        }
        beginInsertRows(QModelIndex(), row, row);
        m_entries.insert(row, entry);
        endInsertRows();
        prune();
        return trace.id;
    }

    bool finish(const QString& id, ToolStatus status, qint64 endedAtMs) {
        const int row = rowForId(id);
        if (row < 0) return false;
        TraceEntry& entry = m_entries[row];
        if (entry.trace.status == status && entry.trace.endedAtMs == endedAtMs) return true;
        entry.trace.status = status;
        entry.trace.endedAtMs = endedAtMs;
        const QModelIndex changedIndex = index(row, 0);
        emit dataChanged(changedIndex, changedIndex, QList<int>());
        return true;
    }

    void clear() {
        if (m_entries.isEmpty()) {
            m_dropped = 0;
            return;
        }
        beginResetModel();
        m_entries.clear();
        m_dropped = 0;
        endResetModel();
    }

    void setMaxRows(int maxRows) {
        maxRows = qBound(1, maxRows, kMaxRowsLimit);
        if (maxRows == m_maxRows) return;
        m_maxRows = maxRows;
        prune();
    }

    int maxRows() const { return m_maxRows; }
    int droppedCount() const { return m_dropped; }

    QList<ToolTrace> traces() const {
        QList<ToolTrace> out;
        out.reserve(m_entries.size());
        for (const TraceEntry& entry : m_entries) out.append(entry.trace);
        return out;
    }

    bool trace(const QString& id, ToolTrace* out) const {
        const int row = rowForId(id);
        if (row < 0) return false;
        if (out) *out = m_entries.at(row).trace;
        return true;
    }

    int count(ToolStatus status) const {
        int total = 0;
        for (const TraceEntry& entry : m_entries) {
            if (entry.trace.status == status) ++total;
        }
        return total;
    }

    QString idAt(int row) const {
        if (row < 0 || row >= static_cast<int>(m_entries.size())) return {};
        return m_entries.at(row).trace.id;
    }

    int rowForId(const QString& id) const {
        if (id.isEmpty()) return -1;
        for (int i = 0; i < static_cast<int>(m_entries.size()); ++i) {
            if (m_entries.at(i).trace.id == id) return i;
        }
        return -1;
    }

private:
    static bool before(const TraceEntry& a, const TraceEntry& b) {
        const qint64 aStart = a.trace.startedAtMs;
        const qint64 bStart = b.trace.startedAtMs;
        if (aStart <= 0 && bStart <= 0) return a.seq < b.seq;
        if (aStart <= 0) return false;
        if (bStart <= 0) return true;
        if (aStart != bStart) return aStart < bStart;
        return a.seq < b.seq;
    }

    void prune() {
        while (static_cast<int>(m_entries.size()) > m_maxRows) {
            int victim = -1;
            for (int i = 0; i < static_cast<int>(m_entries.size()); ++i) {
                if (m_entries.at(i).trace.status != ToolStatus::Running) {
                    victim = i;
                    break;
                }
            }
            if (victim < 0) victim = 0;
            beginRemoveRows(QModelIndex(), victim, victim);
            m_entries.removeAt(victim);
            endRemoveRows();
            ++m_dropped;
        }
    }

    QList<TraceEntry> m_entries;
    quint64 m_nextSeq = 1;
    quint64 m_nextGeneratedId = 1;
    int m_maxRows = 300;
    int m_dropped = 0;
};

QString toolTipFor(const ToolTrace& trace, qint64 now) {
    QString detail = trace.detail;
    if (detail.size() > 1200) detail = detail.left(1200) + QChar(0x2026);
    detail = detail.toHtmlEscaped();
    detail.replace(QLatin1Char('\n'), QStringLiteral("<br/>"));
    detail.remove(QLatin1Char('\r'));

    QString tip = QStringLiteral("<b>") + displayName(trace.name).toHtmlEscaped() +
                  QStringLiteral("</b>");
    if (!detail.trimmed().isEmpty()) tip += QStringLiteral("<br/>") + detail;
    tip += QStringLiteral("<br/>status: ") + toolStatusName(trace.status).toHtmlEscaped();
    tip += QStringLiteral("<br/>started: ") + stamp(trace.startedAtMs);
    if (trace.endedAtMs >= 0) tip += QStringLiteral("<br/>ended: ") + stamp(trace.endedAtMs);
    const qint64 duration = trace.durationMs(now);
    if (duration >= 0) tip += QStringLiteral("<br/>duration: ") + formatDuration(duration);
    if (!trace.id.isEmpty()) tip += QStringLiteral("<br/>id: ") + trace.id.toHtmlEscaped();
    return tip;
}

class TraceDelegate final : public QStyledItemDelegate {
public:
    explicit TraceDelegate(const QWidget* themeSource, QObject* parent)
        : QStyledItemDelegate(parent), m_themeSource(themeSource) {}

    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const override {
        return QSize(240, kToolRowHeight);
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);

        const InsightColors colors = colorsFor(m_themeSource->palette());
        const QRect row = option.rect.adjusted(4, 2, -4, -2);
        if (row.isEmpty()) {
            painter->restore();
            return;
        }

        const bool selected = (option.state & QStyle::State_Selected) != 0;
        const bool hovered = (option.state & QStyle::State_MouseOver) != 0;
        if (selected) {
            painter->setPen(Qt::NoPen);
            painter->setBrush(colors.selection);
            painter->drawRoundedRect(row, 5, 5);
        } else if (hovered) {
            QColor hover = colors.selection;
            hover.setAlpha(colors.dark ? 70 : 90);
            painter->setPen(Qt::NoPen);
            painter->setBrush(hover);
            painter->drawRoundedRect(row, 5, 5);
        }

        const QString rawName = index.data(NameRole).toString();
        const QString name = displayName(rawName);
        const QString detail = singleLine(index.data(DetailRole).toString());
        const ToolStatus status = static_cast<ToolStatus>(index.data(StatusRole).toInt());
        const qint64 duration = index.data(DurationRole).toLongLong();

        const qreal base = option.font.pointSizeF() > 0 ? option.font.pointSizeF() : 10.0;
        QFont nameFont = option.font;
        nameFont.setBold(true);
        nameFont.setPointSizeF(std::max<qreal>(9.0, base));
        QFont detailFont = option.font;
        detailFont.setPointSizeF(std::max<qreal>(8.0, base - 1.5));
        QFont durationFont = option.font;
        durationFont.setPointSizeF(std::max<qreal>(8.5, base - 1.0));
        durationFont.setWeight(QFont::DemiBold);
        QFont statusFont = option.font;
        statusFont.setPointSizeF(std::max<qreal>(8.0, base - 1.5));

        const int leftPad = 16;
        const int rightPad = 10;
        const int rightReserve = 84;
        const int rightLeft = row.right() - rightPad - rightReserve;
        const int textWidth = std::max(24, rightLeft - (row.left() + leftPad) - 8);

        // A stable colour stripe identifies the tool; the status word carries
        // the state colour. Both come from real data, never from a row index.
        const QColor hue = rawName.isEmpty() ? colors.muted : toolHue(rawName, colors);
        painter->setPen(Qt::NoPen);
        painter->setBrush(hue);
        painter->drawRoundedRect(QRectF(row.left() + 5, row.top() + 9, 3, row.height() - 18),
                                 1.5, 1.5);

        const QRect nameRect(row.left() + leftPad, row.top() + 3, textWidth, 20);
        const QRect detailRect(row.left() + leftPad, row.top() + 21, textWidth, 18);
        const QRect rightRect(rightLeft, row.top() + 3, rightReserve, 20);
        const QRect statusRect(rightLeft, row.top() + 21, rightReserve, 18);

        painter->setFont(nameFont);
        painter->setPen(colors.ink);
        painter->drawText(nameRect, Qt::AlignLeft | Qt::AlignVCenter,
                          QFontMetrics(nameFont).elidedText(name, Qt::ElideRight, nameRect.width()));

        painter->setFont(detailFont);
        painter->setPen(colors.secondary);
        const QString detailText = detail.isEmpty() ? QStringLiteral("\u2014") : detail;
        painter->drawText(detailRect, Qt::AlignLeft | Qt::AlignVCenter,
                          QFontMetrics(detailFont)
                              .elidedText(detailText, Qt::ElideRight, detailRect.width()));

        painter->setFont(durationFont);
        painter->setPen(duration < 0 ? colors.muted : colors.ink);
        painter->drawText(rightRect, Qt::AlignRight | Qt::AlignVCenter,
                          formatDuration(duration));

        painter->setFont(statusFont);
        const QColor stateColor = statusColor(status, colors);
        painter->setPen(stateColor);
        const QString statusText = toolStatusName(status);
        const QFontMetrics statusMetrics(statusFont);
        painter->drawText(statusRect, Qt::AlignRight | Qt::AlignVCenter, statusText);
        const int statusWidth = statusMetrics.horizontalAdvance(statusText);
        const qreal dotX = statusRect.right() - statusWidth - 7;
        if (dotX > rightLeft + 2) {
            painter->setPen(Qt::NoPen);
            painter->setBrush(stateColor);
            painter->drawEllipse(QPointF(dotX, statusRect.center().y()), 2.5, 2.5);
        }

        QColor separator = colors.rule;
        separator.setAlpha(colors.dark ? 140 : 180);
        painter->setPen(QPen(separator, 1));
        painter->drawLine(QPointF(row.left() + leftPad, row.bottom() + 0.5),
                          QPointF(row.right() - rightPad, row.bottom() + 0.5));

        if (selected && (option.state & QStyle::State_HasFocus) != 0) {
            QColor focus = colors.accent;
            focus.setAlpha(170);
            painter->setBrush(Qt::NoBrush);
            painter->setPen(QPen(focus, 1));
            painter->drawRoundedRect(row.adjusted(0, 0, -1, -1), 5, 5);
        }

        painter->restore();
    }

private:
    const QWidget* m_themeSource;
};

class TraceView final : public QListView {
public:
    explicit TraceView(QWidget* parent = nullptr) : QListView(parent) {}

protected:
    void paintEvent(QPaintEvent* event) override {
        QListView::paintEvent(event);
        if (model() && model()->rowCount() > 0) return;

        QPainter painter(viewport());
        painter.setPen(colorsFor(palette()).muted);
        QFont font = this->font();
        if (font.pointSizeF() > 0) font.setPointSizeF(std::max<qreal>(9.0, font.pointSizeF()));
        painter.setFont(font);
        painter.drawText(viewport()->rect().adjusted(18, 8, -18, -8),
                         Qt::AlignCenter | Qt::TextWordWrap,
                         QStringLiteral("No tool calls yet"));
    }
};

TraceModel* traceModelOf(QListView* view) {
    return view ? static_cast<TraceModel*>(view->model()) : nullptr;
}

}  // namespace

// ---------------------------------------------------------------------------
// ToolTrace / TokenUsage helpers
// ---------------------------------------------------------------------------

QString toolStatusName(ToolStatus status) {
    switch (status) {
    case ToolStatus::Running:
        return QStringLiteral("running");
    case ToolStatus::Succeeded:
        return QStringLiteral("ok");
    case ToolStatus::Failed:
        return QStringLiteral("failed");
    case ToolStatus::Cancelled:
        return QStringLiteral("cancelled");
    }
    return QStringLiteral("unknown");
}

qint64 ToolTrace::durationMs(qint64 nowMs) const {
    if (startedAtMs <= 0) return -1;
    if (status == ToolStatus::Running) {
        const qint64 end = endedAtMs >= startedAtMs ? endedAtMs : nowMs;
        return end >= startedAtMs ? end - startedAtMs : -1;
    }
    return endedAtMs >= startedAtMs ? endedAtMs - startedAtMs : -1;
}

qint64 TokenUsage::total() const {
    if (input < 0 || output < 0) return -1;
    return input + output;
}

// ---------------------------------------------------------------------------
// ToolTimeline
// ---------------------------------------------------------------------------

ToolTimeline::ToolTimeline(QWidget* parent) : QWidget(parent) {
    m_tickTimer = new QTimer(this);
    m_tickTimer->setInterval(500);
    buildUi();
    QObject::connect(m_tickTimer, &QTimer::timeout, this, [this]() {
        if (m_view) m_view->viewport()->update();
    });
    applyTheme();
}

ToolTimeline::~ToolTimeline() = default;

void ToolTimeline::buildUi() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    m_card = new QFrame(this);
    m_card->setObjectName(QStringLiteral("runInsightsCard"));
    m_card->setAttribute(Qt::WA_StyledBackground, true);
    auto* cardLayout = new QVBoxLayout(m_card);
    cardLayout->setContentsMargins(12, 8, 8, 8);
    cardLayout->setSpacing(6);

    auto* header = new QHBoxLayout();
    header->setContentsMargins(0, 0, 4, 0);
    header->setSpacing(8);
    m_title = new QLabel(QStringLiteral("TOOLS"), m_card);
    QFont titleFont = m_title->font();
    titleFont.setPointSizeF(9.0);
    titleFont.setBold(true);
    titleFont.setLetterSpacing(QFont::AbsoluteSpacing, 0.8);
    m_title->setFont(titleFont);
    m_counts = new QLabel(QStringLiteral("0 calls"), m_card);
    m_counts->setTextFormat(Qt::RichText);
    m_counts->setWordWrap(true);
    m_counts->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_counts->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    header->addWidget(m_title);
    header->addWidget(m_counts, 1);
    cardLayout->addLayout(header);

    auto* model = new TraceModel(this);
    auto* view = new TraceView(m_card);
    m_view = view;
    view->setObjectName(QStringLiteral("runInsightsList"));
    view->setAccessibleName(QStringLiteral("Tool timeline"));
    view->setAccessibleDescription(
        QStringLiteral("Chronological tool calls with measured duration and status."));
    view->setModel(model);
    view->setItemDelegate(new TraceDelegate(this, view));
    view->setFrameShape(QFrame::NoFrame);
    view->setSelectionMode(QAbstractItemView::SingleSelection);
    view->setSelectionBehavior(QAbstractItemView::SelectRows);
    view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    view->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    view->setUniformItemSizes(true);
    view->setWordWrap(false);
    view->setMouseTracking(true);
    view->setFocusPolicy(Qt::StrongFocus);
    view->setMinimumHeight(120);
    view->viewport()->setAutoFillBackground(false);
    cardLayout->addWidget(view, 1);
    root->addWidget(m_card, 1);

    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setMinimumWidth(280);
    setMinimumHeight(160);
    setAccessibleName(QStringLiteral("Tool timeline panel"));

    QObject::connect(model, &QAbstractItemModel::rowsAboutToBeInserted, this,
                     [this](const QModelIndex&, int, int) {
                         if (!m_view) return;
                         QScrollBar* bar = m_view->verticalScrollBar();
                         m_followTail = bar->value() >= bar->maximum() - 2;
                     });
    QObject::connect(model, &QAbstractItemModel::rowsInserted, this,
                     [this](const QModelIndex&, int, int) {
                         if (m_view && m_followTail) m_view->scrollToBottom();
                         refreshHeader();
                         ensureTicker();
                     });
    QObject::connect(model, &QAbstractItemModel::rowsRemoved, this,
                     [this](const QModelIndex&, int, int) {
                         refreshHeader();
                         ensureTicker();
                         if (m_view && m_view->model() && m_view->model()->rowCount() == 0) {
                             m_view->scrollToTop();
                         }
                     });
    QObject::connect(model, &QAbstractItemModel::dataChanged, this,
                     [this](const QModelIndex&, const QModelIndex&, const QList<int>&) {
                         refreshHeader();
                         ensureTicker();
                         if (m_view) m_view->viewport()->update();
                     });
    QObject::connect(model, &QAbstractItemModel::modelReset, this, [this]() {
        m_followTail = true;
        refreshHeader();
        ensureTicker();
        if (m_view) m_view->scrollToTop();
    });
    QObject::connect(m_view->selectionModel(), &QItemSelectionModel::selectionChanged, this,
                     [this](const QItemSelection&, const QItemSelection&) {
                         onSelectionChanged();
                     });
}

void ToolTimeline::applyTheme() {
    if (m_theming) return;
    m_theming = true;

    const InsightColors colors = colorsFor(palette());
    if (m_card) {
        m_card->setStyleSheet(
            QStringLiteral("QFrame#runInsightsCard { background: %1; border: 1px solid %2; "
                           "border-radius: 8px; }")
                .arg(colors.card.name())
                .arg(colors.rule.name()));
    }
    if (m_title) {
        m_title->setStyleSheet(QStringLiteral("color: %1; font-size: 9pt; font-weight: 600;")
                                   .arg(colors.ink.name()));
    }
    if (m_counts) {
        m_counts->setStyleSheet(QStringLiteral("color: %1; font-size: 9pt;")
                                    .arg(colors.secondary.name()));
    }
    if (m_view) {
        m_view->setStyleSheet(
            QStringLiteral("QListView#runInsightsList { background: transparent; border: none; "
                           "padding: 0px; }"
                           "QListView#runInsightsList::item { background: transparent; }"));
        m_view->viewport()->update();
    }
    refreshHeader();
    m_theming = false;
}

void ToolTimeline::refreshHeader() {
    TraceModel* model = traceModelOf(m_view);
    if (!m_counts || !model) return;

    const InsightColors colors = colorsFor(palette());
    const int shown = model->rowCount();
    const int dropped = model->droppedCount();

    QStringList parts;
    if (dropped > 0) {
        parts << QStringLiteral("%1 of %2 shown").arg(shown).arg(shown + dropped);
    } else {
        parts << QStringLiteral("%1 %2")
                     .arg(shown)
                     .arg(shown == 1 ? QStringLiteral("call") : QStringLiteral("calls"));
    }

    const auto chip = [](int number, const QString& label, const QColor& color) {
        return QStringLiteral("<span style=\"color:%1\">%2&nbsp;%3</span>")
            .arg(color.name())
            .arg(number)
            .arg(label);
    };
    const int running = model->count(ToolStatus::Running);
    const int ok = model->count(ToolStatus::Succeeded);
    const int failed = model->count(ToolStatus::Failed);
    const int cancelled = model->count(ToolStatus::Cancelled);
    if (running > 0) parts << chip(running, QStringLiteral("running"), colors.running);
    if (ok > 0) parts << chip(ok, QStringLiteral("ok"), colors.ok);
    if (failed > 0) parts << chip(failed, QStringLiteral("failed"), colors.failed);
    if (cancelled > 0) parts << chip(cancelled, QStringLiteral("cancelled"), colors.cancelled);

    m_counts->setText(parts.join(QStringLiteral(" \u00b7 ")));
    m_counts->setToolTip(
        dropped > 0
            ? QStringLiteral("Showing %1 of %2 tracked tool calls (limit %3).")
                  .arg(shown)
                  .arg(shown + dropped)
                  .arg(model->maxRows())
            : QStringLiteral("Chronological real tool calls; at most %1 retained.")
                  .arg(model->maxRows()));
    if (m_title) {
        m_title->setToolTip(
            QStringLiteral("Chronological real tool calls; at most %1 retained.")
                .arg(model->maxRows()));
    }
}

void ToolTimeline::ensureTicker() {
    if (!m_tickTimer) return;
    TraceModel* model = traceModelOf(m_view);
    const bool running = model && model->count(ToolStatus::Running) > 0;
    if (running && !m_tickTimer->isActive()) {
        m_tickTimer->start();
    } else if (!running && m_tickTimer->isActive()) {
        m_tickTimer->stop();
    }
}

void ToolTimeline::onSelectionChanged() {
    if (m_suppressSelection) return;
    const QString id = selectedToolId();
    if (id == m_emittedSelection) return;
    m_emittedSelection = id;
    if (m_selectionCallback) m_selectionCallback(id);
}

QString ToolTimeline::addTool(const ToolTrace& trace) {
    TraceModel* model = traceModelOf(m_view);
    if (!model) return trace.id;
    const QString id = model->upsert(trace);
    refreshHeader();
    ensureTicker();
    return id;
}

bool ToolTimeline::finishTool(const QString& id, ToolStatus status, qint64 endedAtMs) {
    TraceModel* model = traceModelOf(m_view);
    if (!model) return false;
    const bool updated = model->finish(id, status, endedAtMs);
    if (updated) {
        refreshHeader();
        ensureTicker();
    }
    return updated;
}

void ToolTimeline::clear() {
    TraceModel* model = traceModelOf(m_view);
    if (!model) return;
    model->clear();
    refreshHeader();
    ensureTicker();
}

void ToolTimeline::setMaxRows(int maxRows) {
    TraceModel* model = traceModelOf(m_view);
    if (!model) return;
    model->setMaxRows(maxRows);
    refreshHeader();
}

int ToolTimeline::maxRows() const {
    TraceModel* model = traceModelOf(m_view);
    return model ? model->maxRows() : 300;
}

QList<ToolTrace> ToolTimeline::tools() const {
    TraceModel* model = traceModelOf(m_view);
    return model ? model->traces() : QList<ToolTrace>();
}

bool ToolTimeline::tool(const QString& id, ToolTrace* out) const {
    TraceModel* model = traceModelOf(m_view);
    return model ? model->trace(id, out) : false;
}

int ToolTimeline::count(ToolStatus status) const {
    TraceModel* model = traceModelOf(m_view);
    return model ? model->count(status) : 0;
}

void ToolTimeline::selectTool(const QString& id) {
    if (!m_view || !m_view->selectionModel()) return;
    TraceModel* model = traceModelOf(m_view);
    if (!model) return;

    const int row = id.isEmpty() ? -1 : model->rowForId(id);
    m_suppressSelection = true;
    if (row < 0) {
        m_view->selectionModel()->clearSelection();
        m_view->selectionModel()->clearCurrentIndex();
    } else {
        const QModelIndex index = model->index(row, 0);
        m_view->selectionModel()->setCurrentIndex(
            index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        m_view->scrollTo(index, QAbstractItemView::PositionAtCenter);
    }
    m_suppressSelection = false;
    m_emittedSelection = row < 0 ? QString() : id;
}

QString ToolTimeline::selectedToolId() const {
    if (!m_view || !m_view->selectionModel()) return {};
    TraceModel* model = traceModelOf(m_view);
    if (!model) return {};
    const QModelIndexList selected = m_view->selectionModel()->selectedIndexes();
    if (selected.isEmpty()) return {};
    return model->idAt(selected.first().row());
}

void ToolTimeline::setSelectionCallback(std::function<void(const QString& id)> callback) {
    m_selectionCallback = std::move(callback);
}

void ToolTimeline::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange ||
        event->type() == QEvent::ApplicationPaletteChange) {
        applyTheme();
    }
}

// ---------------------------------------------------------------------------
// TokenDetail
// ---------------------------------------------------------------------------

TokenDetail::TokenDetail(QWidget* parent) : QWidget(parent) {
    buildUi();
    applyTheme();
}

TokenDetail::~TokenDetail() = default;

void TokenDetail::buildUi() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    m_card = new QFrame(this);
    m_card->setObjectName(QStringLiteral("runInsightsCard"));
    m_card->setAttribute(Qt::WA_StyledBackground, true);
    auto* layout = new QVBoxLayout(m_card);
    layout->setContentsMargins(12, 8, 12, 10);
    layout->setSpacing(6);

    auto* header = new QHBoxLayout();
    header->setSpacing(8);
    m_title = new QLabel(QStringLiteral("TOKENS"), m_card);
    QFont titleFont = m_title->font();
    titleFont.setPointSizeF(9.0);
    titleFont.setBold(true);
    titleFont.setLetterSpacing(QFont::AbsoluteSpacing, 0.8);
    m_title->setFont(titleFont);
    m_title->setToolTip(i18n::tr("本轮可用的用量合计，不是上下文占用率或费用。", "Tokens used in this run. Not context occupancy or cost."));
    m_source = new QLabel(m_card);
    header->addWidget(m_title);
    header->addStretch(1);
    header->addWidget(m_source);
    layout->addLayout(header);

    auto* metrics = new QHBoxLayout();
    metrics->setSpacing(0);

    const auto addCell = [this, metrics](const QString& caption, QLabel** captionLabel,
                                         QLabel** valueLabel) {
        auto* cell = new QWidget(m_card);
        auto* cellLayout = new QVBoxLayout(cell);
        cellLayout->setContentsMargins(6, 0, 6, 0);
        cellLayout->setSpacing(2);

        auto* cap = new QLabel(caption, cell);
        QFont capFont = cap->font();
        capFont.setPointSizeF(8.0);
        capFont.setBold(true);
        capFont.setLetterSpacing(QFont::AbsoluteSpacing, 0.8);
        cap->setFont(capFont);

        auto* value = new QLabel(QStringLiteral("\u2014"), cell);
        value->setFont(monoFont(11.0, QFont::DemiBold));
        value->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        value->setTextInteractionFlags(Qt::TextSelectableByMouse);
        value->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
        value->setAccessibleName(caption + QStringLiteral(" tokens"));

        cellLayout->addWidget(cap);
        cellLayout->addWidget(value);
        *captionLabel = cap;
        *valueLabel = value;
        metrics->addWidget(cell, 1);
    };
    const auto addRule = [this, metrics]() {
        auto* rule = new QFrame(m_card);
        rule->setObjectName(QStringLiteral("runInsightRule"));
        rule->setFrameShape(QFrame::NoFrame);
        rule->setAttribute(Qt::WA_StyledBackground, true);
        rule->setFixedWidth(1);
        rule->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
        metrics->addWidget(rule);
    };

    addCell(i18n::tr("输入", "In"), &m_inputCaption, &m_inputValue);
    addRule();
    addCell(i18n::tr("输出", "Out"), &m_outputCaption, &m_outputValue);
    addRule();
    addCell(i18n::tr("缓存", "Cache"), &m_cacheCaption, &m_cacheValue);
    addRule();
    addCell(i18n::tr("合计", "Total"), &m_totalCaption, &m_totalValue);
    layout->addLayout(metrics);

    root->addWidget(m_card, 1);

    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Maximum);
    setAccessibleName(i18n::tr("Token 用量", "Token usage"));
    setAccessibleDescription(i18n::tr("本轮输入、输出、缓存和合计；注明是否包含估算。", "Input, output, cache and total for this run, noting whether estimates are included."));
}

void TokenDetail::applyTheme() {
    if (m_theming) return;
    m_theming = true;

    const InsightColors colors = colorsFor(palette());
    if (m_card) {
        m_card->setStyleSheet(
            QStringLiteral("QFrame#runInsightsCard { background: %1; border: 1px solid %2; "
                           "border-radius: 8px; }"
                           "QFrame#runInsightsCard QFrame#runInsightRule { background: %2; "
                           "border: none; }")
                .arg(colors.card.name())
                .arg(colors.rule.name()));
    }
    if (m_title) {
        m_title->setStyleSheet(QStringLiteral("color: %1; font-size: 9pt; font-weight: 600;")
                                   .arg(colors.ink.name()));
    }
    if (m_source) {
        m_source->setStyleSheet(QStringLiteral("color: %1; font-size: 8pt;")
                                    .arg(colors.muted.name()));
    }
    const QString captionStyle =
        QStringLiteral("color: %1; font-size: 8pt; font-weight: 600;").arg(colors.muted.name());
    if (m_inputCaption) m_inputCaption->setStyleSheet(captionStyle);
    if (m_outputCaption) m_outputCaption->setStyleSheet(captionStyle);
    if (m_cacheCaption) m_cacheCaption->setStyleSheet(captionStyle);
    if (m_totalCaption) m_totalCaption->setStyleSheet(captionStyle);

    refreshValues();
    m_theming = false;
}

void TokenDetail::refreshValues() {
    if (!m_inputValue || !m_outputValue || !m_cacheValue || !m_totalValue) return;
    const InsightColors colors = colorsFor(palette());
    if (m_source) {
        m_source->setText(m_usage.includesEstimates ? i18n::tr("含估算", "incl. est.") : i18n::tr("已上报", "reported"));
        m_source->setToolTip(m_usage.includesEstimates
            ? i18n::tr("输入或输出包含未上报时的本地估算。", "Input or output includes a local estimate for values the provider did not report.")
            : i18n::tr("仅汇总有上报的字段。", "Only provider-reported fields are summarised."));
        m_source->setVisible(m_usage.input >= 0 || m_usage.output >= 0 || m_usage.cache >= 0);
    }
    const QString fixedFamily = qssFixedFamily();
    const auto valueStyle = [&fixedFamily](const QColor& color) {
        return QStringLiteral("color: %1; %2font-size: 11pt; font-weight: 600;")
            .arg(color.name())
            .arg(fixedFamily);
    };
    const auto setValue = [&valueStyle, &colors](QLabel* label, qint64 value,
                                                const QColor& color,
                                                const QString& tooltip,
                                                const QString& missingTooltip) {
        if (!label) return;
        if (value < 0) {
            label->setText(QStringLiteral("\u2014"));
            label->setStyleSheet(valueStyle(colors.muted));
            label->setToolTip(missingTooltip);
        } else {
            const QString text = formatTokens(value);
            label->setText(text);
            label->setStyleSheet(valueStyle(color));
            label->setToolTip(tooltip.arg(text));
        }
    };

    setValue(m_inputValue, m_usage.input, colors.accent,
             QStringLiteral("Input tokens: %1"),
             QStringLiteral("Input tokens were not reported."));
    setValue(m_outputValue, m_usage.output, colors.ink,
             QStringLiteral("Output tokens: %1"),
             QStringLiteral("Output tokens were not reported."));
    setValue(m_cacheValue, m_usage.cache, colors.running,
             QStringLiteral("Cached tokens as reported: %1\n"
                            "Shown separately; not added to TOTAL."),
             QStringLiteral("Cached tokens were not reported."));

    const qint64 total = m_usage.total();
    setValue(m_totalValue, total, colors.ink,
             QStringLiteral("TOTAL = INPUT + OUTPUT = %1"),
             QStringLiteral("TOTAL is not shown because INPUT and/or OUTPUT was not reported."));
}

void TokenDetail::setUsage(const TokenUsage& usage) {
    m_usage = usage;
    refreshValues();
}

void TokenDetail::clear() {
    m_usage = TokenUsage();
    refreshValues();
}

TokenUsage TokenDetail::usage() const {
    return m_usage;
}

void TokenDetail::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange ||
        event->type() == QEvent::ApplicationPaletteChange) {
        applyTheme();
    }
}

}  // namespace pc::qtstudio
