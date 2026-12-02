#include "include/radiolist.h"
#include "include/music_data/MetadataDebugLog.h"
#include "ui_mainwindow.h"
#include "include/WindowPresentation.h"
#include <QCoreApplication>
#include <QDesktopServices>
#include <QMenu>
#include <QMessageBox>
#include "include/jsonlistprocessor.h"
#include <QPersistentModelIndex>
#include <QAbstractProxyModel>
#include <QButtonGroup>
#include <QScopeGuard>
#include <QTimer>
#include <QHeaderView>
#include <QJsonObject>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStyle>
#include <QUrl>
#include <QUrlQuery>
#include <algorithm>
#include <utility>
#include "include/StationDetailsDialog.h"

namespace {
struct QuickTag { const char *label; const char *apiValue; };
constexpr QuickTag QuickTags[] = {
    {QT_TR_NOOP("All"), ""}, {QT_TR_NOOP("Rock"), "rock"}, {QT_TR_NOOP("Pop"), "pop"},
    {QT_TR_NOOP("Jazz"), "jazz"}, {QT_TR_NOOP("Blues"), "blues"},
    {QT_TR_NOOP("Classical"), "classical"}, {QT_TR_NOOP("Electronic"), "electronic"},
    {QT_TR_NOOP("Chillout"), "chillout"}, {QT_TR_NOOP("Ambient"), "ambient"},
    {QT_TR_NOOP("80s"), "80s"}, {QT_TR_NOOP("90s"), "90s"}, {QT_TR_NOOP("Metal"), "metal"},
    {QT_TR_NOOP("Country"), "country"}, {QT_TR_NOOP("News"), "news"}
};
constexpr int QuickTagResultLimit = 20;
}

