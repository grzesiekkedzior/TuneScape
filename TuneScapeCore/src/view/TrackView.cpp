#include "include/view/TrackView.h"
#include "include/music_data/MetadataDebugLog.h"
#include "include/music_data/services/ResolverService.h"
#include "include/music_data/models/Track.h"
#include "ui_mainwindow.h"
#include "include/view/AlbumSelectionDialog.h"
#include <QPushButton>
#include <QEvent>
#include <QIcon>
#include <QTextDocument>
#include <QTimer>
#include <QtMath>
#include <utility>

TrackView::TrackView(Ui::MainWindow *ui, QObject *parent, IconLoader *images)
    : QObject(parent), m_cover(ui->cover), m_title(ui->title), m_artist(ui->artist),
      m_album(ui->album), m_year(ui->year), m_playerArtwork(ui->playerArtwork),
      m_stationArtwork(ui->infoLabel), m_links(ui->linksBrowser), m_description(ui->description),
      m_images(images ? images : new IconLoader(this)), m_defaultCover(ui->cover->pixmap())
{
    for (auto *label : {ui->title, ui->artist, ui->album, ui->year}) {
        label->setTextFormat(Qt::PlainText);
        auto policy = label->sizePolicy();
        policy.setHorizontalPolicy(QSizePolicy::Ignored);
        label->setSizePolicy(policy);
    }
    m_cover->installEventFilter(this);
    m_description->viewport()->installEventFilter(this);
    m_links->viewport()->installEventFilter(this);
    m_links->installEventFilter(this);
    m_description->setFrameShape(QFrame::NoFrame);
    m_description->setTextInteractionFlags(Qt::TextSelectableByMouse);
    ui->trackLayout->setAlignment(Qt::AlignTop);
    m_links->setOpenExternalLinks(true);
    m_chooseAlbum=new QPushButton(tr("Wybierz album\xe2\x80\xa6"),ui->musicTab);
    m_chooseAlbum->setObjectName("chooseAlbumButton");m_chooseAlbum->setMaximumWidth(220);
    ui->trackLayout->insertWidget(ui->trackLayout->indexOf(ui->description), m_chooseAlbum, 0, Qt::AlignLeft);
    connect(m_chooseAlbum,&QPushButton::clicked,this,&TrackView::openAlbumSelection);
    connect(m_cover, &QObject::destroyed, this, [this] { cancelCover(); });
    clear();
}
TrackView::~TrackView() { if(m_albumDialog)m_albumDialog->close();cancelCover(); }
void TrackView::setResolver(music_data::ResolverService *resolver)
{
    if(m_albumDialog)m_albumDialog->close();
    m_resolver=resolver;
}

