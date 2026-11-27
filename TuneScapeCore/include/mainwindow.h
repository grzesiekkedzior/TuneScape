#ifndef MAINWINDOW_H
#define MAINWINDOW_H
#include <QDialog>
#include <QMainWindow>
#include <QResizeEvent>
#include "Country.h"
#include "include/FavoriteManager.h"
#include "include/Menu.h"
#include "include/music_data/clients/MusicBrainzClient.h"
#include "include/music_data/services/ResolverService.h"
#include "include/radioexplorer.h"
#include "include/radioinfo.h"
#include "include/radiolist.h"
#include "include/trayicon.h"
#include "view/TrackView.h"

class Theme;

QT_BEGIN_NAMESPACE
namespace Ui {
class MainWindow;
}
QT_END_NAMESPACE

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(Theme &theme, QWidget *parent = nullptr,
                        RadioBrowserApi *catalog = nullptr, PlaybackController *playback = nullptr);
    ~MainWindow();
    Ui::MainWindow *getUi() const;

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void info();

private:
    Ui::MainWindow *ui;
    RadioExplorer *radioExplorer;
    RadioList *radioList;
    Country country;
    QDialog *licenseDialog;
    QLabel *licenseLabel;
    QLabel *aboutTuneScape;
    QScrollArea *scrollArea;
    TrayIcon *trayIcon;
    Menu *appMenu;
    TrackView *trackView;
    FavoriteManager *favoriteManager;
    Theme &m_theme;

    music_data::ResolverService *m_resolverService;

    void set_icon_btn();
    void start(RadioBrowserApi *catalog, PlaybackController *playback);
    void configureLayout();
    void resizeEvent(QResizeEvent *event) override;
    void updateLayoutWidths();
    void updateNowPlayingSummary(const music_data::Track &track);
    void setNowPlayingVisible(bool visible);

    void infoDialogApp();
};
#endif // MAINWINDOW_H
