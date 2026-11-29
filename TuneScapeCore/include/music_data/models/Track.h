#ifndef TRACK_H
#define TRACK_H
#include <QList>
#include <QMap>
#include <QString>
#include <QUrl>

namespace music_data {

struct AlbumCandidate
{
    QString id, title, artist, year, type, version;
    int priority=0; // Display order only; never evidence of a broadcast match.
    bool operator==(const AlbumCandidate &other) const {
        return id==other.id && title==other.title && artist==other.artist && year==other.year && type==other.type && version==other.version && priority==other.priority;
    }
};

struct Track
{
    enum class MetadataState { Searching, Matched, NoMatch, Ambiguous, RequestError, NoResults, Incomplete };
    enum class CoverState { None, Pending, Available, NoRelease, AmbiguousRelease, Unavailable, RequestError };
    enum class AlbumOrigin { None, Automatic, User };
    enum class AlbumMatch { None, Exact, Representative, Ambiguous };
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
    QList<AlbumCandidate> albumCandidates;
    AlbumOrigin albumOrigin = AlbumOrigin::None;
    AlbumMatch albumMatch = AlbumMatch::None;
    bool candidatesLoading = false;
    bool savedAlbumChoice = false;
    QString choiceError;

    bool isValid() const { return !title.trimmed().isEmpty(); }
};
} // namespace music_data
#endif // TRACK_H
