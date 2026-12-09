#include "ai/runtime/AiFrame.h"

#include <QJsonObject>

#include <chrono>
#include <cstdio>
#include <thread>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {

bool writeFrame(const QJsonObject &header)
{
    const QByteArray frame = lightning::ai::runtime::encodeFrame(header);
    return std::fwrite(frame.constData(), 1, size_t(frame.size()), stdout)
        == size_t(frame.size())
        && std::fflush(stdout) == 0;
}

} // namespace

int main()
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    lightning::ai::runtime::FrameReader reader;
    char buffer[4096];
    while (true) {
#ifdef _WIN32
        const int got = _read(_fileno(stdin), buffer, int(sizeof(buffer)));
#else
        const ssize_t got = ::read(STDIN_FILENO, buffer, sizeof(buffer));
#endif
        if (got <= 0)
            return 0;
        reader.feed(QByteArray(buffer, int(got)));
        while (auto frame = reader.next()) {
            if (frame->header.value(QStringLiteral("op")).toString()
                != QLatin1String("run"))
                continue;
            const QJsonValue job = frame->header.value(QStringLiteral("job"));
            const QString mode = frame->header.value(QStringLiteral("params"))
                                     .toObject()
                                     .value(QStringLiteral("mock"))
                                     .toString();
            if (mode == QLatin1String("progress")
                || mode == QLatin1String("progressdrain")
                || mode == QLatin1String("violation")) {
                const int frames = mode == QLatin1String("progress")  ? 300
                    : mode == QLatin1String("progressdrain")          ? 900
                                                                      : 10000;
                QByteArray burst;
                for (int step = 0; step < frames; ++step) {
                    burst.append(lightning::ai::runtime::encodeFrame(
                        QJsonObject{{QStringLiteral("job"), job},
                                    {QStringLiteral("fraction"), 0.5}}));
                }
                burst.append(lightning::ai::runtime::encodeFrame(
                    QJsonObject{{QStringLiteral("job"), job},
                                {QStringLiteral("ok"), true},
                                {QStringLiteral("text"), QStringLiteral("fresh")}}));
                std::fwrite(burst.constData(), 1, size_t(burst.size()), stdout);
                std::fflush(stdout);
                return 0;
            }
            if (mode != QLatin1String("stale")) {
                writeFrame(QJsonObject{{QStringLiteral("job"), job},
                                       {QStringLiteral("ok"), true},
                                       {QStringLiteral("text"),
                                        QStringLiteral("fresh")}});
                return 0;
            }
            writeFrame(QJsonObject{{QStringLiteral("job"), job},
                                   {QStringLiteral("ok"), true},
                                   {QStringLiteral("text"), QStringLiteral("first")}});
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            writeFrame(QJsonObject{{QStringLiteral("job"), job},
                                   {QStringLiteral("ok"), true},
                                   {QStringLiteral("text"),
                                    QStringLiteral("stale duplicate")}});
            return 0;
        }
    }
}
