#include <QBuffer>
#include <QButtonGroup>
#include <QAudioOutput>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QLockFile>
#include <QMainWindow>
#include <QMenu>
#include <QMessageBox>
#include <QNetworkProxy>
#include <QProgressDialog>
#include <QProcess>
#include <QStandardItemModel>
#include <QTableView>
#include <QScrollBar>
#include <QScreen>
#include <QTableWidget>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QTextCursor>
#include <QTextDocument>
#include <QUrlQuery>
#include <QtTest>
#include <QSortFilterProxyModel>
#include <QPainter>
#include <QSettings>
#include <QScopeGuard>
#include <QFontDatabase>
#include <QStandardPaths>
#include <QStyleOptionButton>
#include <QStyleOptionToolButton>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QHeaderView>
#include <QLineEdit>
#include <QNetworkReply>
#include <QNetworkAccessManager>
#include <QLibraryInfo>
#include <QSslKey>
#include <QSslServer>
#include <QSslSocket>
#include <QToolButton>
#include <cmath>
#include "ui_mainwindow.h"
#include "include/AppConfig.h"
#include "include/AppVersion.h"
#include "include/WebPProbe.h"
#include "include/NetworkErrorLog.h"
#include "include/Country.h"
#include "include/jsonlistprocessor.h"
#include "include/trayicon.h"
#include "include/music_data/models/Track.h"
#include "include/music_data/MetadataDebugLog.h"
#include "include/music_data/services/ResolverService.h"
#include "include/view/TrackView.h"
#include "include/view/AlbumSelectionDialog.h"
#include "include/music_data/services/AlbumChoiceStore.h"
#include "include/RadioBrowserApi.h"
#include "include/StationDetailsDialog.h"
#include "include/UpdateChecker.h"
#include "include/view/UpdatePresenter.h"
#include "include/miniplayer.h"
#include "include/radioexplorer.h"
#include "include/radiolist.h"
#include "include/mainwindow.h"
#include "include/WindowPresentation.h"
#include <filesystem>
#include <functional>
#include <memory>
#include <thread>

namespace {

class TestHttpServer
{
public:
    explicit TestHttpServer(std::unique_ptr<QTcpServer> transport = std::make_unique<QTcpServer>())
        : m_transport(std::move(transport)), server(*m_transport)
    {
        QObject::connect(&server, &QTcpServer::pendingConnectionAvailable, &server, [this] {
            auto *socket = server.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket,
                             [this, socket, request = QByteArray()]() mutable {
                request += socket->readAll();
                if (request.contains("\r\n\r\n")) {
                    const auto target = request.split(' ').value(1);
                    requestHeaders.insert(target, request);
                    clients.insert(target, socket);
                    ++counts[target];
                    if (onRequest)
                        onRequest(socket, target);
                    request.clear();
                }
            });
        });
    }

    bool listen() { return server.listen(QHostAddress::LocalHost); }

    QUrl url(const QString &target) const
    {
        const QLatin1String scheme(qobject_cast<const QSslServer *>(&server) ? "https" : "http");
        return QUrl(QStringLiteral("%1://127.0.0.1:%2%3").arg(scheme).arg(server.serverPort()).arg(target));
    }

    QTcpSocket *client(const QByteArray &target) const { return clients.value(target); }
    QByteArray request(const QByteArray &target) const { return requestHeaders.value(target); }
    int requestCount(const QByteArray &target) const { return counts.value(target); }
    int requestCount() const
    {
        int total = 0;
        for (int count : counts)
            total += count;
        return total;
    }

    int activeConnections() const
    {
        int count = 0;
        for (auto *socket : server.findChildren<QTcpSocket *>(QString(), Qt::FindDirectChildrenOnly))
            count += socket->state() == QAbstractSocket::ConnectedState;
        return count;
    }

    std::function<void(QTcpSocket *, const QByteArray &)> onRequest;

    static bool respond(QTcpSocket *client, const QByteArray &body, qint64 length = -1,
                        const QByteArray &status = "200 OK", const QByteArray &type = "audio/mpeg")
    {
        QByteArray response = "HTTP/1.1 " + status + "\r\nContent-Type: " + type + "\r\nConnection: close\r\n";
        if (length >= 0)
            response += "Content-Length: " + QByteArray::number(length) + "\r\n";
        response += "\r\n" + body;
        return client->write(response) == response.size();
    }

    bool respondJson(const QByteArray &target, const QByteArray &body, const QByteArray &status = "200 OK")
    {
        auto *socket = client(target);
        if (!socket || !respond(socket, body, body.size(), status, "application/json"))
            return false;
        socket->disconnectFromHost();
        return true;
    }

    bool respondImage(const QByteArray &target, const QByteArray &bytes, const QByteArray &status = "200 OK")
    {
        auto *socket = client(target);
        if (!socket || !respond(socket, bytes, bytes.size(), status, "image/png"))
            return false;
        socket->disconnectFromHost();
        return true;
    }

private:
    QHash<QByteArray, QTcpSocket *> clients;
    QHash<QByteArray, QByteArray> requestHeaders;
    QHash<QByteArray, int> counts;
    std::unique_ptr<QTcpServer> m_transport;
    QTcpServer &server;
};

QByteArray imageFixture(const QSize &size, const QColor &color)
{
    QImage image(size, QImage::Format_RGB32);
    image.fill(color);
    QByteArray bytes;
    QBuffer output(&bytes);
    output.open(QIODevice::WriteOnly);
    return image.save(&output, "PNG") ? bytes : QByteArray();
}

QByteArray icyBlock(const QByteArray &metadata)
{
    const int blocks = (metadata.size() + 15) / 16;
    return QByteArray("AUD!") + char(blocks) + metadata + QByteArray(blocks * 16 - metadata.size(), '\0');
}

bool respondIcy(QTcpSocket *socket, const QByteArray &metadata)
{
    const auto bytes = QByteArray("HTTP/1.1 200 OK\r\nicy-metaint: 4\r\nConnection: close\r\n\r\n") + icyBlock(metadata);
    return socket->write(bytes) == bytes.size();
}

QColor modelIconColor(const QAbstractItemModel &model, int row)
{
    const auto icon = model.data(model.index(row, 0), Qt::DecorationRole).value<QIcon>();
    const auto image = icon.pixmap(QSize(20, 20)).toImage();
    return image.isNull() ? QColor() : image.pixelColor(image.width() / 2, image.height() / 2);
}

class LimitedWritesRecorder : public StreamRecorder
{
public:
    explicit LimitedWritesRecorder(qint64 limit) : remaining(limit) {}

protected:
    qint64 writeToFile(const char *data, qint64 size) override
    {
        if (remaining == 0)
            return -1;
        const qint64 written = StreamRecorder::writeToFile(data, qMin(size, qMin(remaining, qint64(3))));
        if (written > 0)
            remaining -= written;
        return written;
    }

private:
    qint64 remaining;
};

class ControlledAudio : public RadioAudioManager
{
public:
    struct Attempt { QUrl url; quint64 id; };

    void start(const QUrl &url, quint64 id) override
    {
        attempts.append({url, id});
        active = id;
    }

    void stop() override
    {
        if (active)
            ++stops;
        active = 0;
    }

    void confirmPlaying()
    {
        emit mediaStatusChanged(active, QMediaPlayer::BufferedMedia);
        emit playbackStateChanged(active, QMediaPlayer::PlayingState);
    }

    QList<Attempt> attempts;
    quint64 active = 0;
    int stops = 0;
};

RadioStation playbackStation(const QString &name, const QUrl &url)
{
    RadioStation station;
    station.station = name;
    station.streamUrl = url.toString();
    station.codec = "MP3";
    return station;
}

QByteArray mpegStream()
{
    // MPEG-1 Layer III, stereo, 44.1 kHz at 128 kbps. Zero spectral coefficients encode silence.
    constexpr int FrameBytes = 417;
    auto frame = QByteArray(FrameBytes, '\0');
    frame.replace(0, 4, QByteArray::fromHex("fffb9000"));
    return frame.repeated(240);
}

QByteArray monoResamplingStream()
{
    // Optional reproducer for the Qt 6.7/FFmpeg crash observed in swr_convert().
    auto frame = QByteArray(417, '\0');
    frame.replace(0, 4, QByteArray::fromHex("fffd80c0"));
    return frame.repeated(240);
}

bool waitForAudio(PlaybackController &playback, RadioAudioManager &backend)
{
    const bool ready = QTest::qWaitFor([&] {
        using State = PlaybackController::State;
        const auto state = playback.state();
        if (state == State::Error || state == State::Stopped)
            return true;
        const auto players = backend.findChildren<QMediaPlayer *>();
        return state == State::Playing && players.size() == 1 && players.first()->position() >= 100;
    }, 17000) && playback.state() == PlaybackController::State::Playing;
    if (!ready) {
        qInfo() << "Audio did not advance:" << playback.state() << playback.lastError();
        for (auto *player : backend.findChildren<QMediaPlayer *>())
            qInfo() << player->mediaStatus() << player->playbackState() << player->position();
    }
    return ready;
}

QString runMediaTestInChild(const QString &name)
{
    const QTemporaryDir directory;
    if (!directory.isValid())
        return QStringLiteral("Cannot create the subprocess log directory.");
    const auto path = directory.filePath("result.txt");
    QProcess child;
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("TUNESCAPE_MEDIA_CHILD", "1");
    child.setProcessEnvironment(environment);
    child.start(QCoreApplication::applicationFilePath(),
                {name, "-nocrashhandler", "-o", path + ",txt"});
    if (!child.waitForStarted(5000))
        return child.errorString();
    if (!child.waitForFinished(55000)) {
        child.kill();
        child.waitForFinished(5000);
        return QStringLiteral("Media test subprocess exceeded 55 seconds.");
    }
    QFile log(path);
    if (!log.open(QIODevice::ReadOnly))
        return QStringLiteral("The media test subprocess produced no log.");
    const auto result = QString::fromUtf8(log.readAll());
    qInfo().noquote() << result;
    return child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0
        ? QString() : QStringLiteral("Media subprocess failed (%1).\n%2")
                          .arg(child.exitCode()).arg(result);
}

bool writeFixture(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush();
}

QByteArray fileContents(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

RadioStation favoriteStation(const QString &url = QStringLiteral("https://radio.example/Live"))
{
    RadioStation station;
    station.station = QStringLiteral("Test Radio");
    station.streamUrl = url;
    return station;
}

} // namespace

class TuneScapeTests : public QObject
{
    Q_OBJECT

private slots:
    void testNormanMetadata_data();
    void testNormanMetadata();
    void testMetadataNetworkTrace();
    void testMetadataDebugLog();
    void testNetworkRetry_data();
    void testNetworkRetry();
    void testMusicBrainzRequestPacing();
    void testMusicBrainzProcessScope();
    void testImageNegativeCacheAudit();
    void testCleanIcyEofIsNotNetworkError();
    void testNetworkRetryCancellationAndDeadline();
    void testNetworkRetryCertificate();
    void testMetadataRetryPartialPage_data();
    void testMetadataRetryPartialPage();
    void testNetworkErrorLog();
    void testNetworkErrorComponents();
    void testPlaybackNetworkErrorComponents();
    void testMetadataTransportRecovery_data();
    void testMetadataTransportRecovery();
    void testMetadataTransientRecovery();
    void testLiveMusicBrainzDiagnostics();
    void testLiveIcyDiagnostics();
    void testResolverListeningSession();
    void testIcyTrackFormats_data();
    void testIcyTrackFormats();
    void testMetadataRetryAfter_data();
    void testMetadataRetryAfter();
    void testMetadataRedirect();
    void testMusicBrainzSearchVariants_data();
    void testMusicBrainzSearchVariants();
    void testAlbumTableSelection_data();
    void testAlbumTableSelection();
    void testAlbumChoiceStore();
    void testAlbumChoiceWorkflow_data();
    void testAlbumChoiceWorkflow();
    void testMusicBrainz905Rock_data();
    void testMusicBrainz905Rock();
    void testMusicBrainzPagedCancellation();
    void testNowPlayingResolution_data();
    void testNowPlayingResolution();
    void testNowPlayingIndependentEnrichment();
    void testNowPlayingSessionAndCoverRace();
    void testNowPlayingImageFailures_data();
    void testNowPlayingImageFailures();
    void testTrackNotifications_data();
    void testTrackNotifications();
    void testBottomBarScaling_data();
    void testBottomBarScaling();
    void testAlbumSelectionPolicy_data();
    void testAlbumSelectionPolicy();
    void testRepresentativeAlbumMatrix_data();
    void testRepresentativeAlbumMatrix();
    void testThemeLoading_data();
    void testThemeLoading();
    void testThemeButtonStates_data();
    void testThemeButtonStates();
    void testThemeMissingFiles();
    void testThemeCollectionPersistence();
    void testThemeCollectionAppearance_data();
    void testThemeCollectionAppearance();
    void testThemeWindowSynchronization();
    void testThemeIconsAndImages_data();
    void testThemeIconsAndImages();
    void testThemeScaling_data();
    void testThemeScaling();
    void testStationMenuAppearance();
    void testTrayRestoresWindow_data();
    void testTrayRestoresWindow();
    void testTrayAvailability_data();
    void testTrayAvailability();
    void testMiniPlayerWindowTransitions();
    void testWindowObjectsLifetime_data();
    void testWindowObjectsLifetime();
    void testMainWindowCloseSemantics();
    void testTrayExitStopsAndQuits();
    void testWindowGeometry_data();
    void testWindowGeometry();
    void testSidebarScrollAtShortHeight();
    void testMetadataNormalization_data();
    void testMetadataNormalization();
    void testMetadataHttpFailures_data();
    void testMetadataHttpFailures();
    void testMetadataQueuePacingAndCancellation();
    void testMetadataCacheBudget();
    void testMetadataEmptyResults();
    void testMetadataResolverIdentityAndCache();
    void testMetadataSessionCancellation();
    void testMetadataCoverAndViewLifetime();
    void testIcyFramingAndPresentation();
    void testIcyMissingAndPartialBlocks();
    void initTestCase();
    void cleanupTestCase();
    void testRadioListPause();
    void testPlaybackSwitchAndStop_data();
    void testPlaybackSwitchAndStop();
    void testPlaybackErrors_data();
    void testPlaybackErrors();
    void testPlaybackStallAndSystemWake();
    void testPlaybackStopDuringBuffering();
    void testCountrySessionAcrossChanges_data();
    void testCountrySessionAcrossChanges();
    void testListSelectionSurvivesNavigation();
    void testStationProxyIdentity_data();
    void testStationProxyIdentity();
    void testViewDestructionCancelsRequests_data();
    void testViewDestructionCancelsRequests();
    void testCountryRebind();
    void testStationMenuClosesWithView();
    void testPlaybackModelIdentity();
    void testPlaybackViewsAndTray();
    void testPlaybackShutdownFinalizesRecording();
    void testMediaHttpSwitchAndRelease();
    void testMediaHttpRecordingLifecycle();
    void testMediaHttpErrorsAndRecovery();
    void testRecordingForbidden_data();
    void testRecordingForbidden();
    void testLiveRadioStreams();
    void testJsonListProcessorConnection();
    void testJsonListProcessorStationLoaded();
    void testCatalogResponseErrors_data();
    void testCatalogResponseErrors();
    void testRadioStationsGenerateFullAddress();
    void testCatalogTimeout();
    void testCatalogMirrorFallback();
    void testCatalogCancellation();
    void testCatalogCancellationDuringFailover();
    void testCatalogOutOfOrder();
    void testCatalogReceiverDestruction();
    void testCatalogListsDoNotOverwriteVisibleSelection();
    void testCatalogLoadingLifecycle_data();
    void testCatalogLoadingLifecycle();
    void testCatalogCountrySearchAndTabChange();
    void testCatalogSearchReplacementAndCancellation();
    void testCatalogStationDetailsIgnorePreviousRequest();
    void testCatalogFailureLeavesPlaybackAndRecordingRunning();
    void testQuickTagMappingAndNavigation();
    void testQuickTagRapidSwitchAndPlayback();
    void testQuickTagFailures_data();
    void testQuickTagFailures();
    void testQuickTagLayout_data();
    void testQuickTagLayout();
    void testUpdateVersions_data();
    void testUpdateVersions();
    void testUpdateHttp_data();
    void testUpdateHttp();
    void testUpdateRateLimit_data();
    void testUpdateRateLimit();
    void testUpdateScheduling();
    void testUpdateCancellation();
    void testUpdatePreferences();
    void testUpdatePresentation();
    void testUpdateLayout_data();
    void testUpdateLayout();
    void testImagesShareDownloadsAndCacheAcrossViews();
    void testWebPStationAndArtwork();
    void testWebPFailures_data();
    void testWebPFailures();
    void testIconFormatCompatibility_data();
    void testIconFormatCompatibility();
    void testImageFailures_data();
    void testImageFailures();
    void testImageTimeoutAndConcurrencyLimit();
    void testImageCacheEviction();
    void testLargeImageAndHighDpi();
    void testTableImagesFollowStationIdentity_data();
    void testTableImagesFollowStationIdentity();
    void testTableImagesLoadVisibleRowsAndCancelOnClose();
    void testAppConfigCheckFileIsExists();
    void testAppConfigCheckBoolState();
    void testAppConfigChangeBoolState();
    void testStage7d4LegacyConfig();
    void testMiniPlayerIsVisible();
    void testFavoriteAddAndRemove();
    void testFavoriteRoundTrip_data();
    void testFavoriteRoundTrip();
    void testFavoriteDuplicateAndUrlIdentity();
    void testFavoriteUuidIdentity();
    void testFavoriteM3UImportExport();
    void testFavoriteInvalidImport_data();
    void testFavoriteInvalidImport();
    void testFavoriteImportIntoItself();
    void testFavoriteWriteFailure();
    void testFavoriteLegacyReadAndMigration();
    void testFavoriteViewOnlyUpdatesAfterSave();
    void testStopCountryStationFromContextMenu();
    void testRecordingStartAndStop();
    void testRecordingOpenFailure();
    void testRecordingNameCollision();
    void testRecordingSanitizesName();
    void testRecordingRestartsWithoutMixingSessions();
    void testRecordingConnectionEnds_data();
    void testRecordingConnectionEnds();
    void testRecordingRedirects_data();
    void testRecordingRedirects();
    void testRecordingShortWrites_data();
    void testRecordingShortWrites();
    void testStationChangeStopsRecording();
    void testRecorderDestructionClosesSession();

private:
    QTemporaryDir workingDirectory;
    QString originalWorkingDirectory;
    QNetworkProxy originalProxy;
    bool originalTestMode=false;
};

void TuneScapeTests::initTestCase()
{
    originalTestMode=QStandardPaths::isTestModeEnabled();QStandardPaths::setTestModeEnabled(true);
    originalWorkingDirectory = QDir::currentPath();
    originalProxy = QNetworkProxy::applicationProxy();
    QVERIFY(workingDirectory.isValid());
    QVERIFY(QDir::setCurrent(workingDirectory.path()));
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
}

void TuneScapeTests::cleanupTestCase()
{
    QStandardPaths::setTestModeEnabled(originalTestMode);
    QNetworkProxy::setApplicationProxy(originalProxy);
    QVERIFY(QDir::setCurrent(originalWorkingDirectory));
    if (workingDirectory.isValid())
        QVERIFY(workingDirectory.remove());
}

void TuneScapeTests::testCountrySessionAcrossChanges_data()
{
    QTest::addColumn<bool>("playing");
    QTest::newRow("connecting") << false;
    QTest::newRow("playing") << true;
}

void TuneScapeTests::testCountrySessionAcrossChanges()
{
    QFETCH(bool, playing);
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 4000);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    RadioList list(&ui, &favorites, &api, &playback);
    Country country;
    country.setData(&ui, &list);
    ui.tabRadioListWidget->setCurrentWidget(ui.listCountries);
    QTRY_VERIFY(http.client("/json/countries"));
    QVERIFY(http.respondJson("/json/countries", "[{\"name\":\"Poland\",\"iso_3166_1\":\"PL\"},{\"name\":\"UK\",\"iso_3166_1\":\"GB\"}]"));
    QTRY_COMPARE(ui.comboBox->count(), 2);
    auto *model = qobject_cast<RadioStationsModel *>(ui.tableOfCoutries->model());
    QVERIFY(model);
    const auto station = playbackStation("Keep playing", http.url("/live"));
    model->setStations({station});
    emit ui.tableOfCoutries->activated(model->index(0, 0));
    emit ui.tableOfCoutries->doubleClicked(model->index(0, 0));
    if (playing)
        audio.confirmPlaying();
    const auto state = playback.state();
    const auto generation = playback.generation();
    QSignalSpy sessions(&playback, &PlaybackController::sessionChanged);
    const auto select = [&](int row) {
        ui.comboBox->setCurrentIndex(row);
        emit ui.comboBox->textActivated(ui.comboBox->currentText());
    };
    select(0);
    const QByteArray pl = "/json/stations/search?countrycode=PL";
    const QByteArray gb = "/json/stations/search?countrycode=GB";
    QTRY_VERIFY(http.client(pl));
    auto *retired = http.client(pl);
    QVERIFY(http.respond(retired, "[", 100, "200 OK", "application/json"));
    select(1);
    QTRY_VERIFY(http.client(gb));
    QTRY_COMPARE(retired->state(), QAbstractSocket::UnconnectedState);
    select(0);
    QTRY_VERIFY(http.client(pl) != retired);
    QVERIFY(http.respondJson(pl, "[{\"name\":\"Fresh PL\",\"url\":\"http://127.0.0.1/other\"}]"));
    QTRY_COMPARE(model->size(), 1);
    QCOMPARE(model->station(0).station, QString("Fresh PL"));
    ui.tabRadioListWidget->setCurrentIndex(0);
    ui.tabRadioListWidget->setCurrentWidget(ui.listCountries);
    QCOMPARE(model->size(), 1);
    QCOMPARE(playback.state(), state);
    QCOMPARE(playback.generation(), generation);
    QCOMPARE(playback.streamUrl(), QUrl(station.streamUrl));
    QCOMPARE(sessions.size(), 0);
    QCOMPARE(audio.attempts.size(), 1);
    ui.stop->click();
    QCOMPARE(playback.state(), PlaybackController::State::Stopped);
    QCOMPARE(sessions.size(), 1);
}

void TuneScapeTests::testListSelectionSurvivesNavigation()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 4000);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    RadioExplorer explorer(&ui);
    explorer.createMenu();
    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    RadioList list(&ui, &favorites, &api, &playback);
    const auto one = playbackStation("One", http.url("/one"));
    const auto two = playbackStation("Two", http.url("/two"));
    list.applyFavoritePlaylist({one, two});
    list.setFavoriteLibrary();
    emit ui.tableView->activated(list.stationModel().index(0, 0));
    audio.confirmPlaying();
    ui.tableView->setCurrentIndex(list.stationModel().index(1, 0));
    const auto generation = playback.generation();
    list.selectPlaylist(TOP);
    list.setFavoriteLibrary();
    QCOMPARE(ui.tableView->currentIndex().row(), 1);
    list.stationModel().setStations({two, one});
    QCOMPARE(ui.tableView->currentIndex().row(), 0);
    QCOMPARE(RadioStationsModel::stationAt(ui.tableView->currentIndex())->station, two.station);
    ui.serachInput->setText("other");
    emit ui.serachInput->returnPressed();
    const QByteArray target = "/json/stations/search?name=other";
    QTRY_VERIFY(http.client(target));
    QVERIFY(http.respondJson(target, "[{\"name\":\"Other\"}]"));
    QTRY_COMPARE(list.stationModel().size(), 1);
    list.setFavoriteLibrary();
    QCOMPARE(ui.tableView->currentIndex().row(), 1);
    QCOMPARE(playback.generation(), generation);
    QCOMPARE(playback.streamUrl(), QUrl(one.streamUrl));
    QCOMPARE(audio.attempts.size(), 1);
}

void TuneScapeTests::testStationProxyIdentity_data()
{
    QTest::addColumn<bool>("countries");
    QTest::newRow("radio-list") << false;
    QTest::newRow("country") << true;
}

void TuneScapeTests::testStationProxyIdentity()
{
    QFETCH(bool, countries);
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 4000);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    RadioList list(&ui, &favorites, &api, &playback);
    Country country;
    country.setData(&ui, &list);
    Theme theme(*qApp);
    list.setTheme(&theme);
    country.setTheme(&theme);
    auto *view = countries ? ui.tableOfCoutries : ui.tableView;
    auto *model = qobject_cast<RadioStationsModel *>(view->model());
    QVERIFY(model);
    emit view->activated({});
    QStandardItemModel foreign(1, 1);
    emit view->activated(foreign.index(0, 0));
    QVERIFY(audio.attempts.isEmpty());
    list.togglePlayback(); // Empty visible model.
    QVERIFY(audio.attempts.isEmpty());
    const auto zulu = playbackStation("Zulu", http.url("/zulu"));
    const auto alpha = playbackStation("Alpha", http.url("/alpha"));
    model->setStations({zulu, alpha});
    QSortFilterProxyModel proxy;
    proxy.setSourceModel(model);
    proxy.sort(0);
    view->setModel(&proxy);
    emit view->activated(proxy.index(0, 0));
    emit view->doubleClicked(proxy.index(0, 0));
    QCOMPARE(playback.streamUrl(), QUrl(alpha.streamUrl));
    QCOMPARE(audio.attempts.size(), 1);
    auto *delegate = qobject_cast<CustomColorDelegate *>(view->itemDelegate());
    QVERIFY(delegate);
    QCOMPARE(delegate->playingRow(), 0);
    const auto generation = playback.generation();
    proxy.sort(0, Qt::DescendingOrder);
    QCOMPARE(delegate->playingRow(), 1);
    proxy.setFilterFixedString("Zulu");
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(delegate->playingRow(), -1);
    QCOMPARE(playback.generation(), generation);
    QCOMPARE(audio.attempts.size(), 1);
    proxy.setFilterFixedString("absent");
    emit view->activated(proxy.index(0, 0));
    QCOMPARE(audio.attempts.size(), 1);
}

void TuneScapeTests::testViewDestructionCancelsRequests_data()
{
    QTest::addColumn<bool>("windowClosed");
    QTest::newRow("country-controller-destroyed") << false;
    QTest::newRow("widgets-destroyed-first") << true;
}

void TuneScapeTests::testViewDestructionCancelsRequests()
{
    QFETCH(bool, windowClosed);
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 4000);
    auto window = std::make_unique<QMainWindow>();
    Ui::MainWindow ui;
    ui.setupUi(window.get());
    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    auto list = std::make_unique<RadioList>(&ui, &favorites, &api, &playback);
    auto country = std::make_unique<Country>();
    country->setData(&ui, list.get());
    country->load();
    QTRY_VERIFY(http.client("/json/countries"));
    const QPointer<QTcpSocket> countryReply(http.client("/json/countries"));
    QVERIFY(http.respond(countryReply, "[", 100, "200 OK", "application/json"));
    ui.serachInput->setText("pending");
    emit ui.serachInput->returnPressed();
    const QByteArray search = "/json/stations/search?name=pending";
    QTRY_VERIFY(http.client(search));
    const QPointer<RadioStationsModel> retired(qobject_cast<RadioStationsModel *>(ui.tableOfCoutries->model()));
    const auto station = playbackStation("Independent session", http.url("/live"));
    playback.play(station);
    const auto generation = playback.generation();
    QTRY_VERIFY(http.client("/live"));
    QTRY_VERIFY(http.client("/json/stations/search?name=Independent%20session&nameExact=true"));
    if (windowClosed)
        window.reset();
    else
        country.reset();
    QVERIFY(retired.isNull());
    QTRY_VERIFY(!countryReply || countryReply->state() == QAbstractSocket::UnconnectedState);
    if (windowClosed) {
        QTRY_COMPARE(http.client(search)->state(), QAbstractSocket::UnconnectedState);
        country->load(); // Detached objects accept no new requests.
        list->togglePlayback();
    } else {
        QCOMPARE(http.client(search)->state(), QAbstractSocket::ConnectedState);
    }
    audio.confirmPlaying();
    QCOMPARE(playback.generation(), generation);
    QCOMPARE(playback.state(), PlaybackController::State::Playing);
    QCOMPARE(audio.attempts.size(), 1);
    playback.stop();
    country.reset();
    list.reset();
    QTRY_COMPARE(http.activeConnections(), 0);
}

void TuneScapeTests::testCountryRebind()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 4000);
    QMainWindow firstWindow, secondWindow;
    Ui::MainWindow first, second;
    first.setupUi(&firstWindow);
    second.setupUi(&secondWindow);
    FavoriteManager favorites;
    RadioList firstList(&first, &favorites, &api), secondList(&second, &favorites, &api);
    Country country;
    country.setData(&first, &firstList);
    country.load();
    QTRY_VERIFY(http.client("/json/countries"));
    const QPointer<QTcpSocket> old(http.client("/json/countries"));
    country.setData(&second, &secondList);
    country.setData(&second, &secondList); // Repeated binding is idempotent.
    QVERIFY(!first.tableOfCoutries->model());
    country.load();
    country.load();
    QTRY_COMPARE(http.requestCount("/json/countries"), 2);
    QTRY_VERIFY(!old || old->state() == QAbstractSocket::UnconnectedState);
    QVERIFY(http.respondJson("/json/countries", "[{\"name\":\"Poland\",\"iso_3166_1\":\"PL\"}]"));
    QTRY_COMPARE(second.comboBox->count(), 1);
    QCOMPARE(first.comboBox->count(), 0);
    QCOMPARE(country.findChildren<RadioStationsModel *>().size(), 1);
}

void TuneScapeTests::testStationMenuClosesWithView()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 1500);
    auto window = std::make_unique<QMainWindow>();
    Ui::MainWindow ui;
    ui.setupUi(window.get());
    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    auto list = std::make_unique<RadioList>(&ui, &favorites, &api, &playback);
    list->stationModel().setStations({playbackStation("Menu snapshot", http.url("/live"))});
    window->show();
    const auto point = ui.tableView->visualRect(list->stationModel().index(0, 0)).center();
    bool menuObserved = false;
    QTimer::singleShot(0, qApp, [&] {
        menuObserved = ui.tableView->findChild<QMenu *>() != nullptr;
        window.reset();
    });
    list->showStationMenu(ui.tableView, point);
    QVERIFY(menuObserved);
    QVERIFY(audio.attempts.isEmpty());
    list.reset();
}

void TuneScapeTests::testRadioListPause()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 1500);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    RadioList radioList(&ui, &favorites, &api, &playback);
    using State = PlaybackController::State;
    QSignalSpy states(&playback, &PlaybackController::stateChanged);
    QSignalSpy sessions(&playback, &PlaybackController::sessionChanged);
    const auto station = playbackStation("Station", http.url("/metadata"));

    radioList.stationModel().setStations({station});
    ui.playPause->click();
    QCOMPARE(playback.state(), State::Connecting);
    audio.confirmPlaying();
    QCOMPARE(playback.state(), State::Playing);
    radioList.miniPlayerWindow().getMui()->play->click();
    QCOMPARE(playback.state(), State::Paused);
    QCOMPARE(playback.streamUrl(), QUrl(station.streamUrl));
    QCOMPARE(audio.stops, 1);

    ui.playPause->click();
    QCOMPARE(playback.state(), State::Connecting);
    QCOMPARE(audio.attempts.size(), 2);
    QCOMPARE(audio.attempts.last().url, QUrl(station.streamUrl));
    QCOMPARE(sessions.size(), 1);
    audio.confirmPlaying();
    ui.stop->click();
    QCOMPARE(playback.state(), State::Stopped);
    QCOMPARE(states.size(), 6);
    QCOMPARE(sessions.size(), 2);
    QVERIFY(!playback.station());
}

void TuneScapeTests::testPlaybackSwitchAndStop_data()
{
    QTest::addColumn<bool>("switchStation");
    QTest::addColumn<bool>("confirmNewStation");
    QTest::newRow("play-stop") << false << true;
    QTest::newRow("play-a-play-b") << true << true;
    QTest::newRow("quick-a-b-stop") << true << false;
}

void TuneScapeTests::testPlaybackSwitchAndStop()
{
    QFETCH(bool, switchStation);
    QFETCH(bool, confirmNewStation);
    ControlledAudio audio;
    PlaybackController playback(audio);
    using State = PlaybackController::State;
    QSignalSpy sessions(&playback, &PlaybackController::sessionChanged);
    QSignalSpy states(&playback, &PlaybackController::stateChanged);
    auto first = playbackStation("A", QUrl("http://127.0.0.1/shared"));
    first.stationUuid = QUuid::createUuid();
    auto second = first;
    second.station = "B";
    second.stationUuid = QUuid::createUuid();

    QCOMPARE(playback.state(), State::Idle);
    playback.stop();
    QCOMPARE(sessions.size(), 0);
    playback.play(first);
    QCOMPARE(playback.state(), State::Connecting);
    const auto originalAttempt = audio.active;
    const auto originalGeneration = playback.generation();
    playback.play(first);
    QCOMPARE(audio.attempts.size(), 1);
    QCOMPARE(playback.generation(), originalGeneration);
    if (switchStation) {
        playback.play(second);
        QCOMPARE(playback.state(), State::Connecting);
        QVERIFY(playback.generation() > originalGeneration);
        QCOMPARE(playback.station()->stationUuid, second.stationUuid);
        emit audio.playbackError(originalAttempt, "Obsolete error");
        emit audio.mediaStatusChanged(originalAttempt, QMediaPlayer::EndOfMedia);
        emit audio.playbackStateChanged(originalAttempt, QMediaPlayer::PlayingState);
        QCOMPARE(playback.state(), State::Connecting);
        QVERIFY(playback.lastError().isEmpty());
    }
    const auto currentAttempt = audio.active;
    if (confirmNewStation) {
        emit audio.playbackStateChanged(currentAttempt, QMediaPlayer::PlayingState);
        QCOMPARE(playback.state(), State::Connecting);
        emit audio.mediaStatusChanged(currentAttempt, QMediaPlayer::BufferedMedia);
        QCOMPARE(playback.state(), State::Playing);
    }
    playback.stop();
    playback.stop();
    emit audio.playbackError(currentAttempt, "Error after Stop");
    emit audio.mediaStatusChanged(currentAttempt, QMediaPlayer::BufferedMedia);
    QCOMPARE(playback.state(), State::Stopped);
    QVERIFY(!playback.station());
    QVERIFY(playback.streamUrl().isEmpty());
    QCOMPARE(audio.active, 0);
    QCOMPARE(audio.stops, switchStation ? 2 : 1);
    QCOMPARE(sessions.size(), switchStation ? 3 : 2);
    QCOMPARE(states.last().first().value<State>(), State::Stopped);
}

void TuneScapeTests::testPlaybackErrors_data()
{
    QTest::addColumn<int>("phase");
    QTest::addColumn<QString>("message");
    using State = PlaybackController::State;
    QTest::newRow("connecting-resource-error") << int(State::Connecting) << QString("Stream unavailable");
    QTest::newRow("buffering-decoder-error") << int(State::Buffering) << QString("Unsupported codec");
    QTest::newRow("playing-network-error") << int(State::Playing) << QString("Connection lost");
}

void TuneScapeTests::testPlaybackErrors()
{
    QFETCH(int, phase);
    QFETCH(QString, message);
    ControlledAudio audio;
    PlaybackController playback(audio);
    using State = PlaybackController::State;
    QSignalSpy sessions(&playback, &PlaybackController::sessionChanged);
    QSignalSpy states(&playback, &PlaybackController::stateChanged);
    const auto station = playbackStation("Faulty", QUrl("http://127.0.0.1/faulty"));
    playback.play(station);
    if (phase == int(State::Buffering))
        emit audio.mediaStatusChanged(audio.active, QMediaPlayer::BufferingMedia);
    if (phase == int(State::Playing))
        audio.confirmPlaying();
    QCOMPARE(int(playback.state()), phase);
    const auto attempt = audio.active;
    emit audio.playbackError(attempt, message);
    QCOMPARE(playback.state(), State::Error);
    QCOMPARE(playback.lastError(), message);
    QCOMPARE(playback.streamUrl(), QUrl(station.streamUrl));
    QVERIFY(!playback.hasActiveSession());
    QCOMPARE(audio.active, 0);
    QCOMPARE(sessions.size(), 2);
    QCOMPARE(states.last().first().value<State>(), State::Error);

    playback.toggle();
    QCOMPARE(playback.state(), State::Connecting);
    QVERIFY(playback.lastError().isEmpty());
    QVERIFY(audio.active != attempt);
    emit audio.playbackError(attempt, "Late error during retry");
    audio.confirmPlaying();
    QCOMPARE(playback.state(), State::Playing);
}

void TuneScapeTests::testPlaybackStallAndSystemWake()
{
    ControlledAudio audio;
    PlaybackController playback(audio);
    using State = PlaybackController::State;
    const auto station = playbackStation("Radio", QUrl("http://127.0.0.1/live"));
    playback.play(station);
    audio.confirmPlaying();
    const auto original = audio.active;
    const auto generation = playback.generation();
    emit audio.mediaStatusChanged(original, QMediaPlayer::StalledMedia);
    QCOMPARE(playback.state(), State::Buffering);
    emit audio.mediaStatusChanged(original, QMediaPlayer::BufferingMedia);
    QCOMPARE(playback.state(), State::Playing);
    emit audio.systemSuspended();
    QCOMPARE(playback.state(), State::Connecting);
    QCOMPARE(audio.active, 0);
    emit audio.playbackError(original, "Stale during system sleep");
    emit audio.systemResumed();
    emit audio.systemResumed();
    QCOMPARE(audio.attempts.size(), 2);
    QCOMPARE(playback.generation(), generation);
    audio.confirmPlaying();
    emit audio.systemSuspended();
    playback.pause();
    emit audio.systemResumed();
    QCOMPARE(playback.state(), State::Paused);
    QCOMPARE(audio.attempts.size(), 2);
    playback.resume();
    audio.confirmPlaying();
    emit audio.playbackStateChanged(audio.active, QMediaPlayer::StoppedState);
    QTRY_COMPARE(playback.state(), State::Error);
    QVERIFY(!playback.lastError().isEmpty());
}

void TuneScapeTests::testPlaybackStopDuringBuffering()
{
    ControlledAudio audio;
    PlaybackController playback(audio);
    using State = PlaybackController::State;
    QSignalSpy sessions(&playback, &PlaybackController::sessionChanged);
    QSignalSpy states(&playback, &PlaybackController::stateChanged);
    playback.play(playbackStation("Buffering", QUrl("http://127.0.0.1/buffering")));
    const auto attempt = audio.active;
    emit audio.mediaStatusChanged(attempt, QMediaPlayer::BufferingMedia);
    QCOMPARE(playback.state(), State::Buffering);
    playback.stop();
    QCOMPARE(playback.state(), State::Stopped);
    QCOMPARE(audio.active, 0);
    QCOMPARE(audio.stops, 1);
    QCOMPARE(sessions.size(), 2);
    QCOMPARE(states.size(), 3);
    emit audio.mediaStatusChanged(attempt, QMediaPlayer::BufferedMedia);
    emit audio.playbackStateChanged(attempt, QMediaPlayer::PlayingState);
    emit audio.playbackError(attempt, "Late buffering error");
    QCOMPARE(playback.state(), State::Stopped);
    QCOMPARE(states.size(), 3);
    QVERIFY(playback.lastError().isEmpty());
    QVERIFY(!playback.station());
}

void TuneScapeTests::testPlaybackModelIdentity()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi catalog({http.url("/")}, 1500);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    RadioExplorer explorer(&ui);
    explorer.createMenu();
    FavoriteManager favorites(directory.filePath("favorites.txt"));
    Theme theme(*qApp);
    ControlledAudio audio;
    PlaybackController playback(audio);
    RadioList list(&ui, &favorites, &catalog, &playback);
    list.setTheme(&theme);
    const auto one = playbackStation("One", http.url("/one"));
    const auto two = playbackStation("Two", http.url("/two"));
    list.setFavorite(one, true);
    list.setFavorite(two, true);
    list.setFavoriteLibrary();

    emit ui.tableView->activated({});
    QStandardItemModel foreign(1, 1);
    emit ui.tableView->doubleClicked(foreign.index(0, 0));
    QVERIFY(audio.attempts.isEmpty());
    const auto index = list.stationModel().index(0, 0);
    emit ui.tableView->activated(index);
    emit ui.tableView->doubleClicked(index);
    audio.confirmPlaying();
    auto *selection = qobject_cast<CustomColorDelegate *>(ui.tableView->itemDelegate());
    QVERIFY(selection);
    QCOMPARE(selection->playingRow(), 0);
    QCOMPARE(audio.attempts.size(), 1);
    const auto generation = playback.generation();

    list.stationModel().setStations({two, one});
    QCOMPARE(selection->playingRow(), 1);
    list.selectPlaylist(Stations::TOP);
    QCOMPARE(selection->playingRow(), -1);
    list.setFavoriteLibrary();
    QCOMPARE(selection->playingRow(), 0);
    list.setFavorite(one, false);
    QCOMPARE(selection->playingRow(), -1);
    QCOMPARE(playback.streamUrl(), QUrl(one.streamUrl));
    QCOMPARE(playback.generation(), generation);
    QCOMPARE(playback.state(), PlaybackController::State::Playing);
    QCOMPARE(audio.attempts.size(), 1);
}

void TuneScapeTests::testPlaybackViewsAndTray()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi catalog({http.url("/")}, 1500);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    RadioExplorer explorer(&ui);
    explorer.createMenu();
    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    RadioList list(&ui, &favorites, &catalog, &playback);
    TrayIcon tray(&ui, window);
    tray.setRadioList(&list);
    auto *menu = tray.getSystemTrayIcon()->contextMenu();
    QVERIFY(menu);
    auto *playPause = menu->actions().value(0);
    QVERIFY(playPause);
    QWidget *panel = nullptr;
    for (auto *widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == "nowPlayingWindow")
            panel = widget;
    }
    QVERIFY(panel);
    auto *status = panel->findChild<QLabel *>("nowPlayingStatus");
    auto *name = panel->findChild<QLabel *>("nowPlayingStation");
    QVERIFY(status && name);

    const auto one = playbackStation("One", http.url("/one"));
    const auto two = playbackStation("Two", http.url("/two"));
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        const QJsonArray data = target == "/json/stations/topvote/20"
            ? QJsonArray{QJsonObject{{"name", one.station}, {"url", one.streamUrl}},
                         QJsonObject{{"name", two.station}, {"url", two.streamUrl}}} : QJsonArray{};
        const auto bytes = QJsonDocument(data).toJson(QJsonDocument::Compact);
        http.respond(socket, bytes, bytes.size(), "200 OK", "application/json");
        socket->disconnectFromHost();
    };
    list.loadAllData();
    QTRY_COMPARE(list.stations(Stations::TOP).size(), 2);
    tray.loadTrayList(Stations::TOP);
    QMenu *top = nullptr;
    for (auto *action : menu->actions()) {
        if (action->menu() && action->text() == TrayIcon::tr("Top"))
            top = action->menu();
    }
    QVERIFY(top);
    auto *oneAction = top->actions().value(0);
    QVERIFY(oneAction);
    list.stationModel().setStations({two, one});
    oneAction->trigger();
    QCOMPARE(playback.streamUrl(), QUrl(one.streamUrl));
    QCOMPARE(name->text(), one.station);
    QCOMPARE(status->text(), TrayIcon::tr("Connecting"));
    QCOMPARE(playPause->text(), TrayIcon::tr("Pause"));
    QCOMPARE(ui.playPause->toolTip(), QString("Pause"));
    QCOMPARE(list.miniPlayerWindow().getMui()->play->toolTip(), QString("Pause"));
    QVERIFY(oneAction->isChecked());
    audio.confirmPlaying();
    QCOMPARE(status->text(), TrayIcon::tr("Playing"));
    list.selectPlaylist(Stations::POPULAR);
    QCOMPARE(name->text(), one.station);
    QCOMPARE(audio.attempts.size(), 1);
    playPause->trigger();
    QCOMPARE(status->text(), TrayIcon::tr("Paused"));
    QCOMPARE(ui.playPause->toolTip(), QString("Play"));
    QCOMPARE(list.miniPlayerWindow().getMui()->play->toolTip(), QString("Play"));
    list.miniPlayerWindow().getMui()->play->click();
    QCOMPARE(status->text(), TrayIcon::tr("Connecting"));
    emit audio.playbackError(audio.active, "Device failure");
    QCOMPARE(status->text(), TrayIcon::tr("Playback failed"));
    QCOMPARE(status->toolTip(), QString("Device failure"));
    QVERIFY(ui.statusbar->currentMessage().contains("Device failure"));
    QVERIFY(!oneAction->isChecked());
    ui.stop->click();
    QCOMPARE(name->text(), TrayIcon::tr("Nothing playing"));
    QCOMPARE(playPause->text(), TrayIcon::tr("Play"));
}

void TuneScapeTests::testPlaybackShutdownFinalizesRecording()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi catalog({http.url("/")}, 1500);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    auto list = std::make_unique<RadioList>(&ui, &favorites, &catalog, &playback);
    QSignalSpy states(&playback, &PlaybackController::stateChanged);
    TrackView trackView(&ui);
    connect(&playback, &PlaybackController::sessionChanged, &trackView, &TrackView::clear);
    playback.play(playbackStation("Station", http.url("/metadata")));
    audio.confirmPlaying();
    auto &recorder = list->getStreamRecorder();
    recorder.startRecording(http.url("/recording"), "Station", "MP3", directory.path());
    music_data::Track track;
    track.artist = "Artist";
    track.title = "Song";
    track.coverUrl = http.url("/pending-cover").toString();
    trackView.setTrack(track);
    QTRY_VERIFY(http.client("/metadata") && http.client("/recording") && http.client("/pending-cover"));
    QVERIFY(http.respond(http.client("/recording"), "audio"));
    QTRY_COMPARE(recorder.bytesWritten(), 5);
    const auto path = recorder.filePath();
    list.reset();
    QCOMPARE(playback.state(), PlaybackController::State::Stopped);
    QCOMPARE(states.last().first().value<PlaybackController::State>(), PlaybackController::State::Stopped);
    QCOMPARE(audio.active, 0);
    QCOMPARE(fileContents(path), QByteArray("audio"));
    QVERIFY(ui.title->text().isEmpty());
    QTRY_COMPARE(http.client("/recording")->state(), QAbstractSocket::UnconnectedState);
    QTRY_COMPARE(http.client("/metadata")->state(), QAbstractSocket::UnconnectedState);
    QTRY_COMPARE(http.client("/pending-cover")->state(), QAbstractSocket::UnconnectedState);
}

void TuneScapeTests::testMediaHttpSwitchAndRelease()
{
    if (qEnvironmentVariableIntValue("TUNESCAPE_TEST_MEDIA") != 1)
        QSKIP("Set TUNESCAPE_TEST_MEDIA=1 to exercise the installed multimedia backend.");
    if (qEnvironmentVariableIntValue("TUNESCAPE_MEDIA_CHILD") != 1) {
        const auto error = runMediaTestInChild(QString::fromLatin1(QTest::currentTestFunction()));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        return;
    }

    TestHttpServer http;
    QVERIFY(http.listen());
    const auto audio = qEnvironmentVariableIntValue("TUNESCAPE_TEST_MONO") == 1
        ? monoResamplingStream() : mpegStream();
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        if (target != "/pending")
            http.respond(socket, audio, -1, "200 OK", "audio/mpeg");
    };
    RadioAudioManager backend;
    PlaybackController playback(backend);
    playback.setVolume(0);
    using State = PlaybackController::State;
    const auto a = playbackStation("A", http.url("/a.mp3"));
    const auto b = playbackStation("B", http.url("/b.mp3"));
    QSignalSpy errors(&backend, &RadioAudioManager::playbackError);

    for (const auto &station : {a, b, a}) {
        const auto previous = backend.findChild<QMediaPlayer *>();
        const QPointer<QMediaPlayer> retired(previous);
        playback.play(station);
        QVERIFY2(waitForAudio(playback, backend), qPrintable(playback.lastError()));
        QTRY_COMPARE(http.activeConnections(), 1);
        QVERIFY(retired.isNull());
        QCOMPARE(playback.streamUrl(), QUrl(station.streamUrl));
        QCOMPARE(backend.findChildren<QAudioOutput *>().size(), 1);
    }
    QCOMPARE(http.requestCount("/a.mp3"), 2);
    QCOMPARE(http.requestCount("/b.mp3"), 1);
    const auto generation = playback.generation();
    for (int cycle = 0; cycle < 6; ++cycle) {
        const QPointer<QMediaPlayer> retired(backend.findChild<QMediaPlayer *>());
        playback.pause();
        QCOMPARE(playback.state(), State::Paused);
        QTRY_VERIFY(retired.isNull());
        QCOMPARE(backend.findChildren<QAudioOutput *>().size(), 1);
        QTRY_COMPARE(http.activeConnections(), 0);
        playback.resume();
        QVERIFY2(waitForAudio(playback, backend), qPrintable(playback.lastError()));
        QTRY_COMPARE(http.activeConnections(), 1);
        QCOMPARE(playback.generation(), generation);
    }
    QCOMPARE(http.requestCount("/a.mp3"), 8);

    playback.play(playbackStation("Pending", http.url("/pending")));
    QTRY_VERIFY(http.client("/pending"));
    QCOMPARE(playback.state(), State::Connecting);
    const QPointer<QMediaPlayer> pendingPlayer(backend.findChild<QMediaPlayer *>());
    playback.play(b);
    playback.play(a);
    QVERIFY2(waitForAudio(playback, backend), qPrintable(playback.lastError()));
    QTRY_VERIFY(pendingPlayer.isNull());
    QTRY_COMPARE(http.client("/pending")->state(), QAbstractSocket::UnconnectedState);
    QCOMPARE(playback.streamUrl(), QUrl(a.streamUrl));
    playback.stop();
    playback.stop();
    QTRY_COMPARE(backend.findChildren<QMediaPlayer *>().size(), 0);
    QTRY_COMPARE(http.activeConnections(), 0);
    QCOMPARE(backend.findChildren<QAudioOutput *>().size(), 1);
    QCOMPARE(errors.size(), 0);

    auto shutdownBackend = std::make_unique<RadioAudioManager>();
    PlaybackController shutdownPlayback(*shutdownBackend);
    shutdownPlayback.setVolume(0);
    shutdownPlayback.play(a);
    QVERIFY2(waitForAudio(shutdownPlayback, *shutdownBackend), qPrintable(shutdownPlayback.lastError()));
    QStringList destruction;
    const QPointer<QMediaPlayer> activePlayer(shutdownBackend->findChild<QMediaPlayer *>());
    const QPointer<QAudioOutput> sharedOutput(shutdownBackend->findChild<QAudioOutput *>());
    QVERIFY(activePlayer && sharedOutput);
    connect(activePlayer, &QObject::destroyed, this, [&] { destruction.append("player"); });
    connect(sharedOutput, &QObject::destroyed, this, [&] { destruction.append("output"); });
    shutdownBackend.reset();
    QVERIFY(activePlayer.isNull());
    QVERIFY(sharedOutput.isNull());
    QCOMPARE(destruction, (QStringList{"player", "output"}));
    QTRY_COMPARE(http.activeConnections(), 0);
    shutdownPlayback.stop();
}

void TuneScapeTests::testMediaHttpRecordingLifecycle()
{
    if (qEnvironmentVariableIntValue("TUNESCAPE_TEST_MEDIA") != 1)
        QSKIP("Set TUNESCAPE_TEST_MEDIA=1 to exercise the installed multimedia backend.");
    if (qEnvironmentVariableIntValue("TUNESCAPE_MEDIA_CHILD") != 1) {
        const auto error = runMediaTestInChild(QString::fromLatin1(QTest::currentTestFunction()));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        return;
    }

    const QTemporaryDir recordings;
    QVERIFY(recordings.isValid());
    TestHttpServer http;
    QVERIFY(http.listen());
    const auto audio = mpegStream();
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        if (target.startsWith("/json/")) {
            http.respond(socket, "[]", 2, "200 OK", "application/json");
            socket->disconnectFromHost();
        } else {
            http.respond(socket, audio, -1, "200 OK", "audio/mpeg");
        }
    };
    RadioBrowserApi catalog({http.url("/")}, 1500);
    RadioAudioManager backend;
    PlaybackController playback(backend);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites(recordings.filePath("favorites.txt"));
    RadioList list(&ui, &favorites, &catalog, &playback);
    playback.setVolume(0);
    using State = PlaybackController::State;
    const auto a = playbackStation("A", http.url("/a.mp3"));
    const auto b = playbackStation("B", http.url("/b.mp3"));
    playback.play(a);
    QVERIFY2(waitForAudio(playback, backend), qPrintable(playback.lastError()));
    QTRY_COMPARE(http.activeConnections(), 2); // Audio and ICY.

    auto &recorder = list.getStreamRecorder();
    recorder.startRecording(playback.streamUrl(), a.station, "mp3", recordings.path());
    QTRY_COMPARE(recorder.bytesWritten(), audio.size());
    QTRY_COMPARE(http.activeConnections(), 3);
    auto *recordingSocket = http.client("/a.mp3");
    ui.playPause->click();
    QCOMPARE(playback.state(), State::Paused);
    QTRY_COMPARE(http.activeConnections(), 2); // ICY and recording survive Pause.
    const QByteArray silence = audio.left(417 * 10);
    QCOMPARE(recordingSocket->write(silence), silence.size());
    QTRY_COMPARE(recorder.bytesWritten(), audio.size() + silence.size());
    const auto pausedFile = recorder.filePath();
    ui.stop->click();
    QTRY_COMPARE(http.activeConnections(), 0);
    QCOMPARE(fileContents(pausedFile), audio + silence);

    playback.play(a);
    QVERIFY2(waitForAudio(playback, backend), qPrintable(playback.lastError()));
    recorder.startRecording(playback.streamUrl(), a.station, "mp3", recordings.path());
    QTRY_COMPARE(recorder.bytesWritten(), audio.size());
    const auto switchedFile = recorder.filePath();
    QVERIFY(switchedFile != pausedFile);
    playback.play(b);
    QCOMPARE(recorder.state(), StreamRecorder::State::Idle);
    QCOMPARE(fileContents(switchedFile), audio);
    QCOMPARE(fileContents(pausedFile), audio + silence);
    QVERIFY2(waitForAudio(playback, backend), qPrintable(playback.lastError()));
    QTRY_COMPARE(http.activeConnections(), 2);
    playback.stop();
    QTRY_COMPARE(http.activeConnections(), 0);
    QTRY_COMPARE(backend.findChildren<QMediaPlayer *>().size(), 0);

    RadioAudioManager fileBackend;
    PlaybackController savedAudio(fileBackend);
    savedAudio.setVolume(0);
    for (const auto &path : {pausedFile, switchedFile}) {
        savedAudio.play(playbackStation("Recorded", QUrl::fromLocalFile(path)));
        QVERIFY2(waitForAudio(savedAudio, fileBackend), qPrintable(savedAudio.lastError()));
        savedAudio.stop();
    }
}

void TuneScapeTests::testMediaHttpErrorsAndRecovery()
{
    if (qEnvironmentVariableIntValue("TUNESCAPE_TEST_MEDIA") != 1)
        QSKIP("Set TUNESCAPE_TEST_MEDIA=1 to exercise the installed multimedia backend.");
    if (qEnvironmentVariableIntValue("TUNESCAPE_MEDIA_CHILD") != 1) {
        const auto error = runMediaTestInChild(QString::fromLatin1(QTest::currentTestFunction()));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        return;
    }

    TestHttpServer http;
    QVERIFY(http.listen());
    const auto audio = mpegStream();
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        if (target == "/404" || target == "/503") {
            http.respond(socket, {}, 0, target == "/404" ? "404 Not Found" : "503 Service Unavailable");
            socket->disconnectFromHost();
        } else if (target != "/timeout") {
            http.respond(socket, audio, audio.size() * 10, "200 OK", "audio/mpeg");
        }
    };
    RadioAudioManager backend;
    PlaybackController playback(backend);
    playback.setVolume(0);
    using State = PlaybackController::State;
    auto invalid = playbackStation("Invalid", {});
    invalid.streamUrl = "http://[invalid";
    playback.play(invalid);
    QCOMPARE(playback.state(), State::Error);
    QVERIFY(backend.findChildren<QMediaPlayer *>().isEmpty());

    for (const auto &path : {"/404", "/503", "/timeout"}) {
        playback.play(playbackStation("Failing", http.url(path)));
        QTRY_VERIFY(http.client(path));
        QTRY_COMPARE_WITH_TIMEOUT(playback.state(), State::Error, 18000);
        QVERIFY(!playback.lastError().isEmpty());
        if (QByteArray(path) == "/timeout")
            qInfo() << "Timeout result:" << playback.lastError();
        QTRY_COMPARE(http.activeConnections(), 0);
        QTRY_VERIFY(backend.findChildren<QMediaPlayer *>().isEmpty());
    }

    const auto station = playbackStation("Recoverable", http.url("/live.mp3"));
    playback.play(station);
    QVERIFY2(waitForAudio(playback, backend), qPrintable(playback.lastError()));
    http.client("/live.mp3")->abort();
    // Some backends treat premature EOF as EndOfMedia, others report a network error.
    QTRY_VERIFY_WITH_TIMEOUT(playback.state() == State::Error || playback.state() == State::Stopped, 12000);
    qInfo() << "Backend state after truncated HTTP response:" << playback.state() << playback.lastError();
    QTRY_VERIFY(backend.findChildren<QMediaPlayer *>().isEmpty());
    playback.play(station);
    QVERIFY2(waitForAudio(playback, backend), qPrintable(playback.lastError()));
    playback.stop();
    QTRY_COMPARE(http.activeConnections(), 0);
}

void TuneScapeTests::testRecordingForbidden_data()
{
    QTest::addColumn<bool>("redirect");
    QTest::newRow("direct-403") << false;
    QTest::newRow("redirect-to-403") << true;
}

void TuneScapeTests::testRecordingForbidden()
{
    QFETCH(bool, redirect);
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer server;
    QVERIFY(server.listen());
    server.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        if (target == "/redirect") {
            socket->write("HTTP/1.1 302 Found\r\nLocation: /denied\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else {
            const QByteArray body = "<html>Recording denied</html>";
            server.respond(socket, body, body.size(), "403 Forbidden", "text/html");
        }
        socket->disconnectFromHost();
    };
    const auto existing = directory.filePath("existing.mp3");
    QVERIFY(writeFixture(existing, "previous recording"));
    RadioBrowserApi catalog({}, 1500);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites(directory.filePath("favorites.txt"));
    RadioList list(&ui, &favorites, &catalog);
    auto &recorder = list.getStreamRecorder();
    QSignalSpy failed(&recorder, &StreamRecorder::recordingFailed);
    QSignalSpy finished(&recorder, &StreamRecorder::recordingFinished);
    recorder.startRecording(server.url(redirect ? "/redirect" : "/denied"),
                            "Denied", "mp3", directory.path());
    QTRY_COMPARE(failed.size(), 1);
    QCOMPARE(recorder.state(), StreamRecorder::State::Idle);
    QCOMPARE(finished.size(), 0);
    QCOMPARE(recorder.bytesWritten(), 0);
    QVERIFY(failed.first().first().toString().contains("Forbidden"));
    QVERIFY(failed.first().first().toString().contains("HTTP 403"));
    QCOMPARE(QFileInfo(recorder.filePath()).size(), 0);
    QVERIFY(fileContents(recorder.filePath()).isEmpty());
    QCOMPARE(fileContents(existing), QByteArray("previous recording"));
    QVERIFY(ui.statusbar->currentMessage().contains("Forbidden"));
    QCOMPARE(ui.record->toolTip(), RadioList::tr("Start recording"));
    QTRY_COMPARE(server.activeConnections(), 0);
    QCOMPARE(server.requestCount("/denied"), 1);
    QCOMPARE(server.requestCount("/redirect"), redirect ? 1 : 0);
    QVERIFY(server.request("/denied").contains("User-Agent: TuneScape/7.0.0\r\n"));
    recorder.stopRecording();
    QCOMPARE(failed.size(), 1);
    QCOMPARE(finished.size(), 0);
}

void TuneScapeTests::testLiveRadioStreams()
{
    const QUrl first(qEnvironmentVariable("TUNESCAPE_LIVE_STREAM_A"));
    const QUrl second(qEnvironmentVariable("TUNESCAPE_LIVE_STREAM_B"));
    if (first.isEmpty() || second.isEmpty())
        QSKIP("Supply TUNESCAPE_LIVE_STREAM_A and TUNESCAPE_LIVE_STREAM_B to test live radio.");
    for (const auto &url : {first, second}) {
        QVERIFY(url.isValid() && !url.host().isEmpty());
        QVERIFY(url.scheme() == "http" || url.scheme() == "https");
    }
    QVERIFY(first != second);
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    RadioBrowserApi catalog({}, 1500);
    RadioAudioManager backend;
    PlaybackController playback(backend);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites(directory.filePath("favorites.txt"));
    RadioList list(&ui, &favorites, &catalog, &playback);
    playback.setVolume(0);
    using State = PlaybackController::State;
    const auto a = playbackStation("A", first);
    const auto b = playbackStation("B", second);
    for (const auto &station : {a, b, a}) {
        const QPointer<QMediaPlayer> retired(backend.findChild<QMediaPlayer *>());
        playback.play(station);
        QVERIFY2(waitForAudio(playback, backend), qPrintable(playback.lastError()));
        QVERIFY(retired.isNull());
        QCOMPARE(playback.streamUrl(), QUrl(station.streamUrl));
        qInfo() << "Decoded live audio:" << station.station << QUrl(station.streamUrl).scheme();
    }
    auto &recording = list.getStreamRecorder();
    QSignalSpy failures(&recording, &StreamRecorder::recordingFailed);
    const auto recordingError = [&] {
        return failures.isEmpty() ? QByteArray("No bytes received before test timeout")
                                 : failures.last().first().toString().toUtf8();
    };
    recording.startRecording(playback.streamUrl(), a.station, "mp3", directory.path());
    QVERIFY2(QTest::qWaitFor([&] { return recording.bytesWritten() > 0 || !failures.isEmpty(); }, 10000)
             && recording.bytesWritten() > 0, recordingError().constData());
    const auto firstRecording = recording.filePath();
    for (int cycle = 0; cycle < 2; ++cycle) {
        playback.pause();
        QCOMPARE(playback.state(), State::Paused);
        QTRY_VERIFY(backend.findChildren<QMediaPlayer *>().isEmpty());
        const auto pausedBytes = recording.bytesWritten();
        QTRY_VERIFY_WITH_TIMEOUT(recording.bytesWritten() > pausedBytes, 10000);
        playback.resume();
        QVERIFY2(waitForAudio(playback, backend), qPrintable(playback.lastError()));
    }
    playback.play(b);
    QCOMPARE(recording.state(), StreamRecorder::State::Idle);
    const auto firstBytes = recording.bytesWritten();
    QCOMPARE(QFileInfo(firstRecording).size(), firstBytes);
    QVERIFY2(waitForAudio(playback, backend), qPrintable(playback.lastError()));
    recording.startRecording(playback.streamUrl(), b.station, "mp3", directory.path());
    QVERIFY2(QTest::qWaitFor([&] { return recording.bytesWritten() > 0 || !failures.isEmpty(); }, 10000)
             && recording.bytesWritten() > 0, recordingError().constData());
    const auto secondRecording = recording.filePath();
    playback.stop();
    QCOMPARE(playback.state(), State::Stopped);
    QCOMPARE(recording.state(), StreamRecorder::State::Idle);
    QVERIFY(recording.bytesWritten() > 0);
    QCOMPARE(QFileInfo(secondRecording).size(), recording.bytesWritten());
    QCOMPARE(QFileInfo(firstRecording).size(), firstBytes);
    QTRY_VERIFY(backend.findChildren<QMediaPlayer *>().isEmpty());
    QCOMPARE(backend.findChildren<QAudioOutput *>().size(), 1);
}

void TuneScapeTests::testJsonListProcessorConnection()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 1500);
    QList<RadioBrowserApi::Result> results;
    api.request(QUrl("stations"), this, [&](auto, const auto &result) { results.append(result); });
    QVERIFY(results.isEmpty());
    QTRY_VERIFY(http.client("/stations"));
    QVERIFY(http.respondJson("/stations", "[]"));
    QTRY_COMPARE(results.size(), 1);
    QCOMPARE(results.first().status, RadioBrowserApi::Status::EmptyResult);
    QVERIFY(results.first().data.isEmpty());
}

void TuneScapeTests::testJsonListProcessorStationLoaded()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 1500);
    QList<RadioBrowserApi::Result> results;
    api.request(QUrl("stations"), this, [&](auto, const auto &result) { results.append(result); });
    QTRY_VERIFY(http.client("/stations"));
    const QByteArray payload = R"json([{
        "name": "  - Test Radio  ",
        "tags": " jazz,rock",
        "country": " Poland ",
        "homepage": "https://station.example/",
        "url": "http://stream.example/playlist",
        "url_resolved": "https://stream.example/live",
        "stationuuid": "87654321-4321-4321-4321-123456789abc",
        "favicon": "https://station.example/icon.png",
        "codec": "MP3",
        "language": "polish",
        "state": "Mazovia",
        "countrycode": "PL",
        "bitrate": 128,
        "votes": 7,
        "clickcount": 13
    }])json";
    QVERIFY(http.respondJson("/stations", payload));
    QTRY_COMPARE(results.size(), 1);
    QCOMPARE(results.first().status, RadioBrowserApi::Status::Success);
    const auto stations = JsonListProcessor::stationsFromJson(results.first().data);
    QCOMPARE(stations.size(), 1);

    const auto &station = stations.first();
    QCOMPARE(station.station, QStringLiteral("Test Radio"));
    QCOMPARE(station.genre, QStringLiteral("jazz"));
    QCOMPARE(station.country, QStringLiteral("Poland"));
    QCOMPARE(station.homepage, QStringLiteral("https://station.example/"));
    QCOMPARE(station.streamUrl, QStringLiteral("https://stream.example/live"));
    QCOMPARE(station.stationUuid, QUuid(QStringLiteral("87654321-4321-4321-4321-123456789abc")));
    QCOMPARE(station.iconUrl, QStringLiteral("https://station.example/icon.png"));
    QCOMPARE(station.codec, QStringLiteral("MP3"));
    QCOMPARE(station.language, QStringLiteral("polish"));
    QCOMPARE(station.state, QStringLiteral("Mazovia"));
    QCOMPARE(station.countryCode, QStringLiteral("PL"));
    QCOMPARE(station.bitrate, 128);
    QCOMPARE(station.votes, 7);
    QCOMPARE(station.clickCount, 13);
}

void TuneScapeTests::testCatalogResponseErrors_data()
{
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<QByteArray>("status");
    QTest::addColumn<int>("expected");
    using Status = RadioBrowserApi::Status;
    QTest::newRow("empty-body") << QByteArray() << QByteArray("200 OK") << int(Status::InvalidResponse);
    QTest::newRow("invalid-json") << QByteArray("[invalid]") << QByteArray("200 OK") << int(Status::InvalidResponse);
    QTest::newRow("wrong-shape") << QByteArray("[1]") << QByteArray("200 OK") << int(Status::InvalidResponse);
    QTest::newRow("http-404") << QByteArray("[]") << QByteArray("404 Not Found") << int(Status::NetworkError);
    QTest::newRow("http-503") << QByteArray("[]") << QByteArray("503 Service Unavailable") << int(Status::NetworkError);
}

void TuneScapeTests::testCatalogResponseErrors()
{
    QFETCH(QByteArray, body);
    QFETCH(QByteArray, status);
    QFETCH(int, expected);
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 1500);
    QList<RadioBrowserApi::Result> results;
    api.request(QUrl("errors"), this, [&](auto, const auto &result) { results.append(result); });
    QTRY_VERIFY(http.client("/errors"));
    QVERIFY(http.respondJson("/errors", body, status));
    QTRY_COMPARE(results.size(), 1);
    QCOMPARE(int(results.first().status), expected);
    QVERIFY(results.first().data.isEmpty());
    QVERIFY(!results.first().detail.isEmpty());
}

void TuneScapeTests::testRadioStationsGenerateFullAddress()
{
    const auto endpoint = RadioBrowserApi::endpoint("json/stations/search", "name", QStringLiteral("Łódź + & /"));
    const auto first = RadioBrowserApi::baseUrlForTarget("first.example.").resolved(endpoint);
    const auto second = RadioBrowserApi::baseUrlForTarget("second.example", 8443).resolved(endpoint);
    QCOMPARE(first.toEncoded(), QByteArray("https://first.example/json/stations/search?name=%C5%81%C3%B3d%C5%BA%20%2B%20%26%20%2F"));
    QCOMPARE(second.port(), 8443);
    QCOMPARE(second.host(), QString("second.example"));
}

void TuneScapeTests::testCatalogTimeout()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 200);
    QList<RadioBrowserApi::Result> results;
    bool timerRan = false;
    api.request(QUrl("stall"), this, [&](auto, const auto &result) { results.append(result); });
    QTimer::singleShot(10, &api, [&] { timerRan = true; });
    QTRY_VERIFY(http.client("/stall"));
    QTRY_COMPARE(results.size(), 1);
    QVERIFY(timerRan);
    QCOMPARE(results.first().status, RadioBrowserApi::Status::Timeout);
    QTRY_COMPARE(http.client("/stall")->state(), QAbstractSocket::UnconnectedState);
}

void TuneScapeTests::testCatalogMirrorFallback()
{
    TestHttpServer broken;
    TestHttpServer working;
    QVERIFY(broken.listen());
    QVERIFY(working.listen());
    QTcpServer unused;
    QVERIFY(unused.listen(QHostAddress::LocalHost));
    const QUrl refused(QStringLiteral("http://127.0.0.1:%1/").arg(unused.serverPort()));
    unused.close();

    RadioBrowserApi api({refused, broken.url("/"), working.url("/")}, 1500);
    QList<RadioBrowserApi::Result> results;
    api.request(QUrl("stations"), this, [&](auto, const auto &result) { results.append(result); });
    QTRY_VERIFY(broken.client("/stations"));
    QVERIFY(broken.respondJson("/stations", "malformed"));
    QTRY_VERIFY(working.client("/stations"));
    QVERIFY(working.respondJson("/stations", "[{\"name\":\"Available\"}]"));
    QTRY_COMPARE(results.size(), 1);
    QCOMPARE(results.first().status, RadioBrowserApi::Status::Success);
    QCOMPARE(JsonListProcessor::stationsFromJson(results.first().data).first().station, QString("Available"));
}

void TuneScapeTests::testCatalogCancellation()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 1500);
    QList<RadioBrowserApi::Result> results;
    const auto pending = api.request(QUrl("pending"), this, [&](auto, const auto &result) { results.append(result); });
    const auto active = api.request(QUrl("active"), this, [&](auto, const auto &result) { results.append(result); });
    api.cancel(pending);
    QTRY_VERIFY(http.client("/active"));
    api.cancel(active);
    api.cancel(active);
    QCOMPARE(results.size(), 2);
    QCOMPARE(results.at(0).status, RadioBrowserApi::Status::Cancelled);
    QCOMPARE(results.at(1).status, RadioBrowserApi::Status::Cancelled);
    QVERIFY(!http.client("/pending"));
    QTRY_COMPARE(http.client("/active")->state(), QAbstractSocket::UnconnectedState);
    QCOMPARE(results.size(), 2);
}

void TuneScapeTests::testCatalogCancellationDuringFailover()
{
    TestHttpServer first;
    TestHttpServer second;
    TestHttpServer third;
    QVERIFY(first.listen());
    QVERIFY(second.listen());
    QVERIFY(third.listen());
    RadioBrowserApi api({first.url("/"), second.url("/"), third.url("/")}, 1500);
    QList<RadioBrowserApi::Result> results;
    const auto id = api.request(QUrl("failover"), this, [&](auto, const auto &result) { results.append(result); });
    QTRY_VERIFY(first.client("/failover"));
    QVERIFY(first.respondJson("/failover", "[]", "503 Service Unavailable"));
    QTRY_VERIFY(second.client("/failover"));
    api.cancel(id);
    QTRY_COMPARE(second.client("/failover")->state(), QAbstractSocket::UnconnectedState);
    QCOMPARE(results.size(), 1);
    QCOMPARE(results.first().status, RadioBrowserApi::Status::Cancelled);
    QVERIFY(!third.client("/failover"));
}

void TuneScapeTests::testCatalogOutOfOrder()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 1500);
    QList<RadioBrowserApi::RequestId> order;
    QStringList names;
    const auto completion = [&](auto id, const auto &result) {
        order.append(id);
        const auto stations = JsonListProcessor::stationsFromJson(result.data);
        names.append(stations.isEmpty() ? QString() : stations.first().station);
    };
    const auto first = api.request(QUrl("first"), this, completion);
    const auto second = api.request(QUrl("second"), this, completion);
    QTRY_VERIFY(http.client("/first"));
    QTRY_VERIFY(http.client("/second"));
    QVERIFY(http.respondJson("/second", "[{\"name\":\"Second\"}]"));
    QTRY_COMPARE(order.size(), 1);
    QCOMPARE(order.first(), second);
    QVERIFY(http.respondJson("/first", "[{\"name\":\"First\"}]"));
    QTRY_COMPARE(order.size(), 2);
    QCOMPARE(order.last(), first);
    QCOMPARE(names, (QStringList{"Second", "First"}));
}

void TuneScapeTests::testCatalogReceiverDestruction()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 1500);
    auto receiver = std::make_unique<QObject>();
    int calls = 0;
    api.request(QUrl("close"), receiver.get(), [&](auto, const auto &) { ++calls; });
    QTRY_VERIFY(http.client("/close"));
    receiver.reset();
    QTRY_COMPARE(http.client("/close")->state(), QAbstractSocket::UnconnectedState);
    QCOMPARE(calls, 0);
}

void TuneScapeTests::testCatalogListsDoNotOverwriteVisibleSelection()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 2000);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    RadioExplorer explorer(&ui);
    explorer.createMenu();
    FavoriteManager favorites;
    RadioList radioList(&ui, &favorites, &api);
    radioList.setMainWindow(&window);
    QSignalSpy lists(&radioList, &RadioList::catalogPlaylistLoaded);
    radioList.loadAllData();
    window.show();

    const QByteArray top = "/json/stations/topvote/20";
    const QByteArray popular = "/json/stations/topclick/20";
    const QByteArray newest = "/json/stations/lastchange/20";
    QTRY_VERIFY(http.client(top) && http.client(popular) && http.client(newest));
    QVERIFY(window.isVisible());
    QCOMPARE(radioList.stationModel().size(), 0);
    auto *tree = ui.treeView->model();
    const auto library = tree->index(0, 0);
    const auto popularIndex = tree->index(1, 0, library);
    QVERIFY(popularIndex.isValid());
    emit ui.treeView->clicked(popularIndex);

    auto *progress = window.findChild<QWidget *>("catalogProgress");
    QVERIFY(progress && progress->isVisible());
    QVERIFY(http.respondJson(top, "[{\"name\":\"Top station\"}]"));
    QTRY_COMPARE(radioList.stations(TOP).size(), 1);
    QVERIFY(progress->isVisible()); // Top must not close the indicator for Popular.

    radioList.selectPlaylist(NEW);
    QVERIFY(progress->isVisible());
    radioList.selectPlaylist(FAVORITE);
    QVERIFY(!progress->isVisible());
    emit ui.treeView->clicked(popularIndex);
    QVERIFY(progress->isVisible());
    QVERIFY(http.respondJson(popular, "[{\"name\":\"Popular station\"}]"));
    QTRY_COMPARE(radioList.stationModel().size(), 1);
    QVERIFY(!progress->isVisible());
    QCOMPARE(radioList.stationModel().station(0).station, QString("Popular station"));
    QVERIFY(http.respondJson(newest, "[{\"name\":\"New station\"}]"));
    QTRY_COMPARE(lists.size(), 3);
    QCOMPARE(radioList.stationModel().station(0).station, QString("Popular station"));
    QCOMPARE(radioList.stations(Stations::NEW).first().station, QString("New station"));
    emit ui.treeView->clicked(tree->index(0, 0, library));
    QCOMPARE(radioList.stationModel().station(0).station, QString("Top station"));
}

void TuneScapeTests::testCatalogLoadingLifecycle_data()
{
    QTest::addColumn<QString>("outcome");
    for (const auto *outcome : {"success", "error", "timeout", "cancel", "countries"})
        QTest::newRow(outcome) << QString::fromLatin1(outcome);
}

void TuneScapeTests::testCatalogLoadingLifecycle()
{
    QFETCH(QString, outcome);
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, outcome == "timeout" ? 450 : 6000);
    ControlledAudio audio;
    PlaybackController playback(audio);
    Theme theme(*qApp);
    MainWindow window(theme, nullptr, &api, &playback);
    window.show();
    auto *ui = window.getUi();
    const auto *progress = window.findChild<QWidget *>("catalogProgress");
    const auto *list = window.findChild<RadioList *>();
    QVERIFY(progress && list);
    const QByteArray top = "/json/stations/topvote/20";
    QTRY_VERIFY(http.client(top));
    QVERIFY(progress->isVisible());
    QVERIFY(http.request(top).contains("User-Agent: TuneScape/7.0.0\r\n"));
    if (outcome == "success") {
        const auto json = "[{\"name\":\"A long radio station name in the station browser\",\"favicon\":\""
            + http.url("/pending-icon.png").toEncoded() + "\"}]";
        QVERIFY(http.respondJson(top, json));
        QTRY_COMPARE(list->stationModel().size(), 1);
        QTRY_VERIFY(http.client("/pending-icon.png"));
        QVERIFY(!progress->isVisible());
        QTest::qWait(4200); // The old QProgressDialog's internal timer fired at 4000 ms.
        QCOMPARE(http.client("/pending-icon.png")->state(), QAbstractSocket::ConnectedState);
    } else if (outcome == "error") {
        QVERIFY(http.respond(http.client(top), "{}", 2, "503 Unavailable", "application/json"));
        http.client(top)->disconnectFromHost();
        QTRY_VERIFY(ui->statusbar->currentMessage().contains("503"));
    } else if (outcome == "cancel") {
        auto *cancel = window.findChild<QPushButton *>("cancelCatalogRequest");
        QVERIFY(cancel);
        cancel->click();
        QTRY_COMPARE(http.client(top)->state(), QAbstractSocket::UnconnectedState);
    } else if (outcome == "countries") {
        ui->countriesButton->click();
        QTRY_VERIFY(http.client("/json/countries"));
        QVERIFY(http.respondJson(top, "[{\"name\":\"Late Top\"}]"));
        QTRY_COMPARE(list->stations(TOP).size(), 1);
        QVERIFY(progress->isVisible());
        QVERIFY(http.respondJson("/json/countries", "[{\"name\":\"Poland\",\"iso_3166_1\":\"PL\"}]"));
        QTRY_COMPARE(ui->comboBox->count(), 1);
    } else {
        QTRY_VERIFY(ui->statusbar->currentMessage().contains("timed out"));
    }
    QTRY_VERIFY(!progress->isVisible());
    QVERIFY(window.findChildren<QProgressDialog *>().isEmpty());
}

void TuneScapeTests::testCatalogCountrySearchAndTabChange()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 2000);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    RadioList radioList(&ui, &favorites, &api, &playback);
    Country country;
    country.setData(&ui, &radioList);
    ui.tabRadioListWidget->setCurrentWidget(ui.listCountries);
    QTRY_VERIFY(http.client("/json/countries"));
    QVERIFY(http.respondJson("/json/countries",
        "[{\"name\":\"Poland\",\"iso_3166_1\":\"PL\"},{\"name\":\"United Kingdom\",\"iso_3166_1\":\"GB\"}]"));
    QTRY_COMPARE(ui.comboBox->count(), 2);
    const auto selectCountry = [&ui](int index) {
        ui.comboBox->setCurrentIndex(index);
        emit ui.comboBox->textActivated(ui.comboBox->currentText());
    };

    selectCountry(0);
    const QByteArray first = "/json/stations/search?countrycode=PL";
    QTRY_VERIFY(http.client(first));
    selectCountry(1);
    const QByteArray second = "/json/stations/search?countrycode=GB";
    QTRY_VERIFY(http.client(second));
    QTRY_COMPARE(http.client(first)->state(), QAbstractSocket::UnconnectedState);
    QVERIFY(http.respondJson(second, "[{\"name\":\"Current country\"}]"));
    auto *model = qobject_cast<RadioStationsModel *>(ui.tableOfCoutries->model());
    QVERIFY(model);
    QTRY_COMPARE(model->size(), 1);
    QCOMPARE(model->station(0).station, QString("Current country"));

    const auto station = playbackStation("Playing from country", http.url("/country-live"));
    model->setStations({station});
    emit ui.tableOfCoutries->doubleClicked(model->index(0, 0));
    audio.confirmPlaying();
    QCOMPARE(playback.state(), PlaybackController::State::Playing);
    selectCountry(0);
    auto *old = http.client(first);
    QTRY_VERIFY(http.client(first) != old);
    ui.tabRadioListWidget->setCurrentIndex(0);
    QTRY_COMPARE(http.client(first)->state(), QAbstractSocket::UnconnectedState);
    QCOMPARE(model->size(), 0);
    QCOMPARE(playback.state(), PlaybackController::State::Playing);
    QCOMPARE(playback.streamUrl(), QUrl(station.streamUrl));
    QCOMPARE(audio.attempts.size(), 1);
}

void TuneScapeTests::testCatalogSearchReplacementAndCancellation()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 4000);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites;
    RadioList radioList(&ui, &favorites, &api);
    window.show();

    const auto search = [&ui](const QString &name) {
        ui.serachInput->setText(name);
        emit ui.serachInput->returnPressed();
    };
    auto *progress = window.findChild<QWidget *>("catalogProgress");
    QVERIFY(progress);
    auto *cancel = progress->findChild<QPushButton *>("cancelCatalogRequest");
    QVERIFY(cancel);

    search("old");
    const QByteArray old = "/json/stations/search?name=old";
    QTRY_VERIFY(http.client(old));
    QVERIFY(http.respond(http.client(old), "[", 15, "200 OK", "application/json"));
    search("fresh + one");
    const QByteArray fresh = "/json/stations/search?name=fresh%20%2B%20one";
    QTRY_VERIFY(http.client(fresh));
    QTRY_COMPARE(http.client(old)->state(), QAbstractSocket::UnconnectedState);
    QVERIFY(http.respondJson(fresh, "[{\"name\":\"Fresh result\"}]"));
    QTRY_COMPARE(radioList.stationModel().size(), 1);
    QCOMPARE(radioList.stationModel().station(0).station, QString("Fresh result"));

    for (int attempt = 0; attempt < 3; ++attempt) {
        const QString name = QStringLiteral("cancel-%1").arg(attempt);
        const QByteArray target = "/json/stations/search?name=" + name.toLatin1();
        search(name);
        QTRY_VERIFY(http.client(target));
        QTRY_VERIFY(progress->isVisible());
        cancel->click();
        QTRY_COMPARE(http.client(target)->state(), QAbstractSocket::UnconnectedState);
        QVERIFY(!progress->isVisible());
        QCOMPARE(radioList.stationModel().size(), 0);
    }
}

void TuneScapeTests::testCatalogStationDetailsIgnorePreviousRequest()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 2000);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    RadioList radioList(&ui, &favorites, &api, &playback);

    auto previous = playbackStation("Previous", http.url("/previous-live"));
    previous.iconUrl = http.url("/old-icon").toString();
    playback.play(previous);
    const QByteArray first = "/json/stations/search?name=Previous&nameExact=true";
    QTRY_VERIFY(http.client(first) && http.client("/old-icon"));

    auto current = playbackStation("Cached", http.url("/current-live"));
    current.stationUuid = QUuid("87654321-4321-4321-4321-123456789abc");
    playback.play(current);
    const QByteArray second = "/json/stations/byuuid/87654321-4321-4321-4321-123456789abc";
    QCOMPARE(ui.tableWidget->item(0, 1)->text(), current.station);
    QTRY_VERIFY(http.client(second));
    QTRY_COMPARE(http.client(first)->state(), QAbstractSocket::UnconnectedState);
    QTRY_COMPARE(http.client("/old-icon")->state(), QAbstractSocket::UnconnectedState);
    QVERIFY(http.respondJson(second, "[{\"name\":\"Current\",\"codec\":\"AAC\",\"clicktrend\":11}]"));
    QTRY_COMPARE(ui.tableWidget->item(0, 1)->text(), QString("Current"));
    QCOMPARE(ui.tableWidget->item(5, 1)->text(), QString("AAC"));
    QCOMPARE(ui.tableWidget->item(8, 1)->text(), QString("11"));

    auto legacy = playbackStation("Shared", http.url("/selected"));
    playback.play(legacy);
    const QByteArray third = "/json/stations/search?name=Shared&nameExact=true";
    QTRY_VERIFY(http.client(third));
    const QByteArray matches = QByteArray(R"([
        {"name":"Shared","url_resolved":"https://stream.example/other","codec":"FLAC"},
        {"name":"Shared","url_resolved":"%selected%","codec":"MP3"}
    ])").replace("%selected%", legacy.streamUrl.toUtf8());
    QVERIFY(http.respondJson(third, matches));
    QTRY_COMPARE(ui.tableWidget->item(5, 1)->text(), QString("MP3"));
}

void TuneScapeTests::testCatalogFailureLeavesPlaybackAndRecordingRunning()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 1500);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    RadioList radioList(&ui, &favorites, &api, &playback);
    playback.play(playbackStation("Station", http.url("/metadata")));
    audio.confirmPlaying();
    auto &recorder = radioList.getStreamRecorder();
    recorder.startRecording(http.url("/live"), "Station", "MP3", directory.path());
    QTRY_VERIFY(http.client("/live"));
    QVERIFY(http.respond(http.client("/live"), "first"));
    QTRY_COMPARE(recorder.bytesWritten(), 5);

    ui.serachInput->setText("broken");
    emit ui.serachInput->returnPressed();
    const QByteArray target = "/json/stations/search?name=broken";
    QTRY_VERIFY(http.client(target));
    QVERIFY(http.respondJson(target, "", "503 Service Unavailable"));
    QTRY_VERIFY(ui.statusbar->currentMessage().contains("503"));
    QCOMPARE(playback.state(), PlaybackController::State::Playing);
    QCOMPARE(recorder.state(), StreamRecorder::State::Recording);
    auto *failedRequest = http.client(target);
    emit ui.serachInput->returnPressed();
    QTRY_VERIFY(http.client(target) != failedRequest);
    QVERIFY(http.respondJson(target, "[{\"name\":\"Recovered\"}]"));
    QTRY_COMPARE(radioList.stationModel().size(), 1);
    QCOMPARE(radioList.stationModel().station(0).station, QString("Recovered"));
    QCOMPARE(http.client("/live")->write("more"), 4);
    QTRY_COMPARE(recorder.bytesWritten(), 9);
    ui.playPause->click();
    QCOMPARE(playback.state(), PlaybackController::State::Paused);
    ui.stop->click();
    QCOMPARE(recorder.state(), StreamRecorder::State::Idle);
    QCOMPARE(fileContents(recorder.filePath()), QByteArray("firstmore"));
}

void TuneScapeTests::testImagesShareDownloadsAndCacheAcrossViews()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    IconLoader loader;
    QObject table;
    QObject tray;
    QObject details;
    const auto url = http.url("/shared");
    QPixmap inTable;
    QPixmap inTray;
    QPixmap inDetails;
    loader.request(url, {20, 20}, 1, &table, [&](auto, const auto &pixmap) { inTable = pixmap; });
    loader.request(url, {32, 32}, 1, &tray, [&](auto, const auto &pixmap) { inTray = pixmap; });
    loader.request(url, {120, 120}, 2, &details, [&](auto, const auto &pixmap) { inDetails = pixmap; });
    QTRY_VERIFY(http.client("/shared"));
    QVERIFY(http.respondImage("/shared", imageFixture({48, 24}, Qt::blue)));
    QTRY_VERIFY(!inTable.isNull() && !inTray.isNull() && !inDetails.isNull());
    QCOMPARE(inTable.size(), QSize(20, 10));
    QCOMPARE(inTray.size(), QSize(32, 16));
    QCOMPARE(inDetails.size(), QSize(240, 120));
    QCOMPARE(inDetails.devicePixelRatio(), 2.0);

    for (int index = 0; index < 4; ++index) {
        loader.request(http.url(QStringLiteral("/slow-%1").arg(index)), {20, 20}, 1, &tray,
                       [](auto, const auto &) {}, IconLoader::Priority::Background);
    }
    QTRY_VERIFY(http.client("/slow-3"));
    inDetails = {};
    loader.request(url, {120, 120}, 2, &details, [&](auto, const auto &pixmap) { inDetails = pixmap; });
    QTRY_VERIFY_WITH_TIMEOUT(!inDetails.isNull(), 1000);
    QCOMPARE(http.requestCount("/shared"), 1);
    QCOMPARE(http.client("/slow-0")->state(), QAbstractSocket::ConnectedState);
}

void TuneScapeTests::testWebPStationAndArtwork()
{
    const auto formats = QImageReader::supportedImageFormats();
    qInfo().noquote() << "Qt runtime:" << QLibraryInfo::build();
    qInfo() << "Image formats:" << formats << "plugin paths:" << QCoreApplication::libraryPaths();
    if (!formats.contains("webp")) {
        if (qEnvironmentVariableIntValue("TUNESCAPE_REQUIRE_WEBP") == 1)
            QFAIL("Release verification requires the official Qt Image Formats WebP plugin.");
        QSKIP("Qt Image Formats WebP plugin is absent in this developer kit.");
    }
    QElapsedTimer timing;
    timing.start();
    for (int i = 0; i < 300; ++i)
        QVERIFY(webp_probe::canDecode());
    qInfo() << "300 small WebP decode/probe calls in ms:" << timing.nsecsElapsed() / 1.e6;
    const auto fixture = webp_probe::sample();
    const auto original = QImage::fromData(fixture, "webp");

    TestHttpServer http;
    QVERIFY(http.listen());
    IconLoader loader;
    RadioStationsModel model;
    QTableView table;
    table.setModel(&model);
    table.setIconSize(QSize(16, 16));
    table.resize(360, 160);
    auto station = playbackStation("WebP fixture", http.url("/stream"));
    station.iconUrl = http.url("/webp").toString();
    model.setStations({station});
    const auto decoration = [&] { return qvariant_cast<QIcon>(model.index(0, 0).data(Qt::DecorationRole)); };
    const auto fallback = decoration().cacheKey();
    model.bindIcons(&table, &loader);
    table.show();
    QTRY_VERIFY(http.client("/webp"));

    // The Now Playing panel uses the same IconLoader as the station list.
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    TrackView panel(&ui, nullptr, &loader);
    music_data::Track track;
    track.title = "Cover fixture";
    track.coverUrl = station.iconUrl;
    panel.setTrack(track);
    QVERIFY(http.respond(http.client("/webp"), fixture, fixture.size(), "200 OK", "image/webp"));
    http.client("/webp")->disconnectFromHost();
    QTRY_VERIFY(decoration().cacheKey() != fallback);
    QTRY_VERIFY(ui.description->toPlainText().contains("Cover loaded."));
    const auto displayed = decoration().pixmap(16, 16).toImage().convertToFormat(QImage::Format_ARGB32);
    QCOMPARE(displayed.pixelColor(8, 8), original.pixelColor(8, 8));
    QPixmap cached;
    loader.request(http.url("/webp"), {16, 16}, 1, this, [&](auto, const QPixmap &pixmap) { cached = pixmap; });
    QTRY_VERIFY(!cached.isNull());
    QCOMPARE(http.requestCount("/webp"), 1);
}

void TuneScapeTests::testWebPFailures_data()
{
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<QByteArray>("mime");
    QTest::newRow("truncated-webp") << webp_probe::sample().left(24) << QByteArray("image/webp");
    QTest::newRow("html-mislabeled-webp") << QByteArray("<html><body>error</body></html>") << QByteArray("image/webp");
    QByteArray oversized = webp_probe::sample();
    oversized.resize(2 * 1024 * 1024 + 1, '\0');
    QTest::newRow("over-download-limit") << oversized << QByteArray("image/webp");
}

void TuneScapeTests::testWebPFailures()
{
    QFETCH(QByteArray, body);
    QFETCH(QByteArray, mime);
    TestHttpServer http;
    QVERIFY(http.listen());
    IconLoader loader;
    int completed = 0;
    QSignalSpy diagnostic(&loader, &IconLoader::diagnostic);
    auto request = [&] {
        loader.request(http.url("/bad-webp"), {16, 16}, 1, this, [&](auto, const QPixmap &result) {
            QVERIFY(result.isNull());
            ++completed;
        });
    };
    request();
    QTRY_VERIFY(http.client("/bad-webp"));
    QVERIFY(http.respond(http.client("/bad-webp"), body, body.size(), "200 OK", mime));
    http.client("/bad-webp")->disconnectFromHost();
    QTRY_COMPARE(completed, 1);
    if (body.size() > 2 * 1024 * 1024) {
        QTRY_VERIFY(!diagnostic.isEmpty());
        QCOMPARE(diagnostic.last().at(0).toJsonObject()["stopReason"].toString(), QString("size-limit"));
    }
    request();
    QTRY_COMPARE(completed, 2);
    QCOMPARE(http.requestCount("/bad-webp"), 1);

    RadioStationsModel model;
    QTableView table;
    table.setModel(&model);
    auto station = playbackStation("Failed image", http.url("/stream"));
    station.iconUrl = http.url("/bad-webp").toString();
    model.setStations({station});
    const auto decoration = [&] { return qvariant_cast<QIcon>(model.index(0, 0).data(Qt::DecorationRole)); };
    const auto fallback = decoration();
    QVERIFY(!fallback.isNull());
    model.bindIcons(&table, &loader);
    table.show();
    QTest::qWait(80);
    QCOMPARE(decoration().cacheKey(), fallback.cacheKey());
    QCOMPARE(http.requestCount("/bad-webp"), 1);
}

void TuneScapeTests::testIconFormatCompatibility_data()
{
    QTest::addColumn<QByteArray>("format");
    QTest::addColumn<QByteArray>("mime");
    QTest::newRow("png") << QByteArray("png") << QByteArray("image/png");
    QTest::newRow("jpeg") << QByteArray("jpeg") << QByteArray("image/jpeg");
    QTest::newRow("gif") << QByteArray("gif") << QByteArray("image/gif");
    QTest::newRow("ico") << QByteArray("ico") << QByteArray("image/vnd.microsoft.icon");
    QTest::newRow("svg") << QByteArray("svg") << QByteArray("image/svg+xml");
}

void TuneScapeTests::testIconFormatCompatibility()
{
    QFETCH(QByteArray, format);
    QFETCH(QByteArray, mime);
    if (!QImageReader::supportedImageFormats().contains(format)) {
        if (qEnvironmentVariableIntValue("TUNESCAPE_REQUIRE_WEBP") == 1)
            QFAIL("A standard image-format plugin is missing from the Release kit.");
        QSKIP("This developer kit does not provide the image-format plugin.");
    }
    QByteArray bytes;
    if (format == "gif") {
        // Minimal original solid-color 1x1 GIF fixture.
        bytes = QByteArray::fromHex("474946383961010001008000000044aa0000002c00000000010001000002024401003b");
    } else if (format == "svg") {
        bytes = "<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>"
                "<rect width='16' height='16' fill='blue'/></svg>";
    } else {
        QImage image(16, 16, QImage::Format_RGB32);
        image.fill(Qt::blue);
        QBuffer encoded(&bytes);
        QVERIFY(encoded.open(QIODevice::WriteOnly));
        QVERIFY(image.save(&encoded, format.constData()));
    }
    TestHttpServer http;
    QVERIFY(http.listen());
    IconLoader loader;
    QPixmap result;
    loader.request(http.url("/format"), {16, 16}, 1, this, [&](auto, const QPixmap &pixmap) { result = pixmap; });
    QTRY_VERIFY(http.client("/format"));
    QVERIFY(http.respond(http.client("/format"), bytes, bytes.size(), "200 OK", mime));
    http.client("/format")->disconnectFromHost();
    QTRY_VERIFY(!result.isNull());
    QCOMPARE(http.requestCount("/format"), 1);
}

void TuneScapeTests::testImageFailures_data()
{
    QTest::addColumn<QString>("target");
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<QByteArray>("status");
    QTest::newRow("empty-url") << QString() << QByteArray() << QByteArray();
    QTest::newRow("invalid-url") << QString("http://[bad") << QByteArray() << QByteArray();
    QTest::newRow("http-404") << QString("/not-found") << QByteArray() << QByteArray("404 Not Found");
    QTest::newRow("not-an-image") << QString("/bad-image") << QByteArray("bad") << QByteArray("200 OK");
}

void TuneScapeTests::testImageFailures()
{
    QFETCH(QString, target);
    QFETCH(QByteArray, body);
    QFETCH(QByteArray, status);
    TestHttpServer http;
    QVERIFY(http.listen());
    IconLoader loader;
    const QUrl url = status.isEmpty() ? QUrl(target) : http.url(target);
    QList<QPixmap> results;
    const auto complete = [&](auto, const auto &pixmap) { results.append(pixmap); };
    loader.request(url, {20, 20}, 1, this, complete);
    if (!status.isEmpty()) {
        QTRY_VERIFY(http.client(target.toUtf8()));
        QVERIFY(http.respondImage(target.toUtf8(), body, status));
    }
    QTRY_COMPARE(results.size(), 1);
    QVERIFY(results.first().isNull());
    loader.request(url, {32, 32}, 1, this, complete);
    QTRY_COMPARE(results.size(), 2);
    QVERIFY(results.last().isNull());
    QCOMPARE(http.requestCount(), status.isEmpty() ? 0 : 1);
}

void TuneScapeTests::testImageTimeoutAndConcurrencyLimit()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    IconLoader loader(nullptr, 4096, 700);
    int failed = 0;
    const auto completed = [&](auto, const auto &pixmap) { failed += pixmap.isNull(); };
    for (int index = 0; index < 5; ++index) {
        loader.request(http.url(QStringLiteral("/%1").arg(index)), {20, 20}, 1, this,
                       completed, IconLoader::Priority::Background);
    }
    loader.request(http.url("/visible"), {20, 20}, 1, this, completed);
    QTRY_COMPARE(http.requestCount(), 4);
    QVERIFY(http.client("/visible"));
    QVERIFY(!http.client("/3"));
    QVERIFY(!http.client("/4"));
    QTRY_COMPARE(http.requestCount(), 6);
    QTRY_COMPARE(failed, 6);
    for (int index = 0; index < 5; ++index)
        QTRY_COMPARE(http.client("/" + QByteArray::number(index))->state(), QAbstractSocket::UnconnectedState);
}

void TuneScapeTests::testImageCacheEviction()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    IconLoader loader(nullptr, 2400);
    const auto png = imageFixture({24, 24}, Qt::red);
    QVERIFY(!png.isEmpty());
    QPixmap result;
    const auto load = [&](const QString &path) {
        result = {};
        loader.request(http.url(path), {20, 20}, 1, this,
                       [&](auto, const auto &pixmap) { result = pixmap; });
    };
    load("/first");
    QTRY_VERIFY(http.client("/first"));
    QVERIFY(http.respondImage("/first", png));
    QTRY_VERIFY(!result.isNull());
    load("/second");
    QTRY_VERIFY(http.client("/second"));
    QVERIFY(http.respondImage("/second", png));
    QTRY_VERIFY(!result.isNull());
    load("/second");
    QTRY_VERIFY(!result.isNull());
    QCOMPARE(http.requestCount("/second"), 1);
    load("/first");
    QTRY_COMPARE(http.requestCount("/first"), 2);
    QVERIFY(http.respondImage("/first", png));
    QTRY_VERIFY(!result.isNull());
}

void TuneScapeTests::testLargeImageAndHighDpi()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    IconLoader loader(nullptr, 700000);
    QPixmap result;
    const auto complete = [&](auto, const auto &pixmap) { result = pixmap; };
    const auto url = http.url("/large");
    loader.request(url, {120, 120}, 2.5, this, complete);
    QTRY_VERIFY(http.client("/large"));
    const auto png = imageFixture({3200, 1600}, Qt::green);
    QVERIFY(!png.isEmpty());
    QVERIFY(http.respondImage("/large", png));
    QTRY_VERIFY(!result.isNull());
    QCOMPARE(result.size(), QSize(300, 150));
    QCOMPARE(result.deviceIndependentSize(), QSizeF(120, 60));
    QCOMPARE(result.toImage().pixelColor(15, 15), QColor(Qt::green));

    result = {};
    loader.request(url, {20, 20}, 1.5, this, complete);
    QTRY_VERIFY(!result.isNull());
    QCOMPARE(result.size(), QSize(30, 15));
    QCOMPARE(result.devicePixelRatio(), 1.5);
    QCOMPARE(http.requestCount("/large"), 1);
}

void TuneScapeTests::testTableImagesFollowStationIdentity_data()
{
    QTest::addColumn<bool>("useProxy");
    QTest::newRow("direct-model") << false;
    QTest::newRow("sorted-proxy") << true;
}

void TuneScapeTests::testTableImagesFollowStationIdentity()
{
    QFETCH(bool, useProxy);
    TestHttpServer http;
    QVERIFY(http.listen());
    IconLoader loader;
    RadioStationsModel model;
    QSortFilterProxyModel proxy;
    proxy.setSourceModel(&model);
    proxy.sort(0);
    QTableView view;
    view.setIconSize({20, 20});
    view.resize(380, 210);
    view.setModel(useProxy ? static_cast<QAbstractItemModel *>(&proxy) : &model);
    model.bindIcons(&view, &loader);
    view.show();
    const auto station = [&](const QString &name, const QString &path) {
        RadioStation item;
        item.station = name;
        item.stationUuid = QUuid::createUuid();
        item.streamUrl = http.url("/stream-" + name).toString();
        item.iconUrl = http.url(path).toString();
        return item;
    };
    model.setStations({station("Old", "/old")});
    QTRY_VERIFY(http.client("/old"));
    model.setStations({station("First", "/first"), station("Second", "/second")});
    QTRY_COMPARE(http.client("/old")->state(), QAbstractSocket::UnconnectedState);
    QTRY_VERIFY(http.client("/first") && http.client("/second"));
    if (useProxy)
        proxy.sort(0, Qt::DescendingOrder); // Move rows while both replies are pending.
    QSignalSpy updates(&model, &RadioStationsModel::dataChanged);
    QVERIFY(http.respondImage("/second", imageFixture({24, 24}, Qt::blue)));
    QTRY_COMPARE(modelIconColor(model, 1), QColor(Qt::blue));
    QVERIFY(http.respondImage("/first", imageFixture({24, 24}, Qt::red)));
    QTRY_COMPARE(modelIconColor(model, 0), QColor(Qt::red));
    QCOMPARE(modelIconColor(model, 1), QColor(Qt::blue));
    QCOMPARE(updates.size(), 2);
    if (useProxy) {
        QCOMPARE(modelIconColor(proxy, 0), QColor(Qt::blue));
        QCOMPARE(modelIconColor(proxy, 1), QColor(Qt::red));
        QCOMPARE(http.requestCount("/first"), 1);
        QCOMPARE(http.requestCount("/second"), 1);
    }
}

void TuneScapeTests::testTableImagesLoadVisibleRowsAndCancelOnClose()
{
    TestHttpServer http;
    QVERIFY(http.listen());
    IconLoader loader;
    RadioStationsModel model;
    auto view = std::make_unique<QTableView>();
    view->setIconSize({20, 20});
    view->resize(320, 150);
    view->setModel(&model);
    model.bindIcons(view.get(), &loader);
    QVector<RadioStation> stations(80);
    for (int row = 0; row < stations.size(); ++row)
        stations[row].iconUrl = http.url(QStringLiteral("/row-%1").arg(row)).toString();
    model.setStations(stations);
    view->show();
    QTRY_VERIFY(http.client("/row-0"));
    const int last = view->rowAt(view->viewport()->height() - 1);
    QVERIFY(last >= 0 && last < 79);
    QSignalSpy initialUpdates(&model, &RadioStationsModel::dataChanged);
    const auto png = imageFixture({24, 24}, Qt::blue);
    for (int row = 0; row <= last; ++row) {
        const QByteArray target = "/row-" + QByteArray::number(row);
        QTRY_VERIFY(http.client(target));
        QVERIFY(http.respondImage(target, png));
    }
    QTRY_COMPARE(initialUpdates.size(), last + 1);
    QCOMPARE(http.requestCount(), last + 1);
    qInfo() << "Initial icon GETs for 80 rows:" << http.requestCount();

    view->scrollTo(model.index(79, 0), QAbstractItemView::PositionAtBottom);
    QTRY_VERIFY(http.client("/row-79"));
    QSignalSpy updates(&model, &RadioStationsModel::dataChanged);
    view.reset();
    QTRY_COMPARE(http.client("/row-79")->state(), QAbstractSocket::UnconnectedState);
    QCOMPARE(updates.size(), 0);
}

void TuneScapeTests::testAppConfigCheckFileIsExists()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("application.properties"));
    QVERIFY(!QFile::exists(path));
    AppConfig appConfig(path);
    QVERIFY(appConfig.checkFile());
    QVERIFY(QFile::exists(path));
    QVERIFY(appConfig.checkBoolState(QStringLiteral("notifications")));
    QVERIFY(!appConfig.checkBoolState(QStringLiteral("darktheme")));
}

void TuneScapeTests::testAppConfigCheckBoolState()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("application.properties"));
    QFile fixture(path);
    const QByteArray contents = "notifications=false\ndarktheme=true\n";
    QVERIFY(fixture.open(QIODevice::WriteOnly | QIODevice::Text));
    QCOMPARE(fixture.write(contents), contents.size());
    fixture.close();

    AppConfig appConfig(path);
    QVERIFY(appConfig.checkFile());
    QVERIFY(!appConfig.checkBoolState(QStringLiteral("notifications")));
    QVERIFY(appConfig.checkBoolState(QStringLiteral("darktheme")));
}

void TuneScapeTests::testAppConfigChangeBoolState()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("application.properties"));
    AppConfig appConfig(path);
    const QString notifications = QStringLiteral("notifications");
    QVERIFY(appConfig.checkBoolState(notifications));
    QVERIFY(appConfig.changeBoolState(false, notifications));
    AppConfig reloaded(path);
    QVERIFY(!reloaded.checkBoolState(notifications));
    QVERIFY(appConfig.changeBoolState(true, notifications));
    QVERIFY(reloaded.checkBoolState(notifications));
    QVERIFY(!appConfig.changeBoolState(true, QStringLiteral("unknown")));
    QVERIFY(!reloaded.checkBoolState(QStringLiteral("darktheme")));
}

void TuneScapeTests::testMiniPlayerIsVisible()
{
    miniplayer miniPlayer;
    QVERIFY(!miniPlayer.isVisible());
    miniPlayer.show();
    QVERIFY(miniPlayer.isVisible());
    miniPlayer.hide();
    QVERIFY(!miniPlayer.isVisible());
}

void TuneScapeTests::testFavoriteAddAndRemove()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("radiobrowser.txt");
    const FavoriteManager favorites(path);
    const auto first = favoriteStation();
    const auto second = favoriteStation("https://radio.example/Second");
    QVector<RadioStation> saved;

    QVERIFY(favorites.load(saved).isEmpty());
    QVERIFY(saved.isEmpty());
    QVERIFY(!QFile::exists(path));
    const QString error = favorites.setFavorite(first, true, saved);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(saved.size(), 1);
    QVERIFY(favorites.setFavorite(second, true, saved).isEmpty());
    QVERIFY(favorites.setFavorite(first, false, saved).isEmpty());
    QCOMPARE(saved.size(), 1);
    QCOMPARE(saved.first().streamUrl, second.streamUrl);

    const FavoriteManager reloaded(path);
    QVERIFY(reloaded.load(saved).isEmpty());
    QCOMPARE(saved.size(), 1);
    QCOMPARE(saved.first().streamUrl, second.streamUrl);
    QVERIFY(favorites.setFavorite(second, false, saved).isEmpty());
    QVERIFY(saved.isEmpty());
    QVERIFY(reloaded.load(saved).isEmpty());
    QVERIFY(saved.isEmpty());
}

void TuneScapeTests::testFavoriteRoundTrip_data()
{
    QTest::addColumn<QString>("name");
    QTest::newRow("comma") << QStringLiteral("Radio, Jazz");
    QTest::newRow("unicode and raw quotes") << QStringLiteral("\"Łódź\", Rádio 日本 🎵");
}

void TuneScapeTests::testFavoriteRoundTrip()
{
    QFETCH(QString, name);
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const FavoriteManager favorites(directory.filePath(QStringLiteral("ulubione Łódź.txt")));
    auto station = favoriteStation("https://radio.example/Live?tags=jazz,rock");
    station.station = name;
    station.country = QStringLiteral("Bonaire, Sint Eustatius and Saba");
    station.homepage = QStringLiteral("https://radio.example/?show=1,2");
    station.iconUrl = QStringLiteral("https://radio.example/logo.png?v=2,3");
    station.genre = QStringLiteral("\"Jazz\"");

    QVector<RadioStation> saved;
    QVERIFY(favorites.setFavorite(station, true, saved).isEmpty());
    saved.clear();
    QVERIFY(favorites.load(saved).isEmpty());
    QCOMPARE(saved.size(), 1);
    const auto &actual = saved.first();
    QCOMPARE(actual.station, name);
    QCOMPARE(actual.streamUrl, station.streamUrl);
    QCOMPARE(actual.country, station.country);
    QCOMPARE(actual.homepage, station.homepage);
    QCOMPARE(actual.iconUrl, station.iconUrl);
    QCOMPARE(actual.genre, station.genre);
}

void TuneScapeTests::testFavoriteDuplicateAndUrlIdentity()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("radiobrowser.txt");
    const FavoriteManager favorites(path);
    const auto first = favoriteStation("https://radio.example/Live?Mode=One");
    const auto duplicate = favoriteStation("HTTPS://RADIO.EXAMPLE:443/music/../Live?Mode=One#title");
    const auto prefix = favoriteStation("https://radio.example/Live?Mode=OneMore");
    const auto pathCase = favoriteStation("https://radio.example/live?Mode=One");
    const auto queryCase = favoriteStation("https://radio.example/Live?Mode=one");
    QVector<RadioStation> saved;

    QVERIFY(favorites.setFavorite(first, true, saved).isEmpty());
    const QByteArray original = fileContents(path);
    QVERIFY(favorites.setFavorite(duplicate, true, saved).isEmpty());
    QCOMPARE(saved.size(), 1);
    QCOMPARE(fileContents(path), original);
    QVERIFY(favorites.setFavorite(prefix, true, saved).isEmpty());
    QVERIFY(favorites.setFavorite(pathCase, true, saved).isEmpty());
    QVERIFY(favorites.setFavorite(queryCase, true, saved).isEmpty());
    QCOMPARE(saved.size(), 4);
    QVERIFY(favorites.setFavorite(duplicate, false, saved).isEmpty());
    QCOMPARE(saved.size(), 3);
    QCOMPARE(saved[0].streamUrl, prefix.streamUrl);
    QCOMPARE(saved[1].streamUrl, pathCase.streamUrl);
    QCOMPARE(saved[2].streamUrl, queryCase.streamUrl);
}

void TuneScapeTests::testFavoriteUuidIdentity()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("radiobrowser.txt");
    const FavoriteManager favorites(path);
    auto first = favoriteStation();
    first.stationUuid = QUuid::createUuid();
    auto second = first;
    second.stationUuid = QUuid::createUuid();
    auto moved = first;
    moved.streamUrl = QStringLiteral("https://new.example/Live");
    QVector<RadioStation> saved;

    QVERIFY(favorites.setFavorite(first, true, saved).isEmpty());
    QVERIFY(favorites.setFavorite(moved, true, saved).isEmpty());
    QCOMPARE(saved.size(), 1);
    QVERIFY(favorites.setFavorite(second, true, saved).isEmpty());
    QVERIFY(favorites.load(saved).isEmpty());
    QCOMPARE(saved.size(), 2);
    QCOMPARE(saved.first().stationUuid, first.stationUuid);
    QCOMPARE(saved.last().stationUuid, second.stationUuid);

    const QByteArray original = fileContents(path);
    QVERIFY(!favorites.setFavorite(favoriteStation(), false, saved).isEmpty());
    QCOMPARE(fileContents(path), original);
    QVERIFY(favorites.setFavorite(moved, false, saved).isEmpty());
    QCOMPARE(saved.size(), 1);
    QCOMPARE(saved.first().stationUuid, second.stationUuid);
}

void TuneScapeTests::testFavoriteM3UImportExport()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("radiobrowser.txt");
    const FavoriteManager favorites(path);
    const QString source = directory.filePath(QStringLiteral("Źródło.M3U8"));
    const QString output = directory.filePath("export.m3u");
    const QString name = QStringLiteral("Radio, \"Łódź\"");
    const QString address = QStringLiteral("https://station.example/live?genre=jazz,rock");
    const QByteArray m3u = QByteArray::fromHex("efbbbf")
                           + (QStringLiteral("#EXTM3U\r\n#EXTINF:-1 tvg-name=\"Łódź, Jazz\",")
                              + name + "\r\n" + address
                              + "\r\n#EXTINF:-1,Other\r\nhttp://station.example/other\r\n").toUtf8();
    QVERIFY(writeFixture(source, m3u));

    QVector<RadioStation> saved;
    QVERIFY(favorites.setFavorite(favoriteStation(), true, saved).isEmpty());
    const QString importError = favorites.importPlaylist(source, saved);
    QVERIFY2(importError.isEmpty(), qPrintable(importError));
    QCOMPARE(saved.size(), 2);
    QCOMPARE(saved.first().station, name);
    QCOMPARE(saved.first().streamUrl, address);
    QCOMPARE(saved.last().station, QStringLiteral("Other"));
    QCOMPARE(fileContents(source), m3u);

    const QString exportError = favorites.exportPlaylist(output, FavoriteManager::Format::M3U);
    QVERIFY2(exportError.isEmpty(), qPrintable(exportError));
    QCOMPARE(fileContents(output),
             (QStringLiteral("#EXTM3U\n#EXTINF:-1,") + name + '\n' + address
              + "\n#EXTINF:-1,Other\nhttp://station.example/other\n").toUtf8());
    const FavoriteManager reimported(directory.filePath("reimported.txt"));
    QVector<RadioStation> roundTrip;
    QVERIFY(reimported.importPlaylist(output, roundTrip).isEmpty());
    QCOMPARE(roundTrip.size(), 2);
    QCOMPARE(roundTrip.first().station, name);
    QCOMPARE(roundTrip.first().streamUrl, address);
}

void TuneScapeTests::testFavoriteInvalidImport_data()
{
    QTest::addColumn<QString>("name");
    QTest::addColumn<QByteArray>("bytes");
    QTest::newRow("empty") << QStringLiteral("bad.m3u") << QByteArray();
    QTest::newRow("header only") << QStringLiteral("bad.m3u") << QByteArray("#EXTM3U\n");
    QTest::newRow("bad URL") << QStringLiteral("bad.m3u") << QByteArray(
        "#EXTM3U\n#EXTINF:-1,Unsafe\nfile:///radio.mp3\n");
    QTest::newRow("partly valid M3U") << QStringLiteral("bad.m3u") << QByteArray(
        "#EXTM3U\n#EXTINF:-1,Valid\nhttps://radio.example/live\n#EXTINF:-1,Missing URL\n");
    QTest::newRow("malformed EXTINF") << QStringLiteral("bad.m3u") << QByteArray(
        "#EXTM3U\n#EXTINF:-1,Valid\nhttps://radio.example/live\n#EXTINF missing separator\n");
    QTest::newRow("bad UTF-8") << QStringLiteral("bad.m3u") << QByteArray(
        "#EXTM3U\n#EXTINF:-1,\xff\nhttps://radio.example/live\n");
    QTest::newRow("partly valid TXT") << QStringLiteral("bad.txt") << QByteArray(
        ",https://radio.example/live,Valid,,,\n,https://radio.example/other,Radio, Jazz,,,\n");
}

void TuneScapeTests::testFavoriteInvalidImport()
{
    QFETCH(QString, name);
    QFETCH(QByteArray, bytes);
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("radiobrowser.txt");
    const FavoriteManager favorites(path);
    QVector<RadioStation> saved;
    const auto originalStation = favoriteStation();
    QVERIFY(favorites.setFavorite(originalStation, true, saved).isEmpty());
    const QByteArray original = fileContents(path);
    const QString source = directory.filePath(name);
    QVERIFY(writeFixture(source, bytes));

    QVERIFY(!favorites.importPlaylist(source, saved).isEmpty());
    QCOMPARE(fileContents(path), original);
    QVERIFY(QFile::exists(source));
    QCOMPARE(fileContents(source), bytes);
    QCOMPARE(saved.size(), 1);
    QCOMPARE(saved.first().streamUrl, originalStation.streamUrl);
}

void TuneScapeTests::testFavoriteImportIntoItself()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("radiobrowser.txt");
    const FavoriteManager favorites(path);
    const QByteArray original = ",https://radio.example/live,Original,,,\n";
    QVERIFY(writeFixture(path, original));

    QVector<RadioStation> saved;
    QVERIFY(!favorites.importPlaylist(directory.filePath("./radiobrowser.txt"), saved).isEmpty());
    QVERIFY(!favorites.exportPlaylist(path, FavoriteManager::Format::M3U).isEmpty());
    QCOMPARE(fileContents(path), original);
    QVERIFY(saved.isEmpty());

    const QString alias = directory.filePath("alias.txt");
    std::error_code linkError;
    std::filesystem::create_hard_link(QFileInfo(path).filesystemAbsoluteFilePath(),
                                     QFileInfo(alias).filesystemAbsoluteFilePath(), linkError);
    if (!linkError) {
        QVERIFY(!favorites.importPlaylist(alias, saved).isEmpty());
        QCOMPARE(fileContents(alias), original);
        QCOMPARE(fileContents(path), original);
        QVERIFY(saved.isEmpty());
    }
}

void TuneScapeTests::testFavoriteWriteFailure()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("radiobrowser.txt");
    const FavoriteManager favorites(path);
    const QByteArray original = ",https://radio.example/Live,Original,,,\n";
    QVERIFY(writeFixture(path, original));
    QVector<RadioStation> saved;
    QVERIFY(favorites.load(saved).isEmpty());
    QCOMPARE(saved.size(), 1);

    {
        QLockFile lock(path + ".lock");
        QVERIFY(lock.tryLock(0));
        QVERIFY(!favorites.setFavorite(favoriteStation(), false, saved).isEmpty());
        QCOMPARE(fileContents(path), original);
        QCOMPARE(saved.size(), 1);
    }

    const QString output = directory.filePath("export.m3u");
    QVERIFY(QDir().mkpath(output));
    QVERIFY(!favorites.exportPlaylist(output, FavoriteManager::Format::M3U).isEmpty());
    QVERIFY(QFileInfo(output).isDir());
    QCOMPARE(fileContents(path), original);

#ifdef Q_OS_WIN
    // An open Windows file handle prevents the atomic replacement at commit.
    QFile originalHandle(path);
    QVERIFY(originalHandle.open(QIODevice::ReadOnly));
    const QString error = favorites.setFavorite(favoriteStation("https://radio.example/Other"),
                                                true, saved);
    QVERIFY2(error.startsWith(QStringLiteral("Cannot replace")), qPrintable(error));
    QCOMPARE(originalHandle.readAll(), original);
    originalHandle.close();
    QCOMPARE(fileContents(path), original);
    QCOMPARE(saved.size(), 1);
#endif
}

void TuneScapeTests::testFavoriteLegacyReadAndMigration()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("radiobrowser.txt");
    const FavoriteManager favorites(path);
    const auto fixture = QStringLiteral("https://radio.example/r.png,https://radio.example/Live,"
                                        "\"Łódź\" Radio,Poland,Jazz,https://radio.example/\r\n"
                                        ",http://radio.example/other,From old M3U,,,\r\n").toUtf8();
    QVERIFY(writeFixture(path, fixture));
    QVector<RadioStation> loaded;
    QVERIFY(favorites.load(loaded).isEmpty());
    QCOMPARE(loaded.size(), 2);
    QCOMPARE(loaded.first().station, QStringLiteral("\"Łódź\" Radio"));
    QCOMPARE(loaded.first().country, QStringLiteral("Poland"));
    QCOMPARE(loaded.first().streamUrl, QStringLiteral("https://radio.example/Live"));
    QVERIFY(loaded.first().stationUuid.isNull());
    QCOMPARE(loaded.last().station, QStringLiteral("From old M3U"));
    QCOMPARE(loaded.last().streamUrl, QStringLiteral("http://radio.example/other"));
    QCOMPARE(fileContents(path), fixture);

    const auto newStation = favoriteStation("https://radio.example/New");
    QVERIFY(favorites.setFavorite(newStation, true, loaded).isEmpty());
    const FavoriteManager reloaded(path);
    QVERIFY(reloaded.load(loaded).isEmpty());
    QCOMPARE(loaded.size(), 3);
    QCOMPARE(loaded.first().station, QStringLiteral("\"Łódź\" Radio"));
    QCOMPARE(loaded.last().streamUrl, newStation.streamUrl);

    const QString exported = directory.filePath("backup.txt");
    QVERIFY(favorites.exportPlaylist(exported, FavoriteManager::Format::Native).isEmpty());
    const FavoriteManager restored(directory.filePath("restored.txt"));
    QVERIFY(restored.importPlaylist(exported, loaded).isEmpty());
    QCOMPARE(loaded.size(), 3);
    QCOMPARE(loaded.first().station, QStringLiteral("\"Łódź\" Radio"));

    const QString ambiguousPath = directory.filePath("ambiguous.txt");
    const QByteArray ambiguous = ",https://radio.example/old,Radio, Jazz,Poland,Jazz,\n";
    QVERIFY(writeFixture(ambiguousPath, ambiguous));
    const FavoriteManager ambiguousLegacy(ambiguousPath);
    QVERIFY(!ambiguousLegacy.setFavorite(newStation, true, loaded).isEmpty());
    QCOMPARE(fileContents(ambiguousPath), ambiguous);
    QCOMPARE(loaded.size(), 3);
}

void TuneScapeTests::testFavoriteViewOnlyUpdatesAfterSave()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("radiobrowser.txt");
    FavoriteManager favorites(path);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    RadioExplorer explorer(&ui);
    explorer.createMenu();
    RadioList radioList(&ui, &favorites);
    radioList.setMainWindow(&window);

    const auto first = favoriteStation();
    const auto second = favoriteStation("https://radio.example/Second");
    radioList.setFavorite(first, true);
    radioList.setFavoriteLibrary();
    QCOMPARE(ui.tableView->model()->rowCount(), 1);

    QLockFile lock(path + ".lock");
    QVERIFY(lock.tryLock(0));
    bool showedError = false;
    QTimer::singleShot(0, &window, [&] {
        auto *message = window.findChild<QMessageBox *>();
        if (message) {
            showedError = message->icon() == QMessageBox::Warning;
            message->accept();
        }
    });
    radioList.setFavorite(second, true);
    QVERIFY(showedError);
    QCOMPARE(ui.tableView->model()->rowCount(), 1);
    QVERIFY(!radioList.isFavorite(second));

    lock.unlock();
    radioList.setFavorite(second, true);
    QCOMPARE(ui.tableView->model()->rowCount(), 2);
    QVERIFY(radioList.isFavorite(second));
}

void TuneScapeTests::testStopCountryStationFromContextMenu()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer server;
    QVERIFY(server.listen());
    RadioBrowserApi catalog({server.url("/")}, 1500);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);

    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    RadioList radioList(&ui, &favorites, &catalog, &playback);
    radioList.setMainWindow(&window);
    Country country;
    country.setData(&ui, &radioList);

    auto *model = qobject_cast<RadioStationsModel *>(ui.tableOfCoutries->model());
    QVERIFY(model);
    const auto station = playbackStation("Test station", server.url("/country-metadata"));
    model->setStations({station});
    emit ui.tableOfCoutries->doubleClicked(model->index(0, 0));
    audio.confirmPlaying();
    QCOMPARE(playback.state(), PlaybackController::State::Playing);
    auto &recorder = radioList.getStreamRecorder();
    recorder.startRecording(server.url("/country"), station.station, "MP3", directory.path());
    QTRY_VERIFY(server.client("/country"));
    QVERIFY(server.respond(server.client("/country"), "country audio"));
    QTRY_COMPARE(recorder.state(), StreamRecorder::State::Recording);
    ui.infoData->setText(QStringLiteral("Test track"));

    ui.tabRadioListWidget->setCurrentWidget(ui.listCountries);
    ui.worldImage->hide();
    ui.tableOfCoutries->show();
    window.show();

    const QRect stationRect = ui.tableOfCoutries->visualRect(model->index(0, 0));
    QVERIFY(stationRect.isValid());

    bool foundStopAction = false;
    QTimer::singleShot(0, &window, [&] {
        auto *menu = ui.tableOfCoutries->findChild<QMenu *>();
        if (!menu)
            return;

        QAction *action = menu->actions().value(0);
        foundStopAction = action && action->text() == Country::tr("Stop");
        if (foundStopAction) {
            menu->setActiveAction(action);
            QTest::keyClick(menu, Qt::Key_Return);
        }
        if (menu->isVisible())
            menu->close();
    });
    emit ui.tableOfCoutries->customContextMenuRequested(stationRect.center());

    QVERIFY(foundStopAction);
    QCOMPARE(playback.state(), PlaybackController::State::Stopped);
    QVERIFY(!playback.station());
    QCOMPARE(audio.stops, 1);
    QCOMPARE(recorder.state(), StreamRecorder::State::Idle);
    QCOMPARE(fileContents(recorder.filePath()), QByteArray("country audio"));
    QCOMPARE(ui.record->toolTip(), RadioList::tr("Start recording"));
    QTRY_COMPARE(server.client("/country")->state(), QAbstractSocket::UnconnectedState);
    QVERIFY(ui.infoData->text().isEmpty());
}

void TuneScapeTests::testRecordingStartAndStop()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer server;
    QVERIFY(server.listen());
    StreamRecorder recorder;
    using State = StreamRecorder::State;
    QSignalSpy states(&recorder, &StreamRecorder::stateChanged);
    QSignalSpy progress(&recorder, &StreamRecorder::bytesWrittenChanged);
    QSignalSpy finished(&recorder, &StreamRecorder::recordingFinished);
    QSignalSpy failed(&recorder, &StreamRecorder::recordingFailed);

    recorder.startRecording(server.url("/live"), "Station", "MP3", directory.path());
    QCOMPARE(recorder.state(), State::Starting);
    QTRY_VERIFY(server.client("/live"));
    const QByteArray first("a\0b", 3);
    QVERIFY(server.respond(server.client("/live"), first));
    QTRY_COMPARE(recorder.bytesWritten(), first.size());
    QCOMPARE(recorder.state(), State::Recording);
    QCOMPARE(progress.last().at(0).toLongLong(), first.size());

    const QByteArray next = "defg";
    QCOMPARE(server.client("/live")->write(next), next.size());
    QTRY_COMPARE(recorder.bytesWritten(), first.size() + next.size());
    QCOMPARE(progress.last().at(0).toLongLong(), first.size() + next.size());
    recorder.stopRecording();
    recorder.stopRecording();

    QCOMPARE(failed.size(), 0);
    QCOMPARE(finished.size(), 1);
    QCOMPARE(finished.first().at(0).toString(), recorder.filePath());
    QCOMPARE(finished.first().at(1).toLongLong(), first.size() + next.size());
    QCOMPARE(fileContents(recorder.filePath()), first + next);
    QCOMPARE(states.size(), 4);
    QCOMPARE(states.at(0).at(0).value<State>(), State::Starting);
    QCOMPARE(states.at(1).at(0).value<State>(), State::Recording);
    QCOMPARE(states.at(2).at(0).value<State>(), State::Stopping);
    QCOMPARE(states.at(3).at(0).value<State>(), State::Idle);
    QTRY_COMPARE(server.client("/live")->state(), QAbstractSocket::UnconnectedState);
}

void TuneScapeTests::testRecordingOpenFailure()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer server;
    QVERIFY(server.listen());
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites;
    RadioList radioList(&ui, &favorites);
    auto &recorder = radioList.getStreamRecorder();
    QSignalSpy failed(&recorder, &StreamRecorder::recordingFailed);
    QSignalSpy finished(&recorder, &StreamRecorder::recordingFinished);

    recorder.startRecording(server.url("/unopened"), "Station", "MP3", directory.filePath("missing"));
    QCOMPARE(recorder.state(), StreamRecorder::State::Idle);
    QCOMPARE(finished.size(), 0);
    QCOMPARE(failed.size(), 1);
    QVERIFY(!failed.first().at(0).toString().isEmpty());
    QVERIFY(recorder.filePath().isEmpty());
    QCOMPARE(ui.record->toolTip(), RadioList::tr("Start recording"));
    QCOMPARE(ui.recordLabel->text(), RadioList::tr("Recording could not start"));
    QCOMPARE(ui.statusbar->currentMessage(), failed.first().at(0).toString());
    QVERIFY(QDir(directory.path()).isEmpty());
    QTest::qWait(50);
    QVERIFY(!server.client("/unopened"));
}

void TuneScapeTests::testRecordingNameCollision()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer server;
    QVERIFY(server.listen());
    const QDateTime start(QDate(2026, 11, 16), QTime(12, 34, 56, 789));
    const QString original = directory.filePath("2026-11-16_12-34-56-789 Station.mp3");
    QVERIFY(writeFixture(original, "existing recording"));
    StreamRecorder recorder;
    recorder.startRecording(server.url("/collision"), "Station", "MP3", directory.path(), start);
    QCOMPARE(recorder.state(), StreamRecorder::State::Starting);
    QCOMPARE(QFileInfo(recorder.filePath()).fileName(), QString("2026-11-16_12-34-56-789 Station-2.mp3"));
    QTRY_VERIFY(server.client("/collision"));
    QVERIFY(server.respond(server.client("/collision"), "new recording", 13));
    QTRY_COMPARE(recorder.state(), StreamRecorder::State::Idle);
    QCOMPARE(fileContents(original), QByteArray("existing recording"));
    QCOMPARE(fileContents(recorder.filePath()), QByteArray("new recording"));
}

void TuneScapeTests::testRecordingSanitizesName()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer server;
    QVERIFY(server.listen());
    StreamRecorder recorder;
    const QString station = QStringLiteral("Łódź/x\\a:b*?\"<>|\n. ");
    recorder.startRecording(server.url("/name"), station, "../mp3", directory.path());
    QCOMPARE(recorder.state(), StreamRecorder::State::Starting);
    const QFileInfo opened(recorder.filePath());
    QCOMPARE(opened.dir().canonicalPath(), QDir(directory.path()).canonicalPath());
    QVERIFY(opened.completeBaseName().endsWith(QStringLiteral(" Łódź_x_a_b_______")));
    QCOMPARE(opened.suffix(), QString("stream"));
    recorder.stopRecording();
    QVERIFY(QFileInfo::exists(opened.absoluteFilePath()));
}

void TuneScapeTests::testRecordingRestartsWithoutMixingSessions()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer server;
    QVERIFY(server.listen());
    StreamRecorder recorder;
    QSignalSpy failed(&recorder, &StreamRecorder::recordingFailed);
    QSignalSpy finished(&recorder, &StreamRecorder::recordingFinished);
    recorder.startRecording(server.url("/first"), "First", "MP3", directory.path());
    QTRY_VERIFY(server.client("/first"));
    auto *first = server.client("/first");
    QVERIFY(server.respond(first, "old"));
    QTRY_COMPARE(recorder.bytesWritten(), 3);
    const QString firstPath = recorder.filePath();

    QCOMPARE(first->write("late"), 4);
    recorder.stopRecording();
    recorder.startRecording(server.url("/second"), "Second", "MP3", directory.path());
    QTRY_VERIFY(server.client("/second"));
    QVERIFY(server.respond(server.client("/second"), "new audio", 9));
    QTRY_COMPARE(recorder.state(), StreamRecorder::State::Idle);
    QTRY_COMPARE(first->state(), QAbstractSocket::UnconnectedState);
    QCOMPARE(finished.size(), 2);
    QCOMPARE(failed.size(), 0);
    QCOMPARE(fileContents(firstPath), QByteArray("old"));
    QCOMPARE(fileContents(recorder.filePath()), QByteArray("new audio"));
}

void TuneScapeTests::testRecordingConnectionEnds_data()
{
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<int>("contentLength");
    QTest::addColumn<QByteArray>("status");
    QTest::addColumn<QByteArray>("expected");
    QTest::addColumn<bool>("succeeded");
    QTest::newRow("complete-http-response") << QByteArray("audio") << 5 << QByteArray("200 OK")
                                            << QByteArray("audio") << true;
    QTest::newRow("interrupted-transfer") << QByteArray("partial audio") << 200 << QByteArray("200 OK")
                                          << QByteArray("partial audio") << false;
    QTest::newRow("http-error") << QByteArray("bad URL") << 7 << QByteArray("404 Not Found")
                               << QByteArray() << false;
    QTest::newRow("empty-response") << QByteArray() << 0 << QByteArray("200 OK") << QByteArray() << false;
}

void TuneScapeTests::testRecordingConnectionEnds()
{
    QFETCH(QByteArray, body);
    QFETCH(int, contentLength);
    QFETCH(QByteArray, status);
    QFETCH(QByteArray, expected);
    QFETCH(bool, succeeded);
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer server;
    QVERIFY(server.listen());
    StreamRecorder recorder;
    QSignalSpy finished(&recorder, &StreamRecorder::recordingFinished);
    QSignalSpy failed(&recorder, &StreamRecorder::recordingFailed);
    recorder.startRecording(server.url("/end"), "Station", "MP3", directory.path());
    QTRY_VERIFY(server.client("/end"));
    auto *client = server.client("/end");
    QVERIFY(server.respond(client, body, contentLength, status));
    if (contentLength > body.size())
        QTRY_COMPARE(recorder.bytesWritten(), expected.size());
    client->disconnectFromHost();

    QTRY_COMPARE(recorder.state(), StreamRecorder::State::Idle);
    QCOMPARE(finished.size(), succeeded ? 1 : 0);
    QCOMPARE(failed.size(), succeeded ? 0 : 1);
    if (!succeeded) {
        QVERIFY(!failed.first().at(0).toString().isEmpty());
        QCOMPARE(failed.first().at(1).toString(), recorder.filePath());
        QCOMPARE(failed.first().at(2).toLongLong(), expected.size());
    }
    QCOMPARE(recorder.bytesWritten(), expected.size());
    QCOMPARE(QFileInfo::exists(recorder.filePath()), !expected.isEmpty());
    QCOMPARE(fileContents(recorder.filePath()), expected);
}

void TuneScapeTests::testRecordingShortWrites_data()
{
    QTest::addColumn<qint64>("writableBytes");
    QTest::addColumn<QByteArray>("expected");
    QTest::addColumn<bool>("succeeded");
    QTest::newRow("short-writes-complete") << qint64(100) << QByteArray("audio bytes") << true;
    QTest::newRow("disk-error-after-partial-write") << qint64(5) << QByteArray("audio") << false;
    QTest::newRow("disk-error-on-first-write") << qint64(0) << QByteArray() << false;
}

void TuneScapeTests::testRecordingShortWrites()
{
    QFETCH(qint64, writableBytes);
    QFETCH(QByteArray, expected);
    QFETCH(bool, succeeded);
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer server;
    QVERIFY(server.listen());
    LimitedWritesRecorder recorder(writableBytes);
    QSignalSpy finished(&recorder, &StreamRecorder::recordingFinished);
    QSignalSpy failed(&recorder, &StreamRecorder::recordingFailed);
    recorder.startRecording(server.url("/disk"), "Station", "MP3", directory.path());
    QTRY_VERIFY(server.client("/disk"));
    const QByteArray body = "audio bytes";
    const qint64 announcedLength = succeeded ? body.size() : -1;
    QVERIFY(server.respond(server.client("/disk"), body, announcedLength));
    QTRY_COMPARE(recorder.state(), StreamRecorder::State::Idle);
    QTRY_COMPARE(server.client("/disk")->state(), QAbstractSocket::UnconnectedState);

    QCOMPARE(finished.size(), succeeded ? 1 : 0);
    QCOMPARE(failed.size(), succeeded ? 0 : 1);
    if (!succeeded)
        QCOMPARE(failed.first().at(2).toLongLong(), expected.size());
    QCOMPARE(recorder.bytesWritten(), expected.size());
    QCOMPARE(QFileInfo::exists(recorder.filePath()), !expected.isEmpty());
    QCOMPARE(fileContents(recorder.filePath()), expected);
}

void TuneScapeTests::testStationChangeStopsRecording()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer server;
    QVERIFY(server.listen());
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    FavoriteManager favorites;
    RadioBrowserApi api({server.url("/")}, 1500);
    ControlledAudio audio;
    PlaybackController playback(audio);
    RadioList radioList(&ui, &favorites, &api, &playback);
    QSignalSpy titles(&radioList, &RadioList::trackTitleReceived);
    playback.play(playbackStation("Old station", server.url("/old-metadata")));
    audio.confirmPlaying();
    QTRY_VERIFY(server.client("/old-metadata"));
    auto *oldMetadata = server.client("/old-metadata");
    QVERIFY(respondIcy(oldMetadata, "StreamTitle='Old';"));
    QTRY_COMPARE(titles.size(), 1);
    QCOMPARE(titles.first().at(0).toString(), QString("Old"));

    auto &recorder = radioList.getStreamRecorder();
    recorder.startRecording(server.url("/recording"), "Station", "MP3", directory.path());
    QTRY_VERIFY(server.client("/recording"));
    QVERIFY(server.respond(server.client("/recording"), "old audio"));
    QTRY_COMPARE(recorder.state(), StreamRecorder::State::Recording);
    QCOMPARE(ui.record->toolTip(), RadioList::tr("Stop recording"));
    QCOMPARE(ui.recordLabel->text(), RadioList::tr("Recording: %L1 bytes").arg(9));

    ui.playPause->click();
    QCOMPARE(playback.state(), PlaybackController::State::Paused);
    QCOMPARE(recorder.state(), StreamRecorder::State::Recording);
    QCOMPARE(server.client("/recording")->write(" plus"), 5);
    QTRY_COMPARE(recorder.bytesWritten(), 14);

    const auto late = icyBlock("StreamTitle='Late';");
    QCOMPARE(oldMetadata->write(late), late.size());
    playback.play(playbackStation("New station", server.url("/new-metadata")));
    QCOMPARE(recorder.state(), StreamRecorder::State::Idle);
    QCOMPARE(ui.record->toolTip(), RadioList::tr("Start recording"));
    QCOMPARE(ui.recordLabel->text(), RadioList::tr("Recording saved (%L1 bytes)").arg(14));
    QCOMPARE(fileContents(recorder.filePath()), QByteArray("old audio plus"));
    QTRY_COMPARE(server.client("/recording")->state(), QAbstractSocket::UnconnectedState);
    QTRY_COMPARE(oldMetadata->state(), QAbstractSocket::UnconnectedState);
    QTRY_VERIFY(server.client("/new-metadata"));
    QVERIFY(respondIcy(server.client("/new-metadata"), "StreamTitle='New';"));
    QTRY_COMPARE(titles.size(), 2);
    QCOMPARE(titles.last().at(0).toString(), QString("New"));
}

void TuneScapeTests::testRecorderDestructionClosesSession()
{
    const QTemporaryDir directory;
    QVERIFY(directory.isValid());
    TestHttpServer server;
    QVERIFY(server.listen());
    auto recorder = std::make_unique<StreamRecorder>();
    recorder->startRecording(server.url("/shutdown"), "Station", "MP3", directory.path());
    QTRY_VERIFY(server.client("/shutdown"));
    QVERIFY(server.respond(server.client("/shutdown"), "audio at shutdown"));
    QTRY_COMPARE(recorder->bytesWritten(), 17);
    const QString path = recorder->filePath();
    recorder.reset();

    QTRY_COMPARE(server.client("/shutdown")->state(), QAbstractSocket::UnconnectedState);
    QCOMPARE(fileContents(path), QByteArray("audio at shutdown"));
}

namespace {
const QString RecordingId = "00000000-0000-0000-0000-000000000001";
const QString ReleaseId = "00000000-0000-0000-0000-000000000002";
const QString ArtistId = "00000000-0000-0000-0000-000000000003";
QJsonObject recording(const QString &title)
{
    return {{"id", RecordingId}, {"title", title},
            {"artist-credit", QJsonArray{QJsonObject{{"name", "Artist"}, {"artist", QJsonObject{{"id", ArtistId}, {"name", "Artist"}}}}}},
            {"releases", QJsonArray{QJsonObject{{"id", ReleaseId}, {"title", "Album"}, {"date", "2024"}}}}};
}
std::unique_ptr<music_data::ResolverService> metadataResolver(TestHttpServer &http, int timeout = 3000)
{
    return std::make_unique<music_data::ResolverService>(
        new music_data::MusicBrainzClient(nullptr, http.url("/mb/"), timeout),
        new music_data::CoverArtClient(nullptr, http.url("/cover/"), timeout),
        new music_data::ExternalLinksClient);
}
QByteArray jsonBytes(const QJsonObject &json) { return QJsonDocument(json).toJson(QJsonDocument::Compact); }
}

void TuneScapeTests::testMetadataNormalization_data()
{
    QTest::addColumn<QString>("raw"); QTest::addColumn<QString>("artist"); QTest::addColumn<QString>("title");
    QTest::newRow("unicode") << QString::fromUtf8("  Bj\xc3\xb6rk - J\xc3\xb3ga  ") << QString::fromUtf8("Bj\xc3\xb6rk") << QString::fromUtf8("J\xc3\xb3ga");
    QTest::newRow("title-only") << QString("Only a title") << QString() << QString("Only a title");
    QTest::newRow("punctuation") << QString("AC/DC & Friends - Song: \"A+B\"") << QString("AC/DC & Friends") << QString("Song: \"A+B\"");
    QTest::newRow("do-not-strip-version") << QString("Artist - Song (Live)") << QString("Artist") << QString("Song (Live)");
    QTest::newRow("empty") << QString("   ") << QString() << QString();
    QTest::newRow("damaged") << QString(QChar(1)) << QString() << QString();
}
void TuneScapeTests::testMetadataNormalization()
{
    QFETCH(QString, raw); QFETCH(QString, artist); QFETCH(QString, title);
    const auto parsed = music_data::MusicBrainzClient::extractData(raw);
    QCOMPARE(parsed.artist, artist); QCOMPARE(parsed.title, title);
    QCOMPARE(music_data::MusicBrainzClient::isValidTrack(parsed), !title.isEmpty());
}

void TuneScapeTests::testMetadataHttpFailures_data()
{
    QTest::addColumn<int>("status");
    QTest::newRow("404") << 404; QTest::newRow("429") << 429; QTest::newRow("500") << 500;
    QTest::newRow("invalid-json") << 200; QTest::newRow("timeout") << 0; QTest::newRow("oversized") << 999;
}
void TuneScapeTests::testMetadataHttpFailures()
{
    QFETCH(int, status);
    TestHttpServer http; QVERIFY(http.listen());
    music_data::JsonRequestQueue queue(0, status == 0 ? 150 : 3000);
    QObject receiver;
    int completions = 0;
    QList<quint64> tokens;
    const auto receive = [&](quint64 token, const auto &result) {
        ++completions; tokens.append(token);
        QVERIFY(result.data.isEmpty()); QVERIFY(!result.error.isEmpty());
    };
    queue.request(http.url("/failure"), &receiver, 1, receive);
    queue.request(http.url("/failure"), &receiver, 2, receive);
    QTRY_VERIFY(http.client("/failure"));
    if (status) {
        const auto body = status == 999 ? QByteArray(1024 * 1024 + 1, 'x') : QByteArray("broken");
        QVERIFY(http.respondJson("/failure", body, status == 999 ? "200 OK" : QByteArray::number(status) + " Test"));
    }
    QTRY_COMPARE(completions, 2);
    QCOMPARE(tokens, QList<quint64>({1, 2}));
    QCOMPARE(http.requestCount("/failure"), 1);
    queue.request(http.url("/failure"), &receiver, 3, receive);
    QTRY_COMPARE(completions, 3);
    QCOMPARE(http.requestCount("/failure"), 1); // Negative cache prevents retry storms.
    if (status == 429) {
        queue.request(http.url("/backoff"), &receiver, 4, receive);
        QTest::qWait(50); // Run the event loop: a zero-spacing queue must still respect server backoff.
        QCOMPARE(http.requestCount("/backoff"), 0);
        queue.cancel();
    }
}

void TuneScapeTests::testMetadataQueuePacingAndCancellation()
{
    TestHttpServer http; QVERIFY(http.listen());
    music_data::JsonRequestQueue queue(1000, 3000);
    QObject receiver;
    QElapsedTimer clock; clock.start();
    QList<qint64> starts;
    http.onRequest = [&](QTcpSocket *socket, const auto &) {
        starts.append(clock.elapsed());
        http.respond(socket, "{}", 2, "200 OK", "application/json"); socket->disconnectFromHost();
    };
    int completed = 0;
    const auto receive = [&](auto, const auto &) { ++completed; };
    queue.request(http.url("/search"), &receiver, 1, receive);
    queue.request(http.url("/lookup"), &receiver, 1, receive);
    QTRY_COMPARE(completed, 2);
    QVERIFY(starts[1] - starts[0] >= 900);
    queue.request(http.url("/pending"), &receiver, 2, receive);
    queue.cancel(); // Queued work is canceled, without resetting the rate clock.
    QCOMPARE(http.requestCount("/pending"), 0);
    queue.request(http.url("/search"), &receiver, 3, receive); // Async cache callback must also be canceled.
    queue.cancel();
    QCoreApplication::processEvents();
    QCOMPARE(completed, 2);
    http.onRequest = {};
    auto other = std::make_unique<music_data::JsonRequestQueue>(0, 3000);
    other->request(http.url("/active"), &receiver, 4, receive);
    QTRY_VERIFY(http.client("/active"));
    other.reset();
    QTRY_COMPARE(http.client("/active")->state(), QAbstractSocket::UnconnectedState);
    QCOMPARE(completed, 2);
}

void TuneScapeTests::testMetadataResolverIdentityAndCache()
{
    TestHttpServer http; QVERIFY(http.listen());
    auto resolver = metadataResolver(http);
    auto *mb = resolver->findChild<music_data::MusicBrainzClient *>();
    auto *cover = resolver->findChild<music_data::CoverArtClient *>();
    auto *links = resolver->findChild<music_data::ExternalLinksClient *>();
    QSignalSpy relations(links, &music_data::ExternalLinksClient::linksReady);
    QSignalSpy searches(mb, &music_data::MusicBrainzClient::searchFinished);
    QList<music_data::Track> ready;
    connect(resolver.get(), &music_data::ResolverService::trackReady, this, [&](const auto &track) { ready.append(track); });
    QByteArray searchTarget;
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        const auto path = QUrl::fromEncoded(target).path();
        if (path == "/mb/recording") {
            searchTarget = target;
            const QJsonObject response{{"recordings", QJsonArray{recording("Wrong song"), recording("One")}}};
            const auto bytes = jsonBytes(response); http.respond(socket, bytes, bytes.size(), "200 OK", "application/json"); socket->disconnectFromHost();
        } else if (path.startsWith("/mb/recording/")) {
            const auto bytes = jsonBytes(recording("One")); http.respond(socket, bytes, bytes.size(), "200 OK", "application/json"); socket->disconnectFromHost();
        } else if (path.startsWith("/mb/artist/")) {
            http.respond(socket, "{}", 2, "200 OK", "application/json"); socket->disconnectFromHost();
        }
    };
    resolver->resolveTrack("Artist - One");
    for (int i = 0; i < 10; ++i) resolver->resolveTrack(" Artist - One ");
    QCOMPARE(ready.size(), 1);
    QTRY_VERIFY(http.client("/cover/" + ReleaseId.toUtf8()));
    QTRY_COMPARE(http.requestCount(), 4); // search + lookup + relations + cover JSON
    QTRY_COMPARE(relations.size(), 1); // Relations must have reached the cache before cancellation.
    const auto firstToken = searches.first().at(0).toULongLong();
    const auto pendingCover = QPointer<QTcpSocket>(http.client("/cover/" + ReleaseId.toUtf8()));
    resolver->resolveTrack("Artist - Two");
    QVERIFY(ready.last().coverUrl.isEmpty());
    resolver->resolveTrack("Artist - One");
    emit cover->coverFinished(firstToken, {{"images", QJsonArray{QJsonObject{{"front", true}, {"image", http.url("/wrong.png").toString()}}}}});
    emit mb->lookupFinished(firstToken, recording("Wrong song"));
    QCOMPARE(ready.last().title, QString("One"));
    QVERIFY(ready.last().coverUrl.isEmpty());
    QTRY_VERIFY(!pendingCover || pendingCover->state() == QAbstractSocket::UnconnectedState);
    QTRY_COMPARE(http.requestCount("/cover/" + ReleaseId.toUtf8()), 2);
    const QJsonObject artwork{{"images", QJsonArray{QJsonObject{{"front", true}, {"image", http.url("/full.png").toString()},
        {"thumbnails", QJsonObject{{"250", http.url("/front.png").toString()}}}}}}};
    QVERIFY(http.respondJson("/cover/" + ReleaseId.toUtf8(), jsonBytes(artwork)));
    QTRY_COMPARE(ready.last().coverUrl, http.url("/front.png").toString());
    QCOMPARE(ready.last().artist, QString("Artist")); QCOMPARE(ready.last().album, QString("Album"));
    QCOMPARE(http.requestCount(searchTarget), 1);
    QCOMPARE(http.requestCount(), 5); // Other JSON results were reused; Two was canceled while queued.
    const auto count = http.requestCount();
    resolver->cancel(); resolver->resolveTrack("Artist - One");
    QTRY_COMPARE(ready.last().coverUrl, http.url("/front.png").toString());
    QCOMPARE(http.requestCount(), count); // Entire resolution from positive cache.
    resolver->cancel();
    const auto before = ready.size();
    emit cover->coverFinished(firstToken, artwork);
    QCOMPARE(ready.size(), before);
    qInfo() << "Metadata GETs: cold=4, duplicate=0, warm=0; canceled cover restarted=1";
}

void TuneScapeTests::testMetadataSessionCancellation()
{
    TestHttpServer http; QVERIFY(http.listen());
    QByteArray lastTarget;
    http.onRequest = [&](QTcpSocket *, const QByteArray &target) { lastTarget = target; };
    auto resolver = metadataResolver(http);
    ControlledAudio audio; PlaybackController playback(audio);
    connect(&playback, &PlaybackController::sessionChanged, resolver.get(), &music_data::ResolverService::cancel);
    int cleared = 0;
    connect(resolver.get(), &music_data::ResolverService::cleared, this, [&] { ++cleared; });
    playback.play(playbackStation("A", http.url("/a")));
    resolver->resolveTrack("Artist - A song");
    QTRY_COMPARE(http.requestCount(), 1);
    QByteArray firstTarget;
    // Derive the target using the same public URL encoder, not a private request ID.
    firstTarget = music_data::JsonRequestQueue::withQuery(http.url("/mb/recording"),
        {{"query", "recording:\"A song\" AND artist:\"Artist\" AND NOT video:true AND NOT comment:live"}, {"fmt", "json"}, {"limit", "5"}}).toEncoded(QUrl::RemoveScheme | QUrl::RemoveAuthority);
    auto *old = http.client(firstTarget); QVERIFY(old);
    audio.confirmPlaying(); playback.pause();
    QCOMPARE(old->state(), QAbstractSocket::ConnectedState);
    const auto generation = playback.generation();
    playback.resume(); QCOMPARE(playback.generation(), generation);
    QCOMPARE(http.requestCount(), 1);
    playback.play(playbackStation("B", http.url("/b")));
    resolver->resolveTrack("Artist - B song");
    playback.play(playbackStation("A", http.url("/a")));
    resolver->resolveTrack("Artist - A song");
    QTRY_COMPARE(old->state(), QAbstractSocket::UnconnectedState);
    QTRY_COMPARE(http.requestCount(firstTarget), 2);
    playback.stop();
    QTRY_COMPARE(http.client(firstTarget)->state(), QAbstractSocket::UnconnectedState);
    QVERIFY(cleared >= 4);
    resolver->resolveTrack(QString::fromUtf8("AC/DC & Friends - Song: \"A+B\""));
    QTRY_COMPARE(http.requestCount(), 3);
    QVERIFY(lastTarget.contains("%2B"));
    const QUrlQuery query(QUrl::fromEncoded(lastTarget));
    QCOMPARE(query.queryItemValue("query", QUrl::FullyDecoded), QString("recording:\"Song: \\\"A+B\\\"\" AND artist:\"AC/DC & Friends\" AND NOT video:true AND NOT comment:live"));
    QVERIFY(http.request(lastTarget).contains("User-Agent: TuneScape/7.0.0"));
    // Session teardown also cancels queued and active operations.
    resolver.reset();
    QTRY_COMPARE(http.activeConnections(), 0);
}

void TuneScapeTests::testMetadataCoverAndViewLifetime()
{
    TestHttpServer http; QVERIFY(http.listen());
    IconLoader images;
    auto window = std::make_unique<QMainWindow>(); Ui::MainWindow ui; ui.setupUi(window.get());
    auto view = std::make_unique<TrackView>(&ui, nullptr, &images);
    music_data::Track track; track.title = "Old"; track.coverUrl = http.url("/old.png").toString();
    view->setTrack(track); QTRY_VERIFY(http.client("/old.png"));
    track.title = "<b>New</b>"; track.coverUrl = http.url("/new.png").toString();
    track.links["<script>"].append(QUrl("javascript:alert(1)"));
    view->setTrack(track);
    QTRY_COMPARE(http.client("/old.png")->state(), QAbstractSocket::UnconnectedState);
    QTRY_VERIFY(http.client("/new.png"));
    QVERIFY(http.respondImage("/new.png", imageFixture({32, 32}, Qt::blue)));
    QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0, 0), QColor(Qt::blue));
    QCOMPARE(ui.title->text(), track.title); QCOMPARE(ui.title->textFormat(), Qt::PlainText);
    QVERIFY(!ui.linksBrowser->toHtml().contains("javascript:"));
    view->clear(); QVERIFY(ui.title->text().isEmpty());
    view->setTrack(track);
    QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0, 0), QColor(Qt::blue));
    QCOMPARE(http.requestCount("/new.png"), 1);
    track.coverUrl = http.url("/pending.png").toString(); view->setTrack(track);
    QTRY_VERIFY(http.client("/pending.png")); window.reset();
    QTRY_COMPARE(http.client("/pending.png")->state(), QAbstractSocket::UnconnectedState);
    view->setTrack(track); view->clear(); view.reset();
}

void TuneScapeTests::testIcyFramingAndPresentation()
{
    TestHttpServer http; QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 1500);
    QMainWindow window; Ui::MainWindow ui; ui.setupUi(&window);
    FavoriteManager favorites; ControlledAudio audio; PlaybackController playback(audio);
    RadioList list(&ui, &favorites, &api, &playback);
    TrayIcon tray(&ui, window);
    tray.setRadioList(&list);
    tray.setIsNotificationEnable(false);
    QSignalSpy titles(&list, &RadioList::trackTitleReceived);
    playback.play(playbackStation("ICY", http.url("/icy")));
    QTRY_VERIFY(http.client("/icy"));
    const auto title = QString::fromUtf8("Bj\xc3\xb6rk - J\xc3\xb3ga");
    const auto metadata = QByteArray("StreamTitle='") + title.toUtf8() + "';";
    auto *socket = http.client("/icy");
    const QByteArray header = "HTTP/1.1 200 OK\r\nicy-metaint: 4\r\nConnection: close\r\n\r\n";
    QCOMPARE(socket->write(header), header.size());
    const auto block = icyBlock(metadata);
    const int split = block.indexOf(char(0xc3)) + 1; // Fragment inside a UTF-8 code point.
    QCOMPARE(socket->write(block.left(split)), split);
    QCoreApplication::processEvents(); QCOMPARE(titles.size(), 0);
    QCOMPARE(socket->write(block.mid(split)), block.size() - split);
    QTRY_COMPARE(titles.size(), 1);
    QCOMPARE(ui.infoData->text(), title);
    QCOMPARE(list.miniPlayerWindow().getMui()->radioText->text(), title);
    QPointer<QLabel> trayTitle;
    for (auto *widget : QApplication::topLevelWidgets()) {
        if (widget->objectName() == "nowPlayingWindow") {
            for (auto *label : widget->findChildren<QLabel *>())
                if (label->text() == title) trayTitle = label;
        }
    }
    QVERIFY(trayTitle);
    audio.confirmPlaying(); playback.pause(); playback.resume();
    QCOMPARE(ui.infoData->text(), title);
    const auto repeatAndBroken = block + icyBlock("broken") + icyBlock("") + block + icyBlock("StreamTitle='';");
    QCOMPARE(socket->write(repeatAndBroken), repeatAndBroken.size());
    QTRY_COMPARE(titles.size(), 2); // Repeats/malformed/zero-length blocks did not publish updates.
    QVERIFY(ui.infoData->text().isEmpty());
    QCOMPARE(trayTitle->text(), TrayIcon::tr("Live stream"));
    QCOMPARE(socket->write(block), block.size()); QTRY_COMPARE(titles.size(), 3);
    playback.stop(); QVERIFY(ui.infoData->text().isEmpty());
    QVERIFY(list.miniPlayerWindow().getMui()->radioText->text().isEmpty());
    QCOMPARE(trayTitle->text(), TrayIcon::tr("Select a station"));
    QTRY_COMPARE(socket->state(), QAbstractSocket::UnconnectedState);
}

void TuneScapeTests::testIcyMissingAndPartialBlocks()
{
    TestHttpServer http; QVERIFY(http.listen());
    StreamReader reader; QSignalSpy data(&reader, &StreamReader::dataReceived);
    reader.startStreaming(http.url("/no-header"), 10);
    QTRY_VERIFY(http.client("/no-header"));
    QVERIFY(http.respondJson("/no-header", "StreamTitle='Not metadata';"));
    QTRY_COMPARE(http.client("/no-header")->state(), QAbstractSocket::UnconnectedState);
    QCoreApplication::processEvents(); QCOMPARE(data.size(), 0);
    reader.startStreaming(http.url("/partial"), 11); QTRY_VERIFY(http.client("/partial"));
    const auto bytes = QByteArray("HTTP/1.1 200 OK\r\nicy-metaint: 4\r\nConnection: close\r\n\r\n") + icyBlock("StreamTitle='Truncated';").left(9);
    auto *socket = http.client("/partial"); QCOMPARE(socket->write(bytes), bytes.size()); socket->disconnectFromHost();
    QTRY_COMPARE(socket->state(), QAbstractSocket::UnconnectedState);
    QCoreApplication::processEvents(); QCOMPARE(data.size(), 0);
}

void TuneScapeTests::testMetadataCacheBudget()
{
    TestHttpServer http; QVERIFY(http.listen());
    music_data::JsonRequestQueue queue(0, 3000);
    QObject receiver;
    const auto payload = QByteArray("{\"payload\":\"") + QByteArray(256 * 1024, 'x') + "\"}";
    http.onRequest = [&](QTcpSocket *socket, const auto &) {
        http.respond(socket, payload, payload.size(), "200 OK", "application/json"); socket->disconnectFromHost();
    };
    int completed = 0;
    const auto receive = [&](auto, const auto &result) {
        QVERIFY(result.error.isEmpty()); QCOMPARE(result.data["payload"].toString().size(), 256 * 1024); ++completed;
    };
    for (int i = 0; i < 12; ++i) queue.request(http.url("/cache-" + QString::number(i)), &receiver, 1, receive);
    QTRY_COMPARE(completed, 12);
    queue.request(http.url("/cache-11"), &receiver, 2, receive);
    QTRY_COMPARE(completed, 13); QCOMPARE(http.requestCount("/cache-11"), 1);
    queue.request(http.url("/cache-0"), &receiver, 3, receive);
    QTRY_COMPARE(completed, 14); QCOMPARE(http.requestCount("/cache-0"), 2);
    qInfo() << "JSON cache budget=2 MiB; oldest item evicted after 12 x 256 KiB";
}

void TuneScapeTests::testMetadataEmptyResults()
{
    TestHttpServer http; QVERIFY(http.listen());
    auto resolver = metadataResolver(http);
    auto window = std::make_unique<QMainWindow>(); Ui::MainWindow ui; ui.setupUi(window.get());
    IconLoader images; TrackView view(&ui, nullptr, &images);
    connect(resolver.get(), &music_data::ResolverService::trackReady, &view, &TrackView::setTrack);
    connect(resolver.get(), &music_data::ResolverService::cleared, &view, &TrackView::clear);
    connect(ui.centralwidget, &QObject::destroyed, resolver.get(), &music_data::ResolverService::cancel);
    auto *mb = resolver->findChild<music_data::MusicBrainzClient *>();
    QSignalSpy searches(mb, &music_data::MusicBrainzClient::searchFinished);
    http.onRequest = [&](QTcpSocket *socket, const auto &) {
        const QByteArray body = "{\"recordings\":[]}";
        http.respond(socket, body, body.size(), "200 OK", "application/json"); socket->disconnectFromHost();
    };
    resolver->resolveTrack("Only a title");
    QTRY_COMPARE(searches.size(), 1);
    QCOMPARE(ui.title->text(), QString("Only a title")); QVERIFY(ui.artist->text().isEmpty());
    for (int i = 0; i < 10; ++i) resolver->resolveTrack("Only a title");
    QCOMPARE(http.requestCount(), 1);
    resolver->cancel(); QVERIFY(ui.title->text().isEmpty());
    resolver->resolveTrack("Only a title"); QTRY_COMPARE(searches.size(), 2);
    QCOMPARE(http.requestCount(), 1);
    resolver->resolveTrack("werbung"); QVERIFY(ui.title->text().isEmpty());
    resolver->resolveTrack("https://station.example"); resolver->resolveTrack("   ");
    QCOMPARE(http.requestCount(), 1);
    http.onRequest = [&](QTcpSocket *socket, const auto &) {
        auto other = recording("Ambiguous"); other["id"] = "00000000-0000-0000-0000-000000000004";
        const auto bytes = jsonBytes({{"recordings", QJsonArray{recording("Ambiguous"), other}}});
        http.respond(socket, bytes, bytes.size(), "200 OK", "application/json"); socket->disconnectFromHost();
    };
    resolver->resolveTrack("Ambiguous"); QTRY_COMPARE(searches.size(), 3);
    QCOMPARE(http.requestCount(), 2);
    QCOMPARE(ui.title->text(), QString("Ambiguous")); QVERIFY(ui.album->text().isEmpty());
    http.onRequest = {};
    resolver->resolveTrack("Another title");
    QTRY_COMPARE(http.requestCount(), 3);
    window.reset();
    QTRY_COMPARE(http.activeConnections(), 0);
}

namespace {
void serveCatalog(TestHttpServer &http)
{
    http.onRequest = [&http](QTcpSocket *socket, const QByteArray &target) {
        if (target.startsWith("/json/")) {
            http.respond(socket, "[]", 2, "200 OK", "application/json");
            socket->disconnectFromHost();
        }
    };
}
}

void TuneScapeTests::testTrayRestoresWindow_data()
{
    QTest::addColumn<QString>("state");
    QTest::newRow("hidden") << QString("hidden");
    QTest::newRow("minimized") << QString("minimized");
    QTest::newRow("maximized-minimized") << QString("maximized");
}

void TuneScapeTests::testTrayRestoresWindow()
{
    QFETCH(QString, state);
    TestHttpServer http; QVERIFY(http.listen()); serveCatalog(http);
    RadioBrowserApi api({http.url("/")}, 1500);
    FavoriteManager favorites; ControlledAudio audio; PlaybackController playback(audio);
    QMainWindow window; Ui::MainWindow ui; ui.setupUi(&window);
    RadioList list(&ui, &favorites, &api, &playback); list.setMainWindow(&window);
    TrayIcon tray(&ui, window); tray.setRadioList(&list);
    window.show();
    playback.play(playbackStation("Window session", http.url("/live"))); audio.confirmPlaying();
    const auto generation = playback.generation();
    QTRY_VERIFY(http.client("/live"));
    if (state == "hidden") window.hide();
    else {
        if (state == "maximized") window.showMaximized();
        window.showMinimized(); QVERIFY(window.isMinimized());
    }
    auto *icon = tray.getSystemTrayIcon();
    for (int i = 0; i < 4; ++i) {
        emit icon->activated(QSystemTrayIcon::Trigger);
        emit icon->activated(QSystemTrayIcon::DoubleClick);
        QVERIFY(window.isVisible()); QVERIFY(!window.isMinimized());
    }
    if (state == "maximized") QVERIFY(window.isMaximized());
    window.hide(); emit icon->activated(QSystemTrayIcon::Context); QVERIFY(!window.isVisible());
    auto *restore = icon->contextMenu()->findChild<QAction *>("restoreMainWindowAction"); QVERIFY(restore);
    restore->trigger(); QVERIFY(window.isVisible()); QVERIFY(!window.isMinimized());
    int windows = 0;
    for (auto *widget : QApplication::topLevelWidgets()) windows += qobject_cast<QMainWindow *>(widget) != nullptr;
    QCOMPARE(windows, 1);
    QCOMPARE(playback.generation(), generation); QCOMPARE(playback.state(), PlaybackController::State::Playing);
    QCOMPARE(audio.attempts.size(), 1);
}

void TuneScapeTests::testTrayAvailability_data()
{
    QTest::addColumn<bool>("available");
    QTest::newRow("tray-available-then-lost") << true;
    QTest::newRow("no-system-tray") << false;
}
void TuneScapeTests::testTrayAvailability()
{
    QFETCH(bool, available);
    TestHttpServer http; QVERIFY(http.listen()); serveCatalog(http);
    RadioBrowserApi api({http.url("/")}, 1500);
    FavoriteManager favorites; ControlledAudio audio; PlaybackController playback(audio);
    QMainWindow window; Ui::MainWindow ui; ui.setupUi(&window);
    RadioList list(&ui, &favorites, &api, &playback); list.setMainWindow(&window);
    TrayIcon tray(&ui, window, [&] { return available; }); tray.setRadioList(&list);
    window.show();
    playback.play(playbackStation("Background", http.url("/live"))); audio.confirmPlaying();
    QTRY_VERIFY(http.client("/live"));
    const auto generation = playback.generation();
    ui.tryIcon->click();
    if (available) {
        QVERIFY(!window.isVisible());
        available = false;
        QTRY_VERIFY(window.isVisible()); // Real availability timer recovers a hidden window.
        QVERIFY(!window.isMinimized());
    } else {
        QVERIFY(window.isVisible()); QVERIFY(window.isMinimized());
    }
    QCOMPARE(playback.generation(), generation); QCOMPARE(playback.state(), PlaybackController::State::Playing);
    QCOMPARE(audio.attempts.size(), 1);
}

void TuneScapeTests::testMiniPlayerWindowTransitions()
{
    TestHttpServer http; QVERIFY(http.listen()); serveCatalog(http);
    RadioBrowserApi api({http.url("/")}, 1500);
    FavoriteManager favorites; ControlledAudio audio; PlaybackController playback(audio);
    QMainWindow window; Ui::MainWindow ui; ui.setupUi(&window);
    RadioList list(&ui, &favorites, &api, &playback); list.setMainWindow(&window);
    auto &mini = list.miniPlayerWindow(); auto *mui = mini.getMui();
    window.show();
    auto station = playbackStation("A", http.url("/a")); station.iconUrl = http.url("/image").toString();
    playback.play(station); audio.confirmPlaying();
    QTRY_VERIFY(http.client("/a") && http.client("/image"));
    const auto generation = playback.generation();
    ui.minplr->click(); QVERIFY(mini.isVisible()); QVERIFY(!window.isVisible());
    QVERIFY(respondIcy(http.client("/a"), "StreamTitle='Hidden track';"));
    QVERIFY(http.respondImage("/image", imageFixture({40, 40}, Qt::red)));
    QTRY_COMPARE(mui->radioText->text(), QString("Hidden track"));
    QCOMPARE(ui.infoData->text(), mui->radioText->text());
    QTRY_COMPARE(mui->radioImage->pixmap().toImage().pixelColor(0, 0), QColor(Qt::red));
    mui->dial->setValue(37); QCOMPARE(ui.horizontalVolumeSlider->value(), 37);
    mui->play->click(); QCOMPARE(playback.state(), PlaybackController::State::Paused);
    QCOMPARE(ui.playPause->toolTip(), QString("Play")); QCOMPARE(mui->play->toolTip(), QString("Play"));
    mui->play->click(); audio.confirmPlaying(); QCOMPARE(playback.state(), PlaybackController::State::Playing);
    QCOMPARE(playback.generation(), generation);
    mini.showMinimized(); ui.minplr->click(); QVERIFY(!mini.isMinimized());
    mini.close(); QVERIFY(window.isVisible()); QVERIFY(!mini.isVisible());
    QCOMPARE(ui.infoData->text(), QString("Hidden track"));
    const auto update = icyBlock("StreamTitle='After close';");
    QCOMPARE(http.client("/a")->write(update), update.size());
    QTRY_COMPARE(ui.infoData->text(), QString("After close"));
    QCOMPARE(mui->radioText->text(), ui.infoData->text()); QVERIFY(!mini.isVisible());
    ui.horizontalVolumeSlider->setValue(17); QCOMPARE(mui->dial->value(), 17);
    mui->stayTop->setChecked(true); emit mui->stayTop->clicked(true);
    QVERIFY(mini.windowFlags().testFlag(Qt::WindowStaysOnTopHint)); QVERIFY(!mini.isVisible());
    ui.minplr->click(); QVERIFY(mini.isVisible());
    mui->stayTop->click();
    QVERIFY(!mui->stayTop->isChecked()); QVERIFY(!mini.windowFlags().testFlag(Qt::WindowStaysOnTopHint));
    QVERIFY(mini.isVisible());
    station.station = "B"; station.streamUrl = http.url("/b").toString();
    playback.play(station); audio.confirmPlaying();
    QVERIFY(!window.isVisible()); QVERIFY(mini.isVisible());
    QCOMPARE(playback.generation(), generation + 1); QCOMPARE(audio.attempts.size(), 3);
    QTRY_VERIFY(http.client("/b"));
    QTRY_COMPARE(mui->radioImage->pixmap().toImage().pixelColor(0, 0), QColor(Qt::red));
    QCOMPARE(http.requestCount("/image"), 1);
    QVERIFY(respondIcy(http.client("/b"), "StreamTitle='B track';"));
    QTRY_COMPARE(mui->radioText->text(), QString("B track"));
    const auto inProgress = icyBlock("StreamTitle='Close in progress';");
    QCOMPARE(http.client("/b")->write(inProgress.left(9)), 9);
    mini.close();
    QCOMPARE(http.client("/b")->write(inProgress.mid(9)), inProgress.size() - 9);
    QTRY_COMPARE(ui.infoData->text(), QString("Close in progress"));
    QCOMPARE(mui->radioText->text(), ui.infoData->text());
    QVERIFY(window.isVisible()); QVERIFY(!mini.isVisible());
    QCOMPARE(playback.generation(), generation + 1);
    ui.stop->click(); QCOMPARE(mui->play->toolTip(), QString("Play")); QVERIFY(mui->radioText->text().isEmpty());
}

void TuneScapeTests::testWindowObjectsLifetime_data()
{
    QTest::addColumn<QString>("order");
    QTest::newRow("widgets-first") << QString("widgets");
    QTest::newRow("tray-first") << QString("tray");
    QTest::newRow("list-first") << QString("list");
}
void TuneScapeTests::testWindowObjectsLifetime()
{
    QFETCH(QString, order);
    TestHttpServer http; QVERIFY(http.listen());
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        if (!target.startsWith("/json/")) return;
        const auto data = target == "/json/stations/topvote/20"
            ? QByteArray("[{\"name\":\"Icon pending\",\"url\":\"") + http.url("/live").toEncoded() + "\",\"favicon\":\"" + http.url("/icon").toEncoded() + "\"}]" : QByteArray("[]");
        http.respond(socket, data, data.size(), "200 OK", "application/json"); socket->disconnectFromHost();
    };
    RadioBrowserApi api({http.url("/")}, 1500);
    FavoriteManager favorites; ControlledAudio audio; PlaybackController playback(audio);
    auto window = std::make_unique<QMainWindow>(); Ui::MainWindow ui; ui.setupUi(window.get());
    RadioExplorer explorer(&ui); explorer.createMenu();
    auto list = std::make_unique<RadioList>(&ui, &favorites, &api, &playback); list->setMainWindow(window.get());
    auto tray = std::make_unique<TrayIcon>(&ui, *window); tray->setRadioList(list.get());
    list->loadAllData(); QTRY_COMPARE(list->stations(TOP).size(), 1);
    tray->loadTrayList(TOP); QTRY_VERIFY(http.client("/icon"));
    const QPointer<QTcpSocket> pending(http.client("/icon"));
    playback.play(playbackStation("Live", http.url("/live"))); QTRY_VERIFY(http.client("/live"));
    const auto generation = playback.generation();
    if (order == "widgets") {
        window.reset(); audio.confirmPlaying();
        emit tray->getSystemTrayIcon()->activated(QSystemTrayIcon::Trigger);
        QVERIFY(!list->miniPlayerWindow().isVisible()); QVERIFY(!list->miniPlayerWindow().isEnabled());
        QCOMPARE(playback.generation(), generation);
        tray.reset(); list.reset();
    } else if (order == "tray") {
        tray.reset(); audio.confirmPlaying();
        QCOMPARE(playback.generation(), generation);
        list.reset(); window.reset();
    } else {
        list.reset(); window->hide();
        emit tray->getSystemTrayIcon()->activated(QSystemTrayIcon::Trigger);
        QVERIFY(window->isVisible()); QCOMPARE(playback.state(), PlaybackController::State::Stopped);
        tray.reset(); window.reset();
    }
    QTRY_VERIFY(!pending || pending->state() == QAbstractSocket::UnconnectedState);
}

void TuneScapeTests::testMainWindowCloseSemantics()
{
    TestHttpServer http; QVERIFY(http.listen()); serveCatalog(http);
    RadioBrowserApi api({http.url("/")}, 1500); ControlledAudio audio; PlaybackController playback(audio);
    Theme theme(*qApp); MainWindow window(theme, nullptr, &api, &playback);
    auto *list = window.findChild<RadioList *>(); auto *tray = window.findChild<TrayIcon *>(); QVERIFY(list && tray);
    window.show(); playback.play(playbackStation("Close", http.url("/live"))); audio.confirmPlaying();
    QTRY_VERIFY(http.client("/live"));
    const auto generation = playback.generation();
    window.showMinimized(); QCOMPARE(playback.state(), PlaybackController::State::Playing);
    QCOMPARE(playback.generation(), generation);
    WindowPresentation::restore(&window);
    window.getUi()->minplr->click(); QVERIFY(list->miniPlayerWindow().isVisible());
    window.close();
    QVERIFY(!window.isVisible()); QVERIFY(!list->miniPlayerWindow().isVisible());
    QVERIFY(!tray->getSystemTrayIcon()->isVisible());
    QCOMPARE(playback.state(), PlaybackController::State::Stopped); QCOMPARE(audio.stops, 1);
    QTRY_COMPARE(http.client("/live")->state(), QAbstractSocket::UnconnectedState);
}

void TuneScapeTests::testTrayExitStopsAndQuits()
{
    if (qEnvironmentVariableIntValue("TUNESCAPE_WINDOW_EXIT_CHILD") != 1) {
        QTemporaryDir logs; QVERIFY(logs.isValid()); const auto log = logs.filePath("exit.txt");
        QProcess child; auto env = QProcessEnvironment::systemEnvironment(); env.insert("TUNESCAPE_WINDOW_EXIT_CHILD", "1"); child.setProcessEnvironment(env);
        child.start(QCoreApplication::applicationFilePath(), {"testTrayExitStopsAndQuits", "-o", log + ",txt"});
        QVERIFY(child.waitForStarted(5000));
        if (!child.waitForFinished(25000)) { child.kill(); child.waitForFinished(); QFAIL("Exit did not finish the child QApplication event loop"); }
        const auto output = fileContents(log); qInfo().noquote() << output;
        QCOMPARE(child.exitStatus(), QProcess::NormalExit); QCOMPARE(child.exitCode(), 0);
        return;
    }
    QTemporaryDir recordings; QVERIFY(recordings.isValid());
    TestHttpServer http; QVERIFY(http.listen()); serveCatalog(http);
    RadioBrowserApi api({http.url("/")}, 1500); ControlledAudio audio; PlaybackController playback(audio);
    Theme theme(*qApp); MainWindow window(theme, nullptr, &api, &playback);
    auto *list = window.findChild<RadioList *>(); auto *tray = window.findChild<TrayIcon *>(); QVERIFY(list && tray);
    window.show(); playback.play(playbackStation("Quit", http.url("/live"))); audio.confirmPlaying();
    QTRY_VERIFY(http.client("/live"));
    auto &recorder = list->getStreamRecorder(); recorder.startRecording(http.url("/record"), "Quit", "MP3", recordings.path());
    QTRY_VERIFY(http.client("/record")); QVERIFY(http.respond(http.client("/record"), "saved on exit"));
    QTRY_COMPARE(recorder.bytesWritten(), 13); const auto file = recorder.filePath();
    window.getUi()->minplr->click(); QVERIFY(!window.isVisible()); QVERIFY(list->miniPlayerWindow().isVisible());
    auto *menu = tray->getSystemTrayIcon()->contextMenu();
    auto *exit = menu->findChild<QAction *>("exitApplicationAction"); QVERIFY(exit);
    QSignalSpy quitting(tray, &TrayIcon::quitRequested);
    bool miniReturned = false;
    QTimer::singleShot(0, &window, [&] {
        list->miniPlayerWindow().close();
        miniReturned = window.isVisible() && !list->miniPlayerWindow().isVisible();
        window.getUi()->minplr->click();
        QTimer::singleShot(0, exit, &QAction::trigger);
    });
    QCOMPARE(qApp->exec(), 0);
    QCOMPARE(quitting.size(), 1); QCOMPARE(playback.state(), PlaybackController::State::Stopped);
    QVERIFY(miniReturned);
    QVERIFY(!list->miniPlayerWindow().isVisible()); QVERIFY(!window.isVisible());
    QCOMPARE(recorder.state(), StreamRecorder::State::Idle); QCOMPARE(fileContents(file), QByteArray("saved on exit"));
    QTRY_COMPARE(http.client("/live")->state(), QAbstractSocket::UnconnectedState);
    QTRY_COMPARE(http.client("/record")->state(), QAbstractSocket::UnconnectedState);
}

void TuneScapeTests::testWindowGeometry_data()
{
    QTest::addColumn<QRect>("geometry"); QTest::addColumn<QList<QRect>>("screens"); QTest::addColumn<QRect>("expected");
    QTest::newRow("on-screen") << QRect(100,100,320,200) << QList<QRect>{QRect(0,0,1920,1080)} << QRect(100,100,320,200);
    QTest::newRow("removed-monitor") << QRect(2500,100,400,300) << QList<QRect>{QRect(0,0,1920,1080)} << QRect(1520,100,400,300);
    QTest::newRow("negative-coordinates") << QRect(-2100,-500,400,300) << QList<QRect>{QRect(-1920,0,1920,1080)} << QRect(-1920,0,400,300);
    QTest::newRow("small-workarea") << QRect(900,600,1600,1000) << QList<QRect>{QRect(0,0,800,600)} << QRect(0,0,800,600);
    QTest::newRow("second-monitor") << QRect(2000,100,400,300) << QList<QRect>{QRect(0,0,1920,1080),QRect(1920,0,1920,1080)} << QRect(2000,100,400,300);
    QTest::newRow("no-screens") << QRect(500,500,400,300) << QList<QRect>{} << QRect(500,500,400,300);
}
void TuneScapeTests::testWindowGeometry()
{
    QFETCH(QRect, geometry); QFETCH(QList<QRect>, screens); QFETCH(QRect, expected);
    QCOMPARE(WindowPresentation::fittedGeometry(geometry, screens), expected);
    QVERIFY(WindowPresentation::supportsPositioning("windows")); QVERIFY(WindowPresentation::supportsPositioning("xcb"));
    QVERIFY(!WindowPresentation::supportsPositioning("wayland")); QVERIFY(!WindowPresentation::supportsPositioning("wayland-egl"));
}

namespace {
QList<Theme::Type> themeTypes()
{
    QList<Theme::Type> result;
    const auto meta = QMetaEnum::fromType<Theme::Type>();
    for (int i = 0; i < meta.keyCount(); ++i)
        result.append(Theme::Type(meta.value(i)));
    return result;
}

// Appearance changes in a test must not leak to the remaining suite or persisted preferences.
struct AppearanceGuard {
    QString sheet = qApp->styleSheet();
    QPalette palette = qApp->palette();
    QVariant accentColor = qApp->property("tunescape.accentIconColor");
    QVariant iconColor = qApp->property("tunescape.controlIconColor");
    QVariant recordingColor = qApp->property("tunescape.recordingIconColor");
    QVariant menuColor = qApp->property("tunescape.menuIconColor");
    QVariant panelColor = qApp->property("tunescape.panelIconColor");
    QVariant panelRecordingColor = qApp->property("tunescape.panelRecordingIconColor");
    bool hadSettings = QFile::exists("application.properties");
    QByteArray settings = fileContents("application.properties");
    AppearanceGuard() {
#ifdef Q_OS_WIN
        // The offscreen plugin does not discover Windows fonts. Read an installed font;
        // no production font/style setting or font deployment is changed.
        static const int font = [] {
            for (const auto &directory : QStandardPaths::standardLocations(QStandardPaths::FontsLocation)) {
                const auto path = QDir(directory).filePath("segoeui.ttf");
                if (QFile::exists(path)) return QFontDatabase::addApplicationFont(path);
            }
            return -1;
        }();
        Q_UNUSED(font);
#endif
    }
    ~AppearanceGuard() {
        qApp->setStyleSheet({});
        qApp->setPalette(palette);
        qApp->setProperty("tunescape.accentIconColor", accentColor);
        qApp->setProperty("tunescape.controlIconColor", iconColor);
        qApp->setProperty("tunescape.recordingIconColor", recordingColor);
        qApp->setProperty("tunescape.menuIconColor", menuColor);
        qApp->setProperty("tunescape.panelIconColor", panelColor);
        qApp->setProperty("tunescape.panelRecordingIconColor", panelRecordingColor);
        qApp->setStyleSheet(sheet);
        if (hadSettings) writeFixture("application.properties", settings);
        else QFile::remove("application.properties");
    }
};

} // namespace

void TuneScapeTests::testStage7d4LegacyConfig()
{
    AppearanceGuard appearance;
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto cwd = QDir::currentPath();
    QVERIFY(QDir::setCurrent(directory.path()));
    const auto reset = qScopeGuard([cwd] { QDir::setCurrent(cwd); });
    const auto path = directory.filePath("application.properties");
    const QString notifications = "notifications";
    // v6.0.0 wrote these two flat keys; its QSettings theme lives in the same INI.
    QVERIFY(writeFixture(path, "notifications=false\r\ndarktheme=true\r\n[General]\r\ntheme=dark\r\n[custom]\r\nnotifications=true\r\n"));
    Theme legacy(*qApp);
    QCOMPARE(legacy.currentTheme(), Theme::Type::Dark);
    AppConfig prefs(path);
    QVERIFY(!prefs.checkBoolState(notifications));
    QVERIFY(prefs.changeBoolState(true, notifications));
    QVERIFY(AppConfig(path).checkBoolState(notifications));
    QSettings saved(path, QSettings::IniFormat);
    QCOMPARE(saved.value("theme").toString(), QString("dark"));
    QCOMPARE(saved.value("custom/notifications").toString(), QString("true"));
    QVERIFY(saved.value("darktheme").toBool());

    // A theme-only INI is what the real initialization order created on first run.
    QVERIFY(writeFixture(path, "[General]\ntheme=system\n"));
    QVERIFY(prefs.checkBoolState(notifications));
    QVERIFY(prefs.changeBoolState(false, notifications));
    QVERIFY(!AppConfig(path).checkBoolState(notifications));
    const QByteArray malformed("[broken section\nnotifications=true\n");
    QVERIFY(writeFixture(path, malformed));
    Theme fallback(*qApp);
    QCOMPARE(fileContents(path), malformed);
    QVERIFY(!prefs.changeBoolState(false, notifications));
    QCOMPARE(fileContents(path), malformed);
}

namespace {
QPalette testPalette(bool dark)
{
    QPalette result;
    for (auto group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled}) {
        result.setColor(group, QPalette::Window, QColor(dark ? "#242424" : "#f0f0f0"));
        result.setColor(group, QPalette::WindowText, QColor(dark ? "#eeeeee" : "#101010"));
        result.setColor(group, QPalette::Button, QColor(dark ? "#3b3b3b" : "#e8e8e8"));
        result.setColor(group, QPalette::ButtonText, QColor(dark ? "#eeeeee" : "#101010"));
        result.setColor(group, QPalette::Base, QColor(dark ? "#202020" : "#ffffff"));
        result.setColor(group, QPalette::Text, QColor(dark ? "#eeeeee" : "#101010"));
        result.setColor(group, QPalette::Midlight, QColor(dark ? "#505050" : "#eeeeee"));
        result.setColor(group, QPalette::Mid, QColor(dark ? "#808080" : "#707070"));
        result.setColor(group, QPalette::Highlight, QColor("#3266ac"));
        result.setColor(group, QPalette::HighlightedText, QColor("#ffffff"));
    }
    result.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(dark ? "#a0a0a0" : "#707070"));
    return result;
}

double contrast(const QColor &a, const QColor &b)
{
    auto luminance = [](const QColor &color) {
        auto linear = [](double c) { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
        return 0.2126 * linear(color.redF()) + 0.7152 * linear(color.greenF()) + 0.0722 * linear(color.blueF());
    };
    const auto x = luminance(a), y = luminance(b);
    return (qMax(x, y) + 0.05) / (qMin(x, y) + 0.05);
}

QColor glyphColor(const QPixmap &pixmap)
{
    const auto image = pixmap.toImage();
    QColor result(Qt::transparent);
    for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < image.width(); ++x) {
            const auto color = image.pixelColor(x, y);
            if (color.alpha() > result.alpha()) result = color;
        }
    return result;
}

QImage buttonImage(QAbstractButton &button, QStyle::State state)
{
    button.setEnabled(state.testFlag(QStyle::State_Enabled));
    button.resize(100, 36);
    button.ensurePolished();
    QImage image(button.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    if (auto *tool = qobject_cast<QToolButton *>(&button)) {
        QStyleOptionToolButton option; option.initFrom(tool);
        option.state = state | QStyle::State_Active;
        option.subControls = QStyle::SC_ToolButton;
        option.text = button.text(); option.toolButtonStyle = Qt::ToolButtonTextOnly;
        tool->style()->drawComplexControl(QStyle::CC_ToolButton, &option, &painter, tool);
    } else {
        QStyleOptionButton option; option.initFrom(&button);
        option.state = state | QStyle::State_Active;
        option.text = button.text();
        button.style()->drawControl(QStyle::CE_PushButton, &option, &painter, &button);
    }
    return image;
}

void saveAppearance(QWidget &window, const QString &name)
{
    const auto directory = qEnvironmentVariable("TUNESCAPE_GUI_ARTIFACTS");
    if (!directory.isEmpty()) {
        QDir().mkpath(directory);
        window.grab().save(QDir(directory).filePath(name + ".png"));
    }
}
}

void TuneScapeTests::testSidebarScrollAtShortHeight()
{
    AppearanceGuard appearance;
    TestHttpServer http; QVERIFY(http.listen()); serveCatalog(http);
    RadioBrowserApi api({http.url("/")}, 1500);
    ControlledAudio audio;
    PlaybackController playback(audio);
    Theme theme(*qApp);
    MainWindow window(theme, nullptr, &api, &playback);
    window.resize(928, 438); // startup target on the measured 960 x 510 work area
    window.show();
    auto *ui = window.getUi();
    // Qt may expand the requested client height to the layout minimum. Leave
    // room for the native frame in the 510 px logical work area.
    QTRY_VERIFY(window.height() <= 490);
    const int compactHeight = window.height();
    for (auto *button : {ui->playPause, ui->stop, ui->record, ui->minplr, ui->tryIcon, ui->favorite}) {
        QVERIFY(button->isVisible());
        QVERIFY(window.rect().contains(QRect(button->mapTo(&window, QPoint()), button->size())));
    }
    QTRY_VERIFY(ui->sidebarNavigation->verticalScrollBar()->maximum() > 0);
    ui->sidebarNavigation->ensureWidgetVisible(ui->licensesButton, 0, 0);
    auto *viewport = ui->sidebarNavigation->viewport();
    QVERIFY(viewport->rect().contains(QRect(ui->licensesButton->mapTo(viewport, QPoint()), ui->licensesButton->size())));
    ui->countriesButton->click();
    QVERIFY(ui->comboBox->isVisible());
    QCOMPARE(window.height(), compactHeight); // entering Countries must not expand the stacked views
    window.resize(1180, 740);
    QTRY_COMPARE(ui->sidebarNavigation->verticalScrollBar()->maximum(), 0);
}

void TuneScapeTests::testQuickTagMappingAndNavigation()
{
    AppearanceGuard appearance;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 1600);
    ControlledAudio audio;
    PlaybackController playback(audio);
    Theme theme(*qApp);
    MainWindow window(theme, nullptr, &api, &playback);
    auto *list = window.findChild<RadioList *>();
    auto *ui = window.getUi();
    auto *group = window.findChild<QButtonGroup *>("quickTagGroup");
    QVERIFY(list && group);
    window.show();
    QStringList requests;
    int top = 0;
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        const QUrl url = QUrl::fromEncoded(target);
        const QUrlQuery query(url);
        const auto tag = query.queryItemValue("tag");
        QByteArray data = "[]";
        if (url.path() == "/json/stations/topvote/20") {
            ++top;
            data = R"([{"name":"Unfiltered"}])";
        } else if (url.path() == "/json/stations/search") {
            requests.append(tag.isEmpty() ? query.queryItemValue("name") : tag);
            if (!tag.isEmpty()) {
                QVERIFY(!query.hasQueryItem("name"));
                QCOMPARE(query.queryItemValue("tagExact"), QString("true"));
                QCOMPARE(query.queryItemValue("limit"), QString("20"));
                QCOMPARE(query.queryItemValue("hidebroken"), QString("true"));
                QCOMPARE(query.queryItemValue("order"), QString("votes"));
                QCOMPARE(query.queryItemValue("reverse"), QString("true"));
                QJsonArray oversized;
                for (int index = 0; index < 23; ++index) oversized.append(QJsonObject{{"name",tag}});
                data = QJsonDocument(oversized).toJson(QJsonDocument::Compact);
            } else data = R"([{"name":"By name"}])";
        }
        QVERIFY(http.respond(socket, data, data.size(), "200 OK", "application/json"));
        socket->disconnectFromHost();
    };
    const QStringList labels{"All","Rock","Pop","Jazz","Blues","Classical","Electronic","Chillout",
                             "Ambient","80s","90s","Metal","Country","News"};
    const auto favoritesBytes = fileContents("radiobrowser.txt");
    QCOMPARE(group->buttons().size(),labels.size());
    QCOMPARE(group->checkedId(),0);
    QTRY_COMPARE(list->stations(TOP).size(),1);
    QVERIFY(requests.isEmpty());
    for (int id = 1; id < labels.size(); ++id) {
        QCOMPARE(group->button(id)->text(),labels[id]);
        group->button(id)->click();
        QCOMPARE(group->checkedId(),id);
        for (auto *chip : group->buttons()) QCOMPARE(chip->isChecked(),chip == group->button(id));
        QTRY_COMPARE(list->stationModel().size(),20);
        QCOMPARE(list->stationModel().station(0).station,labels[id].toLower());
        QCOMPARE(requests.size(),id);
        QCOMPARE(requests.last(),labels[id].toLower());
    }
    group->checkedButton()->click();
    QTest::qWait(80);
    QCOMPARE(requests.size(),labels.size()-1);
    group->button(0)->click();
    QCOMPARE(list->stationModel().size(),1);
    QCOMPARE(list->stationModel().station(0).station,QString("Unfiltered"));
    QCOMPARE(top,1);
    group->button(1)->click();
    QTRY_COMPARE(requests.last(),QString("rock"));
    ui->serachInput->setText("manual station");
    emit ui->serachInput->returnPressed();
    QCOMPARE(group->checkedId(),-1);
    QTRY_COMPARE(requests.last(),QString("manual station"));
    QTRY_COMPARE(list->stationModel().size(),1);
    QCOMPARE(list->stationModel().station(0).station,QString("By name"));
    group->button(3)->click();
    QTRY_COMPARE(requests.last(),QString("jazz"));
    ui->countriesButton->click();
    QCOMPARE(group->checkedId(),0);
    QVERIFY(!ui->quickTags->isVisible());
    ui->tabRadioListWidget->setCurrentWidget(ui->listTab);
    QCOMPARE(list->stationModel().station(0).station,QString("Unfiltered"));
    for (const auto pane : {POPULAR, NEW, FAVORITE}) {
        group->button(1)->click();
        list->selectPlaylist(pane);
        QCOMPARE(group->checkedId(),0);
        QCOMPARE(ui->quickTags->isVisible(),pane != FAVORITE);
    }
    // The catalog never invokes the persistence path for a genre change.
    auto *favorites = window.findChild<FavoriteManager *>();
    QVERIFY(favorites);
    QVector<RadioStation> saved;
    QVERIFY(favorites->load(saved).isEmpty());
    QCOMPARE(list->stations(FAVORITE).size(),saved.size());
    QCOMPARE(fileContents("radiobrowser.txt"),favoritesBytes);
}

void TuneScapeTests::testQuickTagRapidSwitchAndPlayback()
{
    AppearanceGuard appearance;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 3000);
    ControlledAudio audio;
    PlaybackController playback(audio);
    Theme theme(*qApp);
    auto window = std::make_unique<MainWindow>(theme, nullptr, &api, &playback);
    auto *list = window->findChild<RadioList *>();
    auto *ui = window->getUi();
    auto *group = window->findChild<QButtonGroup *>("quickTagGroup");
    auto *progress = window->findChild<QWidget *>("catalogProgress");
    QVERIFY(list && group && progress);
    auto station = playbackStation("Retained station", http.url("/live"));
    const auto stationResult = jsonBytes({{"name",station.station},{"url",station.streamUrl}});
    QMap<QString,QByteArray> targets;
    int tagRequests = 0;
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        const auto url = QUrl::fromEncoded(target);
        const auto tag = QUrlQuery(url).queryItemValue("tag");
        if (!tag.isEmpty()) {
            ++tagRequests;
            targets[tag] = target;
        } else if (url.path().startsWith("/json/")) {
            http.respondJson(target, "[]");
        } else if (url.path() == "/cover.png") {
            http.respondImage(target,imageFixture({80,80},Qt::blue));
        }
    };
    window->show();
    QTRY_VERIFY(!progress->isVisible());
    playback.play(station);
    audio.confirmPlaying();
    auto *resolver = window->findChild<music_data::ResolverService *>();
    auto *trackView = window->findChild<TrackView *>();
    QVERIFY(resolver && trackView);
    // Exercise session preservation without contacting MusicBrainz from this local fixture.
    disconnect(list,&RadioList::trackTitleReceived,resolver,&music_data::ResolverService::resolveTrack);
    QSignalSpy titles(list,&RadioList::trackTitleReceived);
    QTRY_VERIFY(http.client("/live"));
    QVERIFY(respondIcy(http.client("/live"),"StreamTitle='Active fixture track';"));
    QTRY_COMPARE(titles.size(),1);
    music_data::Track track;
    track.title = "Active fixture track";
    track.coverUrl = http.url("/cover.png").toString();
    trackView->setTrack(track);
    QTRY_COMPARE(ui->cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue));
    auto &recorder = list->getStreamRecorder();
    recorder.startRecording(http.url("/record"),station.station,"mp3",dir.path());
    QTRY_VERIFY(http.client("/record"));
    QVERIFY(http.respond(http.client("/record"),"first"));
    QTRY_COMPARE(recorder.bytesWritten(),5);
    const auto generation = playback.generation();
    const auto attempts = audio.attempts.size();
    const auto volume = ui->horizontalVolumeSlider->value();
    const auto chips = group->buttons();
    QByteArray retired;
    for (const auto &tag : {"rock","jazz","pop","classical"}) {
        const auto text = QString(tag);
        const auto found = std::find_if(chips.cbegin(), chips.cend(),
                                        [&text](auto *chip) { return chip->text().toLower() == text; });
        QVERIFY(found != chips.cend());
        (*found)->click();
        QTRY_VERIFY(targets.contains(tag));
        QVERIFY(progress->isVisible());
        if (!retired.isEmpty())
            QTRY_COMPARE(http.client(retired)->state(),QAbstractSocket::UnconnectedState);
        retired = targets[tag];
    }
    QCOMPARE(tagRequests,4);
    QVERIFY(http.respondJson(retired,"[" + stationResult + "]"));
    QTRY_COMPARE(list->stationModel().size(),1);
    QVERIFY(!progress->isVisible());
    const auto *delegate = qobject_cast<CustomColorDelegate *>(ui->tableView->itemDelegate());
    QVERIFY(delegate);
    QCOMPARE(delegate->playingRow(),0);
    QVERIFY(playback.generation() == generation);
    QCOMPARE(audio.attempts.size(),attempts);
    QCOMPARE(ui->horizontalVolumeSlider->value(),volume);
    QCOMPARE(recorder.state(),StreamRecorder::State::Recording);
    QCOMPARE(titles.size(),1);
    QCOMPARE(ui->title->text(),track.title);
    QCOMPARE(ui->cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue));
    QCOMPARE(http.requestCount("/cover.png"),1);
    group->button(0)->click();
    QCOMPARE(group->checkedId(),0);
    QCOMPARE(tagRequests,4);
    QVERIFY(!progress->isVisible());
    QCOMPARE(http.client("/record")->write("more",4),4);
    QTRY_COMPARE(recorder.bytesWritten(),9);
    group->button(3)->click();
    QTRY_COMPARE(tagRequests,5);
    const auto pending = targets["jazz"];
    window.reset();
    QTRY_COMPARE(http.client(pending)->state(),QAbstractSocket::UnconnectedState);
    QTRY_COMPARE(http.client("/record")->state(),QAbstractSocket::UnconnectedState);
}

void TuneScapeTests::testQuickTagFailures_data()
{
    QTest::addColumn<QString>("scenario");
    for (const auto *name : {"empty","404","429","503","bad-json","disconnect","timeout","cancel"})
        QTest::newRow(name) << QString(name);
}

void TuneScapeTests::testQuickTagFailures()
{
    QFETCH(QString,scenario);
    AppearanceGuard appearance;
    TestHttpServer http;
    QVERIFY(http.listen());
    RadioBrowserApi api({http.url("/")}, 650);
    ControlledAudio audio;
    PlaybackController playback(audio);
    Theme theme(*qApp);
    MainWindow window(theme, nullptr, &api, &playback);
    auto *group = window.findChild<QButtonGroup *>("quickTagGroup");
    auto *progress = window.findChild<QWidget *>("catalogProgress");
    auto *list = window.findChild<RadioList *>();
    QVERIFY(group && progress && list);
    QByteArray endpoint;
    http.onRequest = [&](QTcpSocket *, const QByteArray &target) {
        if (target.contains("tag=jazz")) endpoint = target;
        else http.respondJson(target,"[]");
    };
    window.show();
    QTRY_VERIFY(!progress->isVisible());
    group->button(3)->click();
    QTRY_VERIFY(!endpoint.isEmpty());
    QVERIFY(progress->isVisible());
    if (scenario == "cancel") progress->findChild<QPushButton *>("cancelCatalogRequest")->click();
    else if (scenario == "disconnect") http.client(endpoint)->abort();
    else if (scenario == "bad-json") QVERIFY(http.respondJson(endpoint,"{broken"));
    else if (scenario == "empty") QVERIFY(http.respondJson(endpoint,"[]"));
    else if (scenario != "timeout") QVERIFY(http.respondJson(endpoint,"[]",scenario.toLatin1()+" error"));
    QTRY_VERIFY(!progress->isVisible());
    QCOMPARE(list->stationModel().size(),0);
    QCOMPARE(group->checkedId(),3);
    const auto message = window.statusBar()->currentMessage();
    QVERIFY(!message.isEmpty());
    const auto oldCount = http.requestCount(endpoint);
    group->button(3)->click();
    if (scenario == "empty") { QTest::qWait(90); QCOMPARE(http.requestCount(endpoint),oldCount); }
    else QTRY_VERIFY(http.requestCount(endpoint) > oldCount);
}

void TuneScapeTests::testQuickTagLayout_data()
{
    testThemeScaling_data();
}

void TuneScapeTests::testQuickTagLayout()
{
    QFETCH(qreal,scale);
    if (!qEnvironmentVariableIsSet("TUNESCAPE_TAG_SCALE_CHILD")) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QProcess child;
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("TUNESCAPE_TAG_SCALE_CHILD","1");
        env.insert("QT_SCALE_FACTOR",QString::number(scale));
        env.insert("QT_SCALE_FACTOR_ROUNDING_POLICY","PassThrough");
        env.insert("QT_QPA_PLATFORM","offscreen");
        child.setProcessEnvironment(env);
        const auto log = dir.filePath("tags.txt");
        child.start(QCoreApplication::applicationFilePath(),{QString("testQuickTagLayout:")+QTest::currentDataTag(),"-o",log+",txt"});
        QVERIFY(child.waitForStarted(5000));
        if (!child.waitForFinished(20000)) { child.kill(); child.waitForFinished(); QFAIL("Quick Tags scaling subprocess timeout"); }
        qInfo().noquote() << fileContents(log);
        QCOMPARE(child.exitStatus(),QProcess::NormalExit);
        QCOMPARE(child.exitCode(),0);
        return;
    }
    AppearanceGuard appearance;
    RadioBrowserApi api({}, 100);
    ControlledAudio audio;
    PlaybackController playback(audio);
    Theme theme(*qApp);
    MainWindow window(theme, nullptr, &api, &playback);
    auto *ui = window.getUi();
    auto *group = window.findChild<QButtonGroup *>("quickTagGroup");
    QVERIFY(group);
    window.show();
    QCOMPARE(window.devicePixelRatioF(),scale);
    for (const auto type : themeTypes()) {
        QVERIFY(theme.applyTheme(type));
        for (int width : {1180,720}) {
            window.resize(width,660);
            QCoreApplication::processEvents();
            QCOMPARE(window.width(),width);
            QCOMPARE(group->buttons().size(),14);
            QVERIFY(ui->quickTags->height() <= 42);
            QVERIFY(ui->quickTags->verticalScrollBar()->maximum() == 0);
            QVERIFY(ui->quickTags->horizontalScrollBar()->maximum() > 0);
            // Keep multiple rows visible even with both side panels open at 720 x 660 logical px.
            QVERIFY2(ui->tableView->viewport()->height() >= 4 * ui->tableView->verticalHeader()->defaultSectionSize(),
                     qPrintable(QString("theme %1, width %2, viewport %3 px").arg(int(type)).arg(width)
                                .arg(ui->tableView->viewport()->height())));
            QVERIFY(ui->playPause->isVisible() && ui->nowPlayingSidebar->isVisible());
            auto *news = group->button(13);
            news->setFocus();
            QTRY_VERIFY(ui->quickTags->horizontalScrollBar()->value() > 0);
            group->button(0)->setFocus();
            QTRY_COMPARE(ui->quickTags->horizontalScrollBar()->value(),0);
        }
    }
}

static QSslConfiguration loopbackTlsConfiguration();

namespace {
using UpdateStatus = UpdateChecker::Status;
constexpr auto UpdateRoute = "/releases/latest";

QByteArray updateRelease(const QString &tag, bool draft = false, bool prerelease = false, QString url = {})
{
    if (url.isNull()) url = "https://github.com/grzesiekkedzior/TuneScape/releases/tag/" + tag;
    return QJsonDocument(QJsonObject{{"tag_name", tag}, {"draft", draft}, {"prerelease", prerelease},
                                    {"html_url", url}, {"body", "<img src='https://example.invalid'/>"}})
        .toJson(QJsonDocument::Compact);
}

struct UpdateTestTime {
    QDateTime utc = QDateTime::fromString("2026-11-29T20:00:00Z", Qt::ISODate);
    qint64 elapsed = 0;
    void advance(qint64 ms) { elapsed += ms; utc = utc.addMSecs(ms); }
    UpdateChecker::TestInput input(const TestHttpServer &server, int startup = 0, int timeout = 1200)
    {
        return {server.url(UpdateRoute), AppVersion::number(), [this] { return utc; }, [this] { return elapsed; }, startup, timeout};
    }
};

void writeUpdateHttp(QTcpSocket *socket, const QByteArray &status, const QByteArray &headers = {}, const QByteArray &body = {})
{
    socket->write("HTTP/1.1 " + status + "\r\nConnection: close\r\n" + headers + "\r\n" + body);
    socket->disconnectFromHost();
}

UpdateChecker::Result updateResult(const QSignalSpy &spy, int index = 0)
{
    return spy.value(index).value(0).value<UpdateChecker::Result>();
}
}

void TuneScapeTests::testUpdateVersions_data()
{
    QTest::addColumn<QString>("installed"); QTest::addColumn<QByteArray>("json"); QTest::addColumn<int>("status");
    const auto add = [](const char *name, const QString &version, const QByteArray &json, UpdateStatus status) {
        QTest::newRow(name) << version << json << int(status);
    };
    const QString installed = AppVersion::number();
    add("identical", installed, updateRelease("7.0.0"), UpdateStatus::Current);
    add("prefix", installed, updateRelease("v7.0.0"), UpdateStatus::Current);
    add("patch", installed, updateRelease("v7.0.1"), UpdateStatus::Available);
    add("minor", installed, updateRelease("7.1.0"), UpdateStatus::Available);
    add("double-digit-minor", "7.9.0", updateRelease("v7.10.0"), UpdateStatus::Available);
    add("major", installed, updateRelease("v8.0.0"), UpdateStatus::Available);
    add("older", "7.1.0", updateRelease("v7.0.0"), UpdateStatus::Current);
    add("draft", installed, updateRelease("v8.0.0", true), UpdateStatus::Ignored);
    add("prerelease-flag", installed, updateRelease("v8.0.0", false, true), UpdateStatus::Ignored);
    add("alpha", installed, updateRelease("v8.0.0-alpha.3"), UpdateStatus::Ignored);
    add("beta", installed, updateRelease("8.0.0-beta"), UpdateStatus::Ignored);
    add("rc", installed, updateRelease("v8.0.0-RC1"), UpdateStatus::Ignored);
    add("not-version", installed, updateRelease("TuneScape8"), UpdateStatus::InvalidResponse);
    add("partial", installed, updateRelease("v8.0"), UpdateStatus::InvalidResponse);
    add("trailing", installed, updateRelease("v8.0.0xyz"), UpdateStatus::InvalidResponse);
    add("overflow", installed, updateRelease("v2147483648.0.0"), UpdateStatus::InvalidResponse);
    add("trailing-newline", installed, updateRelease("v8.0.0\n"), UpdateStatus::InvalidResponse);
    add("no-flags", installed, R"({"tag_name":"v8.0.0"})", UpdateStatus::InvalidResponse);
    add("no-tag", installed, R"({"draft":false,"prerelease":false})", UpdateStatus::InvalidResponse);
    add("http-url", installed, updateRelease("v8.0.0", false, false, "http://github.com/grzesiekkedzior/TuneScape/releases/tag/v8.0.0"), UpdateStatus::InvalidResponse);
    add("wrong-repo", installed, updateRelease("v8.0.0", false, false, "https://github.com/other/TuneScape/releases/tag/v8.0.0"), UpdateStatus::InvalidResponse);
    add("wrong-tag", installed, updateRelease("v8.0.0", false, false, "https://github.com/grzesiekkedzior/TuneScape/releases/tag/v9.0.0"), UpdateStatus::InvalidResponse);
    add("wrong-host", installed, updateRelease("v8.0.0", false, false, "https://github.com.example.invalid/grzesiekkedzior/TuneScape/releases/tag/v8.0.0"), UpdateStatus::InvalidResponse);
    add("url-query", installed, updateRelease("v8.0.0", false, false, "https://github.com/grzesiekkedzior/TuneScape/releases/tag/v8.0.0?extra=1"), UpdateStatus::InvalidResponse);
    add("url-userinfo", installed, updateRelease("v8.0.0", false, false, "https://somebody@github.com/grzesiekkedzior/TuneScape/releases/tag/v8.0.0"), UpdateStatus::InvalidResponse);
}

void TuneScapeTests::testUpdateVersions()
{
    QFETCH(QString, installed); QFETCH(QByteArray, json); QFETCH(int, status);
    const auto result = UpdateChecker::evaluate(installed, json);
    QCOMPARE(int(result.status), status);
    if (result.status == UpdateStatus::Available) {
        QVERIFY(!result.version.startsWith('v'));
        QCOMPARE(result.releaseNotes.host(), QString("github.com"));
    }
}

void TuneScapeTests::testUpdateHttp_data()
{
    QTest::addColumn<QString>("scenario"); QTest::addColumn<int>("status");
    const auto add = [](const char *name, UpdateStatus status) { QTest::newRow(name) << QString(name) << int(status); };
    add("normal", UpdateStatus::Available);
    add("no-connection", UpdateStatus::Unavailable);
    add("timeout", UpdateStatus::Unavailable);
    for (const char *status : {"404", "500", "502", "503", "tls"}) add(status, UpdateStatus::Unavailable);
    for (const char *status : {"bad-json", "missing-tag", "bad-tag", "large-declared", "large-streamed", "redirect", "https-http", "unsafe-test-endpoint"})
        add(status, UpdateStatus::InvalidResponse);
    add("exact-limit", UpdateStatus::Available);
    add("exhausted-success", UpdateStatus::Available);
    add("503-retry-after", UpdateStatus::Unavailable);
}

void TuneScapeTests::testUpdateHttp()
{
    QFETCH(QString, scenario); QFETCH(int, status);
    QTemporaryDir dir; QVERIFY(dir.isValid());
    AppConfig config(dir.filePath("application.properties"));
    TestHttpServer target; QVERIFY(target.listen());
    const auto originalTls = QSslConfiguration::defaultConfiguration();
    const auto restoreTls = qScopeGuard([originalTls] { QSslConfiguration::setDefaultConfiguration(originalTls); });
    std::unique_ptr<QTcpServer> transport = std::make_unique<QTcpServer>();
    if (scenario == "tls" || scenario == "https-http") {
        QVERIFY(QSslSocket::supportsSsl());
        auto tls = std::make_unique<QSslServer>();
        const auto serverTls = loopbackTlsConfiguration();
        tls->setSslConfiguration(serverTls);
        if (scenario == "https-http") {
            auto trust = originalTls;
            trust.setCaCertificates({serverTls.localCertificate()});
            QSslConfiguration::setDefaultConfiguration(trust);
        }
        transport = std::move(tls);
    }
    TestHttpServer server(std::move(transport)); QVERIFY(server.listen());
    server.onRequest = [&](QTcpSocket *socket, const QByteArray &path) {
        QCOMPARE(path, QByteArray(UpdateRoute));
        if (scenario == "timeout") return;
        if (scenario == "no-connection") { socket->abort(); return; }
        if (scenario == "redirect" || scenario == "https-http") {
            writeUpdateHttp(socket, "302 Found", "Location: " + target.url("/must-not-follow").toEncoded() + "\r\nContent-Length: 0\r\n");
            return;
        }
        if (scenario == "large-declared") {
            QVERIFY(TestHttpServer::respond(socket, {}, 512 * 1024 + 1, "200 OK", "application/json"));
            return;
        }
        if (scenario == "large-streamed") {
            QVERIFY(TestHttpServer::respond(socket, QByteArray(512 * 1024 + 1, ' '), -1, "200 OK", "application/json"));
            socket->disconnectFromHost(); return;
        }
        if (scenario == "exhausted-success" || scenario == "503-retry-after") {
            const auto body = updateRelease("v7.1.0");
            const auto extra = scenario == "exhausted-success"
                ? "X-RateLimit-Remaining: 0\r\nX-RateLimit-Reset: 1795982520\r\n"
                : "Retry-After: 120\r\n";
            writeUpdateHttp(socket, scenario == "exhausted-success" ? "200 OK" : "503 Unavailable",
                            QByteArray(extra) + "Content-Length: " + QByteArray::number(body.size()) + "\r\n", body);
            return;
        }
        if (scenario.size() == 3 && scenario.at(0).isDigit()) {
            QVERIFY(server.respondJson(path, "{}", scenario.toLatin1() + " Failure")); return;
        }
        auto body = updateRelease("v7.1.0");
        if (scenario == "bad-json") body = "<not-json>";
        else if (scenario == "missing-tag") body = "{}";
        else if (scenario == "bad-tag") body = updateRelease("v7.1.0garbage");
        else if (scenario == "exact-limit") body.append(QByteArray(512 * 1024 - body.size(), ' '));
        QVERIFY(server.respondJson(path, body));
    };
    UpdateTestTime clock;
    auto input = clock.input(server, 0, scenario == "timeout" ? 100 : 2500);
    if (scenario == "unsafe-test-endpoint") input.loopback = QUrl("http://example.invalid:80/should-not-load");
    UpdateChecker update(config, input);
    QSignalSpy completed(&update, &UpdateChecker::completed);
    QElapsedTimer timer; timer.start();
    update.checkManually();
    update.checkManually();
    QTRY_COMPARE(completed.size(), 1);
    QCOMPARE(int(updateResult(completed).status), status);
    QVERIFY(completed.at(0).at(1).toBool());
    QCOMPARE(target.requestCount(), 0);
    QTRY_VERIFY(!update.findChild<QNetworkAccessManager *>());
    if (scenario == "exhausted-success" || scenario == "503-retry-after")
        QCOMPARE(config.updatePreferences().rateLimitUntilUtc, clock.utc.addSecs(120));
    if (scenario == "normal") {
        const auto headers = server.request(UpdateRoute).toLower();
        QVERIFY(headers.contains(("User-Agent: " + AppVersion::userAgent().toLatin1() + " (https://github.com/grzesiekkedzior/TuneScape)").toLower()));
        QVERIFY(headers.contains("accept: application/vnd.github+json"));
        QVERIFY(headers.contains("x-github-api-version: 2026-03-10"));
        QVERIFY(!headers.contains("authorization:") && !headers.contains("cookie:"));
        QCOMPARE(server.requestCount(), 1);
        qInfo() << "UpdateChecker loopback completion (ms):" << timer.elapsed() << "; object bytes:" << sizeof(UpdateChecker);
    }
    if (scenario == "tls" || scenario == "unsafe-test-endpoint") QCOMPARE(server.requestCount(), 0);
}

void TuneScapeTests::testUpdateRateLimit_data()
{
    QTest::addColumn<QByteArray>("status"); QTest::addColumn<QByteArray>("headers"); QTest::addColumn<int>("seconds");
    QTest::newRow("primary-403") << QByteArray("403 Forbidden") << QByteArray("X-RateLimit-Remaining: 0\r\nX-RateLimit-Reset: 1795982520\r\n") << 120;
    QTest::newRow("secondary-429") << QByteArray("429 Too Many Requests") << QByteArray("Retry-After: 90\r\n") << 90;
    QTest::newRow("date-and-server-clock") << QByteArray("429 Too Many Requests")
        << QByteArray("Date: Sun, 29 Nov 2026 21:00:00 GMT\r\nRetry-After: Sun, 29 Nov 2026 21:02:00 GMT\r\n") << 120;
    QTest::newRow("larger-of-both") << QByteArray("403 Forbidden")
        << QByteArray("Retry-After: 80\r\nX-RateLimit-Remaining: 0\r\nX-RateLimit-Reset: 1795982520\r\n") << 120;
    QTest::newRow("fallback") << QByteArray("429 Too Many Requests") << QByteArray{} << 60;
}

void TuneScapeTests::testUpdateRateLimit()
{
    QFETCH(QByteArray, status); QFETCH(QByteArray, headers); QFETCH(int, seconds);
    QTemporaryDir dir; QVERIFY(dir.isValid());
    AppConfig config(dir.filePath("application.properties"));
    TestHttpServer server; QVERIFY(server.listen());
    server.onRequest = [&](QTcpSocket *socket, const QByteArray &path) {
        if (server.requestCount() == 1) writeUpdateHttp(socket, status, "Content-Length: 0\r\n" + headers);
        else QVERIFY(server.respondJson(path, updateRelease(AppVersion::number())));
    };
    UpdateTestTime clock;
    const auto before = clock.utc;
    {
        UpdateChecker update(config, clock.input(server));
        QSignalSpy done(&update, &UpdateChecker::completed);
        update.checkManually();
        QTRY_COMPARE(done.size(), 1);
        QCOMPARE(updateResult(done).status, UpdateStatus::RateLimited);
        QCOMPARE(config.updatePreferences().rateLimitUntilUtc, before.addSecs(seconds));
        clock.advance(4000);
        clock.utc = clock.utc.addDays(2);
        update.checkManually();
        QCOMPARE(done.size(), 2); // jumping the wall clock does not bypass in-process backoff
        QCOMPARE(server.requestCount(), 1);
        clock.utc = before.addSecs(4);
    }
    UpdateChecker restarted(config, clock.input(server));
    QSignalSpy done(&restarted, &UpdateChecker::completed);
    clock.utc = clock.utc.addDays(2); // do not bypass a *restored* cooldown by changing the clock
    restarted.startAutomatic();
    QVERIFY(QMetaObject::invokeMethod(&restarted, "checkAutomatic"));
    restarted.checkManually();
    QCOMPARE(done.size(), 1);
    QCOMPARE(updateResult(done).status, UpdateStatus::RateLimited);
    QCOMPARE(server.requestCount(), 1);
    QVERIFY(restarted.setAutomaticEnabled(false));
    clock.utc = before.addSecs(4);
    clock.advance((seconds - 4) * 1000);
    restarted.checkManually();
    QTRY_COMPARE(done.size(), 2);
    QCOMPARE(updateResult(done, 1).status, UpdateStatus::Current);
    QCOMPARE(server.requestCount(), 2);
}

void TuneScapeTests::testUpdateScheduling()
{
    QTemporaryDir dir; QVERIFY(dir.isValid());
    AppConfig config(dir.filePath("application.properties"));
    TestHttpServer server; QVERIFY(server.listen());
    server.onRequest = [&](QTcpSocket *, const QByteArray &path) {
        QVERIFY(server.respondJson(path, "{}", "503 Unavailable"));
    };
    UpdateTestTime clock;
    constexpr qint64 day = 86400000;
    {
        UpdateChecker update(config, clock.input(server, 5000));
        QSignalSpy done(&update, &UpdateChecker::completed);
        update.startAutomatic();
        clock.advance(4999);
        QVERIFY(QMetaObject::invokeMethod(&update, "checkAutomatic"));
        QCOMPARE(server.requestCount(), 0);
        clock.advance(1);
        QVERIFY(QMetaObject::invokeMethod(&update, "checkAutomatic"));
        QTRY_COMPARE(done.size(), 1);
        QVERIFY(!done.at(0).at(1).toBool());
        QCOMPARE(updateResult(done).status, UpdateStatus::Unavailable);
        QCOMPARE(config.updatePreferences().lastAutomaticUtc, clock.utc);
    }
    const auto previously = clock.utc;
    for (int restart = 0; restart < 3; ++restart) {
        UpdateChecker update(config, clock.input(server));
        update.startAutomatic();
        QVERIFY(QMetaObject::invokeMethod(&update, "checkAutomatic"));
        QCOMPARE(server.requestCount(), 1);
    }
    QVERIFY(config.setLastAutomaticUpdate(previously.addDays(2)));
    UpdateChecker update(config, clock.input(server));
    QSignalSpy done(&update, &UpdateChecker::completed);
    update.startAutomatic();
    QVERIFY(QMetaObject::invokeMethod(&update, "checkAutomatic"));
    QCOMPARE(config.updatePreferences().lastAutomaticUtc, previously); // rollback recovery
    clock.advance(day - 1);
    clock.utc = clock.utc.addDays(7);
    QVERIFY(QMetaObject::invokeMethod(&update, "checkAutomatic"));
    QCOMPARE(server.requestCount(), 1); // a forward wall-clock jump does not shorten the interval
    clock.advance(1);
    QVERIFY(QMetaObject::invokeMethod(&update, "checkAutomatic"));
    QTRY_COMPARE(done.size(), 1);
    QCOMPARE(server.requestCount(), 2);
    QVERIFY(update.setAutomaticEnabled(false));
    clock.advance(day);
    QVERIFY(QMetaObject::invokeMethod(&update, "checkAutomatic"));
    QCOMPARE(server.requestCount(), 2);
    for (int clicks = 0; clicks < 10; ++clicks) update.checkManually();
    QTRY_COMPARE(done.size(), 2);
    QVERIFY(done.at(1).at(1).toBool());
    update.checkManually();
    QCOMPARE(server.requestCount(), 3);
    QVERIFY(!config.updatePreferences().automatic);
}

void TuneScapeTests::testUpdateCancellation()
{
    QTemporaryDir dir; QVERIFY(dir.isValid());
    AppConfig config(dir.filePath("application.properties"));
    TestHttpServer server; QVERIFY(server.listen());
    UpdateTestTime clock;
    auto update = std::make_unique<UpdateChecker>(config, clock.input(server, 0, 5000));
    QSignalSpy done(update.get(), &UpdateChecker::completed);
    update->startAutomatic();
    QTRY_COMPARE(server.requestCount(), 1);
    QVERIFY(update->setAutomaticEnabled(false));
    QTRY_COMPARE(server.client(UpdateRoute)->state(), QAbstractSocket::UnconnectedState);
    QCOMPARE(done.size(), 0);
    update->checkManually();
    QTRY_COMPARE(server.requestCount(), 2);
    update->shutdown();
    QTRY_COMPARE(server.client(UpdateRoute)->state(), QAbstractSocket::UnconnectedState);
    update->checkManually();
    QCOMPARE(server.requestCount(), 2);
    QCOMPARE(done.size(), 0);
    update = std::make_unique<UpdateChecker>(config, clock.input(server, 0, 5000));
    update->checkManually();
    QTRY_COMPARE(server.requestCount(), 3);
    update.reset();
    QTRY_COMPARE(server.client(UpdateRoute)->state(), QAbstractSocket::UnconnectedState);
}

void TuneScapeTests::testUpdatePreferences()
{
    QTemporaryDir dir; QVERIFY(dir.isValid());
    const auto path = dir.filePath("application.properties");
    QFile legacy(path);
    QVERIFY(legacy.open(QIODevice::WriteOnly));
    legacy.write("[General]\r\ntheme=dark\r\nnotifications=false\r\n[unknown]\r\nkey=keep\r\n[updates]\r\nlastCheckUtc=bad-time\r\n");
    legacy.close();
    AppConfig config(path);
    QVERIFY(config.updatePreferences().automatic);
    QVERIFY(!config.updatePreferences().lastAutomaticUtc.isValid());
    QVERIFY(config.setAutomaticUpdates(false));
    QVERIFY(config.setSkippedUpdate("7.1.0"));
    QSettings persisted(path, QSettings::IniFormat);
    QCOMPARE(persisted.value("unknown/key").toString(), QString("keep"));
    QCOMPARE(persisted.value("theme").toString(), QString("dark"));
    QVERIFY(!persisted.value("notifications").toBool());
    QVERIFY(!config.updatePreferences().automatic);
    QCOMPARE(config.updatePreferences().skippedVersion, QString("7.1.0"));
    const auto corruptPath = dir.filePath("corrupt.properties");
    const QByteArray corrupt = "[General\nnotifications=true\n";
    QFile malformed(corruptPath);
    QVERIFY(malformed.open(QIODevice::WriteOnly));
    malformed.write(corrupt); malformed.close();
    AppConfig bad(corruptPath);
    QVERIFY(!bad.updatePreferences().automatic);
    QVERIFY(!bad.setAutomaticUpdates(true));
    QVERIFY(!bad.setSkippedUpdate("7.1.0"));
    QCOMPARE(fileContents(corruptPath), corrupt);
}

void TuneScapeTests::testUpdatePresentation()
{
    AppearanceGuard appearance;
    QTemporaryDir dir; QVERIFY(dir.isValid());
    AppConfig settings(dir.filePath("application.properties"));
    TestHttpServer server; QVERIFY(server.listen());
    QString tag = "v7.1.0";
    QByteArray status = "200 OK";
    server.onRequest = [&](QTcpSocket *, const QByteArray &path) {
        if (path == UpdateRoute) QVERIFY(server.respondJson(path, updateRelease(tag), status));
        else if (path.startsWith("/json/")) QVERIFY(server.respondJson(path, "[]"));
    };
    RadioBrowserApi api({server.url("/")}, 1500);
    ControlledAudio audio;
    PlaybackController playback(audio);
    Theme theme(*qApp);
    MainWindow window(theme, nullptr, &api, &playback);
    auto *list = window.findChild<RadioList *>(); QVERIFY(list);
    auto &recording = list->getStreamRecorder();
    auto &menu = *window.getUi()->menuButton->menu();
    UpdateTestTime clock;
    UpdateChecker checker(settings, clock.input(server));
    UpdatePresenter presenter(window, menu, checker);
    auto *manual = menu.findChild<QAction *>("checkForUpdates");
    auto *automatic = menu.findChild<QAction *>("automaticUpdateChecks");
    QVERIFY(manual && automatic && automatic->isChecked());
    QCOMPARE(manual->text(), QStringLiteral("Check for updates…"));
    QCOMPARE(menu.actions().constFirst()->text(), QStringLiteral("Import Favorites…"));
    QSignalSpy done(&checker, &UpdateChecker::completed);
    window.show();
    const auto station = playbackStation("Active fixture", server.url("/audio"));
    playback.play(station); audio.confirmPlaying();
    recording.startRecording(server.url("/recording"), station.station, "mp3", dir.path());
    QTRY_VERIFY(server.client("/recording"));
    QVERIFY(TestHttpServer::respond(server.client("/recording"), "first"));
    QTRY_COMPARE(recording.bytesWritten(), 5);
    const auto generation = playback.generation();
    const auto volume = window.getUi()->horizontalVolumeSlider->value();
    const auto dialog = [&] { return window.findChild<QDialog *>("updateDialog"); };
    const auto visible = [&] { return dialog() && dialog()->isVisible(); };
    constexpr qint64 day = 86400000;

    window.showMinimized();
    checker.startAutomatic();
    QVERIFY(QMetaObject::invokeMethod(&checker, "checkAutomatic"));
    QTRY_COMPARE(done.size(), 1);
    QVERIFY(!visible() && window.isMinimized());
    window.showNormal();
    QTRY_VERIFY(visible());
    QVERIFY(!dialog()->isModal() && dialog()->testAttribute(Qt::WA_ShowWithoutActivating));
    QVERIFY(dialog()->findChild<QLabel *>("latestVersion")->text().endsWith("7.1.0"));
    QCOMPARE(dialog()->findChild<QLabel *>("message")->textFormat(), Qt::PlainText);
    dialog()->findChild<QPushButton *>("later")->click();
    QVERIFY(!visible());
    QVERIFY(settings.updatePreferences().skippedVersion.isEmpty());

    window.getUi()->minplr->click();
    auto &mini = list->miniPlayerWindow();
    QVERIFY(mini.isVisible() && !window.isVisible());
    clock.advance(day);
    QVERIFY(QMetaObject::invokeMethod(&checker, "checkAutomatic"));
    QTRY_COMPARE(done.size(), 2);
    QVERIFY(mini.isVisible() && !window.isVisible() && !visible());
    mini.getMui()->maxWindow->click();
    QTRY_VERIFY(visible());
    dialog()->findChild<QPushButton *>("skip")->click();
    QVERIFY(!visible());
    QCOMPARE(settings.updatePreferences().skippedVersion, QString("7.1.0"));

    clock.advance(day);
    QVERIFY(QMetaObject::invokeMethod(&checker, "checkAutomatic"));
    QTRY_COMPARE(done.size(), 3);
    QVERIFY(!visible());
    manual->trigger();
    QTRY_VERIFY(visible());
    QVERIFY(!dialog()->testAttribute(Qt::WA_ShowWithoutActivating));
    QVERIFY(dialog()->findChild<QPushButton *>("download")->isVisible());
    QCOMPARE(UpdateChecker::downloadUrl(), QUrl("https://sourceforge.net/projects/tunescape/files/"));
    QCOMPARE(window.findChildren<QDialog *>("updateDialog").size(), 1);
    dialog()->findChild<QPushButton *>("later")->click();

    // The same visibility transition is used by Hide to Tray even on hosts without a tray.
    window.hide();
    tag = "v7.1.1";
    clock.advance(day);
    QVERIFY(QMetaObject::invokeMethod(&checker, "checkAutomatic"));
    QTRY_COMPARE(done.size(), 5);
    QVERIFY(!visible() && !window.isVisible());
    window.show();
    QTRY_VERIFY(visible());
    QVERIFY(dialog()->findChild<QLabel *>("latestVersion")->text().endsWith("7.1.1"));
    automatic->trigger();
    QVERIFY(!automatic->isChecked() && !visible());
    QVERIFY(!settings.updatePreferences().automatic);

    status = "503 Unavailable";
    manual->trigger();
    QTRY_VERIFY(visible());
    QVERIFY(dialog()->findChild<QLabel *>("message")->text().contains("Unable to check"));
    QVERIFY(!dialog()->findChild<QPushButton *>("download")->isVisible());
    dialog()->findChild<QPushButton *>("later")->click();
    clock.advance(3000);
    status = "200 OK";
    tag = AppVersion::number();
    manual->trigger();
    QTRY_VERIFY(visible());
    QVERIFY(dialog()->findChild<QLabel *>("message")->text().contains("latest version"));
    QCOMPARE(playback.generation(), generation);
    QCOMPARE(playback.state(), PlaybackController::State::Playing);
    QCOMPARE(audio.attempts.size(), 1);
    QCOMPARE(recording.state(), StreamRecorder::State::Recording);
    QCOMPARE(window.getUi()->horizontalVolumeSlider->value(), volume);
    QCOMPARE(server.client("/recording")->write("more", 4), 4);
    QTRY_COMPARE(recording.bytesWritten(), 9);
}

void TuneScapeTests::testUpdateLayout_data() { testThemeScaling_data(); }

void TuneScapeTests::testUpdateLayout()
{
    QFETCH(qreal, scale);
    if (!qEnvironmentVariableIsSet("TUNESCAPE_UPDATE_SCALE_CHILD")) {
        QTemporaryDir dir; QVERIFY(dir.isValid());
        QProcess child;
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("TUNESCAPE_UPDATE_SCALE_CHILD", "1");
        env.insert("QT_SCALE_FACTOR", QString::number(scale));
        env.insert("QT_SCALE_FACTOR_ROUNDING_POLICY", "PassThrough");
        env.insert("QT_QPA_PLATFORM", "offscreen");
        child.setProcessEnvironment(env);
        const auto log = dir.filePath("update-scale.txt");
        child.start(QCoreApplication::applicationFilePath(), {QString("testUpdateLayout:") + QTest::currentDataTag(), "-o", log + ",txt"});
        QVERIFY(child.waitForStarted(5000));
        if (!child.waitForFinished(15000)) { child.kill(); child.waitForFinished(); QFAIL("Update scaling subprocess timeout"); }
        qInfo().noquote() << fileContents(log);
        QCOMPARE(child.exitStatus(), QProcess::NormalExit); QCOMPARE(child.exitCode(), 0);
        return;
    }
    AppearanceGuard appearance;
    QTemporaryDir dir; QVERIFY(dir.isValid());
    Theme theme(*qApp);
    QMainWindow window;
    QMenu menu(&window);
    AppConfig settings(dir.filePath("application.properties"));
    TestHttpServer server; QVERIFY(server.listen());
    server.onRequest = [&](QTcpSocket *, const QByteArray &path) { QVERIFY(server.respondJson(path, updateRelease("v8.0.0"))); };
    UpdateTestTime clock;
    UpdateChecker checker(settings, clock.input(server));
    UpdatePresenter presenter(window, menu, checker);
    window.show();
    menu.findChild<QAction *>("checkForUpdates")->trigger();
    QTRY_VERIFY(window.findChild<QDialog *>("updateDialog"));
    auto *dialog = window.findChild<QDialog *>("updateDialog");
    QVERIFY(dialog->isVisible());
    QCOMPARE(dialog->devicePixelRatioF(), scale);
    for (const auto type : themeTypes()) {
        QVERIFY(theme.applyTheme(type));
        dialog->adjustSize();
        QVERIFY(dialog->width() <= dialog->screen()->availableGeometry().width());
        QVERIFY(dialog->height() <= dialog->screen()->availableGeometry().height());
        for (const auto &name : {"download", "notes", "skip", "later"}) {
            auto *button = dialog->findChild<QPushButton *>(name);
            QVERIFY(button && button->isVisible());
            QVERIFY(button->width() >= button->fontMetrics().horizontalAdvance(button->text()));
            QVERIFY(dialog->rect().contains(button->geometry()));
        }
        QVERIFY(dialog->findChild<QLabel *>("message")->wordWrap());
    }
}

void TuneScapeTests::testThemeLoading_data()
{
    QTest::addColumn<int>("type"); QTest::addColumn<QString>("file");
    QTest::newRow("system") << int(Theme::Type::System) << QString("LightTheme.qss");
    QTest::newRow("dark") << int(Theme::Type::Dark) << QString("Combinear.qss");
    QTest::newRow("classic") << int(Theme::Type::Classic) << QString("Light.qss");
    QTest::newRow("cyberpunk") << int(Theme::Type::Cyberpunk) << QString("Cyberpunk.qss");
    QTest::newRow("nordic") << int(Theme::Type::Nordic) << QString("Nordic.qss");
    QTest::newRow("graphite") << int(Theme::Type::Graphite) << QString("Graphite.qss");
    QTest::newRow("ivory") << int(Theme::Type::Ivory) << QString("Ivory.qss");
    QTest::newRow("obsidian") << int(Theme::Type::Obsidian) << QString("Obsidian.qss");
}
void TuneScapeTests::testThemeLoading()
{
    QFETCH(int, type); QFETCH(QString, file);
    AppearanceGuard guard;
    QTest::failOnWarning(QRegularExpression(".*(?:stylesheet|style sheet).*", QRegularExpression::CaseInsensitiveOption));
    qApp->setStyleSheet({});
    const auto nativeStyleName = qApp->style()->objectName();
    const QByteArray nativeStyleClass = qApp->style()->metaObject()->className();
    Theme theme(*qApp); miniplayer mini;
    const auto expected = QString::fromUtf8(fileContents(":/src/theme/Controls.qss") + '\n' + fileContents(":/src/theme/" + file)).replace("\r\n", "\n");
    QVERIFY(expected.contains("QPushButton"));
    for (int i = 0; i < 3; ++i) {
        QVERIFY(theme.applyTheme(Theme::Type::Cyberpunk));
        QVERIFY(theme.applyTheme(Theme::Type(type)));
        QVERIFY(qApp->styleSheet().startsWith(expected + '\n'));
        QVERIFY(qApp->styleSheet().contains("QFrame#nowPlayingSidebar"));
        QVERIFY(!qApp->styleSheet().contains("@background"));
        QCOMPARE(theme.currentTheme(), Theme::Type(type));
        QVERIFY(mini.styleSheet().isEmpty());
        mini.ensurePolished(); mini.getMui()->play->ensurePolished();
    }
    qApp->setStyleSheet({});
    QCOMPARE(qApp->style()->objectName(), nativeStyleName);
    QCOMPARE(QByteArray(qApp->style()->metaObject()->className()), nativeStyleClass);
    QVERIFY(Theme::monochromeIcon(":/does-not-exist.png").isNull());
}

void TuneScapeTests::testThemeButtonStates_data()
{
    QTest::addColumn<int>("type"); QTest::addColumn<bool>("darkPalette");
    for (int type = 0; type < themeTypes().size(); ++type)
        for (bool dark : {false, true})
            QTest::newRow(qPrintable(QString::number(type) + (dark ? "-dark-palette" : "-light-palette"))) << type << dark;
}
void TuneScapeTests::testThemeButtonStates()
{
    QFETCH(int, type); QFETCH(bool, darkPalette);
    AppearanceGuard guard; qApp->setStyleSheet({}); qApp->setPalette(testPalette(darkPalette));
    Theme theme(*qApp); QVERIFY(theme.applyTheme(Theme::Type(type)));
    QPushButton push("Play"); QToolButton tool; tool.setText("Play");
    const QList<QStyle::State> states = {QStyle::State_Enabled | QStyle::State_Raised,
        QStyle::State_Enabled | QStyle::State_MouseOver, QStyle::State_Enabled | QStyle::State_Sunken,
        QStyle::State_Enabled | QStyle::State_On, QStyle::State_None,
        QStyle::State_Enabled | QStyle::State_HasFocus};
    QList<QColor> backgrounds;
    for (const auto state : states) {
        const auto a = buttonImage(push, state), b = buttonImage(tool, state);
        const auto background = a.pixelColor(8, 18);
        QCOMPARE(background, b.pixelColor(8, 18));
        backgrounds.append(background);
        if (state.testFlag(QStyle::State_Enabled)) {
            for (const auto &path : {":/images/img/red-save-32.png", ":/images/img/stoprecord.png"}) {
                const auto foreground = glyphColor(Theme::recordingIcon(path).pixmap({20,20}));
                QVERIFY2(contrast(foreground, background) >= 3.0, qPrintable(QString("Record %1 on %2").arg(foreground.name(), background.name())));
            }
        }
        const auto group = state.testFlag(QStyle::State_Enabled) ? QPalette::Active : QPalette::Disabled;
        const auto text = push.palette().color(group, QPalette::ButtonText);
        QVERIFY2(contrast(text, background) >= (state.testFlag(QStyle::State_Enabled) ? 4.5 : 2.0),
                 qPrintable(QString("Text %1 on %2, contrast %3").arg(text.name(), background.name()).arg(contrast(text, background))));
        push.setText({}); const auto empty = buttonImage(push, state); push.setText("Play");
        QVERIFY(a != empty); // Actual text pixels were drawn, not just a palette assertion.
    }
    QVERIFY(backgrounds[0] != backgrounds[1]); QVERIFY(backgrounds[0] != backgrounds[4]);
    if (type == int(Theme::Type::System)) QCOMPARE(backgrounds[0], testPalette(darkPalette).color(QPalette::Button));
    else if (type == int(Theme::Type::Dark)) QVERIFY(backgrounds[0].lightnessF() < 0.5);
    else if (type == int(Theme::Type::Classic)) QVERIFY(backgrounds[0].lightnessF() > 0.8);
    else if (type == int(Theme::Type::Cyberpunk)) { QVERIFY(backgrounds[0].red() > 200); QVERIFY(backgrounds[0].blue() < 100); }
    else QCOMPARE(backgrounds[0].lightnessF() > 0.8, type == int(Theme::Type::Ivory));
    const auto row = theme.playingRowColor();
    QVERIFY(contrast(row, row.lightnessF() < 0.5 ? QColor(Qt::white) : QColor(Qt::black)) >= 4.5);
    QMenu menu; menu.addAction("Menu"); menu.ensurePolished(); menu.adjustSize();
    const auto background = menu.grab().toImage().pixelColor(menu.width()/2, 2);
    const auto menuIcon = Theme::menuIcon(":/images/img/exit64.png");
    QVERIFY(contrast(glyphColor(menuIcon.pixmap({20,20})), background) >= 4.5);
}

void TuneScapeTests::testThemeCollectionPersistence()
{
    AppearanceGuard guard;
    QCOMPARE(themeTypes().size(), 8);
    QCOMPARE(int(Theme::Type::System), 0);
    QCOMPARE(int(Theme::Type::Dark), 1);
    QCOMPARE(int(Theme::Type::Classic), 2);
    QCOMPARE(int(Theme::Type::Cyberpunk), 3);
    const QStringList names = {"system", "dark", "classic", "cyberpunk", "nordic", "graphite", "ivory", "obsidian"};
    Theme theme(*qApp);
    for (int pass = 0; pass < 3; ++pass) {
        for (int i = 0; i < names.size(); ++i) {
            QVERIFY(theme.applyTheme(Theme::Type(i)));
            QSettings settings("application.properties", QSettings::IniFormat);
            QCOMPARE(settings.value("theme").toString(), names[i]);
            Theme reopened(*qApp);
            QCOMPARE(reopened.currentTheme(), Theme::Type(i));
        }
    }
    {
        QSettings settings("application.properties", QSettings::IniFormat);
        settings.setValue("theme", "future-or-corrupt");
    }
    Theme unknown(*qApp);
    QCOMPARE(unknown.currentTheme(), Theme::Type::System);
}

void TuneScapeTests::testThemeCollectionAppearance_data()
{
    QTest::addColumn<int>("type");
    QTest::addColumn<QColor>("background");
    QTest::addColumn<QColor>("surface");
    QTest::newRow("Nordic") << int(Theme::Type::Nordic) << QColor("#2e3440") << QColor("#3b4252");
    QTest::newRow("Graphite") << int(Theme::Type::Graphite) << QColor("#202020") << QColor("#303030");
    QTest::newRow("Ivory") << int(Theme::Type::Ivory) << QColor("#f2efe8") << QColor("#ffffff");
    QTest::newRow("Obsidian") << int(Theme::Type::Obsidian) << QColor("#141414") << QColor("#232323");
}

void TuneScapeTests::testThemeCollectionAppearance()
{
    QFETCH(int, type); QFETCH(QColor, background); QFETCH(QColor, surface);
    AppearanceGuard guard;
    QTest::failOnWarning(QRegularExpression(".*(?:stylesheet|style sheet|Unknown property|Could not create pixmap|Unable to open theme).*",
                                          QRegularExpression::CaseInsensitiveOption));
    Theme theme(*qApp);
    QVERIFY(theme.applyTheme(Theme::Type::Dark));
    TestHttpServer http; QVERIFY(http.listen()); serveCatalog(http);
    RadioBrowserApi api({http.url("/")}, 1500);
    ControlledAudio audio; PlaybackController playback(audio);
    MainWindow window(theme, nullptr, &api, &playback);
    window.show();
    auto *ui = window.getUi();
    auto *list = window.findChild<RadioList *>();
    auto *trackView = window.findChild<TrackView *>();
    QVERIFY(list && trackView);
    QSignalSpy catalogLoaded(list, &RadioList::catalogPlaylistLoaded);
    QTRY_VERIFY(std::any_of(catalogLoaded.cbegin(), catalogLoaded.cend(), [](const auto &args) {
        return args.first().template value<Stations>() == TOP;
    }));
    auto playing = playbackStation("Nordic Nights - Live", http.url("/live"));
    playing.country = "Norway"; playing.codec = "FLAC"; playing.bitrate = 320;
    auto selected = playbackStation("Studio Polska - Jazz", http.url("/second"));
    selected.country = "Poland"; selected.bitrate = 192;
    list->stationModel().setStations({playing, selected, playbackStation("Ambient Waves", http.url("/third"))});
    playback.play(playing); audio.confirmPlaying();
    QTRY_VERIFY(http.client("/live"));
    ui->tableView->setCurrentIndex(list->stationModel().index(1, 0));
    music_data::Track track;
    track.artist = "TuneScape Quartet"; track.title = QString::fromUtf8("Północny wieczór");
    track.album = "Quiet Sessions"; track.releaseDate = "2026";
    track.metadataState = music_data::Track::MetadataState::Matched;
    track.coverState = music_data::Track::CoverState::NoRelease;
    track.details["Length"] = "4:32";
    trackView->setTrack(track);
    QTest::qWait(50); // Settle the queued metadata/layout update before capturing baseline geometry.
    const auto size = window.size();
    const QList<QWidget *> widgets = {ui->playPause, ui->stop, ui->record, ui->volume, ui->previous, ui->next,
        ui->favorite, ui->tableView, ui->sidebar, ui->playerBar, ui->cover, ui->nowPlayingSidebar};
    QList<QRect> geometry;
    for (auto *widget : widgets) geometry.append(widget->geometry());
    const auto generation = playback.generation();
    for (int pass = 0; pass < 4; ++pass) {
        QVERIFY(theme.applyTheme(Theme::Type(type)));
        QCoreApplication::processEvents();
        QCOMPARE(window.size(), size);
        for (int i = 0; i < widgets.size(); ++i) {
            QVERIFY2(widgets[i]->geometry() == geometry[i], qPrintable(QString("%1: %2,%3 %4x%5 -> %6,%7 %8x%9")
                .arg(widgets[i]->objectName()).arg(geometry[i].x()).arg(geometry[i].y())
                .arg(geometry[i].width()).arg(geometry[i].height()).arg(widgets[i]->x()).arg(widgets[i]->y())
                .arg(widgets[i]->width()).arg(widgets[i]->height())));
        }
        QCOMPARE(audio.attempts.size(), 1);
        QCOMPARE(audio.stops, 0);
        QCOMPARE(playback.generation(), generation);
        QCOMPARE(playback.state(), PlaybackController::State::Playing);
    }
    QCOMPARE(ui->centralwidget->palette().color(QPalette::Window), background);
    auto *delegate = qobject_cast<CustomColorDelegate *>(ui->tableView->itemDelegate());
    QVERIFY(delegate);
    QCOMPARE(delegate->playingRow(), 0);
    QCOMPARE(ui->tableView->currentIndex().row(), 1);
    const auto text = ui->tableView->palette().color(QPalette::Text);
    const auto highlight = ui->tableView->palette().color(QPalette::Highlight);
    QVERIFY(theme.playingRowColor() != highlight);
    QVERIFY(contrast(text, theme.playingRowColor()) >= 4.5);
    QVERIFY(contrast(text, highlight) >= 4.5);
    QPushButton dialogButton("Dialog action"); dialogButton.ensurePolished();
    QCOMPARE(buttonImage(dialogButton, QStyle::State_Enabled).pixelColor(8, 18), surface);
    const auto record = glyphColor(ui->record->icon().pixmap({24, 24}));
    QVERIFY(record.red() > record.green() * 1.35 && record.red() > record.blue() * 1.35);
    const auto name = QString::fromLatin1(QTest::currentDataTag()).toLower();
    saveAppearance(window, name + "-main");
    QTimer::singleShot(0, &window, [&] {
        auto *menu = ui->tableView->findChild<QMenu *>();
        if (!menu) return;
        menu->setActiveAction(menu->actions().first());
        saveAppearance(*menu, name + "-context-menu");
        saveAppearance(window, name + "-main-context");
        menu->close();
    });
    list->showStationMenu(ui->tableView, ui->tableView->visualRect(list->stationModel().index(1, 0)).center());
    auto *menu = ui->themeButton->menu();
    QCOMPARE(menu->actions().size(), 8);
    QVERIFY(menu->actions()[type]->isChecked());
    menu->popup(ui->themeButton->mapToGlobal(QPoint(0, ui->themeButton->height())));
    QTRY_VERIFY(menu->isVisible());
    saveAppearance(*menu, name + "-theme-menu"); menu->close();
    IconLoader images;
    StationDetailsDialog details(playing, images, &window);
    details.show();
    QTRY_VERIFY(details.isVisible());
    const auto dialogBackground = details.grab().toImage().pixelColor(10, 10);
    QCOMPARE(dialogBackground, background);
    for (auto *label : details.findChildren<QLabel *>()) {
        if (!label->pixmap().isNull())
            QVERIFY(contrast(glyphColor(label->pixmap()), dialogBackground) >= 3.0);
        const auto ink = label->palette().color(QPalette::WindowText);
        QVERIFY2(contrast(ink, dialogBackground) >= 4.5, qPrintable(label->text()));
    }
    saveAppearance(details, name + "-station-details"); details.close();
    ui->minplr->click();
    auto &mini = list->miniPlayerWindow();
    QTRY_VERIFY(mini.isVisible());
    auto *pin = mini.getMui()->stayTop;
    QStyleOptionButton indicator; indicator.initFrom(pin);
    const auto rect = pin->style()->subElementRect(QStyle::SE_RadioButtonIndicator, &indicator, pin);
    QCOMPARE(rect.size(), QSize(13, 13));
    const auto center = rect.center() * pin->devicePixelRatioF();
    QCOMPARE(pin->grab().toImage().pixelColor(center), surface);
    saveAppearance(mini, name + "-miniplayer");
    pin->setChecked(true);
    QCOMPARE(pin->grab().toImage().pixelColor(center), theme.accentColor(Theme::Type(type)));
    saveAppearance(mini, name + "-miniplayer-pinned");
    pin->setChecked(false);
    mini.close();
    QCOMPARE(playback.state(), PlaybackController::State::Playing);
    playback.stop();
}

void TuneScapeTests::testThemeMissingFiles()
{
    AppearanceGuard guard; QTemporaryDir directory; QVERIFY(directory.isValid());
    QVERIFY(QFile::copy(":/src/theme/Controls.qss", directory.filePath("Controls.qss")));
    QVERIFY(QFile::copy(":/src/theme/Combinear.qss", directory.filePath("Combinear.qss")));
    QVERIFY(QFile::setPermissions(directory.filePath("Controls.qss"), QFile::ReadOwner | QFile::WriteOwner));
    QVERIFY(QFile::setPermissions(directory.filePath("Combinear.qss"), QFile::ReadOwner | QFile::WriteOwner));
    { QSettings settings("application.properties", QSettings::IniFormat); settings.setValue("theme", "dark"); }
    Theme theme(*qApp, nullptr, directory.path()); QCOMPARE(theme.currentTheme(), Theme::Type::Dark);
    const auto previous = qApp->styleSheet(); QSignalSpy changes(&theme, &Theme::themeChanged);
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression("Unable to open theme file:.*Light.qss.*"));
    QVERIFY(!theme.applyTheme(Theme::Type::Classic));
    QCOMPARE(qApp->styleSheet(), previous); QCOMPARE(theme.currentTheme(), Theme::Type::Dark); QCOMPARE(changes.size(), 0);
    QVERIFY(writeFixture(directory.filePath("Light.qss"), " \n\t"));
    QVERIFY(!theme.applyTheme(Theme::Type::Classic)); QCOMPARE(qApp->styleSheet(), previous);
    { QSettings settings("application.properties", QSettings::IniFormat); QCOMPARE(settings.value("theme").toString(), QString("dark")); }
    QVERIFY(QFile::remove(directory.filePath("Controls.qss")));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression("Unable to open theme file:.*Controls.qss.*"));
    QVERIFY(!theme.applyTheme(Theme::Type::Dark)); QCOMPARE(qApp->styleSheet(), previous);
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression("Unable to open theme file:.*Controls.qss.*"));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression("Unable to open theme file:.*Controls.qss.*"));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression("Unable to open theme file:.*LightTheme.qss.*"));
    Theme fallback(*qApp, nullptr, directory.path());
    QCOMPARE(fallback.currentTheme(), Theme::Type::System); QVERIFY(qApp->styleSheet().isEmpty());
}

void TuneScapeTests::testThemeWindowSynchronization()
{
    AppearanceGuard guard;
    QTest::failOnWarning(QRegularExpression(".*(?:stylesheet|style sheet).*", QRegularExpression::CaseInsensitiveOption));
    TestHttpServer http; QVERIFY(http.listen()); serveCatalog(http);
    RadioBrowserApi api({http.url("/")}, 1500); ControlledAudio audio; PlaybackController playback(audio);
    Theme theme(*qApp); MainWindow window(theme, nullptr, &api, &playback);
    auto *list = window.findChild<RadioList *>(); auto *tray = window.findChild<TrayIcon *>(); QVERIFY(list && tray);
    window.show(); playback.play(playbackStation("Theme session", http.url("/live"))); audio.confirmPlaying();
    QTRY_VERIFY(http.client("/live")); const auto generation = playback.generation();
    QTemporaryDir recordings; QVERIFY(recordings.isValid());
    auto &recorder = list->getStreamRecorder();
    recorder.startRecording(http.url("/theme-recording"), "Theme session", "MP3", recordings.path());
    QTRY_VERIFY(http.client("/theme-recording"));
    QVERIFY(http.respond(http.client("/theme-recording"), "audio"));
    QTRY_COMPARE(recorder.bytesWritten(), 5);
    const auto recordingPath = recorder.filePath();
    window.getUi()->minplr->click(); auto &mini = list->miniPlayerWindow();
    auto *menu = tray->getSystemTrayIcon()->contextMenu();
    QAction *pin = nullptr;
    for (auto *action : menu->actions()) if (action->isCheckable()) pin = action;
    QVERIFY(pin); pin->setChecked(true);
    QWidget *panel = nullptr;
    for (auto *widget : QApplication::topLevelWidgets()) if (widget->objectName() == "nowPlayingWindow") panel = widget;
    QVERIFY(panel);
    auto *panelFrame = panel->findChild<QWidget *>("nowPlayingPanel");
    auto *panelButton = panel->findChild<QPushButton *>(); QVERIFY(panelFrame && panelButton);
    qint64 recorded = 5;
    for (auto type : themeTypes()) {
        QVERIFY(theme.applyTheme(type)); QCoreApplication::processEvents();
        window.getUi()->playPause->ensurePolished(); mini.getMui()->play->ensurePolished();
        const auto accentInk = glyphColor(window.getUi()->playPause->icon().pixmap({20,20}));
        if (int(type) <= int(Theme::Type::Cyberpunk)) QCOMPARE(accentInk, QColor(Qt::white));
        else {
            const auto image = window.getUi()->playPause->grab().toImage();
            QVERIFY(contrast(accentInk, image.pixelColor(image.width()/2, 8)) >= 3.0);
        }
        QVERIFY(mini.isVisible()); QVERIFY(!window.isVisible());
        QCOMPARE(playback.generation(), generation); QCOMPARE(playback.state(), PlaybackController::State::Playing);
        QCOMPARE(audio.attempts.size(), 1); QCOMPARE(audio.stops, 0);
        QCOMPARE(recorder.state(), StreamRecorder::State::Recording);
        QCOMPARE(recorder.filePath(), recordingPath);
        QCOMPARE(http.client("/theme-recording")->write("more"), qint64(4));
        recorded += 4;
        QTRY_COMPARE(recorder.bytesWritten(), recorded);
        QTRY_VERIFY(panel->isVisible());
        QTRY_VERIFY(contrast(glyphColor(panelButton->icon().pixmap({18,18})), panelFrame->grab().toImage().pixelColor(12,12)) >= 4.5);
        saveAppearance(mini, "mini-" + QString::number(int(type)));
        saveAppearance(*panel, "panel-" + QString::number(int(type)));
    }
    mini.close(); QVERIFY(window.isVisible());
    auto *ui = window.getUi();
    QVERIFY(ui->nowPlayingSidebar->isVisible());
    ui->hideNowPlaying->click();
    QVERIFY(!ui->nowPlayingSidebar->isVisible());
    ui->showNowPlaying->click();
    QVERIFY(ui->nowPlayingSidebar->isVisible());
    QCOMPARE(playback.generation(), generation);
    QCOMPARE(playback.state(), PlaybackController::State::Playing);
    saveAppearance(window, "main-dark");
    pin->setChecked(false);
    recorder.stopRecording();
    QCOMPARE(recorder.state(), StreamRecorder::State::Idle);
    QCOMPARE(QFileInfo(recordingPath).size(), recorded);
    playback.stop(); QTRY_COMPARE(http.client("/live")->state(), QAbstractSocket::UnconnectedState);
}

void TuneScapeTests::testThemeIconsAndImages_data()
{
    QTest::addColumn<qreal>("dpr");
    for (qreal dpr : {1.0, 1.25, 1.5, 2.0}) QTest::newRow(qPrintable(QString::number(dpr))) << dpr;
}
void TuneScapeTests::testThemeIconsAndImages()
{
    QFETCH(qreal, dpr); AppearanceGuard guard;
    qApp->setStyleSheet({}); qApp->setPalette(testPalette(false)); Theme theme(*qApp);
    const auto icon = Theme::monochromeIcon(":/images/img/play30.png");
    const auto record = QIcon(":/images/img/red-save-32.png").pixmap({20,20}, dpr);
    for (auto type : themeTypes()) {
        QVERIFY(theme.applyTheme(type));
        const auto normal = icon.pixmap({20,20}, dpr), disabled = icon.pixmap({20,20}, dpr, QIcon::Disabled);
        QCOMPARE(glyphColor(icon.pixmap({20,20}, dpr, QIcon::Active)), glyphColor(normal));
        QCOMPARE(normal.size(), QSize(20,20) * dpr); QCOMPARE(normal.devicePixelRatioF(), dpr);
        QCOMPARE(normal.deviceIndependentSize(), QSizeF(20,20));
        const auto foreground = glyphColor(normal), faded = glyphColor(disabled);
        QVERIFY(foreground.alpha() > 240); QVERIFY(faded.alpha() > 0);
        QVERIFY(faded != foreground);
        if (type == Theme::Type::Dark) QCOMPARE(foreground, QColor(Qt::white));
        else if (type == Theme::Type::System) QCOMPARE(foreground, testPalette(false).color(QPalette::ButtonText));
        else if (type == Theme::Type::Classic || type == Theme::Type::Cyberpunk) QCOMPARE(foreground, QColor("#080a0f"));
        else QCOMPARE(foreground, qApp->property("tunescape.panelIconColor").value<QColor>());
        QCOMPARE(QIcon(":/images/img/red-save-32.png").pixmap({20,20}, dpr).toImage(), record.toImage());
    }
    QMainWindow window; Ui::MainWindow ui; ui.setupUi(&window); miniplayer mini;
    ControlledAudio audio; PlaybackController playback(audio); PlayerUIController controls;
    controls.initialize(&ui, &mini, playback);
    QPixmap image(QSize(120,60) * dpr); image.setDevicePixelRatio(dpr); image.fill(Qt::red);
    controls.setStationImage(image);
    for (auto *label : {ui.infoLabel, ui.radioIcon, mini.getMui()->radioImage}) {
        QVERIFY(!label->hasScaledContents());
        const auto displayed = label->pixmap();
        // QLabel can retain the source DPR or provide a pixmap for its screen (Qt version dependent).
        QVERIFY(displayed.deviceIndependentSize().height() > 0);
        QVERIFY(qAbs(displayed.width() / double(displayed.height()) - 2.0) < 0.03);
        QVERIFY(displayed.deviceIndependentSize().width() <= 120);
    }
    QVERIFY(!fileContents(":/images/img/checkmark.svg").isEmpty());
}

void TuneScapeTests::testThemeScaling_data()
{
    QTest::addColumn<qreal>("scale");
    for (qreal scale : {1.0,1.25,1.5,2.0}) QTest::newRow(qPrintable(QString::number(scale))) << scale;
}
void TuneScapeTests::testThemeScaling()
{
    QFETCH(qreal, scale);
    if (!qEnvironmentVariableIsSet("TUNESCAPE_SCALE_CHILD")) {
        QTemporaryDir logs; QVERIFY(logs.isValid()); const auto log = logs.filePath("scale.txt");
        QProcess child; auto env = QProcessEnvironment::systemEnvironment();
        env.insert("TUNESCAPE_SCALE_CHILD", "1"); env.insert("QT_SCALE_FACTOR", QString::number(scale));
        env.insert("QT_SCALE_FACTOR_ROUNDING_POLICY", "PassThrough"); env.insert("QT_QPA_PLATFORM", "offscreen");
        child.setProcessEnvironment(env);
        child.start(QCoreApplication::applicationFilePath(), {QString("testThemeScaling:") + QTest::currentDataTag(), "-o", log + ",txt"});
        QVERIFY(child.waitForStarted(5000));
        if (!child.waitForFinished(15000)) { child.kill(); child.waitForFinished(); QFAIL("Scaling subprocess timeout"); }
        qInfo().noquote() << fileContents(log); QCOMPARE(child.exitStatus(), QProcess::NormalExit); QCOMPARE(child.exitCode(), 0);
        return;
    }
    AppearanceGuard guard; Theme theme(*qApp);
    TestHttpServer http; QVERIFY(http.listen()); serveCatalog(http); RadioBrowserApi api({http.url("/")},1500);
    ControlledAudio audio; PlaybackController playback(audio); MainWindow window(theme,nullptr,&api,&playback);
    window.show(); auto *list=window.findChild<RadioList *>(); QVERIFY(list);
    auto &mini=list->miniPlayerWindow(); window.getUi()->minplr->click();
    QCoreApplication::processEvents();
    QCOMPARE(mini.devicePixelRatioF(),scale);
    QCOMPARE(window.getUi()->playPause->size(), QSize(62, 62));
    QCOMPARE(mini.getMui()->play->size(),QSize(60,60)); QCOMPARE(mini.getMui()->maxWindow->size(),QSize(40,40));
    for (auto *button : {window.getUi()->stop,window.getUi()->record,window.getUi()->volume,mini.getMui()->play}) {
        QVERIFY(button->width() >= button->iconSize().width()+8); QVERIFY(button->height() >= button->iconSize().height()+8);
    }
    const auto snapshot=mini.grab(); QCOMPARE(snapshot.size(),mini.size()*scale);
    saveAppearance(mini,"scale-"+QString::number(scale));
    QCOMPARE(playback.state(),PlaybackController::State::Idle); QCOMPARE(audio.attempts.size(),0);

    QSize menuSize;
    for (auto type : themeTypes()) {
        QVERIFY(theme.applyTheme(type));
        QMenu menu;
        auto *action = menu.addAction(Theme::menuIcon(":/images/img/play30.png"), "Play");
        auto *disabled = menu.addAction(QStringLiteral("Open homepage"));
        disabled->setEnabled(false);
        const auto edge = window.screen()->availableGeometry();
        menu.popup(edge.bottomRight());
        QTRY_VERIFY(menu.isVisible());
        QVERIFY(edge.contains(menu.geometry()));
        QVERIFY(menu.width() >= 240);
        QCOMPARE(menu.style()->pixelMetric(QStyle::PM_SmallIconSize, nullptr, &menu), 18);
        const int height = menu.actionGeometry(action).height();
        QVERIFY2(height >= 34 && height <= 38, qPrintable(QString::number(height)));
        QCOMPARE(menu.actionGeometry(disabled).height(), height);
        if (menuSize.isValid())
            QCOMPARE(menu.size(), menuSize);
        menuSize = menu.size();
        menu.close();
        action->setText(QStringLiteral("A long translated station action that must remain fully readable"));
        menu.adjustSize();
        QVERIFY(menu.sizeHint().width() > menuSize.width());
        QVERIFY(menu.actionGeometry(action).width() > menu.fontMetrics().horizontalAdvance(action->text()));
    }
}

void TuneScapeTests::testStationMenuAppearance()
{
    AppearanceGuard guard;
    Theme theme(*qApp);
    QMainWindow window;
    Ui::MainWindow ui;
    ui.setupUi(&window);
    TestHttpServer http;
    QVERIFY(http.listen());
    serveCatalog(http);
    RadioBrowserApi catalog({http.url("/")}, 1500);
    FavoriteManager favorites;
    ControlledAudio audio;
    PlaybackController playback(audio);
    RadioList list(&ui, &favorites, &catalog, &playback);
    list.stationModel().setStations({playbackStation("Menu fixture", http.url("/live"))});
    window.show();
    const auto point = ui.tableView->visualRect(list.stationModel().index(0, 0)).center();
    for (auto type : themeTypes()) {
        QVERIFY(theme.applyTheme(type));
        QStringList labels;
        int separators = 0;
        bool iconContrast = true;
        bool homepageDisabled = false;
        QTimer::singleShot(0, &window, [&] {
            auto *menu = ui.tableView->findChild<QMenu *>();
            if (!menu)
                return;
            for (auto *action : menu->actions()) {
                if (action->isSeparator()) {
                    ++separators;
                    continue;
                }
                labels << action->text();
                const auto row = menu->actionGeometry(action);
                const auto ink = glyphColor(action->icon().pixmap({18, 18}));
                const auto background = [&] {
                    const auto image = menu->grab().toImage();
                    return image.pixelColor(QPoint(row.right() - 8, row.center().y()) * image.devicePixelRatio());
                };
                menu->setActiveAction(nullptr);
                iconContrast &= ink.isValid() && ink.alpha() > 0 && contrast(ink, background()) >= 4.5;
                if (action->isEnabled()) {
                    menu->setActiveAction(action);
                    iconContrast &= contrast(ink, background()) >= 4.5;
                }
                if (action->text() == "Open homepage")
                    homepageDisabled = !action->isEnabled();
            }
            menu->close();
        });
        list.showStationMenu(ui.tableView, point);
        QCOMPARE(labels, (QStringList{"Play", "Add to favorites", "Station details", "Open homepage"}));
        QCOMPARE(separators, 1);
        QVERIFY(iconContrast);
        QVERIFY(homepageDisabled);
    }
}

void TuneScapeTests::testNowPlayingResolution_data()
{
    QTest::addColumn<QString>("scenario");
    for (const auto *scenario : {"matched", "no-recording", "ambiguous-recording", "no-album", "cover-404", "cover-500",
                                "empty-cover", "back-only", "same-album-group", "ambiguous-releases", "truncated-releases", "metadata-500"})
        QTest::newRow(scenario) << QString(scenario);
}

void TuneScapeTests::testNowPlayingResolution()
{
    QFETCH(QString, scenario); AppearanceGuard guard;
    TestHttpServer http; QVERIFY(http.listen()); auto resolver = metadataResolver(http);
    QMainWindow window; Ui::MainWindow ui; ui.setupUi(&window); IconLoader images; TrackView view(&ui, nullptr, &images);
    connect(resolver.get(), &music_data::ResolverService::trackReady, &view, &TrackView::setTrack);
    connect(resolver.get(), &music_data::ResolverService::cleared, &view, &TrackView::clear);
    music_data::Track latest;
    connect(resolver.get(), &music_data::ResolverService::trackReady, this, [&](const auto &track) { latest = track; });
    const QString groupId = "00000000-0000-0000-0000-000000000010";
    auto lookup = recording("One"); lookup["length"] = 185000; lookup["disambiguation"] = "Studio <version>";
    auto release = lookup["releases"].toArray().first().toObject(); release["country"] = "PL"; release["status"] = "Official";
    lookup["releases"] = QJsonArray{release};
    if (scenario == "no-album") lookup["releases"] = QJsonArray{};
    if (scenario == "same-album-group" || scenario == "ambiguous-releases") {
        const QJsonObject group{{"id", groupId}, {"title", "Album"}};
        release["release-group"] = group;
        auto other = release; other["id"] = "00000000-0000-0000-0000-000000000011"; other["date"] = "1999";
        if (scenario == "ambiguous-releases") other["release-group"] = QJsonObject{{"id", ArtistId}, {"title", "Other album"}};
        lookup["releases"] = QJsonArray{release, other};
    }
    if (scenario == "truncated-releases") lookup["release-count"] = 2;
    int lookups = 0, covers = 0;
    QByteArray coverPath;
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        const auto path = QUrl::fromEncoded(target).path(); QJsonObject result; QByteArray status = "200 OK";
        if (path == "/mb/recording") {
            auto alternative = recording("One"); alternative["id"] = "00000000-0000-0000-0000-000000000012";
            const auto recordings = scenario == "no-recording" ? QJsonArray{} : scenario == "ambiguous-recording"
                ? QJsonArray{recording("One"), alternative} : QJsonArray{recording("One")};
            result = {{"recordings", recordings}};
            if (scenario == "metadata-500") status = "500 Failure";
        } else if (path.startsWith("/mb/recording/")) { ++lookups; result = lookup; }
        else if (path.startsWith("/cover/") || path.startsWith("/release-group/")) {
            ++covers; coverPath = path.toUtf8();
            if (scenario == "cover-404") status = "404 Missing";
            if (scenario == "cover-500") status = "500 Failure";
            result = {{"images", scenario == "empty-cover" ? QJsonArray{} : QJsonArray{QJsonObject{
                {"front", scenario != "back-only"}, {"image", http.url("/image.png").toString()}}}}};
        } else if (path == "/image.png") {
            const auto bytes = imageFixture({320,160},Qt::blue); http.respond(socket,bytes,bytes.size(),status,"image/png"); socket->disconnectFromHost(); return;
        } else if (path.startsWith("/mb/artist/")) {
            result = {{"relations", QJsonArray{QJsonObject{{"type", "official homepage"}, {"url", QJsonObject{{"resource", "https://source.example/artist"}}}}}}};
        } else return;
        const auto bytes = jsonBytes(result); http.respond(socket,bytes,bytes.size(),status,"application/json"); socket->disconnectFromHost();
    };
    resolver->resolveTrack("Artist - One");
    using Metadata = music_data::Track::MetadataState; using Cover = music_data::Track::CoverState;
    if (scenario == "no-recording" || scenario == "ambiguous-recording" || scenario == "metadata-500") {
        const auto expected = scenario == "no-recording" ? Metadata::NoResults : scenario == "metadata-500" ? Metadata::RequestError : Metadata::Ambiguous;
        QTRY_VERIFY(latest.metadataState == expected);
        QVERIFY(latest.album.isEmpty()); QVERIFY(latest.coverUrl.isEmpty()); QCOMPARE(lookups,0); QCOMPARE(covers,0);
        QVERIFY(!ui.description->toPlainText().isEmpty());
    } else {
        QTRY_VERIFY(latest.metadataState == Metadata::Matched);
        QCOMPARE(ui.title->text(),QString("One")); QCOMPARE(ui.artist->text(),QString("Artist"));
        QCOMPARE(latest.details.value("Length"),QString("3:05"));
        QVERIFY(ui.description->toPlainText().contains("Studio <version>")); QVERIFY(!ui.description->toHtml().contains("<version>"));
        QVERIFY(ui.linksBrowser->toHtml().contains("musicbrainz.org/recording/"));
        if (scenario == "no-album" || scenario == "ambiguous-releases" || scenario == "truncated-releases") {
            const auto expected = scenario == "no-album" ? Cover::NoRelease : Cover::AmbiguousRelease;
            QTRY_VERIFY(latest.coverState == expected); QVERIFY(latest.album.isEmpty()); QCOMPARE(covers,0);
        } else {
            const auto expected = scenario == "cover-500" ? Cover::RequestError :
                (scenario == "cover-404" || scenario == "empty-cover" || scenario == "back-only") ? Cover::Unavailable : Cover::Available;
            QTRY_VERIFY(latest.coverState == expected); QCOMPARE(latest.album,QString("Album")); QCOMPARE(ui.album->text(),latest.album);
            if (expected == Cover::Available) {
                QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue)); QVERIFY(!ui.cover->hasScaledContents());
            } else { QVERIFY(latest.coverUrl.isEmpty()); QCOMPARE(http.requestCount("/image.png"),0); }
            if (scenario == "cover-404" || scenario == "cover-500") QCOMPARE(latest.coverHttpStatus,scenario == "cover-404" ? 404 : 500);
            if (scenario == "same-album-group") {
                QCOMPARE(coverPath,QString("/release-group/"+groupId).toUtf8());
                QCOMPARE(latest.releaseGroupId,groupId); QVERIFY(latest.releaseId.isEmpty()); QVERIFY(latest.releaseDate.isEmpty());
                QVERIFY(ui.description->toPlainText().contains("exact edition is unknown"));
            } else {
                QCOMPARE(latest.releaseId,ReleaseId); QCOMPARE(latest.releaseDate,QString("2024"));
                QVERIFY(ui.description->toPlainText().contains("Release country"));
            }
        }
    }
    resolver->cancel(); QVERIFY(ui.title->text().isEmpty()); QVERIFY(ui.linksBrowser->toPlainText().isEmpty());
    QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testNowPlayingIndependentEnrichment()
{
    AppearanceGuard guard; TestHttpServer http; QVERIFY(http.listen()); auto resolver=metadataResolver(http);
    QMainWindow window; Ui::MainWindow ui; ui.setupUi(&window); IconLoader images; TrackView view(&ui,nullptr,&images);
    connect(resolver.get(),&music_data::ResolverService::trackReady,&view,&TrackView::setTrack);
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target) {
        const auto path=QUrl::fromEncoded(target).path(); QJsonObject json;
        if(path=="/mb/recording") json={{"recordings",QJsonArray{recording("One")}}};
        else if(path.startsWith("/mb/recording/")) json=recording("One");
        else if(path.startsWith("/cover/")) json={{"images",QJsonArray{QJsonObject{{"front",true},{"image",http.url("/pending.png").toString()}}}}};
        else return; // Hold image and external-links responses independently.
        const auto bytes=jsonBytes(json); http.respond(socket,bytes,bytes.size(),"200 OK","application/json"); socket->disconnectFromHost();
    };
    resolver->resolveTrack("Artist - One");
    QTRY_VERIFY(http.client("/pending.png")); QCOMPARE(ui.album->text(),QString("Album"));
    const auto artistPath="/mb/artist/"+ArtistId;
    const auto artistTarget=music_data::JsonRequestQueue::withQuery(http.url(artistPath),{{"inc","url-rels"},{"fmt","json"}}).toEncoded(QUrl::RemoveScheme|QUrl::RemoveAuthority);
    QTRY_VERIFY(http.client(artistTarget));
    QVERIFY(http.respondJson(artistTarget,"{\"relations\":[]}"));
    QCoreApplication::processEvents();
    QCOMPARE(http.requestCount("/pending.png"),1); QCOMPARE(http.client("/pending.png")->state(),QAbstractSocket::ConnectedState);
    QVERIFY(http.respondImage("/pending.png",imageFixture({320,160},Qt::blue)));
    QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue));
    QVERIFY(qAbs(ui.cover->pixmap().width()/double(ui.cover->pixmap().height())-2.0)<0.03);
}

void TuneScapeTests::testNowPlayingSessionAndCoverRace()
{
    AppearanceGuard guard; TestHttpServer http; QVERIFY(http.listen());
    const QString secondId="00000000-0000-0000-0000-000000000020", secondRelease="00000000-0000-0000-0000-000000000021";
    auto second=recording("Two"); second["id"]=secondId; second["releases"]=QJsonArray{QJsonObject{{"id",secondRelease},{"title","Second album"}}};
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target) {
        const auto url=QUrl::fromEncoded(target); const auto path=url.path(); QJsonObject json;
        if(path.startsWith("/json/")) { http.respond(socket,"[]",2,"200 OK","application/json"); socket->disconnectFromHost(); return; }
        if(path=="/mb/recording") json={{"recordings",QJsonArray{QUrlQuery(url).queryItemValue("query").contains("Two")?second:recording("One")}}};
        else if(path=="/mb/recording/"+RecordingId) json=recording("One");
        else if(path=="/mb/recording/"+secondId) json=second;
        else if(path.startsWith("/cover/")) json={{"images",QJsonArray{QJsonObject{{"front",true},{"image",http.url(path.endsWith(secondRelease)?"/new.png":"/old.png").toString()}}}}};
        else if(path.startsWith("/mb/artist/")) json={};
        else return;
        const auto bytes=jsonBytes(json); http.respond(socket,bytes,bytes.size(),"200 OK","application/json"); socket->disconnectFromHost();
    };
    RadioBrowserApi api({http.url("/")},1500); FavoriteManager favorites; ControlledAudio audio; PlaybackController playback(audio);
    QMainWindow window; Ui::MainWindow ui; ui.setupUi(&window); RadioList list(&ui,&favorites,&api,&playback); list.setMainWindow(&window);
    auto resolver=metadataResolver(http); TrackView view(&ui,nullptr,&list.stationImages());
    connect(&list,&RadioList::trackTitleReceived,resolver.get(),&music_data::ResolverService::resolveTrack);
    connect(&playback,&PlaybackController::sessionChanged,resolver.get(),&music_data::ResolverService::cancel);
    connect(resolver.get(),&music_data::ResolverService::cleared,&view,&TrackView::clear);
    connect(resolver.get(),&music_data::ResolverService::trackReady,&view,&TrackView::setTrack);
    auto *mb=resolver->findChild<music_data::MusicBrainzClient *>(); auto *caa=resolver->findChild<music_data::CoverArtClient *>();
    QSignalSpy searches(mb,&music_data::MusicBrainzClient::searchFinished);
    window.show(); ui.minplr->click();
    playback.play(playbackStation("Local",http.url("/live"))); audio.confirmPlaying(); QTRY_VERIFY(http.client("/live"));
    QVERIFY(respondIcy(http.client("/live"),"StreamTitle='Artist - One';")); QTRY_VERIFY(http.client("/old.png"));
    const auto placeholder = ui.cover->pixmap().toImage();
    const QPointer<QTcpSocket> oldImage=http.client("/old.png"); const auto oldToken=searches.first().at(0).toULongLong();
    const auto next=icyBlock("StreamTitle='Artist - Two';"); QCOMPARE(http.client("/live")->write(next),next.size());
    QTRY_COMPARE(ui.title->text(),QString("Two")); QTRY_VERIFY(!oldImage || oldImage->state()==QAbstractSocket::UnconnectedState);
    QTRY_VERIFY(http.client("/new.png"));
    QCOMPARE(ui.cover->pixmap().toImage(), placeholder);
    QVERIFY(http.respondImage("/new.png",imageFixture({240,120},Qt::blue)));
    QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue)); QCOMPARE(ui.album->text(),QString("Second album"));
    emit caa->coverFinished(oldToken,{{"images",QJsonArray{QJsonObject{{"image",http.url("/wrong.png").toString()}}}}});
    QCOMPARE(ui.cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue)); QCOMPARE(http.requestCount("/wrong.png"),0);
    QVERIFY(!window.isVisible()); QVERIFY(list.miniPlayerWindow().isVisible());
    QCOMPARE(list.miniPlayerWindow().getMui()->radioText->text(),QString("Artist - Two"));
    ui.stop->click(); QVERIFY(ui.title->text().isEmpty()); QVERIFY(ui.album->text().isEmpty()); QVERIFY(ui.linksBrowser->toPlainText().isEmpty());
    QVERIFY(ui.description->toPlainText().contains("Start playback"));
    emit caa->coverFinished(oldToken,{{"images",QJsonArray{QJsonObject{{"image",http.url("/wrong.png").toString()}}}}});
    QVERIFY(ui.title->text().isEmpty()); QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testNowPlayingImageFailures_data()
{
    QTest::addColumn<QString>("scenario");
    for(const auto *scenario:{"valid","404","invalid-image","timeout"}) QTest::newRow(scenario)<<QString(scenario);
}
void TuneScapeTests::testNowPlayingImageFailures()
{
    QFETCH(QString,scenario); AppearanceGuard guard; TestHttpServer http; QVERIFY(http.listen());
    IconLoader images(nullptr,16*1024*1024,scenario=="timeout"?150:3000); QMainWindow window; Ui::MainWindow ui; ui.setupUi(&window); TrackView view(&ui,nullptr,&images);
    window.show();
    ui.cover->setFixedSize(220, 220);
    QTRY_COMPARE(ui.cover->pixmap().deviceIndependentSize().toSize(), QSize(220, 220));
    const auto placeholder = ui.cover->pixmap().toImage();
    const auto original = QPixmap(":/images/img/cover.png");
    QVERIFY(!original.isNull());
    QCOMPARE(placeholder, original.scaled(placeholder.size(), Qt::KeepAspectRatio, Qt::SmoothTransformation).toImage());
    music_data::Track track; track.title="Title <plain>"; track.artist="Artist"; track.album="Album"; track.releaseDate="2024-01-01";
    track.metadataState=music_data::Track::MetadataState::Matched; track.coverState=music_data::Track::CoverState::Available; track.coverUrl=http.url("/cover.png").toString();
    view.setTrack(track); QTRY_VERIFY(http.client("/cover.png"));
    QCOMPARE(ui.cover->pixmap().toImage(), placeholder);
    if(scenario=="valid") QVERIFY(http.respondImage("/cover.png",imageFixture({400,200},Qt::blue)));
    else if(scenario=="404") QVERIFY(http.respondImage("/cover.png","missing","404 Missing"));
    else if(scenario=="invalid-image") QVERIFY(http.respondImage("/cover.png","invalid PNG"));
    if (scenario == "valid") {
        QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0,0), QColor(Qt::blue));
        QCOMPARE(ui.cover->pixmap().deviceIndependentSize().toSize(), QSize(220, 110));
        ui.cover->setFixedSize(170, 170);
        QTRY_COMPARE(ui.cover->pixmap().deviceIndependentSize().toSize(), QSize(170, 85));
        track.title = "A different track";
        track.coverUrl = http.url("/different.png").toString();
        view.setTrack(track);
        QTRY_VERIFY(http.client("/different.png"));
        QCOMPARE(ui.cover->pixmap().deviceIndependentSize().toSize(), QSize(170, 170));
        QCOMPARE(ui.cover->pixmap().toImage(),
                 original.scaled(ui.cover->pixmap().size(), Qt::KeepAspectRatio, Qt::SmoothTransformation).toImage());
    } else {
        QTRY_VERIFY(ui.description->toPlainText().contains("could not be downloaded or decoded"));
        QCOMPARE(ui.cover->pixmap().toImage(), placeholder);
    }
    QCOMPARE(ui.title->text(),track.title); QCOMPARE(ui.title->textFormat(),Qt::PlainText); QCOMPARE(ui.album->text(),track.album); QCOMPARE(ui.year->text(),track.releaseDate);
    QCOMPARE(http.requestCount("/cover.png"),1); view.clear(); QVERIFY(ui.title->text().isEmpty());
    QCOMPARE(ui.cover->pixmap().deviceIndependentSize().toSize(), ui.cover->size());
}

void TuneScapeTests::testTrackNotifications_data()
{
    QTest::addColumn<QString>("mode");
    for(const auto *mode:{"visible","minimized","hidden","tray","mini","no-host","disabled","stopped"}) QTest::newRow(mode)<<QString(mode);
}
void TuneScapeTests::testTrackNotifications()
{
    QFETCH(QString,mode); AppearanceGuard guard;
    QVERIFY(writeFixture("application.properties",mode=="disabled"?"notifications=false\n":"notifications=true\n"));
    TestHttpServer http; QVERIFY(http.listen()); serveCatalog(http); RadioBrowserApi api({http.url("/")},1500);
    FavoriteManager favorites; ControlledAudio audio; PlaybackController playback(audio);
    QMainWindow window; Ui::MainWindow ui; ui.setupUi(&window); RadioList list(&ui,&favorites,&api,&playback); list.setMainWindow(&window);
    QStringList sent; const bool host=mode!="no-host";
    TrayIcon tray(&ui,window,[&]{return host;},[&](const QString &title,const QString &message,const QIcon &icon,int timeout){
        QCOMPARE(title,QString("Currently playing")); QVERIFY(!icon.isNull()); QCOMPARE(timeout,5000); sent.append(message);
    }); tray.setRadioList(&list); QCOMPARE(tray.getIsNotificationEnable(),mode!="disabled");
    QSignalSpy requested(&tray,&TrayIcon::notificationRequested); QSignalSpy titles(&list,&RadioList::trackTitleReceived);
    window.show();
    if(mode=="minimized") window.showMinimized();
    else if(mode=="tray") ui.tryIcon->click();
    else if(mode=="mini") ui.minplr->click();
    else if(mode!="visible") window.hide();
    if(mode=="stopped") { emit list.trackTitleReceived("Late title"); QCOMPARE(sent.size(),0); return; }
    const bool shouldNotify=mode=="hidden"||mode=="tray"||mode=="mini";
    playback.play(playbackStation("Station A",http.url("/a"))); audio.confirmPlaying(); QTRY_VERIFY(http.client("/a"));
    QVERIFY(respondIcy(http.client("/a"),"StreamTitle='Artist - One';")); QTRY_COMPARE(titles.size(),1);
    QCOMPARE(sent.size(),shouldNotify?1:0);
    const auto blocks=icyBlock("StreamTitle='Artist - One';").repeated(2)+icyBlock("StreamTitle='Artist - Two';");
    QCOMPARE(http.client("/a")->write(blocks),blocks.size()); QTRY_COMPARE(titles.size(),2); QCOMPARE(sent.size(),shouldNotify?2:0);
    playback.play(playbackStation("Station B",http.url("/b"))); audio.confirmPlaying(); QTRY_VERIFY(http.client("/b"));
    QVERIFY(respondIcy(http.client("/b"),"StreamTitle='Artist - One';")); QTRY_COMPARE(titles.size(),3);
    QCOMPARE(sent.size(),shouldNotify?3:0); QCOMPARE(requested.size(),sent.size());
    if(shouldNotify) QVERIFY(tray.getSystemTrayIcon()->isVisible());
    if(!host) QVERIFY(!tray.getSystemTrayIcon()->isVisible());
    playback.stop(); emit list.trackTitleReceived("Late title"); QCOMPARE(requested.size(),sent.size()); QCOMPARE(sent.size(),shouldNotify?3:0);
    QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testBottomBarScaling_data()
{
    QTest::addColumn<qreal>("scale");
    for(qreal scale:{1.0,1.25,1.5,2.0}) QTest::newRow(qPrintable(QString::number(scale)))<<scale;
}
void TuneScapeTests::testBottomBarScaling()
{
    QFETCH(qreal,scale);
    if(!qEnvironmentVariableIsSet("TUNESCAPE_BAR_CHILD")) {
        QTemporaryDir logs; QVERIFY(logs.isValid()); const auto log=logs.filePath("bar.txt"); QProcess child;
        auto env=QProcessEnvironment::systemEnvironment(); env.insert("TUNESCAPE_BAR_CHILD","1"); env.insert("QT_SCALE_FACTOR",QString::number(scale));
        env.insert("QT_SCALE_FACTOR_ROUNDING_POLICY","PassThrough"); env.insert("QT_QPA_PLATFORM","offscreen"); child.setProcessEnvironment(env);
        child.start(QCoreApplication::applicationFilePath(),{QString("testBottomBarScaling:")+QTest::currentDataTag(),"-o",log+",txt"});
        QVERIFY(child.waitForStarted(5000)); if(!child.waitForFinished(25000)){child.kill();child.waitForFinished();QFAIL("Bottom bar subprocess timeout");}
        qInfo().noquote()<<fileContents(log); QCOMPARE(child.exitStatus(),QProcess::NormalExit); QCOMPARE(child.exitCode(),0); return;
    }
    AppearanceGuard guard; Theme theme(*qApp); TestHttpServer http; QVERIFY(http.listen());
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target) {
        if(target.startsWith("/json/")) { http.respond(socket,"[]",2,"200 OK","application/json"); socket->disconnectFromHost(); }
        else if(target=="/art.png") { const auto bytes=imageFixture({240,240},Qt::blue); http.respond(socket,bytes,bytes.size(),"200 OK","image/png"); socket->disconnectFromHost(); }
    };
    RadioBrowserApi api({http.url("/")},1500); ControlledAudio audio; PlaybackController playback(audio); MainWindow window(theme,nullptr,&api,&playback);
    auto *ui=window.getUi(); auto *view=window.findChild<TrackView *>(); QVERIFY(view);
    QCOMPARE(AppVersion::number(), QStringLiteral("7.0.0"));
    QCOMPARE(ui->brandVersion->text(), AppVersion::number());
    const auto *about = window.findChild<QLabel *>("aboutTuneScape");
    QVERIFY(about && about->text().contains("TuneScape 7.0.0"));
    music_data::Track track;
    track.title = "An unusually long track title that wraps in the Now Playing panel";
    track.artist = "An unusually long artist name with several words";
    track.album = "Album";
    track.releaseDate = "2024";
    track.metadataState=music_data::Track::MetadataState::Matched; track.coverState=music_data::Track::CoverState::Available; track.details["Length"]="3:05";
    track.coverUrl=http.url("/art.png").toString(); track.details["Release country"]="PL"; track.details["Release status"]="Official";
    track.links["MusicBrainz"].append(QUrl("https://musicbrainz.org/recording/"+RecordingId));
    const QList<QAbstractButton *> buttons = {ui->stop, ui->playPause, ui->favorite,
                                              ui->record, ui->volume, ui->previous, ui->next};
    window.show();
    const auto available = window.screen()->availableGeometry().size() - QSize(32, 72);
    QCOMPARE(window.size(), QSize(1180, 740).boundedTo(available).expandedTo(window.minimumSizeHint()));
    ui->recordLabel->setText("Recording: 123,456,789 bytes");
    view->setTrack(track);
    for(auto type:themeTypes()) {
        QVERIFY(theme.applyTheme(type));
        QTRY_COMPARE(ui->cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue));
        for(int width:{1180,980,720}) {
            window.resize(width,660); QCoreApplication::processEvents(); ui->horizontalBarLayout->activate();
            QVERIFY2(window.width()<=width,qPrintable(QString("Window minimum exceeded %1: %2").arg(width).arg(window.width())));
            QList<QRect> occupied;
            for(auto *button:buttons) {
                QVERIFY(button->isVisible()); QVERIFY(button->width()>=36); QVERIFY(button->height()>=42);
                QVERIFY(button->width()>=button->iconSize().width()+12);
                QCOMPARE(button->size(), button == ui->playPause ? QSize(62, 62) : QSize(42, 42));
                const auto center = button->mapTo(ui->centralwidget, button->rect().center()).y();
                QVERIFY(qAbs(center-ui->stop->mapTo(ui->centralwidget,ui->stop->rect().center()).y())<=1);
                const QRect bounds(button->mapTo(ui->centralwidget,QPoint(0,0)),button->size()); QVERIFY(ui->centralwidget->rect().contains(bounds));
                for(const auto &other:occupied) QVERIFY(!bounds.intersects(other));
                occupied.append(bounds);
            }
            QVERIFY(ui->serachInput->width()>=80); QVERIFY(ui->horizontalVolumeSlider->width()>=64);
            QVERIFY(ui->recordLabel->height()>=ui->recordLabel->heightForWidth(ui->recordLabel->width()));
            QCOMPARE(window.devicePixelRatioF(),scale); QCOMPARE(ui->title->text(),track.title); QCOMPARE(ui->album->text(),track.album);
            QVERIFY(ui->description->isVisible()); QVERIFY(ui->linksBrowser->isVisible());
            QVERIFY(ui->tableView->isVisible());
            QVERIFY(ui->nowPlayingSidebar->isVisible());
            QCOMPARE(ui->cover->width(), ui->cover->height());
            QTRY_VERIFY(ui->cover->geometry().bottom() < ui->title->geometry().top());
            QTRY_COMPARE(ui->nowPlayingScroll->horizontalScrollBar()->maximum(), 0);
            const int expandedWidth = ui->stationPanel->width();
            ui->hideNowPlaying->click();
            QTRY_VERIFY(ui->stationPanel->width() > expandedWidth);
            QVERIFY(ui->showNowPlaying->isVisible());
            QVERIFY(!ui->cover->isVisible());
            ui->showNowPlaying->click();
            QTRY_COMPARE(ui->stationPanel->width(), expandedWidth);
            QVERIFY(ui->cover->isVisible());
            QCOMPARE(ui->title->text(), track.title);
            auto readableLink = [&] {
                const auto anchor = ui->linksBrowser->document()->find("https://musicbrainz.org");
                if (anchor.isNull() || !anchor.charFormat().isAnchor() || !anchor.charFormat().fontUnderline()) return false;
                const auto text = anchor.charFormat().foreground().color();
                const auto surface = ui->linksBrowser->viewport()->grab().toImage().pixelColor(0,0);
                return contrast(text, surface) >= 4.5;
            };
            QTRY_VERIFY(readableLink()); // Theme changes must update existing metadata without another setTrack.
            QCOMPARE(ui->themeButton->popupMode(), QToolButton::InstantPopup);
            const auto face = ui->themeButton->rect();
            const auto original=ui->themeButton->icon();
            QPixmap marker(ui->themeButton->iconSize()*window.devicePixelRatioF());
            marker.setDevicePixelRatio(window.devicePixelRatioF()); marker.fill(Qt::magenta);
            ui->themeButton->setIcon(QIcon(marker));
            const auto rendered=ui->themeButton->grab().toImage(); QRect glyph;
            for(int y=0;y<rendered.height();++y) for(int x=0;x<rendered.width();++x)
                if(rendered.pixelColor(x,y)==QColor(Qt::magenta)) glyph=glyph.united(QRect(x,y,1,1));
            QVERIFY(!glyph.isEmpty());
            const auto logicalCenter=QPointF(glyph.center())/rendered.devicePixelRatio();
            QVERIFY2(qAbs(logicalCenter.x()-face.center().x())<=1.5,qPrintable(QString("Icon center %1, face %2").arg(logicalCenter.x()).arg(face.center().x())));
            QVERIFY(qAbs(logicalCenter.y()-face.center().y())<=1.5);
            ui->themeButton->setIcon(original);
            if(width==720){
                auto *menu=ui->themeButton->menu();QVERIFY(menu);QCOMPARE(menu->actions().size(),8);
                QSignalSpy opened(menu,&QMenu::aboutToShow);
                QTimer::singleShot(0, menu, &QMenu::close);
                QTest::mouseClick(ui->themeButton, Qt::LeftButton, Qt::NoModifier, face.center());
                QCOMPARE(opened.size(), 1);
            }
            saveAppearance(window,"now-playing-"+QString::number(int(type))+"-"+QString::number(width)+"-"+QString::number(scale));
        }
    }
    QCOMPARE(http.requestCount("/art.png"),1);
    QCOMPARE(playback.state(),PlaybackController::State::Idle); QCOMPARE(audio.attempts.size(),0);
}

void TuneScapeTests::testAlbumSelectionPolicy_data()
{
    QTest::addColumn<QString>("scenario");
    for(const auto *scenario:{"unique", "studio-versus-live", "explicit-live", "named-remix", "remaster",
        "unicode-artist", "bonnie-shared-album", "shared-reversed", "different-albums", "two-studio-recordings",
        "truncated-search", "album-versus-compilation", "album-reissues", "two-original-albums", "cover-missing", "wrong-version", "video"})
        QTest::newRow(scenario)<<QString(scenario);
}

void TuneScapeTests::testAlbumSelectionPolicy()
{
    QFETCH(QString,scenario); AppearanceGuard guard; TestHttpServer http; QVERIFY(http.listen());
    auto resolver=metadataResolver(http); QMainWindow window; Ui::MainWindow ui; ui.setupUi(&window); IconLoader images;
    TrackView view(&ui,nullptr,&images);
    connect(resolver.get(),&music_data::ResolverService::trackReady,&view,&TrackView::setTrack);
    connect(resolver.get(),&music_data::ResolverService::cleared,&view,&TrackView::clear);
    music_data::Track latest; connect(resolver.get(),&music_data::ResolverService::trackReady,this,[&](const auto &t){latest=t;});
    const QString groupId="00000000-0000-0000-0000-000000000020", otherId="00000000-0000-0000-0000-000000000021";
    const QString secondRecording="00000000-0000-0000-0000-000000000022";
    QString performer="ABBA", title="Dancing Queen", inputTitle=title, album="Arrival";
    const bool shared=scenario=="bonnie-shared-album"||scenario=="shared-reversed";
    if(shared){performer="Bonnie Tyler";title="Holding Out for a Hero";inputTitle=title;album="Shared album fixture";}
    if(scenario=="unicode-artist"){performer=QString::fromUtf8("a\xe2\x80\x90ha");title="Take On Me";inputTitle=title;album="Hunting High and Low";}
    QJsonObject group{{"id",groupId},{"title",album},{"primary-type","Album"},{"secondary-types",QJsonArray{}}};
    QJsonObject release{{"id",ReleaseId},{"title",album},{"date","1985"},{"status","Official"},{"release-group",group}};
    auto main=recording(title); main["artist-credit"]=QJsonArray{QJsonObject{{"name",performer},{"artist",QJsonObject{{"id",ArtistId},{"name",performer}}}}};
    main["releases"]=QJsonArray{release}; auto alternative=main; alternative["id"]=secondRecording;
    QJsonArray results{main}; auto lookup=main;
    if(scenario=="studio-versus-live"||scenario=="explicit-live") {
        alternative["disambiguation"]="live, 1979: London"; results=QJsonArray{alternative,main};
        if(scenario=="explicit-live"){inputTitle+=" (Live)";lookup=alternative;}
    }
    if(scenario=="named-remix") {
        inputTitle+=" (Club remix)"; alternative["disambiguation"]="Club remix"; results=QJsonArray{main,alternative};lookup=alternative;
    }
    if(scenario=="remaster") inputTitle+=" (2011 Remaster)";
    if(shared||scenario=="two-studio-recordings"||scenario=="different-albums"||scenario=="truncated-search") {
        if(scenario=="two-studio-recordings") {main["releases"]=QJsonArray{};alternative["releases"]=QJsonArray{};}
        if(scenario=="different-albums") {auto other=release;auto g=group;g["id"]=otherId;g["title"]="Other album";other["release-group"]=g;alternative["releases"]=QJsonArray{other};}
        results=scenario=="shared-reversed"?QJsonArray{alternative,main}:QJsonArray{main,alternative};
    }
    const bool multiRelease=scenario=="album-versus-compilation"||scenario=="album-reissues"||scenario=="two-original-albums";
    if(multiRelease){
        auto other=release;other["id"]=otherId;other["date"]="2020";
        if(scenario!="album-reissues") {auto g=group;g["id"]=otherId;g["title"]="Other album";
            if(scenario=="album-versus-compilation") g["secondary-types"]=QJsonArray{"Compilation"};
            other["release-group"]=g;}
        lookup["releases"]=QJsonArray{other,release};
    }
    if(scenario=="wrong-version"){alternative["disambiguation"]="live";results=QJsonArray{alternative};}
    if(scenario=="video"){main["video"]=true;results=QJsonArray{main};}
    QList<qint64> starts; QElapsedTimer clock;clock.start();int lookups=0,covers=0;
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target){
        const auto path=QUrl::fromEncoded(target).path();QJsonObject json;QByteArray status="200 OK";
        if(path.startsWith("/mb/"))starts.append(clock.elapsed());
        if(path=="/mb/recording") json={{"recordings",results},{"count",scenario=="truncated-search"?10:results.size()},{"offset",0}};
        else if(path.startsWith("/mb/recording/")){++lookups;QCOMPARE(path,QString("/mb/recording/")+lookup["id"].toString());json=lookup;}
        else if(path.startsWith("/mb/artist/"))json={};
        else if(path.startsWith("/cover/")||path.startsWith("/release-group/")){
            ++covers;if(scenario=="cover-missing")status="404 Missing";
            const bool groupCover=shared||multiRelease||scenario=="remaster";
            QCOMPARE(path,groupCover?QString("/release-group/")+groupId:QString("/cover/")+ReleaseId);
            json={{"images",QJsonArray{QJsonObject{{"front",true},{"approved",true},{"image",http.url("/cover.png").toString()}}}}};
        }else if(path=="/cover.png"){
            const auto png=imageFixture({80,40},Qt::blue);http.respond(socket,png,png.size(),"200 OK","image/png");socket->disconnectFromHost();return;
        }else{QFAIL("Unexpected request");}
        const auto bytes=jsonBytes(json);http.respond(socket,bytes,bytes.size(),status,"application/json");socket->disconnectFromHost();
    };
    const auto input=(scenario=="unicode-artist"?QString("a-ha"):performer)+" - "+inputTitle;
    resolver->resolveTrack(input);
    using M=music_data::Track::MetadataState;using C=music_data::Track::CoverState;
    const bool ambiguous=scenario=="different-albums"||scenario=="two-studio-recordings"||scenario=="truncated-search";
    const bool noMatch=scenario=="wrong-version"||scenario=="video";
    if(ambiguous||noMatch){
        QTRY_COMPARE(latest.metadataState,noMatch?M::NoMatch:M::Ambiguous);
        QCOMPARE(lookups,0);QCOMPARE(covers,0);QVERIFY(latest.album.isEmpty());QVERIFY(latest.coverUrl.isEmpty());
    }else if(scenario=="two-original-albums"){
        QTRY_COMPARE(latest.coverState,C::AmbiguousRelease);QCOMPARE(lookups,1);QCOMPARE(covers,0);QVERIFY(latest.album.isEmpty());
    }else{
        QTRY_COMPARE(latest.coverState,scenario=="cover-missing"?C::Unavailable:C::Available);
        QCOMPARE(latest.metadataState,M::Matched);QCOMPARE(latest.album,album);QCOMPARE(ui.album->text(),album);
        QCOMPARE(lookups,shared?0:1);QCOMPARE(covers,1);
        if(shared||multiRelease||scenario=="remaster"){QCOMPARE(latest.releaseGroupId,groupId);QVERIFY(latest.releaseId.isEmpty());QVERIFY(latest.releaseDate.isEmpty());}
        if(shared){QVERIFY(latest.recordingId.isEmpty());QVERIFY(ui.description->toPlainText().contains("version is unknown"));}
        if(scenario=="cover-missing"){QCOMPARE(http.requestCount("/cover.png"),0);QVERIFY(latest.coverUrl.isEmpty());}
        else QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue));
        QTRY_COMPARE(http.activeConnections(),0);
        const auto cold=http.requestCount();resolver->cancel();resolver->resolveTrack(input);
        QTRY_COMPARE(latest.coverState,scenario=="cover-missing"?C::Unavailable:C::Available);
        if(scenario!="cover-missing")QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue));
        QCOMPARE(http.requestCount(),cold); // Search, lookup, CAA (including 404) and image caches survive cancellation.
    }
    for(int i=1;i<starts.size();++i)QVERIFY(starts[i]-starts[i-1]>=900);
    resolver->cancel();QVERIFY(ui.title->text().isEmpty());QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testRepresentativeAlbumMatrix_data()
{
    QTest::addColumn<QString>("artist");
    QTest::addColumn<QString>("title");
    QTest::addColumn<QString>("album");
    const auto row = [](const char *tag, const QString &artist, const QString &title, const QString &album) {
        QTest::newRow(tag) << artist << title << album;
    };
    row("krawczyk", QStringLiteral("Krzysztof Krawczyk"), QStringLiteral("Bo jesteś ty"), QStringLiteral("...bo marzę i śnię"));
    row("queen", "Queen", "Bohemian Rhapsody", "A Night at the Opera");
    row("umbrella", "Rihanna", "Umbrella", "Good Girl Gone Bad");
    row("diamonds", "Rihanna", "Diamonds", "Unapologetic");
    row("dont-stop", "Rihanna", "Don't Stop the Music", "Good Girl Gone Bad");
    row("billie-jean", "Michael Jackson", "Billie Jean", "Thriller");
    row("madonna", "Madonna", "Like a Prayer", "Like a Prayer");
    row("save-tonight", "Eagle-Eye Cherry", "Save Tonight", "Desireless");
    row("usher", "Usher feat. Pitbull", "DJ Got Us Fallin' in Love", "Versus");
    row("joe-mcbride-controlled", "Joe McBride", "Lake O' the Pines", "Controlled album");
    for (const auto *tag : {"single", "compilation", "soundtrack", "official-vs-bootleg", "no-cover", "fallback-404",
                           "cover-500", "homonyms", "tie", "partial-safe", "partial-uncertain", "no-match",
                           "length-corroboration", "manual-representative"})
        row(tag, QStringLiteral("Łąki & Północ"), "Compass", "Controlled album");
    for (const auto *label : {"Live", "Club Remix", "Acoustic", "Cover", "Instrumental", "Radio Edit",
                             "Extended Mix", "Re-recording", "2011 Remaster"})
        row(label, "Ada feat. Bea & Cy", QString("Compass (%1)").arg(label), "Controlled album");
    row("conflicting-live", "Ada feat. Bea & Cy", "Compass (Live)", "Controlled album");
}

void TuneScapeTests::testRepresentativeAlbumMatrix()
{
    QFETCH(QString, artist);
    QFETCH(QString, title);
    QFETCH(QString, album);
    const QString scenario = QTest::currentDataTag();
    TestHttpServer http;
    QVERIFY(http.listen());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    using music_data::MusicBrainzClient;
    using music_data::Track;
    const bool partial = scenario.startsWith("partial-");
    auto resolver = std::make_unique<music_data::ResolverService>(
        new MusicBrainzClient(nullptr, http.url("/mb/"), 1800, {partial ? 3 : 1, 6500, 5, 5}),
        new music_data::CoverArtClient(nullptr, http.url("/cover/"), 1800),
        new music_data::ExternalLinksClient, nullptr, 10000, dir.filePath("choices.json"));
    const auto id = [](int n) { return QString("40000000-0000-4000-8000-%1").arg(n, 12, 10, QChar('0')); };
    const auto displayArtist = artist.section(" feat. ", 0, 0);
    const auto credit = [&](const QString &name, int n, const QString &join = {}) {
        return QJsonObject{{"name",name},{"artist",QJsonObject{{"id",id(n)},{"name",name}}},{"joinphrase",join}};
    };
    QJsonArray artistCredits{credit(displayArtist, 1)};
    if (scenario == "usher" || scenario == "umbrella") {
        artistCredits[0] = credit(displayArtist, 1, " feat. ");
        artistCredits.append(credit(scenario == "usher" ? "Pitbull" : "JAY-Z", 2));
    } else if (artist.startsWith("Ada ")) {
        artistCredits = {credit("Ada", 1, " featuring "), credit("Bea", 2, " & "), credit("Cy", 3)};
    }
    // Fixture inputs must be byte-identical when replayed against the old resolver.
    const auto suffix = title.lastIndexOf(" (");
    const auto song = suffix < 0 ? title : title.left(suffix);
    const auto version = suffix < 0 ? QString() : title.mid(suffix + 2, title.size() - suffix - 3);
    const auto release = [&](int groupNo, int editionNo, const QString &name, const QString &primary,
                             const QJsonArray &secondary, const QString &status, bool various = false) {
        return QJsonObject{{"id",id(editionNo)},{"title",name},{"status",status},{"date",groupNo == 10 ? "2002" : "1999"},
            {"artist-credit",QJsonArray{credit(various ? "Various Artists" : displayArtist,various ? 9 : 1)}},
            {"release-group",QJsonObject{{"id",id(groupNo)},{"title",name},{"primary-type",primary},
                {"secondary-types",secondary},{"first-release-date",groupNo == 10 ? "2002" : "1999"}}}};
    };
    const auto type = scenario == "single" || scenario == "usher" ? (scenario == "single" ? "Single" : "EP") : "Album";
    const QJsonArray secondary = scenario == "compilation" ? QJsonArray{"Compilation"}
        : scenario == "soundtrack" ? QJsonArray{"Soundtrack"} : scenario == "Live" ? QJsonArray{"Live"}
        : scenario == "Club Remix" ? QJsonArray{"Remix"} : QJsonArray{};
    const auto albumEdition = release(10, 20, album, type, secondary, "Official");
    const auto alternative = release(11, 21, "Earlier alternative",
        scenario == "tie" || scenario == "official-vs-bootleg" ? "Album" : "Single",
        scenario == "tie" || scenario == "official-vs-bootleg" ? QJsonArray{} : QJsonArray{"Compilation"},
        scenario == "official-vs-bootleg" ? "Bootleg" : "Official",
        scenario != "tie" && scenario != "official-vs-bootleg");
    const auto make = [&](int n, const QJsonObject &edition, const QString &label) {
        return QJsonObject{{"id",id(n)},{"title",song},{"length",192000+n},{"artist-credit",artistCredits},
                           {"disambiguation",label},{"releases",QJsonArray{edition}}};
    };
    const auto label = scenario == "2011 Remaster" ? QString() : version;
    auto a = make(30, albumEdition, label);
    auto b = make(31, albumEdition, label);
    auto c = make(32, alternative, label);
    auto nearby = make(34, release(12,24,"Soundtrack","Album",QJsonArray{"Soundtrack"},"Official"),label);
    if (scenario == "length-corroboration") {
        a["length"] = 191613;
        b = make(31, alternative, label);
        b["length"] = 192000;
        c = make(32, release(13,25,"Other studio album","Album",{},"Official"), label);
        c["length"] = 206226;
        nearby["length"] = 190400;
    }
    if (scenario == "conflicting-live") {
        a["disambiguation"] = "Live in Paris";
        b["disambiguation"] = "Live in Warsaw";
    }
    if (scenario == "homonyms") b["artist-credit"] = QJsonArray{credit(displayArtist, 8)};
    if (scenario == "no-match") a["artist-credit"] = QJsonArray{credit("Not the artist", 9)};
    auto wrong = make(33, albumEdition, label.isEmpty() ? QString("Live") : QString("Different version"));
    if (scenario == "no-match") wrong["title"] = "Not the song";
    const bool one = scenario == "single" || scenario == "compilation" || scenario == "soundtrack"
        || scenario == "official-vs-bootleg" || scenario == "tie" || (!version.isEmpty() && scenario != "conflicting-live");
    if (one) a["releases"] = scenario == "official-vs-bootleg" || scenario == "tie"
        ? QJsonArray{alternative,albumEdition} : QJsonArray{albumEdition,
            release(10,22,album,type,secondary,"Official")};
    auto rows = scenario == "no-match" ? QJsonArray{a,wrong} : one ? QJsonArray{a,wrong}
        : scenario == "partial-uncertain" ? QJsonArray{a,c,wrong,wrong,wrong}
        : scenario == "partial-safe" ? QJsonArray{a,b,wrong,wrong,wrong}
        : scenario == "conflicting-live" ? QJsonArray{a,b}
        : scenario == "length-corroboration" ? QJsonArray{a,b,c,nearby,wrong}
        : QJsonArray{a,b,c,wrong};

    int mb = 0, art = 0, failures = 0, accepted = 0;
    QStringList artPaths;
    bool settled = false;
    QJsonObject result;
    Track track;
    connect(resolver.get(), &music_data::ResolverService::diagnostic, this, [&](auto, const auto &event) {
        if (event["phase"] == "search-decision" && event.contains("accepted")) accepted = event["accepted"].toInt();
        if (event["phase"] == "result") {
            result = event;
            settled = event["stage"] == "idle";
        }
    });
    connect(resolver.get(), &music_data::ResolverService::trackReady, this, [&](const auto &found) { track = found; });
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        const auto url = QUrl::fromEncoded(target);
        const auto path = url.path();
        QJsonObject data;
        QByteArray status = "200 OK";
        if (path == "/mb/recording") {
            ++mb;
            const int offset = QUrlQuery(url).queryItemValue("offset").toInt();
            if (partial && offset > 0) status = "503 Unavailable";
            else data = {{"recordings",rows},{"count",partial ? 6 : rows.size()},{"offset",0}};
        } else if (path == "/mb/recording/" + id(30)) {
            ++mb;
            data = a;
        } else if (path.startsWith("/mb/artist/")) {
            ++mb;
        } else if (path == "/mb/release-group/" + id(11) && scenario == "manual-representative") {
            ++mb;
            data = alternative["release-group"].toObject();
        } else if (path.startsWith("/release-group/") || path.startsWith("/cover/")) {
            ++art;
            artPaths.append(path);
            if (scenario == "cover-500") status = "500 Failed";
            else if (scenario == "no-cover" || (scenario == "fallback-404" && art == 1)) status = "404 Missing";
            else data = {{"images",QJsonArray{QJsonObject{{"front",true},{"image",http.url("/controlled.png").toString()}}}}};
        } else {
            QFAIL(qPrintable("Unexpected request: " + path));
        }
        if (status.startsWith('5')) ++failures;
        const auto bytes = jsonBytes(data);
        QVERIFY(http.respond(socket,bytes,bytes.size(),status,"application/json"));
        socket->disconnectFromHost();
    };
    QElapsedTimer clock;
    clock.start();
    resolver->resolveTrack(artist + " - " + title);
    QTRY_VERIFY_WITH_TIMEOUT(settled, 9500);
    const auto expectedAlbum = (scenario == "homonyms" || scenario == "tie" || scenario == "partial-uncertain"
        || scenario == "no-match" || scenario == "conflicting-live") ? QString() : album;
    qInfo().noquote() << "ALBUM-MATRIX" << QString::fromUtf8(jsonBytes({
        {"case",scenario},{"artist",track.artist},{"title",track.title},{"accepted",accepted},
        {"group",track.releaseGroupId},{"album",track.album},{"state",result["state"]},{"match",result["albumMatch"]},
        {"cover",!track.coverUrl.isEmpty()},{"mb",mb},{"caa",art},{"ms",clock.elapsed()},{"serverErrors",failures},
        {"expectedAlbum",expectedAlbum}}));
    if (qEnvironmentVariableIntValue("TUNESCAPE_STAGE7D3_BASELINE") == 1) return; // Same fixture, archived resolver.
    QCOMPARE(track.album, expectedAlbum);
    if (expectedAlbum.isEmpty()) {
        QCOMPARE(art, 0);
        QVERIFY(track.releaseGroupId.isEmpty());
        if (scenario == "partial-uncertain") {
            QCOMPARE(track.metadataState,Track::MetadataState::RequestError);
            QCOMPARE(track.albumCandidates.size(), 2);
        }
    } else {
        QCOMPARE(result["albumMatch"].toString(),QString("representative"));
        QCOMPARE(track.releaseGroupId,id(10));
        QVERIFY(track.releaseId.isEmpty());
        QCOMPARE(artPaths.first(),"/release-group/" + id(10));
        QCOMPARE(!track.coverUrl.isEmpty(), scenario != "no-cover" && scenario != "cover-500");
        QCOMPARE(artPaths.size(), scenario == "no-cover" || scenario == "fallback-404" ? 2 : 1);
        if (artPaths.size() == 2) QCOMPARE(artPaths.last(),"/cover/" + id(20));
        if (!one) QVERIFY(track.recordingId.isEmpty());
    }
    if (partial) {
        QCOMPARE(mb,4);
        QCOMPARE(failures,3);
    } else {
        QCOMPARE(mb, one ? 3 : scenario == "no-match" ? 2 : 1);
    }
    QTRY_COMPARE(http.activeConnections(),0);
    if (scenario == "manual-representative") {
        // A saved compatible choice beats even a strongly ranked representative.
        const auto token = resolver->token();
        settled = false;
        QVERIFY(resolver->chooseAlbum(id(11),token).isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(settled, 6000);
        QCOMPARE(track.albumOrigin,Track::AlbumOrigin::User);
        QCOMPARE(track.releaseGroupId,id(11));
        QCOMPARE(track.album,QString("Earlier alternative"));
        QVERIFY(track.recordingId.isEmpty());
        const music_data::AlbumChoiceStore store(dir.filePath("choices.json"));
        QCOMPARE(store.choice(MusicBrainzClient::extractData(artist+" - "+title)),id(11));
        QCOMPARE(store.choice(MusicBrainzClient::extractData(artist+" - "+title+" (Live)")),QString());
        QVERIFY(!resolver->chooseAlbum(id(10),token).isEmpty());
    }
}

void TuneScapeTests::testMusicBrainz905Rock_data()
{
    QTest::addColumn<QString>("scenario");
    for(const auto *row:{"page-two", "duplicate", "late-ambiguity", "empty", "filtered", "cap-empty", "cap-one",
        "503", "second-503", "invalid-json", "invalid-schema", "memory", "deadline", "recorded-live-page", "recorded-filtered-page"})
        QTest::newRow(row)<<QString(row);
}

void TuneScapeTests::testMusicBrainz905Rock()
{
    QFETCH(QString,scenario); AppearanceGuard guard; TestHttpServer http;QVERIFY(http.listen());
    auto resolver=std::make_unique<music_data::ResolverService>(new music_data::MusicBrainzClient(nullptr,http.url("/mb/"),3000),
        new music_data::CoverArtClient(nullptr,http.url("/cover/"),3000),new music_data::ExternalLinksClient,nullptr,scenario=="deadline"?150:10000);
    QMainWindow window;Ui::MainWindow ui;ui.setupUi(&window);IconLoader images;TrackView view(&ui,nullptr,&images);
    RadioBrowserApi api({http.url("/")},1500);FavoriteManager favorites;ControlledAudio audio;PlaybackController playback(audio);
    std::unique_ptr<RadioList> list;
    if(scenario=="page-two"){
        list=std::make_unique<RadioList>(&ui,&favorites,&api,&playback);list->setMainWindow(&window);
        connect(list.get(),&RadioList::trackTitleReceived,resolver.get(),&music_data::ResolverService::resolveTrack);
        connect(&playback,&PlaybackController::sessionChanged,resolver.get(),&music_data::ResolverService::cancel);
    }
    connect(resolver.get(),&music_data::ResolverService::trackReady,&view,&TrackView::setTrack);
    connect(resolver.get(),&music_data::ResolverService::cleared,&view,&TrackView::clear);
    QList<QJsonObject> decisions,responses;music_data::Track latest;bool relationsDone=false;
    connect(resolver->findChild<music_data::ExternalLinksClient *>(),&music_data::ExternalLinksClient::linksReady,this,[&]{relationsDone=true;});
    connect(resolver.get(),&music_data::ResolverService::diagnostic,this,[&](auto,const auto &event){
        if(event["phase"]=="search-decision")decisions.append(event);
        if(event["phase"]=="search-response")responses.append(event);
        qInfo().noquote()<<QJsonDocument(event).toJson(QJsonDocument::Compact);
    });
    connect(resolver.get(),&music_data::ResolverService::trackReady,this,[&](const auto &t){latest=t;});
    auto bon=recording("Keep the Faith");bon["artist-credit"]=QJsonArray{QJsonObject{{"name","Bon Jovi"},{"artist",QJsonObject{{"id",ArtistId},{"name","Bon Jovi"}}}}};
    QJsonArray rejected;
    auto bad=bon;bad["id"]="not-an-mbid";rejected.append(bad);
    bad=bon;bad["video"]=true;rejected.append(bad);
    bad=bon;bad["artist-credit"]=QJsonArray{QJsonObject{{"name","Other artist"}}};rejected.append(bad);
    bad=bon;bad["title"]="Wrong title";rejected.append(bad);
    bad=bon;bad["disambiguation"]="live, 1992";rejected.append(bad);
    // Projection of the actual HTTP 200 first page (2026-11-25, count=101): all five are live.
    if(scenario=="recorded-live-page"){
        rejected={};const QStringList ids={"eb7b8af9-7b2a-4adf-a272-8db1a9b89600","79a6d640-8dc3-4fc5-893c-43e54bd5f737",
            "5c9df727-b4cd-4f9d-90a7-2d134ddb69a4","4b791657-9112-4021-bbd8-25f2c9b1a62e","7ed71e02-9a26-4394-b3da-965e4427c4ff"};
        for(const auto &id:ids){bad=bon;bad["id"]=id;bad["disambiguation"]="live";rejected.append(bad);}
    }
    if(scenario=="recorded-filtered-page"){
        rejected={};const QStringList ids={"419e8771-d99f-46de-8e53-50e7289a7b85","cdf81092-b87d-45fa-80a7-54e1bf09b8c4",
            "a5aeb653-a16e-4d20-a45f-1fb068bfc3e2","19018a56-8ae5-4b59-a403-607f48e2e8bb","2e04353c-9b94-4d9c-a955-9e01b52d1d89"};
        for(const auto &id:ids){bad=bon;bad["id"]=id;if(id==ids.first())bad["disambiguation"]="This Left Feels Right version";rejected.append(bad);}
    }
    int searches=0,lookups=0,covers=0;QList<qint64> starts;QElapsedTimer clock;clock.start();
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target){
        const auto url=QUrl::fromEncoded(target);const auto path=url.path();QJsonObject json;QByteArray status="200 OK";
        if(path=="/live")return;
        if(path.startsWith("/json/")){http.respond(socket,"[]",2,status,"application/json");socket->disconnectFromHost();return;}
        if(path=="/mb/recording"){
            ++searches;starts.append(clock.elapsed());const QUrlQuery query(url);
            QCOMPARE(query.queryItemValue("limit"),QString("5"));
            const bool alternative=query.queryItemValue("query",QUrl::FullyDecoded).contains("artistname:");
            QCOMPARE(query.queryItemValue("query",QUrl::FullyDecoded),QString("recording:\"KEEP THE FAITH\" AND ")+
                (alternative?"(artistname:\"BON JOVI\" OR creditname:\"BON JOVI\")":"artist:\"BON JOVI\"")+" AND NOT video:true AND NOT comment:live");
            const auto offset=query.queryItemValue("offset").toInt();QCOMPARE(offset,alternative?0:(searches-1)*5);
            if(scenario=="deadline")return;
            if(scenario=="invalid-json"){http.respond(socket,"{broken",7,status,"application/json");socket->disconnectFromHost();return;}
            if(scenario=="invalid-schema")json={};
            else{
                auto rows=rejected;int count=6;
                if(scenario=="empty"){rows={};count=0;}
                if(scenario=="filtered")count=5;
                if(scenario=="recorded-live-page")count=101;
                if(scenario=="recorded-filtered-page")count=39;
                if(scenario.startsWith("cap-")||scenario=="memory")count=20;
                if(offset>0&&(scenario=="page-two"||scenario=="duplicate"))rows=scenario=="duplicate"?QJsonArray{bon,bon}:QJsonArray{bon};
                if(scenario=="duplicate")count=7;
                if(scenario=="late-ambiguity"){
                    count=11;if(offset==5){rows=rejected;rows[0]=bon;}
                    if(offset==10){bad=bon;bad["id"]="00000000-0000-0000-0000-000000000055";rows=QJsonArray{bad};}
                }
                if(scenario=="cap-one"&&offset==5){rows=rejected;rows[0]=bon;}
                if(scenario=="memory"){bad=bon;bad["annotation"]=QString(530*1024,'x');rows[0]=bad;}
                if(scenario=="503"||(scenario=="second-503"&&offset>0))status="503 Unavailable";
                json={{"recordings",rows},{"count",count},{"offset",offset}};
            }
        }else if(path.startsWith("/mb/recording/")){++lookups;json=bon;}
        else if(path.startsWith("/mb/artist/"))json={};
        else if(path.startsWith("/cover/")){++covers;json={{"images",QJsonArray{QJsonObject{{"front",true},{"image",http.url("/blue.png").toString()}}}}};}
        else if(path=="/blue.png"){const auto bytes=imageFixture({48,48},Qt::blue);http.respond(socket,bytes,bytes.size(),status,"image/png");socket->disconnectFromHost();return;}
        else{QFAIL(qPrintable("Unexpected metadata request: "+path));}
        const auto bytes=jsonBytes(json);http.respond(socket,bytes,bytes.size(),status,"application/json");socket->disconnectFromHost();
    };
    if(list){
        playback.play(playbackStation("905 Rock",http.url("/live")));audio.confirmPlaying();QTRY_VERIFY(http.client("/live"));
        QVERIFY(respondIcy(http.client("/live"),"StreamTitle='BON JOVI - KEEP THE FAITH';"));
    }else resolver->resolveTrack("BON JOVI - KEEP THE FAITH");
    using M=music_data::Track::MetadataState;using C=music_data::Track::CoverState;
    const bool success=scenario=="page-two"||scenario=="duplicate";
    const bool error=scenario=="503"||scenario=="second-503"||scenario.startsWith("invalid-")||scenario=="deadline";
    const bool ambiguous=scenario=="late-ambiguity"||scenario=="cap-one"||scenario=="recorded-filtered-page";
    const bool incomplete=scenario=="cap-empty"||scenario=="memory"||scenario=="recorded-live-page";
    QTRY_COMPARE_WITH_TIMEOUT(latest.metadataState,success?M::Matched:error?M::RequestError:ambiguous?M::Ambiguous:incomplete?M::Incomplete:scenario=="empty"?M::NoResults:M::NoMatch,12000);
    QVERIFY(!decisions.isEmpty());
    if(success){
        QTRY_COMPARE(latest.coverState,C::Available);QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue));
        QCOMPARE(lookups,1);QCOMPARE(covers,1);QCOMPARE(latest.recordingId,RecordingId);QCOMPARE(latest.album,QString("Album"));
        // If relations are still queued, allow them to populate the positive cache before the warm run.
        QTRY_VERIFY(relationsDone);
        if(list)playback.stop();
        QTRY_COMPARE(http.activeConnections(),0);
        const auto requests=http.requestCount();resolver->cancel();relationsDone=false;resolver->resolveTrack("BON JOVI - KEEP THE FAITH");
        QTRY_COMPARE(latest.coverState,C::Available);QTRY_VERIFY(relationsDone);QCOMPARE(http.requestCount(),requests);
    }else{QCOMPARE(lookups,0);QCOMPARE(covers,0);QVERIFY(latest.album.isEmpty());QVERIFY(latest.coverUrl.isEmpty());QVERIFY(!latest.metadataError.isEmpty()||ambiguous);}
    const auto first=decisions.first();
    if(!error&&scenario!="memory"){
        const auto counts=first["rejected"].toObject();
        if(scenario=="recorded-live-page"){QCOMPARE(counts["version"].toInt(),5);QCOMPARE(first["reportedTotal"].toInt(),101);}
        else if(scenario=="recorded-filtered-page"){
            QCOMPARE(first["accepted"].toInt(),5);QCOMPARE(first["reportedTotal"].toInt(),39);
            for(const auto *filter:{"mbid","video","artist","title","version"})QCOMPARE(counts[filter].toInt(),0);
        }else if(scenario!="empty")for(const auto *filter:{"mbid","video","artist","title","version"})QCOMPARE(counts[filter].toInt(),1);
    }
    if(scenario=="empty"||scenario=="filtered"){
        QCOMPARE(first["outcome"].toString(),QString("alternative-search"));QCOMPARE(searches,2);
        QCOMPARE(decisions.last()["outcome"].toString(),QString(scenario=="empty"?"empty-results":"all-rejected"));
    }
    if(scenario=="503"){QCOMPARE(responses.first()["http"].toInt(),503);QCOMPARE(responses.first()["reportedTotal"].toInt(),-1);}
    if(scenario.startsWith("cap-")||scenario=="recorded-live-page"){QCOMPARE(searches,3);QVERIFY(latest.metadataError.contains("Search incomplete"));}
    if(scenario=="memory"){QCOMPARE(searches,1);QVERIFY(decisions.last()["memoryLimit"].toBool());}
    if(scenario=="deadline"){QCOMPARE(searches,1);QCOMPARE(decisions.last()["outcome"].toString(),QString("time-budget"));}
    for(int i=1;i<starts.size();++i)QVERIFY(starts[i]-starts[i-1]>=900);
    resolver->cancel();QVERIFY(ui.title->text().isEmpty());QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testMusicBrainzPagedCancellation()
{
    TestHttpServer http;QVERIFY(http.listen());auto resolver=metadataResolver(http);
    auto *mb=resolver->findChild<music_data::MusicBrainzClient *>();QSignalSpy searches(mb,&music_data::MusicBrainzClient::searchFinished);
    QList<QJsonObject> decisions;music_data::Track latest;int pageTwo=0;
    connect(resolver.get(),&music_data::ResolverService::diagnostic,this,[&](auto,const auto &e){if(e["phase"]=="search-decision")decisions.append(e);});
    connect(resolver.get(),&music_data::ResolverService::trackReady,this,[&](const auto &t){latest=t;});
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target){
        const QUrl url=QUrl::fromEncoded(target);if(!QUrlQuery(url).queryItemValue("offset").isEmpty())++pageTwo;
        QJsonArray rows;for(int i=0;i<5;++i){auto row=recording("One");row["disambiguation"]="live";rows.append(row);}
        const auto bytes=jsonBytes({{"recordings",rows},{"count",6},{"offset",0}});
        http.respond(socket,bytes,bytes.size(),"200 OK","application/json");socket->disconnectFromHost();
    };
    resolver->resolveTrack("Artist - One");QTRY_VERIFY(!decisions.isEmpty());QCOMPARE(decisions.last()["outcome"].toString(),QString("next-page"));
    const auto old=searches.first().at(0).toULongLong();resolver->cancel();resolver->resolveTrack("Artist - Two");
    emit mb->searchFinished(old,{{"recordings",QJsonArray{recording("One")}}, {"count",1}});
    QCOMPARE(latest.title,QString("Two"));QVERIFY(latest.recordingId.isEmpty());
    QTRY_COMPARE(searches.size(),2);QCOMPARE(pageTwo,0); // Old queued offset=5 was canceled; pacing clock survived.
    resolver->cancel();QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testAlbumChoiceStore()
{
    using music_data::AlbumChoiceStore;QTemporaryDir directory;QVERIFY(directory.isValid());
    const auto path=directory.filePath("choices.json");AlbumChoiceStore store(path);
    const auto query=music_data::MusicBrainzClient::extractData("Mimmo Amerelli - Alla consolle");
    const QString a="00000000-0000-0000-0000-000000000101",b="00000000-0000-0000-0000-000000000102";
    QVERIFY(!store.setChoice(query,"broken").isEmpty());QVERIFY(!QFile::exists(path));
    QVERIFY(store.setChoice(query,a).isEmpty());const auto first=fileContents(path);QVERIFY(!first.contains("Mimmo"));
    AlbumChoiceStore reloaded(path);QString error;
    QCOMPARE(reloaded.choice(music_data::MusicBrainzClient::extractData("  MIMMO AMERELLI - ALLA CONSOLLE  "),&error),a);QVERIFY(error.isEmpty());
    QVERIFY(reloaded.choice(music_data::MusicBrainzClient::extractData("Mimmo Amerelli - Alla consolle (Live)")).isEmpty());
    QVERIFY(reloaded.choice(music_data::MusicBrainzClient::extractData("Mimmo Amerelli - Alla consolle (Club remix)")).isEmpty());
    QVERIFY(store.setChoice(query,b).isEmpty());const auto before=fileContents(path);
    {QLockFile lock(path+".lock");QVERIFY(lock.tryLock());QVERIFY(!store.setChoice(query,a).isEmpty());QCOMPARE(fileContents(path),before);}
    QCOMPARE(store.choice(query),b);QVERIFY(store.setChoice(query,{}).isEmpty());QVERIFY(reloaded.choice(query).isEmpty());
    QVERIFY(writeFixture(path,"{broken"));QVERIFY(store.choice(query,&error).isEmpty());QVERIFY(!error.isEmpty());
    QVERIFY(!store.setChoice(query,a).isEmpty());QCOMPARE(fileContents(path),QByteArray("{broken"));
    const auto invalid=jsonBytes({{"version",1},{"choices",QJsonObject{{AlbumChoiceStore::key(query),"not-a-uuid"}}}});
    QVERIFY(writeFixture(path,invalid));QVERIFY(store.choice(query).isEmpty());QCOMPARE(fileContents(path),invalid);
    const auto blocked=directory.filePath("blocked");QVERIFY(writeFixture(blocked,"keep"));
    AlbumChoiceStore denied(blocked+"/choices.json");QVERIFY(!denied.setChoice(query,a).isEmpty());QCOMPARE(fileContents(blocked),QByteArray("keep"));
}

void TuneScapeTests::testAlbumChoiceWorkflow_data()
{
    QTest::addColumn<QString>("scenario");
    for(const auto *row:{"bon-jovi","mimmo","cancel","shared","none","deleted","unrelated","404","429","503",
        "timeout","session-change","save-failure","versions","loading","no-art","deleted-shared","deleted-single","ranking","list-refresh"})QTest::newRow(row)<<QString(row);
}
void TuneScapeTests::testAlbumChoiceWorkflow()
{
    QFETCH(QString,scenario);AppearanceGuard guard;QTemporaryDir directory;QVERIFY(directory.isValid());
    Theme theme(*qApp);theme.applyTheme(scenario=="mimmo"?Theme::Type::System:Theme::Type::Dark);
    TestHttpServer http;QVERIFY(http.listen());const auto path=directory.filePath("choices.json");
    const QString a="00000000-0000-0000-0000-000000000101",b="00000000-0000-0000-0000-000000000102",c="00000000-0000-0000-0000-000000000103";
    const QString performer=scenario=="mimmo"?"Mimmo Amerelli":"BON JOVI",title=scenario=="mimmo"?"Alla consolle":"KEEP THE FAITH";
    const auto input=performer+" - "+title;const auto query=music_data::MusicBrainzClient::extractData(input);
    const bool deleted=scenario.startsWith("deleted");
    const QJsonArray credit{QJsonObject{{"name",performer},{"artist",QJsonObject{{"id",ArtistId},{"name",performer}}}}};
    auto group=[&](const QString &id){return QJsonObject{{"id",id},{"title",id==a?"Controlled album A":id==b?"Controlled album B":"Unrelated album"},
        {"artist-credit",credit},{"first-release-date",id==a?"1992-11-03":"2001"},{"primary-type","Album"},{"secondary-types",QJsonArray{}}};};
    auto one=recording(title);one["artist-credit"]=credit;one["disambiguation"]="studio recording";
    one["releases"]=QJsonArray{QJsonObject{{"id",ReleaseId},{"title","Controlled album A"},{"release-group",group(a)}}};
    auto two=one;two["id"]="00000000-0000-0000-0000-000000000104";
    two["releases"]=QJsonArray{QJsonObject{{"id",c},{"title","Controlled album B"},{"release-group",group(scenario=="shared"||scenario=="deleted-shared"?a:b)}}};
    if(scenario=="ranking"){
        QJsonArray releases;
        for(int i=0;i<13;++i){
            const auto id=QString("00000000-0000-0000-0000-%1").arg(200+i,12,10,QChar('0'));
            auto g=group(id);g["secondary-types"]=QJsonArray{"Compilation"};g["artist-credit"]=QJsonArray{QJsonObject{{"name","Various Artists"}}};
            releases.append(QJsonObject{{"id",QString("00000000-0000-0000-0000-%1").arg(300+i,12,10,QChar('0'))},{"release-group",g}});
        }
        releases.append(one["releases"].toArray().first());one["releases"]=releases;
    }
    if(scenario=="none"){one["releases"]=QJsonArray{};two["releases"]=QJsonArray{};}
    music_data::AlbumChoiceStore store(path);
    if(deleted||scenario=="unrelated")QVERIFY(store.setChoice(query,deleted?a:c).isEmpty());
    if(scenario=="save-failure")QVERIFY(store.setChoice(music_data::MusicBrainzClient::extractData("Other - Song"),c).isEmpty());
    auto resolver=std::make_unique<music_data::ResolverService>(new music_data::MusicBrainzClient(nullptr,http.url("/mb/"),scenario=="timeout"?200:2000),
        new music_data::CoverArtClient(nullptr,http.url("/cover/"),2000),new music_data::ExternalLinksClient,nullptr,5000,path);
    QMainWindow window;Ui::MainWindow ui;ui.setupUi(&window);IconLoader images;TrackView view(&ui,nullptr,&images);view.setResolver(resolver.get());
    connect(resolver.get(),&music_data::ResolverService::trackReady,&view,&TrackView::setTrack);
    connect(resolver.get(),&music_data::ResolverService::cleared,&view,&TrackView::clear);
    music_data::Track latest;connect(resolver.get(),&music_data::ResolverService::trackReady,this,[&](const auto &t){latest=t;});
    ControlledAudio audio;PlaybackController playback(audio);connect(&playback,&PlaybackController::sessionChanged,resolver.get(),&music_data::ResolverService::cancel);
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target){
        const QUrl url=QUrl::fromEncoded(target);const auto resource=url.path();QJsonObject json;QByteArray status="200 OK";
        if(resource=="/mb/recording"){
            if(scenario=="loading")return;
            if(scenario=="404"||scenario=="429"||scenario=="503")status=scenario.toLatin1()+" unavailable";
            auto x=one,y=two;
            if(!QUrlQuery(url).queryItemValue("query").contains("NOT comment:live")){x["disambiguation"]="live";y["disambiguation"]="live";}
            json={{"count",scenario=="deleted-single"?1:2},{"offset",0},{"recordings",scenario=="deleted-single"?QJsonArray{x}:QJsonArray{x,y}}};
        }else if(resource.startsWith("/mb/recording/")){
            json=one;
        }else if(resource.startsWith("/mb/release-group/")){
            const auto id=resource.section('/',-1);if(scenario=="timeout")return;
            json=group(id);if(deleted)status="404 Missing";
        }else if(resource.startsWith("/release-group/")){
            const auto id=resource.section('/',-1);
            if(scenario=="no-art")status="404 Missing";
            json={{"images",QJsonArray{QJsonObject{{"front",true},{"approved",true},{"image",http.url(id==a?"/a.png":"/b.png").toString()}}}}};
        }else if(resource=="/a.png"||resource=="/b.png"){
            if(scenario=="session-change")return;
            const auto bytes=imageFixture({128,64},resource=="/a.png"?Qt::blue:Qt::red);
            http.respond(socket,bytes,bytes.size(),status,"image/png");socket->disconnectFromHost();return;
        }else{QFAIL(qPrintable("Unexpected album HTTP: "+resource));}
        const auto bytes=jsonBytes(json);http.respond(socket,bytes,bytes.size(),status,"application/json");socket->disconnectFromHost();
    };
    window.show();
    playback.play(playbackStation("Station A",http.url("/audio-a")));audio.confirmPlaying();
    const auto generation=playback.generation();const auto attempts=audio.attempts.size();const auto stops=audio.stops;QSignalSpy stateChanges(&playback,&PlaybackController::stateChanged);
    resolver->resolveTrack(input);
    using M=music_data::Track::MetadataState;using O=music_data::Track::AlbumOrigin;using C=music_data::Track::CoverState;
    auto *action=window.findChild<QPushButton *>("chooseAlbumButton");QVERIFY(action);
    auto visibleDialog=[&]()->AlbumSelectionDialog *{for(auto *d:window.findChildren<AlbumSelectionDialog *>())if(d->isVisible())return d;return nullptr;};
    if(scenario=="loading"){
        QTRY_VERIFY(http.requestCount()>0);QVERIFY(latest.candidatesLoading);QVERIFY(action->isHidden());
        QPointer<AlbumSelectionDialog> dialog=new AlbumSelectionDialog(resolver.get(),&images,latest,&window);dialog->open();
        QVERIFY(dialog->findChild<QLabel *>("albumSelectionStatus")->text().contains("Loading"));
        QVERIFY(!dialog->findChild<QPushButton *>("selectAlbum")->isEnabled());
        auto empty=latest;empty.candidatesLoading=false;dialog->updateCandidates(empty);
        QCOMPARE(dialog->findChild<QLabel *>("albumSelectionStatus")->text(), QStringLiteral("No matching albums found."));dialog->reject();
    }else if(scenario=="404"||scenario=="429"||scenario=="503"){
        QTRY_COMPARE(latest.metadataState,M::RequestError);QVERIFY(latest.albumCandidates.isEmpty());QVERIFY(action->isHidden());
    }else{
        if(scenario=="deleted-single")QTRY_COMPARE_WITH_TIMEOUT(latest.coverState,C::NoRelease,6000);
        else QTRY_VERIFY_WITH_TIMEOUT(latest.metadataState==(scenario=="shared"?M::Matched:M::Ambiguous),6000);
        if(scenario=="shared"){
            QTRY_COMPARE(latest.albumOrigin,O::Automatic);QTRY_COMPARE(latest.coverState,C::Available);
            QCOMPARE(latest.album,QString("Controlled album A"));QVERIFY(latest.recordingId.isEmpty());QVERIFY(latest.releaseId.isEmpty());QVERIFY(latest.releaseDate.isEmpty());
            QVERIFY(ui.description->toPlainText().contains("Representative album"));QVERIFY(action->isHidden());
        }else if(scenario=="none"){
            QVERIFY(latest.albumCandidates.isEmpty());QVERIFY(action->isHidden());
        }else if(deleted||scenario=="unrelated"){
            QCOMPARE(latest.albumOrigin,O::None);QVERIFY(latest.album.isEmpty());QVERIFY(!latest.choiceError.isEmpty());
            if(deleted){QVERIFY(store.choice(query).isEmpty());for(const auto &candidate:latest.albumCandidates)QVERIFY(candidate.id!=a);}
            else QCOMPARE(store.choice(query),c);
            QCOMPARE(http.requestCount(("/release-group/"+c).toUtf8()),0);
        }else if(scenario=="ranking"){
            QCOMPARE(latest.albumOrigin,O::None);QVERIFY(latest.album.isEmpty());QCOMPARE(latest.albumCandidates.size(),12);
            QCOMPARE(latest.albumCandidates[0].id,a);QCOMPARE(latest.albumCandidates[1].id,b);QVERIFY(action->isVisible());
            action->click();auto *dialog=visibleDialog();QVERIFY(dialog);QCOMPARE(dialog->findChild<QTableWidget *>("albumCandidates")->rowCount(),12);dialog->reject();
        }else{
            QCOMPARE(latest.albumCandidates.size(),2);QVERIFY(action->isVisible());const auto original=ui.cover->pixmap().toImage();
            QCOMPARE(action->text(), QStringLiteral("Select album…"));
            const auto trackToken=resolver->token();action->click();
            QPointer<AlbumSelectionDialog> dialog=visibleDialog();QVERIFY(dialog);QVERIFY(dialog->isVisible());
            auto *table=dialog->findChild<QTableWidget *>("albumCandidates");QVERIFY(table);QCOMPARE(table->rowCount(),2);
            QCOMPARE(table->item(0,0)->text(),QString("Controlled album A"));QCOMPARE(table->item(0,1)->text(),performer);QCOMPARE(table->item(0,2)->text(),QString("1992"));
            if(scenario=="session-change"){
                QTRY_VERIFY(http.client("/a.png"));playback.play(playbackStation("Station B",http.url("/audio-b")));audio.confirmPlaying();
                QTRY_VERIFY(!dialog||!dialog->isVisible());QVERIFY(!resolver->chooseAlbum(a,trackToken).isEmpty());QVERIFY(store.choice(query).isEmpty());
            }else{
                if(scenario=="no-art")QTRY_VERIFY(dialog->findChild<QLabel *>("albumSelectionStatus")->text().contains("No cover"));
                else QTRY_VERIFY(!table->item(0,0)->icon().isNull());
                if(scenario=="bon-jovi"||scenario=="mimmo")saveAppearance(*dialog,"album-selection-"+scenario);
                QCOMPARE(latest.albumOrigin,O::None);QVERIFY(latest.coverUrl.isEmpty());QCOMPARE(ui.cover->pixmap().toImage(),original);
                QCOMPARE(http.requestCount(("/release-group/"+b).toUtf8()),0); // Only the selected row was fetched.
                if(scenario=="cancel"){
                    dialog->reject();QCOMPARE(resolver->token(),trackToken);QVERIFY(store.choice(query).isEmpty());QVERIFY(latest.album.isEmpty());
                }else if(scenario=="save-failure"){
                    const auto bytes=fileContents(path);QLockFile lock(path+".lock");QVERIFY(lock.tryLock());
                    dialog->findChild<QPushButton *>("selectAlbum")->click();QVERIFY(dialog->isVisible());QVERIFY(latest.album.isEmpty());
                    QCOMPARE(fileContents(path),bytes);QCOMPARE(resolver->token(),trackToken);dialog->reject();
                }else{
                    const auto selected=scenario=="no-art"?a:b;
                    int selectedRow=1;
                    if(scenario=="list-refresh"){
                        auto refreshed=latest;refreshed.albumCandidates.removeFirst();dialog->updateCandidates(refreshed);selectedRow=0;
                        QCOMPARE(table->currentRow(),-1);QVERIFY(!dialog->findChild<QPushButton *>("selectAlbum")->isEnabled());
                        QVERIFY(store.choice(query).isEmpty());
                    }
                    if(selected==b){table->setCurrentCell(selectedRow,0);QTRY_VERIFY(!table->item(selectedRow,0)->icon().isNull());}
                    dialog->findChild<QPushButton *>("selectAlbum")->click();QTRY_VERIFY(!dialog||!dialog->isVisible());
                    if(scenario=="timeout"){
                        QTRY_COMPARE_WITH_TIMEOUT(latest.metadataState,M::RequestError,6000);QCOMPARE(latest.albumOrigin,O::None);QCOMPARE(store.choice(query),selected);
                    }else{
                        QTRY_COMPARE_WITH_TIMEOUT(latest.albumOrigin,O::User,6000);
                        QCOMPARE(latest.releaseGroupId,selected);QVERIFY(latest.releaseId.isEmpty());QVERIFY(latest.releaseDate.isEmpty());QVERIFY(latest.recordingId.isEmpty());
                        QVERIFY(ui.description->toPlainText().contains("selected by you"));QCOMPARE(store.choice(query),selected);
                        QTRY_COMPARE(latest.coverState,scenario=="no-art"?C::Unavailable:C::Available);
                        if(scenario!="no-art")QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::red));
                        const auto requests=http.requestCount();resolver->cancel();resolver->resolveTrack(input);
                        QTRY_COMPARE(latest.albumOrigin,O::User);QTRY_COMPARE(latest.coverState,scenario=="no-art"?C::Unavailable:C::Available);
                        QCOMPARE(http.requestCount(),requests); // Saved group validation/search/CAA all reuse the same caches.
                        if(scenario=="versions"){
                            resolver->resolveTrack(input+" (Live)");QTRY_COMPARE(latest.metadataState,M::Ambiguous);QVERIFY(!latest.savedAlbumChoice);QCOMPARE(latest.albumOrigin,O::None);
                            resolver->resolveTrack(input+" (Club remix)");QTRY_COMPARE(latest.metadataState,M::NoMatch);QVERIFY(!latest.savedAlbumChoice);QCOMPARE(latest.albumOrigin,O::None);
                            QCOMPARE(store.choice(query),selected);
                        }else{
                            action->click();QPointer<AlbumSelectionDialog> again=visibleDialog();QVERIFY(again);
                            again->findChild<QPushButton *>("automaticAlbum")->click();QTRY_VERIFY(!again||!again->isVisible());
                            QTRY_COMPARE(latest.metadataState,M::Ambiguous);QCOMPARE(latest.albumOrigin,O::None);QVERIFY(store.choice(query).isEmpty());
                        }
                    }
                }
            }
        }
    }
    if(scenario!="session-change"){
        QCOMPARE(playback.generation(),generation);QCOMPARE(audio.attempts.size(),attempts);QCOMPARE(audio.stops,stops);QCOMPARE(stateChanges.size(),0);QCOMPARE(playback.state(),PlaybackController::State::Playing);
    }
    resolver->cancel();playback.stop();QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testMusicBrainzSearchVariants_data()
{
    QTest::addColumn<QString>("scenario");QTest::addColumn<QString>("performer");QTest::addColumn<QString>("title");
    QTest::newRow("bon-jovi")<<QString("normal")<<QString("Bon Jovi")<<QString("Keep the Faith");
    QTest::newRow("mimmo")<<QString("normal")<<QString("Mimmo Amerelli")<<QString("Alla consolle");
    QTest::newRow("jeff")<<QString("normal")<<QString("Jeff Golub")<<QString("Turn Off the Lights");
    QTest::newRow("bonnie")<<QString("normal")<<QString("Bonnie Tyler")<<QString("Holding Out for a Hero");
    QTest::newRow("la-lom")<<QString("normal")<<QString("LA LOM")<<QString("Santee Alley");
    QTest::newRow("pedro-recorded")<<QString("pedro")<<QString::fromUtf8("Jaxomy, Agatino Romero & Raffaella Carr\xc3\xa0")<<QString("Pedro");
    QTest::newRow("punctuation")<<QString("normal")<<QString::fromUtf8("Bj\xc3\xb6rk & Friends")<<QString("Song: \"A+B\" (CD)");
    for(const auto *row:{"canonical","joins","band-comma","featured","wrong-artist","wrong-version","fallback-empty","fallback-budget","fallback-429","fallback-503","fallback-timeout","fallback-cancel","fallback-deadline","fallback-memory","fallback-joins","fallback-slash","credits-many","fallback-rejected-empty"})
        QTest::newRow(row)<<QString(row)<<QString("Artist")<<QString("Song");
    for(const auto *row:{"soundtrack-recorded","soundtrack-specific","soundtrack-source-mismatch","soundtrack-live","soundtrack-ambiguous"})
        QTest::newRow(row)<<QString(row)<<QString()<<QString();
}
void TuneScapeTests::testMusicBrainzSearchVariants()
{
    QFETCH(QString,scenario);QFETCH(QString,performer);QFETCH(QString,title);
    QTemporaryDir directory;QVERIFY(directory.isValid());TestHttpServer http;QVERIFY(http.listen());
    auto credits=[](const QStringList &names,const QString &join){
        QJsonArray result;
        for(int i=0;i<names.size();++i){
            result.append(QJsonObject{{"name",names[i]},{"artist",QJsonObject{{"id",QString("00000000-0000-0000-0000-%1").arg(i+50,12,10,QChar('0'))},{"name",names[i]}}},{"joinphrase",i+1<names.size()?join:QString()}});
        }
        return result;
    };
    auto hit=recording(title);hit["artist-credit"]=credits({performer},{});hit["releases"]=QJsonArray{};
    QJsonArray first{hit},second{hit};
    if(scenario.startsWith("soundtrack-")){
        const auto file=QFINDTESTDATA("fixtures/musicbrainz/kaska-search.json");QVERIFY(!file.isEmpty());
        const auto captured=QJsonDocument::fromJson(fileContents(file)).object()["recordings"].toArray().first().toObject();
        performer=QString::fromUtf8("Kaśka Sochacka / Kortez");title="Jak my";hit=captured;
        // Controlled lookup omits release data; only the search response is a real fixture.
        // This regression must not invent a verified edition or cover from a search projection.
        hit.remove("releases");first={hit};second={hit};
        if(scenario=="soundtrack-recorded"){first={};second={captured};}
        if(scenario=="soundtrack-specific")title=captured["title"].toString();
        if(scenario=="soundtrack-source-mismatch")title=QString::fromUtf8("Jak my - z filmu „Inny film”");
        if(scenario=="soundtrack-live"){hit["disambiguation"]="live, 2026";first={hit};second={hit};}
        if(scenario=="soundtrack-ambiguous"){
            auto other=hit;other["id"]="00000000-0000-0000-0000-000000000099";other["title"]="Jak my";first={hit,other};second=first;
        }
    }
    if(scenario=="pedro"){
        // Essential fields projected from the two actual HTTP 200 responses on 2026-11-26.
        const QStringList names={"Jaxomy","Agatino Romero",QString::fromUtf8("Raffaella Carr\xc3\xa0")};
        hit["id"]="38a2947c-d26a-4b2f-8e21-f0d9d8890f72";hit["artist-credit"]=credits(names," X ");
        auto remix=hit;remix["id"]="81a4e5a9-dadb-4360-b630-b8b5694a6b8a";remix["title"]="Pedro (W&W remix)";
        auto credited=credits(names,", ");auto middle=credited[1].toObject();middle["joinphrase"]=" & ";credited[1]=middle;remix["artist-credit"]=credited;
        first={remix};second={};
        const QStringList ids={"309d33d2-343f-466b-9e72-5f0e0d202086","38a2947c-d26a-4b2f-8e21-f0d9d8890f72","591e4f83-4ebe-43c5-b076-033504c3820e","81a4e5a9-dadb-4360-b630-b8b5694a6b8a","678f510b-b322-49f5-a4ba-fcfc9db1ff5a"};
        const QStringList titles={"Pedro (Da Tweekaz edit)","Pedro","Pedro (extended mix)","Pedro (W&W remix)","Pedro (Jax Jones remix)"};
        for(int i=0;i<ids.size();++i){auto r=hit;r["id"]=ids[i];r["title"]=titles[i];if(i==0)r["artist-credit"]=credits({names[0],names[2]}," X ");
            if(i==2)r["artist-credit"]=credits({names[2],names[1],names[0]},", ");
            if(i==4)r["artist-credit"]=credits({names[0],names[1],"Jax Jones",names[2]},", ");
            second.append(r);
        }
    }else if(scenario=="canonical"){
        auto c=credits({performer},{});auto label=c[0].toObject();label["name"]="Credited stage spelling";c[0]=label;hit["artist-credit"]=c;first={hit};
    }else if(scenario=="joins"){
        performer=QString::fromUtf8("Jaxomy, Agatino Romero & Raffaella Carr\xc3\xa0");hit["artist-credit"]=credits({"Jaxomy","Agatino Romero",QString::fromUtf8("Raffaella Carr\xc3\xa0")}," X ");first={hit};
    }else if(scenario=="fallback-joins"){
        performer=QString::fromUtf8("JAXOMY AND AGATINO ROMERO FEAT. RAFFAELLA CARR\xc3\x80");
        hit["artist-credit"]=credits({"Jaxomy","Agatino Romero",QString::fromUtf8("Raffaella Carr\xc3\xa0")}," X ");second={hit};
    }else if(scenario=="fallback-slash"){
        performer=QString::fromUtf8("Kaśka Sochacka / Kortez");hit["title"]="Jak my";title="Jak my";
        hit["artist-credit"]=credits({QString::fromUtf8("Kaśka Sochacka"),"Kortez"}," & ");second={hit};
    }else if(scenario=="band-comma"){
        performer="Earth, Wind & Fire";hit["artist-credit"]=credits({performer},{});first={hit};
    }else if(scenario=="featured"){
        hit["artist-credit"]=credits({"Artist","Guest"}," feat. ");first={hit};
    }else if(scenario=="credits-many"){
        const QStringList names={"Artist A","Artist B","Artist C","Artist D","Artist E","Artist F","Artist G","Artist H","Artist I"};
        performer=names.join(", ");hit["artist-credit"]=credits(names,", ");first={hit};
    }else if(scenario=="wrong-artist"){
        hit["artist-credit"]=credits({"Artist 2"},{});first={hit};second={hit};
    }else if(scenario=="wrong-version"){
        hit["disambiguation"]="live, 2024";first={hit};second={hit};
    }
    const bool fallback=scenario.startsWith("fallback-");if(fallback)first={};
    if(scenario=="fallback-memory"){
        hit["annotation"]=QString(300*1024,'x');auto bad=hit;bad["disambiguation"]="live";first={bad};second={hit};
    }
    if(scenario=="fallback-rejected-empty"){
        auto bad=hit;bad["disambiguation"]="live";first={bad};second={};
    }
    auto resolver=std::make_unique<music_data::ResolverService>(new music_data::MusicBrainzClient(nullptr,http.url("/mb/"),scenario=="fallback-timeout"?150:2000),
        new music_data::CoverArtClient(nullptr,http.url("/cover/")),new music_data::ExternalLinksClient,nullptr,scenario=="fallback-deadline"?600:5000,directory.filePath("choices.json"));
    music_data::Track latest;QList<QJsonObject> decisions;bool alternativeQueued=false;
    connect(resolver.get(),&music_data::ResolverService::trackReady,this,[&](auto track){latest=track;});
    connect(resolver.get(),&music_data::ResolverService::diagnostic,this,[&](auto,const auto &event){
        if(event["phase"]=="search-decision")decisions.append(event);
        if(event["phase"]=="search-request"&&event["strategy"]=="artist-fields")alternativeQueued=true;
    });
    int searches=0,lookups=0,artwork=0;QElapsedTimer clock;clock.start();QList<qint64> starts;
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target){
        const QUrl url=QUrl::fromEncoded(target);const auto path=url.path();QJsonObject response;QByteArray status="200 OK";
        if(path=="/mb/recording"){
            ++searches;starts.append(clock.elapsed());const QUrlQuery query(url);const auto text=query.queryItemValue("query",QUrl::FullyDecoded);
            const bool alternative=text.contains("artistname:");const auto offset=query.queryItemValue("offset").toInt();
            QCOMPARE(query.queryItemValue("limit"),QString("5"));
            if(scenario=="normal"){
                auto literal=[](QString value){value.replace("\\","\\\\");value.replace("\"","\\\"");return '"'+value+'"';};
                QCOMPARE(text,"recording:"+literal(title)+" AND artist:"+literal(performer)+" AND NOT video:true AND NOT comment:live");
                if(title.contains('+'))QVERIFY(target.contains("%2B"));
            }
            auto rows=alternative?second:first;int count=rows.size();
            if(scenario=="fallback-cancel"&&text.contains("Next")){auto next=hit;next["title"]="Next";rows={next};count=1;}
            if(alternative){
                QVERIFY(!text.contains(" AND artist:"));QVERIFY(text.contains(" OR creditname:"));
                if(scenario=="fallback-joins")QVERIFY(text.contains("artistname:\"JAXOMY\""));
                if(scenario=="fallback-slash")QVERIFY(text.contains(QString::fromUtf8("artistname:\"Kaśka Sochacka\"")));
                if(scenario=="fallback-timeout")return;
                if(scenario=="fallback-429")status="429 Too Many Requests";
                if(scenario=="fallback-503")status="503 Unavailable";
                if(scenario=="fallback-empty"){rows={};count=0;}
                if(scenario=="fallback-budget"){
                    auto bad=hit;bad["artist-credit"]=credits({"Other"},{});rows={bad,bad,bad,bad,bad};if(offset==5)rows[4]=hit;count=100;
                }
            }
            response={{"recordings",rows},{"count",count},{"offset",offset}};
        }else if(path.startsWith("/mb/recording/")){++lookups;response=hit;if(scenario=="fallback-cancel")response["title"]="Next";}
        else if(path.startsWith("/mb/artist/"))response={};
        else{++artwork;QFAIL("Unconfirmed recording must not request artwork");}
        const auto bytes=jsonBytes(response);http.respond(socket,bytes,bytes.size(),status,"application/json");socket->disconnectFromHost();
    };
    const auto input=performer+" - "+title;resolver->resolveTrack(input);
    using M=music_data::Track::MetadataState;
    if(scenario=="fallback-cancel"){
        QTRY_VERIFY(alternativeQueued);const auto old=resolver->token();resolver->resolveTrack("Artist - Next");
        emit resolver->findChild<music_data::MusicBrainzClient *>()->searchFinished(old,{{"recordings",second}});
        QTRY_COMPARE_WITH_TIMEOUT(latest.metadataState,M::Matched,6000);QCOMPARE(latest.title,QString("Next"));QCOMPARE(searches,2);
    }else{
        const auto expected=scenario=="wrong-artist"||scenario=="wrong-version"||scenario=="fallback-rejected-empty"||scenario=="soundtrack-source-mismatch"||scenario=="soundtrack-live"?M::NoMatch:scenario=="fallback-empty"?M::NoResults:
            scenario=="fallback-budget"||scenario=="soundtrack-ambiguous"?M::Ambiguous:scenario=="fallback-memory"?M::Incomplete:
            scenario=="fallback-timeout"||scenario=="fallback-deadline"||scenario=="fallback-429"||scenario=="fallback-503"?M::RequestError:M::Matched;
        QTRY_COMPARE_WITH_TIMEOUT(latest.metadataState,expected,7000);
        if(expected==M::Matched){QCOMPARE(latest.recordingId,hit["id"].toString());QCOMPARE(lookups,1);QVERIFY(latest.album.isEmpty());}
        else {QCOMPARE(lookups,0);QVERIFY(latest.recordingId.isEmpty());}
        if(scenario=="pedro"){
            QCOMPARE(searches,2);QCOMPARE(decisions.first()["rejected"].toObject()["version"].toInt(),1);
            QCOMPARE(decisions.last()["accepted"].toInt(),1);QCOMPARE(decisions.last()["rejected"].toObject()["artist"].toInt(),3);
            QCOMPARE(decisions.last()["rejected"].toObject()["version"].toInt(),1);QCOMPARE(decisions.last()["totalExamined"].toInt(),6);
        }
        if(fallback)QCOMPARE(searches,scenario=="fallback-budget"?3:scenario=="fallback-deadline"?1:2);
        if(scenario=="soundtrack-recorded")QCOMPARE(searches,2);
        if(scenario=="fallback-memory")QVERIFY(decisions.last()["memoryLimit"].toBool());
        if(scenario=="fallback-rejected-empty"){
            QCOMPARE(decisions.last()["outcome"].toString(),QString("all-rejected"));QCOMPARE(decisions.last()["totalExamined"].toInt(),1);
            QVERIFY(latest.metadataError.contains("1"));
        }
        if(scenario=="fallback-deadline")QVERIFY(latest.metadataError.contains("time budget"));
        if(expected!=M::Matched&&scenario!="fallback-timeout"&&scenario!="fallback-deadline"){
            const auto requests=http.requestCount();resolver->cancel();resolver->resolveTrack(input);QTRY_COMPARE(latest.metadataState,expected);QCOMPARE(http.requestCount(),requests);
        }
    }
    QCOMPARE(artwork,0);QVERIFY(searches<=3);for(int i=1;i<starts.size();++i)QVERIFY(starts[i]-starts[i-1]>=900);
    resolver->cancel();QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testAlbumTableSelection_data()
{
    QTest::addColumn<int>("themeType");
    for (auto type : themeTypes())
        QTest::newRow(QMetaEnum::fromType<Theme::Type>().valueToKey(int(type))) << int(type);
}
void TuneScapeTests::testAlbumTableSelection()
{
    QFETCH(int,themeType);AppearanceGuard appearance;Theme theme(*qApp);QVERIFY(theme.applyTheme(Theme::Type(themeType)));
    QTemporaryDir directory;QVERIFY(directory.isValid());TestHttpServer http;QVERIFY(http.listen());
    const QString a="00000000-0000-0000-0000-000000000101",b="00000000-0000-0000-0000-000000000102";
    const auto longTitle=QString("A long album title that must remain readable after clicking the selected row");
    const auto version=QString("studio recording with additional catalogue disambiguation and mastering notes");
    auto one=recording("Song");one["disambiguation"]="studio recording";
    auto two=one;two["id"]="00000000-0000-0000-0000-000000000104";
    one["releases"]=QJsonArray{QJsonObject{{"release-group",QJsonObject{{"id",a},{"title",longTitle},{"primary-type","Album"}}}}};
    two["releases"]=QJsonArray{QJsonObject{{"release-group",QJsonObject{{"id",b},{"title","Second album"},{"primary-type","Album"}}}}};
    auto resolver=std::make_unique<music_data::ResolverService>(new music_data::MusicBrainzClient(nullptr,http.url("/mb/")),
        new music_data::CoverArtClient(nullptr,http.url("/cover/")),new music_data::ExternalLinksClient,nullptr,5000,directory.filePath("choices.json"));
    music_data::Track latest;connect(resolver.get(),&music_data::ResolverService::trackReady,this,[&](auto track){latest=track;});
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target){
        const auto path=QUrl::fromEncoded(target).path();QByteArray bytes;QByteArray type="application/json";
        if(path=="/mb/recording")bytes=jsonBytes({{"count",2},{"recordings",QJsonArray{one,two}}});
        else if(path.startsWith("/release-group/"))bytes=jsonBytes({{"images",QJsonArray{QJsonObject{{"front",true},{"image",http.url(path.endsWith(a)?"/a.png":"/b.png").toString()}}}}});
        else {bytes=imageFixture({100,100},path=="/a.png"?Qt::blue:Qt::green);type="image/png";}
        QTimer::singleShot(80,socket,[&,socket,bytes,type]{http.respond(socket,bytes,bytes.size(),"200 OK",type);socket->disconnectFromHost();});
    };
    resolver->resolveTrack("Artist - Song");QTRY_COMPARE(latest.albumCandidates.size(),2);QTRY_VERIFY(!latest.candidatesLoading);
    for(auto &candidate:latest.albumCandidates)candidate.version=version;
    IconLoader images;QPointer<AlbumSelectionDialog> dialog=new AlbumSelectionDialog(resolver.get(),&images,latest);dialog->open();
    QCOMPARE(dialog->windowTitle(), QStringLiteral("Select album"));
    auto *table=dialog->findChild<QTableWidget *>("albumCandidates");QVERIFY(table);QTest::qWait(40);
    const auto click=table->visualItemRect(table->item(1,5)).center();QTest::mouseClick(table->viewport(),Qt::LeftButton,Qt::NoModifier,click);
    QCOMPARE(table->currentRow(),1);QCOMPARE(table->selectedItems().size(),6);
    QTRY_VERIFY(!table->item(1,0)->icon().isNull());QCOMPARE(table->currentRow(),1);QCOMPARE(table->selectedItems().size(),6);
    QCOMPARE(table->item(0,0)->text(),longTitle);QVERIFY(table->item(0,0)->toolTip().contains(longTitle));
    QCOMPARE(table->item(1,5)->text(),QString("Available"));QCOMPARE(table->item(1,4)->text(),version);
    QTest::keyClick(table,Qt::Key_F2);QVERIFY(table->findChildren<QLineEdit *>().isEmpty());
    saveAppearance(*dialog,"album-table-"+QString::number(themeType));
    QCOMPARE(table->editTriggers(),QAbstractItemView::NoEditTriggers);QCOMPARE(table->selectionBehavior(),QAbstractItemView::SelectRows);
    QVERIFY(contrast(table->palette().color(QPalette::HighlightedText),table->palette().color(QPalette::Highlight))>=4.5);
    for(int column=0;column<6;++column)QVERIFY(!(table->item(1,column)->flags()&Qt::ItemIsEditable));
    QVERIFY(table->columnWidth(0)>table->columnWidth(4));QVERIFY(table->columnWidth(4)<=140);
    // A selected cell must not acquire a separate button-like focus frame.
    QImage focused(180,56,QImage::Format_ARGB32_Premultiplied);focused.fill(Qt::transparent);auto unfocused=focused;
    QStyleOptionViewItem option;option.initFrom(table);option.widget=table;option.rect=focused.rect();option.state|=QStyle::State_Selected;option.state&=~QStyle::State_HasFocus;
    {QPainter painter(&unfocused);table->itemDelegate()->paint(&painter,option,table->model()->index(1,5));}
    option.state|=QStyle::State_HasFocus;
    {QPainter painter(&focused);table->itemDelegate()->paint(&painter,option,table->model()->index(1,5));}
    QCOMPARE(focused,unfocused);dialog->reject();resolver->cancel();QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testNormanMetadata_data()
{
    QTest::addColumn<QString>("scenario");
    for(const auto *row:{"exact","undotted","spaced","missing-cover","caa-503","image-error","links-503","pending",
        "distinct-plus","distinct-hyphen","live-version","search-503"})QTest::newRow(row)<<QString(row);
}
void TuneScapeTests::testNormanMetadata()
{
    QFETCH(QString,scenario);AppearanceGuard appearance;QTemporaryDir directory;QVERIFY(directory.isValid());
    const auto searchFile=QFINDTESTDATA("fixtures/musicbrainz/norman-search.json");
    const auto lookupFile=QFINDTESTDATA("fixtures/musicbrainz/norman-recording.json");
    const auto coverFile=QFINDTESTDATA("fixtures/musicbrainz/norman-cover.json");
    const auto emptyFile=QFINDTESTDATA("fixtures/musicbrainz/norman-spaced-empty.json");
    QVERIFY(!searchFile.isEmpty()&&!lookupFile.isEmpty()&&!coverFile.isEmpty()&&!emptyFile.isEmpty());
    auto search=QJsonDocument::fromJson(fileContents(searchFile)).object();
    auto lookup=QJsonDocument::fromJson(fileContents(lookupFile)).object();
    auto cover=QJsonDocument::fromJson(fileContents(coverFile)).object();
    const auto recordingId=lookup["id"].toString();
    const auto groupId=lookup["releases"].toArray().first().toObject()["release-group"].toObject()["id"].toString();
    const auto album=lookup["releases"].toArray().first().toObject()["release-group"].toObject()["title"].toString();
    QCOMPARE(groupId,QString("ae259dbd-b97f-4085-9983-be735184f53d"));QVERIFY(!album.isEmpty());
    QString title=scenario=="undotted"?"LA Chill":scenario=="spaced"?"L. A. Chill":"L.A. Chill";
    const bool rejected=scenario=="distinct-plus"||scenario=="distinct-hyphen"||scenario=="live-version";
    if(rejected){
        title=scenario=="distinct-plus"?"AB Chill":scenario=="distinct-hyphen"?"LA Chill":"L.A. Chill";
        lookup["title"]=scenario=="distinct-plus"?"A+B Chill":scenario=="distinct-hyphen"?"L-A Chill":"L.A. Chill (Live)";
        auto rows=search["recordings"].toArray();auto record=rows[0].toObject();record["title"]=lookup["title"];rows[0]=record;search["recordings"]=rows;
    }
    TestHttpServer http;QVERIFY(http.listen());auto resolver=std::make_unique<music_data::ResolverService>(
        new music_data::MusicBrainzClient(nullptr,http.url("/mb/"),3000),new music_data::CoverArtClient(nullptr,http.url("/cover/"),3000),
        new music_data::ExternalLinksClient,nullptr,10000,directory.filePath("choices.json"));
    QMainWindow window;Ui::MainWindow ui;ui.setupUi(&window);IconLoader images;TrackView view(&ui,nullptr,&images);
    connect(resolver.get(),&music_data::ResolverService::trackReady,&view,&TrackView::setTrack);
    music_data::Track latest;bool settled=false;QStringList publishedAlbums;
    connect(resolver.get(),&music_data::ResolverService::trackReady,this,[&](const auto &track){latest=track;publishedAlbums.append(ui.album->text());});
    connect(resolver.get(),&music_data::ResolverService::diagnostic,this,[&](auto,const auto &event){if(event["phase"]=="result")settled=event["stage"]=="idle";});
    QPointer<QTcpSocket> heldCover,heldLinks;int searches=0,covers=0,fallbacks=0;bool linksFinished=false;
    connect(resolver->findChild<music_data::ExternalLinksClient *>(),&music_data::ExternalLinksClient::linksReady,this,[&]{linksFinished=true;});
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target){
        const auto path=QUrl::fromEncoded(target).path();QJsonObject json;QByteArray status="200 OK";
        if(path=="/mb/recording"){
            ++searches;json=search;
            if(scenario=="spaced"){
                const auto query=QUrlQuery(QUrl::fromEncoded(target)).queryItemValue("query",QUrl::FullyDecoded);
                if(searches==1)json=QJsonDocument::fromJson(fileContents(emptyFile)).object();
                else QVERIFY(query.contains("recording:\"LA Chill\""));
            }
            if(scenario=="search-503")status="503 Unavailable";
        }
        else if(path.startsWith("/mb/recording/"))json=lookup;
        else if(path.startsWith("/mb/artist/")){
            if(scenario=="pending"){heldLinks=socket;return;}
            if(scenario=="links-503")status="503 Unavailable";
        }else if(path.startsWith("/release-group/")){
            ++covers;QCOMPARE(path,QString("/release-group/")+groupId);
            if(scenario=="pending"){heldCover=socket;return;}
            if(scenario=="missing-cover")status="404 Missing";
            if(scenario=="caa-503")status="503 Unavailable";
            json=cover;auto pictures=json["images"].toArray();
            for(int i=0;i<pictures.size();++i){auto picture=pictures[i].toObject();picture["image"]=http.url("/image.png").toString();picture["thumbnails"]=QJsonObject{{"250",http.url("/image.png").toString()}};pictures[i]=picture;}
            json["images"]=pictures;
        }else if(path.startsWith("/cover/")){
            QCOMPARE(scenario,QString("missing-cover"));
            QCOMPARE(path,QString("/cover/bbf39dcc-6815-4996-b7d4-b7f66eb642f7"));
            ++fallbacks;
            status="404 Missing";
        }else if(path=="/image.png"){
            const auto bytes=imageFixture({160,80},Qt::blue);http.respond(socket,bytes,bytes.size(),scenario=="image-error"?"500 Broken":"200 OK","image/png");socket->disconnectFromHost();return;
        }else{QFAIL(qPrintable("Unexpected fixture URL: "+path));}
        const auto bytes=jsonBytes(json);http.respond(socket,bytes,bytes.size(),status,"application/json");socket->disconnectFromHost();
    };
    resolver->resolveTrack("Norman Brown - "+title);
    using M=music_data::Track::MetadataState;using C=music_data::Track::CoverState;
    if(rejected||scenario=="search-503"){
        QTRY_COMPARE(latest.metadataState,rejected?M::NoMatch:M::RequestError);QVERIFY(latest.album.isEmpty());QVERIFY(ui.album->text().isEmpty());QCOMPARE(covers,0);
    }else{
        QTRY_COMPARE(latest.album,album);QCOMPARE(ui.album->text(),album);QCOMPARE(latest.recordingId,recordingId);
        QCOMPARE(latest.releaseGroupId,groupId);QVERIFY(latest.releaseId.isEmpty());QVERIFY(latest.releaseDate.isEmpty());
        if(scenario=="pending"){
            QTRY_VERIFY(heldCover&&heldLinks);QCOMPARE(latest.coverState,C::Pending);QVERIFY(publishedAlbums.contains(album));
            const QByteArray error="{\"error\":\"optional service unavailable\"}";
            for(auto *socket:{heldCover.data(),heldLinks.data()}){http.respond(socket,error,error.size(),"503 Unavailable","application/json");socket->disconnectFromHost();}
        }
        QTRY_VERIFY(settled);QTRY_VERIFY(linksFinished);QCOMPARE(ui.album->text(),album);QCOMPARE(latest.album,album);QCOMPARE(latest.metadataState,M::Matched);
        if(scenario=="missing-cover"){QCOMPARE(latest.coverState,C::Unavailable);QCOMPARE(fallbacks,1);}
        else if(scenario=="caa-503"||scenario=="pending")QCOMPARE(latest.coverState,C::RequestError);
        else if(scenario=="image-error"){QTRY_VERIFY(ui.description->toPlainText().contains("could not be downloaded"));QCOMPARE(ui.album->text(),album);}
        else QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue));
        QCOMPARE(searches,scenario=="spaced"?2:1); // Keep the existing bounded fallback, compact its dotted initialism.
    }
    resolver->cancel();QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testMetadataNetworkTrace()
{
    TestHttpServer http;QVERIFY(http.listen());music_data::JsonRequestQueue queue(0,1500);QSignalSpy trace(&queue,&music_data::JsonRequestQueue::diagnostic);
    QObject receiver;int completed=0;const QByteArray body="{\"ok\":true}";
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target){if(target=="/hold")return;http.respond(socket,body,body.size(),"200 OK","application/json");socket->disconnectFromHost();};
    auto done=[&](auto,const auto &result){QCOMPARE(result.status,200);QCOMPARE(result.networkError,0);++completed;};
    queue.request(http.url("/data"),&receiver,1,done);queue.request(http.url("/data"),&receiver,2,done);
    QTRY_COMPARE(completed,2);QCOMPARE(http.requestCount(),1);QCOMPARE(trace.size(),1);
    const auto event=trace[0][1].toJsonObject();QCOMPARE(event["phase"].toString(),QString("http"));QCOMPARE(trace[0][2].toByteArray(),body);
    QVERIFY(event["userAgent"].toString().contains("https://github.com/grzesiekkedzior/TuneScape"));QVERIFY(!event["userAgent"].toString().contains('@'));
    queue.request(http.url("/data"),&receiver,3,done);QTRY_COMPARE(completed,3);QCOMPARE(http.requestCount(),1);QCOMPARE(trace.last()[1].toJsonObject()["phase"].toString(),QString("cache"));
    queue.request(http.url("/hold"),&receiver,4,done);QTRY_VERIFY(http.client("/hold"));queue.cancel();
    QCOMPARE(trace.last()[1].toJsonObject()["phase"].toString(),QString("cancelled"));QCOMPARE(completed,3);
    bool observed=false;connect(&queue,&music_data::JsonRequestQueue::diagnostic,&receiver,[&](auto,const auto &e,const auto &){
        if(e["phase"]=="http"&&QUrl(e["url"].toString()).path()=="/reentrant"){observed=true;queue.cancel();}
    });
    queue.request(http.url("/reentrant"),&receiver,5,done);QTRY_VERIFY(observed);QCOMPARE(completed,3);QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testMetadataDebugLog()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QDir logs(directory.filePath("logs"));
    const QString path = logs.filePath("musicbrainz.log");
    music_data::MetadataDebugLog log;
    QVERIFY(!log.enableFromArguments({"TuneScape"}, directory.path()));
    log.write("resolver", 17, {{"phase", "disabled"}});
    QVERIFY(!logs.exists());
    QVERIFY(log.enableFromArguments({"TuneScape", "--metadata-debug"}, directory.path()));
    log.write("json-transport", 17, {
        {"url", "https://user:never-store-password@musicbrainz.org/ws/2/recording?key=never-store-query#never-store-fragment"},
        {"finalUrl", "https://cdn.test/never-store-signed-path?access_token=never-store-cdn"},
        {"error", "Redirected to https://user:never-store-embedded@cdn.test/secret?key=never-store-query"},
        {"metadataError", "Error transferring https://musicbrainz.org/ws/2/recording?query=recording:%22private never-store-unescaped query%22 - server replied with status code 503"},
        {"redirects", QJsonArray{"https://cdn.test/never-store-redirect"}},
        {"Authorization", "Bearer never-store-authorization"},
        {"password", "never-store-field"},
        {"rawIcy", "StreamTitle='Krzysztof Krawczyk - Bo jesteś ty'; StreamUrl='https://radio.test/?key=never-store-icy';"},
        {"message", "Authorization: Basic never-store-header"},
        {"protocol", "HTTP/2"}, {"elapsedMs", 21}
    });
    auto contents = fileContents(path);
    const auto records = contents.trimmed().split('\n');
    QCOMPARE(records.size(), 2);
    QVERIFY(!contents.contains("never-store"));
    const auto event = QJsonDocument::fromJson(records.last()).object();
    QCOMPARE(event["url"].toString(), QString("https://musicbrainz.org/ws/2/recording"));
    QCOMPARE(event["finalUrl"].toString(), QString("https://cdn.test"));
    QCOMPARE(event["metadataError"].toString(), QString("Error transferring [URL] - server replied with status code 503"));
    QCOMPARE(event["track"].toString(), QString("17"));
    QCOMPARE(event["elapsedMs"].toInt(), 21);
    QVERIFY(event["rawIcy"].toString().contains(QStringLiteral("Bo jesteś ty")));
    QVERIFY(!event["session"].toString().isEmpty());
    QVERIFY(QDateTime::fromString(event["utc"].toString(), Qt::ISODateWithMs).isValid());

    // Cross the production threshold several times and check each file,
    // including the final complete line after successive rotations.
    const QString payload(4000, QLatin1Char('x'));
    for (int row = 0; row < 4100; ++row)
        log.write("resolver", 17, {{"row", row}, {"message", payload}});
    QCOMPARE(logs.entryList(QDir::Files), (QStringList{"musicbrainz.log", "musicbrainz.log.1", "musicbrainz.log.2"}));
    for (const auto &name : logs.entryList(QDir::Files)) {
        const QFileInfo info(logs.filePath(name));
        QVERIFY(info.size() > 0);
        QVERIFY(info.size() <= music_data::MetadataDebugLog::MaxFileSize);
        contents = fileContents(info.absoluteFilePath());
        QVERIFY(contents.endsWith('\n'));
        QVERIFY(QJsonDocument::fromJson(contents.trimmed().split('\n').last()).isObject());
    }
    contents = fileContents(path);
    QCOMPARE(QJsonDocument::fromJson(contents.trimmed().split('\n').last()).object()["row"].toInt(), 4099);
}

void TuneScapeTests::testNetworkRetry_data()
{
    QTest::addColumn<QList<int>>("statuses");
    QTest::addColumn<int>("count");
    QTest::addColumn<int>("finalStatus");
    QTest::newRow("503-200") << QList<int>{503, 200} << 2 << 200;
    QTest::newRow("503-503-200") << QList<int>{503, 503, 200} << 3 << 200;
    QTest::newRow("exhausted") << QList<int>{503, 503, 503, 200} << 3 << 503;
    QTest::newRow("503-then-terminal-404") << QList<int>{503, 404, 200} << 2 << 404;
    QTest::newRow("429-502-200") << QList<int>{429, 502, 200} << 3 << 200;
    QTest::newRow("504-200") << QList<int>{504, 200} << 2 << 200;
    QTest::newRow("timeout-200") << QList<int>{0, 200} << 2 << 200;
    QTest::newRow("interrupted-200") << QList<int>{-1, 200} << 2 << 200;
    QTest::newRow("400") << QList<int>{400, 200} << 1 << 400;
    QTest::newRow("401") << QList<int>{401, 200} << 1 << 401;
    QTest::newRow("403") << QList<int>{403, 200} << 1 << 403;
    QTest::newRow("404") << QList<int>{404, 200} << 1 << 404;
    QTest::newRow("empty-success") << QList<int>{200, 200} << 1 << 200;
}

void TuneScapeTests::testNetworkRetry()
{
    QFETCH(QList<int>, statuses);
    QFETCH(int, count);
    QFETCH(int, finalStatus);
    using Queue = music_data::JsonRequestQueue;
    TestHttpServer http;
    QVERIFY(http.listen());
    QTemporaryDir diagnostics;
    QVERIFY(diagnostics.isValid());
    auto &logger = NetworkErrorLog::instance();
    logger.initialize(diagnostics.path());
    struct Finally { NetworkErrorLog &log; ~Finally() { log.shutdown(); } } guard{logger};
    Queue queue(35, 120, {3, 2400, 75, 12}, NetworkErrorLog::Component::MusicBrainzClient);
    QSignalSpy retry(&queue, &Queue::retryScheduled);
    QElapsedTimer clock;
    clock.start();
    QList<qint64> arrivals;
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &) {
        const auto status = statuses.value(arrivals.size(), 500);
        arrivals.append(clock.elapsed());
        if (status == 0)
            return;
        const QByteArray json = status == 200 ? "{\"recordings\":[]}" : "{}";
        http.respond(socket, json, status < 0 ? 65536 : json.size(),
                     QByteArray::number(status < 0 ? 200 : status) + " Test", "application/json");
        socket->disconnectFromHost();
    };
    QObject first, second;
    QList<int> completed;
    auto result = [&](auto, const auto &response) { completed.append(response.status); };
    queue.request(http.url("/job"), &first, 1, result);
    if (count > 1) {
        QTRY_VERIFY(!retry.isEmpty());
        queue.request(http.url("/job"), &second, 2, result);
    }
    QTRY_COMPARE(completed.size(), count > 1 ? 2 : 1);
    QCOMPARE(arrivals.size(), count);
    QCOMPARE(completed.first(), finalStatus);
    QCOMPARE(completed.last(), finalStatus);
    for (qsizetype i = 1; i < arrivals.size(); ++i) {
        const auto floor = statuses.at(i - 1) == 429 || statuses.at(i - 1) == 503 ? 75 : 35;
        QVERIFY2(arrivals[i] - arrivals[i - 1] >= floor - 5, "Retry bypassed pacing or backoff");
    }
    queue.request(http.url("/job"), &first, 3, result);
    QTRY_COMPARE(completed.size(), count > 1 ? 3 : 2);
    QCOMPARE(arrivals.size(), count); // The shared final result, not an intermediate failure, is cached.
    logger.flush();
    const auto trace = fileContents(diagnostics.filePath("logs/network-errors.log"));
    QCOMPARE(trace.contains("\"event\":\"retry-scheduled\""), count > 1);
    QCOMPARE(trace.contains("\"event\":\"retry-recovered\""), count > 1 && finalStatus == 200);
    QVERIFY(!trace.contains("\"event\":\"recovered\""));
    QCOMPARE(trace.contains("\"event\":\"retry-exhausted\""), count == 3 && finalStatus == 503);
    QCOMPARE(trace.contains("\"event\":\"retry-finished\""), count > 1 && finalStatus == 404);
}

void TuneScapeTests::testMusicBrainzRequestPacing()
{
    TestHttpServer server;
    QVERIFY(server.listen());
    using Queue = music_data::JsonRequestQueue;
    music_data::MusicBrainzClient client(nullptr, server.url("/mb/"), 2000, {3, 14000, 20, 0});
    music_data::ExternalLinksClient links;
    links.useQueue(&client.requests(), client.baseUrl());
    QSignalSpy searches(&client, &music_data::MusicBrainzClient::searchFinished);
    QSignalSpy lookup(&client, &music_data::MusicBrainzClient::lookupFinished);
    QSignalSpy group(&client, &music_data::MusicBrainzClient::groupFinished);
    QSignalSpy relations(&links, &music_data::ExternalLinksClient::linksReady);
    QSignalSpy wire(&client.requests(), &Queue::diagnostic);
    QElapsedTimer clock;
    clock.start();
    QList<qint64> times;
    QList<QByteArray> targets;
    int pages = 0;
    server.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        times.append(clock.nsecsElapsed());
        targets.append(target);
        if (target.startsWith("/mb/recording/")) {
            socket->write("HTTP/1.1 302 Found\r\nLocation: /canonical\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else {
            const bool fail = target.contains("offset=5") && ++pages == 1;
            server.respond(socket, "{}", 2, fail ? "503 Unavailable" : "200 OK", "application/json");
        }
        socket->disconnectFromHost();
    };
    client.searchRecording("Artist - One", 1);
    client.searchRecording("Artist - One", 2); // Coalesces while the first request is in flight.
    client.searchRecordingPage("Artist - One", 5, 3);
    client.getRecordingByID(RecordingId, 4);
    client.getReleaseGroupByID(ReleaseId, 5);
    links.getInfoByMbid(ArtistId, 6);
    QTRY_COMPARE_WITH_TIMEOUT(searches.size(), 3, 13000);
    QTRY_COMPARE_WITH_TIMEOUT(lookup.size(), 1, 13000);
    QTRY_COMPARE(group.size(), 1);
    QTRY_COMPARE(relations.size(), 1);
    QCOMPARE(times.size(), 7);
    QCOMPARE(server.requestCount("/canonical"), 1);
    QCOMPARE(pages, 2);
    QList<double> gaps;
    for (qsizetype i = 0; i < times.size(); ++i) {
        const auto header = server.request(targets.at(i)).toLower();
        QVERIFY(header.contains("user-agent: tunescape/7.0.0 (https://github.com/grzesiekkedzior/tunescape)\r\n"));
        if (i) {
            const auto gap = (times.at(i) - times.at(i - 1)) / 1.e6;
            gaps.append(gap);
            QVERIFY2(gap >= 980, "Queue started a request outside the 1 s pacing interval");
        }
    }
    qInfo() << "MusicBrainz server-side request gaps in ms:" << gaps;
    QVERIFY(std::any_of(wire.cbegin(), wire.cend(), [](const auto &row) { return row.at(1).toJsonObject()["willRedirect"].toBool(); }));
}

void TuneScapeTests::testMusicBrainzProcessScope()
{
    using Queue = music_data::JsonRequestQueue;
    const auto childTarget = qEnvironmentVariable("TUNESCAPE_MB_AUDIT_CHILD_URL");
    if (!childTarget.isEmpty()) {
        Queue queue(1000, 600, {1, 850, 30000, 0}, NetworkErrorLog::Component::MusicBrainzClient,
                    nullptr, qEnvironmentVariable("TUNESCAPE_MB_AUDIT_BACKOFF_FILE"));
        QObject receiver;
        bool complete = false;
        queue.request(QUrl(childTarget), &receiver, 1, [&](auto, const auto &) { complete = true; });
        QTRY_VERIFY(complete);
        return;
    }
    TestHttpServer server;
    QVERIFY(server.listen());
    QTemporaryDir state;
    QVERIFY(state.isValid());
    const auto backoff = state.filePath("cooldown");
    QElapsedTimer clock;
    clock.start();
    QList<qint64> starts;
    server.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        starts.append(clock.elapsed());
        server.respond(socket, "{}", 2, target == "/throttle" ? "503 Unavailable" : "200 OK", "application/json");
        socket->disconnectFromHost();
    };
    auto launch = [&](QProcess &child, const QString &target) {
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("TUNESCAPE_MB_AUDIT_CHILD_URL", server.url(target).toString());
        env.insert("TUNESCAPE_MB_AUDIT_BACKOFF_FILE", backoff);
        child.setProcessEnvironment(env);
        child.start(QCoreApplication::applicationFilePath(), {"testMusicBrainzProcessScope"});
    };
    QProcess first, second;
    launch(first, "/first");
    launch(second, "/second");
    QTRY_VERIFY(first.state() == QProcess::NotRunning && second.state() == QProcess::NotRunning);
    QCOMPARE(first.exitCode(), 0);
    QCOMPARE(second.exitCode(), 0);
    QCOMPARE(starts.size(), 2);
    qInfo() << "Loopback gap between independent TuneScape client processes in ms:" << starts.at(1) - starts.at(0);
    QProcess throttled;
    launch(throttled, "/throttle");
    QTRY_COMPARE(throttled.state(), QProcess::NotRunning);
    QCOMPARE(throttled.exitCode(), 0);
    QCOMPARE(server.requestCount("/throttle"), 1);
    const auto deadline = fileContents(backoff).trimmed().toLongLong();
    QVERIFY(deadline - QDateTime::currentMSecsSinceEpoch() >= 28000);
    QProcess restarted;
    launch(restarted, "/after-restart");
    QTRY_COMPARE(restarted.state(), QProcess::NotRunning);
    QCOMPARE(restarted.exitCode(), 0);
    QCOMPARE(server.requestCount("/after-restart"), 0);
    QVERIFY(writeFixture(backoff, QByteArray::number(QDateTime::currentMSecsSinceEpoch() - 100)));
    QProcess expired;
    launch(expired, "/after-expiry");
    QTRY_COMPARE(expired.state(), QProcess::NotRunning);
    QCOMPARE(expired.exitCode(), 0);
    QCOMPARE(server.requestCount("/after-expiry"), 1);
}

void TuneScapeTests::testImageNegativeCacheAudit()
{
    using Log = NetworkErrorLog;
    QTemporaryDir logs;
    QVERIFY(logs.isValid());
    auto &logger = Log::instance();
    logger.initialize(logs.path());
    struct Finally { Log &log; ~Finally() { log.shutdown(); } } guard{logger};
    TestHttpServer server;
    QVERIFY(server.listen());
    IconLoader loader(nullptr, 32 * 1024, 70, {350, 240, 100});
    const auto png = imageFixture({16, 16}, Qt::blue);
    const auto corrupt = png.left(30); // Recognizable PNG, truncated before valid image data.
    const QByteArray html = "<!doctype html><html>do-not-log-the-body</html>";
    server.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        if (target == "/timeout" && server.requestCount(target) == 1)
            return;
        if (target == "/limited" && server.requestCount(target) == 1)
            socket->write("HTTP/1.1 503 Unavailable\r\nRetry-After: 1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        else if (target.startsWith("/missing/"))
            server.respond(socket, "", 0, "404 Not Found");
        else if (target == "/bad?token=masked" && server.requestCount(target) == 1)
            server.respond(socket, html, html.size(), "200 OK", "text/html; charset=do-not-log-mime-parameter");
        else if (target == "/corrupt")
            server.respond(socket, corrupt, corrupt.size(), "200 OK", "image/png");
        else
            server.respond(socket, png, png.size(), "200 OK", "image/png");
        socket->disconnectFromHost();
    };
    QObject receiver;
    auto request = [&](const QString &path, int &completed, bool &ready) {
        loader.request(server.url(path), {16, 16}, 1, &receiver, [&](auto, const auto &image) {
            ready = !image.isNull();
            ++completed;
        });
    };
    int completed = 0;
    bool ready = true;
    request("/bad?token=masked", completed, ready);
    QTRY_COMPARE(completed, 1);
    QVERIFY(!ready);
    request("/bad?token=masked", completed, ready);
    QTRY_COMPARE(completed, 2);
    QVERIFY(!ready);
    QCOMPARE(server.requestCount("/bad?token=masked"), 1);
    request("/corrupt", completed, ready);
    QTRY_COMPARE(completed, 3);
    QVERIFY(!ready);
    request("/healthy", completed, ready);
    QTRY_COMPARE(completed, 4);
    QVERIFY(ready); // Different resource on the same host.
    QTest::qWait(360);
    request("/bad?token=masked", completed, ready);
    QTRY_COMPARE(completed, 5);
    QVERIFY(ready);
    QCOMPARE(server.requestCount("/bad?token=masked"), 2);
    request("/timeout", completed, ready);
    QTRY_COMPARE(completed, 6);
    QVERIFY(!ready);
    request("/timeout", completed, ready);
    QTRY_COMPARE(completed, 7);
    QCOMPARE(server.requestCount("/timeout"), 1);
    QTest::qWait(250);
    request("/timeout", completed, ready);
    QTRY_COMPARE(completed, 8);
    QVERIFY(ready);
    request("/limited", completed, ready);
    QTRY_COMPARE(completed, 9);
    QVERIFY(!ready);
    QTest::qWait(180);
    request("/limited", completed, ready);
    QTRY_COMPARE(completed, 10);
    QCOMPARE(server.requestCount("/limited"), 1);
    QTest::qWait(850);
    request("/limited", completed, ready);
    QTRY_COMPARE(completed, 11);
    QVERIFY(ready);
    QCOMPARE(server.requestCount("/limited"), 2);
    logger.flush();
    const auto records = fileContents(logs.filePath("logs/network-errors.log"));
    QVERIFY(records.contains("html-instead-of-image"));
    QVERIFY(records.contains("invalid-image-data"));
    QVERIFY(records.contains("\"contentType\":\"text/html\""));
    QVERIFY(records.contains("\"responseBytes\":" + QByteArray::number(html.size())));
    QVERIFY(records.contains("\"retryAfterMs\":1000"));
    QVERIFY(!records.contains("do-not-log") && !records.contains("token=masked"));

    // The existing budget is 128 KiB / at least 512 units per entry.
    IconLoader bounded(nullptr, 32 * 1024, 3000);
    int misses = 0;
    auto notFound = [&](const QString &path) {
        bounded.request(server.url(path), {16, 16}, 1, &receiver, [&](auto, const auto &pixmap) {
            QVERIFY(pixmap.isNull());
            ++misses;
        });
    };
    notFound("/missing/oldest");
    QTRY_COMPARE(misses, 1);
    for (int i = 0; i < 256; ++i)
        notFound(QString("/missing/%1").arg(i));
    QTRY_COMPARE_WITH_TIMEOUT(misses, 257, 12000);
    notFound("/missing/255");
    QTRY_COMPARE(misses, 258);
    QCOMPARE(server.requestCount("/missing/255"), 1);
    notFound("/missing/oldest");
    QTRY_COMPARE(misses, 259);
    QCOMPARE(server.requestCount("/missing/oldest"), 2);
}

void TuneScapeTests::testCleanIcyEofIsNotNetworkError()
{
    QTemporaryDir logs;
    QVERIFY(logs.isValid());
    auto &logger = NetworkErrorLog::instance();
    logger.initialize(logs.path());
    struct Finally { NetworkErrorLog &log; ~Finally() { log.shutdown(); } } guard{logger};
    TestHttpServer server;
    QVERIFY(server.listen());
    StreamReader reader;
    reader.startStreaming(server.url("/finite"), 1);
    QTRY_VERIFY(server.client("/finite"));
    QVERIFY(server.respond(server.client("/finite"), "sample", 6));
    server.client("/finite")->disconnectFromHost();
    QTRY_COMPARE(server.activeConnections(), 0);
    QTest::qWait(80);
    logger.flush();
    QVERIFY(!QFileInfo::exists(logs.filePath("logs/network-errors.log")));
}

void TuneScapeTests::testNetworkRetryCancellationAndDeadline()
{
    using Queue = music_data::JsonRequestQueue;
    TestHttpServer http;
    QVERIFY(http.listen());
    Queue queue(10, 1500, {3, 1800, 80, 0}, NetworkErrorLog::Component::MusicBrainzClient);
    QSignalSpy retry(&queue, &Queue::retryScheduled);
    QElapsedTimer clock;
    clock.start();
    qint64 first = -1, second = -1;
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        if (target == "/cancel" || target == "/orphan") {
            http.respond(socket, "{}", 2, "503 Test", "application/json");
        } else if (target == "/retry-after" && http.requestCount(target) == 1) {
            first = clock.elapsed();
            socket->write("HTTP/1.1 503 Unavailable\r\nRetry-After: 1\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
        } else if (target == "/long") {
            socket->write("HTTP/1.1 503 Unavailable\r\nRetry-After: 120\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
        } else {
            if (target == "/retry-after")
                second = clock.elapsed();
            http.respond(socket, "{}", 2, "200 OK", "application/json");
        }
        socket->disconnectFromHost();
    };
    QObject receiver;
    int callbacks = 0;
    auto count = [&](auto, const auto &) { ++callbacks; };
    queue.request(http.url("/cancel"), &receiver, 1, count);
    QTRY_COMPARE(retry.size(), 1);
    queue.cancel();
    auto orphan = std::make_unique<QObject>();
    queue.request(http.url("/orphan"), orphan.get(), 2, count);
    QTRY_COMPARE(retry.size(), 2);
    orphan.reset();
    queue.request(http.url("/retry-after"), &receiver, 3, count);
    QTRY_COMPARE(callbacks, 1);
    QVERIFY(second - first >= 995);
    QCOMPARE(http.requestCount("/cancel"), 1);
    QCOMPARE(http.requestCount("/orphan"), 1);
    queue.request(http.url("/long"), &receiver, 4, count);
    QTRY_COMPARE(callbacks, 2);
    QVERIFY(queue.backoffRemainingMs() > 110000);
    queue.request(http.url("/blocked"), &receiver, 5, count);
    QTRY_COMPARE_WITH_TIMEOUT(callbacks, 3, 2400);
    QCOMPARE(http.requestCount("/blocked"), 0);
    QCOMPARE(http.requestCount("/long"), 1);
}

static QSslConfiguration loopbackTlsConfiguration()
{
    // Self-signed 127.0.0.1 certificate. The key is public fixture data.
    const auto cert = QByteArrayLiteral(
        "-----BEGIN CERTIFICATE-----\n"
        "MIIBjzCCATSgAwIBAgIUGdEekQb+cUJbrpV7CjEv4hhgfSowCgYIKoZIzj0EAwIw\n"
        "FDESMBAGA1UEAwwJMTI3LjAuMC4xMB4XDTI2MTEyODE2MzYyM1oXDTM2MTEyNTE2\n"
        "MzYyM1owFDESMBAGA1UEAwwJMTI3LjAuMC4xMFkwEwYHKoZIzj0CAQYIKoZIzj0D\n"
        "AQcDQgAEW88gIIgOKPijzJK/DnXo/LndcBjIoD+6YydPSRVloKAZD7una5Qzm33C\n"
        "NuvBbBRu93Lyjb7idZP5ldVUkR2buaNkMGIwHQYDVR0OBBYEFGY7s7hcO0+pqTwZ\n"
        "DygwpnjHFqKnMB8GA1UdIwQYMBaAFGY7s7hcO0+pqTwZDygwpnjHFqKnMA8GA1Ud\n"
        "EwEB/wQFMAMBAf8wDwYDVR0RBAgwBocEfwAAATAKBggqhkjOPQQDAgNJADBGAiEA\n"
        "kHr6cTTdrUC6MfinXtYRNIhH5g9iFVfJ8l01U4uFfH8CIQCY01eTCWdEW8yNpGSk\n"
        "Nq0/yFBZs9aEI8iRrsWC8/PnaA==\n"
        "-----END CERTIFICATE-----\n");
    const auto key = QByteArrayLiteral(
        "-----BEGIN PRIVATE KEY-----\n"
        "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgivsjstQTvdlQk+rh\n"
        "Q7NMDc+Bm1em9tVUyZJh9hQ7Pj+hRANCAARbzyAgiA4o+KPMkr8Odej8ud1wGMig\n"
        "P7pjJ09JFWWgoBkPu6drlDObfcI268FsFG73cvKNvuJ1k/mV1VSRHZu5\n"
        "-----END PRIVATE KEY-----\n");
    auto config = QSslConfiguration::defaultConfiguration();
    config.setLocalCertificate(QSslCertificate(cert));
    config.setPrivateKey(QSslKey(key, QSsl::Ec));
    return config;
}

void TuneScapeTests::testNetworkRetryCertificate()
{
    if (!QSslSocket::supportsSsl())
        QSKIP("No SSL backend available");
    QSslServer server;
    const auto config = loopbackTlsConfiguration();
    QVERIFY(!config.localCertificate().isNull());
    QVERIFY(!config.privateKey().isNull());
    server.setSslConfiguration(config);
    QVERIFY(server.listen(QHostAddress::LocalHost));
    using Queue = music_data::JsonRequestQueue;
    Queue queue(0, 2500, {3, 7000, 50, 0}, NetworkErrorLog::Component::MusicBrainzClient);
    QSignalSpy attempts(&queue, &Queue::diagnostic);
    QSignalSpy retries(&queue, &Queue::retryScheduled);
    QObject receiver;
    int error = -1;
    queue.request(QUrl(QStringLiteral("https://127.0.0.1:%1/").arg(server.serverPort())), &receiver, 1,
                  [&](auto, const auto &result) { error = result.networkError; });
    QTRY_COMPARE(error, int(QNetworkReply::SslHandshakeFailedError));
    QCOMPARE(retries.size(), 0);
    QCOMPARE(attempts.size(), 1);
}

void TuneScapeTests::testRecordingRedirects_data()
{
    QTest::addColumn<QString>("scenario");
    for (const auto *name : {"http-http", "http-https", "https-https", "https-http", "chain", "loop"})
        QTest::newRow(name) << QString(name);
}

void TuneScapeTests::testRecordingRedirects()
{
    QFETCH(QString, scenario);
    const bool usesTls = scenario.contains("https") || scenario == "chain";
    const auto originalTls = QSslConfiguration::defaultConfiguration();
    const auto restoreTls = qScopeGuard([originalTls] { QSslConfiguration::setDefaultConfiguration(originalTls); });
    TestHttpServer http;
    QVERIFY(http.listen());
    auto tlsTransport = std::make_unique<QSslServer>();
    if (usesTls) {
        if (!QSslSocket::supportsSsl())
            QSKIP("No SSL backend for loopback TLS");
        const auto serverTls = loopbackTlsConfiguration();
        QVERIFY(!serverTls.localCertificate().isNull());
        QVERIFY(!serverTls.privateKey().isNull());
        tlsTransport->setSslConfiguration(serverTls);
        // Trust only the loopback fixture in this test; TLS and hostname checks stay on.
        auto trust = originalTls;
        trust.setCaCertificates({serverTls.localCertificate()});
        QSslConfiguration::setDefaultConfiguration(trust);
    }
    TestHttpServer https(std::move(tlsTransport));
    if (usesTls) QVERIFY(https.listen());
    const auto redirect = [](QTcpSocket *client, const QUrl &target) {
        client->write("HTTP/1.1 302 Found\r\nConnection: close\r\nContent-Length: 0\r\nLocation: "
                      + target.toEncoded() + "\r\n\r\n");
        client->disconnectFromHost();
    };
    const QByteArray audio("controlled audio payload");
    const bool targetTls = scenario.endsWith("-https") || scenario == "chain";
    const auto terminal = targetTls ? https.url("/audio") : http.url("/audio");
    QList<QByteArray> received;
    const auto onRequest = [&](QTcpSocket *client, const QByteArray &path) {
        received.append(path);
        if (path == "/start")
            redirect(client, scenario == "chain" ? http.url("/hop") : scenario == "loop" ? http.url("/start") : terminal);
        else if (path == "/hop")
            redirect(client, https.url("/second"));
        else if (path == "/second")
            redirect(client, terminal);
        else if (path == "/audio") {
            QVERIFY(TestHttpServer::respond(client, audio, audio.size()));
            client->disconnectFromHost();
        } else QFAIL("Unexpected redirect target");
    };
    http.onRequest = onRequest;
    https.onRequest = onRequest;
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    auto &log = NetworkErrorLog::instance();
    log.initialize(directory.path());
    const auto stopLog = qScopeGuard([&log] { log.shutdown(); });
    StreamRecorder recorder;
    QSignalSpy states(&recorder, &StreamRecorder::stateChanged);
    QSignalSpy completed(&recorder, &StreamRecorder::recordingFinished);
    QSignalSpy failed(&recorder, &StreamRecorder::recordingFailed);
    recorder.startRecording(scenario.startsWith("https") ? https.url("/start") : http.url("/start"),
                            "Redirect fixture", "MP3", directory.path());
    QTRY_COMPARE(recorder.state(), StreamRecorder::State::Idle);
    QTRY_COMPARE(http.activeConnections() + https.activeConnections(), 0);
    using S = StreamRecorder::State;
    QList<S> history;
    for (const auto &entry : states) history.append(entry.first().value<S>());
    if (scenario == "https-http" || scenario == "loop") {
        QCOMPARE(history, QList<S>({S::Starting, S::Stopping, S::Idle}));
        QCOMPARE(failed.size(), 1);
        QCOMPARE(completed.size(), 0);
        QCOMPARE(recorder.bytesWritten(), 0);
        QVERIFY(!QFile::exists(recorder.filePath()));
        QCOMPARE(received.count("/audio"), 0);
        log.shutdown();
        const auto logText = fileContents(directory.filePath("logs/network-errors.log"));
        QVERIFY(logText.contains("StreamRecorder"));
        if (scenario == "https-http") {
            QVERIFY(failed.first().first().toString().contains("HTTPS to unencrypted HTTP"));
            QVERIFY(logText.contains("InsecureRedirectError"));
            QCOMPARE(http.requestCount(), 0);
        } else {
            QVERIFY(logText.contains("TooManyRedirectsError"));
            QVERIFY(http.requestCount() >= 2 && http.requestCount() <= 51);
        }
    } else {
        QCOMPARE(history, QList<S>({S::Starting, S::Recording, S::Stopping, S::Idle}));
        QCOMPARE(failed.size(), 0);
        QCOMPARE(completed.size(), 1);
        QCOMPARE(recorder.bytesWritten(), audio.size());
        QCOMPARE(fileContents(recorder.filePath()), audio);
        QCOMPARE(QFileInfo(recorder.filePath()).suffix(), QString("mp3"));
        QCOMPARE(received.count("/audio"), 1);
        QCOMPARE(received.size(), scenario == "chain" ? 4 : 2);
    }
}

void TuneScapeTests::testMetadataRetryPartialPage_data()
{
    QTest::addColumn<bool>("recover");
    QTest::addColumn<bool>("changeTrack");
    QTest::newRow("recovered") << true << false;
    QTest::newRow("exhausted") << false << false;
    QTest::newRow("track-changed") << false << true;
}

void TuneScapeTests::testMetadataRetryPartialPage()
{
    QFETCH(bool, recover);
    QFETCH(bool, changeTrack);
    TestHttpServer http;
    QVERIFY(http.listen());
    using Queue = music_data::JsonRequestQueue;
    using Metadata = music_data::Track::MetadataState;
    auto *client = new music_data::MusicBrainzClient(nullptr, http.url("/mb/"), 1500, {3, 8000, 80, 0});
    auto resolver = std::make_unique<music_data::ResolverService>(client,
        new music_data::CoverArtClient(nullptr, http.url("/cover/"), 1500),
        new music_data::ExternalLinksClient, nullptr, 1350);
    QSignalSpy retry(&client->requests(), &Queue::retryScheduled);
    music_data::Track latest;
    QObject observer;
    connect(resolver.get(), &music_data::ResolverService::trackReady, &observer,
            [&](const auto &track) { latest = track; });
    int secondPage = 0, firstPage = 0, lookups = 0;
    auto candidate = recording("One");
    candidate["releases"] = QJsonArray{QJsonObject{{"id", ReleaseId}, {"title", "Album"},
        {"release-group", QJsonObject{{"id", "00000000-0000-0000-0000-000000000004"},
                                      {"title", "Album"}, {"primary-type", "Album"}}}}};
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        const QUrl url = QUrl::fromEncoded(target);
        QByteArray status = "200 OK";
        QJsonObject body;
        if (QUrlQuery(url).queryItemValue("query").contains("Replacement")) {
            body = {{"count", 0}, {"offset", 0}, {"recordings", QJsonArray{}}};
        } else if (url.path() == "/mb/recording" && !QUrlQuery(url).hasQueryItem("offset")) {
            ++firstPage;
            body = {{"count", 6}, {"offset", 0}, {"recordings", QJsonArray{
                candidate, recording("Different"), recording("Different"), recording("Different"), recording("Different")}}};
        } else if (url.path() == "/mb/recording") {
            ++secondPage;
            if (!recover || secondPage == 1)
                status = "503 Unavailable";
            else
                body = {{"count", 6}, {"offset", 5}, {"recordings", QJsonArray{recording("Other")}}};
        } else if (url.path().startsWith("/mb/recording/")) {
            ++lookups;
            body = candidate;
        } else if (url.path().startsWith("/cover/")) {
            status = "404 Not Found";
        }
        const auto bytes = jsonBytes(body);
        http.respond(socket, bytes, bytes.size(), status, "application/json");
        socket->disconnectFromHost();
    };
    resolver->resolveTrack("Artist - One");
    QTRY_VERIFY(!latest.albumCandidates.isEmpty());
    QTRY_VERIFY(!retry.isEmpty());
    QVERIFY(!latest.albumCandidates.isEmpty());
    QVERIFY(latest.album.isEmpty());
    QCOMPARE(lookups, 0);
    if (changeTrack) {
        resolver->resolveTrack("Replacement");
        QTRY_COMPARE_WITH_TIMEOUT(latest.metadataState, Metadata::NoResults, 5000);
        QCOMPARE(latest.title, QString("Replacement"));
        QCOMPARE(secondPage, 1);
        QCOMPARE(lookups, 0);
        QVERIFY(latest.albumCandidates.isEmpty());
        return;
    }
    QTRY_COMPARE_WITH_TIMEOUT(latest.metadataState, recover ? Metadata::Matched : Metadata::RequestError, 8000);
    QCOMPARE(firstPage, 1);
    QCOMPARE(secondPage, recover ? 2 : 3);
    if (recover)
        QCOMPARE(latest.album, QString("Album"));
    else {
        QCOMPARE(latest.albumCandidates.first().title, QString("Album"));
        QVERIFY(latest.album.isEmpty());
        QVERIFY(latest.recordingId.isEmpty());
        QCOMPARE(lookups, 0);
    }
}

void TuneScapeTests::testNetworkErrorLog()
{
    using Log = NetworkErrorLog;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QDir logs(dir.filePath("logs"));
    const QString file = logs.filePath("network-errors.log");
    Log log(180);
    log.initialize(dir.path());
    QVERIFY(!logs.exists());
    Log::Event success{Log::Component::IconLoader, Log::Kind::Failure, QUrl("https://example.test")};
    success.status = 200;
    success.networkError = QNetworkReply::NoError;
    QElapsedTimer benchmark;
    benchmark.start();
    for (int i = 0; i < 10000; ++i)
        log.record(success);
    qInfo() << "healthy-10000-dispatch-ms" << benchmark.nsecsElapsed() / 1.e6;
    QVERIFY(!logs.exists());
    Log::Event event{Log::Component::IconLoader, Log::Kind::Failure,
        QUrl("https://user:secret-pass@example.test/secret-path?token=secret-query#secret-fragment")};
    event.status = 503;
    event.networkError = QNetworkReply::ServiceUnavailableError;
    event.operation = 21;
    event.session = 22;
    event.attempt = 2;
    event.maxAttempts = 3;
    event.backoffMs = 30000;
    log.record(event);
    log.flush();
    const auto first = fileContents(file);
    QVERIFY(!first.isEmpty());
    QVERIFY(!first.contains("secret-"));
    const auto row = QJsonDocument::fromJson(first).object();
    QCOMPARE(row["url"].toString(), QString("https://example.test"));
    QCOMPARE(row["operation"].toString(), QString("21"));
    QCOMPARE(row["sourceSession"].toString(), QString("22"));
    QCOMPARE(row["http"].toInt(), 503);
    QVERIFY(QDateTime::fromString(row["utc"].toString(), Qt::ISODateWithMs).isValid());
    benchmark.restart();
    for (int i = 0; i < 5000; ++i)
        log.record(event);
    qInfo() << "duplicate-5000-dispatch-ms" << benchmark.nsecsElapsed() / 1.e6;
    QTRY_VERIFY(fileContents(file).contains("repeated-errors"));
    auto lines = fileContents(file).trimmed().split('\n');
    QCOMPARE(lines.size(), 2);
    QCOMPARE(QJsonDocument::fromJson(lines.last()).object()["repeats"].toInt(), 5000);
    const auto idle = fileContents(file);
    QTest::qWait(230);
    QCOMPARE(fileContents(file), idle);

    Log rotating;
    rotating.initialize(dir.path());
    for (int i = 0; i < 8500; ++i) {
        event.kind = Log::Kind::RetryScheduled;
        event.operation = quint64(i + 1);
        rotating.record(event);
        if (i % 100 == 99)
            rotating.flush();
    }
    rotating.flush();
    QCOMPARE(logs.entryList(QDir::Files),
        (QStringList{"network-errors.log", "network-errors.log.1", "network-errors.log.2"}));
    qint64 total = 0;
    for (const auto &name : logs.entryList(QDir::Files)) {
        const auto bytes = fileContents(logs.filePath(name));
        QVERIFY(!bytes.isEmpty() && bytes.endsWith('\n') && bytes.size() <= Log::MaxFileSize);
        QVERIFY(QJsonDocument::fromJson(bytes.trimmed().split('\n').last()).isObject());
        total += bytes.size();
    }
    QVERIFY(total <= 3000000);
    QCOMPARE(QJsonDocument::fromJson(fileContents(file).trimmed().split('\n').last())
        .object()["operation"].toString(), QString("8500"));

    // A regular file in place of the app-data directory simulates a hard write failure.
    Log unable;
    unable.initialize(file);
    unable.record(event);
    unable.flush();
    QVERIFY(!QDir(file).exists());

    QTemporaryDir shared;
    QVERIFY(shared.isValid());
    Log firstWriter, secondWriter;
    firstWriter.initialize(shared.path());
    secondWriter.initialize(shared.path());
    auto publish = [event](Log &writer, quint64 start) mutable {
        for (quint64 i = 0; i < 80; ++i) {
            event.operation = start + i;
            writer.record(event);
        }
    };
    std::thread a(publish, std::ref(firstWriter), 1);
    std::thread b(publish, std::ref(secondWriter), 81);
    a.join(); b.join();
    firstWriter.flush();
    secondWriter.flush();
    QSet<QString> operations;
    for (const auto &line : fileContents(shared.filePath("logs/network-errors.log")).trimmed().split('\n')) {
        const auto row = QJsonDocument::fromJson(line).object();
        QVERIFY(row.contains("operation"));
        operations.insert(row["operation"].toString());
    }
    QCOMPARE(operations.size(), 160);
}

void TuneScapeTests::testNetworkErrorComponents()
{
    using Log = NetworkErrorLog;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    auto &log = Log::instance();
    log.initialize(dir.path());
    struct Finally { Log &log; ~Finally() { log.shutdown(); } } guard{log};
    TestHttpServer http;
    QVERIFY(http.listen());
    http.onRequest = [&](QTcpSocket *socket, const QByteArray &target) {
        if (target.startsWith("/cancel"))
            return;
        const auto status = target.contains("missing") ? "404 Not Found" : "503 Unavailable";
        http.respond(socket, "", 0, status, "text/plain");
        socket->disconnectFromHost();
    };

    QObject receiver;
    RadioBrowserApi catalog({http.url("/")}, 1000);
    IconLoader images;
    StreamReader stream;
    StreamRecorder recorder;
    music_data::JsonRequestQueue generic(0, 1000);
    music_data::MusicBrainzClient metadata(nullptr, http.url("/mb/"), 1000);
    music_data::CoverArtClient cover(nullptr, http.url("/cover/"), 1000);
    music_data::CoverArtClient missingCover(nullptr, http.url("/cover/"), 1000);
    QSignalSpy recordingFailed(&recorder, &StreamRecorder::recordingFailed);
    QSignalSpy missing(&missingCover, &music_data::CoverArtClient::coverFinished);
    bool catalogDone = false, iconDone = false;
    catalog.request(QUrl("/catalog"), &receiver, [&](auto, const auto &) { catalogDone = true; });
    images.request(http.url("/icon"), {32, 32}, 1.0, &receiver,
        [&](auto, const auto &) { iconDone = true; });
    recorder.startRecording(http.url("/record"), "Station", "mp3", dir.path());
    generic.request(http.url("/json"), &receiver, 10, [](auto, const auto &) {});
    metadata.searchRecording("Private artist - Private title", 11);
    cover.getCover("cover", 12);
    missingCover.getCover("missing", 16);
    stream.startStreaming(http.url("/cancel"), 14);
    QTRY_VERIFY(http.client("/cancel"));
    stream.stopStreaming();
    // Start a second reader after the cancellation so it definitely reaches the 503.
    stream.startStreaming(http.url("/stream"), 15);
    QTRY_VERIFY(catalogDone && iconDone && recordingFailed.size() == 1 && missing.size() == 1);
    const auto path = dir.filePath("logs/network-errors.log");
    auto contents = [&] { log.flush(); return fileContents(path); };
    for (const auto *component : {"RadioBrowserApi", "IconLoader", "StreamReader", "StreamRecorder",
             "JsonRequestQueue", "MusicBrainzClient", "CoverArtClient"})
        QTRY_VERIFY2(contents().contains(QByteArray("\"component\":\"") + component + "\""), component);
    const auto output = contents();
    QVERIFY(!output.contains("Private"));
    QVERIFY(!output.contains("\"sourceSession\":\"14\""));
    QVERIFY(!output.contains("\"http\":404"));
    QVERIFY(!output.contains("/catalog") && !output.contains("/stream"));
    log.shutdown();
    log.initialize(path); // Cannot create its logs directory, but networking must still complete.
    bool secondCompleted = false;
    catalog.request(QUrl("/catalog-again"), &receiver, [&](auto, const auto &result) {
        QCOMPARE(result.status, RadioBrowserApi::Status::NetworkError);
        secondCompleted = true;
    });
    QTRY_VERIFY(secondCompleted);
}

void TuneScapeTests::testPlaybackNetworkErrorComponents()
{
    using Log = NetworkErrorLog;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    auto &log = Log::instance();
    log.initialize(dir.path());
    struct Finally { Log &log; ~Finally() { log.shutdown(); } } guard{log};
    TestHttpServer http;
    QVERIFY(http.listen());
    http.onRequest = [](QTcpSocket *socket, const QByteArray &) {
        TestHttpServer::respond(socket, "", 0, "503 Unavailable", "text/plain");
        socket->disconnectFromHost();
    };
    ControlledAudio simulated;
    PlaybackController controller(simulated);
    controller.play(playbackStation("Station", http.url("/media")));
    simulated.confirmPlaying();
    emit simulated.playbackStateChanged(simulated.active, QMediaPlayer::StoppedState);
    const auto path = dir.filePath("logs/network-errors.log");
    auto contents = [&] { log.flush(); return fileContents(path); };
    QTRY_VERIFY(contents().contains("\"component\":\"PlaybackController\""));
    if (!QMediaPlayer().isAvailable())
        QSKIP("Controller covered; the multimedia backend is not available.");
    // A real QMediaPlayer network error; no audio device is needed for an HTTP failure.
    RadioAudioManager media;
    QSignalSpy mediaFailed(&media, &RadioAudioManager::playbackError);
    media.start(http.url("/media"), 13);
    QTRY_VERIFY(!mediaFailed.isEmpty());
    QTRY_VERIFY(contents().contains("\"component\":\"QMediaPlayer\""));
    const auto output = contents();
    for (const auto &bytes : output.trimmed().split('\n')) {
        const auto row = QJsonDocument::fromJson(bytes).object();
        if (row["component"] == "QMediaPlayer") {
            QVERIFY(!row.contains("http") && !row.contains("networkError") && !row.contains("protocol"));
            QVERIFY(row["mediaError"].toInt() > 0);
        }
    }
}

void TuneScapeTests::testMetadataTransportRecovery_data()
{
    QTest::addColumn<QString>("fault");
    QTest::newRow("truncated-connection") << QStringLiteral("truncated");
    QTest::newRow("tls-handshake") << QStringLiteral("tls");
    QTest::newRow("dns-not-found") << QStringLiteral("dns");
}

void TuneScapeTests::testMetadataTransportRecovery()
{
    QFETCH(QString, fault);
    if (fault == "tls" && !QSslSocket::supportsSsl())
        QSKIP("No SSL backend available");
    if (fault == "dns" && qEnvironmentVariableIntValue("TUNESCAPE_TEST_MB_DNS") != 1)
        QSKIP("Opt-in system DNS check; use TUNESCAPE_TEST_MB_DNS=1.");
    TestHttpServer http;
    QVERIFY(http.listen());
    QTcpServer badTlsEndpoint;
    auto broken = http.url("/broken");
    if (fault == "tls") {
        QVERIFY(badTlsEndpoint.listen(QHostAddress::LocalHost));
        connect(&badTlsEndpoint, &QTcpServer::newConnection, this, [&badTlsEndpoint] {
            auto *socket = badTlsEndpoint.nextPendingConnection();
            if (!socket)
                return;
            // Wait for ClientHello, then reply with a fatal TLS handshake_failure alert.
            // Keeping the connection open lets Qt report TLS failure rather than EOF.
            connect(socket, &QTcpSocket::readyRead, socket, [socket] {
                socket->readAll();
                socket->write(QByteArray::fromHex("15030300020228"));
            });
        });
        broken = QUrl(QStringLiteral("https://127.0.0.1:%1/").arg(badTlsEndpoint.serverPort()));
    } else if (fault == "dns") {
        broken = QUrl(QStringLiteral("http://tunescape-metadata-audit.invalid/"));
    }
    http.onRequest = [](QTcpSocket *socket, const QByteArray &path) {
        TestHttpServer::respond(socket, "{\"ok\":true}", path == "/broken" ? 1024 : 11,
                                "200 OK", "application/json");
        socket->disconnectFromHost();
    };
    using Queue = music_data::JsonRequestQueue;
    Queue queue(0, fault == "dns" ? 12000 : 3000);
    QObject receiver;
    QList<Queue::Result> results;
    auto collect = [&results](auto, const auto &result) { results.append(result); };
    queue.request(broken, &receiver, 1, collect);
    queue.request(http.url("/valid"), &receiver, 2, collect);
    QTRY_COMPARE_WITH_TIMEOUT(results.size(), 2, fault == "dns" ? 15000 : 5000);
    QVERIFY(results.at(0).data.isEmpty());
    QVERIFY(!results.at(0).error.isEmpty());
    if (fault == "tls")
        QCOMPARE(results.at(0).networkError, int(QNetworkReply::SslHandshakeFailedError));
    else if (fault != "dns")
        QVERIFY(results.at(0).networkError != QNetworkReply::NoError);
    QCOMPARE(results.at(1).networkError, int(QNetworkReply::NoError));
    QCOMPARE(results.at(1).data.value("ok").toBool(), true);
    if (fault == "dns") {
        if (results.at(0).networkError == QNetworkReply::OperationCanceledError)
            QSKIP("The system resolver did not return before the queue timeout; the next request completed.");
        QCOMPARE(results.at(0).networkError, int(QNetworkReply::HostNotFoundError));
    }
}

void TuneScapeTests::testMetadataTransientRecovery()
{
    TestHttpServer http;QVERIFY(http.listen());music_data::JsonRequestQueue unavailable(1000,1500),limited(1000,1500);
    int unavailableGets=0,limitedGets=0;QList<int> a,b;QObject receiver;
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target){
        auto &count=target=="/503"?unavailableGets:limitedGets;++count;
        const auto status=count==1?(target=="/503"?QByteArray("503 Unavailable"):QByteArray("429 Limited")):QByteArray("200 OK");
        const QByteArray bytes="{}";http.respond(socket,bytes,bytes.size(),status,"application/json");socket->disconnectFromHost();
    };
    auto request=[&]{unavailable.request(http.url("/503"),&receiver,1,[&](auto,const auto &r){a.append(r.status);});limited.request(http.url("/429"),&receiver,1,[&](auto,const auto &r){b.append(r.status);});};
    request();QTRY_COMPARE(a.size(),1);QTRY_COMPARE(b.size(),1);QCOMPARE(a[0],503);QCOMPARE(b[0],429);
    unavailable.cancel();limited.cancel();request();QTRY_COMPARE(a.size(),2);QTRY_COMPARE(b.size(),2);QCOMPARE(unavailableGets,1);QCOMPARE(limitedGets,1);
    QTest::qWait(30500);request();QTRY_COMPARE(a.size(),3);QTRY_COMPARE(b.size(),3);QCOMPARE(a.last(),200);QCOMPARE(b.last(),200);
    QCOMPARE(unavailableGets,2);QCOMPARE(limitedGets,2);QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testLiveMusicBrainzDiagnostics()
{
    if(qEnvironmentVariableIntValue("TUNESCAPE_TEST_MB_LIVE")!=1)
        QSKIP("Opt-in public MusicBrainz diagnostic; use TUNESCAPE_TEST_MB_LIVE=1 and a new TUNESCAPE_MB_EVIDENCE_DIR.");
    const auto destination=qEnvironmentVariable("TUNESCAPE_MB_EVIDENCE_DIR");QVERIFY(!destination.isEmpty());
    QVERIFY2(!QFileInfo::exists(destination),"Use a new evidence directory; previous diagnostic data must remain intact.");
    QVERIFY(QDir().mkpath(destination));
    AppearanceGuard appearance;QTemporaryDir directory;QVERIFY(directory.isValid());TestHttpServer icy;QVERIFY(icy.listen());
    auto resolver=std::make_unique<music_data::ResolverService>(new music_data::MusicBrainzClient,
        new music_data::CoverArtClient,new music_data::ExternalLinksClient,nullptr,10000,directory.filePath("choices.json"));
    QMainWindow window;Ui::MainWindow ui;ui.setupUi(&window);IconLoader images;TrackView view(&ui,nullptr,&images);view.setResolver(resolver.get());
    RadioBrowserApi catalog({icy.url("/")},1500);FavoriteManager favorites;ControlledAudio audio;PlaybackController playback(audio);
    RadioList list(&ui,&favorites,&catalog,&playback);list.setMainWindow(&window);
    connect(&playback,&PlaybackController::sessionChanged,resolver.get(),&music_data::ResolverService::cancel);
    connect(resolver.get(),&music_data::ResolverService::cleared,&view,&TrackView::clear);
    connect(resolver.get(),&music_data::ResolverService::trackReady,&view,&TrackView::setTrack);
    music_data::Track latest;bool settled=false,writeOk=true;QString folder,metadata;QFile trace;int sequence=0;qint64 backoff=0;
    QJsonObject finalState;QJsonArray summaries;int jsonGets=0,imageGets=0,returnedRows=0;QJsonObject statuses,rejections;QSet<QString> accepted;QElapsedTimer elapsed;
    QObject observers; // Disconnect before captured locals are destroyed, including an early QVERIFY return.
    const auto log=[&](QJsonObject event){
        if(!trace.isOpen())return;
        const auto bytes=jsonBytes(event)+'\n';writeOk&=trace.write(bytes)==bytes.size();trace.flush();
    };
    connect(resolver.get(),&music_data::ResolverService::diagnostic,&observers,[&](auto,const auto &event){
        log(event);if(event["phase"]=="result"){finalState=event;settled=event["stage"]=="idle";}
        if(event["phase"]=="search-response"&&event["http"].toInt()==200&&event["error"].toString().isEmpty())returnedRows+=event["returned"].toInt();
        if(event["phase"]=="candidate"){
            const auto reason=event["reason"].toString();if(reason=="accepted")accepted.insert(event["recordingId"].toString());
            else rejections[reason]=rejections[reason].toInt()+1;
        }
    });
    connect(resolver.get(),&music_data::ResolverService::trackReady,&observers,[&](const auto &track){
        latest=track;log({{"phase","gui"},{"artist",ui.artist->text()},{"title",ui.title->text()},{"album",ui.album->text()},
            {"year",ui.year->text()},{"description",ui.description->toPlainText()},
            {"recordingId",track.recordingId},{"releaseId",track.releaseId},{"releaseGroupId",track.releaseGroupId},{"coverUrl",track.coverUrl}});
    });
    const auto queues=resolver->findChildren<music_data::JsonRequestQueue *>();QCOMPARE(queues.size(),2);
    connect(&images,&IconLoader::diagnostic,&observers,[&](const auto &event){++imageGets;log(event);});
    for(auto *queue:queues)connect(queue,&music_data::JsonRequestQueue::diagnostic,&observers,[&](auto,const auto &event,const auto &body){
        auto record=event;
        if(event["phase"]=="http"){
            ++jsonGets;const auto status=QString::number(event["http"].toInt());statuses[status]=statuses[status].toInt()+1;
        }
        if(!body.isEmpty()){
            const auto filename=QString("http-%1.body.json").arg(++sequence,2,10,QChar('0'));
            writeOk&=writeFixture(QDir(folder).filePath(filename),body);record["bodyFile"]=filename;
        }
        const QUrl url(event["url"].toString());
        if(url.host()=="musicbrainz.org")backoff=qMax(backoff,qint64(event["backoffMs"].toDouble()));
        log(record);
    });
    connect(&list,&RadioList::trackTitleReceived,&observers,[&](const auto &text){
        metadata=text;const auto data=music_data::MusicBrainzClient::extractData(text);
        log({{"phase","icy-normalized"},{"metadata",text},{"artist",data.artist},{"title",data.title}});
    });
    connect(&list,&RadioList::trackTitleReceived,resolver.get(),&music_data::ResolverService::resolveTrack);
    icy.onRequest=[&](QTcpSocket *socket,const QByteArray &target){
        if(QUrl::fromEncoded(target).path().startsWith("/json/")){
            icy.respond(socket,"[]",2,"200 OK","application/json");socket->disconnectFromHost();
        }
    };
    QList<QPair<QString,QString>> cases={
        {"norman","Norman Brown - L.A. Chill"},{"bon-jovi","Bon Jovi - Keep the Faith"},
        {"mimmo","Mimmo Amerelli - Alla consolle"},{"jeff","Jeff Golub - Turn Off the Lights"},
        {"pedro",QString::fromUtf8("Jaxomy, Agatino Romero & Raffaella Carr\xc3\xa0 - Pedro")},
        {"bonnie","Bonnie Tyler - Holding Out for a Hero"},{"la-lom","LA LOM - Santee Alley"},
        {"kaska",QString::fromUtf8("Kaśka Sochacka / Kortez - Jak my")},{"breathe","breathe. - Darkest Days"},
        {"vic","Vic Damone - Over the Rainbow"},{"raffaella",QString::fromUtf8("Raffaella Carrà - Tanti auguri")}};
    const auto only=qEnvironmentVariable("TUNESCAPE_MB_CASE");
    const bool audit = only == "stage7d1";
    if (audit) {
        cases = {
            {"krawczyk", QStringLiteral("Krzysztof Krawczyk - Bo jesteś ty")},
            {"rihanna-umbrella", "Rihanna - Umbrella"},
            {"rihanna-diamonds", "Rihanna - Diamonds"},
            {"rihanna-music", "Rihanna - Don't Stop the Music"},
            {"michael-jackson", "Michael Jackson - Billie Jean"},
            {"madonna", "Madonna - Like a Prayer"},
            {"eagle-eye-cherry", "Eagle-Eye Cherry - Save Tonight"},
            {"queen", "Queen - Bohemian Rhapsody"},
            {"usher", "Usher feat. Pitbull - DJ Got Us Fallin' in Love"},
            {"joe-mcbride", "Joe McBride - Lake O' the Pines"}
        };
        QVERIFY(music_data::MetadataDebugLog::instance().enableFromArguments(
            {"TuneScapeTests", "--metadata-debug"}, destination));
    }
    if(only=="norman-la")cases={{"norman-la","Norman Brown - LA Chill"}};
    if(only=="norman-spaced")cases={{"norman-spaced","Norman Brown - L. A. Chill"}};
    const auto customTitle=qEnvironmentVariable("TUNESCAPE_MB_TITLE"),customArtist=qEnvironmentVariable("TUNESCAPE_MB_ARTIST");
    const auto customRaw=qEnvironmentVariable("TUNESCAPE_MB_RAW");
    if(!customRaw.isEmpty()||!customTitle.isEmpty())cases={{only.isEmpty()?"custom":only,!customRaw.isEmpty()?customRaw:customArtist.isEmpty()?customTitle:customArtist+" - "+customTitle}};
    window.show();
    for(const auto &item:cases){
        if(!audit&&!only.isEmpty()&&only!=item.first)continue;
        // Never burst across tracks even when a case fails immediately.
        if(audit&&!summaries.isEmpty())QTest::qWait(1100);
        if(backoff>60000){summaries.append(QJsonObject{{"case",item.first},{"notRun","MusicBrainz Retry-After exceeds diagnostic wait budget"}});continue;}
        if(backoff>0)QTest::qWait(int(backoff)+100);
        backoff=0;latest={};settled=false;metadata.clear();finalState={};sequence=0;jsonGets=0;imageGets=0;statuses={};returnedRows=0;rejections={};accepted.clear();
        QVERIFY(QRegularExpression("^[a-z0-9][a-z0-9_-]{0,63}$").match(item.first).hasMatch());
        folder=QDir(destination).filePath(item.first);QVERIFY(QDir().mkpath(folder));trace.setFileName(QDir(folder).filePath("trace.jsonl"));
        QVERIFY(trace.open(QIODevice::WriteOnly|QIODevice::NewOnly));
        const auto raw="StreamTitle='"+item.second+"';";
        log({{"phase","input"},{"source","controlled localhost ICY from user-supplied fields, not a captured broadcast"},{"rawIcy",raw},
            {"qt",qVersion()},{"sslBuild",QSslSocket::sslLibraryBuildVersionString()},{"sslRuntime",QSslSocket::sslLibraryVersionString()}});
        elapsed.start();const auto path="/live-"+item.first;playback.play(playbackStation("Controlled ICY diagnostic",icy.url(path)));audio.confirmPlaying();
        QTRY_VERIFY(icy.client(path.toUtf8()));QVERIFY(respondIcy(icy.client(path.toUtf8()),raw.toUtf8()));
        QTRY_COMPARE(metadata,item.second);
        const bool finished=QTest::qWaitFor([&]{return settled;},35000);
        const auto resolveMs=elapsed.elapsed();
        const bool imageSettled=latest.coverUrl.isEmpty()||QTest::qWaitFor([&]{return !ui.description->toPlainText().contains("Loading cover image");},6000);
        QCoreApplication::processEvents();
        QJsonObject summary=finalState;summary["case"]=item.first;summary["input"]=item.second;summary["finished"]=finished;
        summary["album"]=latest.album;summary["guiAlbum"]=ui.album->text();summary["guiTitle"]=ui.title->text();
        summary["guiDescription"]=ui.description->toPlainText();summary["imageLoaded"]=ui.description->toPlainText().contains("Cover loaded.");
        summary["imageSettled"]=imageSettled;
        summary["resolveMs"]=resolveMs;summary["totalMs"]=elapsed.elapsed();summary["jsonHttpRequests"]=jsonGets;
        summary["imageHttpRequests"]=imageGets;summary["httpRequests"]=jsonGets+imageGets;summary["jsonHttpStatuses"]=statuses;
        summary["guiArtist"]=ui.artist->text();summary["albumCandidates"]=latest.albumCandidates.size();
        summary["returnedRecordingRows"]=returnedRows;summary["distinctAcceptedRecordings"]=accepted.size();summary["rejections"]=rejections;
        summaries.append(summary);log(summary);qInfo().noquote()<<jsonBytes(summary);
        QCOMPARE(ui.album->text(),latest.album);playback.stop();QTRY_COMPARE(icy.activeConnections(),0);trace.close();
        QVERIFY(writeOk);QVERIFY(writeFixture(QDir(destination).filePath("summary.json"),QJsonDocument(summaries).toJson(QJsonDocument::Indented)));
    }
    for(auto *queue:queues)disconnect(queue,nullptr,&observers,nullptr);
    disconnect(resolver.get(),nullptr,&observers,nullptr);disconnect(&list,nullptr,&observers,nullptr);
    resolver->cancel();QVERIFY(!summaries.isEmpty());
}

void TuneScapeTests::testIcyTrackFormats_data()
{
    QTest::addColumn<QString>("raw");QTest::addColumn<QString>("artist");QTest::addColumn<QString>("title");QTest::addColumn<bool>("valid");
    QTest::newRow("standard")<<QString("Artist - Title")<<QString("Artist")<<QString("Title")<<true;
    QTest::newRow("slash-credits")<<QString::fromUtf8("Kaśka Sochacka / Kortez - Jak my")<<QString::fromUtf8("Kaśka Sochacka / Kortez")<<QString("Jak my")<<true;
    QTest::newRow("featured")<<QString("Artist feat. Guest - Title")<<QString("Artist feat. Guest")<<QString("Title")<<true;
    QTest::newRow("band-slash")<<QString("AC/DC - Back in Black")<<QString("AC/DC")<<QString("Back in Black")<<true;
    QTest::newRow("band-by")<<QString("Death by Stereo - Black Sheep")<<QString("Death by Stereo")<<QString("Black Sheep")<<true;
    QTest::newRow("title-by")<<QString("Artist - Stand by Me")<<QString("Artist")<<QString("Stand by Me")<<true;
    QTest::newRow("ambiguous-by")<<QString("Stand by Me")<<QString()<<QString("Stand by Me")<<true;
    QTest::newRow("unconfirmed-by")<<QString("Over The Rainbow by Vic Damone")<<QString()<<QString("Over The Rainbow by Vic Damone")<<true;
    QTest::newRow("classic-vic")<<QString("Over The Rainbow by Vic Damone - Classic Vinyl on walmradio.com")<<QString("Vic Damone")<<QString("Over The Rainbow")<<true;
    QTest::newRow("classic-apostrophe")<<QString("Ain't No Mountain High Enough by Vikki Carr - Classic Vinyl on walmradio.com")<<QString("Vikki Carr")<<QString("Ain't No Mountain High Enough")<<true;
    QTest::newRow("unicode")<<QString::fromUtf8("Raffaella Carrà — Tanti auguri")<<QString::fromUtf8("Raffaella Carrà")<<QString("Tanti auguri")<<true;
    QTest::newRow("breathe-dot")<<QString("breathe. - Darkest Days")<<QString("breathe.")<<QString("Darkest Days")<<true;
    QTest::newRow("apostrophe")<<QString::fromUtf8("Sinéad O’Connor - Nothing Compares 2 U")<<QString::fromUtf8("Sinéad O’Connor")<<QString("Nothing Compares 2 U")<<true;
    QTest::newRow("title-only")<<QString("Only a title")<<QString()<<QString("Only a title")<<true;
    QTest::newRow("advertisement")<<QString("Advertisement")<<QString()<<QString("Advertisement")<<false;
    QTest::newRow("station-url")<<QString("Classic Vinyl on walmradio.com")<<QString()<<QString("Classic Vinyl on walmradio.com")<<false;
    QTest::newRow("empty")<<QString()<<QString()<<QString()<<false;
    const auto file=QFINDTESTDATA("fixtures/musicbrainz/classic-vinyl-icy.json");QVERIFY(!file.isEmpty());
    const auto captured=QJsonDocument::fromJson(fileContents(file)).object();
    QTest::newRow("captured-classic")<<captured["rawIcyBlock"].toString().section("StreamTitle='",1).section("';",0,0)
        <<captured["artist"].toString()<<captured["title"].toString()<<true;
}

void TuneScapeTests::testIcyTrackFormats()
{
    QFETCH(QString,raw);QFETCH(QString,artist);QFETCH(QString,title);QFETCH(bool,valid);
    const auto parsed=music_data::MusicBrainzClient::extractData(raw);
    QCOMPARE(parsed.artist,artist);QCOMPARE(parsed.title,title);QCOMPARE(music_data::MusicBrainzClient::isValidTrack(parsed),valid);
    AppearanceGuard appearance;TestHttpServer http;QVERIFY(http.listen());RadioBrowserApi api({http.url("/")},1500);
    QMainWindow window;Ui::MainWindow ui;ui.setupUi(&window);FavoriteManager favorites;ControlledAudio audio;PlaybackController playback(audio);
    RadioList list(&ui,&favorites,&api,&playback);QSignalSpy titles(&list,&RadioList::trackTitleReceived);
    playback.play(playbackStation("Controlled ICY",http.url("/icy")));audio.confirmPlaying();QTRY_VERIFY(http.client("/icy"));
    QVERIFY(respondIcy(http.client("/icy"),"StreamTitle='Seed - Track';"));QTRY_COMPARE(titles.size(),1);
    const auto block=icyBlock("StreamTitle='"+raw.toUtf8()+"';");const auto split=block.size()/2;
    QCOMPARE(http.client("/icy")->write(block.left(split)),split);QCoreApplication::processEvents();
    QCOMPARE(http.client("/icy")->write(block.mid(split)),block.size()-split);QTRY_COMPARE(titles.size(),2);
    QCOMPARE(titles.last().first().toString(),raw);QCOMPARE(ui.infoData->text(),raw); // Presentation keeps original ICY.
    const auto actual=music_data::MusicBrainzClient::extractData(titles.last().first().toString());
    QCOMPARE(actual.artist,artist);QCOMPARE(actual.title,title);playback.stop();QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testResolverListeningSession()
{
    AppearanceGuard appearance;QTemporaryDir directory;QVERIFY(directory.isValid());TestHttpServer http;QVERIFY(http.listen());
    auto resolver=std::make_unique<music_data::ResolverService>(new music_data::MusicBrainzClient(nullptr,http.url("/mb/"),300),
        new music_data::CoverArtClient(nullptr,http.url("/cover/"),300),new music_data::ExternalLinksClient,nullptr,10000,directory.filePath("choices.json"));
    QMainWindow window;Ui::MainWindow ui;ui.setupUi(&window);IconLoader images;TrackView view(&ui,nullptr,&images);
    RadioBrowserApi catalog({http.url("/")},1500);FavoriteManager favorites;ControlledAudio audio;PlaybackController playback(audio);
    RadioList list(&ui,&favorites,&catalog,&playback);
    QSignalSpy updates(&list,&RadioList::trackTitleReceived);
    connect(&playback,&PlaybackController::sessionChanged,resolver.get(),&music_data::ResolverService::cancel);
    connect(&list,&RadioList::trackTitleReceived,resolver.get(),&music_data::ResolverService::resolveTrack);
    connect(resolver.get(),&music_data::ResolverService::cleared,&view,&TrackView::clear);
    connect(resolver.get(),&music_data::ResolverService::trackReady,&view,&TrackView::setTrack);
    const QStringList names={"Track A","Track B","Late","Malformed","Timeout","No Cover","Cover Error","Unavailable","Rate Limited","Recovery"};
    const auto id=[](int number){return QString("00000000-0000-0000-0000-%1").arg(number,12,10,QChar('0'));};
    const auto data=[&](int index){auto r=recording(names[index]);r["id"]=id(100+index);
        r["releases"]=QJsonArray{QJsonObject{{"id",id(200+index)},{"title","Album "+names[index]},
            {"release-group",QJsonObject{{"id",id(300+index)},{"title","Album "+names[index]},{"primary-type","Album"}}}}};return r;};
    music_data::Track latest;bool settled=false;int peakConnections=0,httpGets=0,cacheHits=0,cancelled=0;QJsonArray iterations;
    QString expected;bool stale=false;QPointer<QTcpSocket> late;QJsonObject lastEvent;int jsonPeakBytes=0;
    QObject observers;
    connect(resolver.get(),&music_data::ResolverService::trackReady,&observers,[&](const auto &t){latest=t;if(t.title!=expected)stale=true;});
    connect(resolver.get(),&music_data::ResolverService::diagnostic,&observers,[&](auto,const auto &event){if(event["phase"]=="result")settled=event["stage"]=="idle";});
    const auto queues=resolver->findChildren<music_data::JsonRequestQueue *>();QCOMPARE(queues.size(),2);
    for(auto *queue:queues)connect(queue,&music_data::JsonRequestQueue::diagnostic,&observers,[&](auto,const auto &e,const auto &){
        if(e["phase"]=="http"){
            ++httpGets;lastEvent=e;QVERIFY(e["cacheCost"].toInt()<=e["cacheLimit"].toInt());
            QVERIFY(e["pendingJobs"].toInt()<=2);jsonPeakBytes=qMax(jsonPeakBytes,e["cacheCost"].toInt());
        }else if(e["phase"]=="cache")++cacheHits;else if(e["phase"]=="cancelled")++cancelled;
    });
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target){
        peakConnections=qMax(peakConnections,http.activeConnections());const auto url=QUrl::fromEncoded(target);const auto path=url.path();
        if(path.startsWith("/icy/"))return;
        if(path.startsWith("/json/")){http.respond(socket,"[]",2,"200 OK","application/json");socket->disconnectFromHost();return;}
        QByteArray status="200 OK";QJsonObject json;
        if(path=="/mb/recording"){
            const auto query=QUrlQuery(url).queryItemValue("query",QUrl::FullyDecoded);int index=-1;
            for(int i=0;i<names.size();++i)if(query.contains("recording:\""+names[i]+"\""))index=i;
            QVERIFY(index>=0);
            if(index==2){late=socket;return;}
            if(index==4)return;
            if(index==3){http.respond(socket,"{",1,"200 OK","application/json");socket->disconnectFromHost();return;}
            if(index==7)status="503 Unavailable";
            if(index==8)status="429 Limited";
            json={{"count",1},{"offset",0},{"recordings",QJsonArray{data(index)}}};
        }else if(path.startsWith("/mb/recording/")){
            const int index=path.right(12).toInt()-100;QVERIFY(index>=0&&index<names.size());json=data(index);
        }else if(path.startsWith("/mb/artist/"))json={{"relations",QJsonArray{}}};
        else if(path.startsWith("/cover/")){
            const int index=path.right(12).toInt()-200;
            if(index==5)status="404 Missing";
            if(index==6)status="503 Unavailable";
            json={{"images",QJsonArray{QJsonObject{{"front",true},{"image",http.url(index==1?"/b.png":"/a.png").toString()}}}}};
        }else if(path=="/a.png"||path=="/b.png"){
            const auto bytes=imageFixture({80,80},path=="/a.png"?Qt::red:Qt::blue);http.respond(socket,bytes,bytes.size(),status,"image/png");socket->disconnectFromHost();return;
        }else{QFAIL(qPrintable("Unexpected listening-test URL: "+path));}
        const auto bytes=jsonBytes(json);http.respond(socket,bytes,bytes.size(),status,"application/json");socket->disconnectFromHost();
    };
    QElapsedTimer clock;clock.start();QString streamPath;
    for(int i=0;i<100;++i){
        const int index=i<7?i:i==48?7:i==98?8:i==99?9:i%2;
        expected=names[index];settled=false;latest={};
        if(i==0||i%10==0){streamPath=QString("/icy/%1").arg(i);playback.play(playbackStation("Station "+QString::number(i),http.url(streamPath)));audio.confirmPlaying();QTRY_VERIFY(http.client(streamPath.toUtf8()));
            QVERIFY(respondIcy(http.client(streamPath.toUtf8()),("StreamTitle='Artist - "+expected+"';").toUtf8()));}
        else{const auto bytes=icyBlock(("StreamTitle='Artist - "+expected+"';").toUtf8());QCOMPARE(http.client(streamPath.toUtf8())->write(bytes),bytes.size());}
        if(index==2){QTRY_VERIFY(late);continue;}
        QTRY_VERIFY_WITH_TIMEOUT(settled,42000);
        if(index==3||index==4||index==7||index==8){
            QCOMPARE(latest.metadataState,music_data::Track::MetadataState::RequestError);
            if(index==4)QVERIFY(latest.metadataError.contains("timed out"));
            if(index==8)QCOMPARE(lastEvent["http"].toInt(),429);
        }else{
            QCOMPARE(latest.recordingId,id(100+index));QCOMPARE(ui.album->text(),"Album "+expected);
            if(index==5)QCOMPARE(latest.coverState,music_data::Track::CoverState::Unavailable);
            else if(index==6)QCOMPARE(latest.coverState,music_data::Track::CoverState::RequestError);
            else{const auto color=index==1?QColor(Qt::blue):QColor(Qt::red);QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0,0),color);}
        }
        if(i==3&&late){const auto bytes=jsonBytes(QJsonObject{{"count",1},{"recordings",QJsonArray{data(2)}}});if(late->state()==QAbstractSocket::ConnectedState){http.respond(late,bytes,bytes.size(),"200 OK","application/json");late->disconnectFromHost();}}
        QVERIFY(!stale);QCOMPARE(ui.title->text(),expected);
        iterations.append(QJsonObject{{"iteration",i+1},{"title",expected},{"recordingId",latest.recordingId},{"album",latest.album},
            {"metadataState",int(latest.metadataState)},{"coverState",int(latest.coverState)},{"error",latest.metadataError},{"elapsedMs",clock.elapsed()}});
    }
    playback.stop();resolver->cancel();QTRY_COMPARE(http.activeConnections(),0);QVERIFY(!stale);QVERIFY(cacheHits>100);QVERIFY(cancelled>0);
    QVERIFY(peakConnections<=5);QVERIFY(httpGets<40);QCOMPARE(resolver->findChildren<music_data::JsonRequestQueue *>().size(),2);
    QCOMPARE(updates.size(),100);QCOMPARE(audio.attempts.size(),10);
    const QJsonObject summary{{"changes",updates.size()},{"completed",iterations.size()},{"cancelledBeforeCompletion",1},{"stationChanges",audio.attempts.size()},
        {"jsonHttpRequests",httpGets},{"cacheHits",cacheHits},
        {"cancellations",cancelled},{"peakConnectionsIncludingIcy",peakConnections},{"peakJsonCacheCost",jsonPeakBytes},{"elapsedMs",clock.elapsed()},{"iterations",iterations}};
    qInfo().noquote()<<jsonBytes(summary);
    const auto output=qEnvironmentVariable("TUNESCAPE_LISTENING_EVIDENCE_FILE");
    if(!output.isEmpty()){QVERIFY(!QFileInfo::exists(output));QVERIFY(writeFixture(output,QJsonDocument(summary).toJson(QJsonDocument::Indented)));}
}

void TuneScapeTests::testMetadataRetryAfter_data()
{
    QTest::addColumn<QByteArray>("header");QTest::addColumn<int>("seconds");
    QTest::newRow("seconds")<<QByteArray("45")<<45;
    QTest::newRow("http-date")<<QByteArray("http-date")<<44;
    QTest::newRow("invalid")<<QByteArray("invalid")<<30;
    QTest::newRow("negative")<<QByteArray("-10")<<30;
}

void TuneScapeTests::testMetadataRetryAfter()
{
    QFETCH(QByteArray,header);QFETCH(int,seconds);TestHttpServer http;QVERIFY(http.listen());
    music_data::JsonRequestQueue queue(0,1500);QObject receiver;int completed=0;QDateTime retryDate;
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &){
        auto value=header;
        if(header=="http-date"){
            retryDate=QDateTime::currentDateTimeUtc().addSecs(45);retryDate=retryDate.addMSecs(-retryDate.time().msec());
            value=retryDate.toString("ddd, dd MMM yyyy HH:mm:ss 'GMT'").toLatin1();
        }
        const auto bytes="HTTP/1.1 503 Unavailable\r\nRetry-After: "+value+"\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}";
        QCOMPARE(socket->write(bytes),bytes.size());socket->disconnectFromHost();
    };
    queue.request(http.url("/limited"),&receiver,1,[&](auto,const auto &r){QCOMPARE(r.status,503);++completed;});
    QTRY_COMPARE(completed,1);QVERIFY(queue.backoffRemainingMs()>=(seconds-1)*1000);
    if(retryDate.isValid())QVERIFY(queue.backoffRemainingMs()+25>=QDateTime::currentDateTimeUtc().msecsTo(retryDate));
    queue.cancel();
    queue.request(http.url("/new-track"),&receiver,2,[&](auto,const auto &){++completed;});
    QTest::qWait(30);QCOMPARE(http.requestCount(),1);QCOMPARE(completed,1);queue.cancel();QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testMetadataRedirect()
{
    TestHttpServer http;QVERIFY(http.listen());music_data::JsonRequestQueue queue(0,1500);QObject receiver;QSignalSpy trace(&queue,&music_data::JsonRequestQueue::diagnostic);
    http.onRequest=[&](QTcpSocket *socket,const QByteArray &target){
        if(target=="/redirect"){
            const QByteArray bytes="HTTP/1.1 302 Found\r\nLocation: /final\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            QCOMPARE(socket->write(bytes),bytes.size());socket->disconnectFromHost();
        }else QVERIFY(http.respondJson(target,"{\"ok\":true}"));
    };
    int completed=0;const auto done=[&](auto,const auto &result){QCOMPARE(result.status,200);QVERIFY(result.data["ok"].toBool());++completed;};
    queue.request(http.url("/redirect"),&receiver,1,done);QTRY_COMPARE(completed,1);QCOMPARE(http.requestCount(),2);
    const auto event=trace.first()[1].toJsonObject();QCOMPARE(event["url"].toString(),http.url("/redirect").toString());
    QCOMPARE(event["finalUrl"].toString(),http.url("/final").toString());QCOMPARE(event["redirects"].toArray().size(),1);
    queue.request(http.url("/redirect"),&receiver,2,done);QTRY_COMPARE(completed,2);QCOMPARE(http.requestCount(),2);
    QTRY_COMPARE(http.activeConnections(),0);
}

void TuneScapeTests::testLiveIcyDiagnostics()
{
    if(qEnvironmentVariableIntValue("TUNESCAPE_TEST_ICY_LIVE")!=1)QSKIP("Opt-in raw ICY capture; set TUNESCAPE_TEST_ICY_LIVE=1, TUNESCAPE_ICY_URL and a new TUNESCAPE_ICY_EVIDENCE_FILE.");
    const QUrl url(qEnvironmentVariable("TUNESCAPE_ICY_URL"));
    QVERIFY(url.isValid()&&(url.scheme()=="http"||url.scheme()=="https"));
    const auto file=qEnvironmentVariable("TUNESCAPE_ICY_EVIDENCE_FILE");QVERIFY(!file.isEmpty());QVERIFY(!QFileInfo::exists(file));
    StreamReader reader;QString block;QObject observer;
    connect(&reader,&StreamReader::dataReceived,&observer,[&](auto,const auto &value){if(block.isEmpty())block=value;});
    QElapsedTimer timer;timer.start();reader.startStreaming(url,1);
    const bool captured=QTest::qWaitFor([&]{return !block.isEmpty();},20000);reader.stopStreaming();
    const auto parsed=music_data::MusicBrainzClient::extractData(block.section("StreamTitle='",1).section("';",0,0));
    const QJsonObject result{{"url",url.toString(QUrl::FullyEncoded)},{"captured",captured},{"elapsedMs",timer.elapsed()},
        {"rawIcyBlock",block},{"parsedArtist",parsed.artist},{"parsedTitle",parsed.title},
        {"qt",qVersion()},{"sslRuntime",QSslSocket::sslLibraryVersionString()}};
    QVERIFY(writeFixture(file,QJsonDocument(result).toJson(QJsonDocument::Indented)));qInfo().noquote()<<jsonBytes(result);
}

QTEST_MAIN(TuneScapeTests)

#include "tst_tunescapetests.moc"
