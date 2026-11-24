#ifndef TRACKVIEW_H
#define TRACKVIEW_H
#include "include/IconLoader.h"
#include "include/music_data/models/Track.h"
#include <QLabel>
#include <QTextBrowser>
namespace Ui { class MainWindow; }
namespace music_data { struct Track; }
class TrackView : public QObject
{
    Q_OBJECT
public:
    explicit TrackView(Ui::MainWindow *ui, QObject *parent = nullptr, IconLoader *images = nullptr);
    ~TrackView() override;
public slots:
    void setTrack(const music_data::Track &track);
    void clear();
private:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void cancelCover();
    void renderCover();
    void renderLinks();
    void renderDescription();
    void fitTextBrowsers();
    QPointer<QLabel> m_cover, m_title, m_artist, m_album, m_year;
    QPointer<QTextBrowser> m_links, m_description;
    QPointer<IconLoader> m_images;
    IconLoader::RequestId m_request = 0;
    quint64 m_generation = 0;
    QPixmap m_defaultCover;
    QPixmap m_coverImage;
    QString m_coverUrl, m_imageMessage;
    music_data::Track m_track;
};
#endif
