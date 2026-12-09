#include "app/SettingsManager.h"
#include "backup/BackupManifest.h"
#include "settings/SettingsPortable.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QPair>
#include <QRandomGenerator>
#include <QSettings>
#include <QTemporaryDir>
#include <QtTest>

using namespace backup;

namespace {

const QByteArray kRoomKeys = QByteArrayLiteral("not-a-real-encrypted-key-export");
const QByteArray kDigest = QByteArrayLiteral(
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");

QByteArray settingsDocument()
{
    settingsport::Document doc;
    doc.settings.insert(QStringLiteral("textScale"), 120);
    doc.settings.insert(QStringLiteral("reducedMotion"), true);
    doc.app = QStringLiteral("0.10.7");
    return settingsport::buildDocument(doc, QStringLiteral("2026-11-29T12:00:00Z"));
}

Manifest validManifest(bool withSettings = false)
{
    Manifest manifest;
    manifest.createdAt = QStringLiteral("2026-11-29T12:00:00Z");
    manifest.appVersion = QStringLiteral("0.10.7");
    manifest.scope = Scope::AllRooms;
    manifest.selectedRoomCount = 0;
    manifest.omissions = { Omission::MessageBodies, Omission::Media, Omission::Settings };

    Entry keys;
    makeEntry(QString::fromLatin1(kRoomKeysEntryName), kRoomKeys, &keys);
    manifest.entries.append(keys);

    if (withSettings) {
        Entry settings;
        makeEntry(QString::fromLatin1(kSettingsEntryName), settingsDocument(), &settings);
        manifest.entries.append(settings);
        manifest.omissions.removeAll(Omission::Settings);
    }
    return manifest;
}

QJsonObject validObject(bool withSettings = false)
{
    QString error;
    const QByteArray bytes = buildManifest(validManifest(withSettings), &error);
    return QJsonDocument::fromJson(bytes).object();
}

QByteArray encoded(const QJsonObject &object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Indented);
}

ParseResult parsed(const QJsonObject &object)
{
    return parseManifest(encoded(object));
}

QJsonObject entryObject(const QJsonObject &root, const QString &name)
{
    const QJsonArray entries = root.value(QStringLiteral("entries")).toArray();
    for (const QJsonValue &value : entries) {
        const QJsonObject entry = value.toObject();
        if (entry.value(QStringLiteral("name")).toString() == name)
            return entry;
    }
    return {};
}

void setEntry(QJsonObject &root, const QString &name, const QJsonObject &entry)
{
    QJsonArray entries = root.value(QStringLiteral("entries")).toArray();
    for (int i = 0; i < entries.size(); ++i) {
        if (entries.at(i).toObject().value(QStringLiteral("name")).toString() == name) {
            entries.replace(i, entry);
            root.insert(QStringLiteral("entries"), entries);
            return;
        }
    }
}

QJsonArray stringArray(const QStringList &values)
{
    QJsonArray array;
    for (const QString &value : values)
        array.append(value);
    return array;
}

}

class BackupManifestTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(QStringLiteral("BackupManifestTest"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_configHome.path());
    }

    void sha256IsTheStandardVector()
    {
        QCOMPARE(sha256Hex(QByteArrayLiteral("abc")),
                 QByteArrayLiteral(
                     "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    }

    void allRoomsManifestRoundTrips()
    {
        QString error;
        const QByteArray bytes = buildManifest(validManifest(), &error);
        QVERIFY2(!bytes.isEmpty(), qPrintable(error));
        QCOMPARE(bytes.size() <= kMaxManifestBytes, true);

        const ParseResult result = parseManifest(bytes);
        QVERIFY2(result.ok, qPrintable(result.error));
        QCOMPARE(result.manifest.createdAt, QStringLiteral("2026-11-29T12:00:00Z"));
        QCOMPARE(result.manifest.appVersion, QStringLiteral("0.10.7"));
        QCOMPARE(result.manifest.scope, Scope::AllRooms);
        QCOMPARE(result.manifest.selectedRoomCount, qint64(0));
        QCOMPARE(result.manifest.entries.size(), 1);
        QCOMPARE(result.manifest.entries.first().name,
                 QString::fromLatin1(kRoomKeysEntryName));
        QCOMPARE(result.manifest.entries.first().bytes, qint64(kRoomKeys.size()));
        QCOMPARE(result.manifest.entries.first().sha256, sha256Hex(kRoomKeys));
        QCOMPARE(result.manifest.omissions.size(), 3);
        QVERIFY(result.manifest.omissions.contains(Omission::MessageBodies));
        QVERIFY(result.manifest.omissions.contains(Omission::Media));
        QVERIFY(result.manifest.omissions.contains(Omission::Settings));

        const QJsonObject root = QJsonDocument::fromJson(bytes).object();
        const QStringList keys = root.keys();
        QCOMPARE(keys.size(), 8);
        for (const char *allowed : { "format", "version", "created_at", "app_version", "scope",
                                     "selected_room_count", "entries", "omissions" })
            QVERIFY2(keys.contains(QString::fromLatin1(allowed)), allowed);
        for (const char *forbidden : { "room_id", "user_id", "mxid", "account_hash", "path",
                                       "access_token", "refresh_token", "device_key" })
            QVERIFY2(!bytes.contains(forbidden), forbidden);
    }

    void selectedRoomsManifestRoundTrips()
    {
        Manifest manifest = validManifest(true);
        manifest.scope = Scope::SelectedRooms;
        manifest.selectedRoomCount = 3;
        QString error;
        const QByteArray bytes = buildManifest(manifest, &error);
        QVERIFY2(!bytes.isEmpty(), qPrintable(error));
        const ParseResult result = parseManifest(bytes);
        QVERIFY2(result.ok, qPrintable(result.error));
        QCOMPARE(result.manifest.scope, Scope::SelectedRooms);
        QCOMPARE(result.manifest.selectedRoomCount, qint64(3));
    }

    void settingsEntryAndOmissionMustAgree()
    {
        QJsonObject root = validObject(true);
        ParseResult result = parsed(root);
        QVERIFY2(result.ok, qPrintable(result.error));

        root.insert(QStringLiteral("omissions"),
                    stringArray({ QStringLiteral("message_bodies"), QStringLiteral("media"),
                                  QStringLiteral("settings") }));
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("omissions"));

        root = validObject();
        root.insert(QStringLiteral("omissions"),
                    stringArray({ QStringLiteral("message_bodies"), QStringLiteral("media") }));
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("omissions"));
    }

    void unknownTopLevelFieldsAreRejected()
    {
        const QList<QPair<QString, QString>> hostile = {
            { QStringLiteral("userId"), QStringLiteral("@alice:example.org") },
            { QStringLiteral("roomId"), QStringLiteral("!abcdef:example.org") },
            { QStringLiteral("accessToken"), QStringLiteral("syt_YWxpY2U_abc123") },
            { QStringLiteral("refreshToken"), QStringLiteral("syt_refresh_abc123") },
            { QStringLiteral("accountHash"),
              QStringLiteral("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef") },
            { QStringLiteral("path"),
              QStringLiteral("/home/alice/.local/share/MatrixClient/store") },
            { QStringLiteral("deviceKeys"), QStringLiteral("curve25519+ed25519") },
            { QStringLiteral("mxid"), QStringLiteral("@alice:example.org") },
        };
        for (const auto &entry : hostile) {
            QJsonObject root = validObject();
            root.insert(entry.first, entry.second);
            const ParseResult result = parsed(root);
            QVERIFY2(!result.ok, qPrintable(entry.first));
            QCOMPARE(result.error, QStringLiteral("unexpected_field"));
        }
    }

    void unknownEntryFieldsAreRejected()
    {
        QJsonObject root = validObject();
        QJsonObject entry = entryObject(root, QString::fromLatin1(kRoomKeysEntryName));
        entry.insert(QStringLiteral("path"), QStringLiteral("/home/user/keys"));
        setEntry(root, QString::fromLatin1(kRoomKeysEntryName), entry);
        const ParseResult result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("unexpected_field"));
    }

    void wrongFormatIsRejected()
    {
        QJsonObject root = validObject();
        root.insert(QStringLiteral("format"), QStringLiteral("lightning-backup"));
        ParseResult result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("not_manifest"));

        root.remove(QStringLiteral("format"));
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("not_manifest"));
    }

    void unknownCriticalVersionIsRejected()
    {
        QJsonObject root = validObject();
        root.insert(QStringLiteral("version"), 2);
        ParseResult result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("unsupported_version"));

        for (const QJsonValue &version : { QJsonValue(0), QJsonValue(-1), QJsonValue(1.5),
                                           QJsonValue(QStringLiteral("1")) }) {
            root = validObject();
            root.insert(QStringLiteral("version"), version);
            result = parsed(root);
            QVERIFY(!result.ok);
            QCOMPARE(result.error, QStringLiteral("version"));
        }

        root = validObject();
        root.remove(QStringLiteral("version"));
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("version"));
    }

    void metadataIsValidated()
    {
        QJsonObject root = validObject();
        root.remove(QStringLiteral("created_at"));
        ParseResult result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("created_at"));

        root = validObject();
        root.insert(QStringLiteral("created_at"), QStringLiteral("yesterday"));
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("created_at"));

        root = validObject();
        root.insert(QStringLiteral("app_version"), QString(65, QLatin1Char('1')));
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("app_version"));

        root = validObject();
        root.insert(QStringLiteral("app_version"), QStringLiteral("0.10.7\n"));
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("app_version"));

        Manifest manifest = validManifest();
        manifest.createdAt = QStringLiteral("yesterday");
        QString error;
        QVERIFY(buildManifest(manifest, &error).isEmpty());
        QCOMPARE(error, QStringLiteral("created_at"));

        manifest = validManifest();
        manifest.appVersion = QStringLiteral("@alice:example.org");
        error.clear();
        QVERIFY(buildManifest(manifest, &error).isEmpty());
        QCOMPARE(error, QStringLiteral("app_version"));
    }

    void appVersionAcceptsStableAndDevelopmentVersions()
    {
        for (const char *version : { "0.10.7", "0.11.0-dev.1", "0.11.0-rc1+build.7" }) {
            Manifest manifest = validManifest();
            manifest.appVersion = QString::fromLatin1(version);
            QString error;
            const QByteArray bytes = buildManifest(manifest, &error);
            QVERIFY2(!bytes.isEmpty(), qPrintable(error));
            const ParseResult result = parseManifest(bytes);
            QVERIFY2(result.ok, qPrintable(result.error));
            QCOMPARE(result.manifest.appVersion, QString::fromLatin1(version));
        }
    }

    void appVersionRejectsUnsupportedForms()
    {
        for (const char *version : { "", "0.10", "v0.10.7", "0.10.7 ", "01.10.7", "0.10.7-",
                                     "0.10.7+", "@alice:example.org",
                                     "/home/alice/lightning", "syt_YWxpY2U_abc123" }) {
            QJsonObject root = validObject();
            root.insert(QStringLiteral("app_version"), QString::fromLatin1(version));
            const ParseResult result = parsed(root);
            QVERIFY2(!result.ok, version);
            QCOMPARE(result.error, QStringLiteral("app_version"));
        }
    }

    void duplicateJsonKeysAreRejected()
    {
        ParseResult result = parseManifest(QByteArrayLiteral(
            "{\"format\":\"lightning-recovery-bundle\",\"version\":1,\"version\":2}"));
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("duplicate_key"));

        result = parseManifest(QByteArrayLiteral(
            "{\"format\":\"lightning-recovery-bundle\",\"version\":1,"
            "\"entries\":[],\"entries\":[]}"));
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("duplicate_key"));

        result = parseManifest(QByteArrayLiteral(
            "{\"format\":\"lightning-recovery-bundle\",\"version\":1,"
            "\"entries\":[{\"name\":\"room-keys.txt\",\"name\":\"settings.json\"}]}"));
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("duplicate_key"));

        result = parseManifest(QByteArrayLiteral(
            "{\"format\":\"lightning-recovery-bundle\",\"version\":1,\"a\\u0062\":1,\"ab\":2}"));
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("duplicate_key"));
    }

    void scopeAndRoomCountAreValidated()
    {
        QJsonObject root = validObject();
        root.insert(QStringLiteral("scope"), QStringLiteral("rooms"));
        ParseResult result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("scope"));

        root = validObject();
        root.insert(QStringLiteral("selected_room_count"), 2);
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("room_count"));

        root = validObject();
        root.insert(QStringLiteral("scope"), QStringLiteral("selected_rooms"));
        root.insert(QStringLiteral("selected_room_count"), 0);
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("selected_rooms_empty"));

        root = validObject();
        root.insert(QStringLiteral("scope"), QStringLiteral("selected_rooms"));
        root.insert(QStringLiteral("selected_room_count"), 7);
        result = parsed(root);
        QVERIFY2(result.ok, qPrintable(result.error));

        root.insert(QStringLiteral("selected_room_count"), -1);
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("room_count"));

        root.insert(QStringLiteral("selected_room_count"), 1.5);
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("room_count"));
    }

    void entriesArrayIsRequiredAndBounded()
    {
        QJsonObject root = validObject();
        root.remove(QStringLiteral("entries"));
        ParseResult result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("entries"));

        root = validObject();
        root.insert(QStringLiteral("entries"), QJsonArray());
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("entries"));

        root = validObject(true);
        QJsonArray entries = root.value(QStringLiteral("entries")).toArray();
        entries.append(entries.at(0));
        root.insert(QStringLiteral("entries"), entries);
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("entries"));

        root = validObject();
        root.insert(QStringLiteral("entries"), QStringLiteral("room-keys.txt"));
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("entries"));

        root = validObject();
        root.insert(QStringLiteral("entries"), QJsonArray{ QJsonValue(1) });
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("entry_type"));
    }

    void roomKeysEntryIsRequiredExactlyOnce()
    {
        QJsonObject root = validObject(true);
        root.insert(QStringLiteral("omissions"),
                    stringArray({ QStringLiteral("message_bodies"), QStringLiteral("media") }));
        root.remove(QStringLiteral("entries"));
        QJsonArray onlySettings;
        onlySettings.append(entryObject(validObject(true), QString::fromLatin1(kSettingsEntryName)));
        root.insert(QStringLiteral("entries"), onlySettings);
        ParseResult result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("missing_entry"));

        root = validObject();
        QJsonArray entries = root.value(QStringLiteral("entries")).toArray();
        entries.append(entries.at(0));
        root.insert(QStringLiteral("entries"), entries);
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("duplicate_entry"));

        root = validObject(true);
        const QJsonObject settingsEntry =
            entryObject(validObject(true), QString::fromLatin1(kSettingsEntryName));
        root.insert(QStringLiteral("entries"), QJsonArray{ settingsEntry, settingsEntry });
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("duplicate_entry"));
    }

    void unexpectedEntryNamesAreRejected()
    {
        for (const char *name : { "avatar.png", "manifest.json", "room-keys.txt.bak" }) {
            QJsonObject root = validObject();
            QJsonObject entry = entryObject(root, QString::fromLatin1(kRoomKeysEntryName));
            entry.insert(QStringLiteral("name"), QString::fromLatin1(name));
            root.insert(QStringLiteral("entries"), QJsonArray{ entry });
            const ParseResult result = parsed(root);
            QVERIFY2(!result.ok, name);
            QCOMPARE(result.error, QStringLiteral("unexpected_entry"));
        }
    }

    void unsafeEntryNamesAreRejected()
    {
        for (const char *name : { "../room-keys.txt", "/room-keys.txt", "C:room-keys.txt",
                                  "room\\keys.txt" }) {
            QJsonObject root = validObject();
            QJsonObject entry = entryObject(root, QString::fromLatin1(kRoomKeysEntryName));
            entry.insert(QStringLiteral("name"), QString::fromLatin1(name));
            root.insert(QStringLiteral("entries"), QJsonArray{ entry });
            const ParseResult result = parsed(root);
            QVERIFY2(!result.ok, name);
            QCOMPARE(result.error, QStringLiteral("unsafe_name"));
        }
    }

    void entrySizesAreBounded()
    {
        const QList<QJsonValue> sizes = {
            QJsonValue(0), QJsonValue(-1), QJsonValue(1.5),
            QJsonValue(double(kMaxKeyExportBytes + 1)), QJsonValue(QStringLiteral("12")),
        };
        for (const QJsonValue &size : sizes) {
            QJsonObject root = validObject();
            QJsonObject entry = entryObject(root, QString::fromLatin1(kRoomKeysEntryName));
            entry.insert(QStringLiteral("bytes"), size);
            setEntry(root, QString::fromLatin1(kRoomKeysEntryName), entry);
            const ParseResult result = parsed(root);
            QVERIFY(!result.ok);
            QCOMPARE(result.error, QStringLiteral("entry_size"));
        }

        QJsonObject root = validObject(true);
        QJsonObject entry = entryObject(root, QString::fromLatin1(kSettingsEntryName));
        entry.insert(QStringLiteral("bytes"), double(kMaxSettingsBytes + 1));
        setEntry(root, QString::fromLatin1(kSettingsEntryName), entry);
        const ParseResult result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("entry_size"));
    }

    void entrySizesAcceptTheExactLimit()
    {
        QJsonObject root = validObject();
        QJsonObject entry = entryObject(root, QString::fromLatin1(kRoomKeysEntryName));
        entry.insert(QStringLiteral("bytes"), double(kMaxKeyExportBytes));
        setEntry(root, QString::fromLatin1(kRoomKeysEntryName), entry);
        ParseResult result = parsed(root);
        QVERIFY2(result.ok, qPrintable(result.error));
        QCOMPARE(result.manifest.entries.first().bytes, kMaxKeyExportBytes);

        root = validObject(true);
        entry = entryObject(root, QString::fromLatin1(kSettingsEntryName));
        entry.insert(QStringLiteral("bytes"), double(kMaxSettingsBytes));
        setEntry(root, QString::fromLatin1(kSettingsEntryName), entry);
        result = parsed(root);
        QVERIFY2(result.ok, qPrintable(result.error));
    }

    void manifestSizeBoundaryIsExact()
    {
        QString error;
        const QByteArray valid = buildManifest(validManifest(), &error);
        QVERIFY2(!valid.isEmpty(), qPrintable(error));
        QVERIFY(valid.size() <= kMaxManifestBytes);

        QByteArray atLimit = valid;
        atLimit.append(QByteArray(kMaxManifestBytes - valid.size(), ' '));
        QCOMPARE(atLimit.size(), qsizetype(kMaxManifestBytes));
        ParseResult result = parseManifest(atLimit);
        QVERIFY2(result.ok, qPrintable(result.error));

        QByteArray overLimit = atLimit;
        overLimit.append(' ');
        result = parseManifest(overLimit);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("too_large"));
    }

    void manifestFuzzSmokeIsBounded()
    {
        QString error;
        const QByteArray seed = buildManifest(validManifest(true), &error);
        QVERIFY2(!seed.isEmpty(), qPrintable(error));

        QRandomGenerator rng(0x5EED);
        for (int i = 0; i < 256; ++i) {
            QByteArray mutated = seed;
            const int flips = 1 + int(rng.bounded(3));
            for (int f = 0; f < flips; ++f)
                mutated[int(rng.bounded(quint32(mutated.size())))] ^=
                    char(1u << rng.bounded(8));
            const ParseResult result = parseManifest(mutated);
            if (!result.ok)
                continue;
            QVERIFY(result.manifest.entries.size() >= 1);
            QVERIFY(result.manifest.entries.size() <= kMaxEntries);
            QVERIFY(result.manifest.omissions.size() <= kMaxOmissions);
            for (const Entry &entry : result.manifest.entries) {
                QVERIFY(entry.bytes > 0);
                QVERIFY(entry.bytes <= kMaxKeyExportBytes);
            }
        }
    }

    void entryDigestMustBeLowercaseHex()
    {
        for (const QByteArray &digest : { QByteArrayLiteral("0123456789ABCDEF0123456789ABCDEF"
                                                            "0123456789ABCDEF0123456789ABCDEF"),
                                          QByteArrayLiteral("0123"),
                                          QByteArrayLiteral("z123456789abcdef0123456789abcdef"
                                                            "0123456789abcdef0123456789abcdef"),
                                          QByteArray() }) {
            QJsonObject root = validObject();
            QJsonObject entry = entryObject(root, QString::fromLatin1(kRoomKeysEntryName));
            entry.insert(QStringLiteral("sha256"), QString::fromLatin1(digest));
            setEntry(root, QString::fromLatin1(kRoomKeysEntryName), entry);
            const ParseResult result = parsed(root);
            QVERIFY(!result.ok);
            QCOMPARE(result.error, QStringLiteral("entry_digest"));
        }
    }

    void entryMatchesDetectsCorruption()
    {
        Entry entry;
        QString error;
        QVERIFY(makeEntry(QString::fromLatin1(kRoomKeysEntryName), kRoomKeys, &entry, &error));
        QVERIFY2(entryMatches(entry, kRoomKeys, &error), qPrintable(error));

        error.clear();
        QVERIFY(!entryMatches(entry, kRoomKeys + "x", &error));
        QCOMPARE(error, QStringLiteral("size"));

        error.clear();
        QVERIFY(!entryMatches(entry, QByteArray(kRoomKeys.size(), 'x'), &error));
        QCOMPARE(error, QStringLiteral("digest"));
    }

    void writtenMembersMatchTheManifestBeforePreview()
    {
        QString error;
        const QByteArray bytes = buildManifest(validManifest(true), &error);
        QVERIFY2(!bytes.isEmpty(), qPrintable(error));
        const ParseResult result = parseManifest(bytes);
        QVERIFY2(result.ok, qPrintable(result.error));
        QCOMPARE(result.manifest.entries.size(), 2);

        for (const Entry &entry : result.manifest.entries) {
            const QByteArray data = entry.name == QLatin1String(kRoomKeysEntryName)
                ? kRoomKeys : settingsDocument();
            QVERIFY2(!data.isEmpty(), qPrintable(entry.name));
            QVERIFY2(entryMatches(entry, data, &error), qPrintable(error));
        }

        const SettingsPreview preview = previewSettings(settingsDocument(), {});
        QVERIFY2(preview.ok, qPrintable(preview.error));
        QCOMPARE(preview.document.settings.value(QStringLiteral("textScale")).toInt(), 120);
    }

    void omissionsAreEnumAndHonest()
    {
        QJsonObject root = validObject();
        root.insert(QStringLiteral("omissions"),
                    stringArray({ QStringLiteral("message_bodies"), QStringLiteral("media"),
                                  QStringLiteral("attachments") }));
        ParseResult result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("omission_unknown"));

        root = validObject();
        root.insert(QStringLiteral("omissions"),
                    stringArray({ QStringLiteral("message_bodies"), QStringLiteral("media"),
                                  QStringLiteral("settings"), QStringLiteral("settings") }));
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("omissions"));

        root = validObject();
        root.insert(QStringLiteral("omissions"),
                    stringArray({ QStringLiteral("media"), QStringLiteral("settings") }));
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("omissions"));

        root = validObject();
        root.insert(QStringLiteral("omissions"),
                    stringArray({ QStringLiteral("message_bodies"),
                                  QStringLiteral("settings") }));
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("omissions"));

        root = validObject();
        root.insert(QStringLiteral("omissions"),
                    stringArray({ QStringLiteral("message_bodies"), QStringLiteral("media"),
                                  QStringLiteral("settings"), QStringLiteral("unselected_rooms"),
                                  QStringLiteral("undecryptable_events") }));
        result = parsed(root);
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("omissions"));

        root = validObject();
        root.insert(QStringLiteral("scope"), QStringLiteral("selected_rooms"));
        root.insert(QStringLiteral("selected_room_count"), 2);
        root.insert(QStringLiteral("omissions"),
                    stringArray({ QStringLiteral("message_bodies"), QStringLiteral("media"),
                                  QStringLiteral("settings"), QStringLiteral("unselected_rooms") }));
        result = parsed(root);
        QVERIFY2(result.ok, qPrintable(result.error));
    }

    void oversizedManifestIsRejectedBeforeParsing()
    {
        const ParseResult result = parseManifest(QByteArray(kMaxManifestBytes + 1, 'x'));
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("too_large"));
    }

    void nonJsonInputIsRejected()
    {
        ParseResult result = parseManifest(QByteArrayLiteral("not json"));
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("not_json"));

        result = parseManifest(QByteArrayLiteral("[]"));
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("not_manifest"));

        result = parseManifest(QByteArrayLiteral("{}"));
        QVERIFY(!result.ok);
        QCOMPARE(result.error, QStringLiteral("not_manifest"));
    }

    void buildRefusesInvalidRequests()
    {
        Manifest manifest = validManifest();
        manifest.scope = Scope::SelectedRooms;
        manifest.selectedRoomCount = 0;
        QString error;
        QVERIFY(buildManifest(manifest, &error).isEmpty());
        QCOMPARE(error, QStringLiteral("selected_rooms_empty"));

        manifest = validManifest();
        manifest.omissions.removeAll(Omission::Media);
        error.clear();
        QVERIFY(buildManifest(manifest, &error).isEmpty());
        QCOMPARE(error, QStringLiteral("omissions"));

        Entry entry;
        error.clear();
        QVERIFY(!makeEntry(QStringLiteral("avatar.png"), kRoomKeys, &entry, &error));
        QCOMPARE(error, QStringLiteral("unexpected_entry"));

        error.clear();
        QVERIFY(!makeEntry(QString::fromLatin1(kRoomKeysEntryName), QByteArray(), &entry,
                           &error));
        QCOMPARE(error, QStringLiteral("entry_size"));
    }

    void settingsPreviewUsesThePortableAllowList()
    {
        QJsonObject hostileSettings;
        hostileSettings.insert(QStringLiteral("theme"), 3);
        hostileSettings.insert(QStringLiteral("textScale"), 9999);
        hostileSettings.insert(QStringLiteral("reducedMotion"), QStringLiteral("yes"));
        hostileSettings.insert(QStringLiteral("accessToken"), QStringLiteral("redacted"));
        hostileSettings.insert(QStringLiteral("downloadFolder"), QStringLiteral("/home/user"));
        hostileSettings.insert(QStringLiteral("userId"), QStringLiteral("@alice:example.org"));
        hostileSettings.insert(QStringLiteral("roomId"), QStringLiteral("!abcdef:example.org"));
        hostileSettings.insert(QStringLiteral("refreshToken"), QStringLiteral("syt_refresh_abc123"));

        QJsonObject root;
        root.insert(QStringLiteral("format"), QStringLiteral("lightning-settings"));
        root.insert(QStringLiteral("version"), 2);
        root.insert(QStringLiteral("app"), QStringLiteral("0.10.7"));
        root.insert(QStringLiteral("settings"), hostileSettings);

        QVariantMap current;
        current.insert(QStringLiteral("theme"), 0);
        const SettingsPreview preview = previewSettings(encoded(root), current);
        QVERIFY2(preview.ok, qPrintable(preview.error));
        QCOMPARE(preview.rejected.value(QStringLiteral("textScale")),
                 QStringLiteral("range"));
        QCOMPARE(preview.rejected.value(QStringLiteral("reducedMotion")),
                 QStringLiteral("type"));
        QVERIFY(preview.unknown.contains(QStringLiteral("accessToken")));
        QVERIFY(preview.unknown.contains(QStringLiteral("downloadFolder")));
        QVERIFY(preview.unknown.contains(QStringLiteral("userId")));
        QVERIFY(preview.unknown.contains(QStringLiteral("roomId")));
        QVERIFY(preview.unknown.contains(QStringLiteral("refreshToken")));
        QVERIFY(!preview.document.settings.contains(QStringLiteral("accessToken")));
        QVERIFY(!preview.document.settings.contains(QStringLiteral("downloadFolder")));
        QVERIFY(!preview.document.settings.contains(QStringLiteral("userId")));
        QVERIFY(!preview.document.settings.contains(QStringLiteral("roomId")));
        QVERIFY(!preview.document.settings.contains(QStringLiteral("refreshToken")));
        QVERIFY(!preview.document.settings.contains(QStringLiteral("textScale")));
        QVERIFY(!preview.document.settings.contains(QStringLiteral("reducedMotion")));
        QCOMPARE(preview.changes.size(), 1);
        QCOMPARE(preview.changes.first().name, QStringLiteral("theme"));
        QCOMPARE(preview.changes.first().to.toInt(), 3);
    }

    void settingsPreviewRejectsNonPortableInput()
    {
        SettingsPreview preview = previewSettings(QByteArrayLiteral("{}"), {});
        QVERIFY(!preview.ok);
        QCOMPARE(preview.error, QStringLiteral("not_settings"));

        preview = previewSettings(QByteArray(settingsport::kMaxFileBytes + 1, 'x'), {});
        QVERIFY(!preview.ok);
        QCOMPARE(preview.error, QStringLiteral("too_large"));
    }

    void settingsForBackupUsesTheValidatedExport()
    {
        QSettings().clear();
        SettingsManager settings;
        settings.setTextScale(130);
        QSettings().setValue(QStringLiteral("accessToken"), QStringLiteral("redacted"));
        QSettings().setValue(QStringLiteral("downloadFolder"), QStringLiteral("/home/user"));

        QString error;
        const QByteArray bytes = settingsForBackup(&settings, QStringLiteral("0.10.7"),
                                                   QStringLiteral("2026-11-29T12:00:00Z"),
                                                   &error);
        QVERIFY2(!bytes.isEmpty(), qPrintable(error));
        QVERIFY(bytes.size() <= kMaxSettingsBytes);
        QVERIFY(!bytes.contains("accessToken"));
        QVERIFY(!bytes.contains("downloadFolder"));

        const settingsport::ParseResult result = settingsport::parseDocument(bytes);
        QVERIFY2(result.ok, qPrintable(result.error));
        QCOMPARE(result.doc.settings.value(QStringLiteral("textScale")).toInt(), 130);
        QCOMPARE(result.doc.app, QStringLiteral("0.10.7"));

        const QByteArray devBytes = settingsForBackup(
            &settings, QStringLiteral("0.11.0-dev.1"),
            QStringLiteral("2026-11-29T12:00:00Z"), &error);
        QVERIFY2(!devBytes.isEmpty(), qPrintable(error));
        QCOMPARE(settingsport::parseDocument(devBytes).doc.app,
                 QStringLiteral("0.11.0-dev.1"));

        error.clear();
        QVERIFY(settingsForBackup(&settings, QStringLiteral("@alice:example.org"),
                                  QStringLiteral("2026-11-29T12:00:00Z"), &error)
                    .isEmpty());
        QCOMPARE(error, QStringLiteral("app_version"));

        error.clear();
        QVERIFY(settingsForBackup(&settings, QStringLiteral("0.11.0-dev.1"),
                                  QStringLiteral("/home/alice"), &error)
                    .isEmpty());
        QCOMPARE(error, QStringLiteral("exported_at"));

        error.clear();
        QVERIFY(settingsForBackup(nullptr, QStringLiteral("0.10.7"), QString(), &error).isEmpty());
        QCOMPARE(error, QStringLiteral("no_settings"));
    }

private:
    QTemporaryDir m_configHome;
};

QTEST_GUILESS_MAIN(BackupManifestTest)
#include "BackupManifestTest.moc"
