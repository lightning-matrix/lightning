#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

// A local name and colour for one account's workspace. It is a label on this
// device: it creates no account, isolates no data and moves no secret or
// draft. The record lives under the account's own settings group, so removing
// the account removes the label with it.
class WorkspacePresets : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("WorkspacePresets is exposed via app.workspaces")
    Q_PROPERTY(QVariantList presets READ presets NOTIFY changed)
    Q_PROPERTY(int accentCount READ accentCount CONSTANT)

public:
    explicit WorkspacePresets(QObject *parent = nullptr);

    QVariantList presets() const;
    int accentCount() const { return 6; }
    Q_INVOKABLE QString displayNameFor(const QString &userId) const;
    Q_INVOKABLE QString accentFor(const QString &userId) const;
    Q_INVOKABLE QVariantMap presetFor(const QString &userId) const;

    Q_INVOKABLE void setPreset(const QString &userId, const QString &name,
                               const QString &accent);
    Q_INVOKABLE void clearPreset(const QString &userId);

    static QStringList allowedAccents();

Q_SIGNALS:
    void changed();
};
