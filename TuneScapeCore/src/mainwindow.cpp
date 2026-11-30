#include "include/mainwindow.h"
#include "include/AppVersion.h"
#include <QHeaderView>
#include <QActionGroup>
#include <QFile>
#include <QIcon>
#include <QMenu>
#include <QCloseEvent>
#include <QPainterPath>
#include <QScreen>
#include <QScrollBar>
#include "ui_mainwindow.h"
#include "include/theme.h"

MainWindow::MainWindow(Theme &theme, QWidget *parent, RadioBrowserApi *catalog, PlaybackController *playback)
    : QMainWindow(parent)
    , ui(new Ui::MainWindow)
    , m_theme(theme)
{
    ui->setupUi(this);
    ui->brandVersion->setText(AppVersion::number());
    infoDialogApp();
    configureLayout();
    QMenu *themeMenu = new QMenu(ui->themeButton);
    auto *themes = new QActionGroup(themeMenu);
    const auto addTheme = [this, themeMenu, themes](const QString &label, Theme::Type type) {
        QPixmap swatch(QSize(16, 16) * devicePixelRatioF());
        swatch.setDevicePixelRatio(devicePixelRatioF());
        swatch.fill(m_theme.accentColor(type));
        auto *action = themeMenu->addAction(QIcon(swatch), label);
        themes->addAction(action);
        action->setCheckable(true);
        action->setChecked(type == m_theme.currentTheme());
        connect(action, &QAction::triggered, this, [this, type] { m_theme.applyTheme(type); });
        connect(&m_theme, &Theme::themeChanged, action,
                [action, type](Theme::Type current) { action->setChecked(type == current); });
    };
    addTheme(tr("System"), Theme::Type::System);
    addTheme(tr("Dark"), Theme::Type::Dark);
    addTheme(tr("Classic"), Theme::Type::Classic);
    addTheme(tr("Cyberpunk"), Theme::Type::Cyberpunk);
    addTheme(tr("Nordic"), Theme::Type::Nordic);
    addTheme(tr("Graphite"), Theme::Type::Graphite);
    addTheme(tr("Ivory"), Theme::Type::Ivory);
    addTheme(tr("Obsidian"), Theme::Type::Obsidian);
    ui->themeButton->setMenu(themeMenu);
    ui->themeButton->setPopupMode(QToolButton::InstantPopup);
    ui->licencesTextBrowser->setSource(QUrl("qrc:/src/files/licenses_qtextbrowser.html"));
    ui->licencesTextBrowser->setOpenExternalLinks(true);
    set_icon_btn();
    start(catalog, playback);
    trackView = new TrackView(ui, this, &radioList->stationImages());
    m_resolverService = new music_data::ResolverService(new music_data::MusicBrainzClient,
                                                        new music_data::CoverArtClient,
                                                        new music_data::ExternalLinksClient, this);
    trackView->setResolver(m_resolverService);

    connect(ui->infoApp, &QPushButton::clicked, this, &MainWindow::info);
    connect(radioList,
            &RadioList::trackTitleReceived,
            m_resolverService,
            &music_data::ResolverService::resolveTrack);
    connect(m_resolverService,
            &music_data::ResolverService::trackReady,
            trackView,
            &TrackView::setTrack);
    connect(&radioList->playback(), &PlaybackController::sessionChanged,
            m_resolverService, &music_data::ResolverService::cancel);
    connect(m_resolverService, &music_data::ResolverService::cleared, trackView, &TrackView::clear);
    connect(m_resolverService, &music_data::ResolverService::trackReady,
            this, &MainWindow::updateNowPlayingSummary);
    connect(m_resolverService, &music_data::ResolverService::cleared, this,
            [this] { updateNowPlayingSummary({}); });
    connect(radioList, &RadioList::stationImageChanged, trackView, &TrackView::refreshArtwork);
    connect(&radioList->playback(), &PlaybackController::sessionChanged,
            this, [this] { updateNowPlayingSummary({}); });
    connect(ui->centralwidget, &QObject::destroyed, m_resolverService, &music_data::ResolverService::cancel);
    connect(&m_theme, &Theme::themeChanged, radioList, &RadioList::updateThemeAppearance);
    connect(&m_theme, &Theme::themeChanged, &country, &Country::updateThemeAppearance);
    updateNowPlayingSummary({});

    if (const auto *screen = this->screen()) {
        const auto available = screen->availableGeometry().size();
        const QSize clientArea = available - QSize(32, 72);
        resize(size().boundedTo(clientArea).expandedTo(minimumSizeHint()));
    }
    updateLayoutWidths();
}

