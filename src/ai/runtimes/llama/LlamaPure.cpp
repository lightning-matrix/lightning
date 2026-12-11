#include "ai/runtimes/llama/LlamaPure.h"

#include <algorithm>

namespace lightning::ai::llama {

bool looksLikeGguf(const QByteArray &first4)
{
    return first4.size() == 4 && first4 == QByteArrayLiteral("GGUF");
}

GenParams parseParams(const QJsonObject &params)
{
    GenParams out;
    const QJsonValue maxTokens = params.value(QStringLiteral("maxTokens"));
    if (maxTokens.isDouble())
        out.maxTokens = maxTokens.toInt(out.maxTokens);
    out.maxTokens = std::clamp(out.maxTokens, kMinOutputTokens, kMaxOutputTokens);

    const QJsonValue temperature = params.value(QStringLiteral("temperature"));
    if (temperature.isDouble())
        out.temperature = temperature.toDouble(out.temperature);
    out.temperature = std::clamp(out.temperature, 0.0, 1.0);
    out.contextTokens = kContextTokens;
    return out;
}

namespace {

bool isThinkTag(const QString &tag, const QString &name)
{
    const QString open = QStringLiteral("<") + name;
    if (!tag.startsWith(open))
        return false;
    const int body = 1 + name.size();
    return tag.size() > body && tag.at(tag.size() - 1) == QLatin1Char('>')
        && tag.mid(body, tag.size() - body - 1).trimmed().isEmpty();
}

} // namespace

QString stripThinking(const QString &raw)
{
    int start = 0;
    while (start < raw.size() && raw.at(start).isSpace())
        ++start;
    if (!raw.mid(start, 6).startsWith(QLatin1String("<think")))
        return raw;

    const int openEnd = raw.indexOf(QLatin1Char('>'), start);
    if (openEnd < 0 || openEnd - start > 16)
        return raw;
    if (!isThinkTag(raw.mid(start, openEnd - start + 1), QStringLiteral("think")))
        return raw;

    const int close = raw.indexOf(QLatin1String("</think"), openEnd + 1);
    if (close < 0)
        return raw;
    const int closeEnd = raw.indexOf(QLatin1Char('>'), close);
    if (closeEnd < 0 || closeEnd - close > 16)
        return raw;
    if (!isThinkTag(raw.mid(close, closeEnd - close + 1), QStringLiteral("/think")))
        return raw;

    return raw.mid(closeEnd + 1).trimmed();
}

} // namespace lightning::ai::llama
