#pragma once

#include "backup/BackupManifest.h"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>

#include <functional>
#include <memory>
#include <utility>
#include <vector>

class SettingsManager;
class QTemporaryDir;

// The SDK key import is a separate system from portable settings; this seam
// lets the controller guard account/generation/op identity without pretending
// the two share a transaction. The production adapter owns the private
// encrypted snapshot until the SDK's blocking work actually finishes.
class PortableBackupKeyImporter : public QObject
{
    Q_OBJECT
public:
    explicit PortableBackupKeyImporter(QObject *parent = nullptr) : QObject(parent) {}

    virtual bool canImport() const = 0;
    // False means the import was not accepted at all. True means the SDK
    // accepted the request and the signals below will settle it.
    virtual bool startImport(quint64 opId, const QByteArray &encryptedKeys,
                             const QString &passphrase) = 0;
    // Authenticates the same bytes through the SDK without importing them.
    virtual bool startAuthenticate(quint64 opId, const QByteArray &encryptedKeys,
                                   const QString &passphrase)
    {
        Q_UNUSED(opId);
        Q_UNUSED(encryptedKeys);
        Q_UNUSED(passphrase);
        return false;
    }

Q_SIGNALS:
    void started(quint64 opId);
    void progress(quint64 opId, int imported, int total);
    void finished(quint64 opId, int imported, int total, int affectedRooms,
                  const QStringList &roomIds);
    void failed(quint64 opId, const QString &category);
    void authenticated(quint64 opId);
    void authenticationFailed(quint64 opId, const QString &category);
};

struct PortableBackupImportTerminal
{
    bool valid = false;
    bool ok = false;
    bool authentication = false;
    int imported = 0;
    int total = 0;
    int affectedRooms = 0;
    QStringList roomIds;
    QString category;
};

// Serialises the single SDK import slot. The bridge's terminal events carry no
// operation id, so a new import is refused until the previous terminal event
// has actually been delivered: a queued result from an earlier import can then
// never be attributed to the next one.
class PortableBackupImportAdapter : public PortableBackupKeyImporter
{
    Q_OBJECT
public:
    using CanStart = std::function<bool()>;
    using Start = std::function<bool(quint64 opId, const QString &path,
                                     const QString &passphrase,
                                     bool authenticateOnly)>;
    using Active = std::function<bool()>;
    using Recover = std::function<PortableBackupImportTerminal(quint64 opId)>;
    using Generation = std::function<quint64()>;
    using ReceiptProbe = std::function<bool(quint64 receipt)>;
    using ReceiptForget = std::function<void(quint64 receipt)>;

    explicit PortableBackupImportAdapter(QObject *parent = nullptr);
    ~PortableBackupImportAdapter() override;

    void setBackend(CanStart canStart, Start start, Active active = {},
                    Recover recover = {}, Generation generation = {});
    // Polls the Rust receipt that survives the old handle and releases it once
    // the retired reader has actually stopped.
    void setRetirementReceipts(ReceiptProbe probe, ReceiptForget forget);

    bool canImport() const override;
    bool startImport(quint64 opId, const QByteArray &encryptedKeys,
                     const QString &passphrase) override;
    bool startAuthenticate(quint64 opId, const QByteArray &encryptedKeys,
                           const QString &passphrase) override;
    // The standalone route shares the same slot so its terminal event cannot
    // be mistaken for a portable import that starts afterwards.
    quint64 startStandaloneImport(const QString &path, const QString &passphrase);
    // The SDK handle is going away: release the slot for the next account and
    // keep any portable snapshot alive until this adapter is destroyed, since
    // the old handle's reader may still be inside the blocking decrypt.
    void retire();
    // A timed-out retirement keeps staging until the reader's receipt proves
    // it stopped; a zero receipt with no join stays fail-closed.
    void releaseRetired(quint64 handleGeneration, bool importJoined,
                        quint64 importReceipt);
    bool idle() const { return m_op == 0; }
    quint64 currentOp() const { return m_op; }
    quint64 generation() const { return m_generation; }

public Q_SLOTS:
    void backendStarted(quint64 opId);
    void backendProgress(quint64 opId, int imported, int total);
    void backendFinished(quint64 opId, int imported, int total, int affectedRooms,
                         const QStringList &roomIds);
    void backendFailed(quint64 opId, const QString &category);
    void backendAuthFinished(quint64 opId);
    void backendAuthFailed(quint64 opId, const QString &category);

private Q_SLOTS:
    void reconcile();

private:
    bool startCrypto(quint64 controllerOp, const QByteArray &encryptedKeys,
                     const QString &passphrase, bool authenticateOnly);
    void settleTerminal(quint64 opId, const PortableBackupImportTerminal &terminal);
    void emitTerminal(quint64 controllerOp, bool ok, bool authentication,
                      int imported, int total, int affectedRooms,
                      const QStringList &roomIds, const QString &category);
    void cleanupStaging(quint64 opId);
    void releaseCompletedReceipts();
    bool hasReceiptWaiter() const;