RadioList::RadioList(Ui::MainWindow *ui, FavoriteManager *favoriteManager, RadioBrowserApi *catalog,
                     PlaybackController *playback)
    : radioStationsModel(new RadioStationsModel{this})
    , ui(ui)
    , m_catalog(catalog ? catalog : new RadioBrowserApi(this))
    , m_playback(playback ? playback : new PlaybackController(this))
    , radioInfo(ui)
    , favoriteManager{favoriteManager}
    , iconLoader(this)
{
    connect(ui->centralwidget, &QObject::destroyed, this, &RadioList::detachView);
    setupQuickTags();
    m_catalogProgress = new QWidget(ui->statusbar);
    m_catalogProgress->setObjectName("catalogProgress");
    auto *progressLayout = new QHBoxLayout(m_catalogProgress);
    progressLayout->setContentsMargins(0, 0, 6, 0);
    m_catalogProgressLabel = new QLabel(m_catalogProgress);
    m_catalogProgressLabel->setTextFormat(Qt::PlainText);
    m_catalogProgressLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    progressLayout->addWidget(m_catalogProgressLabel, 1);
    auto *cancel = new QPushButton(tr("Cancel"), m_catalogProgress);
    cancel->setObjectName("cancelCatalogRequest");
    progressLayout->addWidget(cancel);
    m_catalogProgress->hide();
    ui->statusbar->addPermanentWidget(m_catalogProgress, 1);
    connect(cancel, &QPushButton::clicked, this, [this] {
        if (m_catalog)
            m_catalog->cancel(m_progressRequest);
    });
    connect(ui->tabRadioListWidget, &QTabWidget::currentChanged, this, [this](int index) {
        if (index == 0) {
            if (currentPlaylistIndex >= Stations::TOP && currentPlaylistIndex <= Stations::NEW)
                requestPlaylist(static_cast<Stations>(currentPlaylistIndex), true);
            if (m_playlistDisplayPending)
                displayPlaylist();
        } else {
            cancelSearch();
            hideCatalogProgress(m_progressRequest);
            if (m_quickTag > 0) {
                setQuickTag(0);
                allStations[SEARCH].clear();
                currentPlaylistIndex = TOP;
                m_playlistDisplayPending = true;
            }
        }
    });

    ui->playPause->setShortcut(QKeySequence(Qt::Key_Space));

    connect(ui->treeView, &QTreeView::clicked, this, &RadioList::onTreeViewItemClicked);

    connect(ui->playPause, &QPushButton::clicked, this, &RadioList::togglePlayback);
    connect(miniPlayer.getMui()->play, &QPushButton::clicked, this, &RadioList::togglePlayback);
    connect(ui->next, &QPushButton::clicked, this, [this] { playAdjacentStation(1); });
    connect(ui->previous, &QPushButton::clicked, this, [this] { playAdjacentStation(-1); });
    connect(ui->stop, &QPushButton::clicked, m_playback, &PlaybackController::stop);
    connect(ui->tableView, &QTableView::activated, this, &RadioList::playIndex);
    connect(ui->tableView, &QTableView::doubleClicked, this, &RadioList::playIndex);
    connect(m_playback, &PlaybackController::sessionChanged, this, &RadioList::onSessionChanged);
    connect(radioStationsModel, &RadioStationsModel::modelReset, this, &RadioList::updateStationColoring);

    connect(ui->horizontalVolumeSlider, &QSlider::valueChanged, this, &RadioList::sliderMoved);
    connect(miniPlayer.getMui()->dial, &QDial::valueChanged, this, &RadioList::sliderMoved);

    connect(&streamReader, &StreamReader::dataReceived, this, &RadioList::handleDataReceived);
    connect(ui->record, &QPushButton::clicked, this, &RadioList::startStopRecord);
    connect(&streamRecorder, &StreamRecorder::stateChanged, this, &RadioList::updateRecordButton);
    ui->recordLabel->setTextFormat(Qt::PlainText);
    connect(&streamRecorder, &StreamRecorder::bytesWrittenChanged, this, [this](qint64 bytes) {
        this->ui->recordLabel->setText(tr("Recording: %L1 bytes").arg(bytes));
    });
    connect(&streamRecorder, &StreamRecorder::recordingFinished, this,
            [this](const QString &path, qint64 bytes) {
                this->ui->recordLabel->setText(bytes > 0 ? tr("Recording saved (%L1 bytes)").arg(bytes)
                                                         : tr("Recording stopped (0 bytes)"));
                this->ui->recordLabel->setToolTip(path);
            });
    connect(&streamRecorder, &StreamRecorder::recordingFailed, this,
            [this](const QString &error, const QString &path, qint64 bytes) {
                this->ui->recordLabel->setText(path.isEmpty()
                    ? tr("Recording could not start")
                    : tr("Recording interrupted (%L1 bytes)").arg(bytes));
                this->ui->recordLabel->setToolTip(path.isEmpty() ? error : error + '\n' + path);
                this->ui->statusbar->showMessage(error, 10000);
            });
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit,
            m_playback, &PlaybackController::stop);
    updateRecordButton(streamRecorder.state());
    connect(ui->serachInput, &QLineEdit::returnPressed, this, &RadioList::searchStations);
    connect(ui->favorite, &QPushButton::clicked, this, &RadioList::addRadioToFavorite);
    connect(ui->minplr, &QPushButton::clicked, this, &RadioList::showMiniplayer);
    connect(miniPlayer.getMui()->maxWindow, &QPushButton::clicked, this, &RadioList::maximizeWindow);
    connect(&miniPlayer, &miniplayer::restoreMainWindowRequested, this, &RadioList::maximizeWindow);

    //trash header signal
    ui->tableView->setModel(radioStationsModel);
    connect(ui->tableView->selectionModel(), &QItemSelectionModel::currentChanged, this,
            [this](const QModelIndex &index) {
                if (currentPlaylistIndex >= TOP && currentPlaylistIndex <= SEARCH) {
                    if (auto station = RadioStationsModel::stationAt(index))
                        m_selections[currentPlaylistIndex] = std::move(station);
                }
            });
    connect(radioStationsModel, &RadioStationsModel::modelReset, this, &RadioList::restoreSelection);
    auto *header = ui->tableView->horizontalHeader();
    header->setSectionResizeMode(QHeaderView::Interactive);
    ui->tableView->verticalHeader()->setDefaultSectionSize(ui->tableView->fontMetrics().height()
                                                           + 2);
    playerUIController.initialize(ui, &miniPlayer, *m_playback);
    m_playback->setVolume(ui->horizontalVolumeSlider->value());
    ui->tableView->setIconSize(QSize(20, 20));
    radioStationsModel->bindIcons(ui->tableView, &iconLoader);

    ui->tableView->setContextMenuPolicy(Qt::CustomContextMenu);

    connect(ui->tableView,
            &QTableView::customContextMenuRequested,
            this,
            &RadioList::showStationContextMenu);

    ui->tableView->verticalHeader()->setDefaultSectionSize(30);
    header->setSectionResizeMode(static_cast<int>(Column::StationColumn), QHeaderView::Stretch);
    header->setSectionResizeMode(static_cast<int>(Column::GenreColumn),
                                 QHeaderView::ResizeToContents);
}

