#pragma once

#include <QByteArray>
#include <QString>

namespace lightning::ai::whisper {

struct WhisperDecodeLanguage
{
    QByteArray language;
    bool detectOnly = false;
};

// whisper.cpp 1.9.2 decodes with detection when language is "auto" and
// detect_language is false; the flag only detects and returns no segments.
inline WhisperDecodeLanguage whisperDecodeLanguage(const QString &language)
{
    WhisperDecodeLanguage choice;
    choice.language = language.isEmpty() ? QByteArrayLiteral("auto")
                                         : language.toUtf8();
    return choice;
}

// The model catalog compares numeric parts, so "1.9.5-dev" would read as 1.9.0.
inline QString whisperReleaseVersion(QString version)
{
    if (version.endsWith(QLatin1String("-dev")))
        version.chop(4);
    return version;
}

} // namespace lightning::ai::whisper