    CanStart m_canStart;
    Start m_start;
    Active m_active;
    Recover m_recover;
    Generation m_handleGeneration;
    ReceiptProbe m_receiptProbe;
    ReceiptForget m_receiptForget;
    quint64 m_nextOp = 0;
    quint64 m_op = 0;
    quint64 m_controllerOp = 0;
    bool m_authenticateOnly = false;
    bool m_startingStandalone = false;
    quint64 m_stagingOp = 0;
    quint64 m_opHandleGeneration = 0;
    quint64 m_generation = 1;
    quint64 m_opGeneration = 0;
    struct RetiredStaging
    {
        quint64 opId = 0;
        quint64 handleGeneration = 0;
        quint64 importReceipt = 0;
        std::unique_ptr<QTemporaryDir> staging;
    };
    QTimer m_reconcile;
    std::unique_ptr<QTemporaryDir> m_staging;
    std::vector<RetiredStaging> m_retiredStaging;
    // A receipt can be announced before the retired staging is moved aside;
    // keep it keyed by handle generation until then.
    QHash<quint64, quint64> m_pendingReceipts;
};

class PortableBackupController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool previewReady READ previewReady NOTIFY changed)
    Q_PROPERTY(QString state READ state NOTIFY changed)
    Q_PROPERTY(QString keyState READ keyState NOTIFY changed)
    Q_PROPERTY(QString settingsState READ settingsState NOTIFY changed)
    Q_PROPERTY(QString message READ message NOTIFY changed)
    Q_PROPERTY(QString keyMessage READ keyMessage NOTIFY changed)
    Q_PROPERTY(QString settingsMessage READ settingsMessage NOTIFY changed)
    Q_PROPERTY(QString bundleCreatedAt READ bundleCreatedAt NOTIFY changed)
    Q_PROPERTY(QString bundleAppVersion READ bundleAppVersion NOTIFY changed)
    Q_PROPERTY(QString bundleScope READ bundleScope NOTIFY changed)
    Q_PROPERTY(int bundleSelectedRoomCount READ bundleSelectedRoomCount NOTIFY changed)
    Q_PROPERTY(bool bundleHasSettings READ bundleHasSettings NOTIFY changed)
    Q_PROPERTY(QVariantList settingChanges READ settingChanges NOTIFY changed)
    Q_PROPERTY(int settingsRejectedCount READ settingsRejectedCount NOTIFY changed)
    Q_PROPERTY(int settingsUnknownCount READ settingsUnknownCount NOTIFY changed)
    Q_PROPERTY(int keyImported READ keyImported NOTIFY changed)
    Q_PROPERTY(int keyTotal READ keyTotal NOTIFY changed)
    Q_PROPERTY(int keyAffectedRooms READ keyAffectedRooms NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)