RadioList::~RadioList()
{
    if (m_playback)
        m_playback->stop();
    detachView();
    delete m_catalogProgress.data();
}

void RadioList::detachView()
{
    hideCatalogProgress(m_progressRequest);
    ui = nullptr;
    miniPlayer.hide();
    miniPlayer.setEnabled(false);
    if (m_playback) {
        disconnect(m_playback, nullptr, this, nullptr);
        disconnect(m_playback, nullptr, &playerUIController, nullptr);
    }
    disconnect(&streamReader, nullptr, this, nullptr);
    disconnect(&streamRecorder, nullptr, this, nullptr);
    stopStreamServices();
    if (m_catalog) {
        for (auto &id : m_playlistRequests)
            m_catalog->cancel(std::exchange(id, 0));
        m_catalog->cancel(std::exchange(m_searchRequest, 0));
        m_catalog->cancel(std::exchange(m_detailsRequest, 0));
    }
    iconLoader.cancel(std::exchange(m_imageRequest, 0));
}

RadioStationsModel &RadioList::stationModel() const
{
    return *radioStationsModel;
}

void RadioList::restoreSelection()
{
    if (!ui || currentPlaylistIndex < TOP || currentPlaylistIndex > SEARCH)
        return;
    const auto &selection = m_selections[currentPlaylistIndex];
    if (selection) {
        auto *model = ui->tableView->model();
        const int row = RadioStationsModel::viewRowForStation(model, *selection);
        if (row >= 0)
            ui->tableView->setCurrentIndex(model->index(row, 0));
    }
}

RadioBrowserApi &RadioList::catalog() const
{
    return *m_catalog;
}

IconLoader &RadioList::stationImages()
{
    return iconLoader;
}

void RadioList::showCatalogProgress(RadioBrowserApi::RequestId id, const QString &message)
{
    if (!ui || !id || !m_catalogProgress)
        return;
    m_progressRequest = id;
    ui->statusbar->clearMessage();
    m_catalogProgressLabel->setText(message);
    m_catalogProgressLabel->setToolTip(message.toHtmlEscaped());
    m_catalogProgress->show();
}

void RadioList::hideCatalogProgress(RadioBrowserApi::RequestId id)
{
    if (!id || m_progressRequest != id)
        return;
    m_progressRequest = 0;
    if (m_catalogProgress)
        m_catalogProgress->hide();
}

void RadioList::showCatalogResult(RadioBrowserApi::RequestId id, const RadioBrowserApi::Result &result)
{
    if (!ui || !id || m_progressRequest != id)
        return;
    hideCatalogProgress(id);

    using Status = RadioBrowserApi::Status;
    switch (result.status) {
    case Status::Success:
        return;
    case Status::EmptyResult:
        ui->statusbar->showMessage(tr("Radio Browser returned no results."), 5000);
        return;
    case Status::Cancelled:
        ui->statusbar->showMessage(tr("Radio Browser request canceled."), 5000);
        return;
    case Status::NetworkError:
    case Status::InvalidResponse:
    case Status::Timeout:
        ui->statusbar->showMessage(tr("Radio Browser request failed — %1").arg(result.detail), 10000);
        return;
    }
}

void RadioList::showMiniplayer()
{
    if (!ui || !mainWindow)
        return;
    int value = ui->horizontalVolumeSlider->value();
    miniPlayer.getMui()->dial->setValue(value);
    WindowPresentation::restore(&miniPlayer);
    mainWindow->hide();
}

void RadioList::maximizeWindow()
{
    if (!ui || !mainWindow)
        return;
    WindowPresentation::restore(mainWindow);
    miniPlayer.hide();
    int value = miniPlayer.getMui()->dial->value();
    ui->horizontalVolumeSlider->setValue(value);
}

void RadioList::updateThemeAppearance()
{
    updateStationColoring();
}

PlaybackController &RadioList::playback() const
{
    return *m_playback;
}

miniplayer &RadioList::miniPlayerWindow()
{
    return miniPlayer;
}

const QVector<RadioStation> &RadioList::stations(Stations station) const
{
    static const QVector<RadioStation> empty;
    return station >= TOP && station <= SEARCH ? allStations.at(station) : empty;
}

void RadioList::setMainWindow(QMainWindow *window)
{
    mainWindow = window;
}

void RadioList::setFavoriteLibrary()
{
    selectPlaylist(Stations::FAVORITE);
}

