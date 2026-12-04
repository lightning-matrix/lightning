#include "accounts/WorkspacePresets.h"

#include "storage/AppDataPaths.h"

#include <QSettings>

namespace {

constexpr auto kAccountsGroup = "accounts";
constexpr auto kPresetKey = "workspacePreset";

QString cleanName(const QString &name)
{
    return name.simplified().left(32);
}

QString presetKey(const QString &userId)
{
    const QString slug = matrix::app_data::safeUserSlug(userId.trimmed());
    if (slug.isEmpty())
        return {};
    return QLatin1String(kAccountsGroup) + QLatin1Char('/') + slug
        + QLatin1Char('/') + QLatin1String(kPresetKey);
}

}

WorkspacePresets::WorkspacePresets(QObject *parent)
    : QObject(parent)
{
}

QStringList WorkspacePresets::allowedAccents()
{
    return { QStringLiteral("bolt"), QStringLiteral("green"),
             QStringLiteral("violet"), QStringLiteral("orange"),
             QStringLiteral("red"), QStringLiteral("blue") };
}

QVariantMap WorkspacePresets::presetFor(const QString &userId) const
{
    const QString key = presetKey(userId);
    return key.isEmpty() ? QVariantMap{} : QSettings().value(key).toMap();
}

QString WorkspacePresets::displayNameFor(const QString &userId) const
{
    return presetFor(userId).value(QStringLiteral("name")).toString();
}

QString WorkspacePresets::accentFor(const QString &userId) const
{
    return presetFor(userId).value(QStringLiteral("accent")).toString();
}

QVariantList WorkspacePresets::presets() const
{
    QVariantList out;
    QSettings store;
    store.beginGroup(QLatin1String(kAccountsGroup));
    const QStringList slugs = store.childGroups();
    for (const QString &slug : slugs) {
        const QVariantMap value =
            store.value(slug + QLatin1Char('/') + QLatin1String(kPresetKey)).toMap();
        const QString userId = value.value(QStringLiteral("userId")).toString();
        if (userId.isEmpty())
            continue;
        out.append(QVariantMap{
            { QStringLiteral("userId"), userId },
            { QStringLiteral("name"), value.value(QStringLiteral("name")) },
            { QStringLiteral("accent"), value.value(QStringLiteral("accent")) },
        });
    }
    store.endGroup();
    return out;
}

void WorkspacePresets::setPreset(const QString &userId, const QString &name,
                                 const QString &accent)
{
    const QString uid = userId.trimmed();
    const QString key = presetKey(uid);
    if (key.isEmpty())
        return;
    const QString cleanAccent = accent.trimmed();
    if (!cleanAccent.isEmpty() && !allowedAccents().contains(cleanAccent))
        return;
    const QString clean = cleanName(name);
    QSettings store;
    if (clean.isEmpty() && cleanAccent.isEmpty()) {
        store.remove(key);
        Q_EMIT changed();
        return;
    }
    store.setValue(key, QVariantMap{
        { QStringLiteral("userId"), uid },
        { QStringLiteral("name"), clean },
        { QStringLiteral("accent"), cleanAccent },
    });
    Q_EMIT changed();
}

void WorkspacePresets::clearPreset(const QString &userId)
{
    const QString key = presetKey(userId);
    if (key.isEmpty())
        return;
    QSettings store;
    if (!store.contains(key))
        return;
    store.remove(key);
    Q_EMIT changed();
}
