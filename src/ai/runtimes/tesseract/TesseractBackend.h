#pragma once

#include "ai/AiTypes.h"
#include "ai/runtime/RuntimeMain.h"

#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <memory>
#include <optional>

namespace lightning::ai::tesseract {

inline constexpr int kMaxSelectedModels = 3;
inline constexpr int kMaxDimension = 6000;
inline constexpr qint64 kMaxGray8Bytes = qint64(kMaxDimension) * kMaxDimension;
inline constexpr qsizetype kMaxTextBytes = 1024 * 1024;
inline constexpr int kMaxSegments = 10000;
inline constexpr qsizetype kMaxSegmentBytes = 4096;
inline constexpr qint64 kMaxModelBytes = 64 * 1024 * 1024;

struct ImageGeometry
{
    int width = 0;
    int height = 0;
    int stride = 0;
};

// Null on any malformed, out-of-bounds or short gray8 payload.
std::optional<ImageGeometry> validateGray8(const QJsonObject &payloadInfo,
                                           qsizetype payloadSize);

QString languageCodeForTraineddata(const QString &stem);

void boundResult(JobResult *result);

class TesseractBackend final : public runtime::EngineBackend
{
public:
    TesseractBackend();
    ~TesseractBackend() override;

    QJsonObject hello() const override;
    QJsonObject probe(const QString &modelPath, Capability capability) override;
    bool load(const QString &modelPath, Capability capability, int threads,
              QString *errorId) override;
    bool loadModels(const QStringList &modelPaths, Capability capability, int threads,
                    QString *errorId) override;
    void unload() override;
    JobResult run(Capability capability, const QJsonObject &params,
                  const QJsonObject &payloadInfo, const QByteArray &payload,
                  const runtime::RunContext &context) override;

    // Empty unless a model set is loaded; tests use it to check the private
    // tessdata directory after load and its removal after unload.
    QString modelDirectoryForTest() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace lightning::ai::tesseract
