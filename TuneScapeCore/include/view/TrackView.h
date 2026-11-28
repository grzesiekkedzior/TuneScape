#ifndef TRACKVIEW_H
#define TRACKVIEW_H
#include "include/IconLoader.h"
#include "include/music_data/models/Track.h"
#include <QLabel>
#include <QTextBrowser>
namespace Ui { class MainWindow; }
namespace music_data { struct Track; class ResolverService; }
class QPushButton;
class AlbumSelectionDialog;
class TrackView : public QObject
{
    Q_OBJECT
public:
    explicit TrackView(Ui::MainWindow *ui, QObject *parent = nullptr, IconLoader *images = nullptr);
    ~TrackView() override;
    void setResolver(music_data::ResolverService *resolver);
    void setStationActive(bool active);
public slots:
    void setTrack(const music_data::Track &track);
    void clear();
    void refreshArtwork();
private:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void cancelCover();
    void renderLinks();
    void renderDescription();
    void fitTextBrowsers();
    void openAlbumSelection();
    QPointer<QLabel> m_cover, m_title, m_artist, m_album, m_year;
    QPointer<QLabel> m_playerArtwork, m_stationArtwork;
    QPointer<QTextBrowser> m_links, m_description;
    QPointer<IconLoader> m_images;
    IconLoader::RequestId m_request = 0;
    QMetaObject::Connection m_coverTransport;
    quint64 m_generation = 0;
    bool m_stationActive = false;
    QPixmap m_defaultCover;
    QPixmap m_coverImage;
    qint64 m_displayedCoverKey = 0;
    QSize m_displayedCoverBounds;
    qreal m_displayedCoverDpr = 0;
    QString m_coverUrl, m_imageMessage;
    music_data::Track m_track;
    QPointer<music_data::ResolverService> m_resolver;
    QPointer<QPushButton> m_chooseAlbum;
    QPointer<AlbumSelectionDialog> m_albumDialog;
};
#endif
