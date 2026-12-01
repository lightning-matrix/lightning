#include "ai/AiSettings.h"

namespace lightning::ai {

AiSettings::AiSettings(QObject *parent)
    : QObject(parent)
{
}

QString AiSettings::key(Capability capability, const char *suffix) const
{
    return QStringLiteral("localAi/%1/%2")
        .arg(capabilityId(capability), QString::fromLatin1(suffix));
}

bool AiSettings::enabled() const
{
    return m_settings.value(QStringLiteral("localAi/enabled"), false).toBool();
}

void AiSettings::setEnabled(bool enabled)
{
    if (this->enabled() == enabled)
        return;
    m_settings.setValue(QStringLiteral("localAi/enabled"), enabled);
    m_settings.sync();
    Q_EMIT changed();
}

bool AiSettings::capabilityEnabled(Capability capability) const
{
    return m_settings.value(key(capability, "enabled"), false).toBool();
}

void AiSettings::setCapabilityEnabled(Capability capability, bool enabled)
{
    if (capabilityEnabled(capability) == enabled)
        return;
    m_settings.setValue(key(capability, "enabled"), enabled);
    m_settings.sync();
    Q_EMIT changed();
}

QString AiSettings::engine(Capability capability) const
{
    return m_settings.value(key(capability, "engine"), QString()).toString();
}

void AiSettings::setEngine(Capability capability, const QString &engineId)
{
    if (engine(capability) == engineId)
        return;
    m_settings.setValue(key(capability, "engine"), engineId);
    m_settings.sync();
    Q_EMIT changed();
}

QString AiSettings::model(Capability capability) const
{
    return m_settings.value(key(capability, "model"), QString()).toString();
}

void AiSettings::setModel(Capability capability, const QString &modelId)
{
    if (model(capability) == modelId)
        return;
    m_settings.setValue(key(capability, "model"), modelId);
    m_settings.sync();
    Q_EMIT changed();
}

QStringList AiSettings::selectedModels(Capability capability) const
{
    const QStringList selected =
        m_settings.value(key(capability, "models"), QStringList()).toStringList();
    if (selected.isEmpty()) {
        const QString single = model(capability);
        if (!single.isEmpty())
            return {single};
    }
    return selected;
}

void AiSettings::setSelectedModels(Capability capability, const QStringList &modelIds)
{
    if (selectedModels(capability) == modelIds)
        return;
    m_settings.setValue(key(capability, "models"), modelIds);
    if (modelIds.size() == 1 && model(capability) != modelIds.first())
        m_settings.setValue(key(capability, "model"), modelIds.first());
    m_settings.sync();
    Q_EMIT changed();
}

QString AiSettings::language(Capability capability) const
{
    return m_settings.value(key(capability, "language"), QStringLiteral("auto"))
        .toString();
}

void AiSettings::setLanguage(Capability capability, const QString &language)
{
    if (this->language(capability) == language)
        return;
    m_settings.setValue(key(capability, "language"), language);
    m_settings.sync();
    Q_EMIT changed();
}

QString AiSettings::translationTarget() const
{
    return m_settings.value(QStringLiteral("localAi/translation/target"), QString())
        .toString();
}

void AiSettings::setTranslationTarget(const QString &language)
{
    if (translationTarget() == language)
        return;
    m_settings.setValue(QStringLiteral("localAi/translation/target"), language);
    m_settings.sync();
    Q_EMIT changed();
}

} // namespace lightning::ai
