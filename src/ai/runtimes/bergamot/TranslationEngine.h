#pragma once

#include <QString>

#include <atomic>

namespace lightning::ai::bergamot {

inline constexpr int kMaxTranslationChars = 20000;
inline constexpr int kMaxTranslationChunkChars = 2000;
inline constexpr int kMaxTranslationOutputChars = 40000;
inline constexpr qsizetype kMaxTranslationResultJsonBytes = 40 * 1024;

class TranslationEngine
{
public:
    virtual ~TranslationEngine() = default;

    virtual bool loadPair(const QString &modelDir, QString *errorId) = 0;
    virtual QString translate(const QString &text,
                              const std::atomic_bool &cancelled,
                              QString *errorId) = 0;
    virtual QString version() const = 0;
};

} // namespace lightning::ai::bergamot
