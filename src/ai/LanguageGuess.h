#pragma once

#include <QString>

namespace lightning::ai {

// The ISO 639 code of the language the text is most likely written in, or an
// empty string when the text is too short or ambiguous to tell.
QString guessLanguage(const QString &text);

} // namespace lightning::ai
