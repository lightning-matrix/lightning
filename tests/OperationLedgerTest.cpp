#include "app/SettingsManager.h"
#include "matrix/OperationLedger.h"

#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QJsonArray>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix/RustSdkMatrixClient.h"
#include "matrix_rust.h"
#include "models/MessageSearchController.h"
#include "storage/AppDataPaths.h"
#include "storage/InMemorySecretStore.h"
#include "storage/StoreKeyCustody.h"
#endif

namespace {

QJsonObject typedResult(const QString &type, quint64 opId, bool ok)
{
    return QJsonObject{
        { QStringLiteral("type"), type },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
    };
}

QJsonObject typedRoomResult(const QString &type, quint64 opId, bool ok,
                            const QString &roomId = QString(),
                            const QString &userId = QString())
{
    QJsonObject event = typedResult(type, opId, ok);
    if (!roomId.isEmpty())
        event.insert(QStringLiteral("room_id"), roomId);
    if (!userId.isEmpty())
        event.insert(QStringLiteral("user_id"), userId);
    return event;
}

QJsonObject genericOutcome(quint64 opId, const QString &family,
                           const QString &outcome,
                           const QString &category = QString())
{
    QJsonObject event{
        { QStringLiteral("type"), QStringLiteral("op_outcome") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("family"), family },
        { QStringLiteral("outcome"), outcome },
    };
    if (!category.isEmpty())
        event.insert(QStringLiteral("category"), category);
    return event;
}

QJsonObject roomEditResult(quint64 opId, const QString &roomId,
                           const QString &field, bool ok)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("room_edit_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("field"), field },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), ok ? QString() : QStringLiteral("forbidden") },
    };
}

QJsonObject roomUpgradeResult(quint64 opId, const QString &roomId, bool ok,
                              const QString &replacementRoomId)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("room_upgrade_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("replacement_room_id"), replacementRoomId },
        { QStringLiteral("category"), ok ? QString() : QStringLiteral("forbidden") },
    };
}

QJsonObject callSendResult(quint64 opId, bool ok, const QString &category,
                           const QString &callId, const QString &eventId)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("call_send_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
        { QStringLiteral("call_id"), callId },
        { QStringLiteral("event_id"), eventId },
    };
}

QJsonObject spaceChildResult(quint64 opId, const QString &spaceId,
                             const QString &roomId, bool ok)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("space_child_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("space_id"), spaceId },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("ok"), ok },
    };
}

QJsonObject spaceChildOrderResult(quint64 opId, const QString &spaceId, bool ok)
{
    return QJsonObject{
        { QStringLiteral("type"),
          QStringLiteral("space_child_order_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("space_id"), spaceId },
        { QStringLiteral("ok"), ok },
    };
}

QJsonObject spaceChildSuggestedResult(quint64 opId, const QString &spaceId,
                                     const QString &roomId, bool suggested,
                                     bool ok)
{
    return QJsonObject{
        { QStringLiteral("type"),
          QStringLiteral("space_child_suggested_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("space_id"), spaceId },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("suggested"), suggested },
        { QStringLiteral("ok"), ok },
    };
}

QJsonObject spaceChildRemovedResult(quint64 opId, const QString &spaceId,
                                    const QString &roomId, bool ok)
{
    return QJsonObject{
        { QStringLiteral("type"),
          QStringLiteral("space_child_removed_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("space_id"), spaceId },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("ok"), ok },
    };
}

QJsonObject callTurnServersResult(quint64 opId, bool ok,
                                  const QString &category,
                                  const QString &username,
                                  const QString &password,
                                  const QStringList &uris, qint64 ttlSeconds)
{
    QJsonArray rows;
    for (const QString &uri : uris)
        rows.append(uri);
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("call_turn_servers") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
        { QStringLiteral("username"), username },
        { QStringLiteral("password"), password },
        { QStringLiteral("uris"), rows },
        { QStringLiteral("ttl_seconds"), static_cast<double>(ttlSeconds) },
    };
}

QJsonObject oauthManagementUrlResult(quint64 opId, bool ok,
                                     const QString &url)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("oauth_management_url") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("url"), url },
    };
}

QJsonObject passwordChangeProbeResult(quint64 opId, bool known,
                                      bool canChange, const QString &url)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("password_change_probe") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("known"), known },
        { QStringLiteral("can_change"), canChange },
        { QStringLiteral("management_url"), url },
    };
}

QJsonObject passwordChangeResult(quint64 opId, bool ok,
                                 const QString &category)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("password_change_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
    };
}

QJsonObject roomKeyExportResult(quint64 opId, bool ok, int exported,
                                const QString &category)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("room_key_export_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("exported"), exported },
        { QStringLiteral("category"), category },
    };
}

QJsonObject rtcSessionResult(quint64 opId, const QString &roomId)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_session") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("slot_present"), false },
        { QStringLiteral("slot_closed"), false },
        { QStringLiteral("source"), QStringLiteral("server") },
        { QStringLiteral("raw_count"), 0 },
        { QStringLiteral("members"), QJsonArray{} },
    };
}

QJsonObject rtcTransportsResult(quint64 opId, const QString &category)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_transports") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("server_answered"), category.isEmpty() },
        { QStringLiteral("category"), category },
        { QStringLiteral("server_transports"), QJsonArray{} },
        { QStringLiteral("participant_focus"), QJsonObject{} },
    };
}

QJsonObject rtcPublishedResult(quint64 opId, bool ok, const QString &category)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_membership_published") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
        { QStringLiteral("event_id"), QStringLiteral("$event") },
        { QStringLiteral("delay_id"), QStringLiteral("delay-1") },
        { QStringLiteral("delayed_category"), QString() },
    };
}

QJsonObject rtcRetractedResult(quint64 opId, bool ok, const QString &category,
                               const QString &type = QStringLiteral(
                                   "rtc_membership_retracted"))
{
    return QJsonObject{
        { QStringLiteral("type"), type },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
    };
}

QJsonObject rtcKeySentResult(quint64 opId, bool ok, const QString &category,
                             int delivered, int keyIndex)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_key_sent") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("lifecycle"), 1.0 },
        { QStringLiteral("room_id"), QStringLiteral("!room:example.org") },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
        { QStringLiteral("delivered"), delivered },
        { QStringLiteral("key_index"), keyIndex },
        { QStringLiteral("undelivered"), QJsonArray{} },
    };
}

QJsonObject rtcHandsEvent(quint64 opId, const QString &roomId)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_hands") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("room_id"), roomId },
        { QStringLiteral("hands"), QJsonArray{
            QJsonObject{
                { QStringLiteral("user_id"), QStringLiteral("@b:example.org") },
                { QStringLiteral("device_id"), QStringLiteral("B") },
                { QStringLiteral("rtc_identity"),
                  QStringLiteral("@b:example.org:B") },
                { QStringLiteral("membership_event_id"),
                  QStringLiteral("$membership") },
                { QStringLiteral("reaction_event_id"),
                  QStringLiteral("$reaction") },
            },
        } },
    };
}

QJsonObject rtcSendResultEvent(quint64 opId, bool ok, const QString &category,
                               const QString &eventId)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_send_result") },
        { QStringLiteral("kind"), QStringLiteral("rtc_call_reaction") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("category"), category },
        { QStringLiteral("event_id"), eventId },
    };
}

QJsonObject rtcHandResultEvent(quint64 opId, bool ok, bool raised,
                               const QString &category,
                               const QString &eventId)
{
    return QJsonObject{
        { QStringLiteral("type"), QStringLiteral("rtc_hand_result") },
        { QStringLiteral("op_id"), static_cast<double>(opId) },
        { QStringLiteral("ok"), ok },
        { QStringLiteral("raised"), raised },
        { QStringLiteral("category"), category },
        { QStringLiteral("event_id"), eventId },
    };
}
class SecureMemorySecrets final : public InMemorySecretStore
{
public:
    bool isSecure() const override { return true; }
};

} // namespace

class OperationLedgerTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_home;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("XDG_DATA_HOME", m_home.path().toUtf8() + "/data");
        qputenv("XDG_CONFIG_HOME", m_home.path().toUtf8() + "/config");
        qputenv("HOME", m_home.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("operation-ledger-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void tombstonesStayBoundedAndSuppressOnlyTrackedIds()
    {
        matrix::operations::OperationLedger ledger(2);
        for (quint64 op = 1; op <= 4; ++op) {
            QCOMPARE(ledger.begin(op, 1, matrix::operations::Family::Generic),
                     matrix::operations::Admission::Accepted);
            QVERIFY(ledger.accept(op));
            QCOMPARE(ledger.settle(op, 1, matrix::operations::Family::Generic,
                                   matrix::operations::Outcome::Succeeded)
                         .verdict,
                     matrix::operations::Settlement::Won);
        }
        QVERIFY2(ledger.tombstones() <= ledger.capacity(),
                 "the tombstone set must stay within its bound");
        QCOMPARE(ledger.settle(4, 1, matrix::operations::Family::Generic,
                               matrix::operations::Outcome::Succeeded)
                     .verdict,
                 matrix::operations::Settlement::Duplicate);
        QCOMPARE(ledger.settle(1, 1, matrix::operations::Family::Generic,
                               matrix::operations::Outcome::Succeeded)
                     .verdict,
                 matrix::operations::Settlement::Unknown);
    }

    void refusedDuplicateCannotEraseAnAcceptedOperation()
    {
        using namespace matrix::operations;
        OperationLedger ledger;
        QCOMPARE(ledger.begin(1, 1, Family::Rooms), Admission::Accepted);
        QVERIFY(ledger.accept(1));
        QCOMPARE(ledger.begin(1, 1, Family::Identity), Admission::Duplicate);
        QVERIFY(!ledger.refuse(1));
        QCOMPARE(ledger.pending(), 1);
        QCOMPARE(ledger.settle(1, 1, Family::Rooms, Outcome::Panicked).verdict,
                 Settlement::Won);
        QCOMPARE(ledger.pending(), 0);
    }

#ifdef ENABLE_RUST_SDK_BACKEND
private:
    void deliver(RustSdkMatrixClient &client, const QJsonObject &event)
    {
        const QByteArray raw =
            QJsonDocument(event).toJson(QJsonDocument::Compact);
        client.drainEventsForTest({ raw });
    }

    static QString takeRust(char *raw)
    {
        if (!raw)
            return {};
        const QString text = QString::fromUtf8(raw);
        mx_rust_free_cstring(raw);
        return text;
    }

    enum Group3Wrapper { PushRule, Report, RoomReport, UserReport, EventCache,
                        MediaCache, Group3Count };

    static QString group3Type(int wrapper)
    {
        static const char *const types[] = {
            "push_rules_write", "report_message_result", "report_room_result",
            "report_user_result", "event_cache_cleared", "media_cache_cleared",
        };
        return QString::fromLatin1(types[wrapper]);
    }

    static quint64 startGroup3(RustSdkMatrixClient &client, int wrapper)
    {
        switch (wrapper) {
        case PushRule:
            return client.writePushRule(QStringLiteral("master_mute"), {}, QStringLiteral("on"));
        case Report:
            return client.reportMessage(QStringLiteral("!report:localhost"),
                                        QStringLiteral("$event:localhost"), QStringLiteral("spam"));
        case RoomReport:
            return client.reportRoom(QStringLiteral("!report:localhost"),
                                     QStringLiteral("spam"));
        case UserReport:
            return client.reportUser(QStringLiteral("@troll:localhost"),
                                     QStringLiteral("spam"));
        case EventCache:
            return client.clearEventCache();
        case MediaCache:
            return client.clearStoredMedia();
        default:
            return 0;
        }
    }

    static QJsonObject group3Panic(int wrapper, quint64 opId)
    {
        static const char *const families[] = { "settings_sync", "rooms", "rooms",
                                                  "rooms", "rooms", "media" };
        QJsonObject event = genericOutcome(opId, QString::fromLatin1(families[wrapper]),
                                           QStringLiteral("panicked"));
        event.insert(QStringLiteral("lifecycle"), 1);
        return event;
    }

    static QJsonObject group3Typed(int wrapper, quint64 opId, bool ok)
    {
        QJsonObject event = typedResult(group3Type(wrapper), opId, ok);
        event.insert(QStringLiteral("lifecycle"), 1);
        if (wrapper == PushRule)
            event.insert(QStringLiteral("kind"), QStringLiteral("master_mute"));
        if (wrapper == Report) {
            event.insert(QStringLiteral("room_id"), QStringLiteral("!report:localhost"));
            event.insert(QStringLiteral("event_id"), QStringLiteral("$event:localhost"));
        }
        if (wrapper == RoomReport)
            event.insert(QStringLiteral("room_id"), QStringLiteral("!report:localhost"));
        if (wrapper == UserReport)
            event.insert(QStringLiteral("user_id"), QStringLiteral("@troll:localhost"));
        if (wrapper == PushRule || wrapper == Report || wrapper == RoomReport
            || wrapper == UserReport)
            event.insert(QStringLiteral("category"), ok ? QString() : QStringLiteral("forbidden"));
        if (wrapper == MediaCache) {
            event.insert(QStringLiteral("files"), ok ? 3 : 0);
            event.insert(QStringLiteral("bytes"), ok ? 12345 : 0);
            event.insert(QStringLiteral("outcome"),
                         ok ? QStringLiteral("cleaned") : QStringLiteral("clean_failed"));
        }
        return event;
    }

    static QVariantList group3Arguments(int wrapper, quint64 opId, bool ok,
                                        const QString &category,
                                        const QString &mediaOutcome = {})
    {
        QVariantList args{ QVariant::fromValue(opId) };
        if (wrapper == PushRule)
            args.append(QStringLiteral("master_mute"));
        if (wrapper == Report) {
            args.append(QStringLiteral("!report:localhost"));
            args.append(QStringLiteral("$event:localhost"));
        }
        if (wrapper == RoomReport)
            args.append(QStringLiteral("!report:localhost"));
        if (wrapper == UserReport)
            args.append(QStringLiteral("@troll:localhost"));
        args.append(ok);
        if (wrapper == PushRule || wrapper == Report || wrapper == RoomReport
            || wrapper == UserReport)
            args.append(category);
        if (wrapper == MediaCache) {
            args.append(QVariant::fromValue<qint64>(ok ? 3 : 0));
            args.append(QVariant::fromValue<qint64>(ok ? 12345 : 0));
            args.append(mediaOutcome.isEmpty() ? category : mediaOutcome);
        }
        return args;
    }

    struct Group3Signals {
        explicit Group3Signals(RustSdkMatrixClient &client)
            : push(&client, &MatrixClient::pushRuleWriteFinished)
            , report(&client, &MatrixClient::reportMessageFinished)
            , roomReport(&client, &MatrixClient::reportRoomFinished)
            , userReport(&client, &MatrixClient::reportUserFinished)
            , eventCache(&client, &MatrixClient::eventCacheCleared)
            , mediaCache(&client, &MatrixClient::storedMediaCleared)
        {
        }
        QSignalSpy push, report, roomReport, userReport, eventCache, mediaCache;
        const QList<QSignalSpy *> all{ &push, &report, &roomReport, &userReport,
                                       &eventCache, &mediaCache };
        const QSignalSpy &at(int wrapper) const { return *all.at(wrapper); }
        qsizetype count() const { return push.count() + report.count()
            + roomReport.count() + userReport.count() + eventCache.count()
            + mediaCache.count(); }
    };

    static void group3Rows()
    {
        QTest::addColumn<int>("wrapper");
        QTest::newRow("push-rule") << int(PushRule);
        QTest::newRow("report-message") << int(Report);
        QTest::newRow("report-room") << int(RoomReport);
        QTest::newRow("report-user") << int(UserReport);
        QTest::newRow("event-cache") << int(EventCache);
        QTest::newRow("stored-media") << int(MediaCache);
    }

    static bool createHandle(RustSdkMatrixClient &client, const QString &storePath)
    {
        client.m_rustHandle = mx_rust_create(storePath.toUtf8().constData());
        if (!client.m_rustHandle)
            return false;
        client.m_handleGeneration = client.m_lifecycle.beginSession();
        return true;
    }

private Q_SLOTS:
    void group3ExceptionalOutcomeSettlesPublicOperation_data()
    {
        group3Rows();
    }

    void group3ExceptionalOutcomeSettlesPublicOperation()
    {
        QFETCH(int, wrapper);
        QTemporaryDir store;
        QTemporaryDir nextStore;
        QVERIFY(store.isValid());
        QVERIFY(nextStore.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QVERIFY(createHandle(client, store.path()));
        const auto cleanup = qScopeGuard([&client] {
            client.releaseRustHandle();
            QVERIFY(RustSdkMatrixClient::waitForRustRetirement(
                RustSdkMatrixClient::kStoreCloseBudgetMs));
        });
        Group3Signals completions(client);
        QSignalSpy errors(&client, &MatrixClient::errorOccurred);
        quint64 admitted = 0;
        client.m_operationStartForTest = [&admitted](quint64 opId) {
            admitted = opId;
            return QString();
        };

        const quint64 opId = startGroup3(client, wrapper);
        QVERIFY(opId != 0);
        QCOMPARE(admitted, opId);
        QCOMPARE(client.m_operations.pending(), 1);
        QCOMPARE(completions.count(), 0);
        deliver(client, genericOutcome(opId, QStringLiteral("identity"),
                                       QStringLiteral("panicked")));
        if (wrapper == Report || wrapper == EventCache) {
            deliver(client, group3Typed(wrapper == Report ? EventCache : Report,
                                        opId, true));
        }
        QCOMPARE(completions.count(), 0);
        QCOMPARE(client.m_operations.pending(), 1);

        // All three Rust exceptional paths emit this same reserved envelope.
        const QJsonObject panic = group3Panic(wrapper, opId);
        deliver(client, panic);
        QCOMPARE(completions.count(), 1);
        QCOMPARE(completions.at(wrapper).count(), 1);
        QCOMPARE(completions.at(wrapper).at(0),
                 group3Arguments(wrapper, opId, false, QStringLiteral("panicked")));
        QCOMPARE(client.m_operations.pending(), 0);
        deliver(client, panic);
        deliver(client, group3Typed(wrapper, opId, true));
        deliver(client, group3Typed(wrapper, opId, false));
        QCOMPARE(completions.count(), 1);
        QCOMPARE(errors.count(), 0);

        const quint64 lateId = startGroup3(client, wrapper);
        QVERIFY(lateId != 0);
        QCOMPARE(client.m_operations.pending(), 1);
        const quint64 retired = client.m_handleGeneration;
        client.releaseRustHandle();
        QCOMPARE(client.m_operations.pending(), 0);
        QVERIFY(RustSdkMatrixClient::waitForRustRetirement(
            RustSdkMatrixClient::kStoreCloseBudgetMs));
        QVERIFY(createHandle(client, nextStore.path()));
        client.handleRustEvent(group3Panic(wrapper, lateId), retired);
        client.handleRustEvent(group3Typed(wrapper, lateId, true), retired);
        QCOMPARE(completions.count(), 1);

        const quint64 nextId = startGroup3(client, wrapper);
        QVERIFY(nextId != 0);
        client.handleRustEvent(group3Panic(wrapper, nextId), retired);
        QCOMPARE(client.m_operations.pending(), 1);
        QCOMPARE(completions.count(), 1);
        deliver(client, group3Panic(wrapper, nextId));
        QCOMPARE(completions.count(), 2);
        QCOMPARE(completions.at(wrapper).at(1),
                 group3Arguments(wrapper, nextId, false, QStringLiteral("panicked")));
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(errors.count(), 0);
    }

    void group3TypedResultsKeepPayloadAndFollowups_data()
    {
        group3Rows();
    }

    void group3TypedResultsKeepPayloadAndFollowups()
    {
        QFETCH(int, wrapper);
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QVERIFY(createHandle(client, store.path()));
        const auto cleanup = qScopeGuard([&client] {
            client.releaseRustHandle();
            QVERIFY(RustSdkMatrixClient::waitForRustRetirement(
                RustSdkMatrixClient::kStoreCloseBudgetMs));
        });
        client.m_operationStartForTest = [](quint64) { return QString(); };
        Group3Signals completions(client);
        QSignalSpy snapshots(&client, &MatrixClient::pushRulesReceived);
        QSignalSpy compactions(&client, &MatrixClient::cacheCompacted);
        QSignalSpy errors(&client, &MatrixClient::errorOccurred);

        for (const bool ok : {false, true}) {
            const quint64 opId = startGroup3(client, wrapper);
            QVERIFY(opId != 0);
            QCOMPARE(client.m_operations.pending(), 1);
            const QJsonObject terminal = group3Typed(wrapper, opId, ok);
            deliver(client, terminal);
            QCOMPARE(completions.at(wrapper).count(), ok ? 2 : 1);
            QCOMPARE(completions.at(wrapper).last(), group3Arguments(
                wrapper, opId, ok, ok ? QString() : QStringLiteral("forbidden"),
                ok ? QStringLiteral("cleaned") : QStringLiteral("clean_failed")));
            QCOMPARE(client.m_operations.pending(), 0);
            deliver(client, group3Panic(wrapper, opId));
            deliver(client, terminal);
            QCOMPARE(completions.count(), ok ? 2 : 1);
            if (ok && wrapper == PushRule) {
                deliver(client, typedResult(QStringLiteral("push_rules_snapshot"), opId, true));
                QCOMPARE(snapshots.count(), 1);
                QCOMPARE(snapshots.at(0).at(0).toULongLong(), opId);
                QCOMPARE(snapshots.at(0).at(1).toBool(), true);
            } else if (ok && (wrapper == EventCache || wrapper == MediaCache)) {
                const QString compactionStore = wrapper == EventCache
                    ? QStringLiteral("event_cache") : QStringLiteral("media_store");
                QJsonObject followup = typedResult(QStringLiteral("cache_compacted"), opId, true);
                followup.insert(QStringLiteral("store"), compactionStore);
                followup.insert(QStringLiteral("outcome"), QStringLiteral("compacted"));
                followup.insert(QStringLiteral("bytes_before"), 500);
                followup.insert(QStringLiteral("bytes_after"), 100);
                deliver(client, followup);
                QCOMPARE(compactions.count(), 1);
                QCOMPARE(compactions.at(0).at(0).toULongLong(), opId);
                QCOMPARE(compactions.at(0).at(1).toString(), compactionStore);
                QCOMPARE(compactions.at(0).at(2).toString(), QStringLiteral("compacted"));
                QCOMPARE(compactions.at(0).at(3).toLongLong(), 500ll);
                QCOMPARE(compactions.at(0).at(4).toLongLong(), 100ll);
            }
        }
        QCOMPARE(completions.count(), 2);
        QCOMPARE(snapshots.count(), wrapper == PushRule ? 1 : 0);
        QCOMPARE(compactions.count(), (wrapper == EventCache || wrapper == MediaCache) ? 1 : 0);
        QCOMPARE(errors.count(), 0);
    }

    void group3SynchronousRefusalLeavesNoPendingOperation()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        Group3Signals completions(client);
        QSignalSpy errors(&client, &MatrixClient::errorOccurred);
        for (int wrapper = 0; wrapper < Group3Count; ++wrapper)
            QCOMPARE(startGroup3(client, wrapper), 0ull);
        QCOMPARE(client.m_operations.pending(), 0);
        QVERIFY(createHandle(client, store.path()));
        const auto cleanup = qScopeGuard([&client] {
            client.releaseRustHandle();
            QVERIFY(RustSdkMatrixClient::waitForRustRetirement(
                RustSdkMatrixClient::kStoreCloseBudgetMs));
        });
        for (int wrapper = 0; wrapper < Group3Count; ++wrapper) {
            // A real Rust handle without a Matrix session refuses synchronously.
            QCOMPARE(startGroup3(client, wrapper), 0ull);
            QCOMPARE(client.m_operations.pending(), 0);
            const quint64 refusedId = client.m_opCounter;
            QVERIFY(refusedId != 0);
            deliver(client, group3Panic(wrapper, refusedId));
            deliver(client, group3Typed(wrapper, refusedId, true));
        }
        QCOMPARE(completions.count(), 0);
        QCOMPARE(errors.count(), 0);

        int starts = 0;
        client.m_operationStartForTest = [&starts](quint64) {
            ++starts;
            return QString();
        };
        for (int i = 0; i < client.m_operations.capacity(); ++i)
            QVERIFY(startGroup3(client, PushRule) != 0);
        QCOMPARE(starts, client.m_operations.capacity());
        for (int wrapper = 0; wrapper < Group3Count; ++wrapper)
            QCOMPARE(startGroup3(client, wrapper), 0ull);
        QCOMPARE(starts, client.m_operations.capacity());
        client.retireOperationsForTest();
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(completions.count(), 0);
    }

    void synchronousRefusalIsQueuedAfterReturnAndLateTerminalIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);

        client.setOwnDisplayName(QStringLiteral("New name"), 41);
        QCOMPARE(changed.count(), 0);
        QTRY_COMPARE(changed.count(), 1);
        QCOMPARE(changed.at(0).at(0).toULongLong(), 41ull);
        QCOMPARE(changed.at(0).at(1).toBool(), false);

        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    41, true));
        QTest::qWait(10);
        QCOMPARE(changed.count(), 1);
    }

    void tentativeTerminalIsRejectedUntilTheCallerOwnsTheOperation()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.beginOperationTentativeForTest(
                     42, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 42ull);
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    42, true));
        QCOMPARE(changed.count(), 0);

        client.acceptOperationForTest(42);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    42, true));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(changed.at(0).at(0).toULongLong(), 42ull);
        QCOMPARE(changed.at(0).at(1).toBool(), true);
    }

    void queuedTerminalDeliversOneFamilyCompletion()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     43, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 43ull);
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    43, true));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(changed.at(0).at(0).toULongLong(), 43ull);
        QCOMPARE(changed.at(0).at(1).toBool(), true);
    }

    void callerIdsCanOverlapWithoutLosingACompletion()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy displayName(&client, &MatrixClient::ownDisplayNameChanged);
        QSignalSpy avatar(&client, &MatrixClient::ownAvatarChanged);
        QSignalSpy widgets(&client, &MatrixClient::roomWidgetsReceived);
        const QString room = QStringLiteral("!room:example.org");
        const quint64 widgetOp = client.nextOpId();
        QCOMPARE(client.admitOperationForTest(
                     widgetOp, matrix::operations::Family::RoomWidgets,
                     QStringLiteral("widget_read"), room), widgetOp);

        quint64 displayWireId = 0;
        quint64 avatarWireId = 0;
        client.startIdentityOperation(widgetOp, QStringLiteral("display_name"), true,
                                      [&displayWireId](quint64 opId) {
            displayWireId = opId;
            return QString();
        });
        client.startIdentityOperation(widgetOp, QStringLiteral("avatar"), true,
                                      [&avatarWireId](quint64 opId) {
            avatarWireId = opId;
            return QString();
        });
        QVERIFY(displayWireId > widgetOp);
        QVERIFY(avatarWireId > displayWireId);

        deliver(client, typedResult(QStringLiteral("own_avatar_result"), displayWireId, true));
        QCOMPARE(avatar.count(), 0);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"), displayWireId, true));
        deliver(client, genericOutcome(avatarWireId, QStringLiteral("identity"),
                                       QStringLiteral("failed"), QStringLiteral("network")));
        QCOMPARE(displayName.count(), 1);
        QCOMPARE(avatar.count(), 1);
        QCOMPARE(displayName.at(0).at(0).toULongLong(), widgetOp);
        QCOMPARE(avatar.at(0).at(0).toULongLong(), widgetOp);
        QCOMPARE(avatar.at(0).at(1).toBool(), false);

        auto widgetEvent = typedResult(QStringLiteral("room_widgets"), widgetOp, true);
        widgetEvent.insert(QStringLiteral("room_id"), QStringLiteral("!other:example.org"));
        deliver(client, widgetEvent);
        QCOMPARE(widgets.count(), 0);
        widgetEvent.insert(QStringLiteral("room_id"), room);
        deliver(client, widgetEvent);
        QCOMPARE(widgets.count(), 1);
        QCOMPARE(widgets.at(0).at(0).toULongLong(), widgetOp);
        QCOMPARE(widgets.at(0).at(1).toString(), room);
    }

    void duplicateTypedAndGenericEventsSettleOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);

        QCOMPARE(client.admitOperationForTest(
                     44, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 44ull);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    44, true));
        QCOMPARE(changed.count(), 1);
        deliver(client, genericOutcome(44, QStringLiteral("identity"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(changed.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     45, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 45ull);
        deliver(client, genericOutcome(45, QStringLiteral("identity"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("timeout")));
        QCOMPARE(changed.count(), 2);
        QCOMPARE(changed.at(1).at(0).toULongLong(), 45ull);
        QCOMPARE(changed.at(1).at(1).toBool(), false);
        QCOMPARE(changed.at(1).at(2).toString(), QStringLiteral("timeout"));
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    45, true));
        QCOMPARE(changed.count(), 2);
    }

    void aMediaPanicEndsTheConsumerAndSuppressesALateReady()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     71, matrix::operations::Family::Media,
                     QStringLiteral("media"), QString(),
                     QStringLiteral("$file"), 0),
                 71ull);
        QSignalSpy failed(&client, &MatrixClient::mediaFailed);
        QSignalSpy ready(&client, &MatrixClient::mediaReady);

        deliver(client, genericOutcome(71, QStringLiteral("media"),
                                       QStringLiteral("panicked")));
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toULongLong(), 71ull);
        QCOMPARE(failed.at(0).at(1).toString(), QStringLiteral("$file"));
        QCOMPARE(failed.at(0).at(3).toString(), QStringLiteral("panicked"));

        deliver(client, QJsonObject{
                           { QStringLiteral("type"),
                             QStringLiteral("media_ready") },
                           { QStringLiteral("op_id"), 71 },
                           { QStringLiteral("key"), QStringLiteral("$file") },
                           { QStringLiteral("kind"), 0 },
                       });
        QTest::qWait(10);
        QCOMPARE(ready.count(), 0);
        QCOMPARE(failed.count(), 1);
    }

    void anExportPanicEndsTheWalkAndALateDoneCannotSucceedIt()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!r:example.org");
        QCOMPARE(client.admitOperationForTest(
                     72, matrix::operations::Family::Export,
                     QStringLiteral("export"), room),
                 72ull);
        QSignalSpy failed(&client, &MatrixClient::roomExportFailed);
        QSignalSpy page(&client, &MatrixClient::roomExportPage);

        deliver(client, genericOutcome(72, QStringLiteral("export"),
                                       QStringLiteral("panicked")));
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toULongLong(), 72ull);
        QCOMPARE(failed.at(0).at(1).toString(), room);

        deliver(client, QJsonObject{
                           { QStringLiteral("type"),
                             QStringLiteral("room_export_page") },
                           { QStringLiteral("op_id"), 72 },
                           { QStringLiteral("room_id"), room },
                           { QStringLiteral("rows"), QJsonArray() },
                           { QStringLiteral("done"), true },
                       });
        QTest::qWait(10);
        QCOMPARE(page.count(), 0);
        QCOMPARE(failed.count(), 1);
    }

    void aRetiredLifecycleDropsLateMediaAndExportTerminals()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     73, matrix::operations::Family::Media,
                     QStringLiteral("media"), QString(),
                     QStringLiteral("$file"), 0),
                 73ull);
        QCOMPARE(client.admitOperationForTest(
                     74, matrix::operations::Family::Export,
                     QStringLiteral("export"), QStringLiteral("!r:x")),
                 74ull);
        QSignalSpy failedMedia(&client, &MatrixClient::mediaFailed);
        QSignalSpy failedExport(&client, &MatrixClient::roomExportFailed);
        client.retireOperationsForTest();

        deliver(client, genericOutcome(73, QStringLiteral("media"),
                                       QStringLiteral("panicked")));
        deliver(client, genericOutcome(74, QStringLiteral("export"),
                                       QStringLiteral("panicked")));
        deliver(client, QJsonObject{
                           { QStringLiteral("type"),
                             QStringLiteral("media_failed") },
                           { QStringLiteral("op_id"), 73 },
                           { QStringLiteral("key"), QStringLiteral("$file") },
                           { QStringLiteral("kind"), 0 },
                           { QStringLiteral("category"),
                             QStringLiteral("network") },
                       });
        deliver(client, QJsonObject{
                           { QStringLiteral("type"),
                             QStringLiteral("room_export_failed") },
                           { QStringLiteral("op_id"), 74 },
                           { QStringLiteral("room_id"),
                             QStringLiteral("!r:x") },
                           { QStringLiteral("message"),
                             QStringLiteral("network") },
                       });
        QTest::qWait(10);
        QCOMPARE(failedMedia.count(), 0);
        QCOMPARE(failedExport.count(), 0);
    }

    void lateSuccessAfterIndeterminateSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     46, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 46ull);
        QVERIFY(client.markOperationIndeterminateForTest(46));
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    46, true));
        QCOMPARE(changed.count(), 1);
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    46, false));
        QCOMPARE(changed.count(), 1);
    }

    void retirementDropsPendingOwnershipAndRejectsLaterTerminals()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     47, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 47ull);
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);
        client.retireOperationsForTest();
        deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                    47, true));
        QCOMPARE(changed.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
        QCOMPARE(client.admitOperationForTest(
                     48, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 0ull);
    }

    void roomLeaveSuccessSettlesOnceAndDropsADuplicate()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!leave:example.org");
        QCOMPARE(client.admitOperationForTest(
                     61, matrix::operations::Family::Rooms,
                     QStringLiteral("room_leave"), room),
                 61ull);
        QSignalSpy left(&client, &MatrixClient::roomLeaveFinished);
        deliver(client, typedRoomResult(QStringLiteral("room_leave_result"),
                                        61, true, room));
        QCOMPARE(left.count(), 1);
        QCOMPARE(left.at(0).at(0).toULongLong(), 61ull);
        QCOMPARE(left.at(0).at(1).toString(), room);
        QCOMPARE(left.at(0).at(2).toBool(), true);

        deliver(client, typedRoomResult(QStringLiteral("room_leave_result"),
                                        61, true, room));
        QCOMPARE(left.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void roomJoinSuccessSettlesOnceAndDropsADuplicate()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!joined:example.org");
        QCOMPARE(client.admitOperationForTest(
                     65, matrix::operations::Family::Rooms,
                     QStringLiteral("room_join"), room),
                 65ull);
        QSignalSpy joined(&client, &MatrixClient::roomJoinFinished);
        deliver(client, typedRoomResult(QStringLiteral("room_join_result"),
                                        65, true, room));
        QCOMPARE(joined.count(), 1);
        QCOMPARE(joined.at(0).at(0).toULongLong(), 65ull);
        QCOMPARE(joined.at(0).at(1).toBool(), true);
        QCOMPARE(joined.at(0).at(2).toString(), room);

        deliver(client, typedRoomResult(QStringLiteral("room_join_result"),
                                        65, true, room));
        QCOMPARE(joined.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void roomKnockSuccessSettlesOnceAndDropsADuplicate()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!knocked:example.org");
        QCOMPARE(client.admitOperationForTest(
                     66, matrix::operations::Family::Rooms,
                     QStringLiteral("room_knock"), room),
                 66ull);
        QSignalSpy knocked(&client, &MatrixClient::roomKnockFinished);
        deliver(client, typedRoomResult(QStringLiteral("room_knock_result"),
                                        66, true, room));
        QCOMPARE(knocked.count(), 1);
        QCOMPARE(knocked.at(0).at(0).toULongLong(), 66ull);
        QCOMPARE(knocked.at(0).at(1).toBool(), true);
        QCOMPARE(knocked.at(0).at(2).toString(), room);

        deliver(client, typedRoomResult(QStringLiteral("room_knock_result"),
                                        66, true, room));
        QCOMPARE(knocked.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void knockCancelSuccessSettlesOnceAndDropsADuplicate()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!cancelled:example.org");
        QCOMPARE(client.admitOperationForTest(
                     67, matrix::operations::Family::Rooms,
                     QStringLiteral("knock_cancel"), room),
                 67ull);
        QSignalSpy cancelled(&client, &MatrixClient::knockCancelFinished);
        deliver(client, typedRoomResult(QStringLiteral("knock_cancel_result"),
                                        67, true, room));
        QCOMPARE(cancelled.count(), 1);
        QCOMPARE(cancelled.at(0).at(0).toULongLong(), 67ull);
        QCOMPARE(cancelled.at(0).at(1).toBool(), true);
        QCOMPARE(cancelled.at(0).at(2).toString(), room);

        deliver(client, typedRoomResult(QStringLiteral("knock_cancel_result"),
                                        67, true, room));
        QCOMPARE(cancelled.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void genericKnockFailuresReachTheirFamilyConsumer()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     68, matrix::operations::Family::Rooms,
                     QStringLiteral("room_knock")),
                 68ull);
        QCOMPARE(client.admitOperationForTest(
                     69, matrix::operations::Family::Rooms,
                     QStringLiteral("knock_cancel"),
                     QStringLiteral("!knocked:example.org")),
                 69ull);
        QSignalSpy knocked(&client, &MatrixClient::roomKnockFinished);
        QSignalSpy cancelled(&client, &MatrixClient::knockCancelFinished);
        deliver(client, genericOutcome(68, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("forbidden")));
        QCOMPARE(knocked.count(), 1);
        QCOMPARE(knocked.at(0).at(0).toULongLong(), 68ull);
        QCOMPARE(knocked.at(0).at(1).toBool(), false);
        QCOMPARE(knocked.at(0).at(3).toString(), QStringLiteral("forbidden"));

        deliver(client, genericOutcome(69, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(cancelled.count(), 1);
        QCOMPARE(cancelled.at(0).at(0).toULongLong(), 69ull);
        QCOMPARE(cancelled.at(0).at(1).toBool(), false);
        QCOMPARE(cancelled.at(0).at(2).toString(),
                 QStringLiteral("!knocked:example.org"));
        QCOMPARE(cancelled.at(0).at(3).toString(), QStringLiteral("network"));
    }

    void lateRoomKnockTerminalAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     70, matrix::operations::Family::Rooms,
                     QStringLiteral("room_knock"),
                     QStringLiteral("!knocked:example.org")),
                 70ull);
        QSignalSpy knocked(&client, &MatrixClient::roomKnockFinished);
        client.retireOperationsForTest();
        deliver(client, typedRoomResult(QStringLiteral("room_knock_result"),
                                        70, true,
                                        QStringLiteral("!knocked:example.org")));
        QCOMPARE(knocked.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }

    void lateRoomJoinTerminalAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     62, matrix::operations::Family::Rooms,
                     QStringLiteral("room_join"),
                     QStringLiteral("!joined:example.org")),
                 62ull);
        QSignalSpy joined(&client, &MatrixClient::roomJoinFinished);
        client.retireOperationsForTest();
        deliver(client, typedRoomResult(QStringLiteral("room_join_result"),
                                        62, true,
                                        QStringLiteral("!joined:example.org")));
        QCOMPARE(joined.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }

    void inviteProgressDoesNotCompleteTheBatchAndDoneSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!invite:example.org");
        QCOMPARE(client.admitOperationForTest(
                     63, matrix::operations::Family::Rooms,
                     QStringLiteral("invite"), room),
                 63ull);
        QSignalSpy one(&client, &MatrixClient::inviteUserFinished);
        QSignalSpy batch(&client, &MatrixClient::inviteBatchFinished);

        deliver(client, typedRoomResult(QStringLiteral("room_invite_result"),
                                        63, true, room,
                                        QStringLiteral("@bob:example.org")));
        QCOMPARE(one.count(), 1);
        QCOMPARE(batch.count(), 0);

        QJsonObject done = typedRoomResult(QStringLiteral("room_invite_done"),
                                           63, true, room);
        done.insert(QStringLiteral("ok_count"), 1);
        done.insert(QStringLiteral("fail_count"), 0);
        deliver(client, done);
        QCOMPARE(batch.count(), 1);
        QCOMPARE(batch.at(0).at(0).toULongLong(), 63ull);
        QCOMPARE(batch.at(0).at(2).toInt(), 1);
        QCOMPARE(batch.at(0).at(3).toInt(), 0);

        deliver(client, typedRoomResult(QStringLiteral("room_invite_result"),
                                        63, true, room,
                                        QStringLiteral("@late:example.org")));
        QCOMPARE(one.count(), 1);
        deliver(client, done);
        QCOMPARE(batch.count(), 1);
    }

    void inviteGenericFailureBeforeAnyUserResultIsOneBatch()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!invite:example.org");
        QCOMPARE(client.admitOperationForTest(
                     66, matrix::operations::Family::Rooms,
                     QStringLiteral("invite"), room),
                 66ull);
        QSignalSpy one(&client, &MatrixClient::inviteUserFinished);
        QSignalSpy batch(&client, &MatrixClient::inviteBatchFinished);

        deliver(client, genericOutcome(66, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(batch.count(), 1);
        QCOMPARE(batch.at(0).at(0).toULongLong(), 66ull);
        QCOMPARE(batch.at(0).at(1).toString(), room);
        QCOMPARE(batch.at(0).at(2).toInt(), -1);
        QCOMPARE(batch.at(0).at(3).toInt(), -1);
        QCOMPARE(one.count(), 0);

        deliver(client, typedRoomResult(QStringLiteral("room_invite_result"),
                                        66, true, room,
                                        QStringLiteral("@late:example.org")));
        QJsonObject done = typedRoomResult(QStringLiteral("room_invite_done"),
                                           66, true, room);
        done.insert(QStringLiteral("ok_count"), 1);
        done.insert(QStringLiteral("fail_count"), 0);
        deliver(client, done);
        QCOMPARE(one.count(), 0);
        QCOMPARE(batch.count(), 1);
    }

    void inviteGenericFailureAfterOneSuccessKeepsThatResult()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!invite:example.org");
        QCOMPARE(client.admitOperationForTest(
                     67, matrix::operations::Family::Rooms,
                     QStringLiteral("invite"), room),
                 67ull);
        QSignalSpy one(&client, &MatrixClient::inviteUserFinished);
        QSignalSpy batch(&client, &MatrixClient::inviteBatchFinished);

        deliver(client, typedRoomResult(QStringLiteral("room_invite_result"),
                                        67, true, room,
                                        QStringLiteral("@ok:example.org")));
        QCOMPARE(one.count(), 1);
        QCOMPARE(batch.count(), 0);

        deliver(client, genericOutcome(67, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QCOMPARE(one.count(), 1);
        QCOMPARE(batch.count(), 1);
        QCOMPARE(batch.at(0).at(2).toInt(), -1);
        QCOMPARE(batch.at(0).at(3).toInt(), -1);
    }

    void lateInviteTypedResultsAfterFinalAreDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!invite:example.org");
        QCOMPARE(client.admitOperationForTest(
                     68, matrix::operations::Family::Rooms,
                     QStringLiteral("invite"), room),
                 68ull);
        QSignalSpy one(&client, &MatrixClient::inviteUserFinished);
        QSignalSpy batch(&client, &MatrixClient::inviteBatchFinished);
        QJsonObject done = typedRoomResult(QStringLiteral("room_invite_done"),
                                           68, true, room);
        done.insert(QStringLiteral("ok_count"), 1);
        done.insert(QStringLiteral("fail_count"), 0);
        deliver(client, done);
        QCOMPARE(batch.count(), 1);

        deliver(client, typedRoomResult(QStringLiteral("room_invite_result"),
                                        68, true, room,
                                        QStringLiteral("@late:example.org")));
        deliver(client, done);
        QCOMPARE(one.count(), 0);
        QCOMPARE(batch.count(), 1);
    }

    void genericRoomFailureReachesTheFamilyConsumer()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     64, matrix::operations::Family::Rooms,
                     QStringLiteral("dm_create")),
                 64ull);
        QSignalSpy created(&client, &MatrixClient::dmCreateFinished);
        deliver(client, genericOutcome(64, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(created.count(), 1);
        QCOMPARE(created.at(0).at(0).toULongLong(), 64ull);
        QCOMPARE(created.at(0).at(1).toBool(), false);
        QCOMPARE(created.at(0).at(3).toString(), QStringLiteral("network"));

        deliver(client, typedRoomResult(QStringLiteral("dm_create_result"),
                                        64, true,
                                        QStringLiteral("!dm:example.org")));
        QCOMPARE(created.count(), 1);
    }

    void joinOrderSettlesOnlyTheMatchingRoomAndReportsFailure()
    {
        using matrix::operations::Family;
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!roster:example.org");
        const QString kind = QStringLiteral("room_members_by_join");
        QCOMPARE(client.admitOperationForTest(801, Family::Rooms, kind, room), 801ull);
        QSignalSpy answers(&client, &MatrixClient::roomMembersByJoinReceived);
        auto event = typedRoomResult(kind, 801, true, QStringLiteral("!other:example.org"));
        event.insert(QStringLiteral("total"), 501);
        event.insert(QStringLiteral("members"), QJsonArray{QJsonObject{
            { QStringLiteral("user_id"), QStringLiteral("@alice:example.org") },
            { QStringLiteral("joined_at_ms"), 1000 },
            { QStringLiteral("joined_exact"), true },
        }});
        deliver(client, event);
        QCOMPARE(answers.count(), 0);
        event.insert(QStringLiteral("room_id"), room);
        deliver(client, event);
        deliver(client, event);
        QCOMPARE(answers.count(), 1);
        const QVariantMap result = answers.first().at(2).toMap();
        QCOMPARE(result.value(QStringLiteral("total")).toInt(), 501);
        const QVariantMap first = result.value(QStringLiteral("members")).toList().first().toMap();
        QCOMPARE(first.value(QStringLiteral("joinedAtMs")).toLongLong(), 1000);
        QVERIFY(first.value(QStringLiteral("joinedExact")).toBool());

        QCOMPARE(client.admitOperationForTest(802, Family::Rooms, kind, room), 802ull);
        deliver(client, genericOutcome(802, QStringLiteral("rooms"), QStringLiteral("panicked")));
        QCOMPARE(answers.count(), 2);
        QVERIFY(!answers.last().at(2).toMap().value(QStringLiteral("ok")).toBool());
    }

    void inviteWithdrawalProgressAndResultsFollowTheLedger()
    {
        using matrix::operations::Family;
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!roster:example.org");
        const QString kind = QStringLiteral("invite_withdraw");
        const QString alice = QStringLiteral("@alice:example.org");
        QCOMPARE(client.admitOperationForTest(811, Family::Rooms, kind, room), 811ull);
        QSignalSpy progress(&client, &MatrixClient::inviteWithdrawProgress);
        QSignalSpy finished(&client, &MatrixClient::inviteWithdrawFinished);
        auto update = typedRoomResult(QStringLiteral("invite_withdraw_progress"), 811, true,
                                      QStringLiteral("!other:example.org"));
        update.insert(QStringLiteral("done"), 1);
        update.insert(QStringLiteral("total"), 2);
        deliver(client, update);
        QCOMPARE(progress.count(), 0);
        update.insert(QStringLiteral("room_id"), room);
        deliver(client, update);
        QCOMPARE(progress.count(), 1);
        QCOMPARE(progress.first().at(2).toInt(), 1);

        auto result = typedRoomResult(QStringLiteral("invite_withdraw_result"), 811, true, room);
        result.insert(QStringLiteral("failed"), QJsonArray{QJsonObject{
            { QStringLiteral("user_id"), alice },
            { QStringLiteral("category"), QStringLiteral("forbidden") },
        }});
        result.insert(QStringLiteral("uncertain"), QJsonArray{ QStringLiteral("@bob:example.org") });
        result.insert(QStringLiteral("untried"), QJsonArray{ QStringLiteral("@carol:example.org") });
        result.insert(QStringLiteral("stopped"), true);
        deliver(client, result);
        deliver(client, result);
        deliver(client, update);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(progress.count(), 1);
        QCOMPARE(finished.first().at(2).toMap().value(QStringLiteral("failed")).toStringList(),
                 QStringList{alice});
        QVERIFY(finished.first().at(2).toMap().value(QStringLiteral("stopped")).toBool());
        QCOMPARE(finished.first().at(2).toMap().value(QStringLiteral("uncertain")).toStringList(),
                 QStringList{ QStringLiteral("@bob:example.org") });
        QCOMPARE(finished.first().at(2).toMap().value(QStringLiteral("untried")).toStringList(),
                 QStringList{ QStringLiteral("@carol:example.org") });

        QCOMPARE(client.admitOperationForTest(812, Family::Rooms, kind, room), 812ull);
        deliver(client, genericOutcome(812, QStringLiteral("rooms"), QStringLiteral("panicked")));
        result.insert(QStringLiteral("op_id"), 812);
        deliver(client, result);
        QCOMPARE(finished.count(), 2);
        QVERIFY(finished.last().at(2).toMap().value(QStringLiteral("unknown")).toBool());
    }

    void roomMutationsRefuseWithoutAHandle()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.createDirectChat(QStringLiteral("@bob:example.org")),
                 0ull);
        QCOMPARE(client.createRoom(QVariantMap{}), 0ull);
        QCOMPARE(client.inviteUsers(QStringLiteral("!room:example.org"),
                                    { QStringLiteral("@bob:example.org") }),
                 0ull);
        QCOMPARE(client.leaveRoom(QStringLiteral("!room:example.org")), 0ull);
        QCOMPARE(client.joinRoomByIdOrAlias(QStringLiteral("!room:example.org"),
                                            {}),
                 0ull);
        QCOMPARE(client.knockRoom(QStringLiteral("!room:example.org"), {},
                                  QString()),
                 0ull);
        QCOMPARE(client.cancelKnock(QStringLiteral("!room:example.org")),
                 0ull);
    }

    void opIdReusedInANewBridgeIsAcceptedAgain()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy changed(&client, &MatrixClient::ownDisplayNameChanged);
        QCOMPARE(client.admitOperationForTest(
                     49, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 49ull);
        deliver(client, genericOutcome(49, QStringLiteral("identity"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(changed.count(), 1);

        const quint64 retiredGeneration = client.m_lifecycle.activeGeneration();
        client.retireOperationsBridgeForTest();
        client.m_lifecycle.beginSession();
        QCOMPARE(client.admitOperationForTest(
                     49, matrix::operations::Family::Identity,
                     QStringLiteral("display_name")),
                 49ull);
        client.handleRustEvent(typedResult(QStringLiteral("own_display_name_result"), 49, true),
                               retiredGeneration);
        QCOMPARE(changed.count(), 1);
        deliver(client, genericOutcome(49, QStringLiteral("identity"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(changed.count(), 2);
    }

    void refusedSessionReadsReturnZeroWithoutASecondFailure()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QTemporaryDir store;
        QVERIFY(store.isValid());
        client.m_rustHandle = mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        client.m_lifecycle.beginSession();

        QSignalSpy source(&client, &MatrixClient::eventSourceReceived);
        QSignalSpy timestamp(&client, &MatrixClient::eventAtTimestampReceived);
        QSignalSpy profile(&client, &MatrixClient::roomProfileResult);
        QSignalSpy media(&client, &MatrixClient::mediaHistoryFailed);
        QSignalSpy widgets(&client, &MatrixClient::roomWidgetsReceived);
        QSignalSpy bridges(&client, &MatrixClient::roomBridgesReceived);
        QSignalSpy backup(&client, &MatrixClient::backupProgress);
        QSignalSpy errors(&client, &MatrixClient::errorOccurred);
        const QString room = QStringLiteral("!room:example.org");

        QCOMPARE(client.requestEventSource(room, QStringLiteral("$event")), 0ull);
        QCOMPARE(source.count(), 0);
        QTRY_COMPARE(source.count(), 1);
        QCOMPARE(source.at(0).at(0).toString(), room);
        QCOMPARE(source.at(0).at(1).toString(), QStringLiteral("$event"));
        QCOMPARE(source.at(0).at(2).toBool(), false);
        QCOMPARE(source.at(0).at(4).toMap()
                     .value(QStringLiteral("opId")).toULongLong(), 0ull);

        QCOMPARE(client.eventAtTimestamp(room, 1), 0ull);
        QCOMPARE(client.setRoomDisplayName(room, QStringLiteral("Name")), 0ull);
        QCOMPARE(client.setRoomMemberAvatar(
                     room, QStringLiteral("mxc://example.org/avatar")), 0ull);
        QCOMPARE(client.requestMediaHistoryPage(room, 10, false), 0ull);
        QCOMPARE(client.roomWidgets(room, QStringLiteral("light"),
                                    QStringLiteral("en")), 0ull);
        QCOMPARE(client.roomBridges(room, false), 0ull);
        QCOMPARE(client.requestBackupProgress(), 0ull);

        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(source.count(), 1);
        QCOMPARE(errors.count(), 0);
        QCOMPARE(timestamp.count(), 0);
        QCOMPARE(profile.count(), 0);
        QCOMPARE(media.count(), 0);
        QCOMPARE(widgets.count(), 0);
        QCOMPARE(bridges.count(), 0);
        QCOMPARE(backup.count(), 0);

        QCOMPARE(client.requestEventSource(room, QStringLiteral("$stale")), 0ull);
        client.m_lifecycle.invalidate();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QCOMPARE(source.count(), 1);
    }

    void refusedIndexReadsReturnZeroWithoutPendingLedger()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QTemporaryDir store;
        QVERIFY(store.isValid());
        QVERIFY(createHandle(client, store.path()));
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });

        QVERIFY(QDir(store.path()).removeRecursively());
        QFile blocker(store.path());
        QVERIFY(blocker.open(QIODevice::WriteOnly));
        QCOMPARE(blocker.write("x"), qint64(1));
        blocker.close();

        QSignalSpy search(&client, &MatrixClient::localSearchFinished);
        QSignalSpy stats(&client, &MatrixClient::searchIndexStatsReceived);
        QCOMPARE(client.localSearch(QStringLiteral("needle"), QString(), 10, 0), 0ull);
        QCOMPARE(client.searchIndexStats(), 0ull);
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(search.count(), 0);
        QCOMPARE(stats.count(), 0);
    }

    void realSearchIndexStatusReachesModelAndSettlesLedger()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QTemporaryDir store;
        QVERIFY(store.isValid());
        QVERIFY(createHandle(client, store.path()));
        const auto cleanup = qScopeGuard([&] {
            client.releaseRustHandle();
            QVERIFY(RustSdkMatrixClient::waitForRustRetirement(
                RustSdkMatrixClient::kStoreCloseBudgetMs));
        });
        // The previous plaintext projection is only classified here; without
        // an SDK source it must not be opened or converted.
        QFile oldIndex(store.filePath(QStringLiteral("lightning-search.sqlite3")));
        QVERIFY(oldIndex.open(QIODevice::WriteOnly));
        QCOMPARE(oldIndex.write("SQLite format 3\0", 16), qint64(16));
        oldIndex.close();
        const QByteArray key(32, 'k');
        QVERIFY(takeRust(mx_rust_set_search_store_key(client.m_rustHandle,
            reinterpret_cast<const unsigned char *>(key.constData()), 32, 1)).isEmpty());
        MessageSearchController model;
        model.setClient(&client);
        QSignalSpy status(&client, &MatrixClient::searchIndexStatusReceived);
        model.refreshIndexStats();
        QCOMPARE(client.m_operations.pending(), 1);
        const auto drainState = [&] {
            client.pollRustEvents();
            return model.indexRebuildState();
        };
        QTRY_COMPARE_WITH_TIMEOUT(drainState(), QStringLiteral("pending_source"), 5000);
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(status.count(), 1);
        QVERIFY(oldIndex.open(QIODevice::ReadOnly));
        QCOMPARE(oldIndex.readAll(), QByteArray("SQLite format 3\0", 16));
        oldIndex.close();

        // Exercise the real event decoder and ledger with the wire event from
        // a running worker (the Rust tests cover actual production emission).
        quint64 admitted = 0;
        client.m_operationStartForTest = [&admitted](quint64 op) {
            admitted = op;
            return QString();
        };
        model.refreshIndexStats();
        QVERIFY(admitted != 0);
        const quint64 retiredGeneration = client.m_handleGeneration;
        QJsonObject progress = typedResult(QStringLiteral("search_index_rebuild_progress"), admitted, false);
        progress.insert(QStringLiteral("kind"), QStringLiteral("index_stats"));
        progress.insert(QStringLiteral("rebuild"), QStringLiteral("rebuilding"));
        progress.insert(QStringLiteral("lifecycle"), 1);
        client.handleRustEvent(progress, retiredGeneration);
        QCOMPARE(model.indexRebuildState(), QStringLiteral("rebuilding"));
        QCOMPARE(client.m_operations.pending(), 1);
        QJsonObject failed = typedResult(QStringLiteral("search_index_stats"), admitted, false);
        failed.insert(QStringLiteral("rebuild"), QStringLiteral("failed"));
        failed.insert(QStringLiteral("category"), QStringLiteral("index_unavailable"));
        client.handleRustEvent(failed, retiredGeneration);
        QCOMPARE(model.indexRebuildState(), QStringLiteral("failed"));
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(status.count(), 3);
        client.handleRustEvent(progress, retiredGeneration);
        client.handleRustEvent(failed, retiredGeneration);
        QCOMPARE(status.count(), 3);

        model.refreshIndexStats();
        QJsonObject ready = typedResult(QStringLiteral("search_index_stats"), admitted, true);
        ready.insert(QStringLiteral("rebuild"), QStringLiteral("ready"));
        ready.insert(QStringLiteral("messages"), 42);
        ready.insert(QStringLiteral("rooms"), 3);
        client.handleRustEvent(ready, retiredGeneration);
        QCOMPARE(model.indexRebuildState(), QStringLiteral("ready"));
        QCOMPARE(model.indexedMessages(), qint64(42));
        QCOMPARE(model.indexedRooms(), qint64(3));
        QCOMPARE(status.count(), 4);
        model.refreshIndexStats();
        client.handleRustEvent(genericOutcome(admitted, QStringLiteral("search"),
            QStringLiteral("panicked")), retiredGeneration);
        QCOMPARE(model.indexRebuildState(), QStringLiteral("failed"));
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(status.count(), 5);

        // The same C++ object can adopt a new handle; neither its ledger nor
        // the model may accept progress from the retired generation.
        model.refreshIndexStats();
        progress.insert(QStringLiteral("op_id"), double(admitted));
        client.releaseRustHandle();
        QVERIFY(RustSdkMatrixClient::waitForRustRetirement(
            RustSdkMatrixClient::kStoreCloseBudgetMs));
        model.setClient(nullptr);
        model.setClient(&client);
        QVERIFY(createHandle(client, store.path()));
        model.refreshIndexStats();
        client.handleRustEvent(progress, retiredGeneration);
        QCOMPARE(model.indexRebuildState(), QStringLiteral("unknown"));
        QCOMPARE(status.count(), 5);
        QCOMPARE(client.m_operations.pending(), 1);
        ready.insert(QStringLiteral("op_id"), double(admitted));
        client.handleRustEvent(ready, client.m_handleGeneration);
        QCOMPARE(model.indexRebuildState(), QStringLiteral("ready"));
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(status.count(), 6);
    }

    void freshProtectedAccountCreatesSearchSecretAndKeyedIndex()
    {
        SettingsManager settings;
        SecureMemorySecrets secrets;
        settings.setSecretStore(&secrets);
        RustSdkMatrixClient client(&settings);
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = QDir(root.path()).filePath(
            QStringLiteral("acct/matrix-rust-sdk-store"));
        QVERIFY(createHandle(client, path));
        const auto cleanup = qScopeGuard([&] {
            client.releaseRustHandle();
            QVERIFY(RustSdkMatrixClient::waitForRustRetirement(
                RustSdkMatrixClient::kStoreCloseBudgetMs));
        });
        matrix::app_data::AccountIdentity identity;
        QVERIFY(matrix::app_data::resolveAccountIdentity(
            QStringLiteral("https://example.org"),
            QStringLiteral("@rokas:example.org"), &identity));
        const QString slug = identity.effectiveStoreSlug();
        const QString owner = identity.userId;
        client.m_openingIdentity = identity;
        client.m_storeProtectionRequested = true;
        client.applyStoreProtection(slug);
        client.applySearchStoreKey(slug, path);
        namespace stk = matrix::store_key;
        const stk::AccountBinding binding{ slug, owner };
        QVERIFY(stk::read(&secrets, binding, stk::StoreKeyKind::Search).state
                == stk::ResolutionState::Present);
        QSignalSpy stats(&client, &MatrixClient::searchIndexStatsReceived);
        QVERIFY(client.searchIndexStats() != 0);
        QElapsedTimer wait;
        wait.start();
        while (stats.count() == 0 && wait.elapsed() < 10000) {
            client.pollRustEvents();
            QTest::qWait(10);
        }
        QCOMPARE(stats.count(), 1);
        QFile index(QDir(path).filePath(QStringLiteral("lightning-search.sqlite3")));
        QVERIFY(index.exists());
        QVERIFY(index.open(QIODevice::ReadOnly));
        const QByteArray head = index.read(16);
        QCOMPARE(head.size(), qint64(16));
        QVERIFY(head != QByteArray("SQLite format 3\0", 16));
    }

    void divergentSignInAdoptsItsStoreKeysToTheCanonicalAccount()
    {
        namespace stk = matrix::store_key;
        SettingsManager settings;
        SecureMemorySecrets secrets;
        settings.setSecretStore(&secrets);
        QTemporaryDir root;
        QVERIFY(root.isValid());

        matrix::app_data::AccountIdentity typed;
        QVERIFY(matrix::app_data::resolveAccountIdentity(
            QStringLiteral("http://127.0.0.1:18008"),
            QStringLiteral("mod"), &typed));
        const QString canonicalUser = QStringLiteral("@mod:gui.pilot");
        const QString slug = typed.effectiveStoreSlug();
        const stk::AccountBinding typedBinding{ slug, typed.userId };
        const stk::AccountBinding canonicalBinding{ slug, canonicalUser };
        const stk::StoreKeyKind kinds[] = {
            stk::StoreKeyKind::State, stk::StoreKeyKind::EventCache,
            stk::StoreKeyKind::Crypto, stk::StoreKeyKind::Search,
        };
        const QString path = QDir(root.path()).filePath(
            slug + QStringLiteral("/matrix-rust-sdk-store"));

        QHash<QString, QByteArray> created;
        {
            RustSdkMatrixClient client(&settings);
            QVERIFY(createHandle(client, path));
            client.m_storePath = path;
            client.m_openingIdentity = typed;
            client.m_storeProtectionRequested = true;
            client.applyStoreProtection(slug);
            client.applySearchStoreKey(slug, path);
            for (const stk::StoreKeyKind kind : kinds) {
                const stk::Resolution made =
                    stk::read(&secrets, typedBinding, kind);
                QCOMPARE(made.state, stk::ResolutionState::Present);
                created.insert(QLatin1String(stk::secretName(kind)), made.key);
                QCOMPARE(stk::read(&secrets, canonicalBinding, kind).state,
                         stk::ResolutionState::AbsentConfirmed);
            }

            deliver(client, QJsonObject{
                { QStringLiteral("type"), QStringLiteral("login_ok") },
                { QStringLiteral("homeserver"),
                  QStringLiteral("http://127.0.0.1:18008") },
                { QStringLiteral("user_id"), canonicalUser },
                { QStringLiteral("device_id"), QStringLiteral("DEV1") },
                { QStringLiteral("access_token"), QStringLiteral("tok-mod") },
            });
            QCOMPARE(client.currentUserId(), canonicalUser);
            client.releaseRustHandle();
            QVERIFY(RustSdkMatrixClient::waitForRustRetirement(
                RustSdkMatrixClient::kStoreCloseBudgetMs));
        }

        for (const stk::StoreKeyKind kind : kinds) {
            const QString name = QLatin1String(stk::secretName(kind));
            const stk::Resolution adopted =
                stk::read(&secrets, canonicalBinding, kind);
            QCOMPARE(adopted.state, stk::ResolutionState::Present);
            QCOMPARE(adopted.key, created.value(name));
            QCOMPARE(stk::read(&secrets, typedBinding, kind).state,
                     stk::ResolutionState::AbsentConfirmed);
        }

        RustSdkMatrixClient restarted(&settings);
        QVERIFY(createHandle(restarted, path));
        const auto cleanup = qScopeGuard([&] {
            restarted.releaseRustHandle();
            QVERIFY(RustSdkMatrixClient::waitForRustRetirement(
                RustSdkMatrixClient::kStoreCloseBudgetMs));
        });
        matrix::app_data::AccountIdentity saved;
        QVERIFY(settings.resolveSavedIdentity(canonicalUser, &saved));
        QCOMPARE(saved.effectiveStoreSlug(), slug);
        restarted.m_openingIdentity = saved;
        restarted.m_storeProtectionRequested = true;
        restarted.applyStoreProtection(slug);
        restarted.applySearchStoreKey(slug, path);
        for (const stk::StoreKeyKind kind : kinds) {
            const QString name = QLatin1String(stk::secretName(kind));
            const stk::Resolution reread =
                stk::read(&secrets, canonicalBinding, kind);
            QCOMPARE(reread.state, stk::ResolutionState::Present);
            QCOMPARE(reread.key, created.value(name));
        }
    }

    void brickedProtectedAccountIsHealedByTheRestorePathAlone()
    {
        namespace stk = matrix::store_key;
        SettingsManager settings;
        SecureMemorySecrets secrets;
        settings.setSecretStore(&secrets);
        QTemporaryDir root;
        QVERIFY(root.isValid());

        matrix::app_data::AccountIdentity typed;
        QVERIFY(matrix::app_data::resolveAccountIdentity(
            QStringLiteral("http://127.0.0.1:18008"),
            QStringLiteral("mod"), &typed));
        const QString canonicalUser = QStringLiteral("@mod:gui.pilot");
        const QString slug = typed.effectiveStoreSlug();
        const stk::AccountBinding typedBinding{ slug, typed.userId };
        const stk::AccountBinding canonicalBinding{ slug, canonicalUser };
        const stk::StoreKeyKind kinds[] = {
            stk::StoreKeyKind::State, stk::StoreKeyKind::EventCache,
            stk::StoreKeyKind::Crypto, stk::StoreKeyKind::Search,
        };
        const QString path = QDir(root.path()).filePath(
            slug + QStringLiteral("/matrix-rust-sdk-store"));

        QHash<QString, QByteArray> created;
        {
            RustSdkMatrixClient client(&settings);
            QVERIFY(createHandle(client, path));
            client.m_storePath = path;
            client.m_openingIdentity = typed;
            client.m_storeProtectionRequested = true;
            client.applyStoreProtection(slug);
            client.applySearchStoreKey(slug, path);
            for (const stk::StoreKeyKind kind : kinds) {
                const stk::Resolution made =
                    stk::read(&secrets, typedBinding, kind);
                QCOMPARE(made.state, stk::ResolutionState::Present);
                created.insert(QLatin1String(stk::secretName(kind)), made.key);
                QCOMPARE(stk::read(&secrets, canonicalBinding, kind).state,
                         stk::ResolutionState::AbsentConfirmed);
            }
            // Build the SDK client directly through the FFI so the Rust side
            // opens the keyed stores and persists the protection marker,
            // without the C++ login-ok handler adopting the keys: this is
            // the exact pre-fix state a bricked profile is in.
            const QByteArray hs =
                QStringLiteral("http://127.0.0.1:18008").toUtf8();
            const QByteArray user = canonicalUser.toUtf8();
            const QByteArray device = QByteArrayLiteral("DEV1");
            const QByteArray token = QByteArrayLiteral("tok-mod");
            takeRust(mx_rust_restore(client.m_rustHandle, hs.constData(),
                                     user.constData(), device.constData(),
                                     token.constData(), ""));
            const QString marker = QDir(path).filePath(
                QStringLiteral("lightning-store-protection.json"));
            QElapsedTimer wait;
            wait.start();
            while (!QFileInfo::exists(marker) && wait.elapsed() < 15000)
                QTest::qWait(25);
            QVERIFY2(QFileInfo::exists(marker),
                     "the fresh build never persisted the protection marker");
            QVERIFY(settings.saveSession(
                QStringLiteral("http://127.0.0.1:18008"), canonicalUser,
                QStringLiteral("DEV1"), QStringLiteral("tok-mod")));
            settings.setStoreSlugFor(canonicalUser, slug);
            client.releaseRustHandle();
            QVERIFY(RustSdkMatrixClient::waitForRustRetirement(
                RustSdkMatrixClient::kStoreCloseBudgetMs));
        }

        for (const stk::StoreKeyKind kind : kinds) {
            QCOMPARE(stk::read(&secrets, typedBinding, kind).state,
                     stk::ResolutionState::Present);
            QCOMPARE(stk::read(&secrets, canonicalBinding, kind).state,
                     stk::ResolutionState::AbsentConfirmed);
        }

        RustSdkMatrixClient restarted(&settings);
        QVERIFY(createHandle(restarted, path));
        const auto cleanup = qScopeGuard([&] {
            restarted.releaseRustHandle();
            QVERIFY(RustSdkMatrixClient::waitForRustRetirement(
                RustSdkMatrixClient::kStoreCloseBudgetMs));
        });
        matrix::app_data::AccountIdentity saved;
        QVERIFY(settings.resolveSavedIdentity(canonicalUser, &saved));
        QCOMPARE(saved.effectiveStoreSlug(), slug);
        restarted.m_openingIdentity = saved;
        restarted.m_storeProtectionRequested = true;
        restarted.applyStoreProtection(slug);
        QCOMPARE(takeRust(mx_rust_store_protection_plan(
                     restarted.m_rustHandle)),
                 QStringLiteral("protected"));
        restarted.applySearchStoreKey(slug, path);
        for (const stk::StoreKeyKind kind : kinds) {
            const QString name = QLatin1String(stk::secretName(kind));
            const stk::Resolution adopted =
                stk::read(&secrets, canonicalBinding, kind);
            QCOMPARE(adopted.state, stk::ResolutionState::Present);
            QCOMPARE(adopted.key, created.value(name));
            QCOMPARE(stk::read(&secrets, typedBinding, kind).state,
                     stk::ResolutionState::AbsentConfirmed);
        }
    }

    void refusedIndexControlsReturnZeroAfterTeardown()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QTemporaryDir store;
        QVERIFY(store.isValid());
        client.m_rustHandle = mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });

        takeRust(mx_rust_shutdown_tasks(client.m_rustHandle));
        QSignalSpy progress(&client, &MatrixClient::searchIndexAllProgress);
        QCOMPARE(client.pauseIndexAll(), 0ull);
        QCOMPARE(client.cancelIndexAll(), 0ull);
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(progress.count(), 0);
    }

    void refusedIndexStatusReturnsZeroWhenDeliveryIsFull()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QTemporaryDir store;
        QVERIFY(store.isValid());
        QVERIFY(createHandle(client, store.path()));
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });

        for (quint64 op = 1; op <= 512; ++op)
            takeRust(mx_rust_search_index_stats(client.m_rustHandle, op));
        client.m_opCounter = 512;
        QSignalSpy progress(&client, &MatrixClient::searchIndexAllProgress);
        QCOMPARE(client.requestIndexAllStatus(), 0ull);
        QCOMPARE(client.searchIndexStats(), 0ull);
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(progress.count(), 0);
    }

    void profileDirectoryTypedTerminalsSettleOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);

        QSignalSpy search(&client, &MatrixClient::userSearchFinished);
        QCOMPARE(client.admitOperationForTest(
                     50, matrix::operations::Family::Search,
                     QStringLiteral("user_search")),
                 50ull);
        QJsonObject searchEvent = typedResult(
            QStringLiteral("user_search_result"), 50, true);
        searchEvent.insert(QStringLiteral("limited"), false);
        searchEvent.insert(
            QStringLiteral("results"),
            QJsonArray{ QJsonObject{
                { QStringLiteral("user_id"), QStringLiteral("@test:example.me") },
                { QStringLiteral("display_name"), QStringLiteral("Test") },
                { QStringLiteral("avatar_url"), QString() },
            } });
        deliver(client, searchEvent);
        QCOMPARE(search.count(), 1);
        QCOMPARE(search.at(0).at(0).toULongLong(), 50ull);
        QCOMPARE(search.at(0).at(1).toBool(), true);
        QCOMPARE(search.at(0).at(2).toList().size(), 1);
        deliver(client, searchEvent);
        QCOMPARE(search.count(), 1);

        QSignalSpy profile(&client, &MatrixClient::userProfileFinished);
        QCOMPARE(client.admitOperationForTest(
                     51, matrix::operations::Family::Rooms,
                     QStringLiteral("user_profile"),
                     QStringLiteral("@bob:example.org")),
                 51ull);
        QJsonObject profileEvent = typedResult(
            QStringLiteral("user_profile_result"), 51, true);
        profileEvent.insert(QStringLiteral("user_id"),
                            QStringLiteral("@bob:example.org"));
        profileEvent.insert(QStringLiteral("display_name"),
                            QStringLiteral("Bob"));
        profileEvent.insert(QStringLiteral("avatar_url"), QString());
        deliver(client, profileEvent);
        QCOMPARE(profile.count(), 1);
        QCOMPARE(profile.at(0).at(0).toULongLong(), 51ull);
        QCOMPARE(profile.at(0).at(1).toBool(), true);
        QCOMPARE(profile.at(0).at(2).toString(),
                 QStringLiteral("@bob:example.org"));
        deliver(client, profileEvent);
        QCOMPARE(profile.count(), 1);

        QSignalSpy mutual(&client, &MatrixClient::mutualRoomsReceived);
        QCOMPARE(client.admitOperationForTest(
                     52, matrix::operations::Family::Rooms,
                     QStringLiteral("mutual_rooms"),
                     QStringLiteral("@bob:example.org")),
                 52ull);
        QJsonObject mutualEvent = typedResult(
            QStringLiteral("mutual_rooms_result"), 52, true);
        mutualEvent.remove(QStringLiteral("ok"));
        mutualEvent.insert(QStringLiteral("user_id"),
                           QStringLiteral("@bob:example.org"));
        mutualEvent.insert(QStringLiteral("complete"), true);
        mutualEvent.insert(
            QStringLiteral("rooms"),
            QJsonArray{ QJsonObject{
                { QStringLiteral("room_id"), QStringLiteral("!shared:example.org") },
                { QStringLiteral("name"), QStringLiteral("Shared") },
                { QStringLiteral("avatar_url"), QString() },
                { QStringLiteral("is_direct"), false },
            } });
        deliver(client, mutualEvent);
        QCOMPARE(mutual.count(), 1);
        QCOMPARE(mutual.at(0).at(0).toULongLong(), 52ull);
        QCOMPARE(mutual.at(0).at(1).toString(),
                 QStringLiteral("@bob:example.org"));
        QCOMPARE(mutual.at(0).at(2).toList().size(), 1);
        deliver(client, mutualEvent);
        QCOMPARE(mutual.count(), 1);

        QSignalSpy joinDate(&client, &MatrixClient::memberJoinDateReceived);
        QCOMPARE(client.admitOperationForTest(
                     53, matrix::operations::Family::Rooms,
                     QStringLiteral("member_join_date:@bob:example.org"),
                     QStringLiteral("!room:example.org")),
                 53ull);
        QJsonObject joinEvent = typedResult(
            QStringLiteral("member_join_date_result"), 53, true);
        joinEvent.remove(QStringLiteral("ok"));
        joinEvent.insert(QStringLiteral("room_id"),
                         QStringLiteral("!room:example.org"));
        joinEvent.insert(QStringLiteral("user_id"),
                         QStringLiteral("@bob:example.org"));
        joinEvent.insert(QStringLiteral("joined_at_ms"), 1700000000000.0);
        joinEvent.insert(QStringLiteral("joined_exact"), true);
        deliver(client, joinEvent);
        QCOMPARE(joinDate.count(), 1);
        QCOMPARE(joinDate.at(0).at(0).toULongLong(), 53ull);
        QCOMPARE(joinDate.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        QCOMPARE(joinDate.at(0).at(2).toString(),
                 QStringLiteral("@bob:example.org"));
        QCOMPARE(joinDate.at(0).at(3).toLongLong(), 1700000000000ll);
        QCOMPARE(joinDate.at(0).at(4).toBool(), true);
        deliver(client, joinEvent);
        QCOMPARE(joinDate.count(), 1);

        QSignalSpy recent(&client, &MatrixClient::userRecentEventsReceived);
        QCOMPARE(client.admitOperationForTest(
                     54, matrix::operations::Family::Rooms,
                     QStringLiteral("user_recent_events:@bob:example.org"),
                     QStringLiteral("!room:example.org")),
                 54ull);
        QJsonObject recentEvent = typedResult(
            QStringLiteral("user_recent_events"), 54, true);
        recentEvent.insert(QStringLiteral("room_id"),
                           QStringLiteral("!room:example.org"));
        recentEvent.insert(QStringLiteral("user_id"),
                           QStringLiteral("@bob:example.org"));
        recentEvent.insert(QStringLiteral("next_from"), QString());
        recentEvent.insert(QStringLiteral("messages"),
                           QJsonArray{ QStringLiteral("$one") });
        recentEvent.insert(QStringLiteral("state"), QJsonArray{});
        deliver(client, recentEvent);
        QCOMPARE(recent.count(), 1);
        QCOMPARE(recent.at(0).at(0).toULongLong(), 54ull);
        QCOMPARE(recent.at(0).at(3).toBool(), true);
        QCOMPARE(recent.at(0).at(4).toStringList().size(), 1);
        deliver(client, recentEvent);
        QCOMPARE(recent.count(), 1);
    }

    void profileDirectoryGenericFailureKeepsOnePublicSignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);

        QSignalSpy search(&client, &MatrixClient::userSearchFinished);
        QCOMPARE(client.admitOperationForTest(
                     55, matrix::operations::Family::Search,
                     QStringLiteral("user_search")),
                 55ull);
        deliver(client, genericOutcome(55, QStringLiteral("search"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(search.count(), 1);
        QCOMPARE(search.at(0).at(0).toULongLong(), 55ull);
        QCOMPARE(search.at(0).at(1).toBool(), false);
        QCOMPARE(search.at(0).at(4).toString(), QStringLiteral("network"));

        QSignalSpy joinDate(&client, &MatrixClient::memberJoinDateReceived);
        QCOMPARE(client.admitOperationForTest(
                     56, matrix::operations::Family::Rooms,
                     QStringLiteral("member_join_date:@bob:example.org"),
                     QStringLiteral("!room:example.org")),
                 56ull);
        deliver(client, genericOutcome(56, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QCOMPARE(joinDate.count(), 1);
        QCOMPARE(joinDate.at(0).at(0).toULongLong(), 56ull);
        QCOMPARE(joinDate.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        QCOMPARE(joinDate.at(0).at(2).toString(),
                 QStringLiteral("@bob:example.org"));
        QCOMPARE(joinDate.at(0).at(3).toLongLong(), 0ll);
    }

    void roomPolicyGenericFailureReachesEveryEditField()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::roomEditFinished);
        const QString room = QStringLiteral("!policy:example.org");
        int expected = 0;
        quint64 op = 50;
        for (const QString &field : { QStringLiteral("join_rule"),
                                      QStringLiteral("history_visibility"),
                                      QStringLiteral("guest_access"),
                                      QStringLiteral("directory_visibility") }) {
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Rooms, field, room),
                     op);
            deliver(client, genericOutcome(op, QStringLiteral("rooms"),
                                           QStringLiteral("failed"),
                                           QStringLiteral("network")));
            QCOMPARE(finished.count(), ++expected);
            QCOMPARE(finished.last().at(0).toULongLong(), op);
            QCOMPARE(finished.last().at(1).toString(), room);
            QCOMPARE(finished.last().at(2).toString(), field);
            QCOMPARE(finished.last().at(3).toBool(), false);
            QCOMPARE(finished.last().at(4).toString(),
                     QStringLiteral("network"));
            ++op;
        }
    }

    void roomPolicyTypedTerminalSuppressesTheLaterGenericOutcome()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::roomEditFinished);
        const QString room = QStringLiteral("!policy:example.org");
        QCOMPARE(client.admitOperationForTest(
                     70, matrix::operations::Family::Rooms,
                     QStringLiteral("join_rule"), room),
                 70ull);
        deliver(client, roomEditResult(70, room, QStringLiteral("join_rule"),
                                       true));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.last().at(3).toBool(), true);
        deliver(client, genericOutcome(70, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("timeout")));
        QCOMPARE(finished.count(), 1);
        deliver(client, roomEditResult(70, room, QStringLiteral("join_rule"),
                                       true));
        QCOMPARE(finished.count(), 1);
    }

    void roomPolicyTypedTerminalAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::roomEditFinished);
        const QString room = QStringLiteral("!policy:example.org");
        QCOMPARE(client.admitOperationForTest(
                     71, matrix::operations::Family::Rooms,
                     QStringLiteral("guest_access"), room),
                 71ull);
        client.retireOperationsForTest();
        deliver(client, roomEditResult(71, room,
                                       QStringLiteral("guest_access"), true));
        QCOMPARE(finished.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }

    void roomUpgradeGenericPanicReachesTheUpgradeSignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::roomUpgradeFinished);
        const QString room = QStringLiteral("!old:example.org");
        QCOMPARE(client.admitOperationForTest(
                     72, matrix::operations::Family::Rooms,
                     QStringLiteral("room_upgrade"), room),
                 72ull);
        deliver(client, genericOutcome(72, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.last().at(0).toULongLong(), 72ull);
        QCOMPARE(finished.last().at(1).toString(), room);
        QCOMPARE(finished.last().at(2).toBool(), false);
        QCOMPARE(finished.last().at(3).toString(), QString());
        QCOMPARE(finished.last().at(4).toString(),
                 QStringLiteral("panicked"));
        deliver(client, roomUpgradeResult(72, room, true,
                                          QStringLiteral("!new:example.org")));
        QCOMPARE(finished.count(), 1);
    }

    void roomUpgradeTypedTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::roomUpgradeFinished);
        const QString room = QStringLiteral("!old:example.org");
        QCOMPARE(client.admitOperationForTest(
                     73, matrix::operations::Family::Rooms,
                     QStringLiteral("room_upgrade"), room),
                 73ull);
        deliver(client, roomUpgradeResult(73, room, true,
                                          QStringLiteral("!new:example.org")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.last().at(2).toBool(), true);
        QCOMPARE(finished.last().at(3).toString(),
                 QStringLiteral("!new:example.org"));
        deliver(client, roomUpgradeResult(73, room, true,
                                          QStringLiteral("!new:example.org")));
        QCOMPARE(finished.count(), 1);
    }

    void ownedRoomTerminalsStayRejectedAfterTombstoneEviction()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy edited(&client, &MatrixClient::roomEditFinished);
        QSignalSpy upgraded(&client, &MatrixClient::roomUpgradeFinished);
        const QString room = QStringLiteral("!policy:example.org");
        QList<QJsonObject> terminals;
        quint64 op = 80;
        for (const QString &field : { QStringLiteral("join_rule"),
                                      QStringLiteral("history_visibility"),
                                      QStringLiteral("guest_access"),
                                      QStringLiteral("directory_visibility") }) {
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Rooms, field, room),
                     op);
            terminals.append(roomEditResult(op, room, field, true));
            deliver(client, terminals.last());
            ++op;
        }
        QCOMPARE(client.admitOperationForTest(
                     op, matrix::operations::Family::Rooms,
                     QStringLiteral("room_upgrade"), room),
                 op);
        terminals.append(roomUpgradeResult(
            op, room, true, QStringLiteral("!replacement:example.org")));
        deliver(client, terminals.last());
        QCOMPARE(edited.count(), 4);
        QCOMPARE(upgraded.count(), 1);

        QList<quint64> evictionOps;
        QElapsedTimer admissionBudget;
        admissionBudget.start();
        for (quint64 evictionOp = 1000; ; ++evictionOp) {
            const quint64 admitted = client.admitOperationForTest(
                evictionOp, matrix::operations::Family::Identity,
                QStringLiteral("display_name"));
            if (admitted == 0)
                break;
            QCOMPARE(admitted, evictionOp);
            evictionOps.append(evictionOp);
            QVERIFY2(admissionBudget.elapsed() < 10000,
                     "the operation ledger did not reach its admission bound");
        }
        QVERIFY(!evictionOps.isEmpty());
        for (quint64 evictionOp : evictionOps)
            deliver(client, typedResult(QStringLiteral("own_display_name_result"),
                                        evictionOp, true));
        for (const QJsonObject &terminal : terminals)
            deliver(client, terminal);
        QCOMPARE(edited.count(), 4);
        QCOMPARE(upgraded.count(), 1);
    }

    void anUnownedRoomEditTerminalStillReachesTheLegacyHandler()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::roomEditFinished);
        const QString room = QStringLiteral("!legacy:example.org");
        deliver(client, roomEditResult(74, room, QStringLiteral("topic"),
                                       true));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.last().at(0).toULongLong(), 74ull);
        QCOMPARE(finished.last().at(2).toString(), QStringLiteral("topic"));
    }

    void mediaFamilyPanicBecomesOneTypedFailure()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy media(&client, &MatrixClient::mediaFailed);
        QSignalSpy gif(&client, &MatrixClient::gifResponse);
        QSignalSpy gifDownload(&client, &MatrixClient::gifDownloadFinished);
        QSignalSpy preview(&client, &MatrixClient::urlPreviewFinished);

        const QString linkKey = QStringLiteral("link:") + QString(40, QLatin1Char('a'));
        QCOMPARE(client.admitOperationForTest(
                     101, matrix::operations::Family::Media,
                     QStringLiteral("media"), QString(), QStringLiteral("$media"), 1),
                 101ull);
        QCOMPARE(client.admitOperationForTest(
                     102, matrix::operations::Family::LinkMedia,
                     QStringLiteral("link_media"), QString(), linkKey, 0),
                 102ull);
        QCOMPARE(client.admitOperationForTest(
                     103, matrix::operations::Family::Gifs,
                     QStringLiteral("gif_get")),
                 103ull);
        QCOMPARE(client.admitOperationForTest(
                     104, matrix::operations::Family::Gifs,
                     QStringLiteral("gif_download")),
                 104ull);
        QCOMPARE(client.admitOperationForTest(
                     105, matrix::operations::Family::Rooms,
                     QStringLiteral("url_preview")),
                 105ull);

        deliver(client, genericOutcome(101, QStringLiteral("media"),
                                       QStringLiteral("panicked")));
        deliver(client, genericOutcome(102, QStringLiteral("link_media"),
                                       QStringLiteral("cancelled")));
        deliver(client, genericOutcome(103, QStringLiteral("gifs"),
                                       QStringLiteral("panicked")));
        deliver(client, genericOutcome(104, QStringLiteral("gifs"),
                                       QStringLiteral("panicked")));
        deliver(client, genericOutcome(105, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));

        QCOMPARE(media.count(), 2);
        QCOMPARE(media.at(0).at(0).toULongLong(), 101ull);
        QCOMPARE(media.at(0).at(1).toString(), QStringLiteral("$media"));
        QCOMPARE(media.at(0).at(2).toInt(), 1);
        QCOMPARE(media.at(0).at(3).toString(), QStringLiteral("panicked"));
        QCOMPARE(media.at(1).at(0).toULongLong(), 102ull);
        QCOMPARE(media.at(1).at(1).toString(), linkKey);
        QCOMPARE(media.at(1).at(2).toInt(), 0);
        QCOMPARE(media.at(1).at(3).toString(), QStringLiteral("cancelled"));

        QCOMPARE(gif.count(), 1);
        QCOMPARE(gif.at(0).at(0).toULongLong(), 103ull);
        QCOMPARE(gif.at(0).at(1).toBool(), false);
        QCOMPARE(gif.at(0).at(4).toString(), QStringLiteral("panicked"));

        QCOMPARE(gifDownload.count(), 1);
        QCOMPARE(gifDownload.at(0).at(0).toULongLong(), 104ull);
        QCOMPARE(gifDownload.at(0).at(1).toBool(), false);
        QCOMPARE(gifDownload.at(0).at(7).toString(), QStringLiteral("panicked"));

        QCOMPARE(preview.count(), 1);
        QCOMPARE(preview.at(0).at(0).toULongLong(), 105ull);
        QCOMPARE(preview.at(0).at(1).toBool(), false);
        QVERIFY(preview.at(0).at(2).toMap().isEmpty());
        QCOMPARE(preview.at(0).at(3).toString(), QStringLiteral("panicked"));

        // A repeated generic or a late typed result for the same operation is
        // not a second completion.
        deliver(client, genericOutcome(101, QStringLiteral("media"),
                                       QStringLiteral("panicked")));
        deliver(client, genericOutcome(105, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QJsonObject late{
            { QStringLiteral("type"), QStringLiteral("media_failed") },
            { QStringLiteral("op_id"), 101.0 },
            { QStringLiteral("key"), QStringLiteral("$media") },
            { QStringLiteral("kind"), 1 },
            { QStringLiteral("category"), QStringLiteral("network") },
        };
        deliver(client, late);
        QCOMPARE(media.count(), 2);
        QCOMPARE(preview.count(), 1);
    }

    void mediaProgressReachesTheClientSignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy progress(&client, &MatrixClient::mediaProgress);
        deliver(client, QJsonObject{
            { QStringLiteral("type"), QStringLiteral("media_progress") },
            { QStringLiteral("op_id"), 101.0 },
            { QStringLiteral("key"), QStringLiteral("$media") },
            { QStringLiteral("received"), 3000000000.0 },
            { QStringLiteral("total"), 4000000000.0 },
        });
        QCOMPARE(progress.count(), 1);
        QCOMPARE(progress.at(0).at(0).toULongLong(), 101ull);
        QCOMPARE(progress.at(0).at(1).toLongLong(), 3000000000ll);
        QCOMPARE(progress.at(0).at(2).toLongLong(), 4000000000ll);
    }

    void mediaFamilyBusyFailureBecomesOneTypedFailure()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy media(&client, &MatrixClient::mediaFailed);
        QSignalSpy gif(&client, &MatrixClient::gifResponse);
        QSignalSpy gifDownload(&client, &MatrixClient::gifDownloadFinished);
        QSignalSpy preview(&client, &MatrixClient::urlPreviewFinished);

        const QString linkKey = QStringLiteral("link:") + QString(40, QLatin1Char('b'));
        QCOMPARE(client.admitOperationForTest(
                     111, matrix::operations::Family::Media,
                     QStringLiteral("media"), QString(), QStringLiteral("$busy"), 2),
                 111ull);
        QCOMPARE(client.admitOperationForTest(
                     112, matrix::operations::Family::LinkMedia,
                     QStringLiteral("link_media"), QString(), linkKey, 0),
                 112ull);
        QCOMPARE(client.admitOperationForTest(
                     113, matrix::operations::Family::Gifs,
                     QStringLiteral("gif_get")),
                 113ull);
        QCOMPARE(client.admitOperationForTest(
                     114, matrix::operations::Family::Gifs,
                     QStringLiteral("gif_download")),
                 114ull);
        QCOMPARE(client.admitOperationForTest(
                     115, matrix::operations::Family::Rooms,
                     QStringLiteral("url_preview")),
                 115ull);

        const QString busy = QStringLiteral("busy");
        deliver(client, genericOutcome(111, QStringLiteral("media"),
                                       QStringLiteral("failed"), busy));
        deliver(client, genericOutcome(112, QStringLiteral("link_media"),
                                       QStringLiteral("failed"), busy));
        deliver(client, genericOutcome(113, QStringLiteral("gifs"),
                                       QStringLiteral("failed"), busy));
        deliver(client, genericOutcome(114, QStringLiteral("gifs"),
                                       QStringLiteral("failed"), busy));
        deliver(client, genericOutcome(115, QStringLiteral("rooms"),
                                       QStringLiteral("failed"), busy));

        QCOMPARE(media.count(), 2);
        QCOMPARE(media.at(0).at(2).toInt(), 2);
        QCOMPARE(media.at(0).at(3).toString(), busy);
        QCOMPARE(media.at(1).at(1).toString(), linkKey);
        QCOMPARE(media.at(1).at(2).toInt(), 0);
        QCOMPARE(media.at(1).at(3).toString(), busy);
        QCOMPARE(gif.count(), 1);
        QCOMPARE(gif.at(0).at(4).toString(), busy);
        QCOMPARE(gifDownload.count(), 1);
        QCOMPARE(gifDownload.at(0).at(7).toString(), busy);
        QCOMPARE(preview.count(), 1);
        QCOMPARE(preview.at(0).at(3).toString(), busy);
    }

    void typedAndGenericDuplicatesSettleOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy media(&client, &MatrixClient::mediaFailed);
        QSignalSpy gif(&client, &MatrixClient::gifResponse);
        QSignalSpy gifDownload(&client, &MatrixClient::gifDownloadFinished);
        QSignalSpy preview(&client, &MatrixClient::urlPreviewFinished);

        QCOMPARE(client.admitOperationForTest(
                     201, matrix::operations::Family::Media,
                     QStringLiteral("media"), QString(), QStringLiteral("$typed"), 0),
                 201ull);
        QJsonObject typedMedia{
            { QStringLiteral("type"), QStringLiteral("media_failed") },
            { QStringLiteral("op_id"), 201.0 },
            { QStringLiteral("key"), QStringLiteral("$typed") },
            { QStringLiteral("kind"), 0 },
            { QStringLiteral("category"), QStringLiteral("network") },
        };
        deliver(client, typedMedia);
        QCOMPARE(media.count(), 1);
        QCOMPARE(media.at(0).at(3).toString(), QStringLiteral("network"));
        deliver(client, genericOutcome(201, QStringLiteral("media"),
                                       QStringLiteral("panicked")));
        QCOMPARE(media.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     202, matrix::operations::Family::Rooms,
                     QStringLiteral("url_preview")),
                 202ull);
        deliver(client, genericOutcome(202, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QCOMPARE(preview.count(), 1);
        deliver(client,
                typedResult(QStringLiteral("url_preview_result"), 202, false));
        QCOMPARE(preview.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     203, matrix::operations::Family::Gifs,
                     QStringLiteral("gif_get")),
                 203ull);
        deliver(client, typedResult(QStringLiteral("gif_response"), 203, true));
        QCOMPARE(gif.count(), 1);
        QCOMPARE(gif.at(0).at(1).toBool(), true);
        deliver(client, genericOutcome(203, QStringLiteral("gifs"),
                                       QStringLiteral("panicked")));
        QCOMPARE(gif.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     204, matrix::operations::Family::Gifs,
                     QStringLiteral("gif_download")),
                 204ull);
        deliver(client,
                typedResult(QStringLiteral("gif_download_result"), 204, false));
        QCOMPARE(gifDownload.count(), 1);
        deliver(client, genericOutcome(204, QStringLiteral("gifs"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(gifDownload.count(), 1);
    }

    void cancellingAMediaFetchSettlesOnlyWhenTheWorkerAcknowledges()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy media(&client, &MatrixClient::mediaFailed);
        QSignalSpy cancelled(&client, &MatrixClient::operationCancelled);
        QCOMPARE(client.admitOperationForTest(
                     301, matrix::operations::Family::Media,
                     QStringLiteral("media"), QString(), QStringLiteral("$cancel"), 1),
                 301ull);
        client.cancelMediaFetch(301);
        QCOMPARE(cancelled.count(), 0);
        QJsonObject late{
            { QStringLiteral("type"), QStringLiteral("media_failed") },
            { QStringLiteral("op_id"), 301.0 },
            { QStringLiteral("key"), QStringLiteral("$cancel") },
            { QStringLiteral("kind"), 1 },
            { QStringLiteral("category"), QStringLiteral("network") },
        };
        const QJsonObject ack{
            { QStringLiteral("type"), QStringLiteral("operation_cancelled") },
            { QStringLiteral("op_id"), 301.0 },
            { QStringLiteral("family"), QStringLiteral("media") },
        };
        QJsonObject foreign = ack;
        foreign.insert(QStringLiteral("family"), QStringLiteral("export"));
        deliver(client, foreign);
        QCOMPARE(cancelled.count(), 0);
        deliver(client, ack);
        QCOMPARE(cancelled.count(), 1);
        deliver(client, late);
        deliver(client, ack);
        deliver(client, genericOutcome(301, QStringLiteral("media"),
                                       QStringLiteral("cancelled")));
        QCOMPARE(media.count(), 0);
        QCOMPARE(cancelled.count(), 1);
        QCOMPARE(client.admitOperationForTest(
                     301, matrix::operations::Family::Media,
                     QStringLiteral("media"), QString(), QStringLiteral("$cancel"), 1),
                 0ull);

        QCOMPARE(client.admitOperationForTest(
                     302, matrix::operations::Family::Media,
                     QStringLiteral("media"), QString(), QStringLiteral("$cancel"), 1),
                 302ull);
        client.cancelMediaFetch(302);
        late.insert(QStringLiteral("op_id"), 302.0);
        deliver(client, late);
        QCOMPARE(media.count(), 1);
        QJsonObject lateAck = ack;
        lateAck.insert(QStringLiteral("op_id"), 302.0);
        deliver(client, lateAck);
        QCOMPARE(cancelled.count(), 1);
    }

    void retirementDropsLateMediaTypedAndGenericResults()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy media(&client, &MatrixClient::mediaFailed);
        QCOMPARE(client.admitOperationForTest(
                     401, matrix::operations::Family::Media,
                     QStringLiteral("media"), QString(), QStringLiteral("$stale"), 0),
                 401ull);
        client.retireOperationsForTest();
        QJsonObject typed{
            { QStringLiteral("type"), QStringLiteral("media_failed") },
            { QStringLiteral("op_id"), 401.0 },
            { QStringLiteral("key"), QStringLiteral("$stale") },
            { QStringLiteral("kind"), 0 },
            { QStringLiteral("category"), QStringLiteral("network") },
        };
        deliver(client, typed);
        deliver(client, genericOutcome(401, QStringLiteral("media"),
                                       QStringLiteral("panicked")));
        QCOMPARE(media.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 2ull);
        QCOMPARE(client.admitOperationForTest(
                     402, matrix::operations::Family::Media,
                     QStringLiteral("media"), QString(), QStringLiteral("$next"), 0),
                 0ull);
    }

    void roomReadTypedTerminalsSettleOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);

        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        QCOMPARE(client.admitOperationForTest(
                     61, matrix::operations::Family::Rooms,
                     QStringLiteral("room_members"),
                     QStringLiteral("!room:example.org")),
                 61ull);
        QJsonObject rosterEvent = typedResult(
            QStringLiteral("room_members"), 61, true);
        rosterEvent.insert(QStringLiteral("room_id"),
                           QStringLiteral("!room:example.org"));
        rosterEvent.insert(QStringLiteral("partial"), false);
        deliver(client, rosterEvent);
        QCOMPARE(roster.count(), 1);
        QCOMPARE(roster.at(0).at(0).toULongLong(), 61ull);
        QCOMPARE(roster.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        deliver(client, rosterEvent);
        QCOMPARE(roster.count(), 1);

        QSignalSpy check(&client, &MatrixClient::roomMemberCheckFinished);
        QCOMPARE(client.admitOperationForTest(
                     62, matrix::operations::Family::Rooms,
                     QStringLiteral("room_member_check"),
                     QStringLiteral("!room:example.org")),
                 62ull);
        QJsonObject checkEvent = QJsonObject{
            { QStringLiteral("type"), QStringLiteral("room_member_check") },
            { QStringLiteral("op_id"), 62.0 },
            { QStringLiteral("room_id"), QStringLiteral("!room:example.org") },
            { QStringLiteral("members"),
              QJsonArray{ QStringLiteral("@ada:example.org") } },
            { QStringLiteral("absent"),
              QJsonArray{ QStringLiteral("@gone:example.org") } },
        };
        deliver(client, checkEvent);
        QCOMPARE(check.count(), 1);
        QCOMPARE(check.at(0).at(0).toULongLong(), 62ull);
        deliver(client, checkEvent);
        QCOMPARE(check.count(), 1);

        QSignalSpy permissions(&client, &MatrixClient::roomOwnPermissionsReceived);
        QCOMPARE(client.admitOperationForTest(
                     63, matrix::operations::Family::Rooms,
                     QStringLiteral("room_own_permissions"),
                     QStringLiteral("!room:example.org")),
                 63ull);
        QJsonObject permissionEvent = QJsonObject{
            { QStringLiteral("type"), QStringLiteral("room_own_permissions") },
            { QStringLiteral("op_id"), 63.0 },
            { QStringLiteral("room_id"), QStringLiteral("!room:example.org") },
            { QStringLiteral("own_membership"), QStringLiteral("joined") },
        };
        deliver(client, permissionEvent);
        QCOMPARE(permissions.count(), 1);
        QCOMPARE(permissions.at(0).at(0).toULongLong(), 63ull);
        deliver(client, permissionEvent);
        QCOMPARE(permissions.count(), 1);
    }

    void roomReadReplayAfterTombstoneEvictionIsDropped()
    {
        const QStringList kinds{
            QStringLiteral("room_members"),
            QStringLiteral("room_member_check"),
            QStringLiteral("room_own_permissions"),
        };
        for (const QString &kind : kinds) {
            SettingsManager settings;
            settings.setSecretStore(nullptr);
            RustSdkMatrixClient client(&settings);
            QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
            QSignalSpy check(&client, &MatrixClient::roomMemberCheckFinished);
            QSignalSpy permissions(&client, &MatrixClient::roomOwnPermissionsReceived);
            QCOMPARE(client.admitOperationForTest(
                         69, matrix::operations::Family::Rooms, kind,
                         QStringLiteral("!room:example.org")),
                     69ull);
            QJsonObject event = typedResult(kind, 69, true);
            event.insert(QStringLiteral("room_id"),
                         QStringLiteral("!room:example.org"));
            event.insert(QStringLiteral("partial"), false);
            deliver(client, event);
            QCOMPARE(roster.count() + check.count() + permissions.count(), 1);

            QList<quint64> admitted;
            QElapsedTimer admissionTime;
            admissionTime.start();
            for (quint64 op = 100; ; ++op) {
                QVERIFY2(admissionTime.elapsed() < 5000,
                         "the operation ledger did not reach its admission bound");
                const quint64 accepted = client.admitOperationForTest(
                    op, matrix::operations::Family::Identity,
                    QStringLiteral("display_name"));
                if (accepted == 0)
                    break;
                QCOMPARE(accepted, op);
                admitted.append(op);
            }
            QVERIFY(!admitted.isEmpty());
            for (quint64 op : admitted)
                deliver(client, typedResult(
                    QStringLiteral("own_display_name_result"), op, true));

            deliver(client, event);
            QCOMPARE(roster.count() + check.count() + permissions.count(), 1);
        }
    }

    void roomMembersPartialSnapshotsDoNotSettleTheRead()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        QCOMPARE(client.admitOperationForTest(
                     64, matrix::operations::Family::Rooms,
                     QStringLiteral("room_members"),
                     QStringLiteral("!room:example.org")),
                 64ull);

        QJsonObject partial = typedResult(
            QStringLiteral("room_members"), 64, true);
        partial.insert(QStringLiteral("room_id"),
                       QStringLiteral("!room:example.org"));
        partial.insert(QStringLiteral("partial"), true);
        deliver(client, partial);
        deliver(client, partial);
        QCOMPARE(roster.count(), 2);

        QJsonObject final = typedResult(
            QStringLiteral("room_members"), 64, true);
        final.insert(QStringLiteral("room_id"),
                     QStringLiteral("!room:example.org"));
        final.insert(QStringLiteral("partial"), false);
        deliver(client, final);
        QCOMPARE(roster.count(), 3);
        deliver(client, final);
        QCOMPARE(roster.count(), 3);
        deliver(client, partial);
        QCOMPARE(roster.count(), 3);
    }

    void roomMembersPartialAfterGenericFailureIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        QCOMPARE(client.admitOperationForTest(
                     70, matrix::operations::Family::Rooms,
                     QStringLiteral("room_members"),
                     QStringLiteral("!room:example.org")),
                 70ull);

        QJsonObject partial = typedResult(
            QStringLiteral("room_members"), 70, true);
        partial.insert(QStringLiteral("room_id"),
                       QStringLiteral("!room:example.org"));
        partial.insert(QStringLiteral("partial"), true);
        deliver(client, partial);
        QCOMPARE(roster.count(), 1);

        deliver(client, genericOutcome(70, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(roster.count(), 2);
        deliver(client, partial);
        QCOMPARE(roster.count(), 2);
    }

    void roomMembersPartialAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        QCOMPARE(client.admitOperationForTest(
                     71, matrix::operations::Family::Rooms,
                     QStringLiteral("room_members"),
                     QStringLiteral("!room:example.org")),
                 71ull);
        client.retireOperationsForTest();

        QJsonObject partial = typedResult(
            QStringLiteral("room_members"), 71, true);
        partial.insert(QStringLiteral("room_id"),
                       QStringLiteral("!room:example.org"));
        partial.insert(QStringLiteral("partial"), true);
        deliver(client, partial);
        QCOMPARE(roster.count(), 0);
    }

    void roomMembersPartialWithForeignContextIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        QCOMPARE(client.admitOperationForTest(
                     72, matrix::operations::Family::Rooms,
                     QStringLiteral("room_members"),
                     QStringLiteral("!room:example.org")),
                 72ull);

        QJsonObject partial = typedResult(
            QStringLiteral("room_members"), 72, true);
        partial.insert(QStringLiteral("room_id"),
                       QStringLiteral("!other:example.org"));
        partial.insert(QStringLiteral("partial"), true);
        deliver(client, partial);
        QCOMPARE(roster.count(), 0);

        partial.insert(QStringLiteral("room_id"),
                       QStringLiteral("!room:example.org"));
        deliver(client, partial);
        QCOMPARE(roster.count(), 1);

        QJsonObject final = typedResult(
            QStringLiteral("room_members"), 72, true);
        final.insert(QStringLiteral("room_id"),
                     QStringLiteral("!room:example.org"));
        final.insert(QStringLiteral("partial"), false);
        deliver(client, final);
        QCOMPARE(roster.count(), 2);
        deliver(client, partial);
        QCOMPARE(roster.count(), 2);
    }

    void roomReadGenericFailureDispatchesOneFamilySignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);

        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        QCOMPARE(client.admitOperationForTest(
                     65, matrix::operations::Family::Rooms,
                     QStringLiteral("room_members"),
                     QStringLiteral("!room:example.org")),
                 65ull);
        deliver(client, genericOutcome(65, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(roster.count(), 1);
        QCOMPARE(roster.at(0).at(0).toULongLong(), 65ull);
        QCOMPARE(roster.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        QCOMPARE(roster.at(0).at(2).toMap().value(QStringLiteral("ok")).toBool(),
                 false);
        deliver(client, genericOutcome(65, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(roster.count(), 1);

        QSignalSpy check(&client, &MatrixClient::roomMemberCheckFinished);
        QCOMPARE(client.admitOperationForTest(
                     66, matrix::operations::Family::Rooms,
                     QStringLiteral("room_member_check"),
                     QStringLiteral("!room:example.org")),
                 66ull);
        deliver(client, genericOutcome(66, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QCOMPARE(check.count(), 1);
        QCOMPARE(check.at(0).at(0).toULongLong(), 66ull);
        QCOMPARE(check.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));

        QSignalSpy permissions(&client, &MatrixClient::roomOwnPermissionsReceived);
        QCOMPARE(client.admitOperationForTest(
                     67, matrix::operations::Family::Rooms,
                     QStringLiteral("room_own_permissions"),
                     QStringLiteral("!room:example.org")),
                 67ull);
        deliver(client, genericOutcome(67, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("timeout")));
        QCOMPARE(permissions.count(), 1);
        QCOMPARE(permissions.at(0).at(0).toULongLong(), 67ull);
        QCOMPARE(permissions.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        deliver(client, genericOutcome(67, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("timeout")));
        QCOMPARE(permissions.count(), 1);
    }

    void roomReadRefusalIsNotAnAcceptedOperation()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        QSignalSpy check(&client, &MatrixClient::roomMemberCheckFinished);
        QSignalSpy permissions(&client, &MatrixClient::roomOwnPermissionsReceived);

        QCOMPARE(client.requestRoomMembers(QStringLiteral("!room:example.org")),
                 0ull);
        QCOMPARE(client.requestRoomMemberCheck(
                     QStringLiteral("!room:example.org"),
                     QStringList{ QStringLiteral("@ada:example.org") }),
                 0ull);
        QCOMPARE(client.requestRoomOwnPermissions(
                     QStringLiteral("!room:example.org")),
                 0ull);
        QCOMPARE(roster.count(), 0);
        QCOMPARE(check.count(), 0);
        QCOMPARE(permissions.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().refusedInvalid, 0ull);
    }

    void roomReadStaleTerminalAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     68, matrix::operations::Family::Rooms,
                     QStringLiteral("room_members"),
                     QStringLiteral("!room:example.org")),
                 68ull);
        QSignalSpy roster(&client, &MatrixClient::roomMembersReceived);
        client.retireOperationsForTest();
        QJsonObject final = typedResult(
            QStringLiteral("room_members"), 68, true);
        final.insert(QStringLiteral("partial"), false);
        deliver(client, final);
        QCOMPARE(roster.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }

    void refusedRoomPolicyStartsDropTheirLateTerminals()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        client.handleRustEventForTest(QJsonObject{});

        const QString room = QStringLiteral("!room:example.org");
        const QString space = QStringLiteral("!space:example.org");
        QSignalSpy edit(&client, &MatrixClient::roomEditFinished);
        QSignalSpy add(&client, &MatrixClient::spaceChildFinished);
        QSignalSpy order(&client, &MatrixClient::spaceChildOrderFinished);
        QSignalSpy suggested(&client,
                             &MatrixClient::spaceChildSuggestedFinished);
        QSignalSpy remove(&client,
                          &MatrixClient::spaceChildRemoveFinished);

        quint64 op = client.m_opCounter + 1;
        QCOMPARE(client.setRoomAltAliases(
                     room, { QStringLiteral("#alt:example.org") }),
                 0ull);
        QCOMPARE(client.m_opCounter, op);
        deliver(client, roomEditResult(op, room,
                                       QStringLiteral("alt_aliases"), true));

        op = client.m_opCounter + 1;
        QCOMPARE(client.setRoomCanonicalAlias(
                     room, QStringLiteral("#canonical:example.org")),
                 0ull);
        QCOMPARE(client.m_opCounter, op);
        deliver(client, roomEditResult(op, room,
                                       QStringLiteral("canonical_alias"),
                                       true));

        op = client.m_opCounter + 1;
        QCOMPARE(client.addRoomToSpace(space, room), 0ull);
        QCOMPARE(client.m_opCounter, op);
        deliver(client, spaceChildResult(op, space, room, true));

        op = client.m_opCounter + 1;
        QCOMPARE(client.setSpaceChildOrder(space, { room }), 0ull);
        QCOMPARE(client.m_opCounter, op);
        deliver(client, spaceChildOrderResult(op, space, true));

        op = client.m_opCounter + 1;
        QCOMPARE(client.setSpaceChildSuggested(space, room, true), 0ull);
        QCOMPARE(client.m_opCounter, op);
        deliver(client, spaceChildSuggestedResult(op, space, room, true, true));

        op = client.m_opCounter + 1;
        QCOMPARE(client.removeRoomFromSpace(space, room), 0ull);
        QCOMPARE(client.m_opCounter, op);
        deliver(client, spaceChildRemovedResult(op, space, room, true));

        QCOMPARE(edit.count(), 0);
        QCOMPARE(add.count(), 0);
        QCOMPARE(order.count(), 0);
        QCOMPARE(suggested.count(), 0);
        QCOMPARE(remove.count(), 0);
    }

    void roomPolicyTypedTerminalsSettleOncePerFamily()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!room:example.org");
        const QString space = QStringLiteral("!space:example.org");
        QSignalSpy edit(&client, &MatrixClient::roomEditFinished);
        QSignalSpy add(&client, &MatrixClient::spaceChildFinished);
        QSignalSpy order(&client, &MatrixClient::spaceChildOrderFinished);
        QSignalSpy suggested(&client,
                             &MatrixClient::spaceChildSuggestedFinished);

        QCOMPARE(client.admitOperationForTest(
                     80, matrix::operations::Family::Rooms,
                     QStringLiteral("alt_aliases"), room),
                 80ull);
        deliver(client, roomEditResult(80, room,
                                       QStringLiteral("alt_aliases"), false));
        QCOMPARE(edit.count(), 1);
        QCOMPARE(edit.last().at(2).toString(), QStringLiteral("alt_aliases"));
        QCOMPARE(edit.last().at(3).toBool(), false);
        deliver(client, roomEditResult(80, room,
                                       QStringLiteral("alt_aliases"), false));
        QCOMPARE(edit.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     81, matrix::operations::Family::Rooms,
                     QStringLiteral("space_child"), space),
                 81ull);
        deliver(client, spaceChildResult(81, space, room, true));
        QCOMPARE(add.count(), 1);
        QCOMPARE(add.last().at(0).toULongLong(), 81ull);
        QCOMPARE(add.last().at(1).toString(), space);
        QCOMPARE(add.last().at(2).toString(), room);
        QCOMPARE(add.last().at(3).toBool(), true);
        deliver(client, spaceChildResult(81, space, room, true));
        QCOMPARE(add.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     82, matrix::operations::Family::Rooms,
                     QStringLiteral("space_child_order"), space),
                 82ull);
        deliver(client, spaceChildOrderResult(82, space, false));
        QCOMPARE(order.count(), 1);
        QCOMPARE(order.last().at(0).toULongLong(), 82ull);
        QCOMPARE(order.last().at(1).toString(), space);
        QCOMPARE(order.last().at(2).toBool(), false);
        deliver(client, spaceChildOrderResult(82, space, false));
        QCOMPARE(order.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     83, matrix::operations::Family::Rooms,
                     QStringLiteral("space_child_suggested"), space),
                 83ull);
        deliver(client,
                spaceChildSuggestedResult(83, space, room, true, false));
        QCOMPARE(suggested.count(), 1);
        QCOMPARE(suggested.last().at(0).toULongLong(), 83ull);
        QCOMPARE(suggested.last().at(1).toString(), space);
        QCOMPARE(suggested.last().at(2).toString(), room);
        QCOMPARE(suggested.last().at(3).toBool(), true);
        QCOMPARE(suggested.last().at(4).toBool(), false);
        deliver(client,
                spaceChildSuggestedResult(83, space, room, true, false));
        QCOMPARE(suggested.count(), 1);
    }

    void roomPolicyTerminalsStaySuppressedAfterTombstoneEviction()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!room:example.org");
        const QString space = QStringLiteral("!space:example.org");
        QSignalSpy edit(&client, &MatrixClient::roomEditFinished);
        QSignalSpy add(&client, &MatrixClient::spaceChildFinished);
        QSignalSpy order(&client, &MatrixClient::spaceChildOrderFinished);
        QSignalSpy suggested(&client,
                             &MatrixClient::spaceChildSuggestedFinished);
        struct Case {
            quint64 op;
            QString kind;
            QJsonObject terminal;
        };
        const QList<Case> cases{
            { 120, QStringLiteral("alt_aliases"),
              roomEditResult(120, room, QStringLiteral("alt_aliases"), true) },
            { 121, QStringLiteral("canonical_alias"),
              roomEditResult(121, room, QStringLiteral("canonical_alias"), true) },
            { 122, QStringLiteral("space_child"),
              spaceChildResult(122, space, room, true) },
            { 123, QStringLiteral("space_child_order"),
              spaceChildOrderResult(123, space, true) },
            { 124, QStringLiteral("space_child_suggested"),
              spaceChildSuggestedResult(124, space, room, true, true) },
        };
        for (const Case &entry : cases) {
            QCOMPARE(client.admitOperationForTest(
                         entry.op, matrix::operations::Family::Rooms,
                         entry.kind, entry.op < 122 ? room : space),
                     entry.op);
            deliver(client, genericOutcome(entry.op, QStringLiteral("rooms"),
                                           QStringLiteral("failed"),
                                           QStringLiteral("network")));
        }
        const int capacity = matrix::operations::OperationLedger().capacity();
        for (int index = 0; index <= capacity; ++index) {
            const quint64 op = 1000 + static_cast<quint64>(index);
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Identity,
                         QStringLiteral("display_name")),
                     op);
            deliver(client, genericOutcome(op, QStringLiteral("identity"),
                                           QStringLiteral("failed"),
                                           QStringLiteral("network")));
        }
        for (const Case &entry : cases)
            deliver(client, entry.terminal);
        QCOMPARE(edit.count(), 2);
        QCOMPARE(add.count(), 1);
        QCOMPARE(order.count(), 1);
        QCOMPARE(suggested.count(), 1);
    }

    void retiredRoomPolicyTerminalsAreDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!room:example.org");
        const QString space = QStringLiteral("!space:example.org");
        QSignalSpy edit(&client, &MatrixClient::roomEditFinished);
        QSignalSpy add(&client, &MatrixClient::spaceChildFinished);
        QSignalSpy order(&client, &MatrixClient::spaceChildOrderFinished);
        QSignalSpy suggested(&client,
                             &MatrixClient::spaceChildSuggestedFinished);
        QSignalSpy remove(&client,
                          &MatrixClient::spaceChildRemoveFinished);
        for (quint64 op = 90; op <= 95; ++op) {
            const QString kind = op == 90 ? QStringLiteral("alt_aliases")
                : op == 91 ? QStringLiteral("canonical_alias")
                : op == 92 ? QStringLiteral("space_child")
                : op == 93 ? QStringLiteral("space_child_order")
                : op == 94 ? QStringLiteral("space_child_suggested")
                           : QStringLiteral("space_child_removed");
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Rooms, kind, space),
                     op);
        }
        client.retireOperationsForTest();
        deliver(client, roomEditResult(90, room,
                                       QStringLiteral("alt_aliases"), true));
        deliver(client, roomEditResult(91, room,
                                       QStringLiteral("canonical_alias"),
                                       true));
        deliver(client, spaceChildResult(92, space, room, true));
        deliver(client, spaceChildOrderResult(93, space, true));
        deliver(client, spaceChildSuggestedResult(94, space, room, true, true));
        deliver(client, spaceChildRemovedResult(95, space, room, true));
        QCOMPARE(edit.count(), 0);
        QCOMPARE(add.count(), 0);
        QCOMPARE(order.count(), 0);
        QCOMPARE(suggested.count(), 0);
        QCOMPARE(remove.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 6ull);
    }

    void roomPolicyGenericFailureReachesAliasesAndOrder()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!room:example.org");
        const QString space = QStringLiteral("!space:example.org");
        QSignalSpy edit(&client, &MatrixClient::roomEditFinished);
        QSignalSpy order(&client, &MatrixClient::spaceChildOrderFinished);

        QCOMPARE(client.admitOperationForTest(
                     100, matrix::operations::Family::Rooms,
                     QStringLiteral("alt_aliases"), room),
                 100ull);
        deliver(client, genericOutcome(100, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(edit.count(), 1);
        QCOMPARE(edit.last().at(1).toString(), room);
        QCOMPARE(edit.last().at(2).toString(), QStringLiteral("alt_aliases"));
        QCOMPARE(edit.last().at(3).toBool(), false);
        QCOMPARE(edit.last().at(4).toString(), QStringLiteral("network"));

        QCOMPARE(client.admitOperationForTest(
                     101, matrix::operations::Family::Rooms,
                     QStringLiteral("canonical_alias"), room),
                 101ull);
        deliver(client, genericOutcome(101, QStringLiteral("rooms"),
                                       QStringLiteral("cancelled")));
        QCOMPARE(edit.count(), 2);
        QCOMPARE(edit.last().at(2).toString(),
                 QStringLiteral("canonical_alias"));
        QCOMPARE(edit.last().at(4).toString(),
                 QStringLiteral("cancelled"));

        QCOMPARE(client.admitOperationForTest(
                     102, matrix::operations::Family::Rooms,
                     QStringLiteral("space_child_order"), space),
                 102ull);
        deliver(client, genericOutcome(102, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QCOMPARE(order.count(), 1);
        QCOMPARE(order.last().at(0).toULongLong(), 102ull);
        QCOMPARE(order.last().at(1).toString(), space);
        QCOMPARE(order.last().at(2).toBool(), false);
    }

    void spaceChildGenericFailureKeepsItsPayload()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.handleRustEventForTest(QJsonObject{});
        const QString room = QStringLiteral("!room:example.org");
        const QString space = QStringLiteral("!space:example.org");
        const quint64 generation = client.m_lifecycle.activeGeneration();
        QSignalSpy add(&client, &MatrixClient::spaceChildFinished);
        QSignalSpy suggested(&client,
                             &MatrixClient::spaceChildSuggestedFinished);

        QCOMPARE(client.m_operations.begin(
                     110, generation, matrix::operations::Family::Rooms,
                     { QStringLiteral("space_child"), space, room }),
                 matrix::operations::Admission::Accepted);
        QVERIFY(client.m_operations.accept(110));
        deliver(client, genericOutcome(110, QStringLiteral("rooms"),
                                       QStringLiteral("panicked")));
        QCOMPARE(add.count(), 1);
        QCOMPARE(add.last().at(0).toULongLong(), 110ull);
        QCOMPARE(add.last().at(1).toString(), space);
        QCOMPARE(add.last().at(2).toString(), room);
        QCOMPARE(add.last().at(3).toBool(), false);

        QCOMPARE(client.m_operations.begin(
                     111, generation, matrix::operations::Family::Rooms,
                     { QStringLiteral("space_child_suggested"), space, room, 1 }),
                 matrix::operations::Admission::Accepted);
        QVERIFY(client.m_operations.accept(111));
        deliver(client, genericOutcome(111, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(suggested.count(), 1);
        QCOMPARE(suggested.last().at(0).toULongLong(), 111ull);
        QCOMPARE(suggested.last().at(1).toString(), space);
        QCOMPARE(suggested.last().at(2).toString(), room);
        QCOMPARE(suggested.last().at(3).toBool(), true);
        QCOMPARE(suggested.last().at(4).toBool(), false);
    }

    void spaceChildRemovalTypedTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.handleRustEventForTest(QJsonObject{});
        const QString room = QStringLiteral("!child:example.org");
        const QString space = QStringLiteral("!space:example.org");
        const quint64 generation = client.m_lifecycle.activeGeneration();
        QSignalSpy remove(&client, &MatrixClient::spaceChildRemoveFinished);

        QCOMPARE(client.m_operations.begin(
                     120, generation, matrix::operations::Family::Rooms,
                     { QStringLiteral("space_child_removed"), space, room }),
                 matrix::operations::Admission::Accepted);
        QVERIFY(client.m_operations.accept(120));
        deliver(client, spaceChildRemovedResult(120, space, room, true));
        QCOMPARE(remove.count(), 1);
        QCOMPARE(remove.last().at(0).toULongLong(), 120ull);
        QCOMPARE(remove.last().at(1).toString(), space);
        QCOMPARE(remove.last().at(2).toString(), room);
        QCOMPARE(remove.last().at(3).toBool(), true);
        deliver(client, spaceChildRemovedResult(120, space, room, false));
        QCOMPARE(remove.count(), 1);
        deliver(client, genericOutcome(120, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(remove.count(), 1);
    }

    void spaceChildRemovalGenericFailureKeepsItsPayload()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.handleRustEventForTest(QJsonObject{});
        const QString room = QStringLiteral("!child:example.org");
        const QString space = QStringLiteral("!space:example.org");
        const quint64 generation = client.m_lifecycle.activeGeneration();
        QSignalSpy remove(&client, &MatrixClient::spaceChildRemoveFinished);

        QCOMPARE(client.m_operations.begin(
                     121, generation, matrix::operations::Family::Rooms,
                     { QStringLiteral("space_child_removed"), space, room }),
                 matrix::operations::Admission::Accepted);
        QVERIFY(client.m_operations.accept(121));
        deliver(client, genericOutcome(121, QStringLiteral("rooms"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(remove.count(), 1);
        QCOMPARE(remove.last().at(0).toULongLong(), 121ull);
        QCOMPARE(remove.last().at(1).toString(), space);
        QCOMPARE(remove.last().at(2).toString(), room);
        QCOMPARE(remove.last().at(3).toBool(), false);
        deliver(client, spaceChildRemovedResult(121, space, room, true));
        QCOMPARE(remove.count(), 1);
    }

    void anUnownedSpaceChildRemovalTerminalIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy remove(&client, &MatrixClient::spaceChildRemoveFinished);
        const QString room = QStringLiteral("!child:example.org");
        const QString space = QStringLiteral("!space:example.org");
        deliver(client, spaceChildRemovedResult(122, space, room, true));
        QCOMPARE(remove.count(), 0);
    }

    void anEvictedSpaceChildRemovalTerminalIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.handleRustEventForTest(QJsonObject{});
        const QString room = QStringLiteral("!child:example.org");
        const QString space = QStringLiteral("!space:example.org");
        const quint64 generation = client.m_lifecycle.activeGeneration();
        QSignalSpy remove(&client, &MatrixClient::spaceChildRemoveFinished);
        QCOMPARE(client.m_operations.begin(
                     123, generation, matrix::operations::Family::Rooms,
                     { QStringLiteral("space_child_removed"), space, room }),
                 matrix::operations::Admission::Accepted);
        QVERIFY(client.m_operations.accept(123));
        deliver(client, spaceChildRemovedResult(123, space, room, true));
        QCOMPARE(remove.count(), 1);

        for (int i = 0; i < client.m_operations.capacity(); ++i) {
            const quint64 op = 124 + static_cast<quint64>(i);
            QCOMPARE(client.m_operations.begin(
                         op, generation, matrix::operations::Family::Rooms),
                     matrix::operations::Admission::Accepted);
            QVERIFY(client.m_operations.accept(op));
            QCOMPARE(client.m_operations.settle(
                         op, generation, matrix::operations::Family::Rooms,
                         matrix::operations::Outcome::Succeeded).verdict,
                     matrix::operations::Settlement::Won);
        }
        deliver(client, spaceChildRemovedResult(123, space, room, true));
        QCOMPARE(remove.count(), 1);
    }

    void deviceRenameTypedTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy renamed(&client, &MatrixClient::deviceRenamed);
        QCOMPARE(client.admitOperationForTest(
                     70, matrix::operations::Family::Identity,
                     QStringLiteral("device_rename")),
                 70ull);
        QJsonObject failed = typedResult(QStringLiteral("device_renamed"), 70, false);
        failed.insert(QStringLiteral("category"), QStringLiteral("network"));
        deliver(client, failed);
        QCOMPARE(renamed.count(), 1);
        QCOMPARE(renamed.at(0).at(0).toULongLong(), 70ull);
        QCOMPARE(renamed.at(0).at(1).toBool(), false);
        QCOMPARE(renamed.at(0).at(2).toString(), QStringLiteral("network"));

        deliver(client, typedResult(QStringLiteral("device_renamed"), 70, true));
        QCOMPARE(renamed.count(), 1);
    }

    void backupActionTypedTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::backupActionFinished);
        QCOMPARE(client.admitOperationForTest(
                     71, matrix::operations::Family::Identity,
                     QStringLiteral("enable")),
                 71ull);
        QJsonObject succeeded =
            typedResult(QStringLiteral("backup_action_result"), 71, true);
        succeeded.insert(QStringLiteral("action"), QStringLiteral("enable"));
        succeeded.insert(QStringLiteral("recovery_key"), QString());
        succeeded.insert(QStringLiteral("key_id"), QStringLiteral("public-key-id"));
        deliver(client, succeeded);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 71ull);
        QCOMPARE(finished.at(0).at(1).toString(), QStringLiteral("enable"));
        QCOMPARE(finished.at(0).at(2).toBool(), true);
        QCOMPARE(finished.at(0).at(5).toString(),
                 QStringLiteral("public-key-id"));

        QJsonObject failed =
            typedResult(QStringLiteral("backup_action_result"), 71, false);
        failed.insert(QStringLiteral("action"), QStringLiteral("enable"));
        failed.insert(QStringLiteral("category"), QStringLiteral("network"));
        deliver(client, failed);
        QCOMPARE(finished.count(), 1);
    }

    void backupGenericFailureReachesItsConsumerWithTheStartedAction()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::backupActionFinished);
        QCOMPARE(client.admitOperationForTest(
                     81, matrix::operations::Family::Identity,
                     QStringLiteral("enable")),
                 81ull);
        deliver(client, genericOutcome(81, QStringLiteral("identity"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("unavailable")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 81ull);
        QCOMPARE(finished.at(0).at(1).toString(), QStringLiteral("enable"));
        QCOMPARE(finished.at(0).at(2).toBool(), false);
        QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("unavailable"));

        deliver(client, typedResult(QStringLiteral("backup_action_result"), 81, true));
        QCOMPARE(finished.count(), 1);
    }

    void crossSigningTypedTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::backupActionFinished);
        QCOMPARE(client.admitOperationForTest(
                     72, matrix::operations::Family::Identity,
                     QStringLiteral("reset_cross_signing")),
                 72ull);
        QJsonObject cancelled =
            typedResult(QStringLiteral("backup_action_result"), 72, false);
        cancelled.insert(QStringLiteral("action"),
                         QStringLiteral("reset_cross_signing"));
        cancelled.insert(QStringLiteral("category"), QStringLiteral("cancelled"));
        deliver(client, cancelled);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 72ull);
        QCOMPARE(finished.at(0).at(1).toString(),
                 QStringLiteral("reset_cross_signing"));
        QCOMPARE(finished.at(0).at(2).toBool(), false);
        QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("cancelled"));

        deliver(client, typedResult(QStringLiteral("backup_action_result"), 72, true));
        QCOMPARE(finished.count(), 1);
    }

    void crossSigningGenericFailureSettlesOnceAndSuppressesLateTyped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::backupActionFinished);
        QCOMPARE(client.admitOperationForTest(
                     73, matrix::operations::Family::Identity,
                     QStringLiteral("setup_cross_signing")),
                 73ull);
        deliver(client, genericOutcome(73, QStringLiteral("identity"),
                                       QStringLiteral("panicked")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 73ull);
        QCOMPARE(finished.at(0).at(1).toString(),
                 QStringLiteral("setup_cross_signing"));
        QCOMPARE(finished.at(0).at(2).toBool(), false);
        QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("panicked"));

        QJsonObject late =
            typedResult(QStringLiteral("backup_action_result"), 73, true);
        late.insert(QStringLiteral("action"),
                    QStringLiteral("setup_cross_signing"));
        deliver(client, late);
        QCOMPARE(finished.count(), 1);
    }

    void ackRecoveryKeyTypedTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::backupActionFinished);
        QCOMPARE(client.admitOperationForTest(
                     74, matrix::operations::Family::Identity,
                     QStringLiteral("ack_recovery_key")),
                 74ull);
        QJsonObject acked =
            typedResult(QStringLiteral("backup_action_result"), 74, true);
        acked.insert(QStringLiteral("action"),
                     QStringLiteral("ack_recovery_key"));
        deliver(client, acked);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 74ull);
        QCOMPARE(finished.at(0).at(1).toString(),
                 QStringLiteral("ack_recovery_key"));
        QCOMPARE(finished.at(0).at(2).toBool(), true);

        deliver(client, typedResult(QStringLiteral("backup_action_result"), 74, false));
        QCOMPARE(finished.count(), 1);
    }

    void ackRecoveryKeyGenericFailureReachesItsConsumer()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::backupActionFinished);
        QCOMPARE(client.admitOperationForTest(
                     75, matrix::operations::Family::Identity,
                     QStringLiteral("ack_recovery_key")),
                 75ull);
        deliver(client, genericOutcome(75, QStringLiteral("identity"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("unavailable")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 75ull);
        QCOMPARE(finished.at(0).at(1).toString(),
                 QStringLiteral("ack_recovery_key"));
        QCOMPARE(finished.at(0).at(2).toBool(), false);
        QCOMPARE(finished.at(0).at(4).toString(), QStringLiteral("unavailable"));
    }

    void startupInterruptionNoticeBypassesTheLedger()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::backupActionFinished);
        QJsonObject notice =
            typedResult(QStringLiteral("backup_action_result"), 0, false);
        notice.insert(QStringLiteral("action"), QStringLiteral("enable"));
        notice.insert(QStringLiteral("category"),
                      QStringLiteral("setup_interrupted"));
        deliver(client, notice);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 0ull);
        QCOMPARE(finished.at(0).at(1).toString(), QStringLiteral("enable"));
        QCOMPARE(finished.at(0).at(4).toString(),
                 QStringLiteral("setup_interrupted"));
    }

    void retiredLifecycleDropsADeviceRenameTerminal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy renamed(&client, &MatrixClient::deviceRenamed);
        QCOMPARE(client.admitOperationForTest(
                     76, matrix::operations::Family::Identity,
                     QStringLiteral("device_rename")),
                 76ull);
        client.retireOperationsForTest();
        deliver(client, typedResult(QStringLiteral("device_renamed"), 76, true));
        QCOMPARE(renamed.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 1ull);
    }

    void deviceDeleteTypedTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::deviceDeleteFinished);
        QCOMPARE(client.admitOperationForTest(
                     77, matrix::operations::Family::Identity,
                     QStringLiteral("device_delete")),
                 77ull);
        QJsonObject failed =
            typedResult(QStringLiteral("device_delete_result"), 77, false);
        failed.insert(QStringLiteral("category"), QStringLiteral("network"));
        deliver(client, failed);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 77ull);
        QCOMPARE(finished.at(0).at(1).toBool(), false);
        QCOMPARE(finished.at(0).at(2).toString(), QStringLiteral("network"));

        deliver(client, typedResult(QStringLiteral("device_delete_result"), 77, true));
        QCOMPARE(finished.count(), 1);
    }

    void deviceDeleteSuccessUsesTheExistingSignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::deviceDeleteFinished);
        QCOMPARE(client.admitOperationForTest(
                     79, matrix::operations::Family::Identity,
                     QStringLiteral("device_delete")),
                 79ull);
        deliver(client, typedResult(QStringLiteral("device_delete_result"), 79, true));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 79ull);
        QCOMPARE(finished.at(0).at(1).toBool(), true);
    }

    void deviceDeleteGenericFailureReachesItsConsumer()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy finished(&client, &MatrixClient::deviceDeleteFinished);
        QCOMPARE(client.admitOperationForTest(
                     78, matrix::operations::Family::Identity,
                     QStringLiteral("device_delete")),
                 78ull);
        deliver(client, genericOutcome(78, QStringLiteral("identity"),
                                       QStringLiteral("panicked")));
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), 78ull);
        QCOMPARE(finished.at(0).at(1).toBool(), false);
        QCOMPARE(finished.at(0).at(2).toString(), QStringLiteral("panicked"));
    }

    void unadmittedAccountTerminalsAreDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy url(&client, &MatrixClient::oauthManagementUrlReceived);
        QSignalSpy probed(&client, &MatrixClient::passwordChangeProbed);
        QSignalSpy changed(&client, &MatrixClient::passwordChangeFinished);
        QSignalSpy exported(&client, &MatrixClient::roomKeyExportFinished);
        deliver(client, oauthManagementUrlResult(
                            90, true, QStringLiteral("https://hs.example/account")));
        deliver(client, passwordChangeProbeResult(
                            91, true, true, QStringLiteral("https://hs.example/")));
        deliver(client, passwordChangeResult(92, true, QString()));
        deliver(client, roomKeyExportResult(93, true, 1, QString()));
        QCOMPARE(url.count(), 0);
        QCOMPARE(probed.count(), 0);
        QCOMPARE(changed.count(), 0);
        QCOMPARE(exported.count(), 0);
    }

    void oauthManagementUrlTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     94, matrix::operations::Family::Auth,
                     QStringLiteral("oauth_management_url")),
                 94ull);
        QSignalSpy url(&client, &MatrixClient::oauthManagementUrlReceived);
        deliver(client, oauthManagementUrlResult(
                            94, true, QStringLiteral("https://hs.example/account")));
        QCOMPARE(url.count(), 1);
        QCOMPARE(url.at(0).at(0).toULongLong(), 94ull);
        QCOMPARE(url.at(0).at(1).toBool(), true);
        QCOMPARE(url.at(0).at(2).toString(),
                 QStringLiteral("https://hs.example/account"));

        deliver(client, oauthManagementUrlResult(94, true, QString()));
        QCOMPARE(url.count(), 1);
    }

    void oauthManagementUrlFailureIsReportedOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     95, matrix::operations::Family::Auth,
                     QStringLiteral("oauth_management_url")),
                 95ull);
        QSignalSpy url(&client, &MatrixClient::oauthManagementUrlReceived);
        deliver(client, oauthManagementUrlResult(95, false, QString()));
        QCOMPARE(url.count(), 1);
        QCOMPARE(url.at(0).at(1).toBool(), false);
        deliver(client, genericOutcome(95, QStringLiteral("auth"),
                                       QStringLiteral("failed")));
        QCOMPARE(url.count(), 1);
    }

    void passwordProbeAnswersSettleOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     96, matrix::operations::Family::Auth,
                     QStringLiteral("password_change_probe")),
                 96ull);
        QSignalSpy probed(&client, &MatrixClient::passwordChangeProbed);
        deliver(client, passwordChangeProbeResult(
                            96, true, false, QStringLiteral("https://hs.example/")));
        QCOMPARE(probed.count(), 1);
        QCOMPARE(probed.at(0).at(0).toULongLong(), 96ull);
        QCOMPARE(probed.at(0).at(1).toBool(), true);
        QCOMPARE(probed.at(0).at(2).toBool(), false);
        QCOMPARE(probed.at(0).at(3).toString(),
                 QStringLiteral("https://hs.example/"));

        deliver(client, passwordChangeProbeResult(96, false, false, QString()));
        QCOMPARE(probed.count(), 1);
    }

    void passwordChangeTerminalSettlesOnceAndDropsALateGenericOutcome()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     97, matrix::operations::Family::Auth,
                     QStringLiteral("password_change")),
                 97ull);
        QSignalSpy changed(&client, &MatrixClient::passwordChangeFinished);
        deliver(client, passwordChangeResult(
                            97, false, QStringLiteral("wrong_password")));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(changed.at(0).at(0).toULongLong(), 97ull);
        QCOMPARE(changed.at(0).at(1).toBool(), false);
        QCOMPARE(changed.at(0).at(2).toString(),
                 QStringLiteral("wrong_password"));

        deliver(client, genericOutcome(97, QStringLiteral("auth"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(changed.count(), 1);
    }

    void passwordChangeSuccessKeepsThePublicSignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     98, matrix::operations::Family::Auth,
                     QStringLiteral("password_change")),
                 98ull);
        QSignalSpy changed(&client, &MatrixClient::passwordChangeFinished);
        deliver(client, passwordChangeResult(98, true, QString()));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(changed.at(0).at(0).toULongLong(), 98ull);
        QCOMPARE(changed.at(0).at(1).toBool(), true);
        QCOMPARE(changed.at(0).at(2).toString(), QString());
    }

    void roomKeyExportTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     99, matrix::operations::Family::Export,
                     QStringLiteral("room_key_export")),
                 99ull);
        QSignalSpy exported(&client, &MatrixClient::roomKeyExportFinished);
        deliver(client, roomKeyExportResult(99, true, 12, QString()));
        QCOMPARE(exported.count(), 1);
        QCOMPARE(exported.at(0).at(0).toULongLong(), 99ull);
        QCOMPARE(exported.at(0).at(1).toBool(), true);
        QCOMPARE(exported.at(0).at(2).toInt(), 12);
        QCOMPARE(exported.at(0).at(3).toString(), QString());

        deliver(client, roomKeyExportResult(99, false, 0,
                                            QStringLiteral("write_failed")));
        QCOMPARE(exported.count(), 1);
    }

    void lateAuthAndExportTerminalsAfterRetirementAreDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     100, matrix::operations::Family::Auth,
                     QStringLiteral("password_change_probe")),
                 100ull);
        QCOMPARE(client.admitOperationForTest(
                     101, matrix::operations::Family::Export,
                     QStringLiteral("room_key_export")),
                 101ull);
        QSignalSpy probed(&client, &MatrixClient::passwordChangeProbed);
        QSignalSpy exported(&client, &MatrixClient::roomKeyExportFinished);
        client.retireOperationsForTest();
        deliver(client, passwordChangeProbeResult(100, true, true, QString()));
        deliver(client, roomKeyExportResult(101, true, 1, QString()));
        QCOMPARE(probed.count(), 0);
        QCOMPARE(exported.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 2ull);
    }

    void refusedAccountStartsAreNotLeftPending()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QByteArray path = (dir.path() + QStringLiteral("/store")).toUtf8();
        client.m_rustHandle = mx_rust_create(path.constData());
        QVERIFY(client.m_rustHandle != nullptr);
        QCOMPARE(client.requestOAuthManagementUrl(QString()), 0ull);
        QCOMPARE(client.changePassword(QStringLiteral("current"),
                                       QStringLiteral("replacement"), false),
                 0ull);
        QCOMPARE(client.probePasswordChange(), 0ull);
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(client.m_operations.tombstones(), 3);
        mx_rust_destroy(client.m_rustHandle);
        client.m_rustHandle = nullptr;
    }

    void exportRefusalKeepsItsCategoryAndIsRecordedOnce()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_handleGeneration = client.m_lifecycle.beginSession();
        const QByteArray path = (dir.path() + QStringLiteral("/store")).toUtf8();
        client.m_rustHandle = mx_rust_create(path.constData());
        QVERIFY(client.m_rustHandle != nullptr);
        client.m_loggedIn = true;
        QSignalSpy exported(&client, &MatrixClient::roomKeyExportFinished);
        const quint64 opId = client.exportRoomKeys(
            dir.filePath(QStringLiteral("keys.txt")),
            QStringLiteral("a passphrase long enough"));
        QVERIFY(opId != 0);
        QTRY_COMPARE(exported.count(), 1);
        QCOMPARE(exported.at(0).at(0).toULongLong(), opId);
        QCOMPARE(exported.at(0).at(1).toBool(), false);
        QCOMPARE(exported.at(0).at(3).toString(),
                 QStringLiteral("not_signed_in"));
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(client.m_operations.tombstones(), 1);
        mx_rust_destroy(client.m_rustHandle);
        client.m_rustHandle = nullptr;
        client.m_loggedIn = false;
    }

    void queuedExportRefusalIsDroppedAfterRetirement_data()
    {
        QTest::addColumn<int>("retirement");
        QTest::newRow("invalidated") << 0;
        QTest::newRow("new-session") << 1;
        QTest::newRow("sign-out") << 2;
    }

    void queuedExportRefusalIsDroppedAfterRetirement()
    {
        QFETCH(int, retirement);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_handleGeneration = client.m_lifecycle.beginSession();
        const QByteArray path = (dir.path() + QStringLiteral("/store")).toUtf8();
        client.m_rustHandle = mx_rust_create(path.constData());
        QVERIFY(client.m_rustHandle != nullptr);
        client.m_loggedIn = true;
        QSignalSpy exported(&client, &MatrixClient::roomKeyExportFinished);
        const quint64 opId = client.exportRoomKeys(
            dir.filePath(QStringLiteral("keys.txt")),
            QStringLiteral("a passphrase long enough"));
        QVERIFY(opId != 0);
        QCOMPARE(exported.count(), 0);
        client.retireOperationsForTest();
        if (retirement == 0)
            client.m_lifecycle.invalidate();
        else if (retirement == 1)
            client.m_lifecycle.beginSession();
        else
            client.m_lifecycle.beginSignOut(client.m_handleGeneration);
        QCoreApplication::sendPostedEvents(&client, QEvent::MetaCall);
        QCOMPARE(exported.count(), 0);
        mx_rust_destroy(client.m_rustHandle);
        client.m_rustHandle = nullptr;
        client.m_loggedIn = false;
    }
    void rtcWrappersRefuseWithoutPendingAndDropTheirLateTerminal()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        client.m_handleGeneration = client.m_lifecycle.beginSession();
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        QSignalSpy session(&client, &MatrixClient::rtcSessionReceived);
        QSignalSpy transports(&client, &MatrixClient::rtcTransportsReceived);
        QSignalSpy published(&client, &MatrixClient::rtcMembershipPublished);
        QSignalSpy retracted(&client, &MatrixClient::rtcMembershipRetracted);

        quint64 before = client.m_opCounter;
        QCOMPARE(client.rtcSession(QStringLiteral("!room:example.org"), false),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcSessionResult(before + 1,
                                         QStringLiteral("!room:example.org")));

        before = client.m_opCounter;
        QCOMPARE(client.rtcTransports(QStringLiteral("!room:example.org")),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcTransportsResult(before + 1,
                                            QStringLiteral("network")));

        before = client.m_opCounter;
        QCOMPARE(client.rtcPublishMembership(
                     QStringLiteral("!room:example.org"),
                     QStringLiteral("https://focus.example.org"),
                     QStringLiteral("audio"), false),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcPublishedResult(before + 1, false,
                                           QStringLiteral("forbidden")));

        before = client.m_opCounter;
        QCOMPARE(client.rtcRestartDelayedLeave(QStringLiteral("delay-1")),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcRetractedResult(before + 1, false,
                                           QStringLiteral("network"),
                                           QStringLiteral("rtc_delayed_updated")));

        before = client.m_opCounter;
        QCOMPARE(client.rtcRetractMembership(
                     QStringLiteral("!room:example.org"),
                     QStringLiteral("delay-1")),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcRetractedResult(before + 1, false,
                                           QStringLiteral("network")));

        QCOMPARE(session.count(), 0);
        QCOMPARE(transports.count(), 0);
        QCOMPARE(published.count(), 0);
        QCOMPARE(retracted.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 5ull);
    }

    void rtcSessionTerminalSettlesOnceAndKeepsItsSignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     80, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_session"),
                     QStringLiteral("!room:example.org")),
                 80ull);
        QSignalSpy session(&client, &MatrixClient::rtcSessionReceived);
        QSignalSpy failed(&client, &MatrixClient::rtcSessionReadFinished);
        QSignalSpy send(&client, &MatrixClient::callSendFinished);
        deliver(client, rtcSessionResult(80,
                                         QStringLiteral("!room:example.org")));
        QCOMPARE(session.count(), 1);
        QCOMPARE(session.at(0).at(0).toULongLong(), 80ull);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(send.count(), 0);

        deliver(client, rtcSessionResult(80,
                                         QStringLiteral("!room:example.org")));
        QCOMPARE(session.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcTransportsFailureKeepsItsTypedCategory()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     81, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_transports"),
                     QStringLiteral("!room:example.org")),
                 81ull);
        QSignalSpy transports(&client, &MatrixClient::rtcTransportsReceived);
        deliver(client, rtcTransportsResult(81, QStringLiteral("network")));
        QCOMPARE(transports.count(), 1);
        QCOMPARE(transports.at(0).at(1).toBool(), false);
        QCOMPARE(transports.at(0).at(2).toString(), QStringLiteral("network"));

        deliver(client, rtcTransportsResult(81, QStringLiteral("network")));
        QCOMPARE(transports.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcMembershipTerminalsSettleOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy published(&client, &MatrixClient::rtcMembershipPublished);
        QSignalSpy retracted(&client, &MatrixClient::rtcMembershipRetracted);

        QCOMPARE(client.admitOperationForTest(
                     82, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_publish"),
                     QStringLiteral("!room:example.org")),
                 82ull);
        deliver(client, rtcPublishedResult(82, false,
                                           QStringLiteral("forbidden")));
        QCOMPARE(published.count(), 1);
        QCOMPARE(published.at(0).at(1).toBool(), false);
        QCOMPARE(published.at(0).at(2).toString(),
                 QStringLiteral("forbidden"));
        deliver(client, rtcPublishedResult(82, false,
                                           QStringLiteral("forbidden")));
        QCOMPARE(published.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     90, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_publish"),
                     QStringLiteral("!room:example.org")),
                 90ull);
        deliver(client, rtcPublishedResult(90, true, QString()));
        QCOMPARE(published.count(), 2);
        QCOMPARE(published.at(1).at(0).toULongLong(), 90ull);
        QCOMPARE(published.at(1).at(1).toBool(), true);
        QCOMPARE(published.at(1).at(2).toString(), QString());
        QCOMPARE(published.at(1).at(3).toString(), QStringLiteral("$event"));
        QCOMPARE(published.at(1).at(4).toString(), QStringLiteral("delay-1"));

        QCOMPARE(client.admitOperationForTest(
                     92, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_publish"),
                     QStringLiteral("!room:example.org")),
                 92ull);
        deliver(client, rtcPublishedResult(92, false,
                                           QStringLiteral("cancelled")));
        QCOMPARE(published.count(), 3);
        QCOMPARE(published.at(2).at(1).toBool(), false);
        QCOMPARE(published.at(2).at(2).toString(),
                 QStringLiteral("cancelled"));

        QCOMPARE(client.admitOperationForTest(
                     83, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_restart")),
                 83ull);
        deliver(client, rtcRetractedResult(
                           83, true, QString(),
                           QStringLiteral("rtc_delayed_updated")));
        QCOMPARE(retracted.count(), 1);
        QCOMPARE(retracted.at(0).at(1).toBool(), true);
        deliver(client, rtcRetractedResult(
                           83, true, QString(),
                           QStringLiteral("rtc_delayed_updated")));
        QCOMPARE(retracted.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     84, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_retract"),
                     QStringLiteral("!room:example.org")),
                 84ull);
        deliver(client, rtcRetractedResult(84, false,
                                           QStringLiteral("network")));
        QCOMPARE(retracted.count(), 2);
        QCOMPARE(retracted.at(1).at(1).toBool(), false);
        QCOMPARE(client.admitOperationForTest(
                     91, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_retract"),
                     QStringLiteral("!room:example.org")),
                 91ull);
        deliver(client, rtcRetractedResult(91, true, QString()));
        QCOMPARE(retracted.count(), 3);
        QCOMPARE(retracted.at(2).at(0).toULongLong(), 91ull);
        QCOMPARE(retracted.at(2).at(1).toBool(), true);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 2ull);
    }

    void rtcLateTerminalAfterRetirementIsDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy session(&client, &MatrixClient::rtcSessionReceived);
        QSignalSpy transports(&client, &MatrixClient::rtcTransportsReceived);
        QSignalSpy published(&client, &MatrixClient::rtcMembershipPublished);
        QSignalSpy retracted(&client, &MatrixClient::rtcMembershipRetracted);
        QCOMPARE(client.admitOperationForTest(
                     85, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_session"),
                     QStringLiteral("!room:example.org")),
                 85ull);
        QCOMPARE(client.admitOperationForTest(
                     93, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_publish"),
                     QStringLiteral("!room:example.org")),
                 93ull);
        QCOMPARE(client.admitOperationForTest(
                     94, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_retract"),
                     QStringLiteral("!room:example.org")),
                 94ull);
        QCOMPARE(client.admitOperationForTest(
                     95, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_transports"),
                     QStringLiteral("!room:example.org")),
                 95ull);
        QCOMPARE(client.admitOperationForTest(
                     96, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_restart")),
                 96ull);
        client.retireOperationsForTest();
        deliver(client, rtcSessionResult(85,
                                         QStringLiteral("!room:example.org")));
        deliver(client, rtcPublishedResult(93, true, QString()));
        deliver(client, rtcRetractedResult(94, true, QString()));
        deliver(client, rtcTransportsResult(95, QString()));
        deliver(client, rtcRetractedResult(
                           96, true, QString(),
                           QStringLiteral("rtc_delayed_updated")));
        QCOMPARE(session.count(), 0);
        QCOMPARE(published.count(), 0);
        QCOMPARE(retracted.count(), 0);
        QCOMPARE(transports.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 5ull);
    }

    void rtcGenericFailureUsesTheFamilySignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy published(&client, &MatrixClient::rtcMembershipPublished);
        QSignalSpy transports(&client, &MatrixClient::rtcTransportsReceived);
        QSignalSpy send(&client, &MatrixClient::callSendFinished);

        QCOMPARE(client.admitOperationForTest(
                     86, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_publish"),
                     QStringLiteral("!room:example.org")),
                 86ull);
        deliver(client, genericOutcome(86, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(published.count(), 1);
        QCOMPARE(published.at(0).at(1).toBool(), false);
        QCOMPARE(published.at(0).at(2).toString(),
                 QStringLiteral("panicked"));

        QCOMPARE(client.admitOperationForTest(
                     87, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_transports"),
                     QStringLiteral("!room:example.org")),
                 87ull);
        deliver(client, genericOutcome(87, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(transports.count(), 1);
        QCOMPARE(transports.at(0).at(1).toBool(), false);
        QCOMPARE(transports.at(0).at(2).toString(),
                 QStringLiteral("panicked"));
        QCOMPARE(send.count(), 0);
    }

    void rtcSessionGenericTerminalIsTruthful_data()
    {
        QTest::addColumn<QString>("outcome");
        QTest::addColumn<QString>("category");
        QTest::newRow("panicked") << QStringLiteral("panicked") << QString();
        QTest::newRow("failed") << QStringLiteral("failed")
                                << QStringLiteral("network");
        QTest::newRow("cancelled") << QStringLiteral("cancelled") << QString();
    }

    void rtcSessionGenericTerminalIsTruthful()
    {
        QFETCH(QString, outcome);
        QFETCH(QString, category);
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     88, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_session"),
                     QStringLiteral("!room:example.org")),
                 88ull);
        QSignalSpy session(&client, &MatrixClient::rtcSessionReceived);
        QSignalSpy failed(&client, &MatrixClient::rtcSessionReadFinished);
        deliver(client, genericOutcome(88, QStringLiteral("calls"), outcome,
                                       category));
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toULongLong(), 88ull);
        QCOMPARE(failed.at(0).at(1).toBool(), false);
        QCOMPARE(failed.at(0).at(2).toString(),
                 category.isEmpty() ? outcome : category);
        QCOMPARE(session.count(), 0);

        deliver(client, rtcSessionResult(88,
                                         QStringLiteral("!room:example.org")));
        QCOMPARE(failed.count(), 1);
        QCOMPARE(session.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void refusedRtcSendWrappersDropTheirLateTypedTerminal()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        QSignalSpy keySent(&client, &MatrixClient::rtcMediaKeySent);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        QSignalSpy hand(&client, &MatrixClient::rtcHandResult);

        quint64 before = client.m_opCounter;
        QCOMPARE(client.rtcSendMediaKey(QStringLiteral("!room:example.org"),
                                        QStringLiteral("AAAAAAAAAAAAAAAAAAAAAA=="),
                                        1, QStringLiteral("[]")),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcKeySentResult(before + 1, true, QString(), 1, 1));

        before = client.m_opCounter;
        QCOMPARE(client.rtcSendCallReaction(
                     QStringLiteral("!room:example.org"),
                     QStringLiteral("$membership"),
                     QString::fromUtf8("👍"), QString()),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcSendResultEvent(before + 1, true, QString(),
                                           QStringLiteral("$event")));

        before = client.m_opCounter;
        QCOMPARE(client.rtcSetHandRaised(QStringLiteral("!room:example.org"),
                                         QStringLiteral("$membership"),
                                         QString(), true),
                 0ull);
        QCOMPARE(client.m_opCounter, before + 1);
        deliver(client, rtcHandResultEvent(before + 1, true, true, QString(),
                                           QStringLiteral("$hand")));

        QCOMPARE(keySent.count(), 0);
        QCOMPARE(sendFinished.count(), 0);
        QCOMPARE(hand.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 3ull);
    }

    void rtcSendAdmissionRefusesWhenTheLedgerIsFull()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        for (quint64 op = 10000; op < 10000 + 512; ++op) {
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Calls,
                         QStringLiteral("fill")),
                     op);
        }
        const quint64 refused =
            client.operationDiagnosticsForTest().refusedBusy;
        QCOMPARE(client.rtcSendMediaKey(QStringLiteral("!room:example.org"),
                                        QStringLiteral("AAAAAAAAAAAAAAAAAAAAAA=="),
                                        1,
                                        QStringLiteral(
                                            "[{\"user_id\":\"@b:example.org\","
                                            "\"device_id\":\"B\"}]")),
                 0ull);
        QCOMPARE(client.rtcSendCallReaction(
                     QStringLiteral("!room:example.org"),
                     QStringLiteral("$membership"),
                     QString::fromUtf8("👍"), QString()),
                 0ull);
        QCOMPARE(client.rtcSetHandRaised(QStringLiteral("!room:example.org"),
                                         QStringLiteral("$membership"),
                                         QString(), true),
                 0ull);
        QCOMPARE(client.operationDiagnosticsForTest().refusedBusy,
                 refused + 3);
    }

    void rtcMediaKeyTerminalSettlesOnceAndKeepsItsPayload()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     90, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_media_key"),
                     QStringLiteral("!room:example.org")),
                 90ull);
        QSignalSpy keySent(&client, &MatrixClient::rtcMediaKeySent);
        deliver(client, rtcKeySentResult(90, true, QString(), 2, 3));
        QCOMPARE(keySent.count(), 1);
        QCOMPARE(keySent.at(0).at(0).toULongLong(), 90ull);
        QCOMPARE(keySent.at(0).at(1).toBool(), true);
        QCOMPARE(keySent.at(0).at(3).toInt(), 2);
        QCOMPARE(keySent.at(0).at(4).toInt(), 3);

        deliver(client, rtcKeySentResult(90, true, QString(), 2, 3));
        QCOMPARE(keySent.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcMediaKeyFailureKeepsItsTypedCategory()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     91, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_media_key"),
                     QStringLiteral("!room:example.org")),
                 91ull);
        QSignalSpy keySent(&client, &MatrixClient::rtcMediaKeySent);
        deliver(client, rtcKeySentResult(91, false,
                                         QStringLiteral("network"), 0, 4));
        QCOMPARE(keySent.count(), 1);
        QCOMPARE(keySent.at(0).at(1).toBool(), false);
        QCOMPARE(keySent.at(0).at(2).toString(), QStringLiteral("network"));

        deliver(client, genericOutcome(91, QStringLiteral("calls"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(keySent.count(), 1);
    }

    void rtcCallReactionTerminalSettlesOnce()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     92, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_call_reaction"),
                     QStringLiteral("!room:example.org")),
                 92ull);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        deliver(client, rtcSendResultEvent(92, true, QString(),
                                           QStringLiteral("$event")));
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(sendFinished.at(0).at(0).toULongLong(), 92ull);
        QCOMPARE(sendFinished.at(0).at(1).toBool(), true);
        QCOMPARE(sendFinished.at(0).at(3).toString(),
                 QStringLiteral("$event"));

        deliver(client, rtcSendResultEvent(92, true, QString(),
                                           QStringLiteral("$event")));
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcCallReactionUnknownAndEvictedTerminalsAreDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        const QJsonObject result = rtcSendResultEvent(
            92, true, QString(), QStringLiteral("$event"));
        deliver(client, result);
        QCOMPARE(sendFinished.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().unknown, 1ull);

        QCOMPARE(client.admitOperationForTest(
                     92, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_call_reaction")),
                 92ull);
        deliver(client, result);
        QCOMPARE(sendFinished.count(), 1);
        const matrix::operations::OperationLedger bounds;
        for (quint64 op = 1000; op < 1000 + bounds.capacity(); ++op) {
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Calls,
                         QStringLiteral("rtc_media_key"),
                         QStringLiteral("!room:example.org")),
                     op);
            deliver(client, rtcKeySentResult(op, true, QString(), 1, 0));
        }
        const auto unknown = client.operationDiagnosticsForTest().unknown;
        deliver(client, result);
        QCOMPARE(client.operationDiagnosticsForTest().unknown, unknown + 1);
        QCOMPARE(sendFinished.count(), 1);
    }

    void rtcNotifyTypedResultStaysUncorrelatedButDelivered()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        QJsonObject notify = rtcSendResultEvent(
            93, true, QString(), QStringLiteral("$event"));
        notify.remove(QStringLiteral("kind"));
        deliver(client, notify);
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(sendFinished.at(0).at(0).toULongLong(), 93ull);
        QCOMPARE(sendFinished.at(0).at(1).toBool(), true);
    }

    void rtcHandTerminalsSettleOnceAndKeepTheirKind()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy hand(&client, &MatrixClient::rtcHandResult);

        QCOMPARE(client.admitOperationForTest(
                     94, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_hand_raise"),
                     QStringLiteral("!room:example.org")),
                 94ull);
        deliver(client, rtcHandResultEvent(94, true, true, QString(),
                                           QStringLiteral("$hand")));
        QCOMPARE(hand.count(), 1);
        QCOMPARE(hand.at(0).at(0).toULongLong(), 94ull);
        QCOMPARE(hand.at(0).at(1).toBool(), true);
        QCOMPARE(hand.at(0).at(2).toBool(), true);
        QCOMPARE(hand.at(0).at(4).toString(), QStringLiteral("$hand"));
        deliver(client, rtcHandResultEvent(94, true, true, QString(),
                                           QStringLiteral("$hand")));
        QCOMPARE(hand.count(), 1);

        QCOMPARE(client.admitOperationForTest(
                     95, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_hand_lower"),
                     QStringLiteral("!room:example.org")),
                 95ull);
        deliver(client, rtcHandResultEvent(95, false, false,
                                           QStringLiteral("forbidden"),
                                           QString()));
        QCOMPARE(hand.count(), 2);
        QCOMPARE(hand.at(1).at(1).toBool(), false);
        QCOMPARE(hand.at(1).at(2).toBool(), false);
        QCOMPARE(hand.at(1).at(3).toString(), QStringLiteral("forbidden"));
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcNotifyAndReadHandsRefuseWhenTheLedgerIsFull()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        for (quint64 op = 10000; op < 10000 + 512; ++op) {
            QCOMPARE(client.admitOperationForTest(
                         op, matrix::operations::Family::Calls,
                         QStringLiteral("fill")),
                     op);
        }
        const quint64 refused =
            client.operationDiagnosticsForTest().refusedBusy;
        QCOMPARE(client.rtcNotify(QStringLiteral("!room:example.org"),
                                  QStringLiteral("ring"),
                                  QStringLiteral("audio"), 30000,
                                  QStringLiteral("$membership")),
                 0ull);
        QCOMPARE(client.rtcReadRaisedHands(
                     QStringLiteral("!room:example.org")),
                 0ull);
        QCOMPARE(client.operationDiagnosticsForTest().refusedBusy,
                 refused + 2);
    }

    void refusedRtcNotifyAndReadHandsDropTheirLateTypedTerminal()
    {
        QTemporaryDir store;
        QVERIFY(store.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        client.m_rustHandle =
            mx_rust_create(store.path().toUtf8().constData());
        QVERIFY(client.m_rustHandle);
        const auto cleanup = qScopeGuard([&] {
            mx_rust_destroy(client.m_rustHandle);
            client.m_rustHandle = nullptr;
        });
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        QSignalSpy handsReceived(&client, &MatrixClient::rtcHandsReceived);

        quint64 before = client.m_opCounter;
        QCOMPARE(client.rtcNotify(QStringLiteral("!room:example.org"),
                                  QStringLiteral("ring"),
                                  QStringLiteral("audio"), 30000,
                                  QStringLiteral("$membership")),
                 0ull);
        deliver(client, rtcSendResultEvent(before + 1, true, QString(),
                                           QStringLiteral("$event")));

        before = client.m_opCounter;
        QCOMPARE(client.rtcReadRaisedHands(
                     QStringLiteral("!room:example.org")),
                 0ull);
        deliver(client, rtcHandsEvent(before + 1,
                                      QStringLiteral("!room:example.org")));

        QCOMPARE(sendFinished.count(), 0);
        QCOMPARE(handsReceived.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 2ull);
    }

    void rtcHandsTerminalSettlesOnceAndKeepsItsPayload()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     98, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_read_hands"),
                     QStringLiteral("!room:example.org")),
                 98ull);
        QSignalSpy handsReceived(&client, &MatrixClient::rtcHandsReceived);
        deliver(client, rtcHandsEvent(98,
                                      QStringLiteral("!room:example.org")));
        QCOMPARE(handsReceived.count(), 1);
        QCOMPARE(handsReceived.at(0).at(0).toULongLong(), 98ull);
        QCOMPARE(handsReceived.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        const QVariantList hands = handsReceived.at(0).at(2).toList();
        QCOMPARE(hands.size(), 1);
        QCOMPARE(hands.at(0).toMap()
                     .value(QStringLiteral("reactionEventId")).toString(),
                 QStringLiteral("$reaction"));

        deliver(client, rtcHandsEvent(98,
                                      QStringLiteral("!room:example.org")));
        QCOMPARE(handsReceived.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcNotifyTypedTerminalSettlesOnceAfterAdmission()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     99, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_notify"),
                     QStringLiteral("!room:example.org")),
                 99ull);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        QSignalSpy callSend(&client, &MatrixClient::callSendFinished);
        deliver(client, rtcSendResultEvent(99, true, QString(),
                                           QStringLiteral("$event")));
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(sendFinished.at(0).at(0).toULongLong(), 99ull);
        QCOMPARE(sendFinished.at(0).at(1).toBool(), true);
        QCOMPARE(sendFinished.at(0).at(3).toString(),
                 QStringLiteral("$event"));
        QCOMPARE(callSend.count(), 0);

        deliver(client, rtcSendResultEvent(99, true, QString(),
                                           QStringLiteral("$event")));
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcNotifyAndReadHandsGenericFailureUsesTheirFamilySignals()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        QSignalSpy handsReceived(&client, &MatrixClient::rtcHandsReceived);
        QSignalSpy callSend(&client, &MatrixClient::callSendFinished);

        QCOMPARE(client.admitOperationForTest(
                     100, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_notify"),
                     QStringLiteral("!room:example.org")),
                 100ull);
        deliver(client, genericOutcome(100, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(sendFinished.count(), 1);
        QCOMPARE(sendFinished.at(0).at(1).toBool(), false);
        QCOMPARE(sendFinished.at(0).at(2).toString(),
                 QStringLiteral("panicked"));

        QCOMPARE(client.admitOperationForTest(
                     101, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_read_hands"),
                     QStringLiteral("!room:example.org")),
                 101ull);
        deliver(client, genericOutcome(101, QStringLiteral("calls"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("network")));
        QCOMPARE(callSend.count(), 0);
        QCOMPARE(handsReceived.count(), 0);
    }

    void rtcSendGenericFailureUsesTheFamilySignal()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy keySent(&client, &MatrixClient::rtcMediaKeySent);
        QSignalSpy sendFinished(&client, &MatrixClient::rtcSendFinished);
        QSignalSpy hand(&client, &MatrixClient::rtcHandResult);

        QCOMPARE(client.admitOperationForTest(
                     96, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_hand_lower"),
                     QStringLiteral("!room:example.org")),
                 96ull);
        deliver(client, genericOutcome(96, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(hand.count(), 1);
        QCOMPARE(hand.at(0).at(1).toBool(), false);
        QCOMPARE(hand.at(0).at(2).toBool(), false);
        QCOMPARE(hand.at(0).at(3).toString(), QStringLiteral("panicked"));

        QCOMPARE(client.admitOperationForTest(
                     97, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_media_key"),
                     QStringLiteral("!room:example.org")),
                 97ull);
        deliver(client, genericOutcome(97, QStringLiteral("calls"),
                                       QStringLiteral("failed"),
                                       QStringLiteral("timeout")));
        QCOMPARE(keySent.count(), 1);
        QCOMPARE(keySent.at(0).at(1).toBool(), false);
        QCOMPARE(keySent.at(0).at(2).toString(), QStringLiteral("timeout"));
        QCOMPARE(sendFinished.count(), 0);
    }
    void legacyUncorrelatedTerminalsStayWithTheirSingleConsumer()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QString room = QStringLiteral("!legacy:example.org");
        QSignalSpy action(&client, &MatrixClient::roomActionFailed);
        QSignalSpy markRead(&client, &MatrixClient::markRoomReadFailed);
        QSignalSpy advanced(&client, &MatrixClient::readMarkerAdvanced);

        deliver(client, QJsonObject{ { QStringLiteral("type"),
                                       QStringLiteral("room_action_error") },
                                     { QStringLiteral("room_id"), room },
                                     { QStringLiteral("action"),
                                       QStringLiteral("favourite") },
                                     { QStringLiteral("reason"),
                                       QStringLiteral("forbidden") } });
        QCOMPARE(action.count(), 1);
        QCOMPARE(action.at(0).at(0).toString(), QStringLiteral("favourite"));
        QCOMPARE(action.at(0).at(1).toString(), room);

        deliver(client, QJsonObject{ { QStringLiteral("type"),
                                       QStringLiteral("room_action_error") },
                                     { QStringLiteral("room_id"), room },
                                     { QStringLiteral("action"),
                                       QStringLiteral("mark_read") },
                                     { QStringLiteral("reason"),
                                       QStringLiteral("forbidden") } });
        QCOMPARE(markRead.count(), 1);
        QCOMPARE(markRead.at(0).at(0).toString(), room);

        deliver(client, QJsonObject{ { QStringLiteral("type"),
                                       QStringLiteral("read_marker_advanced") },
                                     { QStringLiteral("room_id"), room },
                                     { QStringLiteral("event_id"),
                                       QStringLiteral("$event:example.org") } });
        QCOMPARE(advanced.count(), 1);
        QCOMPARE(advanced.at(0).at(0).toString(), room);
    }

    void requestBackupProgressRefusalReturnsZero()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        const QByteArray path = (dir.path() + QStringLiteral("/store")).toUtf8();
        client.m_rustHandle = mx_rust_create(path.constData());
        QVERIFY(client.m_rustHandle != nullptr);
        QCOMPARE(client.requestBackupProgress(), 0ull);
        mx_rust_destroy(client.m_rustHandle);
        client.m_rustHandle = nullptr;
    }

    void rtcSessionReadFailedUsesTheAdmittedRoom()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QCOMPARE(client.admitOperationForTest(
                     88, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_session"),
                     QStringLiteral("!room:example.org")),
                 88ull);
        QSignalSpy failed(&client, &MatrixClient::rtcSessionReadFailed);
        deliver(client, genericOutcome(88, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(failed.count(), 1);
        QCOMPARE(failed.at(0).at(0).toULongLong(), 88ull);
        QCOMPARE(failed.at(0).at(1).toString(),
                 QStringLiteral("!room:example.org"));
        QCOMPARE(failed.at(0).at(2).toString(), QStringLiteral("panicked"));
        deliver(client, genericOutcome(88, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        QCOMPARE(failed.count(), 1);
        QCOMPARE(client.operationDiagnosticsForTest().duplicate, 1ull);
    }

    void rtcHandsLateTerminalsAfterRetirementAreDropped()
    {
        SettingsManager settings;
        settings.setSecretStore(nullptr);
        RustSdkMatrixClient client(&settings);
        QSignalSpy handsReceived(&client, &MatrixClient::rtcHandsReceived);
        QSignalSpy handsFailed(&client, &MatrixClient::rtcHandsReadFailed);
        const QString room = QStringLiteral("!room:example.org");
        QCOMPARE(client.admitOperationForTest(
                     103, matrix::operations::Family::Calls,
                     QStringLiteral("rtc_read_hands"), room),
                 103ull);
        QCOMPARE(client.m_operations.pending(), 1);
        client.retireOperationsForTest();
        QCOMPARE(client.m_operations.pending(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().detached, 1ull);
        deliver(client, genericOutcome(103, QStringLiteral("calls"),
                                       QStringLiteral("panicked")));
        deliver(client, rtcHandsEvent(103, room));
        QCOMPARE(handsFailed.count(), 0);
        QCOMPARE(handsReceived.count(), 0);
        QCOMPARE(client.operationDiagnosticsForTest().stale, 2ull);
    }

#endif
};

QTEST_MAIN(OperationLedgerTest)
#include "OperationLedgerTest.moc"