void TrackView::setStationActive(bool active)
{
    if (m_stationActive == active)
        return;
    m_stationActive = active;
    if (!m_track.isValid())
        renderDescription();
}
void TrackView::openAlbumSelection()
{
    if(!m_resolver||!m_track.isValid())return;
    if(m_albumDialog){m_albumDialog->show();m_albumDialog->raise();return;}
    m_albumDialog=new AlbumSelectionDialog(m_resolver,m_images,m_track,m_cover->window());
    auto *dialog=m_albumDialog.data();
    connect(dialog,&QDialog::finished,this,[this,dialog]{if(m_albumDialog==dialog)m_albumDialog=nullptr;});
    m_albumDialog->open();
}
void TrackView::cancelCover()
{
    ++m_generation;
    disconnect(std::exchange(m_coverTransport, {}));
    const auto request = std::exchange(m_request, 0);
    if (m_images) m_images->cancel(request);
}
void TrackView::setTrack(const music_data::Track &track)
{
    if (!track.isValid()) { clear(); return; }
    if (!m_cover || !m_title || !m_artist || !m_album || !m_year || !m_links || !m_description) return;
    m_track = track;
    if(m_chooseAlbum)m_chooseAlbum->setText(track.savedAlbumChoice&&track.albumCandidates.isEmpty()?tr("Reset album choice\xe2\x80\xa6"):tr("Wybierz album\xe2\x80\xa6"));
    if(m_chooseAlbum)m_chooseAlbum->setVisible(m_resolver && (track.savedAlbumChoice
        || (track.albumOrigin==music_data::Track::AlbumOrigin::None&&!track.albumCandidates.isEmpty())
        || (track.albumMatch==music_data::Track::AlbumMatch::Representative&&track.albumCandidates.size()>1)));
    if(m_albumDialog)m_albumDialog->updateCandidates(track);
    m_title->setText(track.title);
    m_artist->setText(track.artist);
    m_album->setText(track.album);
    m_year->setText(track.releaseDate);
    for (auto *label : {m_title.data(), m_artist.data(), m_album.data(), m_year.data()})
        label->setVisible(!label->text().isEmpty());
    renderLinks();
    // Partial metadata/links for the same cover must not cancel its in-flight image or flash a placeholder.
    if (m_coverUrl == track.coverUrl) { renderDescription(); return; }
    cancelCover();
    m_coverUrl = track.coverUrl;
    m_coverImage = {};
    m_imageMessage.clear();
    if (!m_images || track.coverUrl.isEmpty()) { renderDescription(); return; }
    m_imageMessage = tr("Loading cover image...");
    renderDescription();
    const auto generation = m_generation;
    const quint64 trackId = m_resolver ? m_resolver->token() : 0;
    QElapsedTimer elapsed;
    if (auto &log = music_data::MetadataDebugLog::instance(); log.isEnabled()) {
        elapsed.start();
        log.write("cover-image", trackId, {{"phase", "load"}, {"url", m_coverUrl}});
        const auto url = QUrl(m_coverUrl);
        m_coverTransport = connect(m_images, &IconLoader::diagnostic, this,
            [this, url, trackId](const QJsonObject &event) {
                if (QUrl(event["url"].toString()) != url)
                    return;
                disconnect(std::exchange(m_coverTransport, {}));
                music_data::MetadataDebugLog::instance().write("cover-image", trackId, event);
            });
    }
    m_request = m_images->request(QUrl(track.coverUrl), QSize(380, 380), m_cover->devicePixelRatioF(), this,
        [this, generation, trackId, elapsed](auto id, const QPixmap &image) {
            if (generation != m_generation || id != m_request || !m_cover) return;
            m_request = 0;
            if (elapsed.isValid()) {
                music_data::MetadataDebugLog::instance().write("cover-image", trackId, {
                    {"phase", "result"}, {"url", m_coverUrl},
                    {"outcome", image.isNull() ? "unavailable" : "displayed"}, {"elapsedMs", elapsed.elapsed()}});
            }
            if (!image.isNull()) {
                m_coverImage = image;
                m_imageMessage = tr("Cover loaded.");
            } else {
                m_imageMessage = tr("The cover URL was found, but the image could not be downloaded or decoded.");
            }
            renderDescription();
        });
}
void TrackView::clear()
{
    cancelCover();
    m_track = {};
    if(m_chooseAlbum)m_chooseAlbum->hide();
    m_coverUrl.clear();
    m_imageMessage.clear();
    m_coverImage = {};
    for (const auto &label : {m_title, m_artist, m_album, m_year}) if (label) { label->clear(); label->hide(); }
    if (m_links) { m_links->clear(); m_links->hide(); }
    renderDescription();
}

