#include "ai/AiController.h"
#include "ai/AiEngineRegistry.h"
#include "ai/AiPreparers.h"
#include "ai/AiRuntimeClient.h"
#include "ai/AiSettings.h"
#include "ai/AiTypes.h"
#include "ai/LanguageGuess.h"
#include "ai/TranscriptionPreparer.h"
#include "ai/TranslationPreparer.h"
#include "matrix/MatrixClient.h"
#include "matrix/TimelineEvent.h"
#include "models/TimelineModel.h"

#include <QDateTime>
#include <QTimeZone>
#include <QDir>
#include <QHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QTemporaryDir>
#include <QVariantList>
#include <QtTest>

#include <memory>
#include <utility>

using lightning::ai::AiController;
using lightning::ai::AiRuntime;
using lightning::ai::AiRuntimeFactory;
using lightning::ai::Capability;
using lightning::ai::ErrorCode;
using lightning::ai::JobRequest;
using lightning::ai::JobResult;
using lightning::ai::JobSource;
using lightning::ai::PreparerContext;
using lightning::ai::SourcePreparer;
using lightning::ai::SourceScope;

namespace {

class FakeClient final : public MatrixClient
{
    Q_OBJECT

public:
    using MatrixClient::MatrixClient;

    QHash<QString, QList<TimelineEvent>> events;
    QString userId = QStringLiteral("@me:example.org");

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override { return userId; }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &roomId) const override
    {
        return events.value(roomId);
    }
    QString displayNameFor(const QString &, const QString &id) const override
    {
        return id;
    }
    QString avatarMxcFor(const QString &, const QString &) const override
    {
        return {};
    }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    {
        return {};
    }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }
};

class FakeRuntime final : public AiRuntime
{
    Q_OBJECT

public:
    quint64 hello() override
    {
        QJsonObject value{
            { QStringLiteral("protocol"), 1 },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("engineVersion"), QStringLiteral("1.0.0") },
            { QStringLiteral("capabilities"),
              QJsonArray{ QStringLiteral("translation") } },
            { QStringLiteral("modelFormats"),
              QJsonArray{ QStringLiteral("mock") } },
        };
        const quint64 id = ++m_nextRequest;
        emit helloFinished(id, true, value);
        return id;
    }
    quint64 probe(const QString &, Capability) override { return 0; }
    quint64 load(const QString &modelPath, Capability capability,
                 int threads) override
    {
        return loadModels({ modelPath }, capability, threads);
    }
    quint64 loadModels(const QStringList &paths, Capability, int) override
    {
        m_loadedModel = paths.value(0);
        const quint64 id = ++m_nextRequest;
        emit loadFinished(id, true, QString());
        return id;
    }
    void run(quint64 jobId, const JobRequest &request) override
    {
        runs.append(request);
        pending.append(jobId);
        requests.insert(jobId, request);
    }
    void cancel(quint64 jobId) override { pending.removeAll(jobId); }
    void shutdown() override {}
    QString loadedModel() const override { return m_loadedModel; }

    void finishNext()
    {
        if (pending.isEmpty())
            return;
        const quint64 id = pending.takeFirst();
        const JobRequest request = requests.take(id);
        JobResult result;
        result.jobId = id;
        result.capability = request.capability;
        result.text = QStringLiteral("translated");
        result.engineId = QStringLiteral("mock");
        result.engineVersion = QStringLiteral("1.0.0");
        result.source = request.source;
        emit jobFinished(result);
    }

    void resetState()
    {
        runs.clear();
        pending.clear();
        requests.clear();
        m_nextRequest = 0;
        m_loadedModel.clear();
    }

    QList<JobRequest> runs;
    QList<quint64> pending;
    QHash<quint64, JobRequest> requests;

private:
    quint64 m_nextRequest = 0;
    QString m_loadedModel;
};

class FakeFactory final : public AiRuntimeFactory
{
public:
    AiRuntime *runtimeFor(const QString &, const QString &) override
    {
        return &runtime;
    }

    FakeRuntime runtime;
};

} // namespace

class AiTranslationTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_dataHome;
    QTemporaryDir m_configHome;
    QTemporaryDir m_cacheHome;
    QTemporaryDir m_runtimeDir;
    FakeClient *m_client = nullptr;
    std::unique_ptr<TimelineModel> m_model;
    FakeFactory m_factory;
    std::unique_ptr<AiController> m_ai;

    const QString m_room = QStringLiteral("!room:example.org");
    const QString m_event = QStringLiteral("$message");
    const QDateTime m_timestamp =
        QDateTime(QDate(2026, 1, 2), QTime(3, 4, 5), QTimeZone::UTC);

    TimelineEvent textEvent(const QString &body) const
    {
        TimelineEvent event;
        event.eventId = m_event;
        event.roomId = m_room;
        event.sender = QStringLiteral("@alice:example.org");
        event.senderDisplayName = QStringLiteral("Alice");
        event.type = TimelineEvent::TextMessage;
        event.status = TimelineEvent::Sent;
        event.body = body;
        event.timestamp = m_timestamp;
        return event;
    }

    void setEvent(const TimelineEvent &event)
    {
        m_client->events.insert(m_room, { event });
        m_model->reloadFromBackend();
    }

    QString storeRoot() const
    {
        return m_dataHome.path()
            + QStringLiteral("/MatrixClient/matrix-client/ai/models");
    }

    void writeModel(const QString &id, const QString &displayName,
                    const QList<QPair<QString, QString>> &pairs)
    {
        const QString dir = storeRoot() + QStringLiteral("/mock/") + id;
        QVERIFY(QDir().mkpath(dir));
        QFile file(dir + QStringLiteral("/model.bin"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("MOCKMODEL");
        file.close();

        QJsonArray languagePairs;
        QStringList languages;
        for (const auto &pair : pairs) {
            languagePairs.append(QJsonArray{ pair.first, pair.second });
            if (languages.size() < 8)
                languages.append(pair.first);
        }
        QJsonObject record{
            { QStringLiteral("id"), id },
            { QStringLiteral("engine"), QStringLiteral("mock") },
            { QStringLiteral("format"), QStringLiteral("mock") },
            { QStringLiteral("displayName"), displayName },
            { QStringLiteral("size"), 9 },
            { QStringLiteral("capabilities"),
              QJsonArray{ QStringLiteral("translation") } },
            { QStringLiteral("languages"),
              QJsonArray::fromStringList(languages) },
            { QStringLiteral("languagePairs"), languagePairs },
            { QStringLiteral("files"),
              QJsonArray{ QJsonObject{ { QStringLiteral("name"),
                                        QStringLiteral("model.bin") },
                                      { QStringLiteral("size"), 9 } } } },
        };
        QFile modelJson(dir + QStringLiteral("/model.json"));
        QVERIFY(modelJson.open(QIODevice::WriteOnly | QIODevice::Truncate));
        modelJson.write(QJsonDocument(record).toJson());
    }

    void makeController()
    {
        QFile runtime(m_runtimeDir.path() + QStringLiteral("/lightning-ai-mock"));
        if (!runtime.exists()) {
            QVERIFY(runtime.open(QIODevice::WriteOnly));
            runtime.write("#!/bin/sh\n");
            runtime.close();
        }
        m_ai = std::make_unique<AiController>(nullptr, &m_factory);
        m_ai->engineRegistry()->setSearchDirectoriesForTest(
            { m_runtimeDir.path() });
    }

    void enableTranslation()
    {
        m_ai->setEnabled(true);
        m_ai->setCapabilityEnabled(QStringLiteral("translation"), true);
        m_ai->setLabsVisible(true);
    }

    PreparerContext context()
    {
        PreparerContext ctx;
        ctx.client = m_client;
        ctx.ai = m_ai.get();
        ctx.modelFor = [this](const QString &roomId, const QString &) {
            return roomId == m_room ? m_model.get() : nullptr;
        };
        return ctx;
    }

    std::unique_ptr<SourcePreparer> makePreparer()
    {
        return lightning::ai::createTranslationPreparer(context());
    }

    QVariantMap result() const
    {
        return m_ai->result(m_event, QStringLiteral("translation"));
    }

    void useProductionSourceRevision()
    {
        m_ai->setSourceRevision(
            [this](const SourceScope &scope, const QString &eventId) {
                return lightning::ai::TranscriptionPreparer::sourceRevision(
                    m_model.get(),
                    scope.accountId.isEmpty() ? m_client->currentUserId()
                                              : scope.accountId,
                    scope.roomId, eventId);
            });
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_dataHome.isValid());
        QVERIFY(m_configHome.isValid());
        QVERIFY(m_cacheHome.isValid());
        QVERIFY(m_runtimeDir.isValid());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        qputenv("XDG_CACHE_HOME", m_cacheHome.path().toUtf8());
        qputenv("LIGHTNING_AI_ALLOW_MOCK", "1");
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClient"));
        QCoreApplication::setApplicationName(QStringLiteral("matrix-client"));
        qRegisterMetaType<lightning::ai::JobResult>(
            "lightning::ai::JobResult");
    }

    void init()
    {
        m_client = new FakeClient;
        m_model = std::make_unique<TimelineModel>();
        m_model->setClient(m_client);
        m_model->setRoomId(m_room);
        setEvent(textEvent(QStringLiteral("hello world")));
    }

    void cleanup()
    {
        m_ai.reset();
        QSettings().clear();
        QDir(storeRoot()).removeRecursively();
        m_factory.runtime.resetState();
        m_model.reset();
        delete m_client;
        m_client = nullptr;
    }

    void acceptsTextEmoteNoticeAndCaptions()
    {
        writeModel(QStringLiteral("en-de"), QStringLiteral("A"),
                   { { QStringLiteral("en"), QStringLiteral("de") } });
        makeController();
        auto preparer = makePreparer();
        QVERIFY(preparer);

        QVERIFY(preparer->accepts(m_room, m_event));

        TimelineEvent emote = textEvent(QStringLiteral("waves"));
        emote.type = TimelineEvent::Emote;
        setEvent(emote);
        QVERIFY(preparer->accepts(m_room, m_event));

        TimelineEvent notice = textEvent(QStringLiteral("notice"));
        notice.type = TimelineEvent::Notice;
        setEvent(notice);
        QVERIFY(preparer->accepts(m_room, m_event));

        TimelineEvent caption = textEvent(QStringLiteral("holiday photo"));
        caption.type = TimelineEvent::Image;
        caption.mediaFilename = QStringLiteral("photo.png");
        setEvent(caption);
        QVERIFY(preparer->accepts(m_room, m_event));

        TimelineEvent captionless = textEvent(QString());
        captionless.type = TimelineEvent::Image;
        captionless.mediaFilename = QStringLiteral("photo.png");
        captionless.mediaMimetype = QStringLiteral("image/png");
        setEvent(captionless);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent filenameOnly = textEvent(QStringLiteral("photo.png"));
        filenameOnly.type = TimelineEvent::File;
        filenameOnly.mediaFilename = QStringLiteral("photo.png");
        filenameOnly.mediaMimetype = QStringLiteral("image/png");
        setEvent(filenameOnly);
        QVERIFY(!preparer->accepts(m_room, m_event));
    }

    void rejectsPendingRedactedUndecryptableAndUnsupportedRows()
    {
        writeModel(QStringLiteral("en-de"), QStringLiteral("A"),
                   { { QStringLiteral("en"), QStringLiteral("de") } });
        makeController();
        auto preparer = makePreparer();

        TimelineEvent sending = textEvent(QStringLiteral("still sending"));
        sending.status = TimelineEvent::Sending;
        setEvent(sending);
        QVERIFY(!preparer->accepts(m_room, m_event));
        bool called = false;
        ErrorCode error = ErrorCode::None;
        preparer->prepare(m_room, m_event, {}, [&](std::optional<JobRequest> request,
                                                   ErrorCode result) {
            called = true;
            error = result;
            QVERIFY(!request);
        });
        QVERIFY(called);
        QCOMPARE(error, ErrorCode::SourceUnavailable);

        TimelineEvent failed = textEvent(QStringLiteral("failed"));
        failed.status = TimelineEvent::Failed;
        setEvent(failed);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent redacted = textEvent(QStringLiteral("gone"));
        redacted.redacted = true;
        setEvent(redacted);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent undecryptable = textEvent(QStringLiteral("locked"));
        undecryptable.undecryptable = true;
        setEvent(undecryptable);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent echo = textEvent(QStringLiteral("echo"));
        echo.isLocalEcho = true;
        setEvent(echo);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent call = textEvent(QStringLiteral("call"));
        call.type = TimelineEvent::CallEvent;
        setEvent(call);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent state = textEvent(QStringLiteral("topic"));
        state.type = TimelineEvent::StateChange;
        setEvent(state);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent audio = textEvent(QStringLiteral("voice"));
        audio.type = TimelineEvent::Audio;
        setEvent(audio);
        QVERIFY(!preparer->accepts(m_room, m_event));

        TimelineEvent empty = textEvent(QString());
        setEvent(empty);
        QVERIFY(!preparer->accepts(m_room, m_event));
    }

    void oversizedTextIsRefused()
    {
        writeModel(QStringLiteral("en-de"), QStringLiteral("A"),
                   { { QStringLiteral("en"), QStringLiteral("de") } });
        makeController();
        auto preparer = makePreparer();
        setEvent(textEvent(QString(20001, QChar('x'))));

        bool called = false;
        ErrorCode error = ErrorCode::None;
        preparer->prepare(m_room, m_event, {}, [&](std::optional<JobRequest> request,
                                                   ErrorCode result) {
            called = true;
            error = result;
            QVERIFY(!request);
        });
        QVERIFY(called);
        QCOMPARE(error, ErrorCode::InputTooLarge);
    }

    void spoilerMaskedTextIsSent()
    {
        writeModel(QStringLiteral("en-de"), QStringLiteral("A"),
                   { { QStringLiteral("en"), QStringLiteral("de") } });
        makeController();
        auto preparer = makePreparer();

        TimelineEvent spoiler = textEvent(QStringLiteral("hello secret world"));
        spoiler.formattedBody = QStringLiteral(
            "hello <span data-mx-spoiler>secret</span> world");
        setEvent(spoiler);

        std::optional<JobRequest> prepared;
        ErrorCode error = ErrorCode::None;
        preparer->prepare(m_room, m_event,
                          { { QStringLiteral("source"), QStringLiteral("en") },
                            { QStringLiteral("target"), QStringLiteral("de") } },
                          [&](std::optional<JobRequest> request, ErrorCode result) {
            prepared = std::move(request);
            error = result;
        });
        QCOMPARE(error, ErrorCode::None);
        QVERIFY(prepared.has_value());
        const QString payload = QString::fromUtf8(prepared->payload);
        QCOMPARE(payload, m_model->copyTextForEvent(m_event));
        QVERIFY(!payload.contains(QStringLiteral("secret")));
        QVERIFY(payload.contains(QChar(0x2588)));
    }

    void equalLengthEditChangesHash()
    {
        writeModel(QStringLiteral("en-de"), QStringLiteral("A"),
                   { { QStringLiteral("en"), QStringLiteral("de") } });
        makeController();
        auto preparer = makePreparer();

        auto hashFor = [&](const QString &body) {
            setEvent(textEvent(body));
            std::optional<JobRequest> prepared;
            preparer->prepare(m_room, m_event,
                              { { QStringLiteral("source"),
                                  QStringLiteral("en") },
                                { QStringLiteral("target"),
                                  QStringLiteral("de") } },
                              [&](std::optional<JobRequest> request,
                                  ErrorCode) { prepared = std::move(request); });
            return prepared ? prepared->source.contentHash : QByteArray();
        };

        const QByteArray first = hashFor(QStringLiteral("hello"));
        const QByteArray second = hashFor(QStringLiteral("jello"));
        QCOMPARE(QStringLiteral("hello").size(), QStringLiteral("jello").size());
        QVERIFY(!first.isEmpty());
        QVERIFY(!second.isEmpty());
        QVERIFY(first != second);
    }

    void sourceLanguageIsRememberedPerRoomInMemoryOnly()
    {
        const QString roomTwo = QStringLiteral("!other:example.org");
        const QString eventTwo = QStringLiteral("$other");
        writeModel(QStringLiteral("de-en"), QStringLiteral("A"),
                   { { QStringLiteral("de"), QStringLiteral("en") } });
        writeModel(QStringLiteral("en-fr"), QStringLiteral("B"),
                   { { QStringLiteral("en"), QStringLiteral("fr") } });
        writeModel(QStringLiteral("lt-en"), QStringLiteral("C"),
                   { { QStringLiteral("lt"), QStringLiteral("en") } });
        makeController();

        TimelineEvent second = textEvent(QStringLiteral("other room"));
        second.roomId = roomTwo;
        second.eventId = eventTwo;
        m_client->events.insert(roomTwo, { second });
        auto modelTwo = std::make_unique<TimelineModel>();
        modelTwo->setClient(m_client);
        modelTwo->setRoomId(roomTwo);
        modelTwo->reloadFromBackend();

        PreparerContext ctx = context();
        ctx.modelFor = [this, modelTwo = modelTwo.get(), roomTwo](
                           const QString &roomId,
                           const QString &) -> TimelineModel * {
            if (roomId == m_room)
                return m_model.get();
            if (roomId == roomTwo)
                return modelTwo;
            return nullptr;
        };
        auto preparer = lightning::ai::createTranslationPreparer(ctx);
        QVERIFY(preparer);

        QSettings settings;
        settings.sync();
        const QStringList keysBefore = settings.allKeys();

        auto prepareSource = [&](const QString &roomId, const QString &eventId,
                                 const QVariantMap &params) {
            QString source;
            preparer->prepare(roomId, eventId, params,
                              [&](std::optional<JobRequest> request, ErrorCode) {
                if (request)
                    source = request->params.value(QStringLiteral("source"))
                                 .toString();
            });
            return source;
        };

        QCOMPARE(prepareSource(m_room, m_event,
                               { { QStringLiteral("source"),
                                   QStringLiteral("lt") },
                                 { QStringLiteral("target"),
                                   QStringLiteral("fr") } }),
                 QStringLiteral("lt"));
        QCOMPARE(prepareSource(m_room, m_event,
                               { { QStringLiteral("target"),
                                   QStringLiteral("fr") } }),
                 QStringLiteral("lt"));
        QCOMPARE(prepareSource(roomTwo, eventTwo,
                               { { QStringLiteral("target"),
                                   QStringLiteral("fr") } }),
                 QStringLiteral("en"));

        settings.sync();
        QCOMPARE(settings.allKeys(), keysBefore);
        for (const QString &key : settings.allKeys()) {
            QVERIFY(!key.endsWith(QStringLiteral("/source")));
            QVERIFY(settings.value(key).toString() != m_room);
        }
    }

    void guessesTheLanguage_data()
    {
        QTest::addColumn<QString>("text");
        QTest::addColumn<QString>("language");
        const auto row = [](const char *name, const char *text, const char *language) {
            QTest::newRow(name) << QString::fromUtf8(text) << QString::fromLatin1(language);
        };
        row("en", "The weather is beautiful today and we are going to the lake.", "en");
        row("en-short", "can you send me the log", "en");
        row("de", "Kannst du mir bitte die Datei schicken?", "de");
        row("fr", "Tu peux m'envoyer le fichier ?", "fr");
        row("es", "¿Puedes enviarme el archivo?", "es");
        row("it", "Mi puoi mandare il file?", "it");
        row("pt", "Não sei se é possível", "pt");
        row("nl", "Kun je me het bestand sturen?", "nl");
        row("lt", "Ar gali man atsiųsti failą?", "lt");
        row("lv", "Vai vari man atsūtīt failu?", "lv");
        row("et", "Ma ei tea kas see on võimalik", "et");
        row("fi", "En tiedä onko se mahdollista", "fi");
        row("sv", "Jag vet inte om det är möjligt", "sv");
        row("pl", "Nie wiem czy to możliwe", "pl");
        row("cs", "Dnes je krásné počasí a jedeme s dětmi k jezeru.", "cs");
        row("tr", "Bu mümkün mü bilmiyorum", "tr");
        row("ru", "Сегодня прекрасная погода, и мы едем на озеро.", "ru");
        row("uk", "Сьогодні чудова погода, і ми їдемо на озеро.", "uk");
        row("ja", "今日は天気がいいので、湖に行きます。", "ja");
        row("zh", "今天天气很好，我们要带孩子去湖边。", "zh");
        row("ko", "오늘 날씨가 좋아서 호수에 갑니다.", "ko");
        row("he", "מזג האוויר יפה היום", "he");
        row("ar", "الطقس جميل اليوم", "ar");
        row("link", "check https://example.org/de/das-ist and tell me what you think", "en");
        row("unknown-short", "hello world", "");
        row("unknown-danish", "Vejret er smukt i dag, og vi tager til søen", "");
        row("no-letters", "12:30 🎉", "");
    }

    void guessesTheLanguage()
    {
        QFETCH(QString, text);
        QFETCH(QString, language);
        QCOMPARE(lightning::ai::guessLanguage(text), language);
    }

    void writtenLanguageDecidesTheDirection()
    {
        writeModel(QStringLiteral("fi-en"), QStringLiteral("A"),
                   { { QStringLiteral("fi"), QStringLiteral("en") } });
        makeController();
        setEvent(textEvent(QStringLiteral("The weather is beautiful today and we are going out.")));

        QString direction;
        ErrorCode error = ErrorCode::None;
        const auto prepare = [&] {
            direction.clear();
            makePreparer()->prepare(
                m_room, m_event, {},
                [&](std::optional<JobRequest> request, ErrorCode result) {
                    error = result;
                    if (request)
                        direction = request->params.value(QStringLiteral("source")).toString()
                            + u'>' + request->params.value(QStringLiteral("target")).toString();
                });
        };
        prepare();
        QCOMPARE(direction, QString());
        QCOMPARE(error, ErrorCode::UnsupportedLanguage);

        writeModel(QStringLiteral("en-de"), QStringLiteral("B"),
                   { { QStringLiteral("en"), QStringLiteral("de") } });
        makeController();
        prepare();
        QCOMPARE(direction, QStringLiteral("en>de"));

        setEvent(textEvent(QStringLiteral("En tiedä onko se mahdollista")));
        prepare();
        QCOMPARE(direction, QStringLiteral("fi>en"));
    }

    void passesOrderedModelIdsAndExplicitLanguages()
    {
        writeModel(QStringLiteral("de-en"), QStringLiteral("A"),
                   { { QStringLiteral("de"), QStringLiteral("en") } });
        writeModel(QStringLiteral("en-fr"), QStringLiteral("B"),
                   { { QStringLiteral("en"), QStringLiteral("fr") } });
        makeController();
        auto preparer = makePreparer();

        std::optional<JobRequest> prepared;
        ErrorCode error = ErrorCode::None;
        preparer->prepare(m_room, m_event,
                          { { QStringLiteral("source"), QStringLiteral("de") },
                            { QStringLiteral("target"), QStringLiteral("fr") } },
                          [&](std::optional<JobRequest> request, ErrorCode result) {
            prepared = std::move(request);
            error = result;
        });
        QCOMPARE(error, ErrorCode::None);
        QVERIFY(prepared.has_value());
        QCOMPARE(prepared->capability, Capability::Translation);
        QCOMPARE(prepared->params.value(QStringLiteral("source")).toString(),
                 QStringLiteral("de"));
        QCOMPARE(prepared->params.value(QStringLiteral("target")).toString(),
                 QStringLiteral("fr"));
        QCOMPARE(prepared->params.value(QStringLiteral("modelIds"))
                     .toArray()
                     .toVariantList(),
                 (QVariantList{ QStringLiteral("de-en"),
                                QStringLiteral("en-fr") }));
        QCOMPARE(QString::fromUtf8(prepared->payload),
                 QStringLiteral("hello world"));
        QCOMPARE(prepared->payloadInfo.value(QStringLiteral("kind")).toString(),
                 QStringLiteral("text"));
    }

    void refusesMissingOrUnsupportedPair()
    {
        writeModel(QStringLiteral("de-en"), QStringLiteral("A"),
                   { { QStringLiteral("de"), QStringLiteral("en") } });
        makeController();
        auto preparer = makePreparer();

        bool called = false;
        ErrorCode error = ErrorCode::None;
        preparer->prepare(m_room, m_event,
                          { { QStringLiteral("source"), QStringLiteral("fr") },
                            { QStringLiteral("target"), QStringLiteral("es") } },
                          [&](std::optional<JobRequest> request, ErrorCode result) {
            called = true;
            error = result;
            QVERIFY(!request);
        });
        QVERIFY(called);
        QCOMPARE(error, ErrorCode::UnsupportedLanguage);

        called = false;
        error = ErrorCode::None;
        preparer->prepare(m_room, m_event,
                          { { QStringLiteral("source"), QStringLiteral("en") },
                            { QStringLiteral("target"), QStringLiteral("en") } },
                          [&](std::optional<JobRequest> request, ErrorCode result) {
            called = true;
            error = result;
            QVERIFY(!request);
        });
        QVERIFY(called);
        QCOMPARE(error, ErrorCode::UnsupportedLanguage);
    }

    void paneScopedSourceUsesTheCapturedModel()
    {
        TimelineEvent first = textEvent(QStringLiteral("from pane A"));
        m_client->events.insert(m_room, { first });
        m_model->reloadFromBackend();

        TimelineEvent second = textEvent(QStringLiteral("from pane B"));
        m_client->events.insert(m_room, { second });
        auto modelB = std::make_unique<TimelineModel>();
        modelB->setClient(m_client);
        modelB->setRoomId(m_room);
        modelB->reloadFromBackend();

        writeModel(QStringLiteral("en-de"), QStringLiteral("A"),
                   { { QStringLiteral("en"), QStringLiteral("de") } });
        makeController();

        PreparerContext ctx = context();
        ctx.modelForSource = [this, modelB = modelB.get()](
                                 const SourceScope &scope,
                                 const QString &) -> TimelineModel * {
            if (scope.accountGeneration != 4 || scope.composerGeneration != 7)
                return nullptr;
            if (scope.paneId == QStringLiteral("paneA"))
                return m_model.get();
            if (scope.paneId == QStringLiteral("paneB"))
                return modelB;
            return nullptr;
        };
        auto preparer = lightning::ai::createTranslationPreparer(ctx);
        QVERIFY(preparer);

        SourceScope scopeA;
        scopeA.accountId = m_client->currentUserId();
        scopeA.paneId = QStringLiteral("paneA");
        scopeA.accountGeneration = 4;
        scopeA.composerGeneration = 7;
        scopeA.roomId = m_room;
        SourceScope scopeB = scopeA;
        scopeB.paneId = QStringLiteral("paneB");

        std::optional<JobRequest> preparedA;
        preparer->prepareForSource(
            scopeA, m_room, m_event,
            { { QStringLiteral("source"), QStringLiteral("en") },
              { QStringLiteral("target"), QStringLiteral("de") } },
            [&](std::optional<JobRequest> request, ErrorCode) {
                preparedA = std::move(request);
            });
        QVERIFY(preparedA.has_value());
        QCOMPARE(QString::fromUtf8(preparedA->payload),
                 QStringLiteral("from pane A"));
        QVERIFY(preparer->sourceCurrent(preparedA->source));

        JobSource switched = preparedA->source;
        switched.paneId = QStringLiteral("paneB");
        QVERIFY(!preparer->sourceCurrent(switched));

        std::optional<JobRequest> preparedB;
        preparer->prepareForSource(
            scopeB, m_room, m_event,
            { { QStringLiteral("source"), QStringLiteral("en") },
              { QStringLiteral("target"), QStringLiteral("de") } },
            [&](std::optional<JobRequest> request, ErrorCode) {
                preparedB = std::move(request);
            });
        QVERIFY(preparedB.has_value());
        QCOMPARE(QString::fromUtf8(preparedB->payload),
                 QStringLiteral("from pane B"));
    }

    void sourceCurrentRejectsAnEditedSource()
    {
        writeModel(QStringLiteral("en-de"), QStringLiteral("A"),
                   { { QStringLiteral("en"), QStringLiteral("de") } });
        makeController();
        auto preparer = makePreparer();

        std::optional<JobRequest> prepared;
        preparer->prepare(m_room, m_event,
                          { { QStringLiteral("source"), QStringLiteral("en") },
                            { QStringLiteral("target"), QStringLiteral("de") } },
                          [&](std::optional<JobRequest> request, ErrorCode) {
            prepared = std::move(request);
        });
        QVERIFY(prepared.has_value());
        QVERIFY(preparer->sourceCurrent(prepared->source));

        setEvent(textEvent(QStringLiteral("hello jello")));
        QVERIFY(!preparer->sourceCurrent(prepared->source));
    }

    void sourceCurrentRejectsAnAccountSwitch()
    {
        writeModel(QStringLiteral("en-de"), QStringLiteral("A"),
                   { { QStringLiteral("en"), QStringLiteral("de") } });
        makeController();
        auto preparer = makePreparer();

        std::optional<JobRequest> prepared;
        preparer->prepare(m_room, m_event,
                          { { QStringLiteral("source"), QStringLiteral("en") },
                            { QStringLiteral("target"), QStringLiteral("de") } },
                          [&](std::optional<JobRequest> request, ErrorCode) {
            prepared = std::move(request);
        });
        QVERIFY(prepared.has_value());
        QVERIFY(preparer->sourceCurrent(prepared->source));

        m_client->userId = QStringLiteral("@other:example.org");
        QVERIFY(!preparer->sourceCurrent(prepared->source));
    }

    void preparedJobCompletesThroughTheFacade()
    {
        writeModel(QStringLiteral("en-de"), QStringLiteral("A"),
                   { { QStringLiteral("en"), QStringLiteral("de") } });
        makeController();
        enableTranslation();
        useProductionSourceRevision();
        m_ai->registerPreparer(Capability::Translation, makePreparer());

        const quint64 jobId = m_ai->runForEvent(
            QStringLiteral("translation"), m_room, m_event,
            { { QStringLiteral("source"), QStringLiteral("en") },
              { QStringLiteral("target"), QStringLiteral("de") } });
        QVERIFY(jobId != 0);
        QTRY_COMPARE(int(m_factory.runtime.runs.size()), 1);
        m_factory.runtime.finishNext();

        QTRY_COMPARE(result().value(QStringLiteral("state")).toString(),
                     QStringLiteral("done"));
        QCOMPARE(result().value(QStringLiteral("text")).toString(),
                 QStringLiteral("translated"));
    }

    void editedSourceReportsSourceChangedThroughTheFacade()
    {
        writeModel(QStringLiteral("en-de"), QStringLiteral("A"),
                   { { QStringLiteral("en"), QStringLiteral("de") } });
        makeController();
        enableTranslation();
        useProductionSourceRevision();
        m_ai->registerPreparer(Capability::Translation, makePreparer());

        const quint64 jobId = m_ai->runForEvent(
            QStringLiteral("translation"), m_room, m_event,
            { { QStringLiteral("source"), QStringLiteral("en") },
              { QStringLiteral("target"), QStringLiteral("de") } });
        QVERIFY(jobId != 0);
        QTRY_COMPARE(int(m_factory.runtime.runs.size()), 1);

        setEvent(textEvent(QStringLiteral("jello world")));
        m_factory.runtime.finishNext();

        QTRY_COMPARE(result().value(QStringLiteral("state")).toString(),
                     QStringLiteral("failed"));
        QCOMPARE(result().value(QStringLiteral("errorId")).toString(),
                 QStringLiteral("source_changed"));
    }

    void paneScopedCompletion_data()
    {
        QTest::addColumn<bool>("replaceComposer");
        QTest::newRow("same composer") << false;
        QTest::newRow("replaced composer") << true;
    }

    void paneScopedCompletion()
    {
        QFETCH(bool, replaceComposer);
        writeModel(QStringLiteral("en-de"), QStringLiteral("A"),
                   { { QStringLiteral("en"), QStringLiteral("de") } });
        makeController();
        enableTranslation();
        useProductionSourceRevision();

        SourceScope current;
        current.accountId = m_client->currentUserId();
        current.accountGeneration = 4;
        current.composerGeneration = 7;
        current.paneId = QStringLiteral("paneA");
        current.roomId = m_room;
        m_ai->setSourceResolver(
            [&current](const QString &, const QString &, const QString &, const QString &) {
                return current;
            },
            [](const SourceScope &) { return true; });
        PreparerContext ctx = context();
        ctx.modelForSource = [this, &current](const SourceScope &scope, const QString &) {
            return scope.accountGeneration == current.accountGeneration
                    && scope.composerGeneration == current.composerGeneration
                ? m_model.get() : nullptr;
        };
        m_ai->registerPreparer(Capability::Translation,
                               lightning::ai::createTranslationPreparer(ctx));

        const quint64 jobId = m_ai->runForEventInPane(
            current.paneId, QStringLiteral("translation"), m_room, m_event,
            { { QStringLiteral("source"), QStringLiteral("en") },
              { QStringLiteral("target"), QStringLiteral("de") },
              { QStringLiteral("unused"), QStringLiteral("drop this") } });
        QVERIFY(jobId != 0);
        QTRY_COMPARE(int(m_factory.runtime.runs.size()), 1);
        QVERIFY(!m_factory.runtime.runs.first().params.contains(QStringLiteral("unused")));
        if (replaceComposer)
            ++current.composerGeneration;
        m_factory.runtime.finishNext();

        const auto paneResult = [this, &current] {
            return m_ai->resultForPane(current.paneId, m_event,
                                       QStringLiteral("translation"), QString());
        };
        if (replaceComposer) {
            QTRY_COMPARE(paneResult().value(QStringLiteral("errorId")).toString(),
                         QStringLiteral("source_changed"));
        } else {
            QTRY_COMPARE(paneResult().value(QStringLiteral("state")).toString(),
                         QStringLiteral("done"));
            QCOMPARE(paneResult().value(QStringLiteral("text")).toString(),
                     QStringLiteral("translated"));
        }
    }

    void factoryNeedsAControllerAndModelResolver()
    {
        PreparerContext empty;
        QVERIFY(!lightning::ai::createTranslationPreparer(empty));
    }
};

QTEST_MAIN(AiTranslationTest)
#include "AiTranslationTest.moc"
