// MSC3381 poll text is plain text from the sender (break-it B002/B039/B137).
//
// The poll card's question and answer labels used Qt's default AutoText, so a
// remote poll whose question carried `<img src=...>` made every viewer fetch
// that URL the moment the row rendered (an IP leak to a third party, no click
// needed), `<a>` became a live link whose target differed from its label and
// `<h1>` a huge heading. The Create poll dialog's "as sent" preview did the
// same, and wrapped a long unbroken word differently from the timeline.
//
// These load the real components and watch the engine's network access: a
// control Text with the same markup proves the harness can see a fetch, so
// "no request" from the poll labels is evidence, not silence.
#include <QtTest/QtTest>

#include <QAccessible>
#include <QElapsedTimer>
#include <QMutex>
#include <QMutexLocker>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlPropertyMap>
#include <QScopeGuard>
#include <QQmlNetworkAccessManagerFactory>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "matrix/MockMatrixClient.h"
#include "models/MessageComposer.h"

namespace {
constexpr int kSignalTimeoutMs = 5000;

QStringList s_announcements;
void captureAnnouncement(QAccessibleEvent *event)
{
    if (event->type() == QAccessible::Announcement)
        s_announcements.append(
            static_cast<QAccessibleAnnouncementEvent *>(event)->message());
}

struct RequestLog {
    QMutex mutex;
    QStringList urls;
    void add(const QUrl &url)
    {
        QMutexLocker lock(&mutex);
        urls.append(url.toString());
    }
    bool any(const QString &needle)
    {
        QMutexLocker lock(&mutex);
        for (const QString &u : std::as_const(urls))
            if (u.contains(needle))
                return true;
        return false;
    }
};

class RecordingNam : public QNetworkAccessManager
{
public:
    RecordingNam(RequestLog *log, QObject *parent)
        : QNetworkAccessManager(parent), m_log(log) {}

protected:
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &request,
                                 QIODevice *outgoing) override
    {
        m_log->add(request.url());
        return QNetworkAccessManager::createRequest(
            op, QNetworkRequest(QUrl(QStringLiteral("data:,"))), outgoing);
    }

private:
    RequestLog *m_log;
};

class RecordingNamFactory : public QQmlNetworkAccessManagerFactory
{
public:
    explicit RecordingNamFactory(RequestLog *log) : m_log(log) {}
    QNetworkAccessManager *create(QObject *parent) override
    {
        return new RecordingNam(m_log, parent);
    }

private:
    RequestLog *m_log;
};

const QString kTrackerQuestion = QStringLiteral(
    "track <img src=\"http://poll-question.invalid/tracker.png\"> "
    "<a href=\"https://evil.example/phish\">click me</a> <h1>HUGE</h1>");
const QString kTrackerAnswer = QStringLiteral(
    "a <img src=\"http://poll-answer.invalid/ans.png\"> <b>bold</b>");

constexpr int kPlainText = 0;
constexpr int kWrap = 4;

QQuickItem *findVisual(QQuickItem *parent, const QString &name)
{
    if (!parent)
        return nullptr;
    for (QQuickItem *child : parent->childItems()) {
        if (child->objectName() == name)
            return child;
        if (QQuickItem *hit = findVisual(child, name))
            return hit;
    }
    return nullptr;
}

void findAllVisual(QQuickItem *parent, const QString &name,
                   QList<QQuickItem *> &out)
{
    if (!parent)
        return;
    for (QQuickItem *child : parent->childItems()) {
        if (child->objectName() == name)
            out.append(child);
        findAllVisual(child, name, out);
    }
}

void settle(int ms = 300)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}
}

class PollTextQmlTest : public QObject
{
    Q_OBJECT

    static QVariantMap pollFixture()
    {
        QVariantMap f;
        f.insert(QStringLiteral("isVirtual"), false);
        f.insert(QStringLiteral("isStateActivity"), false);
        f.insert(QStringLiteral("isCallEvent"), false);
        f.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
        f.insert(QStringLiteral("showSenderIdentity"), true);
        f.insert(QStringLiteral("eventId"), QStringLiteral("$poll"));
        f.insert(QStringLiteral("itemId"), QStringLiteral("poll-item"));
        f.insert(QStringLiteral("sender"), QStringLiteral("@bk068:mock.local"));
        f.insert(QStringLiteral("senderDisplayName"), QStringLiteral("bk068"));
        f.insert(QStringLiteral("senderInitials"), QStringLiteral("B"));
        f.insert(QStringLiteral("body"), QStringLiteral("poll fallback"));
        f.insert(QStringLiteral("eventType"), 0);
        f.insert(QStringLiteral("status"), 0);
        f.insert(QStringLiteral("isOwn"), false);
        f.insert(QStringLiteral("timestamp"), QDateTime::currentDateTimeUtc());
        f.insert(QStringLiteral("redacted"), false);
        f.insert(QStringLiteral("edited"), false);
        f.insert(QStringLiteral("isEncrypted"), false);
        f.insert(QStringLiteral("isDecrypted"), true);
        f.insert(QStringLiteral("undecryptable"), false);
        f.insert(QStringLiteral("errorKind"), QString{});
        f.insert(QStringLiteral("isImage"), false);
        f.insert(QStringLiteral("isFile"), false);
        f.insert(QStringLiteral("isVideo"), false);
        f.insert(QStringLiteral("isAudio"), false);
        f.insert(QStringLiteral("isSticker"), false);
        f.insert(QStringLiteral("mediaIsVoice"), false);
        f.insert(QStringLiteral("mediaDurationMs"), 0);
        f.insert(QStringLiteral("mediaWidth"), 0);
        f.insert(QStringLiteral("mediaHeight"), 0);
        f.insert(QStringLiteral("mediaSize"), 0);
        f.insert(QStringLiteral("mediaSourceAvailable"), false);
        f.insert(QStringLiteral("mediaMimetype"), QString{});
        f.insert(QStringLiteral("reactions"), QVariantList{});
        f.insert(QStringLiteral("replyToEventId"), QString{});
        f.insert(QStringLiteral("isThreadRoot"), false);
        f.insert(QStringLiteral("mentionsMe"), false);
        f.insert(QStringLiteral("mentionsRoom"), false);
        f.insert(QStringLiteral("isLocalEcho"), false);
        f.insert(QStringLiteral("readReceipts"), QVariantList{});
        f.insert(QStringLiteral("readReceiptsTotal"), 0);
        f.insert(QStringLiteral("sentReceipt"), false);
        f.insert(QStringLiteral("isPoll"), true);
        f.insert(QStringLiteral("pollQuestion"), kTrackerQuestion);
        f.insert(QStringLiteral("pollKind"), QStringLiteral("disclosed"));
        f.insert(QStringLiteral("pollEnded"), false);
        f.insert(QStringLiteral("pollMaxSelections"), 1);
        f.insert(QStringLiteral("pollTotalVoters"), 1);
        f.insert(QStringLiteral("canEndPoll"), false);
        QVariantMap a;
        a.insert(QStringLiteral("id"), QStringLiteral("a1"));
        a.insert(QStringLiteral("text"), kTrackerAnswer);
        a.insert(QStringLiteral("count"), 1);
        a.insert(QStringLiteral("byMe"), false);
        QVariantMap b;
        b.insert(QStringLiteral("id"), QStringLiteral("a2"));
        b.insert(QStringLiteral("text"),
                 QStringLiteral("<a href=\"https://evil.example/\">lnk</a>"));
        b.insert(QStringLiteral("count"), 0);
        b.insert(QStringLiteral("byMe"), false);
        f.insert(QStringLiteral("pollAnswers"), QVariantList{a, b});
        return f;
    }

