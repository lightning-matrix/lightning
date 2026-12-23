#pragma once

#include <QColor>
#include <QRegularExpression>
#include <QString>
#include <QVariantMap>

#include "BadgeColourRules.h"

// The roles that follow no other role: AppTheme gives them one light and one
// dark default, read here from its source.
namespace fixedroles {

inline QString literal(const QString &qml, const char *name)
{
    const QRegularExpression re(
        QStringLiteral("readonly\\s+property\\s+color\\s+%1:\\s*\"(#[0-9A-Fa-f]{6})\"")
            .arg(QLatin1String(name)));
    return re.match(qml).captured(1).toUpper();
}

inline void add(QVariantMap &p, const QVariantMap &own, const QString &qml)
{
    const bool dark = badgerules::luminance(QColor::fromString(
                          p.value(QStringLiteral("background")).toString())) < 0.18;
    const auto set = [&](const char *role, const QString &value) {
        if (!own.contains(QLatin1String(role)) && !value.isEmpty())
            p.insert(QLatin1String(role), value);
    };
    set("info", literal(qml, dark ? "_infoInkDark" : "_infoInkLight"));
    set("dangerFill", literal(qml, "_accentDanger"));
    set("warningFill", literal(qml, "_accentWarning"));
    set("presenceAway", p.value(QStringLiteral("away"),
                                literal(qml, dark ? "_awayDark" : "_awayLight")).toString());
    const QColor bubble = QColor::fromString(p.value(QStringLiteral("otherBubble")).toString());
    const QColor text = QColor::fromString(p.value(QStringLiteral("textPrimary")).toString());
    const auto mix = [](float a, float b) { return a + (b - a) * 0.10f; };
    set("voiceCard", dark ? QColor::fromRgbF(mix(bubble.redF(), text.redF()),
                                             mix(bubble.greenF(), text.greenF()),
                                             mix(bubble.blueF(), text.blueF())).name()
                          : literal(qml, "_voiceCardLight"));
}

}