void RadioList::selectPlaylist(Stations station)
{
    if (!ui || station < TOP || station > FAVORITE)
        return;
    const auto *model = ui->treeView->model();
    if (!model)
        return;
    const auto index = model->index(station, 0, model->index(0, 0));
    if (!index.isValid())
        return;
    ui->treeView->selectionModel()->select(index, QItemSelectionModel::ClearAndSelect);
    onTreeViewItemClicked(index);
}

StreamRecorder &RadioList::getStreamRecorder()
{
    return streamRecorder;
}

void RadioList::applyFavoritePlaylist(QVector<RadioStation> stations)
{
    allStations[Stations::FAVORITE] = std::move(stations);

    if (ui && currentPlaylistIndex == Stations::FAVORITE) {
        radioStationsModel->setStations(allStations[Stations::FAVORITE]);
    }

    if (ui && m_playback) {
        const auto &station = m_playback->station();
        playerUIController.setFavorite(m_playback->hasActiveSession() && station && isFavorite(*station));
    }
}

void RadioList::setTopListOnStart()
{
    QModelIndex libraryIndex = ui->treeView->model()->index(0, 0);
    QModelIndex topIndex = ui->treeView->model()->index(0, 0, libraryIndex);
    onTreeViewItemClicked(topIndex);
    ui->treeView->selectionModel()->select(topIndex, QItemSelectionModel::Select);
}

void RadioList::loadAllData()
{
    if (!ui)
        return;
    QVector<RadioStation> favorites;
    const QString error = favoriteManager->load(favorites);
    if (error.isEmpty())
        applyFavoritePlaylist(std::move(favorites));
    else
        QMessageBox::warning(mainWindow, tr("Cannot read Favorites"), error);

    setTopListOnStart();
    requestPlaylist(Stations::POPULAR, false);
    requestPlaylist(Stations::NEW, false);
}

void RadioList::onTreeViewItemClicked(const QModelIndex &index)
{
    if (!index.isValid() || !index.parent().isValid())
        return;

    const auto name = index.data().toString();
    if (name == "Top")
        switchToPlaylist(Stations::TOP);
    else if (name == "Popular")
        switchToPlaylist(Stations::POPULAR);
    else if (name == "New")
        switchToPlaylist(Stations::NEW);
    else if (name == "Favorites")
        switchToPlaylist(Stations::FAVORITE);
}

void RadioList::switchToPlaylist(Stations station)
{
    if (ui && currentPlaylistIndex >= TOP && currentPlaylistIndex <= SEARCH) {
        if (const auto selection = RadioStationsModel::stationAt(ui->tableView->currentIndex()))
            m_selections[currentPlaylistIndex] = selection;
    }
    cancelSearch();
    hideCatalogProgress(m_progressRequest);
    setQuickTag(0);
    currentPlaylistIndex = station;
    displayPlaylist();
    if (station <= Stations::NEW)
        requestPlaylist(station, ui->tabRadioListWidget->currentIndex() == 0);
}

void RadioList::updateStationColoring()
{
    if (!ui || !theme || !m_playback)
        return;
    if (!customColor) {
        customColor = new CustomColorDelegate(-1, theme->playingRowColor(), this);
        ui->tableView->setItemDelegate(customColor);
    }
    const auto &station = m_playback->station();
    const int row = m_playback->hasActiveSession() && station
        ? RadioStationsModel::viewRowForStation(ui->tableView->model(), *station) : -1;
    customColor->setPlayingRow(row, theme->playingRowColor());
    ui->tableView->viewport()->update();
}

bool RadioList::isFavorite(const RadioStation &station) const
{
    const auto &favorites = allStations[Stations::FAVORITE];
    return std::any_of(favorites.cbegin(), favorites.cend(), [&station](const RadioStation &entry) {
        return FavoriteManager::sameStation(station, entry);
    });
}

void RadioList::setFavorite(const RadioStation &station, bool favorite)
{
    QVector<RadioStation> updated;
    const QString error = favoriteManager->setFavorite(station, favorite, updated);
    if (!error.isEmpty()) {
        QMessageBox::warning(mainWindow, tr("Cannot update Favorites"), error);
        return;
    }
    applyFavoritePlaylist(std::move(updated));
}

void RadioList::setTheme(Theme *newTheme)
{
    theme = newTheme;
    updateStationColoring();
}