MainWindow::~MainWindow()
{
    radioList->playback().stop();
    delete trayIcon;
    delete radioList;
    delete m_resolverService;
    delete trackView;
    delete radioExplorer;
    delete ui;
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    // Closing is Exit. Background playback is selected explicitly by hiding to Tray/MiniPlayer.
    radioList->playback().stop();
    radioList->miniPlayerWindow().hide();
    trayIcon->prepareForQuit();
    QMainWindow::closeEvent(event);
}

void MainWindow::set_icon_btn()
{
    ui->stop->setIcon(Theme::panelIcon(":/images/img/stop30.png"));
    ui->previous->setIcon(Theme::panelIcon(":/images/img/prev30.png"));
    ui->playPause->setIcon(Theme::accentIcon(":/images/img/play30.png"));
    ui->next->setIcon(Theme::panelIcon(":/images/img/next30.png"));
    ui->volume->setIcon(Theme::panelIcon(":/images/img/audioplay.png"));
    ui->infoApp->setIcon(Theme::panelIcon(":/images/img/iconmonstr-info-48.png"));
    ui->menuButton->setIcon(Theme::panelIcon(":/images/img/imp_exp-8-64.png"));
    ui->themeButton->setIcon(Theme::panelIcon(":/images/img/dark240.png"));
    ui->minplr->setIcon(Theme::panelIcon(":/images/img/minimize30.png"));
    ui->tryIcon->setIcon(Theme::panelIcon(":/images/img/tray64.png"));
    ui->favorite->setIcon(Theme::panelIcon(":/images/img/bookmark-empty.png"));
    ui->countriesButton->setIcon(Theme::panelIcon(":/images/img/globe.svg"));
    ui->stationInfoButton->setIcon(Theme::panelIcon(":/images/img/info30.png"));
    ui->licensesButton->setIcon(Theme::panelIcon(":/images/img/playlist-27-32.png"));
    const auto panelIcon = Theme::panelIcon(":/images/img/panel.svg");
    ui->hideNowPlaying->setIcon(panelIcon);
    ui->showNowPlaying->setIcon(panelIcon);
    ui->serachInput->addAction(Theme::panelIcon(":/images/img/search30.png"),
                              QLineEdit::LeadingPosition);
}