void TrackView::refreshArtwork()
{
    if (!m_cover) return;
    const bool hasCover = !m_coverImage.isNull();
    const auto coverBounds = m_cover->contentsRect().size();
    const auto &cover = hasCover ? m_coverImage : m_defaultCover;
    const auto dpr = m_cover->devicePixelRatioF();
    if (cover.cacheKey() != m_displayedCoverKey || coverBounds != m_displayedCoverBounds
        || dpr != m_displayedCoverDpr) {
        auto scaled = cover.scaled(coverBounds * dpr, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        scaled.setDevicePixelRatio(dpr);
        m_cover->setPixmap(scaled);
        m_displayedCoverKey = cover.cacheKey();
        m_displayedCoverBounds = coverBounds;
        m_displayedCoverDpr = dpr;
    }
    if (m_playerArtwork) {
        const auto stationImage = m_stationArtwork ? m_stationArtwork->pixmap() : QPixmap{};
        const auto &preview = hasCover ? m_coverImage : stationImage;
        m_playerArtwork->setPixmap(QIcon(preview).pixmap(m_playerArtwork->contentsRect().size(),
                                                       m_playerArtwork->devicePixelRatioF()));
    }
    m_cover->setToolTip((m_track.coverError.isEmpty() ? m_coverUrl : QString("HTTP %1: %2").arg(m_track.coverHttpStatus).arg(m_track.coverError)).toHtmlEscaped());
}

void TrackView::renderLinks()
{
    if (!m_links) return;
    m_links->ensurePolished();
    // Rich-text anchors otherwise keep Qt's default blue on dark QSS surfaces.
    // Use the theme's readable text color and preserve underlining and targets.
    const auto color = m_links->palette().color(QPalette::Text).name();
    QString html;
    for (auto it = m_track.links.cbegin(); it != m_track.links.cend(); ++it) {
        QString links;
        for (const auto &url : it.value()) {
            if (url.scheme() != "https" && url.scheme() != "http") continue;
            links += QString::fromUtf8("\xe2\x80\xa2 <a style=\"color:%1;text-decoration:underline\" href=\"%2\">%3</a><br>")
                .arg(color, url.toString(QUrl::FullyEncoded).toHtmlEscaped(), url.toDisplayString().toHtmlEscaped());
        }
        if (!links.isEmpty()) html += "<b>" + it.key().toHtmlEscaped() + "</b><br>" + links + "<br>";
    }
    m_links->setHtml(html);
    m_links->setVisible(!html.isEmpty());
    fitTextBrowsers();
}

void TrackView::renderDescription()
{
    if (!m_description) return;
    QString status;
    if (!m_track.isValid())
        status = m_stationActive ? tr("Waiting for track information from the stream.")
                                 : tr("Start playback to see current track information.");
    else switch (m_track.metadataState) {
    case music_data::Track::MetadataState::Searching: status = tr("Looking up track information..."); break;
    case music_data::Track::MetadataState::Matched:
        status = m_track.recordingId.isEmpty() ? tr("Artist and track matched; the exact recording version is unknown.")
                                               : tr("Recording identified by MusicBrainz.");
        break;
    case music_data::Track::MetadataState::NoMatch: status = tr("No matching recording found. Showing stream metadata."); break;
    case music_data::Track::MetadataState::Ambiguous:
        status = m_track.releaseGroupId.isEmpty() ? tr("Several recordings match. Album and cover have not been selected.")
            : tr("Several recordings match. Showing only their shared album; the recording version is unknown.");
        break;
    case music_data::Track::MetadataState::RequestError: status = tr("Metadata service unavailable. Showing stream metadata."); break;
    case music_data::Track::MetadataState::NoResults: status = tr("MusicBrainz returned no recordings. Showing stream metadata."); break;
    case music_data::Track::MetadataState::Incomplete: status = tr("The limited search is incomplete. No reliable recording has been selected."); break;
    }
    if(m_track.albumOrigin==music_data::Track::AlbumOrigin::User)status=tr("Album selected by you. The broadcast edition has not been identified.");
    QString cover;
    switch (m_track.coverState) {
    case music_data::Track::CoverState::None: break;
    case music_data::Track::CoverState::Pending: cover = tr("Looking for cover artwork..."); break;
    case music_data::Track::CoverState::Available: break;
    case music_data::Track::CoverState::NoRelease: cover = tr("No album or release information is available."); break;
    case music_data::Track::CoverState::AmbiguousRelease: cover = tr("Several releases are possible. No album or edition has been selected."); break;
    case music_data::Track::CoverState::Unavailable: cover = tr("No cover is available from Cover Art Archive."); break;
    case music_data::Track::CoverState::RequestError: cover = tr("The cover service request failed."); break;
    }
    if (!m_imageMessage.isEmpty()) cover = m_imageMessage;
    QString html = "<p>" + status.toHtmlEscaped() + "</p>";
    if(m_track.albumMatch==music_data::Track::AlbumMatch::Exact)
        html+="<p>"+tr("MusicBrainz identifies a single catalog edition; this does not confirm the broadcast source.").toHtmlEscaped()+"</p>";
    if(m_track.albumMatch==music_data::Track::AlbumMatch::Representative&&m_track.albumOrigin!=music_data::Track::AlbumOrigin::User)
        html+="<p>"+tr("Representative album; the exact edition is unknown.").toHtmlEscaped()+"</p>";
    if(!m_track.choiceError.isEmpty())html+="<p>"+m_track.choiceError.toHtmlEscaped()+"</p>";
    if (!cover.isEmpty()) html += "<p>" + cover.toHtmlEscaped() + "</p>";
    for (auto it = m_track.details.cbegin(); it != m_track.details.cend(); ++it)
        html += "<b>" + it.key().toHtmlEscaped() + ":</b> " + it.value().toHtmlEscaped() + "<br>";
    m_description->setHtml(html);
    m_description->show();
    m_description->setToolTip(m_track.metadataError.toHtmlEscaped());
    refreshArtwork();
    fitTextBrowsers();
}

void TrackView::fitTextBrowsers()
{
    for (const auto &browser : {m_description, m_links}) {
        if (!browser) continue;
        browser->document()->setTextWidth(qMax(1, browser->viewport()->width()));
        const auto height = qBound(40, qCeil(browser->document()->size().height()) + 2 * browser->frameWidth() + 6, 180);
        browser->setFixedHeight(height);
    }
}

bool TrackView::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_links && (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange))
        QTimer::singleShot(0, this, &TrackView::renderLinks);
    bool resize = event->type() == QEvent::Resize || event->type() == QEvent::Show;
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    resize |= event->type() == QEvent::DevicePixelRatioChange;
#endif
    if (resize) {
        if (watched == m_cover) QTimer::singleShot(0, this, &TrackView::refreshArtwork);
        else QTimer::singleShot(0, this, &TrackView::fitTextBrowsers);
    }
    return QObject::eventFilter(watched, event);
}