void RadioList::sliderMoved(int volume)
{
    if (!ui || !m_playback)
        return;
    const QSignalBlocker mainVolume(ui->horizontalVolumeSlider);
    const QSignalBlocker miniVolume(miniPlayer.getMui()->dial);
    ui->horizontalVolumeSlider->setValue(volume);
    miniPlayer.getMui()->dial->setValue(volume);
    m_playback->setVolume(volume);
    playerUIController.setVolumeIcon(volume);
}

void RadioList::onSessionChanged()
{
    stopStreamServices();
    clearPlayingStationDetails();
    m_trackTitle.clear();
    playerUIController.clearMetadata();
    playerUIController.setDefaultImage();

    if (!m_playbackStatus.isEmpty() && ui->statusbar->currentMessage() == m_playbackStatus)
        ui->statusbar->clearMessage();
    m_playbackStatus.clear();

    const auto &station = m_playback->station();
    const bool active = m_playback->hasActiveSession() && station.has_value();
    playerUIController.setFavorite(active && isFavorite(*station));
    updateStationColoring();
    if (active) {
        const auto current = *station;
        streamReader.startStreaming(m_playback->streamUrl(), m_playback->generation());
        loadPlayingStationDetails(current);
    } else if (m_playback->state() == PlaybackController::State::Error) {
        if (station)
            radioInfo.showStation(*station);
        m_playbackStatus = station
            ? tr("Playback failed for %1: %2").arg(station->station, m_playback->lastError())
            : tr("Playback failed: %1").arg(m_playback->lastError());
        ui->statusbar->showMessage(m_playbackStatus, 10000);
    }
}

void RadioList::loadPlayingStationDetails(const RadioStation &station)
{
    radioInfo.showStation(station);
    const auto generation = m_playback->generation();
    m_imageRequest = iconLoader.request(QUrl(station.iconUrl), QSize(120, 120),
        ui->infoLabel->devicePixelRatioF(), this, [this, generation](auto id, const QPixmap &image) {
            if (id != m_imageRequest || generation != m_playback->generation())
                return;
            m_imageRequest = 0;
            if (!image.isNull()) {
                playerUIController.setStationImage(image);
                emit stationImageChanged();
            }
        });

    QUrl endpoint;
    if (station.stationUuid.isNull()) {
        endpoint = RadioBrowserApi::endpoint("json/stations/search", "name", station.station);
        endpoint.setQuery(endpoint.query(QUrl::FullyEncoded) + "&nameExact=true", QUrl::StrictMode);
    } else {
        endpoint = QUrl("json/stations/byuuid/" + station.stationUuid.toString(QUuid::WithoutBraces));
    }
    if (!m_catalog)
        return;
    m_detailsRequest = m_catalog->request(endpoint, this, [this, station, generation](auto id, const auto &result) {
        if (id != m_detailsRequest || generation != m_playback->generation())
            return;
        m_detailsRequest = 0;
        showCatalogResult(id, result);
        if (result.status != RadioBrowserApi::Status::Success)
            return;
        const auto matches = JsonListProcessor::stationsFromJson(result.data);
        auto match = matches.cbegin();
        if (station.stationUuid.isNull() || matches.size() > 1) {
            match = std::find_if(matches.cbegin(), matches.cend(), [&station](const RadioStation &item) {
                return FavoriteManager::sameStation(station, item);
            });
        }
        if (match == matches.cend())
            return;
        const auto index = match - matches.cbegin();
        m_detailsCodec = match->codec;
        radioInfo.showStation(*match, QString::number(result.data.at(index).toObject()["clicktrend"].toInt()));
    });
    if (!m_progressRequest)
        showCatalogProgress(m_detailsRequest, tr("Loading station details…"));
}

void RadioList::clearPlayingStationDetails()
{
    const auto id = std::exchange(m_detailsRequest, 0);
    hideCatalogProgress(id);
    if (m_catalog)
        m_catalog->cancel(id);
    iconLoader.cancel(std::exchange(m_imageRequest, 0));
    m_detailsCodec.clear();
    radioInfo.clearInfo();
}

void RadioList::playIndex(const QModelIndex &index)
{
    if (!ui || !m_playback || index.model() != ui->tableView->model())
        return;
    connect(index.model(), &QAbstractItemModel::layoutChanged, this, &RadioList::updateStationColoring, Qt::UniqueConnection);
    connect(index.model(), &QAbstractItemModel::modelReset, this, &RadioList::updateStationColoring, Qt::UniqueConnection);
    connect(index.model(), &QAbstractItemModel::rowsRemoved, this, &RadioList::updateStationColoring, Qt::UniqueConnection);
    connect(index.model(), &QAbstractItemModel::rowsInserted, this, &RadioList::updateStationColoring, Qt::UniqueConnection);
    if (const auto station = RadioStationsModel::stationAt(index))
        m_playback->play(*station);
}

