#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QVariantList>

namespace eventchanges {

/// What a state event changed against the content it replaced, one map per
/// change: `kind` ("added", "removed", "changed"), `path`, `before`, `after`.
/// `known` is false when the server sent no earlier content to compare with.
struct Result {
    bool state = false;
    bool known = false;
    QVariantList changes;
};

/// `previousContent` is used when the event itself carries no `prev_content`.
Result changesOf(const QByteArray &eventJson,
                 const QJsonObject &previousContent = {});

} // namespace eventchanges
