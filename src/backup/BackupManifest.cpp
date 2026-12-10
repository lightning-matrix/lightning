#include "backup/BackupManifest.h"

#include "app/SettingsManager.h"
#include "update/Version.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QSet>

#include <cmath>

namespace backup {

namespace {

constexpr qint64 kMaxJsonNumber = 9000000000000000LL;

bool validText(const QString &s, int maxLen)
{
    if (s.isEmpty() || s.size() > maxLen)
        return false;
    for (const QChar c : s) {
        if (c.isNull() || c.category() == QChar::Other_Control)
            return false;
    }
    return true;
}

bool integral(const QJsonValue &v, qint64 *out)
{
    if (!v.isDouble())
        return false;
    const double d = v.toDouble();
    if (!std::isfinite(d) || std::floor(d) != d || std::fabs(d) > double(kMaxJsonNumber))
        return false;
    *out = static_cast<qint64>(d);
    return true;
}

bool validIsoTime(const QString &s)
{
    if (!validText(s, 64))
        return false;
    if (QDateTime::fromString(s, Qt::ISODateWithMs).isValid())
        return true;
    return QDateTime::fromString(s, Qt::ISODate).isValid();
}

bool validAppVersion(const QString &s)
{
    return validText(s, 64) && lightning::update::Version::parse(s).has_value();
}

bool isLowerSha256(const QString &s)
{
    if (s.size() != 64)
        return false;
    for (const QChar c : s) {
        const ushort u = c.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f')))
            return false;
    }
    return true;
}

bool knownEntryName(const QString &name)
{
    return name == QLatin1String(kRoomKeysEntryName)
        || name == QLatin1String(kSettingsEntryName);
}

qint64 entryLimit(const QString &name)
{
    if (name == QLatin1String(kRoomKeysEntryName))
        return kMaxKeyExportBytes;
    if (name == QLatin1String(kSettingsEntryName))
        return kMaxSettingsBytes;
    return -1;
}

// Names never leave the fixed set, but reject traversal and drive forms first
// so a reader gets the precise reason.
bool unsafeEntryName(const QString &name)
{
    if (name.isEmpty() || name.size() > kMaxTextLength)
        return true;
    if (name.startsWith(QLatin1Char('/')) || name.contains(QLatin1Char('\\')))
        return true;
    if (name.size() >= 2 && name.at(1) == QLatin1Char(':'))
        return true;
    for (const QChar c : name) {
        if (c.isNull() || c.category() == QChar::Other_Control)
            return true;
    }
    for (const QString &part : name.split(QLatin1Char('/'))) {
        if (part.isEmpty() || part == QLatin1String(".") || part == QLatin1String(".."))
            return true;
    }
    return false;
}

enum class JsonScan { Ok, Duplicate, Invalid };

// QJsonDocument keeps the last duplicate member silently, so a manifest could
// carry one allow-listed value and one different value to another reader.
class KeyScanner
{
public:
    explicit KeyScanner(const QByteArray &bytes)
        : m_bytes(bytes)
    {
    }

    JsonScan scan()
    {
        qsizetype at = 0;
        skipSpace(at);
        const bool valid = scanValue(at, 0);
        skipSpace(at);
        if (m_duplicate)
            return JsonScan::Duplicate;
        if (!valid || at != m_bytes.size())
            return JsonScan::Invalid;
        return JsonScan::Ok;
    }

private:
    bool scanValue(qsizetype &at, int depth)
    {
        if (depth > 64)
            return false;
        skipSpace(at);
        if (at >= m_bytes.size())
            return false;
        const char c = m_bytes.at(at);
        if (c == '{')
            return scanObject(at, depth + 1);
        if (c == '[')
            return scanArray(at, depth + 1);
        if (c == '"')
            return scanString(at);
        return scanScalar(at);
    }

    bool scanObject(qsizetype &at, int depth)
    {
        ++at;
        QSet<QString> keys;
        skipSpace(at);
        if (at < m_bytes.size() && m_bytes.at(at) == '}') {
            ++at;
            return true;
        }
        while (true) {
            skipSpace(at);
            if (at >= m_bytes.size() || m_bytes.at(at) != '"')
                return false;
            const qsizetype begin = at;
            if (!scanString(at))
                return false;
            QString key;
            if (!decodeKey(m_bytes.mid(begin, at - begin), &key))
                return false;
            if (keys.contains(key)) {
                m_duplicate = true;
                return false;
            }
            keys.insert(key);
            skipSpace(at);
            if (at >= m_bytes.size() || m_bytes.at(at) != ':')
                return false;
            ++at;
            if (!scanValue(at, depth))
                return false;
            skipSpace(at);
            if (at >= m_bytes.size())
                return false;
            if (m_bytes.at(at) == '}') {
                ++at;
                return true;
            }
            if (m_bytes.at(at) != ',')
                return false;
            ++at;
        }
    }

