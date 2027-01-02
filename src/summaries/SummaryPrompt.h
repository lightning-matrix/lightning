#pragma once

#include "summaries/SummarySource.h"

#include <QString>

namespace summaries {

// language: the English name of the language to answer in, or empty for the
// language of the messages.
QString buildPrompt(const SourceSet &set, int maxClaims = 8,
                    const QString &language = {});

} // namespace summaries
