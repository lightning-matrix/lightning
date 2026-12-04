#pragma once

#include "summaries/SummarySource.h"

#include <QString>

namespace summaries {

QString buildPrompt(const SourceSet &set, int maxClaims = 8);

} // namespace summaries
