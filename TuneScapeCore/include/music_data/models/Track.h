#ifndef TRACK_H
#define TRACK_H
#include <QList>
#include <QMap>
#include <QString>
#include <QUrl>

namespace music_data {

struct Track
{
    enum class MetadataState { Searching, Matched, NoMatch, Ambiguous, RequestError };
    enum class CoverState { None, Pending, Available, NoRelease, AmbiguousRelease, Unavailable, RequestError };
    QString artist;
    QString title;
    QString album;
    QString releaseDate;
    QString coverUrl;
    QMap<QString, QList<QUrl>> links;
    QMap<QString, QString> details;
    QString recordingId;
    QString releaseId;
    QString releaseGroupId;
    MetadataState metadataState = MetadataState::Searching;
    CoverState coverState = CoverState::None;
    QString metadataError;
    QString coverError;
    int coverHttpStatus = 0;

    bool isValid() const { return !title.trimmed().isEmpty(); }
};
} // namespace music_data
#endif // TRACK_H
