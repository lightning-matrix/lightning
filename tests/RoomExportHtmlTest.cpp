
#include "matrix/MatrixClient.h"
#include "models/RoomExport.h"
#include "models/RoomExportController.h"
#include "models/RoomExportHtml.h"

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimeZone>
#include <QtTest/QtTest>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif

namespace {

TimelineEvent message(const QString &id, const QString &body, qint64 tsMs,
                      const QString &sender = QStringLiteral("@a:example.org"),
                      const QString &display = QStringLiteral("Ann"))
{
    TimelineEvent e;
    e.eventId = id;
    e.roomId = QStringLiteral("!r:example.org");
    e.sender = sender;
    e.senderDisplayName = display;
    e.body = body;
    e.type = TimelineEvent::TextMessage;
    e.timestamp = QDateTime::fromMSecsSinceEpoch(tsMs, QTimeZone::UTC);
    return e;
}

TimelineEvent image(const QString &id, const QString &name,
                    const QString &mime, qint64 tsMs)
{
    TimelineEvent e = message(id, name, tsMs);
    e.type = TimelineEvent::Image;
    e.mediaFilename = name;
    e.mediaMimetype = mime;
    e.mediaKey = QStringLiteral("export:1:") + id;
    return e;
}

roomexport::Options plainRoom()
{
    roomexport::Options o;
    o.roomId = QStringLiteral("!r:example.org");
    o.roomName = QStringLiteral("The Lounge");
    o.exportedBy = QStringLiteral("@me:example.org");
    o.use24HourClock = true;
    o.includeAttachments = true;
    o.attachmentBudgetBytes = 10 * 1024 * 1024;
    return o;
}

QByteArray pngBytes()
{
    QByteArray b("\x89PNG\r\n\x1a\n", 8);
    b.append(QByteArray("\x00\x00\x00\x0dIHDR-pixel-data-0123456789", 30));
    return b;
}

QByteArray svgBytes()
{
    return QByteArrayLiteral("<?xml version=\"1.0\"?><svg xmlns=\"http://www.w3"
                             ".org/2000/svg\" onload=\"alert(1)\"></svg>");
}

QString html(const QList<TimelineEvent> &events, const roomexport::Options &o,
             const QHash<QString, roomexport::Attachment> &a = {})
{
    return QString::fromUtf8(roomexport::renderHtml(events, o, a));
}

roomexport::Attachment embedded(const QByteArray &bytes)
{
    roomexport::Attachment a;
    a.state = roomexport::AttachmentState::Embedded;
    a.bytes = bytes;
    return a;
}

class FakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;

    bool walkSupported = true;
    quint64 nextOp = 500;
    quint64 walkOp = 0;
    int walkMode = -99;
    qint64 walkLimit = 0;
    QList<quint64> cancelledExports;
    QStringList fetchedKeys;
    QList<quint64> fetchOps;
    QList<quint64> cancelledFetches;
    bool acknowledgeCancels = true;

    bool supportsRoomExportWalk() const override { return walkSupported; }
    quint64 startRoomExport(const QString &, int mode, qint64 limit, qint64,
                            qint64) override
    {
        walkMode = mode;
        walkLimit = limit;
        walkOp = nextOp++;
        return walkOp;
    }
    void cancelRoomExport(quint64 opId) override
    {
        cancelledExports.append(opId);
        if (acknowledgeCancels)
            Q_EMIT operationCancelled(opId);
    }
    void finishCancel(quint64 opId) { Q_EMIT operationCancelled(opId); }
    quint64 fetchMedia(const QString &mediaKey, int, int) override
    {
        fetchedKeys.append(mediaKey);
        const quint64 op = nextOp++;
        fetchOps.append(op);
        return op;
    }
    void cancelMediaFetch(quint64 opId) override
    {
        cancelledFetches.append(opId);
        if (acknowledgeCancels)
            Q_EMIT operationCancelled(opId);
    }

    void page(quint64 op, const QVariantList &rows, bool done,
              const QString &stop = QStringLiteral("start"))
    {
        Q_EMIT roomExportPage(op, QStringLiteral("!r:example.org"), rows,
                              rows.size(), rows.size(), 0, done,
                              done ? stop : QString(), false, 0);
    }
    void pageWithUnresolvedEdits(quint64 op, const QVariantList &rows,
                                 qint64 unresolved)
    {
        Q_EMIT roomExportPage(op, QStringLiteral("!r:example.org"), rows,
                              rows.size(), rows.size(), 0, true,
                              QStringLiteral("start"), false, unresolved);
    }
    void ready(quint64 op, const QByteArray &bytes)
    {
        Q_EMIT mediaReady(op, QString(), 0, bytes, QString(), QString());
    }

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override { return QStringLiteral("@me:example.org"); }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &id) const override { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override { return {}; }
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

QStringList leftovers(const QTemporaryDir &dir)
{
    return QDir(dir.path()).entryList(QDir::AllEntries | QDir::Hidden
                                      | QDir::System | QDir::NoDotAndDotDot);
}

QVariantMap walkRow(const QString &id, const QString &kind, qint64 ts,
                    const QString &body = QString())
{
    return QVariantMap{
        { QStringLiteral("eventId"), id },
        { QStringLiteral("sender"), QStringLiteral("@a:example.org") },
        { QStringLiteral("senderName"), QStringLiteral("Ann") },
        { QStringLiteral("timestampMs"), ts },
        { QStringLiteral("kind"), kind },
        { QStringLiteral("body"), body },
    };
}

QVariantMap walkImageRow(const QString &id, qint64 ts, qint64 size)
{
    QVariantMap row = walkRow(id, QStringLiteral("image"), ts,
                              QStringLiteral("photo.png"));
    row.insert(QStringLiteral("filename"), QStringLiteral("photo.png"));
    row.insert(QStringLiteral("mimetype"), QStringLiteral("image/png"));
    row.insert(QStringLiteral("size"), size);
    row.insert(QStringLiteral("mediaKey"),
               QStringLiteral("export:500:") + id);
    return row;
}

RoomExportController::Job htmlJob(const QString &path)
{
    RoomExportController::Job job;
    job.roomId = QStringLiteral("!r:example.org");
    job.filePath = path;
    job.format = roomexport::Format::Html;
    job.options = plainRoom();
    job.range = RoomExportController::Range::Latest;
    job.limit = 10;
    return job;
}

#ifdef Q_OS_UNIX
// The runner's umask must not be what makes the export file private.
class UmaskZero
{
public:
    UmaskZero() : m_previous(::umask(0)) {}
    ~UmaskZero() { ::umask(m_previous); }
    UmaskZero(const UmaskZero &) = delete;
    UmaskZero &operator=(const UmaskZero &) = delete;

private:
    mode_t m_previous;
};
#endif

RoomExportController::Job loadedJob(const QString &path)
{
    RoomExportController::Job job;
    job.roomId = QStringLiteral("!r:example.org");
    job.filePath = path;
    job.options = plainRoom();
    job.range = RoomExportController::Range::Loaded;
    job.loadedEvents = { message(QStringLiteral("$1"), QStringLiteral("hello"),
                                  1000) };
    return job;
}

}

class RoomExportHtmlTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void thePageCarriesTheStrictPolicyFirstAndNoScript()
    {
        const QString page = html(
            { message(QStringLiteral("$1"), QStringLiteral("hi"), 1000) },
            plainRoom());
        const qsizetype head = page.indexOf(QStringLiteral("<head>"));
        QVERIFY(head >= 0);
        const QString afterHead =
            page.mid(head + 6).trimmed().left(80);
        QVERIFY2(afterHead.startsWith(QStringLiteral(
                     "<meta http-equiv=\"Content-Security-Policy\"")),
                 qPrintable(afterHead));
        QVERIFY(page.contains(QStringLiteral(
            "default-src 'none'; img-src data:; media-src data:; "
            "style-src 'unsafe-inline'")));
        QVERIFY(roomexport::contentSecurityPolicy().startsWith(
            QStringLiteral("default-src 'none'")));
        QVERIFY2(!page.contains(QStringLiteral("<script"), Qt::CaseInsensitive),
                 "the export page contains a script element");
        QVERIFY(page.contains(QStringLiteral("Exported from Lightning")));
        QVERIFY(page.contains(QStringLiteral("Events in this file: 1")));
    }

    void aPlainBodyIsEscaped()
    {
        const QString page = html(
            { message(QStringLiteral("$1"),
                      QStringLiteral("<script>alert(1)</script> & <b>x</b>"),
                      1000) },
            plainRoom());
        QVERIFY(!page.contains(QStringLiteral("<script"), Qt::CaseInsensitive));
        QVERIFY(page.contains(
            QStringLiteral("&lt;script&gt;alert(1)&lt;/script&gt;")));
        QVERIFY(page.contains(QStringLiteral("&lt;b&gt;x&lt;/b&gt;")));
        QVERIFY(page.contains(QStringLiteral("&amp;")));
    }

    void aPlainBodysHttpUrlBecomesALinkAndNothingElseDoes()
    {
        const QString page = html(
            { message(QStringLiteral("$1"),
                      QStringLiteral("see https://example.org/a?b=1&c=2. "
                                     "and javascript:alert(1)"),
                      1000) },
            plainRoom());
        QVERIFY(page.contains(QStringLiteral(
            "<a href=\"https://example.org/a?b=1&amp;c=2\"")));
        QVERIFY(!page.contains(QStringLiteral("href=\"javascript:")));
    }

    void aFormattedBodyIsSanitizedAndLosesRemoteImagesAndHandlers()
    {
        TimelineEvent e = message(QStringLiteral("$1"), QStringLiteral("x"),
                                  1000);
        e.formattedBody = QStringLiteral(
            "<img src=\"https://evil.example/beacon.png\" "
            "onerror=\"alert(1)\"><b>bold</b> "
            "<a href=\"javascript:alert(2)\">click</a> "
            "<a href=\"https://example.org/\">ok</a>"
            "<script>alert(3)</script>"
            "<a href=\"https://matrix.to/#/@bob:example.org\">Bob</a>");
        const QString page = html({ e }, plainRoom());
        QVERIFY2(!page.contains(QStringLiteral("evil.example")),
                 "a remote image source survived");
        QVERIFY(!page.contains(QStringLiteral("onerror"), Qt::CaseInsensitive));
        QVERIFY(!page.contains(QStringLiteral("javascript:"),
                               Qt::CaseInsensitive));
        QVERIFY(!page.contains(QStringLiteral("<script"), Qt::CaseInsensitive));
        QVERIFY(!page.contains(QStringLiteral("alert(3)")));
        QVERIFY(page.contains(QStringLiteral("<b>bold</b>")));
        QVERIFY(page.contains(QStringLiteral("<a href=\"https://example.org/\"")));
        QVERIFY(!page.contains(QStringLiteral("mention:")));
        QVERIFY(!page.contains(QStringLiteral("<img")));
    }

    void anImageIsEmbeddedAsADataUriFromItsBytes()
    {
        const TimelineEvent img = image(QStringLiteral("$img"),
                                        QStringLiteral("photo.png"),
                                        QStringLiteral("application/x-evil"),
                                        1000);
        const QByteArray bytes = pngBytes();
        const QString page = html({ img }, plainRoom(),
                                  { { img.eventId, embedded(bytes) } });
        const QString expected = QStringLiteral("src=\"data:image/png;base64,")
            + QString::fromLatin1(bytes.toBase64()) + QStringLiteral("\"");
        QVERIFY2(page.contains(expected), qPrintable(page.right(600)));
        QVERIFY(!page.contains(QStringLiteral("export:1:")));
        QVERIFY(!page.contains(QStringLiteral("mxc://")));
    }

    void svgIsNeverEmbeddedByTypeNameOrContent()
    {
        const TimelineEvent declared = image(QStringLiteral("$s1"),
                                             QStringLiteral("logo.svg"),
                                             QStringLiteral("image/svg+xml"),
                                             1000);
        const TimelineEvent disguised = image(QStringLiteral("$s2"),
                                              QStringLiteral("cat.png"),
                                              QStringLiteral("image/png"),
                                              2000);
        const QByteArray svg = svgBytes();
        const QString page = html(
            { declared, disguised }, plainRoom(),
            { { declared.eventId, embedded(svg) },
              { disguised.eventId, embedded(svg) } });
        QVERIFY(!page.contains(QStringLiteral("image/svg"), Qt::CaseInsensitive));
        QVERIFY(!page.contains(QString::fromLatin1(svg.toBase64())));
        QVERIFY(!page.contains(QStringLiteral("onload")));
        QCOMPARE(page.count(QStringLiteral("SVG images are never embedded")), 2);
        QVERIFY(roomexport::declaredSvg(declared));
        QVERIFY(!roomexport::declaredSvg(disguised));
        QVERIFY(roomexport::looksLikeMarkupOrCompressed(svg));
    }

    void anUnrecognisedImageIsAnInertDownloadNotAnImage()
    {
        const TimelineEvent img = image(QStringLiteral("$x"),
                                        QStringLiteral("weird.png"),
                                        QStringLiteral("image/png"), 1000);
        const QByteArray bytes = QByteArrayLiteral("not an image at all");
        const QString page = html({ img }, plainRoom(),
                                  { { img.eventId, embedded(bytes) } });
        QVERIFY(page.contains(QStringLiteral(
            "href=\"data:application/octet-stream;base64,")));
        QVERIFY(page.contains(QStringLiteral("download=\"weird.png\"")));
        QVERIFY(!page.contains(QStringLiteral("<img")));
    }

    void theSizeLimitAndFailurePlaceholdersSayWhatHappened()
    {
        const TimelineEvent big = image(QStringLiteral("$big"),
                                        QStringLiteral("huge.png"),
                                        QStringLiteral("image/png"), 1000);
        const TimelineEvent lost = image(QStringLiteral("$lost"),
                                         QStringLiteral("gone.png"),
                                         QStringLiteral("image/png"), 2000);
        roomexport::Attachment over;
        over.state = roomexport::AttachmentState::OverLimit;
        roomexport::Attachment failed;
        failed.state = roomexport::AttachmentState::Failed;
        const QString page = html({ big, lost }, plainRoom(),
                                  { { big.eventId, over },
                                    { lost.eventId, failed } });
        QVERIFY(page.contains(QStringLiteral(
            "huge.png — not included: over the size limit")));
        QVERIFY(page.contains(QStringLiteral(
            "gone.png — not included: it could not be downloaded")));
        QVERIFY(!page.contains(QStringLiteral("data:")
                               + QStringLiteral("image")));
    }

    void anEncryptedRoomWithoutTheOptInWithholdsBodiesAndAttachments()
    {
        TimelineEvent text = message(QStringLiteral("$1"),
                                     QStringLiteral("the secret plan"), 1000);
        text.formattedBody = QStringLiteral("<b>the secret plan</b>");
        TimelineEvent img = image(QStringLiteral("$img"),
                                  QStringLiteral("secret-photo.png"),
                                  QStringLiteral("image/png"), 2000);
        roomexport::Options o = plainRoom();
        o.encrypted = true;
        o.allowEncryptedPlaintext = false;
        const QByteArray bytes = pngBytes();
        const QString page = html({ text, img }, o,
                                  { { img.eventId, embedded(bytes) } });
        QVERIFY(!page.contains(QStringLiteral("the secret plan")));
        QVERIFY(!page.contains(QStringLiteral("secret-photo")));
        QVERIFY(!page.contains(QStringLiteral("base64,")));
        QVERIFY(!page.contains(QString::fromLatin1(bytes.toBase64())));
        QVERIFY(page.contains(QStringLiteral("Ann")));
        QCOMPARE(page.count(QStringLiteral("message withheld")), 2);
        QVERIFY(page.contains(QStringLiteral("ENCRYPTED")));

        o.allowEncryptedPlaintext = true;
        const QString allowed = html({ text, img }, o,
                                     { { img.eventId, embedded(bytes) } });
        QVERIFY(allowed.contains(QStringLiteral("the secret plan")));
        QVERIFY(allowed.contains(QString::fromLatin1(bytes.toBase64())));
    }

    void deletedUndecryptableAndThreadRowsAreMarked()
    {
        TimelineEvent deleted = message(QStringLiteral("$d"), QString(), 1000);
        deleted.redacted = true;
        TimelineEvent utd = message(QStringLiteral("$u"), QString(), 2000);
        utd.type = TimelineEvent::Unknown;
        utd.undecryptable = true;
        TimelineEvent threaded = message(QStringLiteral("$t"),
                                         QStringLiteral("in a thread"), 3000);
        threaded.threadRootId = QStringLiteral("$root");
        threaded.replyToEventId = QStringLiteral("$d");
        roomexport::Options o = plainRoom();
        o.undecryptableCount = 1;
        const QString page = html({ deleted, utd, threaded }, o);
        QVERIFY(page.contains(QStringLiteral("[message deleted]")));
        QVERIFY(page.contains(QStringLiteral("unable to decrypt")));
        QVERIFY(page.contains(QStringLiteral("in thread")));
        QVERIFY(page.contains(QStringLiteral("href=\"#e-%24d\"")));
        QVERIFY(page.contains(QStringLiteral(
            "Messages that could not be decrypted: 1")));

        const QString text = roomexport::renderPlainText(
            { deleted, utd, threaded }, o);
        QVERIFY(text.contains(QStringLiteral("[message deleted]")));
        QVERIFY(text.contains(QStringLiteral("[in thread]")));
    }

    void theChunkedWriterMatchesTheOneShotWriter()
    {
        const TimelineEvent img = image(QStringLiteral("$img"),
                                        QStringLiteral("photo.png"),
                                        QStringLiteral("image/png"), 1000);
        QByteArray bytes = pngBytes();
        bytes.append(QByteArray(10007, 'z'));
        const roomexport::Attachment a = embedded(bytes);

        QByteArray oneShot;
        {
            QBuffer buffer(&oneShot);
            buffer.open(QIODevice::WriteOnly);
            roomexport::HtmlWriter w(&buffer, plainRoom());
            QVERIFY(w.writeEvent(img, a));
        }
        QByteArray chunked;
        {
            QBuffer buffer(&chunked);
            buffer.open(QIODevice::WriteOnly);
            roomexport::HtmlWriter w(&buffer, plainRoom());
            QVERIFY(w.beginEvent(img, a) > 0);
            int turns = 0;
            while (w.writePayloadChunk(1000))
                ++turns;
            QVERIFY(turns > 5);
            QVERIFY(w.endEvent());
        }
        QCOMPARE(chunked, oneShot);
    }

    void aDownloadNameIsALeaf()
    {
        QCOMPARE(roomexport::safeDownloadName(QStringLiteral("../../x.sh")),
                 QStringLiteral("-..-x.sh"));
        QVERIFY(!roomexport::safeDownloadName(QStringLiteral("a/b\\c:d"))
                     .contains(QLatin1Char('/')));
        QCOMPARE(roomexport::safeDownloadName(QStringLiteral("...")),
                 QStringLiteral("attachment"));
    }

    void theSuggestedNameForHtmlEndsInHtml()
    {
        QVERIFY(roomexport::suggestedFileName(plainRoom(),
                                              roomexport::Format::Html)
                    .endsWith(QStringLiteral(".html")));
    }

    void aWalkRowBecomesAnEventWithItsMarkers()
    {
        QVariantMap row = walkImageRow(QStringLiteral("$i"), 5000, 42);
        row.insert(QStringLiteral("threadRoot"), QStringLiteral("$root"));
        row.insert(QStringLiteral("edited"), true);
        const TimelineEvent e = RoomExportController::eventFromWalkRow(
            row, QStringLiteral("!r:example.org"));
        QCOMPARE(e.type, TimelineEvent::Image);
        QCOMPARE(e.mediaKey, QStringLiteral("export:500:$i"));
        QCOMPARE(e.mediaFilename, QStringLiteral("photo.png"));
        QCOMPARE(e.mediaSize, qint64(42));
        QCOMPARE(e.threadRootId, QStringLiteral("$root"));
        QVERIFY(e.edited);
        QCOMPARE(e.timestamp.toMSecsSinceEpoch(), qint64(5000));
        QVERIFY(e.mediaMxcUrl.isEmpty());

        const TimelineEvent gone = RoomExportController::eventFromWalkRow(
            walkRow(QStringLiteral("$r"), QStringLiteral("redacted"), 1,
                    QStringLiteral("leftover")),
            QStringLiteral("!r:example.org"));
        QVERIFY(gone.redacted);
        QVERIFY(gone.body.isEmpty());
        const TimelineEvent utd = RoomExportController::eventFromWalkRow(
            walkRow(QStringLiteral("$u"), QStringLiteral("undecryptable"), 1),
            QStringLiteral("!r:example.org"));
        QVERIFY(utd.undecryptable);
        const TimelineEvent voice = RoomExportController::eventFromWalkRow(
            walkRow(QStringLiteral("$v"), QStringLiteral("voice"), 1),
            QStringLiteral("!r:example.org"));
        QCOMPARE(voice.type, TimelineEvent::Audio);
        QVERIFY(voice.mediaIsVoice);
    }

    void aJsonExportNamesTheReplacementItShows()
    {
        QVariantMap row = walkRow(QStringLiteral("$o"), QStringLiteral("text"), 1,
                                  QStringLiteral("now text"));
        row.insert(QStringLiteral("edited"), true);
        row.insert(QStringLiteral("replacedBy"), QStringLiteral("$e2"));
        const QList<TimelineEvent> events{
            RoomExportController::eventFromWalkRow(row, QStringLiteral("!r:example.org")),
            RoomExportController::eventFromWalkRow(
                walkRow(QStringLiteral("$p"), QStringLiteral("text"), 2, QStringLiteral("plain")),
                QStringLiteral("!r:example.org")),
        };
        roomexport::Options options = plainRoom();
        options.scope = QStringLiteral("from-beginning");
        const QJsonObject root =
            QJsonDocument::fromJson(roomexport::renderJson(events, options).toUtf8()).object();
        QCOMPARE(root.value(QStringLiteral("projection_version")).toInt(), 1);
        const QJsonArray rows = root.value(QStringLiteral("messages")).toArray();
        QCOMPARE(rows.size(), 2);
        QCOMPARE(rows[0].toObject().value(QStringLiteral("edited")).toBool(), true);
        QCOMPARE(rows[0].toObject().value(QStringLiteral("replacement_event_id")).toString(),
                 QStringLiteral("$e2"));
        QVERIFY(!rows[1].toObject().contains(QStringLiteral("edited")));
        QVERIFY(!rows[1].toObject().contains(QStringLiteral("replacement_event_id")));

        options.scope = QStringLiteral("loaded-timeline");
        const QJsonObject loaded =
            QJsonDocument::fromJson(roomexport::renderJson(events, options).toUtf8()).object();
        QVERIFY(!loaded.contains(QStringLiteral("projection_version")));
    }

    void aStalledOrBoundedWalkIsNotDescribedAsTheWholeRoom()
    {
        RoomExportController::Job job;
        job.range = RoomExportController::Range::All;
        const QString start = RoomExportController::rangeDescription(job, QStringLiteral("start"));
        const QString stalled = RoomExportController::rangeDescription(job, QStringLiteral("stalled"));
        const QString boundary = RoomExportController::rangeDescription(job, QStringLiteral("history_end"));
        const QString cap = RoomExportController::rangeDescription(job, QStringLiteral("cap"));
        QVERIFY(stalled.contains(QStringLiteral("incomplete")));
        QVERIFY(boundary.contains(QStringLiteral("as far back as this account can read")));
        QCOMPARE(QSet<QString>({ start, stalled, boundary, cap }).size(), 4);
    }

    void aFullHtmlExportFetchesByHandleWithinTheBudget()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("out.html"));
        FakeClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &RoomExportController::finished);

        RoomExportController::Job job = htmlJob(path);
        job.options.attachmentBudgetBytes = 1000;
        QCOMPARE(controller.start(job), QString());
        QVERIFY(controller.busy());
        QCOMPARE(client.walkMode, 0);
        QCOMPARE(client.walkLimit, qint64(10));

        client.page(client.walkOp + 77,
                    { walkRow(QStringLiteral("$x"), QStringLiteral("text"), 1,
                              QStringLiteral("FOREIGN")) },
                    true);
        client.page(client.walkOp,
                    { walkRow(QStringLiteral("$3"), QStringLiteral("text"),
                              3000, QStringLiteral("third")),
                      walkImageRow(QStringLiteral("$big"), 2500, 5000) },
                    false);
        client.page(client.walkOp,
                    { walkImageRow(QStringLiteral("$img"), 2000, 40),
                      walkRow(QStringLiteral("$1"), QStringLiteral("text"),
                              1000, QStringLiteral("first")) },
                    true);

        QTRY_COMPARE(client.fetchedKeys.size(), 1);
        QCOMPARE(client.fetchedKeys.first(), QStringLiteral("export:500:$img"));
        QCOMPARE(controller.phase(), QStringLiteral("attachments"));
        client.ready(client.fetchOps.first(), pngBytes());

        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(0).toBool(), true);
        QVERIFY(!controller.busy());
        QVERIFY(client.cancelledExports.contains(500));

        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString page = QString::fromUtf8(file.readAll());
        QVERIFY(!page.contains(QStringLiteral("FOREIGN")));
        const qsizetype first = page.indexOf(QStringLiteral("first"));
        const qsizetype third = page.indexOf(QStringLiteral("third"));
        QVERIFY(first > 0 && third > first);
        QVERIFY(page.contains(QString::fromLatin1(pngBytes().toBase64())));
        QVERIFY(page.contains(QStringLiteral("not included: over the size limit")));
        QVERIFY(page.contains(QStringLiteral("Events in this file: 4")));
        QVERIFY(page.contains(QStringLiteral("the latest 10 messages")));
        QVERIFY(page.contains(QStringLiteral("reaches the start")));
    }

    void aRefusedSvgIsNotChargedToTheSizeLimit()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("out.html"));
        FakeClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &RoomExportController::finished);
        RoomExportController::Job job = htmlJob(path);
        job.options.attachmentBudgetBytes =
            pngBytes().size() + svgBytes().size() - 1;
        QCOMPARE(controller.start(job), QString());
        client.page(client.walkOp,
                    { walkImageRow(QStringLiteral("$png"), 2000, 0),
                      walkImageRow(QStringLiteral("$svg"), 1000, 0) },
                    true);
        QTRY_COMPARE(client.fetchOps.size(), 1);
        QCOMPARE(client.fetchedKeys.first(), QStringLiteral("export:500:$svg"));
        client.ready(client.fetchOps.at(0), svgBytes());
        QTRY_COMPARE(client.fetchOps.size(), 2);
        client.ready(client.fetchOps.at(1), pngBytes());
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(finished.first().at(0).toBool());
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString page = QString::fromUtf8(file.readAll());
        QVERIFY(page.contains(QStringLiteral("SVG images are never embedded")));
        QVERIFY2(page.contains(QString::fromLatin1(pngBytes().toBase64())),
                 "the refused SVG used up the size limit");
        QVERIFY(!page.contains(QStringLiteral("over the size limit")));
    }

    void cancelStopsTheWalkAndLeavesNoFile()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("out.html"));
        FakeClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &RoomExportController::finished);

        QCOMPARE(controller.start(htmlJob(path)), QString());
        const quint64 op = client.walkOp;
        controller.cancel();
        QVERIFY(!controller.busy());
        QVERIFY(client.cancelledExports.contains(op));
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(0).toBool(), false);

        client.page(op, { walkRow(QStringLiteral("$1"), QStringLiteral("text"),
                                  1, QStringLiteral("late")) },
                    true);
        QTest::qWait(50);
        QCOMPARE(finished.size(), 1);
        QVERIFY2(leftovers(dir).isEmpty(),
                 qPrintable(leftovers(dir).join(QLatin1Char(' '))));
        QVERIFY(client.fetchedKeys.isEmpty());
    }

    void cancelWaitsForTheWalkToConfirmItStopped()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("out.html"));
        FakeClient client;
        client.acknowledgeCancels = false;
        RoomExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &RoomExportController::finished);

        QCOMPARE(controller.start(htmlJob(path)), QString());
        const quint64 op = client.walkOp;
        controller.cancel();
        QVERIFY(controller.busy());
        QCOMPARE(finished.size(), 0);
        QVERIFY(client.cancelledExports.contains(op));

        controller.cancel();
        QCOMPARE(client.cancelledExports.count(op), 1);

        client.page(op, { walkRow(QStringLiteral("$queued"), QStringLiteral("text"),
                                  1, QStringLiteral("queued before cancellation")) },
                    false);
        QVERIFY(controller.busy());
        QCOMPARE(finished.size(), 0);
        QVERIFY(leftovers(dir).isEmpty());

        client.finishCancel(op);
        QVERIFY(!controller.busy());
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(0).toBool(), false);
        QVERIFY2(leftovers(dir).isEmpty(),
                 qPrintable(leftovers(dir).join(QLatin1Char(' '))));

        client.finishCancel(op);
        client.page(op, { walkRow(QStringLiteral("$1"), QStringLiteral("text"),
                                  1, QStringLiteral("late")) },
                    true);
        QTest::qWait(50);
        QCOMPARE(finished.size(), 1);
        QVERIFY2(leftovers(dir).isEmpty(),
                 qPrintable(leftovers(dir).join(QLatin1Char(' '))));
    }

    void replacingTheClientDetachesTheOldExportWithoutAClaim()
    {
        QTemporaryDir dir;
        FakeClient oldClient;
        oldClient.acknowledgeCancels = false;
        FakeClient replacement;
        RoomExportController controller;
        controller.setClient(&oldClient);
        QSignalSpy finished(&controller, &RoomExportController::finished);
        const QString oldPath = dir.filePath(QStringLiteral("old.html"));
        QCOMPARE(controller.start(htmlJob(oldPath)), QString());
        const quint64 op = oldClient.walkOp;

        controller.setClient(&replacement);
        QVERIFY(!controller.busy());
        QCOMPARE(finished.size(), 0);

        oldClient.page(op, { walkRow(QStringLiteral("$old"),
                                     QStringLiteral("text"), 1,
                                     QStringLiteral("old-row")) },
                       false);
        oldClient.page(op, { walkRow(QStringLiteral("$old2"),
                                     QStringLiteral("text"), 2,
                                     QStringLiteral("old-row-2")) },
                       true);
        oldClient.finishCancel(op);
        QTest::qWait(20);
        QCOMPARE(finished.size(), 0);
        QVERIFY2(leftovers(dir).isEmpty(),
                 qPrintable(leftovers(dir).join(QLatin1Char(' '))));

        const QString newPath = dir.filePath(QStringLiteral("new.html"));
        QCOMPARE(controller.start(htmlJob(newPath)), QString());
        replacement.page(replacement.walkOp,
                         { walkRow(QStringLiteral("$new"),
                                   QStringLiteral("text"), 3,
                                   QStringLiteral("new-row")) },
                         true);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(finished.first().at(0).toBool());
        QFile file(newPath);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString page = QString::fromUtf8(file.readAll());
        QVERIFY(page.contains(QStringLiteral("new-row")));
        QVERIFY(!page.contains(QStringLiteral("old-row")));
    }

    void replacingTheClientIgnoresTheOldCancellationAcknowledgedFirst()
    {
        QTemporaryDir dir;
        FakeClient oldClient;
        oldClient.acknowledgeCancels = false;
        FakeClient replacement;
        RoomExportController controller;
        controller.setClient(&oldClient);
        QSignalSpy finished(&controller, &RoomExportController::finished);
        QCOMPARE(controller.start(
                     htmlJob(dir.filePath(QStringLiteral("old2.html")))),
                 QString());
        const quint64 op = oldClient.walkOp;
        controller.setClient(&replacement);
        oldClient.finishCancel(op);
        QTest::qWait(20);
        QCOMPARE(finished.size(), 0);
        oldClient.page(op, { walkRow(QStringLiteral("$old"),
                                     QStringLiteral("text"), 1,
                                     QStringLiteral("old-row")) },
                       true);
        QTest::qWait(20);
        QCOMPARE(finished.size(), 0);
        QVERIFY(!controller.busy());
    }

    void synchronousCancellationDuringClientReplacementIsSilent()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        FakeClient oldClient;
        FakeClient replacement;
        RoomExportController controller;
        controller.setClient(&oldClient);
        QSignalSpy finished(&controller, &RoomExportController::finished);
        QCOMPARE(controller.start(htmlJob(dir.filePath(QStringLiteral("old.html")))),
                 QString());
        const quint64 op = oldClient.walkOp;
        controller.setClient(&replacement);
        QCOMPARE(oldClient.cancelledExports.count(op), 1);
        QVERIFY(!controller.busy());
        QCOMPARE(finished.count(), 0);
        QVERIFY(controller.resultMessage().isEmpty());
    }

    void aCompletedExportIsNotRelabelledByADelayedCancel()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("done.html"));
        FakeClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &RoomExportController::finished);

        QCOMPARE(controller.start(htmlJob(path)), QString());
        client.page(client.walkOp,
                    { walkRow(QStringLiteral("$1"), QStringLiteral("text"),
                              1, QStringLiteral("start")) },
                    true, QStringLiteral("start"));
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(finished.first().at(0).toBool());
        QVERIFY(controller.resultOk());
        QVERIFY(QFileInfo::exists(path));

        controller.cancel();
        QCOMPARE(finished.size(), 1);
        QVERIFY(controller.resultOk());
        QVERIFY(QFileInfo::exists(path));
    }

    void everyWalkPageReachesTheExport()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("pages.html"));
        FakeClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &RoomExportController::finished);
        QCOMPARE(controller.start(htmlJob(path)), QString());
        const quint64 op = client.walkOp;

        constexpr int kPages = 60;
        constexpr int kRowsPerPage = 4;
        for (int page = 0; page < kPages; ++page) {
            QVariantList rows;
            for (int row = 0; row < kRowsPerPage; ++row) {
                rows.append(walkRow(
                    QStringLiteral("$p%1r%2").arg(page).arg(row),
                    QStringLiteral("text"),
                    1'700'000'000'000 + page * kRowsPerPage + row,
                    QStringLiteral("row-%1").arg(page * kRowsPerPage + row)));
            }
            client.page(op, rows, page == kPages - 1);
        }
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(finished.first().at(0).toBool());
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString page = QString::fromUtf8(file.readAll());
        for (int row = 0; row < kPages * kRowsPerPage; ++row)
            QVERIFY2(page.contains(QStringLiteral("row-%1").arg(row)),
                     qPrintable(QStringLiteral("missing row %1").arg(row)));
        QCOMPARE(page.count(QStringLiteral("row-")), kPages * kRowsPerPage);
    }

    void aWalkFailureAfterPagesNeverClaimsSuccess()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("failed.html"));
        FakeClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &RoomExportController::finished);
        QCOMPARE(controller.start(htmlJob(path)), QString());
        const quint64 op = client.walkOp;
        for (int page = 0; page < 3; ++page) {
            client.page(op, { walkRow(QStringLiteral("$f%1").arg(page),
                                      QStringLiteral("text"),
                                      1'700'000'000'000 + page,
                                      QStringLiteral("partial-%1").arg(page)) },
                        false);
        }
        Q_EMIT client.roomExportFailed(op, QStringLiteral("!r:example.org"),
                                       QStringLiteral("network"));
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(0).toBool(), false);
        QVERIFY(!controller.resultOk());
        QVERIFY(!QFileInfo::exists(path));
        QVERIFY2(leftovers(dir).isEmpty(),
                 qPrintable(leftovers(dir).join(QLatin1Char(' '))));
    }

    void cancelDuringADownloadCancelsItAndLeavesNoFile()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("out.html"));
        FakeClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QCOMPARE(controller.start(htmlJob(path)), QString());
        client.page(client.walkOp,
                    { walkImageRow(QStringLiteral("$img"), 2000, 40) }, true);
        QTRY_COMPARE(client.fetchOps.size(), 1);
        controller.cancel();
        QVERIFY(client.cancelledFetches.contains(client.fetchOps.first()));
        QVERIFY2(leftovers(dir).isEmpty(),
                 qPrintable(leftovers(dir).join(QLatin1Char(' '))));
        client.ready(client.fetchOps.first(), pngBytes());
        QTest::qWait(50);
        QVERIFY2(leftovers(dir).isEmpty(),
                 qPrintable(leftovers(dir).join(QLatin1Char(' '))));
    }

