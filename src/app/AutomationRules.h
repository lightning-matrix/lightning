#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>

class FollowUpController;

// Bounded local rules for personal organisation. A rule can only set one of
// the local follow-up marks ("Needs reply" / "Waiting"); it can never send,
// redact, invite or call any other account action. Rules are evaluated only
// for events sync already delivered, hold no message bodies, and never cause
// another evaluation, so a run is finite and a replay is deterministic.
class AutomationRulesController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantList rules READ rules NOTIFY changed)
    Q_PROPERTY(QVariantList runLog READ runLog NOTIFY changed)
    Q_PROPERTY(bool paused READ paused WRITE setPaused NOTIFY pausedChanged)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(int revision READ revision NOTIFY changed)

public:
    static constexpr int kMaxRules = 50;
    static constexpr int kMaxActionsPerEvent = 4;
    static constexpr int kMaxRunLog = 200;

    struct Rule {
        QString id;
        QString name;
        QString contains;
        QString roomId;
        QString action;
        bool enabled = true;
    };
    struct LogEntry {
        QString ruleId;
        QString ruleName;
        QString roomId;
        QString eventId;
        QString action;
        qint64 atMs = 0;
    };

    explicit AutomationRulesController(QObject *parent = nullptr);
    void setFollowUps(FollowUpController *followUps);
    void openFor(const QString &filePath);
    void close();
    QString filePath() const { return m_path; }

    QVariantList rules() const;
    QVariantList runLog() const;
    QVector<Rule> entries() const { return m_rules; }
    bool paused() const { return m_paused; }
    void setPaused(bool paused);
    QString error() const { return m_error; }
    int revision() const { return m_revision; }

    Q_INVOKABLE QString addRule(const QString &name, const QString &contains,
                                const QString &roomId, const QString &action);
    Q_INVOKABLE void removeRule(const QString &id);
    Q_INVOKABLE void setRuleEnabled(const QString &id, bool enabled);
    Q_INVOKABLE void clearLog();

    // Simulates one candidate rule against a sample. It changes no mark, no
    // log and no rule; the answer is the same for the same input.
    Q_INVOKABLE QVariantMap previewRule(const QString &contains,
                                        const QString &roomId,
                                        const QString &action,
                                        const QString &sampleRoomId,
                                        const QString &sampleBody) const;

    void observe(const QString &roomId, const QString &eventId,
                 const QString &rootId, const QString &body);

Q_SIGNALS:
    void changed();
    void pausedChanged();

private:
    static bool validAction(const QString &action);
    static bool validRoomId(const QString &roomId);
    bool matches(const Rule &rule, const QString &roomId,
                 const QString &body) const;
    void load();
    void write();
    void bump();
    void appendLog(const Rule &rule, const QString &roomId,
                   const QString &eventId);

    FollowUpController *m_followUps = nullptr;
    QString m_path;
    QVector<Rule> m_rules;
    QVector<LogEntry> m_log;
    bool m_paused = false;
    QString m_error;
    int m_revision = 0;
};
