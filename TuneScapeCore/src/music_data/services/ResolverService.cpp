#include "include/music_data/services/ResolverService.h"
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>
#include <QUuid>

using namespace music_data;
namespace {
QString key(const QString &value) { return MusicBrainzClient::comparableText(value); }
bool mbid(const QString &value) { return !QUuid(value).isNull(); }
QString artist(const QJsonObject &json)
{
    QString name;
    for (const auto &credit : json["artist-credit"].toArray()) {
        const auto object = credit.toObject();
        name += object["name"].toString(object["artist"].toObject()["name"].toString()) + object["joinphrase"].toString();
    }
    return name.trimmed();
}

bool matchingRecording(const QueryData &query, const QJsonObject &recording)
{
    if (recording["video"].toBool() || (!query.artist.isEmpty() && key(artist(recording)) != key(query.artist))) return false;
    const auto wanted = MusicBrainzClient::titleVersion(query.title);
    const auto found = MusicBrainzClient::titleVersion(recording["title"].toString());
    if (key(wanted.first) != key(found.first)) return false;
    const auto version = key(found.second + ' ' + recording["disambiguation"].toString());
    static const QRegularExpression distinct("\\b(live|remix|mix|edit|acoustic|demo|instrumental|karaoke|extended|re-recorded|rerecorded)\\b");
    const auto hint = key(wanted.second);
    // Mastering changes do not establish a separate recording in MusicBrainz.
    if (hint.isEmpty() || hint.contains("remaster"))
        return !distinct.match(version).hasMatch() && (found.second.isEmpty() || key(found.second).contains("remaster"));
    const auto words = hint.split(QRegularExpression("[^\\p{L}\\p{N}]+"), Qt::SkipEmptyParts);
    for (const auto &word : words)
        if (!QRegularExpression("\\b" + QRegularExpression::escape(word) + "\\b").match(version).hasMatch()) return false;
    return !words.isEmpty();
}

QMap<QString, QJsonObject> albumGroups(const QJsonArray &releases, const QueryData &query)
{
    QMap<QString, QJsonObject> all, albums;
    const auto hint = key(MusicBrainzClient::titleVersion(query.title).second);
    for (const auto &value : releases) {
        const auto release = value.toObject();
        const auto group = release["release-group"].toObject();
        const auto id = group["id"].toString();
        if (!mbid(id)) continue;
        all.insert(id, group);
        if (group["primary-type"].toString() != "Album") continue;
        const auto status = release["status"].toString();
        if (!status.isEmpty() && status != "Official") continue;
        const auto creditedArtist = artist(release);
        if (!creditedArtist.isEmpty() && !query.artist.isEmpty() && key(creditedArtist) != key(query.artist)) continue;
        bool unsuitable = false;
        for (const auto &type : group["secondary-types"].toArray()) {
            const auto name = key(type.toString());
            if (name == "compilation" || name == "dj-mix" || (name == "live" && !hint.contains("live"))
                || (name == "remix" && !hint.contains("mix"))) unsuitable = true;
        }
        if (!unsuitable) albums.insert(id, group);
    }
    // A unique associated group remains useful even if its type is absent (older responses/singles).
    return !albums.isEmpty() ? albums : all;
}
}

