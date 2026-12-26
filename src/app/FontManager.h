#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariantList>
#include <QVersionNumber>

class SettingsManager;

class FontManager : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QStringList bundledFamilies READ bundledFamilies CONSTANT)
    // Fonts come from the system only (LIGHTNING_SYSTEM_FONTS).
    Q_PROPERTY(bool systemFonts READ systemFonts CONSTANT)
    Q_PROPERTY(QString brandFamily READ brandFamily CONSTANT)
    Q_PROPERTY(QStringList uiFamilies READ uiFamilies NOTIFY familiesChanged)
    Q_PROPERTY(QStringList monospaceFamilies READ monospaceFamilies
                   NOTIFY familiesChanged)
    Q_PROPERTY(QString uiFamily READ uiFamily NOTIFY selectionChanged)
    Q_PROPERTY(QString monospaceFamily READ monospaceFamily
                   NOTIFY selectionChanged)
    Q_PROPERTY(QString storedUiFamily READ storedUiFamily NOTIFY selectionChanged)
    Q_PROPERTY(QString storedMonospaceFamily READ storedMonospaceFamily
                   NOTIFY selectionChanged)
    Q_PROPERTY(QString uiFamilyUnavailableReason READ uiFamilyUnavailableReason
                   NOTIFY selectionChanged)
    Q_PROPERTY(QString monospaceFamilyUnavailableReason
                   READ monospaceFamilyUnavailableReason NOTIFY selectionChanged)
    Q_PROPERTY(bool uiFamilyAvailable READ uiFamilyAvailable
                   NOTIFY selectionChanged)
    Q_PROPERTY(bool monospaceFamilyAvailable READ monospaceFamilyAvailable
                   NOTIFY selectionChanged)
    Q_PROPERTY(QVariantList importedFonts READ importedFonts
                   NOTIFY importedFontsChanged)
    Q_PROPERTY(int importedFontLimit READ importedFontLimit CONSTANT)
    Q_PROPERTY(QString lastImportError READ lastImportError
                   NOTIFY lastImportErrorChanged)

public:
    static constexpr qint64 kMaxFontFileBytes = 32LL * 1024 * 1024;
    static constexpr int kMaxImportedFonts = 16;

    static constexpr const char *kFlagFontResource =
        ":/qt/qml/MatrixClient/data/fonts/TwemojiCountryFlags.ttf";

    static constexpr const char *kIconFamily = "Material Symbols Rounded";

    // First of `wanted` that is installed, spelled as installed; else `system`,
    // else the first wanted name.
    static QString firstInstalled(const QStringList &installed,
                                  const QStringList &wanted, const QString &system);
    // The face text falls back to when the stored choice cannot be drawn.
    static QString defaultUiFamily();
    static QString defaultMonospaceFamily();
    // LIGHTNING_SYSTEM_FONTS: one warning when the icon face is not installed.
    static void warnIfIconFontMissing();

    // The family emoji text should name: the system emoji face, or, where that
    // face cannot draw flag sequences (Windows' Segoe UI Emoji), the bundled
    // flag face with the system face substituted behind it.
    static QString emojiFamily();
    static QString systemEmojiFamily();
    static QString flagFamily();
    static bool drawsFlagSequences(const QString &family);
    static QFont withEmojiFallback(const QString &family, int pixelSize);
    static void keepEmojiSequencesWhole(QFont *font);
    static bool installEmojiFallback(const QString &family);
    // Whether the Qt running this process needs installEmojiFallback(): only
    // 6.8, which picks a monochrome face on its own. Every Qt up to 6.11
    // reads an uninitialised FcCharSet in its fontconfig fallback check when
    // a fallback family's match has no charset, so the extra family crashed a
    // Flatpak user's 0.10.0 at the first label (reported 2026-10-01); newer
    // Qt draws colour emoji without it.
    static bool emojiFallbackNeeded(const QVersionNumber &runningQt);

    explicit FontManager(SettingsManager *settings, QObject *parent = nullptr);

    void loadImportedFonts();

    bool systemFonts() const;
    QString brandFamily() const;
    // `wanted` without the families this system lacks; never empty.
    Q_INVOKABLE QStringList installedFamilies(const QStringList &wanted) const;
    QStringList bundledFamilies() const;
    QStringList uiFamilies() const;
    QStringList monospaceFamilies() const;

    QString uiFamily() const;
    QString monospaceFamily() const;
    QString storedUiFamily() const;
    QString storedMonospaceFamily() const;
    bool uiFamilyAvailable() const;
    QString uiFamilyUnavailableReason() const;
    QString monospaceFamilyUnavailableReason() const;
    bool monospaceFamilyAvailable() const;

    QVariantList importedFonts() const;
    int importedFontLimit() const { return kMaxImportedFonts; }
    QString lastImportError() const { return m_lastImportError; }

    Q_INVOKABLE bool hasFamily(const QString &family) const;

    Q_INVOKABLE void setUiFamily(const QString &family);
    Q_INVOKABLE void setMonospaceFamily(const QString &family);

    Q_INVOKABLE bool importFontFile(const QUrl &fileUrl);
    Q_INVOKABLE bool removeImportedFont(const QString &fileName);

    static bool looksLikeSfnt(const QByteArray &head);
    // Whether the face itself (no font merging) draws Latin letters and
    // digits. isFixedPitch() is true for emoji faces, which also carry digit
    // glyphs as keycap bases. Used for the monospace list only: UI faces for
    // non-Latin locales may carry no Latin at all.
    static bool facesLatinText(const QString &family);
    static bool isNonTextFace(const QString &family);
    static bool isUsableUiFace(const QString &family);
    static bool isUsableMonospaceFace(const QString &family);
    static bool hasFontExtension(const QString &fileName);

Q_SIGNALS:
    void familiesChanged();
    void selectionChanged();
    void importedFontsChanged();
    void lastImportErrorChanged();

private:
    struct Imported {
        QString fileName;
        QStringList families;
        bool available = false;
        int handle = -1;
    };

    static QString importedFontsDir();
    void refreshFamilyCache();
    // Building the picker lists loads every installed face, so it waits for
    // the first read; the stored choices are checked singly by the same rules.
    void ensureFamilyLists() const;
    bool isOfferedUiFamily(const QString &family) const;
    bool isOfferedMonospaceFamily(const QString &family) const;
    void setImportError(const QString &category);
    QStringList storedImportFileNames() const;
    void writeImportFileNames(const QStringList &names);

    SettingsManager *m_settings = nullptr;
    QList<Imported> m_imported;
    mutable QStringList m_uiFamilies;
    mutable QStringList m_monoFamilies;
    mutable bool m_familyListsBuilt = false;
    QStringList m_familyCache;
    QString m_lastImportError;
};