void MainWindow::start(RadioBrowserApi *catalog, PlaybackController *playback)
{
    radioExplorer = new RadioExplorer(ui);
    favoriteManager = new FavoriteManager{this};

    radioList = new RadioList(ui, favoriteManager, catalog, playback);
    radioList->setParent(this);
    radioList->setMainWindow(this);
    radioList->setTheme(&m_theme);

    radioExplorer->createMenu();
    connect(radioList, &RadioList::playlistDisplayed, this, [this](Stations playlist) {
        ui->tabRadioListWidget->setCurrentWidget(ui->listTab);
        static const QStringList titles{tr("Top stations"), tr("Popular stations"),
                                        tr("New stations"), tr("Favorites"), tr("Search results")};
        ui->pageTitle->setText(titles.at(playlist));
        auto *selection = ui->treeView->selectionModel();
        if (playlist == SEARCH) {
            selection->clear();
        } else {
            const auto index = ui->treeView->model()->index(playlist, 0, ui->treeView->rootIndex());
            selection->setCurrentIndex(index, QItemSelectionModel::ClearAndSelect);
        }
    });
    connect(ui->treeView, &QTreeView::activated, this, [this](const QModelIndex &index) {
        if (index.isValid())
            radioList->selectPlaylist(static_cast<Stations>(index.row()));
    });

    trayIcon = new TrayIcon(ui, *this);
    trayIcon->setParent(this);
    trayIcon->hide(); // This QWidget owns Tray helpers; it is not a visible application panel.
    trayIcon->setRadioList(radioList);
    connect(radioList, &RadioList::catalogPlaylistLoaded, trayIcon, &TrayIcon::loadTrayList);

    appMenu = new Menu(ui, radioList, favoriteManager);
    appMenu->setParent(this);

    country.setData(ui, radioList);
    country.setTheme(&m_theme);

    for (auto *view : {ui->tableView, ui->tableOfCoutries}) {
        auto *header = view->horizontalHeader();
        view->setProperty("stationCards", true);
        header->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        header->setMinimumSectionSize(52);
        header->setFixedHeight(40);
        view->setColumnHidden(static_cast<int>(Column::HomepageColumn), true);
        // Country is the context of the country view and remains available in station details.
        view->setColumnHidden(static_cast<int>(Column::CountryColumn), true);
        const auto genre = static_cast<int>(Column::GenreColumn);
        const auto bitrate = static_cast<int>(Column::BitrateColumn);
        header->setSectionResizeMode(genre, QHeaderView::Interactive);
        header->setSectionResizeMode(bitrate, QHeaderView::Interactive);
        view->verticalHeader()->setDefaultSectionSize(61);
        view->setIconSize({42, 42});
        view->setMouseTracking(true);
        view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    }
    connect(ui->tabRadioListWidget, &QTabWidget::currentChanged, this, [this] {
        const auto *page = ui->tabRadioListWidget->currentWidget();
        ui->countriesButton->setChecked(page == ui->listCountries);
        ui->stationInfoButton->setChecked(page == ui->infoTab);
        ui->licensesButton->setChecked(page == ui->attributionTab);
        if (page != ui->listTab) {
            ui->treeView->selectionModel()->clearSelection();
            ui->pageTitle->setText(ui->tabRadioListWidget->tabText(ui->tabRadioListWidget->currentIndex()));
        }
    });

    radioList->loadAllData();
    country.load();
}

