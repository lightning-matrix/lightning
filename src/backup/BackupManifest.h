#pragma once

#include "settings/SettingsPortable.h"

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariantMap>

class SettingsManager;

// The recovery bundle is keys plus optional portable settings. Message bodies
// and media are never in it, and the clear manifest must not carry room IDs,
// user IDs, paths or token/account hashes: hashing a predictable Matrix ID
// does not make it anonymous.
namespace backup {

constexpr auto kFormat = "lightning-recovery-bundle";
constexpr int kVersion = 1;
constexpr qint64 kMaxBundleBytes = 64 * 1024 * 1024;
constexpr qint64 kMaxManifestBytes = 256 * 1024;
constexpr qint64 kMaxKeyExportBytes = 60 * 1024 * 1024;
constexpr qint64 kMaxSettingsBytes = settingsport::kMaxFileBytes;
constexpr qint64 kMaxSelectedRoomCount = 1000000;
constexpr int kMaxEntries = 2;
constexpr int kMaxOmissions = 8;
constexpr int kMaxTextLength = 128;

// manifest.json describes the other members; it cannot carry its own digest.
constexpr auto kManifestEntryName = "manifest.json";
constexpr auto kRoomKeysEntryName = "room-keys.txt";
constexpr auto kSettingsEntryName = "settings.json";

enum class Scope { AllRooms, SelectedRooms };

enum class Omission {
    MessageBodies,
    Media,
    Settings,
    UnselectedRooms,
    UndecryptableEvents,
};

QString scopeName(Scope scope);
bool scopeFromName(const QString &name, Scope *scope);
QString omissionName(Omission omission);
bool omissionFromName(const QString &name, Omission *omission);

struct Entry
{
    QString name;
    qint64 bytes = 0;
    QByteArray sha256;
};

struct Manifest
{
    QString createdAt;
    QString appVersion;
    Scope scope = Scope::AllRooms;
    qint64 selectedRoomCount = 0;
    QList<Entry> entries;
    QList<Omission> omissions;
};

struct ParseResult
{
    bool ok = false;
    QString error;
    Manifest manifest;
};

QByteArray sha256Hex(const QByteArray &data);

bool makeEntry(const QString &name, const QByteArray &data, Entry *entry,
               QString *error = nullptr);
// Checksums detect corruption and file mismatch, not malicious authorship.
bool entryMatches(const Entry &entry, const QByteArray &data, QString *error = nullptr);

QByteArray buildManifest(const Manifest &manifest, QString *error = nullptr);
ParseResult parseManifest(const QByteArray &bytes);

// The optional settings.json member is an ordinary portable-settings document.
// The preview goes through SettingsPortable's allow-list and range checks; it
// never exposes raw QSettings keys.
struct SettingsPreview
{
    bool ok = false;
    QString error;
    settingsport::Document document;
    QList<settingsport::Change> changes;
    QMap<QString, QString> rejected;
    QStringList unknown;
    QStringList shortcutsRejected;
    bool newerVersion = false;
};
SettingsPreview previewSettings(const QByteArray &bytes, const QVariantMap &current);

// Only Export-flagged settings enter a bundle; the writer never dumps QSettings.
QByteArray settingsForBackup(const SettingsManager *settings, const QString &appVersion,
                             const QString &exportedAtIso, QString *error = nullptr);

}