    static bool controlFetches(QQmlEngine *engine, RequestLog &log,
                               QQuickItem *parentItem)
    {
        QQmlComponent comp(engine);
        comp.setData("import QtQuick\nText { text: 'x <img "
                     "src=\"http://control.invalid/c.png\">' }",
                     QUrl());
        std::unique_ptr<QObject> obj(comp.create());
        auto *item = qobject_cast<QQuickItem *>(obj.get());
        if (!item)
            return false;
        item->setParentItem(parentItem);
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < kSignalTimeoutMs) {
            if (log.any(QStringLiteral("control.invalid")))
                return true;
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        return false;
    }

    struct ResponseRecorder : MockMatrixClient {
        int calls = 0;
        quint64 nextOp = 1000;
        quint64 lastOp = 0;
        QStringList lastAnswers;
        QString lastEventId;
        QString lastThreadRoot;
        quint64 sendPollResponse(const QString &roomId, const QString &threadRootId,
                                 const QString &pollStartEventId,
                                 const QStringList &answerIds) override
        {
            Q_UNUSED(roomId);
            ++calls;
            lastThreadRoot = threadRootId;
            lastEventId = pollStartEventId;
            lastAnswers = answerIds;
            lastOp = ++nextOp;
            return lastOp;
        }
        // The backend's queue admission, then its definitive answer.
        void admit(quint64 op)
        {
            Q_EMIT roomSendFinished(op, QStringLiteral("!poll:mock.local"), true,
                                    QStringLiteral("queued"));
        }
        void finish(quint64 op, bool ok = true,
                    const QString &category = QString())
        {
            Q_EMIT roomSendFinished(op, QStringLiteral("!poll:mock.local"), ok,
                                    category);
        }
    };

    struct ClientGuard {
        AppController &a;
        ~ClientGuard() { a.composer()->setClient(nullptr); }
    };

    // A live row model: unlike a QVariantMap context property, its keys notify
    // bindings, which is what an echo or a poll end changing the row looks like.
    static QQmlPropertyMap *rowModel(const QVariantMap &from, int maxSelections)
    {
        auto *map = new QQmlPropertyMap;
        for (auto it = from.cbegin(); it != from.cend(); ++it)
            map->insert(it.key(), it.value());
        map->insert(QStringLiteral("pollMaxSelections"), maxSelections);
        return map;
    }
    static QVariantList answersWith(QVariantList answers, const QString &id,
                                    bool byMe, int count)
    {
        for (QVariant &value : answers) {
            QVariantMap answer = value.toMap();
            if (answer.value(QStringLiteral("id")).toString() != id)
                continue;
            answer.insert(QStringLiteral("byMe"), byMe);
            answer.insert(QStringLiteral("count"), count);
            value = answer;
        }
        return answers;
    }

