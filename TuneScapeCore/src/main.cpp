#include <QApplication>
#include <QDebug>
#include <QMenu>
#include <QStandardPaths>
#include "include/AppVersion.h"
#include "include/NetworkErrorLog.h"
#include "include/WebPProbe.h"
#include "include/mainwindow.h"
#include "include/music_data/MetadataDebugLog.h"
#include "include/theme.h"
#include "include/view/UpdatePresenter.h"

int main(int argc, char *argv[])
{
    QApplication a(argc, argv);
    const auto arguments = a.arguments();
    if (arguments.contains(QStringLiteral("--verify-webp"))) {
        if (webp_probe::canDecode())
            return 0;
        qWarning() << "WebP verification failed. Image formats:" << QImageReader::supportedImageFormats()
                   << "Qt plugin paths:" << a.libraryPaths();
        return 1;
    }
    a.setApplicationName(QStringLiteral("TuneScape"));
    a.setApplicationVersion(AppVersion::number());
    const auto appData = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    NetworkErrorLog::instance().initialize(appData);
    if (arguments.contains(QStringLiteral("--metadata-debug"))) {
        music_data::MetadataDebugLog::instance().enableFromArguments(arguments, appData);
    }
    Theme theme(a);
    MainWindow w{theme};
    AppConfig settings(QStringLiteral("application.properties"));
    UpdateChecker updateChecker(settings);
    UpdatePresenter updatePresenter(w, *w.getUi()->menuButton->menu(), updateChecker);
    QObject::connect(&a, &QCoreApplication::aboutToQuit, &updateChecker, &UpdateChecker::shutdown);
    w.setWindowIcon(QIcon(":/images/img/radio96x96.png"));
    w.setWindowTitle("TuneScape");
    w.show();
    updateChecker.startAutomatic();
    const auto result = a.exec();
    NetworkErrorLog::instance().shutdown();
    return result;
}