    bool scanArray(qsizetype &at, int depth)
    {
        ++at;
        skipSpace(at);
        if (at < m_bytes.size() && m_bytes.at(at) == ']') {
            ++at;
            return true;
        }
        while (true) {
            if (!scanValue(at, depth))
                return false;
            skipSpace(at);
            if (at >= m_bytes.size())
                return false;
            if (m_bytes.at(at) == ']') {
                ++at;
                return true;
            }
            if (m_bytes.at(at) != ',')
                return false;
            ++at;
        }
    }

    bool scanString(qsizetype &at)
    {
        ++at;
        while (at < m_bytes.size()) {
            const char c = m_bytes.at(at);
            if (c == '"') {
                ++at;
                return true;
            }
            if (c == '\\') {
                at += 2;
                continue;
            }
            ++at;
        }
        return false;
    }

    bool scanScalar(qsizetype &at)
    {
        const qsizetype begin = at;
        while (at < m_bytes.size()) {
            const char c = m_bytes.at(at);
            if (c == ',' || c == '}' || c == ']' || c == ' ' || c == '\t' || c == '\n'
                || c == '\r')
                break;
            ++at;
        }
        return at > begin;
    }

    void skipSpace(qsizetype &at)
    {
        while (at < m_bytes.size()) {
            const char c = m_bytes.at(at);
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
                break;
            ++at;
        }
    }

    static bool decodeKey(const QByteArray &literal, QString *key)
    {
        const QJsonDocument document = QJsonDocument::fromJson("[" + literal + "]");
        if (!document.isArray())
            return false;
        const QJsonArray array = document.array();
        if (array.size() != 1 || !array.at(0).isString())
            return false;
        *key = array.at(0).toString();
        return true;
    }

    const QByteArray &m_bytes;
    bool m_duplicate = false;
};

ParseResult fail(const QString &error)
{
    ParseResult r;
    r.error = error;
    return r;
}

bool contains(const QList<Omission> &list, Omission value)
{
    return list.contains(value);
}

}

QString scopeName(Scope scope)
{
    return scope == Scope::SelectedRooms ? QStringLiteral("selected_rooms")
                                         : QStringLiteral("all_rooms");
}

bool scopeFromName(const QString &name, Scope *scope)
{
    if (name == QLatin1String("all_rooms")) {
        *scope = Scope::AllRooms;
        return true;
    }
    if (name == QLatin1String("selected_rooms")) {
        *scope = Scope::SelectedRooms;
        return true;
    }
    return false;
}

QString omissionName(Omission omission)
{
    switch (omission) {
    case Omission::MessageBodies:
        return QStringLiteral("message_bodies");
    case Omission::Media:
        return QStringLiteral("media");
    case Omission::Settings:
        return QStringLiteral("settings");
    case Omission::UnselectedRooms:
        return QStringLiteral("unselected_rooms");
    case Omission::UndecryptableEvents:
        return QStringLiteral("undecryptable_events");
    }
    return {};
}

bool omissionFromName(const QString &name, Omission *omission)
{
    for (const Omission value : { Omission::MessageBodies, Omission::Media, Omission::Settings,
                                  Omission::UnselectedRooms,
                                  Omission::UndecryptableEvents }) {
        if (name == omissionName(value)) {
            *omission = value;
            return true;
        }
    }
    return false;
}

QByteArray sha256Hex(const QByteArray &data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
}

bool makeEntry(const QString &name, const QByteArray &data, Entry *entry, QString *error)
{
    if (!knownEntryName(name)) {
        if (error)
            *error = QStringLiteral("unexpected_entry");
        return false;
    }
    if (data.isEmpty() || data.size() > entryLimit(name)) {
        if (error)
            *error = QStringLiteral("entry_size");
        return false;
    }
    entry->name = name;
    entry->bytes = data.size();
    entry->sha256 = sha256Hex(data);
    return true;
}

bool entryMatches(const Entry &entry, const QByteArray &data, QString *error)
{
    if (data.size() != entry.bytes) {
        if (error)
            *error = QStringLiteral("size");
        return false;
    }
    if (sha256Hex(data) != entry.sha256) {
        if (error)
            *error = QStringLiteral("digest");
        return false;
    }
    return true;
}

QByteArray buildManifest(const Manifest &manifest, QString *error)
{
    if (!validIsoTime(manifest.createdAt) || !validAppVersion(manifest.appVersion)) {
        if (error)
            *error = validIsoTime(manifest.createdAt) ? QStringLiteral("app_version")
                                                      : QStringLiteral("created_at");
        return {};
    }
    QJsonObject root;
    root.insert(QStringLiteral("format"), QString::fromLatin1(kFormat));
    root.insert(QStringLiteral("version"), kVersion);
    root.insert(QStringLiteral("created_at"), manifest.createdAt);
    root.insert(QStringLiteral("app_version"), manifest.appVersion);
    root.insert(QStringLiteral("scope"), scopeName(manifest.scope));
    root.insert(QStringLiteral("selected_room_count"),
                static_cast<double>(manifest.selectedRoomCount));

    QList<Entry> ordered;
    for (const auto &name : { kRoomKeysEntryName, kSettingsEntryName }) {
        for (const Entry &entry : manifest.entries) {
            if (entry.name == QLatin1String(name))
                ordered.append(entry);
        }
    }
    for (const Entry &entry : manifest.entries) {
        if (!knownEntryName(entry.name))
            ordered.append(entry);
    }
    QJsonArray entries;
    for (const Entry &entry : ordered) {
        QJsonObject item;
        item.insert(QStringLiteral("name"), entry.name);
        item.insert(QStringLiteral("bytes"), static_cast<double>(entry.bytes));
        item.insert(QStringLiteral("sha256"), QString::fromLatin1(entry.sha256));
        entries.append(item);
    }
    root.insert(QStringLiteral("entries"), entries);

    QJsonArray omissions;
    for (const Omission omission : manifest.omissions)
        omissions.append(omissionName(omission));
    root.insert(QStringLiteral("omissions"), omissions);

    const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
    const ParseResult checked = parseManifest(bytes);
    if (!checked.ok) {
        if (error)
            *error = checked.error;
        return {};
    }
    return bytes;
}

ParseResult parseManifest(const QByteArray &bytes)
{
    if (bytes.size() > kMaxManifestBytes)
        return fail(QStringLiteral("too_large"));
    if (bytes.trimmed().isEmpty())
        return fail(QStringLiteral("empty"));
    if (KeyScanner(bytes).scan() == JsonScan::Duplicate)
        return fail(QStringLiteral("duplicate_key"));

    QJsonParseError parseError;
    const QJsonDocument parsed = QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError)
        return fail(QStringLiteral("not_json"));
    if (!parsed.isObject())
        return fail(QStringLiteral("not_manifest"));
    const QJsonObject root = parsed.object();