    void loadPollDelegate(QQmlApplicationEngine &engine, QQuickWindow &window,
                          QQuickItem **root, AppController &app,
                          ResponseRecorder &recorder,
                          QQmlPropertyMap **modelOut = nullptr,
                          int maxSelections = 1)
    {
        // The mock only answers polls in its demo mode; the recorder keeps
        // the responses out of any timeline by overriding the call itself.
        recorder.setScreenshotDemoMode(true);
        app.composer()->setClient(&recorder);
        app.composer()->setRoomId(QStringLiteral("!poll:mock.local"));
        QQmlPropertyMap *model = rowModel(pollFixture(), maxSelections);
        model->setParent(&engine);
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &app);
        engine.rootContext()->setContextProperty(QStringLiteral("model"), model);
        QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("MessageDelegate"));
        QVERIFY(!created.isEmpty() || created.wait(kSignalTimeoutMs));
        *root = qobject_cast<QQuickItem *>(
            created.at(0).at(0).value<QObject *>());
        QVERIFY2(*root, "MessageDelegate did not load");
        window.resize(720, 600);
        (*root)->setParentItem(window.contentItem());
        (*root)->setWidth(640);
        window.show();
        settle();
        QQuickItem *card = findVisual(*root, QStringLiteral("pollCard"));
        QVERIFY2(card && card->property("canVote").toBool(),
                 "the mock composer must allow voting for this test to mean "
                 "anything");
        if (modelOut)
            *modelOut = model;
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("poll-text-qml-test"));
    }

    void aRemotePollsMarkupIsLiteralAndFetchesNothing()
    {
        AppController app(AppController::MockBackend);
        RequestLog log;
        RecordingNamFactory factory(&log);

        QQmlApplicationEngine engine;
        engine.setNetworkAccessManagerFactory(&factory);
        engine.rootContext()->setContextProperty("app", &app);
        engine.rootContext()->setContextProperty("model", pollFixture());
        QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("MessageDelegate"));
        QVERIFY(!created.isEmpty() || created.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(
            created.at(0).at(0).value<QObject *>());
        QVERIFY2(root, "MessageDelegate did not load");
        QQuickWindow window;
        window.resize(720, 600);
        root->setParentItem(window.contentItem());
        root->setWidth(640);
        window.show();
        settle();

        QQuickItem *question = findVisual(root, QStringLiteral("pollQuestion"));
        QVERIFY2(question, "no pollQuestion label: the poll card did not load");
        QCOMPARE(question->property("textFormat").toInt(), kPlainText);
        QCOMPARE(question->property("text").toString(), kTrackerQuestion);

        QList<QQuickItem *> answers;
        findAllVisual(root, QStringLiteral("pollAnswerText"), answers);
        QCOMPARE(answers.size(), 2);
        for (QQuickItem *answer : std::as_const(answers))
            QCOMPARE(answer->property("textFormat").toInt(), kPlainText);

        QVERIFY2(controlFetches(&engine, log, window.contentItem()),
                 "the harness never saw the control Text fetch its <img>; "
                 "a missing request below would prove nothing");
        settle();
        QVERIFY2(!log.any(QStringLiteral("poll-question.invalid")),
                 "the poll question fetched its <img> (tracker request)");
        QVERIFY2(!log.any(QStringLiteral("poll-answer.invalid")),
                 "a poll answer fetched its <img> (tracker request)");
    }

    void theCreatePollPreviewDrawsWhatTheTimelineWill()
    {
        AppController app(AppController::MockBackend);
        RequestLog log;
        RecordingNamFactory factory(&log);

        QQmlEngine engine;
        engine.setNetworkAccessManagerFactory(&factory);
        engine.rootContext()->setContextProperty("app", &app);
        QQmlComponent comp(&engine);
        comp.setData("import QtQuick\nimport QtQuick.Controls\n"
                     "import MatrixClient\n"
                     "ApplicationWindow { width: 900; height: 760;"
                     " visible: true; property alias dialog: d;"
                     " CreatePollDialog { id: d } }",
                     QUrl());
        std::unique_ptr<QObject> windowObj(comp.create());
        QVERIFY2(windowObj, qPrintable(comp.errorString()));
        auto *dialog = windowObj->property("dialog").value<QObject *>();
        QVERIFY(dialog);
        QMetaObject::invokeMethod(dialog, "openDialog");
        settle();

        auto *contentItem =
            dialog->property("contentItem").value<QQuickItem *>();
        QVERIFY(contentItem);
        QQuickItem *field =
            findVisual(contentItem, QStringLiteral("pollQuestionField"));
        QVERIFY2(field, "no pollQuestionField in the dialog");
        QVERIFY(field->setProperty("text", kTrackerQuestion));
        QQmlExpression setAnswers(
            engine.contextForObject(dialog), dialog,
            QStringLiteral("answerModel.setProperty(0, 'answerText', '%1');"
                           "answerModel.setProperty(1, 'answerText', 'b');"
                           "bumpAnswerRevision()")
                .arg(QString(kTrackerAnswer).replace(QLatin1Char('\''),
                                                     QStringLiteral("\\'"))));
        setAnswers.evaluate();
        QVERIFY2(!setAnswers.hasError(),
                 qPrintable(setAnswers.error().toString()));
        settle();

        QQuickItem *preview =
            findVisual(contentItem, QStringLiteral("pollPreviewQuestion"));
        QVERIFY2(preview, "no pollPreviewQuestion in the dialog");
        QCOMPARE(preview->property("textFormat").toInt(), kPlainText);
        QCOMPARE(preview->property("wrapMode").toInt(), kWrap);

        QList<QQuickItem *> answers;
        findAllVisual(contentItem, QStringLiteral("pollPreviewAnswer"), answers);
        QVERIFY2(!answers.isEmpty(), "no pollPreviewAnswer rows");
        for (QQuickItem *answer : std::as_const(answers))
            QCOMPARE(answer->property("textFormat").toInt(), kPlainText);

        QVERIFY2(controlFetches(&engine, log, contentItem),
                 "the harness never saw the control Text fetch its <img>");
        settle();
        QVERIFY2(!log.any(QStringLiteral("poll-question.invalid")),
                 "the preview question fetched its <img>");
        QVERIFY2(!log.any(QStringLiteral("poll-answer.invalid")),
                 "the preview answer fetched its <img>");

        QVERIFY(field->setProperty("text", QString(300, QLatin1Char('A'))));
        settle(100);
        const qreal contentWidth = preview->property("contentWidth").toReal();
        QVERIFY2(preview->width() > 0, "the preview question measured empty");
        QVERIFY2(contentWidth <= preview->width() + 1.0,
                 qPrintable(QStringLiteral(
                     "a long unbroken question is %1px wide in a %2px "
                     "preview: it runs off the card instead of wrapping")
                     .arg(contentWidth).arg(preview->width())));
    }

    void rapidClicksToggleFromThePendingSelectionAndTheCapSpeaks()
    {
        AppController app(AppController::MockBackend);
        MockMatrixClient pollClient;
        pollClient.setScreenshotDemoMode(true);
        app.composer()->setClient(&pollClient);
        struct ClientGuard {
            AppController &a;
            ~ClientGuard() { a.composer()->setClient(nullptr); }
        } clientGuard{app};
        QQmlApplicationEngine engine;
        QVariantMap fixture = pollFixture();
        fixture.insert(QStringLiteral("pollMaxSelections"), 2);
        QVariantMap c;
        c.insert(QStringLiteral("id"), QStringLiteral("a3"));
        c.insert(QStringLiteral("text"), QStringLiteral("three"));
        c.insert(QStringLiteral("count"), 0);
        c.insert(QStringLiteral("byMe"), false);
        QVariantList answers = fixture.value(QStringLiteral("pollAnswers")).toList();
        answers.append(c);
        fixture.insert(QStringLiteral("pollAnswers"), answers);
        engine.rootContext()->setContextProperty("app", &app);
        engine.rootContext()->setContextProperty("model", fixture);
        QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("MessageDelegate"));
        QVERIFY(!created.isEmpty() || created.wait(kSignalTimeoutMs));
        auto *root = qobject_cast<QQuickItem *>(
            created.at(0).at(0).value<QObject *>());
        QVERIFY2(root, "MessageDelegate did not load");
        QQuickWindow window;
        window.resize(720, 600);
        root->setParentItem(window.contentItem());
        root->setWidth(640);
        window.show();
        settle();

        QQuickItem *card = findVisual(root, QStringLiteral("pollCard"));
        QVERIFY2(card, "no pollCard");
        QVERIFY2(card->property("canVote").toBool(),
                 "the mock composer must allow voting for this test to mean "
                 "anything");
        auto toggle = [&](const char *id) {
            QVERIFY(QMetaObject::invokeMethod(
                card, "toggleAnswer", Q_ARG(QVariant, QString::fromLatin1(id))));
        };
        auto own = [&]() {
            QVariant out;
            QMetaObject::invokeMethod(card, "ownSelection",
                                      Q_RETURN_ARG(QVariant, out));
            return out.toStringList();
        };
        QQuickItem *hint = findVisual(root, QStringLiteral("pollCapHint"));
        QVERIFY(hint);
        QVERIFY(!hint->isVisible());

        toggle("a1");
        QCOMPARE(own(), QStringList{QStringLiteral("a1")});
        toggle("a2");
        QCOMPARE(own().size(), 2);
        QVERIFY(!hint->isVisible());
        toggle("a3");
        QCOMPARE(own().size(), 2);
        QVERIFY2(hint->isVisible(), "a refused pick gave no explanation");
        toggle("a1");
        QCOMPARE(own(), QStringList{QStringLiteral("a2")});
    }

    void aPendingVoteIsCheckedAndAnnouncedBeforeTheEchoArrives()
    {
        AppController app(AppController::MockBackend);
        ClientGuard guard{app};
        Q_UNUSED(guard);
        ResponseRecorder recorder;
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QQuickItem *root = nullptr;
        loadPollDelegate(engine, window, &root, app, recorder);
        if (!root)
            return;

        QQuickItem *card = findVisual(root, QStringLiteral("pollCard"));
        QVERIFY(QMetaObject::invokeMethod(
            card, "toggleAnswer", Q_ARG(QVariant, QStringLiteral("a1"))));

        QQuickItem *a1 = nullptr;
        QList<QQuickItem *> answerRows;
        findAllVisual(root, QStringLiteral("pollAnswer"), answerRows);
        for (QQuickItem *row : std::as_const(answerRows)) {
            const QVariantMap md = row->property("modelData").toMap();
            QQmlExpression ex(qmlContext(row), row,
                              QStringLiteral("Accessible.checked"));
            if (md.value(QStringLiteral("id")).toString() == QLatin1String("a1")) {
                a1 = row;
            } else {
                QVERIFY2(!ex.hasError(),
                         qPrintable(ex.error().toString()));
                QVERIFY2(!ex.evaluate().toBool(),
                         "an unselected answer reads as checked");
            }
        }
        QVERIFY2(a1, "no a1 poll answer row");
        QQmlExpression ex(qmlContext(a1), a1, QStringLiteral("Accessible.checked"));
        QVERIFY2(!ex.hasError(), qPrintable(ex.error().toString()));
        QVERIFY2(ex.evaluate().toBool(),
                 "the pending vote is not Accessible.checked before the echo");

        QQuickItem *pending = findVisual(root, QStringLiteral("pollVotePending"));
        QVERIFY2(pending && pending->isVisible(),
                 "a pending vote showed no submitting state");
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Recording your vote…"));

        // The served tally must not change: the vote is not counted yet.
        QVariant own;
        QMetaObject::invokeMethod(card, "ownSelection",
                                  Q_RETURN_ARG(QVariant, own));
        QCOMPARE(own.toStringList(), QStringList{QStringLiteral("a1")});
        QCOMPARE(recorder.calls, 1);
        QCOMPARE(recorder.lastAnswers, QStringList{QStringLiteral("a1")});
    }

    void aDelayedVoteStaysUnretryableThroughLateAdmissionAndPending()
    {
        s_announcements.clear();
        const auto previous = QAccessible::installUpdateHandler(captureAnnouncement);
        const auto remove = qScopeGuard([previous] {
            QAccessible::installUpdateHandler(previous);
        });
        AppController app(AppController::MockBackend);
        ClientGuard guard{app};
        Q_UNUSED(guard);
        ResponseRecorder recorder;
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QQuickItem *root = nullptr;
        QQmlPropertyMap *model = nullptr;
        loadPollDelegate(engine, window, &root, app, recorder, &model);
        if (!root)
            return;

        QQuickItem *card = findVisual(root, QStringLiteral("pollCard"));
        auto toggle = [&](const char *id) {
            return QMetaObject::invokeMethod(
                card, "toggleAnswer",
                Q_ARG(QVariant, QString::fromLatin1(id)));
        };
        QVERIFY(toggle("a1"));
        const quint64 first = recorder.lastOp;

        auto *timer = card->findChild<QObject *>(
            QStringLiteral("pollPendingExpiryTimer"));
        QVERIFY2(timer, "no pollPendingExpiryTimer");

        // Early admission only starts the UI delay; it is not a sent vote.
        recorder.admit(first);
        settle();
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Recording your vote…"));
        QVERIFY2(!s_announcements.contains(
                     QStringLiteral("Your vote is still being sent.")),
                 "admission announced a delay before the UI delay elapsed");
        QCOMPARE(card->property("pendingSelection").toStringList(),
                 QStringList{QStringLiteral("a1")});
        QQuickItem *retry = findVisual(root, QStringLiteral("pollVoteRetry"));
        QVERIFY(!retry || !retry->isVisible());

        // After the UI delay an admitted vote with no answer is delayed.
        timer->setProperty("interval", 0);
        QVERIFY(QMetaObject::invokeMethod(timer, "restart"));
        settle();
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Your vote is still being sent."));
        QCOMPARE(s_announcements.count(
                     QStringLiteral("Your vote is still being sent.")),
                 1);
        QVERIFY2(!s_announcements.contains(
                     QStringLiteral("Your vote may not have been sent.")),
                 "a delay was announced as a refusal");
        QQuickItem *pending = findVisual(root, QStringLiteral("pollVotePending"));
        QVERIFY2(pending && pending->isVisible(),
                 "a delayed vote lost its submitting state");
        QCOMPARE(pending->property("text").toString(),
                 QStringLiteral("Your vote is still being sent."));
        QQuickItem *failed = findVisual(root, QStringLiteral("pollVoteFailed"));
        QVERIFY(!failed || !failed->isVisible());
        retry = findVisual(root, QStringLiteral("pollVoteRetry"));
        QVERIFY2(!retry || !retry->isVisible(),
                 "a delayed outstanding vote offered a duplicate retry");

        // A late admission does not undo the delay or announce it again.
        recorder.admit(first);
        settle();
        QVERIFY2(card->property("voteDelayed").toBool(),
                 "a late admission cleared the delay");
        QCOMPARE(pending->property("text").toString(),
                 QStringLiteral("Your vote is still being sent."));
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Your vote is still being sent."));
        QCOMPARE(s_announcements.count(
                     QStringLiteral("Your vote is still being sent.")),
                 1);
        QQuickItem *noRetry = findVisual(root, QStringLiteral("pollVoteRetry"));
        QVERIFY(!noRetry || !noRetry->isVisible());
        QCOMPARE(card->property("pendingSelection").toStringList(),
                 QStringList{QStringLiteral("a1")});

        // A matching tally that predates the watcher's answer is not proof.
        model->insert(QStringLiteral("pollAnswers"),
                      answersWith(model->value(QStringLiteral("pollAnswers")).toList(),
                                  QStringLiteral("a1"), true, 2));
        settle();
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Your vote is still being sent."));
        QVERIFY2(!s_announcements.contains(QStringLiteral("Your vote was recorded.")),
                 "a tally from before the outcome claimed a recorded vote");
        QCOMPARE(card->property("pendingSelection").toStringList(),
                 QStringList{QStringLiteral("a1")});

        // The watcher gives up: visible and announced uncertainty, no Retry.
        recorder.finish(first, false, QStringLiteral("pending"));
        settle();
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Your vote may not have been sent."));
        QCOMPARE(s_announcements.count(
                     QStringLiteral("Your vote may not have been sent.")),
                 1);
        QVERIFY2(!s_announcements.contains(QStringLiteral("Your vote was recorded.")),
                 "an uncertain result claimed a recorded vote");
        QQuickItem *uncertain = findVisual(root, QStringLiteral("pollVoteFailed"));
        QVERIFY2(uncertain && uncertain->isVisible(),
                 "a watcher expiry left no visible uncertain state");
        QCOMPARE(uncertain->property("text").toString(),
                 QStringLiteral("Your vote may not have been sent."));
        QQuickItem *stillNoRetry = findVisual(root, QStringLiteral("pollVoteRetry"));
        QVERIFY2(!stillNoRetry || !stillNoRetry->isVisible(),
                 "an uncertain outcome offered a duplicate retry");
        QQuickItem *noPending = findVisual(root, QStringLiteral("pollVotePending"));
        QVERIFY(!noPending || !noPending->isVisible());
        // The tally already matched, but it may belong to an earlier request.
        QCOMPARE(card->property("pendingSelection").toStringList(),
                 QStringList{QStringLiteral("a1")});

        // A tally that changes later to match retires the uncertainty without
        // claiming a correlated confirmation.
        model->insert(QStringLiteral("pollAnswers"),
                      answersWith(model->value(QStringLiteral("pollAnswers")).toList(),
                                  QStringLiteral("a1"), false, 0));
        settle();
        QCOMPARE(card->property("pendingSelection").toStringList(),
                 QStringList{QStringLiteral("a1")});
        model->insert(QStringLiteral("pollAnswers"),
                      answersWith(model->value(QStringLiteral("pollAnswers")).toList(),
                                  QStringLiteral("a1"), true, 3));
        settle();
        QCOMPARE(card->property("pendingSelection").toList().size(), 0);
        QQuickItem *noUncertain = findVisual(root, QStringLiteral("pollVoteFailed"));
        QVERIFY(!noUncertain || !noUncertain->isVisible());
        QVERIFY2(!s_announcements.contains(QStringLiteral("Your vote was recorded.")),
                 "the later tally claimed a correlated confirmation");

        // Only a genuine rejection of the latest intent exposes Retry.
        timer->setProperty("interval", 8000);
        QVERIFY(toggle("a2"));
        const quint64 second = recorder.lastOp;
        QVERIFY(second != first);
        QCOMPARE(recorder.lastAnswers, QStringList{QStringLiteral("a2")});
        const int failuresBefore = s_announcements.count(
            QStringLiteral("Your vote may not have been sent."));
        recorder.finish(second, false, QStringLiteral("rejected"));
        settle();
        QCOMPARE(s_announcements.count(
                     QStringLiteral("Your vote may not have been sent.")),
                 failuresBefore + 1);
        QQuickItem *failedNow = findVisual(root, QStringLiteral("pollVoteFailed"));
        QVERIFY2(failedNow && failedNow->isVisible(),
                 "a refused vote offered no failure state");
        retry = findVisual(root, QStringLiteral("pollVoteRetry"));
        QVERIFY2(retry && retry->isVisible(), "a refused vote offered no retry");
        QCOMPARE(card->property("pendingSelection").toStringList(),
                 QStringList{QStringLiteral("a2")});

        const int before = recorder.calls;
        QVERIFY(QMetaObject::invokeMethod(card, "retryVote"));
        QCOMPARE(recorder.calls, before + 1);
        QCOMPARE(recorder.lastAnswers, QStringList{QStringLiteral("a2")});
    }

    void aConfirmedSendKeepsTheIntentUntilTheTallyCatchesUp()
    {
        s_announcements.clear();
        const auto previous = QAccessible::installUpdateHandler(captureAnnouncement);
        const auto remove = qScopeGuard([previous] {
            QAccessible::installUpdateHandler(previous);
        });
        AppController app(AppController::MockBackend);
        ClientGuard guard{app};
        Q_UNUSED(guard);
        ResponseRecorder recorder;
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QQuickItem *root = nullptr;
        QQmlPropertyMap *model = nullptr;
        loadPollDelegate(engine, window, &root, app, recorder, &model);
        if (!root)
            return;

        QQuickItem *card = findVisual(root, QStringLiteral("pollCard"));
        QVERIFY(QMetaObject::invokeMethod(
            card, "toggleAnswer", Q_ARG(QVariant, QStringLiteral("a1"))));
        QVERIFY(s_announcements.contains(QStringLiteral("Recording your vote…")));

        // The send is confirmed before the served tally changes.
        recorder.finish(recorder.lastOp);
        settle();
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Your vote was recorded."));
        QVERIFY2(s_announcements.contains(QStringLiteral("Your vote was recorded.")),
                 "the confirmation was not announced to assistive technology");
        QCOMPARE(card->property("pendingSelection").toList().size(), 1);
        QQuickItem *a1 = nullptr;
        QList<QQuickItem *> answerRows;
        findAllVisual(root, QStringLiteral("pollAnswer"), answerRows);
        for (QQuickItem *row : std::as_const(answerRows)) {
            if (row->property("modelData").toMap()
                    .value(QStringLiteral("id")).toString()
                == QLatin1String("a1"))
                a1 = row;
        }
        QVERIFY(a1);
        QQmlExpression checked(qmlContext(a1), a1,
                               QStringLiteral("Accessible.checked"));
        QVERIFY(checked.evaluate().toBool());

        // The served tally now catches up; the intended selection retires.
        model->insert(QStringLiteral("pollAnswers"),
                      answersWith(model->value(QStringLiteral("pollAnswers")).toList(),
                                  QStringLiteral("a1"), true, 2));
        settle();
        QVariant own;
        QMetaObject::invokeMethod(card, "ownSelection",
                                  Q_RETURN_ARG(QVariant, own));
        QCOMPARE(own.toStringList(), QStringList{QStringLiteral("a1")});
        QCOMPARE(card->property("pendingSelection").toList().size(), 0);
        QQuickItem *noPending = findVisual(root, QStringLiteral("pollVotePending"));
        QVERIFY(!noPending || !noPending->isVisible());
        QQuickItem *noFail = findVisual(root, QStringLiteral("pollVoteFailed"));
        QVERIFY(!noFail || !noFail->isVisible());
        QCOMPARE(s_announcements.count(QStringLiteral("Your vote was recorded.")), 1);
        QCOMPARE(recorder.calls, 1);
    }

    void aQueueAdmissionIsNotASentVoteAndARejectionRetriesTheLatestIntent()
    {
        s_announcements.clear();
        const auto previous = QAccessible::installUpdateHandler(captureAnnouncement);
        const auto remove = qScopeGuard([previous] {
            QAccessible::installUpdateHandler(previous);
        });
        AppController app(AppController::MockBackend);
        ClientGuard guard{app};
        Q_UNUSED(guard);
        ResponseRecorder recorder;
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QQuickItem *root = nullptr;
        QQmlPropertyMap *model = nullptr;
        loadPollDelegate(engine, window, &root, app, recorder, &model, 2);
        if (!root)
            return;

        QQuickItem *card = findVisual(root, QStringLiteral("pollCard"));
        auto toggle = [&](const char *id) {
            return QMetaObject::invokeMethod(
                card, "toggleAnswer",
                Q_ARG(QVariant, QString::fromLatin1(id)));
        };
        QVERIFY(toggle("a1"));
        const quint64 first = recorder.lastOp;
        QCOMPARE(recorder.lastAnswers, QStringList{QStringLiteral("a1")});

        // The SDK takes the vote into its queue before the tally changes.
        recorder.admit(first);
        settle();
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Recording your vote…"));
        QVERIFY2(!s_announcements.contains(QStringLiteral("Your vote was recorded.")),
                 "queue admission was announced as a sent vote");
        QCOMPARE(card->property("pendingSelection").toStringList(),
                 QStringList{QStringLiteral("a1")});
        QCOMPARE(recorder.calls, 1);

        // A second toggle builds on the intended selection, not the echo.
        QVERIFY(toggle("a2"));
        QCOMPARE(recorder.calls, 2);
        QCOMPARE(recorder.lastAnswers,
                 (QStringList{QStringLiteral("a1"), QStringLiteral("a2")}));
        QCOMPARE(card->property("pendingSelection").toStringList(),
                 (QStringList{QStringLiteral("a1"), QStringLiteral("a2")}));
        QVERIFY2(!s_announcements.contains(QStringLiteral("Your vote was recorded.")),
                 "the second intent was announced as recorded before its send");

        // Both intended answers read as checked; the counts stay model-derived.
        QList<QQuickItem *> answerRows;
        findAllVisual(root, QStringLiteral("pollAnswer"), answerRows);
        QCOMPARE(answerRows.size(), 2);
        for (QQuickItem *row : std::as_const(answerRows)) {
            QQmlExpression checked(qmlContext(row), row,
                                   QStringLiteral("Accessible.checked"));
            QVERIFY2(!checked.hasError(), qPrintable(checked.error().toString()));
            QVERIFY2(checked.evaluate().toBool(),
                     "an intended answer does not read as checked");
            const QVariantMap md = row->property("modelData").toMap();
            QCOMPARE(md.value(QStringLiteral("byMe")).toBool(), false);
            QCOMPARE(md.value(QStringLiteral("count")).toInt(),
                     md.value(QStringLiteral("id")).toString()
                             == QLatin1String("a1") ? 1 : 0);
        }

        // A definitive rejection of the latest intent exposes one retry.
        recorder.finish(recorder.lastOp, false, QStringLiteral("rejected"));
        settle();
        QCOMPARE(s_announcements.count(
                     QStringLiteral("Your vote may not have been sent.")),
                 1);
        QQuickItem *failed = findVisual(root, QStringLiteral("pollVoteFailed"));
        QVERIFY2(failed && failed->isVisible(),
                 "a rejected vote offered no failure state");
        QQuickItem *retry = findVisual(root, QStringLiteral("pollVoteRetry"));
        QVERIFY2(retry && retry->isVisible(), "a rejected vote offered no retry");
        QCOMPARE(card->property("pendingSelection").toStringList(),
                 (QStringList{QStringLiteral("a1"), QStringLiteral("a2")}));

        // Retry is a new attempt for the same latest intent.
        const quint64 rejected = recorder.lastOp;
        QVERIFY(QMetaObject::invokeMethod(card, "retryVote"));
        QCOMPARE(recorder.calls, 3);
        QCOMPARE(recorder.lastAnswers,
                 (QStringList{QStringLiteral("a1"), QStringLiteral("a2")}));
        QVERIFY(recorder.lastOp != rejected);
        QQuickItem *noFail = findVisual(root, QStringLiteral("pollVoteFailed"));
        QVERIFY(!noFail || !noFail->isVisible());
    }

    void anEmptySelectionIsRetriedAndAnnounced()
    {
        s_announcements.clear();
        const auto previous = QAccessible::installUpdateHandler(captureAnnouncement);
        const auto remove = qScopeGuard([previous] {
            QAccessible::installUpdateHandler(previous);
        });
        AppController app(AppController::MockBackend);
        ClientGuard guard{app};
        Q_UNUSED(guard);
        ResponseRecorder recorder;
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QQuickItem *root = nullptr;
        loadPollDelegate(engine, window, &root, app, recorder);
        if (!root)
            return;

        QQuickItem *card = findVisual(root, QStringLiteral("pollCard"));
        QVERIFY(QMetaObject::invokeMethod(
            card, "toggleAnswer", Q_ARG(QVariant, QStringLiteral("a1"))));
        // The same answer again clears a single-choice vote: an empty
        // selection is a real request, not "nothing to do".
        QVERIFY(QMetaObject::invokeMethod(
            card, "toggleAnswer", Q_ARG(QVariant, QStringLiteral("a1"))));
        QCOMPARE(recorder.calls, 2);
        QCOMPARE(recorder.lastAnswers, QStringList{});

        // A delayed request stays non-retryable; a genuine refusal is retryable.
        auto *timer = card->findChild<QObject *>(
            QStringLiteral("pollPendingExpiryTimer"));
        QVERIFY2(timer, "no pollPendingExpiryTimer");
        timer->setProperty("interval", 0);
        QVERIFY(QMetaObject::invokeMethod(timer, "restart"));
        settle();
        QQuickItem *noRetry = findVisual(root, QStringLiteral("pollVoteRetry"));
        QVERIFY(!noRetry || !noRetry->isVisible());
        recorder.finish(recorder.lastOp, false, QStringLiteral("rejected"));
        settle();
        QQuickItem *noPending = findVisual(root, QStringLiteral("pollVotePending"));
        QVERIFY(!noPending || !noPending->isVisible());
        QQuickItem *failedNow = findVisual(root, QStringLiteral("pollVoteFailed"));
        QVERIFY(failedNow && failedNow->isVisible());
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Your vote may not have been sent."));

        timer->setProperty("interval", 8000);
        QVERIFY(QMetaObject::invokeMethod(card, "retryVote"));
        QCOMPARE(recorder.calls, 3);
        QCOMPARE(recorder.lastAnswers, QStringList{});
        QVERIFY2(s_announcements.contains(QStringLiteral("Recording your vote…")),
                 "the retried request was not announced");
        QQuickItem *noFail = findVisual(root, QStringLiteral("pollVoteFailed"));
        QVERIFY(!noFail || !noFail->isVisible());
        QQuickItem *pending = findVisual(root, QStringLiteral("pollVotePending"));
        QVERIFY2(pending && pending->isVisible(),
                 "the retried empty request shows no submitting state");
    }

    void delayedEchoesDoNotConfirmTheLatestRequest()
    {
        AppController app(AppController::MockBackend);
        ClientGuard guard{app};
        Q_UNUSED(guard);
        ResponseRecorder recorder;
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QQuickItem *root = nullptr;
        QQmlPropertyMap *model = nullptr;
        loadPollDelegate(engine, window, &root, app, recorder, &model);
        if (!root)
            return;

        QQuickItem *card = findVisual(root, QStringLiteral("pollCard"));
        auto toggle = [&](const char *id) {
            return QMetaObject::invokeMethod(
                card, "toggleAnswer",
                Q_ARG(QVariant, QString::fromLatin1(id)));
        };
        auto own = [&]() {
            QVariant out;
            QMetaObject::invokeMethod(card, "ownSelection",
                                      Q_RETURN_ARG(QVariant, out));
            return out.toStringList();
        };
        // A, then B, then A again: three requests, the last one for A.
        QVERIFY(toggle("a1"));
        QVERIFY(toggle("a2"));
        QVERIFY(toggle("a1"));
        QCOMPARE(recorder.calls, 3);
        QCOMPARE(recorder.lastAnswers, QStringList{QStringLiteral("a1")});
        QVERIFY(recorder.lastThreadRoot.isEmpty());

        // The coalesced tally shows only the final choice; the middle B never
        // appears. An aggregate set matching the latest choice is not proof
        // that the latest request landed.
        model->insert(QStringLiteral("pollAnswers"),
                      answersWith(model->value(QStringLiteral("pollAnswers")).toList(),
                                  QStringLiteral("a1"), true, 1));
        settle();
        QCOMPARE(own(), QStringList{QStringLiteral("a1")});
        QCOMPARE(card->property("pendingSelection").toList().size(), 1);
        QQuickItem *pending = findVisual(root, QStringLiteral("pollVotePending"));
        QVERIFY2(pending && pending->isVisible(),
                 "the coalesced tally confirmed the latest request");
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Recording your vote…"));

        // Only the send's own answer for the latest attempt clears it.
        recorder.finish(recorder.lastOp);
        settle();
        QCOMPARE(own(), QStringList{QStringLiteral("a1")});
        QQuickItem *settled = findVisual(root, QStringLiteral("pollVotePending"));
        QVERIFY2(!settled || !settled->isVisible(),
                 "the correlated success for the latest request did not clear pending");
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Your vote was recorded."));
    }

    void aStaleEarlierResultDoesNotConfirmTheLatestIntent()
    {
        AppController app(AppController::MockBackend);
        ClientGuard guard{app};
        Q_UNUSED(guard);
        ResponseRecorder recorder;
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QQuickItem *root = nullptr;
        QQmlPropertyMap *model = nullptr;
        loadPollDelegate(engine, window, &root, app, recorder, &model);
        if (!root)
            return;

        QQuickItem *card = findVisual(root, QStringLiteral("pollCard"));
        auto toggle = [&](const char *id) {
            return QMetaObject::invokeMethod(
                card, "toggleAnswer",
                Q_ARG(QVariant, QString::fromLatin1(id)));
        };
        // A first intent, then a newer one while the first is still in flight.
        QVERIFY(toggle("a1"));
        const quint64 first = recorder.lastOp;
        QVERIFY(toggle("a2"));
        const quint64 second = recorder.lastOp;
        QVERIFY(second != first);
        QCOMPARE(recorder.lastAnswers, QStringList{QStringLiteral("a2")});
        QVERIFY(recorder.lastThreadRoot.isEmpty());
        QCOMPARE(card->property("pendingSelection").toStringList(),
                 QStringList{QStringLiteral("a2")});

        // The older result answers the first attempt only.
        recorder.finish(first);
        settle();
        QCOMPARE(card->property("pendingSelection").toStringList(),
                 QStringList{QStringLiteral("a2")});
        QQuickItem *pending = findVisual(root, QStringLiteral("pollVotePending"));
        QVERIFY2(pending && pending->isVisible(),
                 "the stale result confirmed the newer intent");
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Recording your vote…"));
        QQuickItem *noRetry = findVisual(root, QStringLiteral("pollVoteRetry"));
        QVERIFY(!noRetry || !noRetry->isVisible());

        // The newer result confirms it; the intended selection stays until the
        // served tally catches up.
        recorder.finish(second);
        settle();
        QCOMPARE(card->property("lastVoteAnnouncement").toString(),
                 QStringLiteral("Your vote was recorded."));
        QCOMPARE(card->property("pendingSelection").toStringList(),
                 QStringList{QStringLiteral("a2")});
        model->insert(QStringLiteral("pollAnswers"),
                      answersWith(model->value(QStringLiteral("pollAnswers")).toList(),
                                  QStringLiteral("a2"), true, 1));
        settle();
        QQuickItem *settled = findVisual(root, QStringLiteral("pollVotePending"));
        QVERIFY2(!settled || !settled->isVisible(),
                 "the caught-up tally did not clear the intended selection");
    }

    void anEndedPollRetiresThePendingPresentationAndShowsConfirmedChoices()
    {
        AppController app(AppController::MockBackend);
        ClientGuard guard{app};
        Q_UNUSED(guard);
        ResponseRecorder recorder;
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QQuickItem *root = nullptr;
        QQmlPropertyMap *model = nullptr;
        loadPollDelegate(engine, window, &root, app, recorder, &model);
        if (!root)
            return;

        QQuickItem *card = findVisual(root, QStringLiteral("pollCard"));
        QVERIFY(QMetaObject::invokeMethod(
            card, "toggleAnswer", Q_ARG(QVariant, QStringLiteral("a1"))));
        QQuickItem *pendingNow = findVisual(root, QStringLiteral("pollVotePending"));
        QVERIFY(pendingNow && pendingNow->isVisible());

        // The poll ends first, with the echo still showing no vote of mine:
        // the pending presentation must retire to the model's confirmed state
        // (nothing chosen yet), not keep presenting the request.
        model->insert(QStringLiteral("pollEnded"), true);
        settle();
        QQuickItem *endedPending = findVisual(root, QStringLiteral("pollVotePending"));
        QVERIFY2(!endedPending || !endedPending->isVisible(),
                 "a vote still showed as sending after the poll ended");
        QQuickItem *noFail = findVisual(root, QStringLiteral("pollVoteFailed"));
        QVERIFY(!noFail || !noFail->isVisible());
        QQuickItem *noRetry = findVisual(root, QStringLiteral("pollVoteRetry"));
        QVERIFY(!noRetry || !noRetry->isVisible());
        QVariant own;
        QMetaObject::invokeMethod(card, "ownSelection",
                                  Q_RETURN_ARG(QVariant, own));
        QVERIFY2(own.toStringList().isEmpty(),
                 "the ended poll still reports the pending request as chosen");
        QList<QQuickItem *> answerRows;
        findAllVisual(root, QStringLiteral("pollAnswer"), answerRows);
        QVERIFY(!answerRows.isEmpty());
        for (QQuickItem *row : std::as_const(answerRows)) {
            QQmlExpression checked(qmlContext(row), row,
                                   QStringLiteral("Accessible.checked"));
            QCOMPARE(checked.evaluate().toBool(), false);
        }

        // The confirmed tally then arrives; the Repeater rebuilds its rows, so
        // the delegates are looked up again.
        model->insert(QStringLiteral("pollAnswers"),
                      answersWith(model->value(QStringLiteral("pollAnswers")).toList(),
                                  QStringLiteral("a1"), true, 3));
        model->insert(QStringLiteral("pollTotalVoters"), 3);
        settle();
        QList<QQuickItem *> confirmedRows;
        findAllVisual(root, QStringLiteral("pollAnswer"), confirmedRows);
        QCOMPARE(confirmedRows.size(), answerRows.size());
        for (QQuickItem *row : std::as_const(confirmedRows)) {
            QQmlExpression checked(qmlContext(row), row,
                                   QStringLiteral("Accessible.checked"));
            QCOMPARE(checked.evaluate().toBool(),
                     row->property("modelData").toMap()
                             .value(QStringLiteral("id")).toString()
                         == QLatin1String("a1"));
        }
        QQuickItem *footer = findVisual(root, QStringLiteral("pollFooter"));
        QVERIFY(footer);
        QVERIFY2(footer->property("text").toString().contains(
                     QStringLiteral("Final result")),
                 qPrintable(footer->property("text").toString()));
    }

    void aPollRowNeverRaisesALinkPreview()
    {
        struct PreviewClient : MockMatrixClient {
            bool supportsUrlPreview() const override { return true; }
        };
        AppController app(AppController::MockBackend);
        PreviewClient client;
        app.linkPreviews()->setClient(&client);
        struct Guard {
            AppController &a;
            ~Guard() { a.linkPreviews()->setClient(nullptr); }
        } guard{app};
        QVERIFY(app.linkPreviews()->supported());
        app.setCurrentRoomId(QStringLiteral("!preview:mock.local"));

        auto previewState = [&](bool poll) {
            QQmlApplicationEngine engine;
            QVariantMap fixture = pollFixture();
            fixture.insert(QStringLiteral("body"),
                           QStringLiteral("see https://example.org/page"));
            fixture.insert(QStringLiteral("isPoll"), poll);
            engine.rootContext()->setContextProperty("app", &app);
            engine.rootContext()->setContextProperty("model", fixture);
            QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
            engine.loadFromModule(QStringLiteral("MatrixClient"),
                                  QStringLiteral("MessageDelegate"));
            if (created.isEmpty())
                created.wait(kSignalTimeoutMs);
            auto *root = created.isEmpty() ? nullptr
                : qobject_cast<QQuickItem *>(created.at(0).at(0).value<QObject *>());
            if (!root)
                return QString(QStringLiteral("<not loaded>"));
            QQuickWindow window;
            window.resize(720, 600);
            root->setParentItem(window.contentItem());
            root->setWidth(640);
            window.show();
            settle();
            QMetaObject::invokeMethod(root, "refreshPreview");
            return root->property("preview").toMap()
                .value(QStringLiteral("state")).toString();
        };
        const QString control = previewState(false);
        QVERIFY2(control != QLatin1String("none")
                     && control != QLatin1String("<not loaded>"),
                 qPrintable("control row got preview state " + control));
        QCOMPARE(previewState(true), QStringLiteral("none"));
    }

    static QQuickItem *loadDelegate(QQmlApplicationEngine &engine,
                                    QQuickWindow &window)
    {
        QSignalSpy created(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("MessageDelegate"));
        if (created.isEmpty() && !created.wait(kSignalTimeoutMs))
            return nullptr;
        auto *root = qobject_cast<QQuickItem *>(
            created.at(0).at(0).value<QObject *>());
        if (!root)
            return nullptr;
        window.resize(720, 600);
        root->setParentItem(window.contentItem());
        root->setWidth(640);
        window.show();
        settle();
        return root;
    }

    static void collectLabelTexts(QQuickItem *parent, QStringList &out)
    {
        for (QQuickItem *child : parent->childItems()) {
            const QVariant t = child->property("text");
            if (t.isValid() && t.typeId() == QMetaType::QString)
                out.append(t.toString());
            collectLabelTexts(child, out);
        }
    }

    void aHugeLocationUncertaintyIsPrintedAsADigitString()
    {
        AppController app(AppController::MockBackend);
        QQmlApplicationEngine engine;
        QVariantMap f = pollFixture();
        f.insert(QStringLiteral("isPoll"), false);
        f.insert(QStringLiteral("isLocation"), true);
        f.insert(QStringLiteral("locationHasPoint"), true);
        f.insert(QStringLiteral("locationLat"), 0.0);
        f.insert(QStringLiteral("locationLon"), 0.0);
        f.insert(QStringLiteral("locationUncertaintyM"), 99999999.0);
        engine.rootContext()->setContextProperty("app", &app);
        engine.rootContext()->setContextProperty("model", f);
        QQuickWindow window;
        QQuickItem *root = loadDelegate(engine, window);
        QVERIFY2(root, "MessageDelegate did not load");
        QVERIFY2(findVisual(root, QStringLiteral("locationCard")),
                 "no locationCard");
        QStringList texts;
        collectLabelTexts(root, texts);
        bool found = false;
        for (const QString &t : std::as_const(texts)) {
            if (!t.contains(QStringLiteral("within")))
                continue;
            found = true;
            QVERIFY2(!t.contains(QStringLiteral("e+")),
                     qPrintable(QStringLiteral("exponent form: ") + t));
            QVERIFY2(t.contains(QStringLiteral("99")),
                     qPrintable(QStringLiteral("no digits: ") + t));
        }
        QVERIFY2(found, "no accuracy label was drawn");
    }

    static QVariantMap liveLocationFixture(qint64 fixAgeMs, qint64 untilFromNowMs,
                                           bool withPoint = true)
    {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        QVariantMap f = pollFixture();
        f.insert(QStringLiteral("isPoll"), false);
        f.insert(QStringLiteral("isLocation"), true);
        f.insert(QStringLiteral("body"), QStringLiteral("Live location"));
        f.insert(QStringLiteral("locationDescription"),
                 QStringLiteral("<img src=\"http://loc-desc.invalid/x.png\">"));
        f.insert(QStringLiteral("locationHasPoint"), withPoint);
        f.insert(QStringLiteral("locationLat"), 51.5008);
        f.insert(QStringLiteral("locationLon"), -0.1247);
        f.insert(QStringLiteral("locationUncertaintyM"), 0.0);
        f.insert(QStringLiteral("locationLive"), true);
        f.insert(QStringLiteral("locationLiveActive"), true);
        f.insert(QStringLiteral("locationTs"), withPoint ? now - fixAgeMs : 0);
        f.insert(QStringLiteral("locationLiveUntil"), now + untilFromNowMs);
        return f;
    }

    static QString textOf(QQuickItem *root, const char *name)
    {
        QQuickItem *item = findVisual(root, QString::fromLatin1(name));
        if (!item)
            return QStringLiteral("<no %1>").arg(QString::fromLatin1(name));
        return item->isVisible() ? item->property("text").toString()
                                 : QStringLiteral("<hidden>");
    }

    void aLiveLocationSaysHowOldItsPointIs_data()
    {
        QTest::addColumn<qint64>("fixAgeMs");
        QTest::addColumn<qint64>("untilFromNowMs");
        QTest::addColumn<QString>("state");
        QTest::addColumn<QString>("age");
        const qint64 hour = 3600 * 1000;
        QTest::newRow("recent") << qint64(2 * 60 * 1000) << hour
                                << QStringLiteral("Sharing live location") << QStringLiteral("Updated 2 min ago");
        QTest::newRow("clock skew") << qint64(-90 * 1000) << hour
                                    << QStringLiteral("Sharing live location") << QStringLiteral("Updated just now");
        QTest::newRow("old fix") << qint64(20 * 60 * 1000) << hour
                                 << QStringLiteral("Live location, not updating")
                                 << QStringLiteral("Last known position, updated 20 min ago");
        QTest::newRow("expired since the row was built")
            << qint64(30 * 1000) << qint64(-1000) << QStringLiteral("Live location (ended)")
            << QStringLiteral("Last known position, updated just now");
    }

    void aLiveLocationSaysHowOldItsPointIs()
    {
        QFETCH(qint64, fixAgeMs);
        QFETCH(qint64, untilFromNowMs);
        QFETCH(QString, state);
        QFETCH(QString, age);
        AppController app(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        engine.rootContext()->setContextProperty(
            "model", liveLocationFixture(fixAgeMs, untilFromNowMs));
        QQuickWindow window;
        QQuickItem *root = loadDelegate(engine, window);
        QVERIFY2(root, "MessageDelegate did not load");
        QCOMPARE(textOf(root, "locationStateLabel"), state);
        QCOMPARE(textOf(root, "locationAgeLabel"), age);
    }

    void aLiveShareWithNoPointYetSaysSo()
    {
        AppController app(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        engine.rootContext()->setContextProperty(
            "model", liveLocationFixture(0, 3600 * 1000, false));
        QQuickWindow window;
        QQuickItem *root = loadDelegate(engine, window);
        QVERIFY2(root, "MessageDelegate did not load");
        QStringList texts;
        collectLabelTexts(root, texts);
        QVERIFY2(texts.contains(QStringLiteral("No position received yet.")),
                 qPrintable(texts.join(QLatin1Char('|'))));
        QQuickItem *open = findVisual(root, QStringLiteral("locationOpenMapButton"));
        QVERIFY(open && !open->isVisible());
    }

    // Guard: the card has never fetched anything; it must stay that way.
    void showingALocationAsksNoMapProvider()
    {
        AppController app(AppController::MockBackend);
        RequestLog log;
        RecordingNamFactory factory(&log);
        QQmlApplicationEngine engine;
        engine.setNetworkAccessManagerFactory(&factory);
        engine.rootContext()->setContextProperty("app", &app);
        engine.rootContext()->setContextProperty(
            "model", liveLocationFixture(60 * 1000, 3600 * 1000));
        QQuickWindow window;
        QQuickItem *root = loadDelegate(engine, window);
        QVERIFY2(root, "MessageDelegate did not load");
        QVERIFY(findVisual(root, QStringLiteral("locationCard")));
        settle(500);
        QMutexLocker lock(&log.mutex);
        QVERIFY2(log.urls.isEmpty(), qPrintable(log.urls.join(QLatin1Char(' '))));
    }

    void theMapHandoffOffersAChoiceAndCopy()
    {
        AppController app(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        engine.rootContext()->setContextProperty(
            "model", liveLocationFixture(60 * 1000, 3600 * 1000));
        QQuickWindow window;
        QQuickItem *root = loadDelegate(engine, window);
        QVERIFY2(root, "MessageDelegate did not load");
        QObject *menu = root->findChild<QObject *>(QStringLiteral("locationOpenMenu"));
        QVERIFY2(menu, "no Open in… menu");
        QCOMPARE(menu->property("count").toInt(), 3);
        for (const char *name : { "locationOpenMapApp", "locationOpenOsm",
                                  "locationCopyCoordinates" })
            QVERIFY2(root->findChild<QObject *>(QString::fromLatin1(name)), name);
    }

    void returnConfirmsTheFocusedDestructiveButton()
    {
        AppController app(AppController::MockBackend);
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("app", &app);
        engine.rootContext()->setContextProperty("model", pollFixture());
        QQuickWindow window;
        QQuickItem *root = loadDelegate(engine, window);
        QVERIFY2(root, "MessageDelegate did not load");
        engine.globalObject().setProperty(QStringLiteral("hits"), 0);
        const QJSValue fn = engine.evaluate(
            QStringLiteral("(function(){ hits = hits + 1 })"));
        QVERIFY(QMetaObject::invokeMethod(
            root, "confirmDestructive", Q_ARG(QVariant, QStringLiteral("t")),
            Q_ARG(QVariant, QStringLiteral("b")),
            Q_ARG(QVariant, QStringLiteral("Go")),
            Q_ARG(QVariant, QVariant::fromValue(fn)),
            Q_ARG(QVariant, QVariant::fromValue(false))));
        settle();
        QQuickItem *accept = findVisual(window.contentItem(),
                                        QStringLiteral("messageDestructiveConfirmAccept"));
        QVERIFY2(accept, "the confirm dialog did not open");
        accept->forceActiveFocus();
        QTest::keyClick(&window, Qt::Key_Return);
        settle();
        QCOMPARE(engine.globalObject().property(QStringLiteral("hits")).toInt(), 1);
    }

private:
    QTemporaryDir m_configHome;
};

QTEST_MAIN(PollTextQmlTest)
#include "PollTextQmlTest.moc"
