#pragma once

#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>

#include <functional>
#include <utility>

// Per-(account, room) saved scroll positions: room id, event id, offset, rows
// from newest. No message content. One store is shared by every pane's
// PaginationController; keys and the file format are the controller's.
class ScrollAnchorStore : public QObject
{
    Q_OBJECT
public:
    struct Anchor {
        QString eventId;
        qreal pixelOffset = 0;
        bool followingLatest = true;
        // Rows between the anchor and the newest row when saved; -1 unknown.
        int rowsFromNewest = -1;
    };
    // Where an account keeps its saved positions. Unset, positions live in
    // memory only.
    using AnchorFileResolver = std::function<QString(const QString &userId)>;
    static constexpr int kMaxAnchors = 64;

    explicit ScrollAnchorStore(QObject *parent = nullptr);
    ~ScrollAnchorStore() override;

    void setAnchorFileResolver(AnchorFileResolver resolver)
    { m_anchorFile = std::move(resolver); }
    // Off, nothing is written or read, but forgetAccount still deletes the file.
    void setPersistence(bool on) { m_anchorsPersist = on; }
    void flush();

    void load(const QString &userId);
    bool isForgotten(const QString &userId) const
    { return m_anchorsForgotten.contains(userId); }
    const QHash<QString, Anchor> &anchors() const { return m_anchors; }
    void save(const QString &key, const Anchor &anchor);
    void forgetAccount(const QString &userId);

private:
    QHash<QString, Anchor> m_anchors;
    AnchorFileResolver m_anchorFile;
    bool m_anchorsPersist = true;
    QSet<QString> m_anchorsLoaded;
    QSet<QString> m_anchorsDirty;
    // A late save must not put a signed-out account's file back.
    QSet<QString> m_anchorsForgotten;
    QTimer m_anchorSaveTimer;
};