    if (root.value(QStringLiteral("format")).toString() != QLatin1String(kFormat))
        return fail(QStringLiteral("not_manifest"));

    const QJsonValue version = root.value(QStringLiteral("version"));
    qint64 versionNumber = 0;
    if (!integral(version, &versionNumber) || versionNumber < 1)
        return fail(QStringLiteral("version"));
    if (versionNumber > kVersion)
        return fail(QStringLiteral("unsupported_version"));

    static const QSet<QString> allowedFields = {
        QStringLiteral("format"),       QStringLiteral("version"),
        QStringLiteral("created_at"),   QStringLiteral("app_version"),
        QStringLiteral("scope"),        QStringLiteral("selected_room_count"),
        QStringLiteral("entries"),      QStringLiteral("omissions"),
    };
    for (const QString &key : root.keys()) {
        if (!allowedFields.contains(key))
            return fail(QStringLiteral("unexpected_field"));
    }

    Manifest manifest;
    manifest.createdAt = root.value(QStringLiteral("created_at")).toString();
    if (!validIsoTime(manifest.createdAt))
        return fail(QStringLiteral("created_at"));

    manifest.appVersion = root.value(QStringLiteral("app_version")).toString();
    if (!validAppVersion(manifest.appVersion))
        return fail(QStringLiteral("app_version"));

    if (!scopeFromName(root.value(QStringLiteral("scope")).toString(), &manifest.scope))
        return fail(QStringLiteral("scope"));

    qint64 roomCount = 0;
    if (!integral(root.value(QStringLiteral("selected_room_count")), &roomCount)
        || roomCount < 0 || roomCount > kMaxSelectedRoomCount)
        return fail(QStringLiteral("room_count"));
    if (manifest.scope == Scope::AllRooms && roomCount != 0)
        return fail(QStringLiteral("room_count"));
    if (manifest.scope == Scope::SelectedRooms && roomCount == 0)
        return fail(QStringLiteral("selected_rooms_empty"));
    manifest.selectedRoomCount = roomCount;

    const QJsonValue entriesValue = root.value(QStringLiteral("entries"));
    if (!entriesValue.isArray())
        return fail(QStringLiteral("entries"));
    const QJsonArray entries = entriesValue.toArray();
    if (entries.isEmpty() || entries.size() > kMaxEntries)
        return fail(QStringLiteral("entries"));

