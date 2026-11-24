#include <QBuffer>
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
#include <QFontDatabase>
#include <QStandardPaths>
#include <QStyleOptionButton>
#include <QStyleOptionToolButton>
#include <QToolButton>
#include <cmath>
#include "ui_mainwindow.h"
#include "include/AppConfig.h"
#include "include/Country.h"
#include "include/jsonlistprocessor.h"
#include "include/trayicon.h"
#include "include/music_data/models/Track.h"
#include "include/music_data/services/ResolverService.h"
#include "include/view/TrackView.h"
#include "include/RadioBrowserApi.h"
#include "include/miniplayer.h"
#include "include/radioexplorer.h"
#include "include/radiolist.h"
#include "include/mainwindow.h"
#include "include/WindowPresentation.h"
#include <filesystem>
#include <functional>
#include <memory>

namespace {

class TestHttpServer
{
public:
    TestHttpServer()
    {
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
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
        return QUrl(QStringLiteral("http://127.0.0.1:%1%2").arg(server.serverPort()).arg(target));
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
    QTcpServer server;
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
    void testThemeLoading_data();
    void testThemeLoading();
    void testThemeButtonStates_data();
    void testThemeButtonStates();
    void testThemeMissingFiles();
    void testThemeWindowSynchronization();
    void testThemeIconsAndImages_data();
    void testThemeIconsAndImages();
    void testThemeScaling_data();
    void testThemeScaling();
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
    void testCatalogCountrySearchAndTabChange();
    void testCatalogSearchReplacementAndCancellation();
    void testCatalogStationDetailsIgnorePreviousRequest();
    void testCatalogFailureLeavesPlaybackAndRecordingRunning();
    void testImagesShareDownloadsAndCacheAcrossViews();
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
    void testRecordingShortWrites_data();
    void testRecordingShortWrites();
    void testStationChangeStopsRecording();
    void testRecorderDestructionClosesSession();

private:
    QTemporaryDir workingDirectory;
    QString originalWorkingDirectory;
    QNetworkProxy originalProxy;
};

void TuneScapeTests::initTestCase()
{
    originalWorkingDirectory = QDir::currentPath();
    originalProxy = QNetworkProxy::applicationProxy();
    QVERIFY(workingDirectory.isValid());
    QVERIFY(QDir::setCurrent(workingDirectory.path()));
    QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
}

void TuneScapeTests::cleanupTestCase()
{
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
    QVERIFY(server.request("/denied").contains("User-Agent: TuneScape/6.0\r\n"));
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

    QVERIFY(http.respondJson(popular, "[{\"name\":\"Popular station\"}]"));
    QTRY_COMPARE(radioList.stationModel().size(), 1);
    QCOMPARE(radioList.stationModel().station(0).station, QString("Popular station"));
    QVERIFY(http.respondJson(top, "[{\"name\":\"Top station\"}]"));
    QVERIFY(http.respondJson(newest, "[{\"name\":\"New station\"}]"));
    QTRY_COMPARE(lists.size(), 3);
    QCOMPARE(radioList.stationModel().station(0).station, QString("Popular station"));
    QCOMPARE(radioList.stations(Stations::NEW).first().station, QString("New station"));
    emit ui.treeView->clicked(tree->index(0, 0, library));
    QCOMPARE(radioList.stationModel().station(0).station, QString("Top station"));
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
    auto *progress = window.findChild<QProgressDialog *>();
    QVERIFY(progress);
    auto *cancel = progress->findChild<QPushButton *>();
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
    QVERIFY(QFileInfo::exists(recorder.filePath()));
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
    QVERIFY(QFileInfo::exists(recorder.filePath()));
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
        {{"query", "recording:\"A song\" AND artist:\"Artist\""}, {"fmt", "json"}, {"limit", "5"}}).toEncoded(QUrl::RemoveScheme | QUrl::RemoveAuthority);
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
    QCOMPARE(query.queryItemValue("query", QUrl::FullyDecoded), QString("recording:\"Song: \\\"A+B\\\"\" AND artist:\"AC/DC & Friends\""));
    QVERIFY(http.request(lastTarget).contains("User-Agent: TuneScape/6.0"));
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
// Appearance changes in a test must not leak to the remaining suite or persisted preferences.
struct AppearanceGuard {
    QString sheet = qApp->styleSheet();
    QPalette palette = qApp->palette();
    QVariant iconColor = qApp->property("tunescape.controlIconColor");
    QVariant recordingColor = qApp->property("tunescape.recordingIconColor");
    QVariant menuColor = qApp->property("tunescape.menuIconColor");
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
        qApp->setProperty("tunescape.controlIconColor", iconColor);
        qApp->setProperty("tunescape.recordingIconColor", recordingColor);
        qApp->setProperty("tunescape.menuIconColor", menuColor);
        qApp->setStyleSheet(sheet);
        if (hadSettings) writeFixture("application.properties", settings);
        else QFile::remove("application.properties");
    }
};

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

void TuneScapeTests::testThemeLoading_data()
{
    QTest::addColumn<int>("type"); QTest::addColumn<QString>("file");
    QTest::newRow("system") << int(Theme::Type::System) << QString("LightTheme.qss");
    QTest::newRow("dark") << int(Theme::Type::Dark) << QString("Combinear.qss");
    QTest::newRow("classic") << int(Theme::Type::Classic) << QString("Light.qss");
    QTest::newRow("cyberpunk") << int(Theme::Type::Cyberpunk) << QString("Cyberpunk.qss");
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
        QCOMPARE(qApp->styleSheet(), expected);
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
    for (int type = 0; type < 4; ++type)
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
        QStyle::State_Enabled | QStyle::State_On, QStyle::State_None};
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
    else { QVERIFY(backgrounds[0].red() > 200); QVERIFY(backgrounds[0].blue() < 100); }
    const auto row = theme.playingRowColor();
    QVERIFY(contrast(row, row.lightnessF() < 0.5 ? QColor(Qt::white) : QColor(Qt::black)) >= 4.5);
    QMenu menu; menu.addAction("Menu"); menu.ensurePolished(); menu.adjustSize();
    const auto background = menu.grab().toImage().pixelColor(menu.width()/2, 2);
    const auto menuIcon = Theme::menuIcon(":/images/img/exit64.png");
    QVERIFY(contrast(glyphColor(menuIcon.pixmap({20,20})), background) >= 4.5);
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
    for (auto type : {Theme::Type::Dark, Theme::Type::Classic, Theme::Type::Cyberpunk, Theme::Type::System, Theme::Type::Dark}) {
        QVERIFY(theme.applyTheme(type)); QCoreApplication::processEvents();
        window.getUi()->playPause->ensurePolished(); mini.getMui()->play->ensurePolished();
        QCOMPARE(window.getUi()->playPause->palette().color(QPalette::ButtonText), mini.getMui()->play->palette().color(QPalette::ButtonText));
        QCOMPARE(glyphColor(window.getUi()->playPause->icon().pixmap({20,20})), glyphColor(mini.getMui()->play->icon().pixmap({20,20})));
        QVERIFY(mini.isVisible()); QVERIFY(!window.isVisible());
        QCOMPARE(playback.generation(), generation); QCOMPARE(playback.state(), PlaybackController::State::Playing);
        QCOMPARE(audio.attempts.size(), 1); QCOMPARE(audio.stops, 0);
        QTRY_VERIFY(panel->isVisible());
        QTRY_VERIFY(contrast(glyphColor(panelButton->icon().pixmap({18,18})), panelFrame->grab().toImage().pixelColor(12,12)) >= 4.5);
        saveAppearance(mini, "mini-" + QString::number(int(type)));
        saveAppearance(*panel, "panel-" + QString::number(int(type)));
    }
    mini.close(); QVERIFY(window.isVisible());
    saveAppearance(window, "main-dark");
    pin->setChecked(false);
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
    for (auto type : {Theme::Type::Dark, Theme::Type::Classic, Theme::Type::Cyberpunk, Theme::Type::System}) {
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
        else QCOMPARE(foreground, QColor("#080a0f"));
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
    QCOMPARE(window.getUi()->playPause->height(),46);
    QVERIFY(window.getUi()->playPause->width() >= 44);
    QVERIFY(window.getUi()->playPause->width() <= 52);
    QCOMPARE(mini.getMui()->play->size(),QSize(60,60)); QCOMPARE(mini.getMui()->maxWindow->size(),QSize(40,40));
    for (auto *button : {window.getUi()->stop,window.getUi()->record,window.getUi()->volume,mini.getMui()->play}) {
        QVERIFY(button->width() >= button->iconSize().width()+8); QVERIFY(button->height() >= button->iconSize().height()+8);
    }
    const auto snapshot=mini.grab(); QCOMPARE(snapshot.size(),mini.size()*scale);
    saveAppearance(mini,"scale-"+QString::number(scale));
    QCOMPARE(playback.state(),PlaybackController::State::Idle); QCOMPARE(audio.attempts.size(),0);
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
        const auto expected = scenario == "no-recording" ? Metadata::NoMatch : scenario == "metadata-500" ? Metadata::RequestError : Metadata::Ambiguous;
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
    const QPointer<QTcpSocket> oldImage=http.client("/old.png"); const auto oldToken=searches.first().at(0).toULongLong();
    const auto next=icyBlock("StreamTitle='Artist - Two';"); QCOMPARE(http.client("/live")->write(next),next.size());
    QTRY_COMPARE(ui.title->text(),QString("Two")); QTRY_VERIFY(!oldImage || oldImage->state()==QAbstractSocket::UnconnectedState);
    QTRY_VERIFY(http.client("/new.png")); QVERIFY(http.respondImage("/new.png",imageFixture({240,120},Qt::blue)));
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
    music_data::Track track; track.title="Title <plain>"; track.artist="Artist"; track.album="Album"; track.releaseDate="2024-01-01";
    track.metadataState=music_data::Track::MetadataState::Matched; track.coverState=music_data::Track::CoverState::Available; track.coverUrl=http.url("/cover.png").toString();
    view.setTrack(track); QTRY_VERIFY(http.client("/cover.png"));
    if(scenario=="valid") QVERIFY(http.respondImage("/cover.png",imageFixture({400,200},Qt::blue)));
    else if(scenario=="404") QVERIFY(http.respondImage("/cover.png","missing","404 Missing"));
    else if(scenario=="invalid-image") QVERIFY(http.respondImage("/cover.png","invalid PNG"));
    if(scenario=="valid") QTRY_COMPARE(ui.cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue));
    else QTRY_VERIFY(ui.description->toPlainText().contains("could not be downloaded or decoded"));
    QCOMPARE(ui.title->text(),track.title); QCOMPARE(ui.title->textFormat(),Qt::PlainText); QCOMPARE(ui.album->text(),track.album); QCOMPARE(ui.year->text(),track.releaseDate);
    QCOMPARE(http.requestCount("/cover.png"),1); view.clear(); QVERIFY(ui.title->text().isEmpty());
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
    music_data::Track track; track.title="Example title"; track.artist="Artist"; track.album="Album"; track.releaseDate="2024";
    track.metadataState=music_data::Track::MetadataState::Matched; track.coverState=music_data::Track::CoverState::Available; track.details["Length"]="3:05";
    track.coverUrl=http.url("/art.png").toString(); track.details["Release country"]="PL"; track.details["Release status"]="Official";
    track.links["MusicBrainz"].append(QUrl("https://musicbrainz.org/recording/"+RecordingId));
    const QList<QAbstractButton *> buttons={ui->stop,ui->playPause,ui->favorite,ui->record,ui->volume,ui->infoApp,ui->menuButton,ui->themeButton,ui->minplr,ui->tryIcon};
    window.show(); ui->tabRadioListWidget->setCurrentWidget(ui->musicTab); ui->recordLabel->setText("Recording: 123,456,789 bytes");
    view->setTrack(track);
    for(auto type:{Theme::Type::System,Theme::Type::Dark,Theme::Type::Classic,Theme::Type::Cyberpunk}) {
        QVERIFY(theme.applyTheme(type));
        QTRY_COMPARE(ui->cover->pixmap().toImage().pixelColor(0,0),QColor(Qt::blue));
        for(int width:{980,720}) {
            window.resize(width,660); QCoreApplication::processEvents(); ui->horizontalBarLayout->activate();
            QVERIFY2(window.width()<=width,qPrintable(QString("Window minimum exceeded %1: %2").arg(width).arg(window.width())));
            QList<QRect> occupied;
            for(auto *button:buttons) {
                QVERIFY(button->isVisible()); QVERIFY(button->width()>=36); QVERIFY(button->height()>=42);
                QVERIFY(button->width()>=button->iconSize().width()+12);
                if (width == 980) QCOMPARE(button->size(), button == ui->playPause ? QSize(52,46) : QSize(46,42));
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
            auto readableLink = [&] {
                const auto anchor = ui->linksBrowser->document()->find("https://musicbrainz.org");
                if (anchor.isNull() || !anchor.charFormat().isAnchor() || !anchor.charFormat().fontUnderline()) return false;
                const auto text = anchor.charFormat().foreground().color();
                const auto surface = ui->linksBrowser->viewport()->grab().toImage().pixelColor(0,0);
                return contrast(text, surface) >= 4.5;
            };
            QTRY_VERIFY(readableLink()); // Theme changes must update existing metadata without another setTrack.
            QCOMPARE(ui->themeButton->popupMode(),QToolButton::MenuButtonPopup);
            QStyleOptionToolButton option; option.initFrom(ui->themeButton);
            option.features=QStyleOptionToolButton::MenuButtonPopup|QStyleOptionToolButton::HasMenu;
            option.subControls=QStyle::SC_ToolButton|QStyle::SC_ToolButtonMenu;
            const auto arrow=ui->themeButton->style()->subControlRect(QStyle::CC_ToolButton,&option,QStyle::SC_ToolButtonMenu,ui->themeButton);
            QVERIFY(arrow.width()>=8);
            // Check visible pixels: QSS centers the icon on the button and overlays the separate menu area.
            const auto face=option.rect;
            const auto original=ui->themeButton->icon(); QPixmap marker(QSize(22,22)*window.devicePixelRatioF());
            marker.setDevicePixelRatio(window.devicePixelRatioF()); marker.fill(Qt::magenta);
            ui->themeButton->setIcon(QIcon(marker));
            const auto rendered=ui->themeButton->grab().toImage(); QRect glyph;
            for(int y=0;y<rendered.height();++y) for(int x=0;x<rendered.width();++x)
                if(rendered.pixelColor(x,y)==QColor(Qt::magenta)) glyph=glyph.united(QRect(x,y,1,1));
            QVERIFY(!glyph.isEmpty());
            const auto logicalCenter=QPointF(glyph.center())/rendered.devicePixelRatio();
            QVERIFY2(glyph.right()/rendered.devicePixelRatio()<arrow.left(),"Icon overlaps the menu arrow area");
            QVERIFY2(qAbs(logicalCenter.x()-face.center().x())<=1.5,qPrintable(QString("Icon center %1, face %2").arg(logicalCenter.x()).arg(face.center().x())));
            QVERIFY(qAbs(logicalCenter.y()-face.center().y())<=1.5);
            ui->themeButton->setIcon(original);
            if(width==720){
                auto *menu=ui->themeButton->menu();QVERIFY(menu);QCOMPARE(menu->actions().size(),4);
                QSignalSpy opened(menu,&QMenu::aboutToShow);
                for(const auto point:{QPoint(3,ui->themeButton->height()/2),arrow.center()}){
                    QTimer::singleShot(0,menu,&QMenu::close);
                    QTest::mouseClick(ui->themeButton,Qt::LeftButton,Qt::NoModifier,point);
                }
                QCOMPARE(opened.size(),2); // Main face and arrow both retain access to the same menu.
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
        QCOMPARE(latest.metadataState,shared?M::Ambiguous:M::Matched);QCOMPARE(latest.album,album);QCOMPARE(ui.album->text(),album);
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

QTEST_MAIN(TuneScapeTests)

#include "tst_tunescapetests.moc"