public:
    using SettingsApplier = std::function<QStringList(const QVariantMap &)>;
    using KeyPreflight = std::function<bool(const QByteArray &, QString *category)>;

    explicit PortableBackupController(QObject *parent = nullptr);

    void setImporter(PortableBackupKeyImporter *importer);
    void setSettings(SettingsManager *settings);
    // Tests and presentation adapters can replace the settings write; the
    // default writes the validated portable document through SettingsManager.
    void setSettingsApplier(SettingsApplier applier);
    void setKeyPreflight(KeyPreflight preflight);
    void setAccountId(const QString &accountId);
    QString accountId() const { return m_accountId; }
    void setImportTimeoutMs(int ms);

    bool previewReady() const { return m_previewReady; }
    QString state() const { return m_state; }
    QString keyState() const { return m_keyState; }
    QString settingsState() const { return m_settingsState; }
    QString message() const { return m_message; }
    QString keyMessage() const { return m_keyMessage; }
    QString settingsMessage() const { return m_settingsMessage; }
    QString bundleCreatedAt() const { return m_manifest.createdAt; }
    QString bundleAppVersion() const { return m_manifest.appVersion; }
    QString bundleScope() const { return backup::scopeName(m_manifest.scope); }
    int bundleSelectedRoomCount() const { return int(m_manifest.selectedRoomCount); }
    bool bundleHasSettings() const { return !m_settingsBytes.isEmpty(); }
    QVariantList settingChanges() const { return m_changes; }
    int settingsRejectedCount() const { return int(m_preview.rejected.size()); }
    int settingsUnknownCount() const { return int(m_preview.unknown.size()); }
    int keyImported() const { return m_keyImported; }
    int keyTotal() const { return m_keyTotal; }
    int keyAffectedRooms() const { return m_keyAffected; }
    bool busy() const
    {
        return m_keyState == QLatin1String("importing")
            || m_settingsState == QLatin1String("authenticating");
    }

    // Loads and validates the whole bounded bundle. Preview is readable
    // without the passphrase; only the room-key member is encrypted.
    Q_INVOKABLE bool preview(const QUrl &fileUrl);
    // Explicit confirmation. The preview must still belong to this account.
    // Key import success and settings apply are reported separately.
    Q_INVOKABLE bool confirm(const QString &passphrase, bool importKeys,
                             bool applySettings);
    // Before acceptance this discards the preview; after acceptance it stops
    // waiting without claiming the import was undone or retrying it.
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void clear();

Q_SIGNALS:
    void changed();

private Q_SLOTS:
    void onImportStarted(quint64 opId);
    void onImportProgress(quint64 opId, int imported, int total);
    void onImportFinished(quint64 opId, int imported, int total,
                          int affectedRooms, const QStringList &roomIds);
    void onImportFailed(quint64 opId, const QString &category);
    void onAuthenticated(quint64 opId);
    void onAuthenticationFailed(quint64 opId, const QString &category);
    void onTimeout();

private:
    bool loadBundle(const QString &path, QString *category);
    void resetState();
    void setError(const QString &category);
    bool applySettingsNow();
    void skipRequestedSettings();
    void setKeySettled(bool ok, int imported, int total, int affectedRooms);
    bool runMatches() const;

    PortableBackupKeyImporter *m_importer = nullptr;
    SettingsManager *m_settings = nullptr;
    SettingsApplier m_settingsApplier;
    KeyPreflight m_keyPreflight;

    QString m_accountId;
    quint64 m_generation = 1;
    QString m_previewAccountId;
    quint64 m_previewGeneration = 0;

    backup::Manifest m_manifest;
    QByteArray m_keyBytes;
    QByteArray m_settingsBytes;
    backup::SettingsPreview m_preview;
    QVariantList m_changes;
    bool m_previewReady = false;

    QString m_state = QStringLiteral("idle");
    QString m_keyState = QStringLiteral("none");
    QString m_settingsState = QStringLiteral("none");
    QString m_message;
    QString m_keyMessage;
    QString m_settingsMessage;

    quint64 m_nextOp = 0;
    quint64 m_keyOp = 0;
    quint64 m_runGeneration = 0;
    QString m_runAccountId;
    bool m_keySettled = true;
    bool m_keyDetached = false;
    bool m_settingsDetached = false;
    int m_keyImported = 0;
    int m_keyTotal = 0;
    int m_keyAffected = 0;

    QTimer m_timeout;
};
