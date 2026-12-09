#include "app/AutomationRules.h"

#include "app/FollowUpController.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QUuid>
#include <QVariantMap>

#include <algorithm>

namespace {
const QString kReply = QStringLiteral("reply");
const QString kWaiting = QStringLiteral("waiting");

bool validId(const QString &id, QChar sigil)
{
    return id.size() > 1 && id.at(0) == sigil && id.size() <= 255
        && !id.contains(QChar(0x1f));
}
}

AutomationRulesController::AutomationRulesController(QObject *parent)
    : QObject(parent)
{
}

void AutomationRulesController::setFollowUps(FollowUpController *followUps)
{
    m_followUps = followUps;
}

bool AutomationRulesController::validAction(const QString &action)
{
    return action == kReply || action == kWaiting;
}

bool AutomationRulesController::validRoomId(const QString &roomId)
{
    return roomId.isEmpty() || validId(roomId, QLatin1Char('!'));
}

void AutomationRulesController::openFor(const QString &filePath)
{
    close();
    m_path = filePath;
    load();
    bump();
}

void AutomationRulesController::close()
{
    const bool had = !m_path.isEmpty() || !m_rules.isEmpty() || !m_log.isEmpty();
    m_path.clear();
    m_rules.clear();
    m_log.clear();
    m_error.clear();
    if (had)
        bump();
}

void AutomationRulesController::bump()
{
    ++m_revision;
    Q_EMIT changed();
}