#ifdef Q_OS_UNIX
    void aNewExportFileIsPrivateWhateverTheUmask()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const UmaskZero umaskZero;
        for (const roomexport::Format format : { roomexport::Format::Json,
                                                 roomexport::Format::PlainText,
                                                 roomexport::Format::Html }) {
            const QString path =
                dir.filePath(QStringLiteral("out%1").arg(int(format)));
            RoomExportController controller;
            QSignalSpy finished(&controller, &RoomExportController::finished);
            RoomExportController::Job job = loadedJob(path);
            job.format = format;
            QCOMPARE(controller.start(job), QString());
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY2(finished.first().at(0).toBool(), qPrintable(path));
            const QFile::Permissions permissions = QFile::permissions(path);
            QVERIFY(permissions & (QFile::ReadOwner | QFile::WriteOwner));
            QVERIFY(!(permissions
                      & (QFile::ReadGroup | QFile::WriteGroup
                         | QFile::ReadOther | QFile::WriteOther)));
        }
    }

    void anOverwrittenExportKeepsItsExistingPermissions()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("out.txt"));
        {
            QFile previous(path);
            QVERIFY(previous.open(QIODevice::WriteOnly));
            previous.write("previous export");
        }
        QVERIFY(QFile::setPermissions(
            path, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup
                      | QFile::ReadOther));

        RoomExportController controller;
        QSignalSpy finished(&controller, &RoomExportController::finished);
        QCOMPARE(controller.start(loadedJob(path)), QString());
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(finished.first().at(0).toBool());
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString text = QString::fromUtf8(file.readAll());
        QVERIFY(text.contains(QStringLiteral("hello")));
        QVERIFY(!text.contains(QStringLiteral("previous")));
        const QFile::Permissions permissions = QFile::permissions(path);
        QVERIFY(permissions & (QFile::ReadOwner | QFile::WriteOwner));
        QVERIFY(permissions & (QFile::ReadGroup | QFile::ReadOther));
        QVERIFY(!(permissions & (QFile::WriteGroup | QFile::WriteOther)));
    }

    void aFailedFinalPlacementFailsAndLeavesTheDestinationUntouched()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("out.html"));
        QVERIFY(QDir(dir.path()).mkdir(QStringLiteral("out.html")));

        FakeClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &RoomExportController::finished);
        RoomExportController::Job job = loadedJob(path);
        job.format = roomexport::Format::Html;
        QCOMPARE(controller.start(job), QString());
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(0).toBool(), false);
        QVERIFY(!controller.busy());
        QVERIFY(QFileInfo(path).isDir());
        QVERIFY2(leftovers(dir) == QStringList{ QStringLiteral("out.html") },
                 qPrintable(leftovers(dir).join(QLatin1Char(' '))));
    }
