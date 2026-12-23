#include "models/EventChanges.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QVariantMap>

namespace eventchanges {
namespace {

QString shown(const QJsonValue &value)
{
    if (value.isString())
        return value.toString();
    // The array wrapper lets QJsonDocument print a bare number or boolean.
    const QByteArray text =
        QJsonDocument(QJsonArray{ value }).toJson(QJsonDocument::Compact);
    return QString::fromUtf8(text.mid(1, text.size() - 2));
}

void add(QVariantList *out, const QString &kind, const QString &path,
         const QString &before, const QString &after)
{
    out->append(QVariantMap{ { QStringLiteral("kind"), kind },
                             { QStringLiteral("path"), path },
                             { QStringLiteral("before"), before },
                             { QStringLiteral("after"), after } });
}

void compare(const QString &path, const QJsonValue &before,
             const QJsonValue &after, QVariantList *out);

// Lists in room state are sets in practice (server ACLs, aliases, pins), so
// entries are matched by value and a moved entry is no change.
void compareLists(const QString &path, const QJsonArray &before,
                  const QJsonArray &after, QVariantList *out)
{
    QHash<QString, int> left;
    for (const QJsonValue &entry : before)
        ++left[shown(entry)];
    QStringList added;
    for (const QJsonValue &entry : after) {
        const QString text = shown(entry);
        const auto it = left.find(text);
        if (it != left.end() && it.value() > 0)
            --it.value();
        else
            added.append(text);
    }
    for (const QJsonValue &entry : before) {
        const QString text = shown(entry);
        const auto it = left.find(text);
        if (it.value() > 0) {
            --it.value();
            add(out, QStringLiteral("removed"), path, text, {});
        }
    }
    for (const QString &text : std::as_const(added))
        add(out, QStringLiteral("added"), path, {}, text);
}

void compareObjects(const QString &path, const QJsonObject &before,
                    const QJsonObject &after, QVariantList *out)
{
    QStringList keys = before.keys();
    for (const QString &key : after.keys()) {
        if (!before.contains(key))
            keys.append(key);
    }
    keys.sort();
    for (const QString &key : std::as_const(keys)) {
        compare(path.isEmpty() ? key : path + QStringLiteral(" › ") + key,
                before.value(key), after.value(key), out);
    }
}

void compare(const QString &path, const QJsonValue &before,
             const QJsonValue &after, QVariantList *out)
{
    if (before == after)
        return;
    const bool wasEmpty = before.isUndefined();
    const bool isEmpty = after.isUndefined();
    if ((before.isObject() || wasEmpty) && (after.isObject() || isEmpty))
        compareObjects(path, before.toObject(), after.toObject(), out);
    else if ((before.isArray() || wasEmpty) && (after.isArray() || isEmpty))
        compareLists(path, before.toArray(), after.toArray(), out);
    else if (wasEmpty)
        add(out, QStringLiteral("added"), path, {}, shown(after));
    else if (isEmpty)
        add(out, QStringLiteral("removed"), path, shown(before), {});
    else
        add(out, QStringLiteral("changed"), path, shown(before), shown(after));
}

} // namespace

Result changesOf(const QByteArray &eventJson, const QJsonObject &previousContent)
{
    Result result;
    const QJsonObject event = QJsonDocument::fromJson(eventJson).object();
    if (!event.contains(QLatin1String("state_key")))
        return result;
    result.state = true;
    const QJsonObject unsignedData =
        event.value(QLatin1String("unsigned")).toObject();
    QJsonValue before = unsignedData.value(QLatin1String("prev_content"));
    if (!before.isObject() && !previousContent.isEmpty())
        before = previousContent;
    if (!before.isObject())
        return result;
    result.known = true;
    compareObjects({}, before.toObject(),
                   event.value(QLatin1String("content")).toObject(),
                   &result.changes);
    return result;
}

} // namespace eventchanges
