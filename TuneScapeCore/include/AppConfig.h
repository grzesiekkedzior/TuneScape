#ifndef APPCONFIG_H
#define APPCONFIG_H
#include <QDateTime>
#include <QObject>
#include <QVariant>

enum class Notification { FALSE, TRUE };

class AppConfig : public QObject
{
    Q_OBJECT
public:
    explicit AppConfig(QString path);
    bool checkFile();
    bool checkBoolState(QString properties);
    bool changeBoolState(bool state, QString properties);

    struct UpdatePreferences {
        bool automatic = true;
        QDateTime lastAutomaticUtc;
        QDateTime rateLimitUntilUtc;
        QString skippedVersion;
    };
    UpdatePreferences updatePreferences() const;
    bool setAutomaticUpdates(bool enabled);
    bool setLastAutomaticUpdate(const QDateTime &utc);
    bool setUpdateRateLimit(const QDateTime &utc);
    bool setSkippedUpdate(const QString &version);

private:
    bool writeSetting(const QString &key, const QVariant &value, bool allowNew);
    QString m_path;
};

#endif // APPCONFIG_H
