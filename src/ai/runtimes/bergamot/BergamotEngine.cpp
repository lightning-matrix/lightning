#include "ai/runtimes/bergamot/TranslationEngine.h"

#include <QDir>
#include <QFileInfo>
#include <QStringList>

#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "common/logging.h"
#include "common/version.h"
#include "translator/parser.h"
#include "translator/response_options.h"
#include "translator/service.h"
#include "translator/translation_model.h"

namespace lightning::ai::bergamot {

namespace {

constexpr int kMiniBatchWords = 1000;

QString configPathFor(const QString &modelDir)
{
    const QDir dir(modelDir);
    const QStringList names =
        dir.entryList({QStringLiteral("config*.yml")}, QDir::Files, QDir::Name);
    if (names.isEmpty())
        return {};
    return dir.filePath(names.first());
}

QString trimmedOutput(const QString &text)
{
    QString output = text;
    while (!output.isEmpty() && output.back().isSpace())
        output.chop(1);
    return output;
}

std::shared_ptr<marian::bergamot::BlockingService> sharedService()
{
    // One service owns Marian's process-wide loggers; a second instance
    // collides with the first and fails to construct during pivoting.
    static std::shared_ptr<marian::bergamot::BlockingService> service =
        std::make_shared<marian::bergamot::BlockingService>(
            marian::bergamot::BlockingService::Config{});
    return service;
}

class BergamotTranslationEngine final : public TranslationEngine
{
public:
    bool loadPair(const QString &modelDir, QString *errorId) override
    {
        m_model.reset();
        m_service.reset();
        m_version.clear();

        if (!QFileInfo(modelDir).isDir()) {
            fail(errorId, QStringLiteral("model_incompatible"));
            return false;
        }
        const QString configPath = configPathFor(modelDir);
        if (configPath.isEmpty()) {
            fail(errorId, QStringLiteral("model_incompatible"));
            return false;
        }

        // Marian aborts the process on load errors; this helper reports them.
        marian::setThrowExceptionOnAbort(true);
        try {
            auto options =
                marian::bergamot::parseOptionsFromFilePath(configPath.toStdString());
            options->set("mini-batch-words", kMiniBatchWords);
            options->set("check-bytearray", true);
            auto model =
                std::make_shared<marian::bergamot::TranslationModel>(options, 1);
            m_service = sharedService();
            m_model = std::move(model);
            m_version = QString::fromStdString(marian::buildVersion());

            // Marian defers the backend load; a short translation makes a
            // malformed bundle fail here instead of during the first job.
            static const std::atomic_bool notCancelled{false};
            QString warmupError;
            translate(QStringLiteral("a"), notCancelled, &warmupError);
            if (!warmupError.isEmpty()) {
                m_model.reset();
                m_service.reset();
                m_version.clear();
                fail(errorId, QStringLiteral("model_incompatible"));
                return false;
            }
        } catch (const std::exception &) {
            m_model.reset();
            m_service.reset();
            m_version.clear();
            fail(errorId, QStringLiteral("model_incompatible"));
            return false;
        }
        return true;
    }

    QString translate(const QString &text, const std::atomic_bool &cancelled,
                      QString *errorId) override
    {
        if (cancelled.load()) {
            fail(errorId, QStringLiteral("cancelled"));
            return {};
        }
        if (!m_model || !m_service) {
            fail(errorId, QStringLiteral("engine_failed"));
            return {};
        }

        try {
            std::vector<std::string> sources{text.toStdString()};
            std::vector<marian::bergamot::ResponseOptions> responseOptions(1);
            const auto responses = m_service->translateMultiple(
                m_model, std::move(sources), responseOptions);
            if (responses.size() != 1) {
                fail(errorId, QStringLiteral("engine_failed"));
                return {};
            }
            if (cancelled.load()) {
                fail(errorId, QStringLiteral("cancelled"));
                return {};
            }
            return trimmedOutput(
                QString::fromStdString(responses.front().getTranslatedText()));
        } catch (const std::exception &) {
            fail(errorId, cancelled.load() ? QStringLiteral("cancelled")
                                           : QStringLiteral("engine_failed"));
            return {};
        }
    }

    QString version() const override { return m_version; }

private:
    static void fail(QString *errorId, const QString &id)
    {
        if (errorId)
            *errorId = id;
    }

    std::shared_ptr<marian::bergamot::TranslationModel> m_model;
    std::shared_ptr<marian::bergamot::BlockingService> m_service;
    QString m_version;
};

} // namespace

std::unique_ptr<TranslationEngine> createBergamotEngine()
{
    return std::make_unique<BergamotTranslationEngine>();
}

} // namespace lightning::ai::bergamot
