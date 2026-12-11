#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>

namespace lightning::ai::llama {

inline constexpr int kContextTokens = 16384;
inline constexpr int kMinOutputTokens = 32;
inline constexpr int kMaxOutputTokens = 1024;

bool looksLikeGguf(const QByteArray &first4);

struct GenParams {
    int maxTokens = 512;
    double temperature = 0.2;
    int contextTokens = kContextTokens;
};

GenParams parseParams(const QJsonObject &params);
QString stripThinking(const QString &raw);

} // namespace lightning::ai::llama
