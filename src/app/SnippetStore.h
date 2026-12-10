#pragma once

#include <QObject>
#include <QVariantList>
#include <QVariantMap>

class SettingsManager;

// Local reusable message bodies. Account-scoped, never synced, never sent by
// the store itself: the composer inserts the rendered text and the user sends
// it. Placeholders are written {{name}} and are substituted with typed values.
class SnippetStore : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantList snippets READ snippets NOTIFY snippetsChanged)

public:
    explicit SnippetStore(QObject *parent = nullptr);
    void setSettings(SettingsManager *settings);

    QVariantList snippets() const;
    Q_INVOKABLE QVariantList search(const QString &query) const;
    // Distinct placeholder names in first-seen order, as a list of strings.
    Q_INVOKABLE QStringList placeholders(const QString &body) const;
    // Unknown placeholders stay literal, so a missing value is visible rather
    // than silently removed from the message.
    Q_INVOKABLE QString render(const QString &body,
                               const QVariantMap &values) const;
    // The text the composer should receive. A leading command slash is doubled
    // only at the start of an empty composer, where Send would see a command.
    Q_INVOKABLE QString insertableText(const QString &body,
                                       const QVariantMap &values,
                                       bool atStart) const;
    // Creates or updates; returns the id, or an empty string when refused.
    Q_INVOKABLE QString saveSnippet(const QString &id, const QString &name,
                                    const QString &body);
    Q_INVOKABLE void removeSnippet(const QString &id);

    static constexpr int kMaxSnippets = 100;
    static constexpr int kMaxBodyChars = 64 * 1024;

Q_SIGNALS:
    void snippetsChanged();

private:
    void reload();

    SettingsManager *m_settings = nullptr;
    QVariantList m_snippets;
};
