#include "include/AppConfig.h"
#include "include/IniSettings.h"
#include <QDebug>
#include <QFileInfo>
#include <QSettings>

namespace {
constexpr auto NotificationsKey = "notifications";
constexpr auto AutomaticUpdates = "updates/automaticCheckEnabled";
constexpr auto LastAutomatic = "updates/lastCheckUtc";
constexpr auto RateLimitUntil = "updates/rateLimitUntilUtc";
constexpr auto SkippedVersion = "updates/skippedVersion";

QDateTime readUtc(const QSettings &settings, const char *key)
{
    const auto value = settings.value(QLatin1String(key)).toString();
    return value.endsWith('Z') ? QDateTime::fromString(value, Qt::ISODateWithMs) : QDateTime{};
}
}

AppConfig::AppConfig(QString path)
    : m_path(QFileInfo(path).absoluteFilePath())
{
    if (checkFile())
        return;
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(QLatin1String(NotificationsKey), true);
    settings.setValue(QStringLiteral("darktheme"), false);
    settings.sync();
    if (settings.status() != QSettings::NoError)
        qWarning() << "Cannot create TuneScape settings";
}

bool AppConfig::checkFile()
{
    return QFileInfo::exists(m_path);
}

bool AppConfig::checkBoolState(QString properties)
{
    const QSettings settings(m_path, QSettings::IniFormat);
    const auto value = settings.value(properties, properties == QLatin1String(NotificationsKey));
    return value.toString() == QStringLiteral("true");
}

bool AppConfig::changeBoolState(bool state, QString properties)
{
    return writeSetting(properties, state, properties == QLatin1String(NotificationsKey));
}

bool AppConfig::writeSetting(const QString &key, const QVariant &value, bool allowNew)
{
    if (!checkFile() || !ini_settings::canUpdate(m_path))
        return false;
    QSettings settings(m_path, QSettings::IniFormat);
    const bool present = settings.allKeys().contains(key);
    if (settings.status() != QSettings::NoError || (!present && !allowNew))
        return false;
    // Theme writes the same INI file. Use its exact keys and atomic sync rather
    // than searching for substrings and truncating the existing file.
    settings.setAtomicSyncRequired(true);
    settings.setValue(key, value);
    settings.sync();
    return settings.status() == QSettings::NoError;
}

AppConfig::UpdatePreferences AppConfig::updatePreferences() const
{
    QSettings settings(m_path, QSettings::IniFormat);
    const auto automatic = settings.value(QLatin1String(AutomaticUpdates), true).toString();
    if (settings.status() != QSettings::NoError || !ini_settings::canUpdate(m_path)) {
        qWarning() << "Cannot read TuneScape update settings; automatic checks disabled";
        return {false, {}, {}, {}};
    }
    return {automatic == QLatin1String("true"), readUtc(settings, LastAutomatic),
            readUtc(settings, RateLimitUntil), settings.value(QLatin1String(SkippedVersion)).toString()};
}

bool AppConfig::setAutomaticUpdates(bool enabled)
{
    return writeSetting(QLatin1String(AutomaticUpdates), enabled, true);
}

bool AppConfig::setLastAutomaticUpdate(const QDateTime &utc)
{
    return writeSetting(QLatin1String(LastAutomatic), utc.toUTC().toString(Qt::ISODateWithMs), true);
}

bool AppConfig::setUpdateRateLimit(const QDateTime &utc)
{
    return writeSetting(QLatin1String(RateLimitUntil), utc.toUTC().toString(Qt::ISODateWithMs), true);
}

bool AppConfig::setSkippedUpdate(const QString &version)
{
    return writeSetting(QLatin1String(SkippedVersion), version, true);
}
