#include "include/AppConfig.h"
#include "include/IniSettings.h"
#include <QDebug>
#include <QFileInfo>
#include <QSettings>

namespace {
constexpr auto NotificationsKey = "notifications";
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
    if (!checkFile() || !ini_settings::canUpdate(m_path))
        return false;
    QSettings settings(m_path, QSettings::IniFormat);
    const bool present = settings.allKeys().contains(properties);
    if (settings.status() != QSettings::NoError || (!present && properties != QLatin1String(NotificationsKey)))
        return false;
    // Theme writes the same INI file. Use its exact keys and atomic sync rather
    // than searching for substrings and truncating the existing file.
    settings.setValue(properties, state);
    settings.sync();
    return settings.status() == QSettings::NoError;
}