QTableView *RadioList::currentStationView() const
{
    return ui->tabRadioListWidget->currentWidget() == ui->listCountries
        ? ui->tableOfCoutries : ui->tableView;
}

void RadioList::togglePlayback()
{
    if (!ui || !m_playback)
        return;
    if (m_playback->hasActiveSession() || m_playback->state() == PlaybackController::State::Error) {
        m_playback->toggle();
        return;
    }

    const auto *view = currentStationView();
    const auto *model = view->model();
    if (!model || model->rowCount() == 0)
        return;
    const auto index = view->currentIndex();
    if (const auto station = RadioStationsModel::stationAt(index.isValid() ? index : model->index(0, 0)))
        m_playback->toggle(*station);
}

void RadioList::playAdjacentStation(int offset)
{
    if (!ui || !m_playback)
        return;
    const auto &station = m_playback->station();
    if (!m_playback->hasActiveSession() || !station)
        return;
    const auto *model = currentStationView()->model();
    if (!model)
        return;
    const int current = RadioStationsModel::viewRowForStation(model, *station);
    if (current >= 0 && current + offset >= 0 && current + offset < model->rowCount()) {
        if (const auto next = RadioStationsModel::stationAt(model->index(current + offset, 0)))
            m_playback->play(*next);
    }
}

void RadioList::addRadioToFavorite()
{
    if (!m_playback)
        return;
    const auto &station = m_playback->station();
    if (m_playback->hasActiveSession() && station)
        setFavorite(*station, !isFavorite(*station));
}

void RadioList::handleDataReceived(quint64 generation, const QString &data)
{
    if (!ui || !m_playback || generation != m_playback->generation() || !m_playback->hasActiveSession())
        return;
    static const QRegularExpression field("(?:^|;)\\s*StreamTitle='(.*?)';", QRegularExpression::DotMatchesEverythingOption);
    const auto match = field.match(data);
    if (!match.hasMatch()) return;
    const QString title = match.captured(1).trimmed().normalized(QString::NormalizationForm_C);
    if (title == m_trackTitle)
        return;
    if (auto &log = music_data::MetadataDebugLog::instance(); log.isEnabled()) {
        log.write("icy", 0, {{"phase", "stream-title"},
            {"playbackSession", QString::number(generation)}, {"rawIcy", match.captured()},
            {"normalizedTitle", title}});
    }
    m_trackTitle = title;
    playerUIController.setMetadata(title);
    emit trackTitleReceived(title);
}

void RadioList::startStopRecord()
{
    if (streamRecorder.state() != StreamRecorder::State::Idle) {
        streamRecorder.stopRecording();
        return;
    }

    const auto &station = m_playback->station();
    if (m_playback->state() != PlaybackController::State::Playing || !station) {
        ui->statusbar->showMessage(tr("Play a station to start recording."), 5000);
        return;
    }
    const auto codec = station->codec.isEmpty() ? m_detailsCodec : station->codec;
    streamRecorder.startRecording(m_playback->streamUrl(), station->station, codec);
}

void RadioList::updateRecordButton(StreamRecorder::State state)
{
    using State = StreamRecorder::State;
    const bool active = state != State::Idle;
    const QString action = active ? tr("Stop recording") : tr("Start recording");
    ui->record->setIcon(Theme::panelRecordingIcon(active ? ":/images/img/stoprecord.png" : ":/images/img/record-button.svg"));
    ui->record->setToolTip(action);
    ui->record->setAccessibleName(action);
    ui->record->setEnabled(state != State::Stopping);

    if (state == State::Starting) {
        ui->recordLabel->setText(tr("Connecting to record…"));
        ui->recordLabel->setToolTip({});
    }
}

void RadioList::stopStreamServices()
{
    streamRecorder.stopRecording();
    streamReader.stopStreaming();
}

