#ifndef APPCONFIG_H
#define APPCONFIG_H
#include <QObject>

enum class Notification { FALSE, TRUE };

class AppConfig : public QObject
{
    Q_OBJECT
public:
    explicit AppConfig(QString path);
    bool checkFile();
    bool checkBoolState(QString properties);
    bool changeBoolState(bool state, QString properties);

private:
    QString m_path;
};

#endif // APPCONFIG_H