void MainWindow::configureLayout()
{
    ui->brandLogo->setFixedSize(28, 28);
    ui->sidebar->setMinimumWidth(151);
    ui->nowPlayingSidebar->setMinimumWidth(216);
    ui->serachInput->setMinimumWidth(100);
    ui->tabRadioListWidget->tabBar()->hide();
    ui->comboBox->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    ui->comboBox->setMinimumContentsLength(12);
    ui->pageTitle->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    ui->treeView->setFixedHeight(4 * 45);
    ui->treeView->setIconSize({20, 20});
    // Scroll only the fixed navigation rows on short work areas, not the sidebar actions.
    ui->sidebarNavigationLayout->setSizeConstraint(QLayout::SetMinimumSize);
    ui->sidebarDivider->setFixedHeight(1);
    auto recordPolicy = ui->recordLabel->sizePolicy();
    recordPolicy.setHorizontalPolicy(QSizePolicy::Ignored);
    ui->recordLabel->setSizePolicy(recordPolicy);
    ui->playerArtwork->setFixedSize(70, 70);
    ui->horizontalVolumeSlider->setMinimumWidth(64);
    ui->horizontalVolumeSlider->setMaximumWidth(170);
    ui->volumePercent->setFixedWidth(41);
    for (auto *label : {ui->playerTitle, ui->playerSubtitle}) {
        label->setTextFormat(Qt::PlainText);
        label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    }
    ui->streamBadge->setTextFormat(Qt::PlainText);
    ui->streamBadge->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    ui->streamBadge->setTextInteractionFlags(Qt::TextSelectableByMouse);

    for (auto *button : QList<QAbstractButton *>{ui->stop, ui->previous, ui->next, ui->favorite,
                                                ui->record, ui->volume, ui->menuButton,
                                                ui->showNowPlaying, ui->hideNowPlaying}) {
        button->setFixedSize(42, 42);
        button->setIconSize({19, 19});
    }
    for (auto *button : QList<QAbstractButton *>{ui->themeButton, ui->infoApp, ui->minplr, ui->tryIcon}) {
        button->setFixedSize(29, 34);
        button->setIconSize({16, 16});
    }
    ui->playPause->setFixedSize(62, 62);
    ui->playPause->setIconSize({27, 27});
    for (auto *button : QList<QAbstractButton *>{ui->volume, ui->tryIcon, ui->infoApp, ui->minplr,
                                                ui->menuButton, ui->themeButton, ui->stop, ui->record,
                                                ui->favorite, ui->previous, ui->next, ui->showNowPlaying,
                                                ui->hideNowPlaying})
        button->setAccessibleName(button->toolTip());

    connect(ui->countriesButton, &QPushButton::clicked, this,
            [this] { ui->tabRadioListWidget->setCurrentWidget(ui->listCountries); ui->countriesButton->setChecked(true); });
    const auto showStationInfo = [this] {
        ui->tabRadioListWidget->setCurrentWidget(ui->infoTab);
        ui->stationInfoButton->setChecked(true);
    };
    connect(ui->stationInfoButton, &QPushButton::clicked, this, showStationInfo);
    connect(ui->playingStationInfo, &QPushButton::clicked, this, showStationInfo);
    connect(ui->licensesButton, &QPushButton::clicked, this,
            [this] { ui->tabRadioListWidget->setCurrentWidget(ui->attributionTab); ui->licensesButton->setChecked(true); });
    connect(ui->hideNowPlaying, &QToolButton::clicked, this, [this] { setNowPlayingVisible(false); });
    connect(ui->showNowPlaying, &QToolButton::clicked, this, [this] { setNowPlayingVisible(true); });
    ui->showNowPlaying->hide();
    ui->volumePercent->setText(tr("%1%").arg(ui->horizontalVolumeSlider->value()));
}

void MainWindow::setNowPlayingVisible(bool visible)
{
    ui->nowPlayingSidebar->setVisible(visible);
    ui->showNowPlaying->setVisible(!visible);
    updateLayoutWidths();
    (visible ? ui->hideNowPlaying : ui->showNowPlaying)->setFocus(Qt::OtherFocusReason);
}

void MainWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);
    updateLayoutWidths();
}

void MainWindow::updateLayoutWidths()
{
    const bool compact = width() < 960;
    const int navWidth = qBound(151, qRound(width() * 0.165), 252);
    const int trackWidth = qBound(216, qRound(width() * 0.285), 420);
    ui->sidebar->setMaximumWidth(navWidth);
    ui->nowPlayingSidebar->setMaximumWidth(trackWidth);
    const int edge = compact ? 13 : 24;
    ui->stationLayout->setContentsMargins(edge, edge, edge, 14);
    ui->nowPlayingLayout->setContentsMargins(compact ? 12 : 24, edge, compact ? 12 : 24, 12);
    ui->serachInput->setMaximumWidth(qBound(100, width() / 5 - 28, 280));
    const int coverWidth = trackWidth - ui->nowPlayingLayout->contentsMargins().left()
        - ui->nowPlayingLayout->contentsMargins().right() - ui->nowPlayingScroll->verticalScrollBar()->sizeHint().width() - 4;
    // Keep room for the track text and station actions in a shorter window.
    const int coverSize = qMin(coverWidth, qBound(160, height() - 485, 220));
    ui->cover->setFixedSize(coverSize, coverSize);
    for (auto *image : {ui->cover, ui->playerArtwork}) {
        QPainterPath clip;
        clip.addRoundedRect(QRectF(image->rect()), 10, 10);
        image->setMask(QRegion(clip.toFillPolygon().toPolygon()));
    }
    ui->pageTitle->setWordWrap(compact);
    const int available = width() - navWidth - 2 * edge
        - (ui->nowPlayingSidebar->isHidden() ? 0 : trackWidth);
    for (auto *view : {ui->tableView, ui->tableOfCoutries}) {
        view->setColumnWidth(static_cast<int>(Column::GenreColumn), qBound(74, available / 4, 230));
        view->setColumnWidth(static_cast<int>(Column::BitrateColumn), qBound(76, available / 6, 140));
    }
}

