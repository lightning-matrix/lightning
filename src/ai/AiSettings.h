#pragma once

#include "ai/AiTypes.h"

#include <QObject>
#include <QSettings>
#include <QStringList>

namespace lightning::ai {

// Device-local, not portable and not synced: the keys never enter the
// SettingsSchemaTable.
class AiSettings : public QObject
{
    Q_OBJECT

public:
    explicit AiSettings(QObject *parent = nullptr);

    bool enabled() const;
    void setEnabled(bool enabled);

    bool capabilityEnabled(Capability capability) const;
    void setCapabilityEnabled(Capability capability, bool enabled);

    QString engine(Capability capability) const;
    void setEngine(Capability capability, const QString &engineId);

    QString model(Capability capability) const;
    void setModel(Capability capability, const QString &modelId);

    QStringList selectedModels(Capability capability) const;
    bool hasModelSelection(Capability capability) const;
    void setSelectedModels(Capability capability, const QStringList &modelIds);

    QString language(Capability capability) const;
    void setLanguage(Capability capability, const QString &language);

    QString translationTarget() const;
    void setTranslationTarget(const QString &language);

signals:
    void changed();

private:
    QString key(Capability capability, const char *suffix) const;
    QSettings m_settings;
};

} // namespace lightning::ai
