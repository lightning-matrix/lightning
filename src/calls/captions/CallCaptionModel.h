#pragma once

#include "calls/captions/CaptionTypes.h"

#include <QAbstractListModel>
#include <QElapsedTimer>
#include <QVector>

#include <functional>

class CallCaptionModel : public QAbstractListModel
{
    Q_OBJECT

public:
    enum Role {
        TextRole = Qt::UserRole + 1,
        FinalRole,
        StartMsRole,
        SequenceRole,
    };
    Q_ENUM(Role)

    static constexpr int kMaxSegments = 200;
    static constexpr qint64 kMaxHistoryMs = 120 * 1000;

    using RetentionClock = std::function<qint64()>;

    explicit CallCaptionModel(QObject *parent = nullptr);

    void setRetentionClock(RetentionClock clock);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index,
                  int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void append(const CaptionSegment &segment);
    void dropProvisional();
    void removeProvisional(const CaptionStreamId &id, quint64 sequence);
    void clear();
    void expire();

    const QVector<CaptionSegment> &segments() const { return m_segments; }

private:
    int provisionalRow(const CaptionSegment &segment) const;
    qint64 nowMs() const;
    void removeFirst();

    QVector<CaptionSegment> m_segments;
    QVector<qint64> m_spanMs;
    QVector<qint64> m_insertedMs;
    QElapsedTimer m_elapsed;
    RetentionClock m_clock;
    qint64 m_lastSpanMs = 0;
    qint64 m_lastLocalMs = 0;
};