ResolverService::ResolverService(MusicBrainzClient *mbc, CoverArtClient *cac, ExternalLinksClient *elc, QObject *parent)
    : QObject(parent), m_musicBrainzClient(mbc), m_coverArtClient(cac), m_externalLinksClient(elc)
{
    mbc->setParent(this);
    cac->setParent(this);
    elc->setParent(this);
    elc->useQueue(&mbc->requests(), mbc->baseUrl());
    connect(mbc, &MusicBrainzClient::searchFinished, this, &ResolverService::handleSearchResult);
    connect(mbc, &MusicBrainzClient::lookupFinished, this, &ResolverService::handleLookupResult);
    connect(cac, &CoverArtClient::coverFinished, this, &ResolverService::handleCoverResult);
    connect(elc, &ExternalLinksClient::linksReady, this, &ResolverService::handleLinksResult);
    connect(mbc, &MusicBrainzClient::requestFailed, this, [this](auto token, const auto &message) {
        if (token != m_generation || (m_stage != Stage::Search && m_stage != Stage::Lookup)) return;
        m_stage = Stage::Idle;
        m_track.metadataState = Track::MetadataState::RequestError;
        m_track.metadataError = message;
        emit trackReady(m_track);
        emit error(message);
    });
    connect(cac, &CoverArtClient::requestFailed, this, [this](auto token, int status, const auto &message) {
        if (token != m_generation || m_stage != Stage::Enrich || m_coverReady) return;
        m_track.coverState = status == 404 ? Track::CoverState::Unavailable : Track::CoverState::RequestError;
        m_track.coverHttpStatus = status;
        m_track.coverError = message;
        m_coverReady = true;
        checkReady();
    });
}
ResolverService::~ResolverService()
{
    m_musicBrainzClient->cancel();
    m_coverArtClient->cancel();
}
void ResolverService::cancel()
{
    ++m_generation;
    m_stage = Stage::Idle;
    m_key.clear();
    m_track = {};
    m_musicBrainzClient->cancel();
    m_coverArtClient->cancel();
    emit cleared();
}
void ResolverService::resolveTrack(const QString &query)
{
    const auto data = MusicBrainzClient::extractData(query);
    const auto next = key(data.artist) + QChar(0x1f) + key(data.title);
    if (!m_key.isEmpty() && m_key == next) return;
    cancel();
    if (!MusicBrainzClient::isValidTrack(data)) return;
    m_query = data;
    m_key = next;
    m_track.artist = data.artist;
    m_track.title = data.title;
    const auto token = m_generation;
    m_stage = Stage::Search;
    emit trackReady(m_track); // Keep trustworthy stream text even if enrichment fails.
    if (token == m_generation && m_stage == Stage::Search)
        m_musicBrainzClient->searchRecording(query, token);
}
void ResolverService::handleSearchResult(quint64 token, const QJsonObject &json)
{
    if (token != m_generation || m_stage != Stage::Search) return;
    m_stage = Stage::Idle;
    QMap<QString, QJsonObject> candidates;
    for (const auto &value : json["recordings"].toArray()) {
        const auto recording = value.toObject();
        const auto id = recording["id"].toString();
        if (mbid(id) && matchingRecording(m_query, recording)) candidates.insert(id, recording);
    }
    if (candidates.size() > 1) {
        m_track.metadataState = Track::MetadataState::Ambiguous;
        QMap<QString, QJsonObject> common;
        bool first = true;
        for (const auto &candidate : candidates) {
            const auto groups = albumGroups(candidate["releases"].toArray(), m_query);
            if (first) { common = groups; first = false; }
            else for (auto it = common.begin(); it != common.end();) {
                if (!groups.contains(it.key())) it = common.erase(it); else ++it;
            }
        }
        const auto results = json["recordings"].toArray().size();
        const bool complete = json["count"].toInt(results) <= results && json["offset"].toInt() == 0
            && (json.contains("count") || results < 5);
        if (complete && common.size() == 1 && !m_query.artist.isEmpty()) {
            m_track.album = common.first()["title"].toString();
            m_track.releaseGroupId = common.firstKey();
            m_track.coverState = Track::CoverState::Pending;
            m_track.links["MusicBrainz"].append(QUrl("https://musicbrainz.org/release-group/" + common.firstKey()));
            m_coverReady = false;
            m_linksReady = true;
            m_stage = Stage::Enrich;
            checkReady();
            if (token == m_generation && m_stage == Stage::Enrich)
                m_coverArtClient->getReleaseGroupCover(m_track.releaseGroupId, token);
        } else emit trackReady(m_track);
    } else if (candidates.size() == 1) {
        m_recording = candidates.firstKey();
        m_stage = Stage::Lookup;
        m_musicBrainzClient->getRecordingByID(m_recording, token);
    } else {
        m_track.metadataState = Track::MetadataState::NoMatch;
        emit trackReady(m_track);
    }
}
void ResolverService::handleLookupResult(quint64 token, const QJsonObject &json)
{
    if (token != m_generation || m_stage != Stage::Lookup) return;
    m_stage = Stage::Idle;
    if (json["id"].toString() != m_recording || !matchingRecording(m_query, json)) {
        m_track.metadataState = Track::MetadataState::NoMatch;
        emit trackReady(m_track);
        return;
    }
    const auto name = artist(json);
    if (!m_query.artist.isEmpty() && key(name) != key(m_query.artist)) {
        m_track.metadataState = Track::MetadataState::NoMatch;
        emit trackReady(m_track);
        return;
    }
    // Keep an explicit ICY version hint when MB stores it only in disambiguation.
    m_track.title = MusicBrainzClient::titleVersion(m_query.title).second.isEmpty() ? json["title"].toString() : m_query.title;
    m_track.artist = name;
    m_track.metadataState = Track::MetadataState::Matched;
    m_track.recordingId = m_recording;
    m_track.links["MusicBrainz"].append(QUrl("https://musicbrainz.org/recording/" + m_recording));
    const auto length = json["length"].toInt();
    if (length > 0) m_track.details[tr("Length")] = QString("%1:%2").arg(length / 60000).arg((length / 1000) % 60, 2, 10, QChar('0'));
    if (!json["disambiguation"].toString().isEmpty()) m_track.details[tr("Recording version")] = json["disambiguation"].toString();
    const auto releases = json["releases"].toArray();
    QMap<QString, QJsonObject> editions;
    QMap<QString, QJsonObject> groups;
    bool nestedGroupsComplete = !releases.isEmpty();
    bool validEditions = true;
    for (const auto &value : releases) {
        const auto release = value.toObject();
        const auto id = release["id"].toString();
        if (mbid(id)) editions.insert(id, release);
        else validEditions = false;
        const auto group = release["release-group"].toObject();
        const auto groupId = group["id"].toString();
        if (mbid(groupId)) groups.insert(groupId, group);
        else nestedGroupsComplete = false;
    }
    const bool allReleases = json["release-count"].toInt(releases.size()) <= releases.size()
        && (json.contains("release-count") || releases.size() < 25);
    const auto rootGroups = json["release-groups"].toArray();
    const bool allRootGroups = !rootGroups.isEmpty() && json["release-group-count"].toInt(rootGroups.size()) <= rootGroups.size()
        && (json.contains("release-group-count") || rootGroups.size() < 25);
    for (const auto &value : rootGroups) {
        const auto group = value.toObject();
        if (mbid(group["id"].toString())) groups.insert(group["id"].toString(), group);
    }
    auto groupSources = releases;
    for (const auto &group : rootGroups) groupSources.append(QJsonObject{{"release-group", group}});
    const auto selectedGroups = albumGroups(groupSources, m_query);
    m_track.coverState = Track::CoverState::NoRelease;
    const bool groupsNotTruncated = json["release-group-count"].toInt(groups.size()) <= groups.size();
    const bool masteringHint = key(MusicBrainzClient::titleVersion(m_query.title).second).contains("remaster");
    if (!masteringHint && allReleases && validEditions && editions.size() == 1 && groups.size() <= 1
        && json["release-group-count"].toInt(groups.size()) <= 1) {
        const auto release = editions.first();
        m_track.releaseId = editions.firstKey();
        m_track.album = release["title"].toString();
        m_track.releaseDate = release["date"].toString();
        m_track.links["MusicBrainz"].append(QUrl("https://musicbrainz.org/release/" + m_track.releaseId));
        if (!release["country"].toString().isEmpty()) m_track.details[tr("Release country")] = release["country"].toString();
        if (!release["status"].toString().isEmpty()) m_track.details[tr("Release status")] = release["status"].toString();
        m_track.coverState = Track::CoverState::Pending;
    } else if (selectedGroups.size() == 1 && groupsNotTruncated && (allRootGroups || (allReleases && nestedGroupsComplete))) {
        // A known album family is not a known physical edition. Use CAA's curated group image.
        m_track.releaseGroupId = selectedGroups.firstKey();
        m_track.album = selectedGroups.first()["title"].toString();
        m_track.links["MusicBrainz"].append(QUrl("https://musicbrainz.org/release-group/" + m_track.releaseGroupId));
        m_track.coverState = Track::CoverState::Pending;
    } else if (!releases.isEmpty() || !rootGroups.isEmpty()) {
        m_track.coverState = Track::CoverState::AmbiguousRelease;
    }
    const auto credits = json["artist-credit"].toArray();
    const auto artistId = credits.isEmpty() ? QString() : credits.first().toObject()["artist"].toObject()["id"].toString();
    m_coverReady = m_track.coverState != Track::CoverState::Pending;
    m_linksReady = !mbid(artistId);
    m_stage = Stage::Enrich;
    checkReady(); // Present known metadata immediately; links and image lookup are independent.
    if (token != m_generation || m_stage != Stage::Enrich) return;
    if (!m_coverReady) {
        if (!m_track.releaseId.isEmpty()) m_coverArtClient->getCover(m_track.releaseId, token);
        else m_coverArtClient->getReleaseGroupCover(m_track.releaseGroupId, token);
    }
    if (!m_linksReady) m_externalLinksClient->getInfoByMbid(artistId, token);
}
void ResolverService::handleCoverResult(quint64 token, const QJsonObject &json)
{
    if (token != m_generation || m_stage != Stage::Enrich || m_coverReady) return;
    const auto images = json["images"].toArray();
    QUrl selected;
    QUrl fallback;
    for (const auto &value : images) {
        const auto image = value.toObject();
        if (image.contains("approved") && !image["approved"].toBool()) continue;
        QUrl url;
        for (const auto &candidate : {image["thumbnails"].toObject()["250"].toString(), image["image"].toString()}) {
            const QUrl parsed(candidate);
            if (parsed.isValid() && !parsed.host().isEmpty() && (parsed.scheme() == "http" || parsed.scheme() == "https")) {
                url = parsed;
                break;
            }
        }
        if (url.isEmpty()) continue;
        if (image["front"].toBool() || image["types"].toArray().contains("Front")) { selected = url; break; }
        if (!image.contains("front") && fallback.isEmpty()) fallback = url;
    }
    if (selected.isEmpty()) selected = fallback;
    m_track.coverUrl = selected.toString();
    m_track.coverState = m_track.coverUrl.isEmpty() ? Track::CoverState::Unavailable : Track::CoverState::Available;
    m_coverReady = true;
    checkReady();
}
void ResolverService::handleLinksResult(quint64 token, const QMap<QString, QList<QUrl>> &links)
{
    if (token != m_generation || m_stage != Stage::Enrich || m_linksReady) return;
    for (auto it = links.cbegin(); it != links.cend(); ++it)
        for (const auto &url : it.value())
            if (!m_track.links[it.key()].contains(url)) m_track.links[it.key()].append(url);
    m_linksReady = true;
    checkReady();
}
void ResolverService::checkReady()
{
    if (m_stage == Stage::Enrich) {
        if (m_coverReady && m_linksReady) m_stage = Stage::Idle;
        emit trackReady(m_track);
    }
}
