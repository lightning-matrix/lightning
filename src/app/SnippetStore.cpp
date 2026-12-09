#include "app/SnippetStore.h"

#include "app/SettingsManager.h"

#include <QDateTime>

#include <utility>
#include <QRegularExpression>
#include <QUuid>

namespace {
const QRegularExpression &placeholderPattern()
{
    static const QRegularExpression pattern(
        QStringLiteral("\\{\\{\\s*([A-Za-z0-9_.-]+)\\s*\\}\\}"));
    return pattern;
}
}

SnippetStore::SnippetStore(QObject *parent)
    : QObject(parent)
{
}

void SnippetStore::setSettings(SettingsManager *settings)
{
    if (m_settings == settings)
        return;
    if (m_settings)
        m_settings->disconnect(this);
    m_settings = settings;
    if (m_settings)
        connect(m_settings, &SettingsManager::sessionChanged, this,
                &SnippetStore::reload);
    reload();
}

void SnippetStore::reload()
{
    m_snippets = m_settings ? m_settings->localSnippets() : QVariantList{};
    Q_EMIT snippetsChanged();
}

QVariantList SnippetStore::snippets() const
{
    return m_snippets;
}

QVariantList SnippetStore::search(const QString &query) const
{
    const QString needle = query.trimmed();
    if (needle.isEmpty())
        return m_snippets;
    QVariantList out;
    for (const QVariant &value : m_snippets) {
        const QVariantMap row = value.toMap();
        if (row.value(QStringLiteral("name")).toString().contains(
                needle, Qt::CaseInsensitive)
            || row.value(QStringLiteral("body")).toString().contains(
                needle, Qt::CaseInsensitive))
            out.append(row);
    }
    return out;
}

QStringList SnippetStore::placeholders(const QString &body) const
{
    QStringList names;
    auto it = placeholderPattern().globalMatch(body);
    while (it.hasNext()) {
        const QString name = it.next().captured(1);
        if (!names.contains(name))
            names.append(name);
    }
    return names;
}

QString SnippetStore::render(const QString &body,
                             const QVariantMap &values) const
{
    QString out;
    qsizetype last = 0;
    auto it = placeholderPattern().globalMatch(body);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        out += body.mid(last, match.capturedStart() - last);
        const QString name = match.captured(1);
        const auto value = values.constFind(name);
        out += value == values.constEnd() ? match.captured(0)
                                          : value.value().toString();
        last = match.capturedEnd();
    }
    out += body.mid(last);
    return out;
}

QString SnippetStore::insertableText(const QString &body,
                                     const QVariantMap &values,
                                     bool atStart) const
{
    const QString text = render(body, values);
    if (!atStart)
        return text;
    qsizetype i = 0;
    while (i < text.size() && text.at(i).isSpace())
        ++i;
    if (i + 1 < text.size() && text.at(i) == QLatin1Char('/')
        && text.at(i + 1).isLetter())
        return text.left(i) + QLatin1Char('/') + text.mid(i);
    return text;
}

QString SnippetStore::saveSnippet(const QString &id, const QString &name,
                                  const QString &body)
{
    if (!m_settings)
        return {};
    const QString trimmedName = name.trimmed();
    if (trimmedName.isEmpty() || body.trimmed().isEmpty()
        || body.size() > kMaxBodyChars)
        return {};
    QVariantList rows = m_snippets;
    QString snippetId = id;
    bool found = false;
    for (QVariant &value : rows) {
        QVariantMap row = value.toMap();
        if (row.value(QStringLiteral("id")).toString() != snippetId)
            continue;
        row.insert(QStringLiteral("name"), trimmedName);
        row.insert(QStringLiteral("body"), body);
        row.insert(QStringLiteral("updatedAt"),
                   QDateTime::currentMSecsSinceEpoch());
        value = row;
        found = true;
        break;
    }
    if (!found) {
        if (rows.size() >= kMaxSnippets)
            return {};
        snippetId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        rows.append(QVariantMap{
            { QStringLiteral("id"), snippetId },
            { QStringLiteral("name"), trimmedName },
            { QStringLiteral("body"), body },
            { QStringLiteral("updatedAt"), QDateTime::currentMSecsSinceEpoch() },
        });
    }
    m_snippets = rows;
    m_settings->setLocalSnippets(m_snippets);
    Q_EMIT snippetsChanged();
    return snippetId;
}

void SnippetStore::removeSnippet(const QString &id)
{
    if (id.isEmpty())
        return;
    QVariantList rows;
    bool removed = false;
    for (const QVariant &value : std::as_const(m_snippets)) {
        if (value.toMap().value(QStringLiteral("id")).toString() == id) {
            removed = true;
            continue;
        }
        rows.append(value);
    }
    if (!removed)
        return;
    m_snippets = rows;
    if (m_settings)
        m_settings->setLocalSnippets(m_snippets);
    Q_EMIT snippetsChanged();
}