void MainWindow::updateNowPlayingSummary(const music_data::Track &track)
{
    const auto &playback = radioList->playback();
    const auto station = playback.hasActiveSession() ? playback.station() : std::nullopt;
    trackView->setStationActive(station.has_value());
    const QString stationName = station ? station->station : QString{};
    QStringList stream;
    if (station) {
        stream << stationName;
        if (station->bitrate > 0)
            stream << tr("%1 kbps").arg(station->bitrate);
        if (!station->codec.isEmpty())
            stream << station->codec.toUpper();
    }
    ui->streamBadge->setText(stream.join(QStringLiteral("  ·  ")));
    ui->streamBadge->setVisible(station.has_value());
    ui->playingStationInfo->setVisible(station.has_value());

    QStringList secondary;
    for (const auto &text : {track.artist, track.album, stationName}) {
        if (!text.isEmpty())
            secondary << text;
    }
    ui->playerTitle->setText(track.title.isEmpty() ? (station ? stationName : tr("Nothing playing"))
                                                 : track.title);
    ui->playerSubtitle->setText(secondary.isEmpty() ? tr("Choose a radio station")
        : (track.title.isEmpty() ? tr("Internet radio") : secondary.join(QStringLiteral("  ·  "))));
    for (auto *label : {ui->playerTitle, ui->playerSubtitle})
        label->setToolTip(label->text().toHtmlEscaped());
}

void MainWindow::info()
{
    QFile file(":/src/files/license.txt");
    if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QTextStream in(&file);
        QString licenseText = in.readAll();
        licenseLabel->setText(licenseText);
        file.close();
    }

    licenseDialog->show();
}

Ui::MainWindow *MainWindow::getUi() const
{
    return ui;
}

void MainWindow::infoDialogApp()
{
    licenseDialog = new QDialog(this);
    licenseDialog->setWindowTitle("About");

    scrollArea = new QScrollArea(licenseDialog);
    scrollArea->setWidgetResizable(true);

    QWidget *scrollAreaWidget = new QWidget;
    scrollArea->setWidget(scrollAreaWidget);

    licenseLabel = new QLabel;
    licenseLabel->setWordWrap(true);

    aboutTuneScape = new QLabel;
    aboutTuneScape->setObjectName("aboutTuneScape");
    aboutTuneScape->setText(
        QStringLiteral("<p style=\"font-size: 18pt; line-height: 1.5;\">TuneScape %1</p>")
            .arg(AppVersion::number()) +
        "This is a free and open-source online radio player based on the "
        "<a href=\"https://www.radio-browser.info\">Radio Browser service</a>."
        "<br><br>"
        "This is the beta version. If you want to help develop this app, visit "
        "<a href=\"https://github.com/grzesiekkedzior/TuneScape\"><u>TuneScape</u></a> "
        "or send me an email at <b>grzesiekkedzior@gmail.com</b>."
        "<br><br>"
        "If you enjoy using TuneScape and would like to support its development, "
        "you can make a donation via "
        "<a href=\"https://www.paypal.com/donate/?hosted_button_id=MW4VMJ8YHSZF2\">"
        "<u><b>PayPal</b></u></a>.");
    aboutTuneScape->setOpenExternalLinks(true);
    aboutTuneScape->setWordWrap(true);

    QVBoxLayout *scrollAreaLayout = new QVBoxLayout(scrollAreaWidget);
    scrollAreaLayout->addWidget(aboutTuneScape);
    scrollAreaLayout->addWidget(licenseLabel);

    QVBoxLayout *dialogLayout = new QVBoxLayout(licenseDialog);
    dialogLayout->addWidget(scrollArea);
}