void RadioList::requestPlaylist(Stations station, bool showProgress)
{
    if (!ui || !m_catalog || station < TOP || station > NEW)
        return;
    static const std::array<QUrl, 3> endpoints = {
        QUrl("json/stations/topvote/20"), QUrl("json/stations/topclick/20"),
        QUrl("json/stations/lastchange/20")
    };
    if (m_playlistLoaded[station])
        return;
    auto &request = m_playlistRequests[station];
    if (!request) {
        request = m_catalog->request(endpoints[station], this, [this, station](auto id, const auto &result) {
            if (!ui || id != m_playlistRequests[station])
                return;
            m_playlistRequests[station] = 0;
            showCatalogResult(id, result);
            using Status = RadioBrowserApi::Status;
            if (result.status != Status::Success && result.status != Status::EmptyResult)
                return;
            m_playlistLoaded[station] = true;
            allStations[station] = JsonListProcessor::stationsFromJson(result.data);
            if (currentPlaylistIndex == station) {
                m_playlistDisplayPending = true;
                if (ui->tabRadioListWidget->currentIndex() == 0)
                    displayPlaylist();
            }
            emit catalogPlaylistLoaded(station);
        });
    }
    if (showProgress)
        showCatalogProgress(request, tr("Loading %1 stations…").arg(ui->treeView->model()->index(
            station, 0, ui->treeView->model()->index(0, 0)).data().toString()));
}

void RadioList::displayPlaylist()
{
    if (!ui || currentPlaylistIndex < TOP || currentPlaylistIndex > SEARCH)
        return;
    m_playlistDisplayPending = false;
    ui->quickTags->setVisible(currentPlaylistIndex != FAVORITE);
    radioStationsModel->setStations(allStations[currentPlaylistIndex]);
    emit playlistDisplayed(static_cast<Stations>(currentPlaylistIndex));
}

void RadioList::cancelSearch()
{
    const auto id = std::exchange(m_searchRequest, 0);
    hideCatalogProgress(id);
    if (m_catalog)
        m_catalog->cancel(id);
}

void RadioList::searchStations()
{
    if (!ui || !m_catalog)
        return;
    setQuickTag(-1);
    runStationSearch(RadioBrowserApi::endpoint("json/stations/search", "name", ui->serachInput->text()),
                     tr("Searching Radio Browser…"));
}

void RadioList::setupQuickTags()
{
    auto *area = ui->quickTags;
    m_quickTags = new QButtonGroup(area);
    m_quickTags->setObjectName("quickTagGroup");
    ui->quickTagsLayout->setSizeConstraint(QLayout::SetMinimumSize);
    for (int id = 0; id < int(std::size(QuickTags)); ++id) {
        auto *button = new QPushButton(tr(QuickTags[id].label), ui->quickTagsContents);
        button->setObjectName("quickTagChip");
        button->setCheckable(true);
        button->setAutoDefault(false);
        ui->quickTagsLayout->addWidget(button);
        m_quickTags->addButton(button, id);
    }
    ui->quickTagsLayout->addStretch();
    auto *contents = ui->quickTagsContents;
    area->setFixedHeight(contents->sizeHint().height() + area->horizontalScrollBar()->sizeHint().height());
    connect(m_quickTags, &QButtonGroup::idClicked, this, &RadioList::selectQuickTag);
    connect(qApp, &QApplication::focusChanged, area, [area](QWidget *, QWidget *focused) {
        if (focused && area->widget()->isAncestorOf(focused))
            area->ensureWidgetVisible(focused, 4, 0);
    });
    setQuickTag(0);
}

void RadioList::setQuickTag(int tag)
{
    m_quickTag = tag;
    m_quickTagResolved = false;
    m_quickTags->setExclusive(false);
    for (auto *button : m_quickTags->buttons())
        button->setChecked(m_quickTags->id(button) == tag);
    m_quickTags->setExclusive(true);
    if (tag <= 0)
        ui->quickTags->horizontalScrollBar()->setValue(0);
}

void RadioList::selectQuickTag(int tag)
{
    if (!ui || !m_catalog || tag < 0 || tag >= int(std::size(QuickTags)))
        return;
    if (tag == m_quickTag && (tag == 0 || m_searchRequest || m_quickTagResolved))
        return;
    ui->serachInput->clear();
    if (tag == 0) {
        allStations[SEARCH].clear();
        switchToPlaylist(TOP);
        return;
    }
    setQuickTag(tag);
    auto endpoint = RadioBrowserApi::endpoint("json/stations/search", "tag", QLatin1String(QuickTags[tag].apiValue));
    QUrlQuery query(endpoint);
    query.addQueryItem("tagExact", "true");
    query.addQueryItem("limit", QString::number(QuickTagResultLimit));
    query.addQueryItem("hidebroken", "true");
    query.addQueryItem("order", "votes");
    query.addQueryItem("reverse", "true");
    endpoint.setQuery(query);
    runStationSearch(endpoint, tr("Finding stations tagged %1…").arg(tr(QuickTags[tag].label)), QuickTagResultLimit);
}