    QSet<QString> seen;
    bool hasRoomKeys = false;
    bool hasSettings = false;
    for (const QJsonValue &value : entries) {
        if (!value.isObject())
            return fail(QStringLiteral("entry_type"));
        const QJsonObject item = value.toObject();
        static const QSet<QString> allowedEntryFields = {
            QStringLiteral("name"), QStringLiteral("bytes"), QStringLiteral("sha256") };
        for (const QString &key : item.keys()) {
            if (!allowedEntryFields.contains(key))
                return fail(QStringLiteral("unexpected_field"));
        }

        Entry entry;
        entry.name = item.value(QStringLiteral("name")).toString();
        if (unsafeEntryName(entry.name))
            return fail(QStringLiteral("unsafe_name"));
        if (!knownEntryName(entry.name))
            return fail(QStringLiteral("unexpected_entry"));
        if (seen.contains(entry.name))
            return fail(QStringLiteral("duplicate_entry"));
        seen.insert(entry.name);

        qint64 size = 0;
        if (!integral(item.value(QStringLiteral("bytes")), &size) || size < 0
            || size > entryLimit(entry.name))
            return fail(QStringLiteral("entry_size"));
        if (size == 0)
            return fail(QStringLiteral("entry_size"));
        entry.bytes = size;

        const QString digest = item.value(QStringLiteral("sha256")).toString();
        if (!isLowerSha256(digest))
            return fail(QStringLiteral("entry_digest"));
        entry.sha256 = digest.toLatin1();

        if (entry.name == QLatin1String(kRoomKeysEntryName))
            hasRoomKeys = true;
        else
            hasSettings = true;
        manifest.entries.append(entry);
    }
    if (!hasRoomKeys)
        return fail(QStringLiteral("missing_entry"));

    const QJsonValue omissionsValue = root.value(QStringLiteral("omissions"));
    if (!omissionsValue.isArray())
        return fail(QStringLiteral("omissions"));
    const QJsonArray omissions = omissionsValue.toArray();
    if (omissions.size() > kMaxOmissions)
        return fail(QStringLiteral("omissions"));
    QSet<QString> seenOmissions;
    for (const QJsonValue &value : omissions) {
        if (!value.isString())
            return fail(QStringLiteral("omissions"));
        const QString name = value.toString();
        Omission omission;
        if (!omissionFromName(name, &omission))
            return fail(QStringLiteral("omission_unknown"));
        if (seenOmissions.contains(name))
            return fail(QStringLiteral("omissions"));
        seenOmissions.insert(name);
        manifest.omissions.append(omission);
    }
    if (!contains(manifest.omissions, Omission::MessageBodies)
        || !contains(manifest.omissions, Omission::Media))
        return fail(QStringLiteral("omissions"));
    if (contains(manifest.omissions, Omission::Settings) == hasSettings)
        return fail(QStringLiteral("omissions"));
    if (manifest.scope == Scope::AllRooms
        && contains(manifest.omissions, Omission::UnselectedRooms))
        return fail(QStringLiteral("omissions"));

    ParseResult result;
    result.ok = true;
    result.manifest = manifest;
    return result;
}

SettingsPreview previewSettings(const QByteArray &bytes, const QVariantMap &current)
{
    SettingsPreview preview;
    const settingsport::ParseResult parsed = settingsport::parseDocument(bytes);
    if (!parsed.ok) {
        preview.error = parsed.error;
        return preview;
    }
    preview.ok = true;
    preview.document = parsed.doc;
    preview.changes = settingsport::diff(current, parsed.doc.settings);
    preview.rejected = parsed.rejected;
    preview.unknown = parsed.unknown;
    preview.shortcutsRejected = parsed.shortcutsRejected;
    preview.newerVersion = parsed.newerVersion;
    return preview;
}

QByteArray settingsForBackup(const SettingsManager *settings, const QString &appVersion,
                             const QString &exportedAtIso, QString *error)
{
    if (!settings) {
        if (error)
            *error = QStringLiteral("no_settings");
        return {};
    }
    if (!validAppVersion(appVersion)) {
        if (error)
            *error = QStringLiteral("app_version");
        return {};
    }
    if (!validIsoTime(exportedAtIso)) {
        if (error)
            *error = QStringLiteral("exported_at");
        return {};
    }
    settingsport::Document doc;
    doc.settings = settingsport::readSettings(settings, settingsport::Export);
    doc.app = appVersion;
    const QByteArray bytes = settingsport::buildDocument(doc, exportedAtIso);
    if (bytes.size() > kMaxSettingsBytes) {
        if (error)
            *error = QStringLiteral("too_large");
        return {};
    }
    return bytes;
}

}
