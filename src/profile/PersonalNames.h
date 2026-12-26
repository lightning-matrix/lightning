#pragma once

#include "profile/PersonalNameLookup.h"

#include <QHash>
#include <QMap>
#include <QObject>
#include <QString>
#include <QVariantMap>

#include <functional>

class MatrixClient;

// The names this account gave other people. They are shown only to this account
// and must never reach sent, copied, exported or logged text.
class PersonalNames : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool supported READ supported NOTIFY stateChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    Q_PROPERTY(QString error READ error NOTIFY stateChanged)
    // Read in a binding beside shown(): a call alone does not make it re-run.
    Q_PROPERTY(int revision READ revision NOTIFY revisionChanged)
    Q_PROPERTY(int maxLength READ maxLength CONSTANT)

public:
    using MirrorLoad = std::function<QVariantMap(const QString &accountUserId)>;
    using MirrorSave = std::function<void(const QString &accountUserId,
                                          const QVariantMap &names)>;

    static constexpr int kMaxNameLength = 80;
    static const QString &eventType();

    explicit PersonalNames(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    void setMirror(MirrorLoad load, MirrorSave save);

    bool supported() const;
    bool busy() const { return m_busy; }
    QString error() const { return m_error; }
    int revision() const { return m_revision; }
    int maxLength() const { return kMaxNameLength; }
    int count() const { return int(m_shown.size()); }

    Q_INVOKABLE QString nameFor(const QString &userId) const;
    Q_INVOKABLE QString shown(const QString &userId, const QString &fallback) const;
    Q_INVOKABLE bool has(const QString &userId) const;
    // Someone else, on an account that can keep a name.
    Q_INVOKABLE bool canName(const QString &userId) const;
    // The room's title as shown: the personal name only where the title is
    // certainly the other person's own name.
    Q_INVOKABLE QString roomTitle(const QString &roomId, const QString &title) const;
    QList<PersonalNameMatch> matching(const QString &query) const;
    // Text that finds a personal name must not be sent to a server.
    Q_INVOKABLE bool matches(const QString &query) const;
    // True when the change was started; saved() or error() tells how it ended.
    Q_INVOKABLE bool set(const QString &userId, const QString &name);
    Q_INVOKABLE bool remove(const QString &userId);
    Q_INVOKABLE void clearError();
    Q_INVOKABLE void refresh();

Q_SIGNALS:
    // An empty id means several names changed at once.
    void changed(const QString &userId);
    void revisionChanged();
    void stateChanged();
    void saved(const QString &userId);

private:
    using Names = QMap<QString, QString>;

    static bool parse(const QVariantMap &content, bool present, Names &out);
    static QVariantMap content(const Names &names);
    static bool fits(const Names &names);

    void startSession(const QString &userId);
    void reset();
    void adopt(const Names &names, bool saveMirror);
    bool change(const QString &userId, const QString &name);
    void readForWrite();
    void onRead(bool present, const QVariantMap &content);
    void onReadFailed(const QString &category);
    void onWritten(bool ok, const QString &category);
    void mergeAndWrite(Names names);
    void finish(const QString &error);
    bool sessionCurrent() const;

    MatrixClient *m_client = nullptr;
    MirrorLoad m_mirrorLoad;
    MirrorSave m_mirrorSave;
    QString m_userId;
    Names m_names;
    QHash<QString, QString> m_shown;
    Names m_writing;
    QString m_changeUser;
    QString m_changeName;
    QString m_error;
    int m_revision = 0;
    int m_pendingReads = 0;
    bool m_busy = false;
    bool m_fetchingForWrite = false;
    bool m_staleRetried = false;
    bool m_reloadOwed = false;
};