void RadioList::runStationSearch(const QUrl &endpoint, const QString &message, int limit)
{
    cancelSearch();
    hideCatalogProgress(m_progressRequest);
    allStations[Stations::SEARCH].clear();
    currentPlaylistIndex = Stations::SEARCH;
    ui->tabRadioListWidget->setCurrentIndex(0);
    displayPlaylist();

    m_searchRequest = m_catalog->request(endpoint, this, [this, limit](auto id, const auto &result) {
        if (id != m_searchRequest)
            return;
        m_searchRequest = 0;
        showCatalogResult(id, result);
        using Status = RadioBrowserApi::Status;
        if (currentPlaylistIndex == Stations::SEARCH && ui->tabRadioListWidget->currentIndex() == 0
            && (result.status == Status::Success || result.status == Status::EmptyResult)) {
            if (limit && result.data.size() > limit) {
                QJsonArray bounded;
                for (int row = 0; row < limit; ++row)
                    bounded.append(result.data.at(row));
                allStations[SEARCH] = JsonListProcessor::stationsFromJson(bounded);
            } else {
                allStations[SEARCH] = JsonListProcessor::stationsFromJson(result.data);
            }
            m_quickTagResolved = limit > 0;
            displayPlaylist();
        }
    });
    showCatalogProgress(m_searchRequest, message);
}

void RadioList::showStationContextMenu(const QPoint &position)
{
    if (ui)
        showStationMenu(ui->tableView, position);
}

void RadioList::showStationMenu(QTableView *view, const QPoint &position)
{
    if (!view || !favoriteManager || !m_playback)
        return;
    const QPersistentModelIndex index(view->indexAt(position));
    const auto snapshot = RadioStationsModel::stationAt(index);
    if (!snapshot)
        return;
    const RadioStation station = *snapshot;
    QPointer<RadioList> owner(this);
    QPointer<QTableView> target(view);
    QPointer<QMenu> popup(new QMenu(view));
    const auto cleanup = qScopeGuard([&popup] { delete popup.data(); });
    auto &menu = *popup;

    const bool activeStation = m_playback->hasActiveSession() && m_playback->matches(station);
    const auto generation = m_playback->generation();

    static const auto playIcon = Theme::menuIcon(":/images/img/play30.png");
    static const auto stopIcon = Theme::menuIcon(":/images/img/stop30.png");
    static const auto addFavoriteIcon = Theme::menuIcon(":/images/img/bookmark-empty.png");
    static const auto removeFavoriteIcon = Theme::menuIcon(":/images/img/bookmark-file.png");
    static const auto detailsIcon = Theme::menuIcon(":/images/img/iconmonstr-info-48.png");
    static const auto homepageIcon = Theme::menuIcon(":/images/img/globe.svg");

    QAction *playAction = menu.addAction(activeStation ? stopIcon : playIcon,
                                         activeStation ? tr("Stop") : tr("Play"));

    const bool favorite = isFavorite(station);

    QAction *favoriteAction = menu.addAction(favorite ? removeFavoriteIcon : addFavoriteIcon,
                                             favorite ? tr("Remove from favorites") : tr("Add to favorites"));

    menu.addSeparator();
    QAction *detailsAction = menu.addAction(detailsIcon, tr("Station details"));
    QAction *openHomepageAction = menu.addAction(homepageIcon, tr("Open homepage"));
    openHomepageAction->setEnabled(!station.homepage.isEmpty());

    QAction *selectedAction = menu.exec(view->viewport()->mapToGlobal(position));

    if (!owner || !target || !popup || !m_playback || !selectedAction)
        return;

    if (selectedAction == playAction) {
        if (activeStation) {
            if (m_playback->generation() == generation && m_playback->matches(station))
                m_playback->stop();
        } else if (index.isValid()) {
            m_playback->play(station);
        }

        return;
    }

    if (selectedAction == favoriteAction) {
        setFavorite(station, !favorite);
        return;
    }

    if (selectedAction == detailsAction) {
        StationDetailsDialog dialog(station, iconLoader, target);
        dialog.exec();
        return;
    }

    if (selectedAction == openHomepageAction)
        QDesktopServices::openUrl(QUrl(station.homepage));
}
