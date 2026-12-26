#pragma once

#include <QList>
#include <QString>

#include <functional>

// The reader's own name for a user id, empty when there is none. For showing
// only: a caller that sends, copies, exports or stores text uses the public name.
using PersonalNameLookup = std::function<QString(const QString &userId)>;

struct PersonalNameMatch {
    QString userId;
    QString name;
};
// The people whose personal name a typed query finds.
using PersonalNameSearch = std::function<QList<PersonalNameMatch>(const QString &query)>;

inline QString personalNameOr(const PersonalNameLookup &lookup, const QString &userId,
                              const QString &publicName)
{
    if (!lookup || userId.isEmpty())
        return publicName;
    const QString own = lookup(userId);
    return own.isEmpty() ? publicName : own;
}
