#include "include/music_data/services/ResolverService.h"
#include "include/music_data/MetadataDebugLog.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <climits>
#include <QLoggingCategory>
#include <QRegularExpression>
#include <QSet>
#include <QUuid>
#include <algorithm>

using namespace music_data;
namespace {
Q_LOGGING_CATEGORY(metadataLog, "tunescape.musicbrainz", QtWarningMsg)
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

QString rejectionReason(const QueryData &query, const QJsonObject &recording)
{
    if (recording["video"].toBool()) return "video";
    if (!MusicBrainzClient::matchesArtist(query.artist,recording["artist-credit"].toArray())) return "artist";
    const auto wanted = MusicBrainzClient::titleVersion(query.title);
    const auto found = MusicBrainzClient::titleVersion(recording["title"].toString());
    const auto wantedTitle=MusicBrainzClient::comparableTitle(wanted.first);
    auto foundTitle=MusicBrainzClient::comparableTitle(found.first);
    // Observed catalog credit, not a mix/version: Jak my - z filmu „Nasza rewolucja”.
    // Only an unqualified query may omit it; explicit, different film names must still disagree.
    static const QRegularExpression film("\\s+-\\s+z\\s+filmu\\s+(?:\\x{201e}[^\\x{201d}]+\\x{201d}|\"[^\"]+\")$",QRegularExpression::CaseInsensitiveOption);
    const auto source=film.match(found.first);
    if(wantedTitle!=foundTitle&&!film.match(wanted.first).hasMatch()&&source.hasMatch())
        foundTitle=MusicBrainzClient::comparableTitle(found.first.left(source.capturedStart()));
    if (wantedTitle != foundTitle) return "title";
    const auto version = key(found.second + ' ' + recording["disambiguation"].toString());
    static const QRegularExpression distinct("\\b(live|remix|mix|edit|acoustic|demo|instrumental|karaoke|extended|re-recorded|rerecorded)\\b");
    const auto hint = key(wanted.second);
    // Mastering changes do not establish a separate recording in MusicBrainz.
    if (hint.isEmpty() || hint.contains("remaster"))
        return !distinct.match(version).hasMatch() && (found.second.isEmpty() || key(found.second).contains("remaster")) ? QString() : QString("version");
    const auto words = hint.split(QRegularExpression("[^\\p{L}\\p{N}]+"), Qt::SkipEmptyParts);
    for (const auto &word : words)
        if (!QRegularExpression("\\b" + QRegularExpression::escape(word) + "\\b").match(version).hasMatch()) return "version";
    return words.isEmpty() ? QString("version") : QString();
}
bool matchingRecording(const QueryData &query, const QJsonObject &recording) { return rejectionReason(query, recording).isEmpty(); }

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
        if (!creditedArtist.isEmpty() && !MusicBrainzClient::matchesArtist(query.artist,release["artist-credit"].toArray())) continue;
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
QUrl artwork(const QJsonObject &json)
{
    QUrl fallback;
    for (const auto &value : json["images"].toArray()) {
        const auto image = value.toObject();
        if (image.contains("approved") && !image["approved"].toBool()) continue;
        QUrl url;
        for (const auto &candidate : {image["thumbnails"].toObject()["250"].toString(), image["image"].toString()}) {
            const QUrl parsed(candidate);
            if (parsed.isValid() && !parsed.host().isEmpty() && (parsed.scheme()=="http" || parsed.scheme()=="https")) { url=parsed; break; }
        }
        if (url.isEmpty()) continue;
        if (image["front"].toBool() || image["types"].toArray().contains("Front")) return url;
        if (!image.contains("front") && fallback.isEmpty()) fallback=url;
    }
    return fallback;
}
}

