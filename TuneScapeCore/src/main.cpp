#include <QApplication>
#include <QStandardPaths>
#include "include/AppVersion.h"
#include "include/NetworkErrorLog.h"
#include "include/mainwindow.h"
#include "include/music_data/MetadataDebugLog.h"
#include "include/theme.h"

int main(int argc, char *argv[])
{
    QApplication a(argc, argv);
    a.setApplicationName(QStringLiteral("TuneScape"));
    a.setApplicationVersion(AppVersion::number());
    const auto appData = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    NetworkErrorLog::instance().initialize(appData);
    const auto arguments = a.arguments();
    if (arguments.contains(QStringLiteral("--metadata-debug"))) {
        music_data::MetadataDebugLog::instance().enableFromArguments(arguments, appData);
    }
    Theme theme(a);
    MainWindow w{theme};
    w.setWindowIcon(QIcon(":/images/img/radio96x96.png"));
    w.setWindowTitle("TuneScape");
    w.show();
    const auto result = a.exec();
    NetworkErrorLog::instance().shutdown();
    return result;
}