#endif

    void anEncryptedRoomWithoutTheOptInNeverFetches()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("out.html"));
        FakeClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &RoomExportController::finished);
        RoomExportController::Job job = htmlJob(path);
        job.options.encrypted = true;
        job.options.allowEncryptedPlaintext = false;
        QCOMPARE(controller.start(job), QString());
        client.page(client.walkOp,
                    { walkImageRow(QStringLiteral("$img"), 2000, 40),
                      walkRow(QStringLiteral("$1"), QStringLiteral("text"),
                              1000, QStringLiteral("the secret plan")) },
                    true);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(finished.first().at(0).toBool());
        QVERIFY2(client.fetchedKeys.isEmpty(),
                 "decrypted media was fetched for a file the user did not "
                 "allow to hold it");
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString page = QString::fromUtf8(file.readAll());
        QVERIFY(!page.contains(QStringLiteral("the secret plan")));
    }

    void editsTheWalkCouldNotApplyAreReportedInTheResult()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("out.txt"));
        FakeClient client;
        RoomExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &RoomExportController::finished);
        RoomExportController::Job job = htmlJob(path);
        job.format = roomexport::Format::PlainText;
        QCOMPARE(controller.start(job), QString());
        client.pageWithUnresolvedEdits(
            client.walkOp,
            { walkRow(QStringLiteral("$1"), QStringLiteral("text"), 1000,
                      QStringLiteral("hello")) },
            3);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(finished.first().at(0).toBool());
        const QString message = finished.first().at(1).toString();
        QVERIFY2(message.contains(QStringLiteral("3 edit")), qPrintable(message));
        QVERIFY2(message.contains(QStringLiteral("original form")), qPrintable(message));
        QCOMPARE(controller.resultMessage(), message);

        QSignalSpy again(&controller, &RoomExportController::finished);
        QCOMPARE(controller.start(job), QString());
        client.pageWithUnresolvedEdits(
            client.walkOp,
            { walkRow(QStringLiteral("$1"), QStringLiteral("text"), 1000,
                      QStringLiteral("hello")) },
            0);
        QTRY_COMPARE(again.size(), 1);
        QVERIFY2(!again.first().at(1).toString().contains(QStringLiteral("edit")),
                 qPrintable(again.first().at(1).toString()));
    }

    void theFileItselfRecordsTheEditsItCouldNotApply()
    {
        QTemporaryDir dir;
        const QList<roomexport::Format> formats = { roomexport::Format::Json,
                                                    roomexport::Format::PlainText,
                                                    roomexport::Format::Html };
        for (const roomexport::Format format : formats) {
            const QString path = dir.filePath(QStringLiteral("out%1").arg(int(format)));
            FakeClient client;
            RoomExportController controller;
            controller.setClient(&client);
            QSignalSpy finished(&controller, &RoomExportController::finished);
            RoomExportController::Job job = htmlJob(path);
            job.format = format;
            QCOMPARE(controller.start(job), QString());
            client.pageWithUnresolvedEdits(
                client.walkOp,
                { walkRow(QStringLiteral("$1"), QStringLiteral("text"), 1000,
                          QStringLiteral("hello")) },
                118);
            QTRY_COMPARE(finished.size(), 1);
            QVERIFY(finished.first().at(0).toBool());
            QFile file(path);
            QVERIFY(file.open(QIODevice::ReadOnly));
            const QByteArray bytes = file.readAll();
            if (format == roomexport::Format::Json) {
                const QJsonObject root = QJsonDocument::fromJson(bytes).object();
                QCOMPARE(root.value(QStringLiteral("edits_unresolved")).toInteger(), 118);
            } else {
                QVERIFY2(QString::fromUtf8(bytes).contains(
                             QStringLiteral("Edits that could not be applied: 118")),
                         bytes.left(2000).constData());
            }
        }
    }

    void theLoadedRangeNeedsNoWalk()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("out.txt"));
        FakeClient client;
        client.walkSupported = false;
        RoomExportController controller;
        controller.setClient(&client);
        QSignalSpy finished(&controller, &RoomExportController::finished);
        RoomExportController::Job job = htmlJob(path);
        job.format = roomexport::Format::PlainText;
        job.range = RoomExportController::Range::Loaded;
        job.loadedEvents = { message(QStringLiteral("$1"),
                                     QStringLiteral("hello"), 1000) };
        QCOMPARE(controller.start(job), QString());
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(finished.first().at(0).toBool());
        QCOMPARE(client.walkOp, quint64(0));
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString text = QString::fromUtf8(file.readAll());
        QVERIFY(text.contains(QStringLiteral("hello")));
        QVERIFY(text.contains(QStringLiteral("had loaded")));

        job.range = RoomExportController::Range::All;
        QVERIFY(!controller.start(job).isEmpty());
        QVERIFY(!controller.busy());
    }

    void theFooterCarriesACoverageReceipt()
    {
        roomexport::Options options = plainRoom();
        const QList<TimelineEvent> events{
            image(QStringLiteral("$ok"), QStringLiteral("ok.png"),
                  QStringLiteral("image/png"), 1000),
        };
        const QString page = html(events, options,
            QHash<QString, roomexport::Attachment>{
                { QStringLiteral("$ok"), embedded(pngBytes()) } });
        const qsizetype at =
            page.indexOf(QStringLiteral("<section class=\"coverage\">"));
        QVERIFY2(at > 0, "the HTML export ends with a coverage receipt");
        QVERIFY(page.mid(at).contains(QStringLiteral("Attachments embedded: 1")));
    }

    void theFooterReportsWhyTheWalkStoppedAndWhatWasOmitted()
    {
        roomexport::Options options = plainRoom();
        options.scope = QStringLiteral("from-beginning");
        options.rangeDescription = QStringLiteral("every message from the start of the room");
        options.termination = QStringLiteral("cap");
        options.reachesStartOfRoom = false;
        options.undecryptableCount = 1;
        options.editsUnresolved = 2;

        roomexport::Attachment over;
        over.state = roomexport::AttachmentState::OverLimit;
        roomexport::Attachment failed;
        failed.state = roomexport::AttachmentState::Failed;
        roomexport::Attachment svg;
        svg.state = roomexport::AttachmentState::Svg;
        const QHash<QString, roomexport::Attachment> attachments{
            { QStringLiteral("$ok"), embedded(pngBytes()) },
            { QStringLiteral("$over"), over },
            { QStringLiteral("$failed"), failed },
            { QStringLiteral("$svg"), svg },
        };
        const QList<TimelineEvent> events{
            image(QStringLiteral("$ok"), QStringLiteral("ok.png"),
                  QStringLiteral("image/png"), 1000),
            image(QStringLiteral("$over"), QStringLiteral("big.png"),
                  QStringLiteral("image/png"), 2000),
            image(QStringLiteral("$failed"), QStringLiteral("gone.png"),
                  QStringLiteral("image/png"), 3000),
            image(QStringLiteral("$svg"), QStringLiteral("evil.svg"),
                  QStringLiteral("image/svg+xml"), 4000),
        };
        const QString page = html(events, options, attachments);
        const qsizetype footer = page.indexOf(QStringLiteral("<section class=\"coverage\">"));
        QVERIFY2(footer > 0, "the footer must carry the coverage receipt");
        const QString receipt = page.mid(footer);
        QVERIFY2(receipt.contains(QStringLiteral("100,000-message cap")),
                 qPrintable(receipt));
        QVERIFY(receipt.contains(QStringLiteral("Attachments embedded: 1")));
        QVERIFY(receipt.contains(QStringLiteral("over the size limit: 1")));
        QVERIFY(receipt.contains(QStringLiteral("download failed: 1")));
        QVERIFY(receipt.contains(QStringLiteral("SVG refused: 1")));
        QVERIFY(receipt.contains(QStringLiteral("Not decrypted: 1")));
        QVERIFY(receipt.contains(QStringLiteral("Edits not applied: 2")));
        QVERIFY2(!receipt.contains(QStringLiteral("Complete:")),
                 "a capped export must not be labelled complete");

        options.termination = QStringLiteral("start");
        options.reachesStartOfRoom = true;
        const QString complete = html(events, options, attachments);
        const QString completeReceipt =
            complete.mid(complete.indexOf(QStringLiteral("<section class=\"coverage\">")));
        QVERIFY(completeReceipt.contains(QStringLiteral("Complete:")));
    }
};

QTEST_MAIN(RoomExportHtmlTest)
#include "RoomExportHtmlTest.moc"