ResolverService::ResolverService(MusicBrainzClient *mbc, CoverArtClient *cac, ExternalLinksClient *elc, QObject *parent, int searchBudgetMs, QString choicePath)
    : QObject(parent), m_musicBrainzClient(mbc), m_coverArtClient(cac), m_externalLinksClient(elc), m_searchBudgetMs(qMax(1, searchBudgetMs)), m_choices(std::move(choicePath))
{
    mbc->setParent(this);
    cac->setParent(this);
    elc->setParent(this);
    elc->useQueue(&mbc->requests(), mbc->baseUrl());
    connect(mbc, &MusicBrainzClient::diagnostic, this, &ResolverService::trace);
    m_searchDeadline.setSingleShot(true);
    m_searchDeadline.setTimerType(Qt::PreciseTimer);
    connect(&mbc->requests(), &JsonRequestQueue::retryScheduled, this, [this](quint64 token, qint64 attemptWindow) {
        if (token != m_generation || !m_searchDeadline.isActive()
            || (m_stage != Stage::Search && m_stage != Stage::Preference))
            return;
        // Preserve the original search budget in the absence of failures. A real retry
        // may wait through backoff without changing the matching or pagination rules.
        const auto remainingBudget = m_musicBrainzClient->requests().operationBudgetMs() - m_searchClock.elapsed();
        const auto desired = qMin(remainingBudget, attemptWindow + m_searchBudgetMs);
        if (desired > m_searchDeadline.remainingTime())
            m_searchDeadline.start(int(desired));
    });
    connect(&m_searchDeadline, &QTimer::timeout, this, [this] {
        if (m_stage != Stage::Search && m_stage != Stage::Preference) return;
        const bool preference=m_stage==Stage::Preference;
        m_musicBrainzClient->cancel(); // Retains cache, pacing clock and server backoff.
        m_stage = Stage::Idle;
        m_track.metadataState = Track::MetadataState::RequestError;
        m_track.metadataError = preference?tr("Saved album validation time budget exceeded"):tr("Metadata search time budget exceeded");
        const auto token = m_generation;
        trace(token, {{"phase", "search-decision"}, {"outcome", preference?"preference-time-budget":"time-budget"}, {"pages", m_searchPages}});
        if (token == m_generation) publish();
    });
    connect(mbc, &MusicBrainzClient::searchFinished, this, &ResolverService::handleSearchResult);
    connect(mbc, &MusicBrainzClient::lookupFinished, this, &ResolverService::handleLookupResult);
    connect(mbc, &MusicBrainzClient::groupFinished, this, &ResolverService::handleSavedGroup);
    connect(cac, &CoverArtClient::coverFinished, this, &ResolverService::handleCoverResult);
    connect(elc, &ExternalLinksClient::linksReady, this, &ResolverService::handleLinksResult);
    connect(mbc, &MusicBrainzClient::requestFailed, this, [this](auto token, const auto &message) {
        if (token != m_generation || (m_stage != Stage::Search && m_stage != Stage::Lookup)) return;
        m_searchDeadline.stop();
        m_stage = Stage::Idle;
        m_track.metadataState = Track::MetadataState::RequestError;
        m_track.metadataError = message;
        trace(token, {{"phase", "search-decision"}, {"outcome", "transport-error"}, {"error", message}});
        if (token != m_generation) return;
        publish();
        if (token == m_generation) emit error(message);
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
void ResolverService::trace(quint64 token, QJsonObject event)
{
    if (token != m_generation) return;
    MetadataDebugLog::instance().write("resolver", token, event);
    auto logged=event; logged.remove("input"); logged.remove("token");
    qCDebug(metadataLog).noquote() << QJsonDocument(logged).toJson(QJsonDocument::Compact);
    emit diagnostic(token, event);
}
void ResolverService::publish()
{
    m_track.candidatesLoading=m_stage==Stage::Search||m_stage==Stage::Lookup||m_stage==Stage::Preference;
    const auto token=m_generation;
    static const QStringList states={"searching","matched","no-compatible-recording","ambiguous-recordings","api-unavailable","no-results","search-incomplete"};
    static const QStringList covers={"none","loading","available","no-album","ambiguous-albums","no-cover","cover-error"};
    static const QStringList origins={"none","automatic","shared","user"};
    static const QStringList stages={"idle","preference","search","lookup","enrich"};
    trace(token,{{"phase","result"},{"state",states.value(int(m_track.metadataState))},{"coverState",covers.value(int(m_track.coverState))},
        {"stage",stages.value(int(m_stage))},{"recordingId",m_track.recordingId},{"releaseId",m_track.releaseId},{"releaseGroupId",m_track.releaseGroupId},
        {"albumOrigin",origins.value(int(m_track.albumOrigin))},{"candidateCount",m_track.albumCandidates.size()},
        {"album",m_track.album},{"releaseDate",m_track.releaseDate},{"coverUrl",m_track.coverUrl},
        {"metadataError",m_track.metadataError},{"coverError",m_track.coverError}});
    if(token==m_generation) emit trackReady(m_track);
}
ResolverService::~ResolverService()
{
    m_musicBrainzClient->cancel();
    m_coverArtClient->cancel();
}
void ResolverService::cancel()
{
    ++m_generation;
    m_searchDeadline.stop();
    m_searchRows = {};
    m_searchPages = 0;
    m_searchTotal = -1;
    m_alternativeSearch = false;
    m_previousSearchRows=0;m_previousSearchBytes=0;
    m_searchQuery.clear();
    m_savedAlbum.clear();m_savedGroup={};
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
    if (auto &log = MetadataDebugLog::instance(); log.isEnabled()) {
        log.write("resolver", m_generation, {{"phase", "normalize"}, {"input", query},
            {"artist", data.artist}, {"title", data.title}, {"normalizedArtist", key(data.artist)},
            {"normalizedTitle", MusicBrainzClient::comparableTitle(MusicBrainzClient::titleVersion(data.title).first)},
            {"valid", MusicBrainzClient::isValidTrack(data)}});
    }
    if (!MusicBrainzClient::isValidTrack(data)) return;
    m_query = data;
    m_key = next;
    m_track.artist = data.artist;
    m_track.title = data.title;
    m_searchQuery = query;
    m_track.candidatesLoading=true;
    m_savedAlbum=m_choices.choice(data,&m_track.choiceError);
    m_track.savedAlbumChoice=!m_savedAlbum.isEmpty();
    m_stage=m_savedAlbum.isEmpty()?Stage::Search:Stage::Preference;
    if(m_savedAlbum.isEmpty())beginSearch();
    else{const auto token=m_generation;
        startSearchDeadline();
        publish();if(token==m_generation)m_musicBrainzClient->getReleaseGroupByID(m_savedAlbum,token);}
}
void ResolverService::startSearchDeadline()
{
    auto &queue = m_musicBrainzClient->requests();
    m_searchClock.start();
    const auto budget = qMin(qint64(queue.operationBudgetMs()), m_searchBudgetMs + queue.backoffRemainingMs());
    m_searchDeadline.start(int(budget));
}
void ResolverService::beginSearch()
{
    const auto token = m_generation;
    m_stage = Stage::Search;
    // A server-mandated wait is not time spent searching. Keep the active search/HTTP budgets unchanged.
    const auto backoff=m_musicBrainzClient->requests().backoffRemainingMs();
    startSearchDeadline();
    trace(token, {{"phase", "query"}, {"input", m_searchQuery}, {"artist", m_query.artist}, {"title", m_query.title},{"backoffMs",backoff}});
    if (token != m_generation || m_stage != Stage::Search) return;
    publish(); // Keep trustworthy stream text even if enrichment fails.
    if (token == m_generation && m_stage == Stage::Search)
        m_musicBrainzClient->searchRecording(m_searchQuery, token);
}
void ResolverService::handleSavedGroup(quint64 token,const QJsonObject &json,int status,const QString &error)
{
    if(token!=m_generation || m_stage!=Stage::Preference)return;
    m_searchDeadline.stop();
    if(status==404 || (error.isEmpty() && (json["id"].toString()!=m_savedAlbum || json["title"].toString().isEmpty()))){
        m_missingGroups.insert(m_savedAlbum,new bool(true));
        const auto failure=m_choices.setChoice(m_query,{});
        m_track.choiceError=failure.isEmpty()?tr("The saved album no longer exists; automatic matching was restored."):failure;
        m_savedAlbum.clear();m_track.savedAlbumChoice=false;
    }else if(!error.isEmpty()){
        m_stage=Stage::Idle;m_track.candidatesLoading=false;m_track.metadataState=Track::MetadataState::RequestError;
        m_track.metadataError=error;m_track.choiceError=tr("The saved album could not be verified.");publish();return;
    }else {m_savedGroup=json;m_missingGroups.remove(m_savedAlbum);}
    beginSearch();
}
QString ResolverService::chooseAlbum(const QString &id,quint64 expectedToken)
{
    if(expectedToken!=m_generation || !m_track.isValid())return tr("The track has changed. Open album selection again.");
    const auto it=std::find_if(m_track.albumCandidates.cbegin(),m_track.albumCandidates.cend(),[&](const auto &a){return a.id==id;});
    if(it==m_track.albumCandidates.cend() || !mbid(id))return tr("This album is not a compatible candidate.");
    const auto error=m_choices.setChoice(m_query,id);if(!error.isEmpty())return error;
    const auto query=m_searchQuery;cancel();resolveTrack(query);return {};
}
QString ResolverService::useAutomaticAlbum(quint64 expectedToken)
{
    if(expectedToken!=m_generation || !m_track.isValid())return tr("The track has changed.");
    const auto error=m_choices.setChoice(m_query,{});if(!error.isEmpty())return error;
    const auto query=m_searchQuery;cancel();resolveTrack(query);return {};
}
void ResolverService::collectAlbums(const QMap<QString,QJsonObject> &recordings)
{
    QMap<QString,AlbumCandidate> albums;
    const auto before=[](const AlbumCandidate &a,const AlbumCandidate &b){
        if(a.priority!=b.priority)return a.priority>b.priority;
        const auto order=QString::localeAwareCompare(a.title,b.title);return order?order<0:a.id<b.id;
    };
    if(!m_query.artist.isEmpty())for(const auto &recording:recordings){
        auto releases=recording["releases"].toArray();
        for(const auto &g:recording["release-groups"].toArray())releases.append(QJsonObject{{"release-group",g}});
        for(const auto &r:releases){
            const auto release=r.toObject();const auto group=release["release-group"].toObject();const auto id=group["id"].toString();
            if(!mbid(id)||m_missingGroups.contains(id)||group["title"].toString().trimmed().isEmpty())continue;
            auto a=albums.value(id);a.id=id;a.title=group["title"].toString().left(512);
            const auto credit=artist(group);if(!credit.isEmpty())a.artist=credit.left(512);
            else if(a.artist.isEmpty())a.artist=artist(release).left(512);
            const auto date=group["first-release-date"].toString();
            if(QRegularExpression("^\\d{4}(?:-|$)").match(date).hasMatch())a.year=date.left(4);
            QStringList types;const auto primary=group["primary-type"].toString();if(!primary.isEmpty())types.append(primary);
            for(const auto &type:group["secondary-types"].toArray())types.append(type.toString());
            a.type=types.join(", ").left(256);
            const auto secondary=group["secondary-types"].toArray();
            const bool ordinary=primary=="Album"&&!secondary.contains("Compilation")&&!secondary.contains("DJ-mix")&&!secondary.contains("Live")&&!secondary.contains("Remix");
            a.priority=qMax(a.priority,ordinary&&!a.artist.isEmpty()&&key(a.artist)==key(m_query.artist)?2:ordinary||primary=="Single"||primary=="EP"?1:0);
            // Keep an explicitly selected, validated group in the bounded list;
            // this priority affects display order only, never automatic matching.
            if(id==m_savedAlbum&&!m_savedGroup.isEmpty())a.priority=3;
            const auto version=recording["disambiguation"].toString().trimmed();
            if(!version.isEmpty()&&!a.version.contains(version))a.version=(a.version.isEmpty()?version:a.version+"; "+version).left(512);
            if(!albums.contains(id)&&albums.size()>=12){
                const auto worst=std::max_element(albums.cbegin(),albums.cend(),before);
                if(!before(a,*worst))continue;
                albums.remove(worst.key());
            }
            albums[id]=a;
        }
    }
    m_track.albumCandidates=albums.values();
    std::sort(m_track.albumCandidates.begin(),m_track.albumCandidates.end(),before);
}
bool ResolverService::applySavedAlbum()
{
    if(m_savedGroup.isEmpty())return false;
    const auto found=std::find_if(m_track.albumCandidates.cbegin(),m_track.albumCandidates.cend(),[&](const auto &a){return a.id==m_savedAlbum;});
    if(found==m_track.albumCandidates.cend()){m_track.choiceError=tr("The saved album is not present in the compatible results.");return false;}
    m_track.album=m_savedGroup["title"].toString();m_track.releaseGroupId=m_savedAlbum;m_track.releaseId.clear();m_track.releaseDate.clear();
    m_track.albumOrigin=Track::AlbumOrigin::User;m_track.candidatesLoading=false;
    if(m_track.recordingId.isEmpty())m_track.metadataState=Track::MetadataState::Ambiguous;
    m_track.links["MusicBrainz"].append(QUrl("https://musicbrainz.org/release-group/"+m_savedAlbum));
    startGroupCover();return true;
}
void ResolverService::startGroupCover()
{
    m_track.coverState=Track::CoverState::Pending;m_coverReady=false;m_linksReady=true;m_stage=Stage::Enrich;
    const auto token=m_generation;checkReady();
    if(token==m_generation&&m_stage==Stage::Enrich)m_coverArtClient->getReleaseGroupCover(m_track.releaseGroupId,token);
}
void ResolverService::previewAlbum(const QString &id,quint64 expectedToken,QObject *receiver,std::function<void(QUrl,QString)> completion)
{
    if(expectedToken!=m_generation || std::none_of(m_track.albumCandidates.cbegin(),m_track.albumCandidates.cend(),[&](const auto &a){return a.id==id;}))return;
    m_coverArtClient->previewGroup(id,receiver,expectedToken,[this,completion](auto token,const auto &result){
        if(token==m_generation)completion(artwork(result.data),result.status==404?QString():result.error);
    });
}
void ResolverService::handleSearchResult(quint64 token, const QJsonObject &json)
{
    if (token != m_generation || m_stage != Stage::Search) return;
    const auto page = json["recordings"].toArray();
    const int expectedOffset = m_searchRows.size();
    if (!json["recordings"].isArray() || page.size() > 5
        || (json.contains("offset") && json["offset"].toInt(-1) != expectedOffset)
        || (json.contains("count") && json["count"].toInt(-1) < expectedOffset + page.size())) {
        m_searchDeadline.stop();
        m_stage = Stage::Idle;
        m_track.metadataState = Track::MetadataState::RequestError;
        m_track.metadataError = tr("Invalid metadata search response");
        NetworkErrorLog::Event event{NetworkErrorLog::Component::MusicBrainzClient,
                                     NetworkErrorLog::Kind::InvalidResponse, m_musicBrainzClient->baseUrl()};
        event.session = token;
        NetworkErrorLog::instance().record(event);
        trace(token, {{"phase", "search-decision"}, {"outcome", "invalid-response"}});
        if (token == m_generation) publish();
        return;
    }
    ++m_searchPages;
    if (json.contains("count")) m_searchTotal = qMax(m_searchTotal, json["count"].toInt());
    auto combined = m_searchRows;
    for (const auto &row : page) combined.append(row);
    constexpr int MaxSearchBytes = 512 * 1024;
    const bool memoryLimit = m_previousSearchBytes+QJsonDocument(combined).toJson(QJsonDocument::Compact).size() > MaxSearchBytes;
    if (!memoryLimit) m_searchRows = combined;
    const bool more = memoryLimit || (m_searchTotal >= 0 ? m_searchTotal > m_searchRows.size() : page.size() == 5);
    QMap<QString, QJsonObject> candidates;
    QJsonObject rejected{{"mbid",0},{"video",0},{"artist",0},{"title",0},{"version",0},{"duplicate",0}};
    QJsonArray observed;int index=0;
    for (const auto &value : m_searchRows) {
        const auto recording = value.toObject();
        const auto id = recording["id"].toString();
        auto reason = mbid(id) ? rejectionReason(m_query, recording) : QString("mbid");
        if (reason.isEmpty() && candidates.contains(id)) reason = "duplicate";
        if (reason.isEmpty()) candidates.insert(id, recording);
        else rejected[reason] = rejected[reason].toInt() + 1;
        if(index++>=expectedOffset)observed.append(QJsonObject{{"phase","candidate"},{"recordingId",id},
            {"artist",artist(recording)},{"title",recording["title"]},{"reason",reason.isEmpty()?QString("accepted"):reason},
            {"strategy",m_alternativeSearch?"artist-fields":"credited-phrase"}});
    }
    for(const auto &event:observed){trace(token,event.toObject());if(token!=m_generation||m_stage!=Stage::Search)return;}
    collectAlbums(candidates);
    // Full pages may contain further useful albums; short ambiguous pages do not justify a catalogue scan.
    const bool alternative=!m_alternativeSearch&&!more&&candidates.isEmpty()&&!m_query.artist.isEmpty()&&m_searchPages<3;
    const bool nextPage = more && !memoryLimit && !page.isEmpty() && m_searchPages < 3 && (candidates.size()<2||page.size()==5);
    const auto outcome = alternative?"alternative-search":nextPage ? "next-page" : more ? (candidates.size()>1&&!memoryLimit ? "ambiguous-incomplete" : "search-limited") : candidates.isEmpty()
        ? (m_searchRows.isEmpty()&&m_previousSearchRows==0 ? "empty-results" : "all-rejected") : candidates.size() == 1 ? "selected" : "ambiguous";
    trace(token, {{"phase", "search-decision"}, {"outcome", outcome}, {"pages",m_searchPages},
        {"returned",page.size()},{"examined",m_searchRows.size()},{"reportedTotal",m_searchTotal},
        {"accepted",candidates.size()},{"rejected",rejected},{"complete",!more},
        {"memoryLimit",memoryLimit},{"offset",expectedOffset},{"previousExamined",m_previousSearchRows},
        {"totalExamined",m_previousSearchRows+m_searchRows.size()},{"strategy",m_alternativeSearch?"artist-fields":"credited-phrase"}});
    if (token != m_generation || m_stage != Stage::Search) return;
    if(alternative){
        m_alternativeSearch=true;m_searchTotal=-1;
        m_previousSearchRows=m_searchRows.size();m_previousSearchBytes=QJsonDocument(m_searchRows).toJson(QJsonDocument::Compact).size();m_searchRows={};
        publish();
        if(token==m_generation&&m_stage==Stage::Search)m_musicBrainzClient->searchRecordingPage(m_searchQuery,0,token,true);
        return;
    }
    if (nextPage) {
        publish();
        if(token!=m_generation||m_stage!=Stage::Search)return;
        m_musicBrainzClient->searchRecordingPage(m_searchQuery, m_searchRows.size(), token,m_alternativeSearch);
        return;
    }
    m_searchDeadline.stop();
    m_stage = Stage::Idle;
    if((more||candidates.size()!=1)&&applySavedAlbum())return;
    if (more) {
        m_track.metadataState = candidates.isEmpty() ? Track::MetadataState::Incomplete : Track::MetadataState::Ambiguous;
        m_track.metadataError = (candidates.size()>1&&!memoryLimit
            ? tr("Several compatible recordings remain; examined %1 of %2. No recording or release was selected.")
            : tr("Search incomplete: examined %1 of %2 recordings within the search budget."))
            .arg(m_searchRows.size()).arg(m_searchTotal >= 0 ? QString::number(m_searchTotal) : tr("an unknown number of"));
        publish();
        return;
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
        for(auto it=common.begin();it!=common.end();)if(m_missingGroups.contains(it.key()))it=common.erase(it);else ++it;
        if (common.size() == 1 && !m_query.artist.isEmpty()) {
            m_track.album = common.first()["title"].toString();
            m_track.releaseGroupId = common.firstKey();
            m_track.albumOrigin=Track::AlbumOrigin::Shared;
            m_track.coverState = Track::CoverState::Pending;
            m_track.links["MusicBrainz"].append(QUrl("https://musicbrainz.org/release-group/" + common.firstKey()));
            m_coverReady = false;
            m_linksReady = true;
            m_stage = Stage::Enrich;
            checkReady();
            if (token == m_generation && m_stage == Stage::Enrich)
                m_coverArtClient->getReleaseGroupCover(m_track.releaseGroupId, token);
        } else publish();
    } else if (candidates.size() == 1) {
        m_recording = candidates.firstKey();
        m_stage = Stage::Lookup;
        publish();
        if(token==m_generation&&m_stage==Stage::Lookup)m_musicBrainzClient->getRecordingByID(m_recording, token);
    } else {
        const auto examined=m_previousSearchRows+m_searchRows.size();
        m_track.metadataState = examined==0?Track::MetadataState::NoResults:Track::MetadataState::NoMatch;
        m_track.metadataError = examined==0 ? tr("The metadata search returned no recordings.")
            : tr("All %1 returned recordings were rejected by the identity or version filters.").arg(examined);
        publish();
    }
}
void ResolverService::handleLookupResult(quint64 token, const QJsonObject &json)
{
    if (token != m_generation || m_stage != Stage::Lookup) return;
    m_stage = Stage::Idle;
    if (json["id"].toString() != m_recording || !matchingRecording(m_query, json)) {
        m_track.metadataState = Track::MetadataState::NoMatch;
        m_track.metadataError = tr("The recording lookup did not confirm the selected identity or version.");
        trace(token, {{"phase", "lookup-decision"}, {"outcome", "lookup-rejected"},
            {"reason",json["id"].toString()!=m_recording ? QString("mbid") : rejectionReason(m_query,json)}});
        if (token != m_generation) return;
        publish();
        return;
    }
    const auto name = artist(json);
    if (!MusicBrainzClient::matchesArtist(m_query.artist,json["artist-credit"].toArray())) {
        m_track.metadataState = Track::MetadataState::NoMatch;
        publish();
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
    collectAlbums({{m_recording,json}});
    if(applySavedAlbum())return;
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
    auto selectedGroups = albumGroups(groupSources, m_query);
    for(auto it=selectedGroups.begin();it!=selectedGroups.end();)if(m_missingGroups.contains(it.key()))it=selectedGroups.erase(it);else ++it;
    m_track.coverState = Track::CoverState::NoRelease;
    const bool groupsNotTruncated = json["release-group-count"].toInt(groups.size()) <= groups.size();
    const bool masteringHint = key(MusicBrainzClient::titleVersion(m_query.title).second).contains("remaster");
    const bool missingEdition=editions.size()==1&&m_missingGroups.contains(editions.first()["release-group"].toObject()["id"].toString());
    if (!masteringHint && !missingEdition && allReleases && validEditions && editions.size() == 1 && groups.size() <= 1
        && json["release-group-count"].toInt(groups.size()) <= 1) {
        const auto release = editions.first();
        m_track.releaseId = editions.firstKey();
        m_track.releaseGroupId=release["release-group"].toObject()["id"].toString();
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
        m_track.coverState = missingEdition&&selectedGroups.isEmpty()?Track::CoverState::NoRelease:Track::CoverState::AmbiguousRelease;
    }
    if(!m_track.album.isEmpty())m_track.albumOrigin=Track::AlbumOrigin::Automatic;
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
    m_track.coverUrl = artwork(json).toString();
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
        publish();
    }
}