void AutomationRulesController::load()
{
    m_rules.clear();
    m_log.clear();
    m_error.clear();
    QFile file(m_path);
    if (m_path.isEmpty() || !file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    if (root.value(QStringLiteral("version")).toInt() != 1)
        return;
    for (const QJsonValue &value : root.value(QStringLiteral("rules")).toArray()) {
        const QJsonObject o = value.toObject();
        Rule rule{ o.value(QStringLiteral("id")).toString(),
                   o.value(QStringLiteral("name")).toString(),
                   o.value(QStringLiteral("contains")).toString(),
                   o.value(QStringLiteral("room_id")).toString(),
                   o.value(QStringLiteral("action")).toString(),
                   o.value(QStringLiteral("enabled")).toBool(true) };
        if (rule.id.isEmpty() || rule.id.size() > 64 || rule.name.isEmpty()
            || rule.name.size() > 80 || rule.contains.isEmpty()
            || rule.contains.size() > 200 || !validRoomId(rule.roomId)
            || !validAction(rule.action) || m_rules.size() >= kMaxRules)
            continue;
        m_rules.append(rule);
    }
}

void AutomationRulesController::write()
{
    if (m_path.isEmpty())
        return;
    QJsonArray rules;
    for (const Rule &rule : std::as_const(m_rules)) {
        rules.append(QJsonObject{
            { QStringLiteral("id"), rule.id },
            { QStringLiteral("name"), rule.name },
            { QStringLiteral("contains"), rule.contains },
            { QStringLiteral("room_id"), rule.roomId },
            { QStringLiteral("action"), rule.action },
            { QStringLiteral("enabled"), rule.enabled },
        });
    }
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile file(m_path);
    if (!file.open(QIODevice::WriteOnly)) {
        m_error = tr("Automation rules could not be saved.");
        return;
    }
    file.write(QJsonDocument(QJsonObject{
                    { QStringLiteral("version"), 1 },
                    { QStringLiteral("rules"), rules },
                }).toJson(QJsonDocument::Compact));
    if (!file.commit())
        m_error = tr("Automation rules could not be saved.");
}

QVariantList AutomationRulesController::rules() const
{
    QVariantList out;
    for (const Rule &rule : m_rules) {
        out.append(QVariantMap{
            { QStringLiteral("id"), rule.id },
            { QStringLiteral("name"), rule.name },
            { QStringLiteral("contains"), rule.contains },
            { QStringLiteral("roomId"), rule.roomId },
            { QStringLiteral("action"), rule.action },
            { QStringLiteral("enabled"), rule.enabled },
        });
    }
    return out;
}

QVariantList AutomationRulesController::runLog() const
{
    QVariantList out;
    for (const LogEntry &entry : m_log) {
        out.append(QVariantMap{
            { QStringLiteral("ruleId"), entry.ruleId },
            { QStringLiteral("ruleName"), entry.ruleName },
            { QStringLiteral("roomId"), entry.roomId },
            { QStringLiteral("eventId"), entry.eventId },
            { QStringLiteral("action"), entry.action },
            { QStringLiteral("atMs"), double(entry.atMs) },
        });
    }
    return out;
}

void AutomationRulesController::setPaused(bool paused)
{
    if (paused == m_paused)
        return;
    m_paused = paused;
    Q_EMIT pausedChanged();
    bump();
}

QString AutomationRulesController::addRule(const QString &name,
                                           const QString &contains,
                                           const QString &roomId,
                                           const QString &action)
{
    const QString cleanName = name.trimmed();
    const QString cleanContains = contains.trimmed();
    if (m_path.isEmpty() || cleanName.isEmpty() || cleanName.size() > 80
        || cleanContains.isEmpty() || cleanContains.size() > 200
        || !validRoomId(roomId) || !validAction(action)) {
        m_error = tr("The rule needs a name, text to look for, and a local action.");
        bump();
        return {};
    }
    if (m_rules.size() >= kMaxRules) {
        m_error = tr("Automation rules are full. Remove one first.");
        bump();
        return {};
    }
    Rule rule{ QUuid::createUuid().toString(QUuid::WithoutBraces),
               cleanName, cleanContains, roomId, action, true };
    m_rules.append(rule);
    m_error.clear();
    write();
    bump();
    return rule.id;
}

void AutomationRulesController::removeRule(const QString &id)
{
    const auto it = std::find_if(m_rules.begin(), m_rules.end(),
                                 [&id](const Rule &r) { return r.id == id; });
    if (it == m_rules.end())
        return;
    m_rules.erase(it);
    write();
    bump();
}

void AutomationRulesController::setRuleEnabled(const QString &id, bool enabled)
{
    for (Rule &rule : m_rules) {
        if (rule.id != id)
            continue;
        if (rule.enabled == enabled)
            return;
        rule.enabled = enabled;
        write();
        bump();
        return;
    }
}

void AutomationRulesController::clearLog()
{
    if (m_log.isEmpty())
        return;
    m_log.clear();
    bump();
}

bool AutomationRulesController::matches(const Rule &rule, const QString &roomId,
                                        const QString &body) const
{
    return rule.enabled && (rule.roomId.isEmpty() || rule.roomId == roomId)
        && body.contains(rule.contains, Qt::CaseInsensitive);
}

QVariantMap AutomationRulesController::previewRule(const QString &contains,
                                                   const QString &roomId,
                                                   const QString &action,
                                                   const QString &sampleRoomId,
                                                   const QString &sampleBody) const
{
    const bool valid = !contains.trimmed().isEmpty() && contains.size() <= 200
        && validRoomId(roomId) && validAction(action);
    const bool matched = valid
        && (roomId.isEmpty() || roomId == sampleRoomId)
        && !sampleBody.isEmpty()
        && sampleBody.contains(contains.trimmed(), Qt::CaseInsensitive);
    return {
        { QStringLiteral("valid"), valid },
        { QStringLiteral("matched"), matched },
        { QStringLiteral("action"), matched ? action : QString() },
        { QStringLiteral("reason"),
          !valid ? tr("The rule is incomplete.")
                 : matched ? tr("This message would get the local mark.")
                           : tr("This message would not match.") },
    };
}

void AutomationRulesController::observe(const QString &roomId,
                                        const QString &eventId,
                                        const QString &rootId,
                                        const QString &body)
{
    if (m_paused || !m_followUps || m_path.isEmpty() || body.isEmpty()
        || !validId(roomId, QLatin1Char('!')) || !validId(eventId, QLatin1Char('$'))
        || (!rootId.isEmpty() && !validId(rootId, QLatin1Char('$'))))
        return;
    int actions = 0;
    for (const Rule &rule : std::as_const(m_rules)) {
        if (actions >= kMaxActionsPerEvent)
            break;
        if (!matches(rule, roomId, body))
            continue;
        if (m_followUps->stateOf(roomId, eventId) == rule.action)
            continue;
        m_followUps->setState(roomId, eventId, rootId, rule.action);
        if (m_followUps->stateOf(roomId, eventId) != rule.action)
            continue;
        ++actions;
        appendLog(rule, roomId, eventId);
    }
    if (actions > 0)
        bump();
}

void AutomationRulesController::appendLog(const Rule &rule,
                                          const QString &roomId,
                                          const QString &eventId)
{
    m_log.prepend(LogEntry{ rule.id, rule.name, roomId, eventId, rule.action,
                            QDateTime::currentMSecsSinceEpoch() });
    while (m_log.size() > kMaxRunLog)
        m_log.removeLast();
}
