#include "include/music_data/clients/MusicBrainzClient.h"
#include <QDir>
#include <QStandardPaths>
#include <QRegularExpression>
#include <QJsonArray>
#include <QElapsedTimer>
using namespace music_data;
namespace {
QString backoffFile()
{
    const auto path = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    return path.isEmpty() ? QString() : QDir(path).filePath("musicbrainz-backoff");
}
}
namespace {
bool stationCaption(const QString &text)
{
    // Observed ICY suffix, e.g. "Classic Vinyl on walmradio.com".
    static const QRegularExpression caption("^.+\\s+on\\s+(?:https?://)?(?:[a-z0-9-]+\\.)+[a-z]{2,}(?:[:/][^\\s]*)?$",QRegularExpression::CaseInsensitiveOption);
    return caption.match(text).hasMatch();
}
QString normalizedInitialism(const QString &value)
{
    // A narrow equivalence, not general punctuation removal.
    static const QRegularExpression initialism("^(?:[a-z]\\.\\s*){1,2}[a-z]\\.\\s+",QRegularExpression::CaseInsensitiveOption);
    const auto match=initialism.match(value);
    if(!match.hasMatch())return value;
    auto letters=match.captured();letters.remove('.');letters.remove(' ');
    return letters+' '+value.mid(match.capturedLength());
}
}
MusicBrainzClient::MusicBrainzClient(QObject *parent)
    : MusicBrainzClient(parent, QUrl("https://musicbrainz.org/ws/2/"), 8000,
                        JsonRequestQueue::RetryPolicy::musicBrainz(), backoffFile()) {}

MusicBrainzClient::MusicBrainzClient(QObject *parent, QUrl base, int timeoutMs, JsonRequestQueue::RetryPolicy policy,
                                   QString backoffPath)
    : QObject(parent), m_base(base), m_requests(1000, timeoutMs, policy,
        NetworkErrorLog::Component::MusicBrainzClient, this, std::move(backoffPath)) {}

QString MusicBrainzClient::comparableText(const QString &text)
{
    auto result = text.normalized(QString::NormalizationForm_C).simplified().toCaseFolded();
    for (const auto c : {0x2010, 0x2011, 0x2012, 0x2013, 0x2014, 0x2212}) result.replace(QChar(c), '-');
    for (const auto c : {0x2018, 0x2019}) result.replace(QChar(c), '\'');
    return result;
}

QString MusicBrainzClient::comparableTitle(const QString &text)
{
    // Only a leading 2-3 letter dotted initialism: L.A. / L. A. / LA.
    // Keep other punctuation and the full version hint; persistence keys are unchanged.
    return normalizedInitialism(comparableText(text));
}

bool MusicBrainzClient::matchesArtist(const QString &name, const QJsonArray &credits)
{
    if(name.isEmpty())return true;
    if(credits.isEmpty())return false;
    const auto wanted=comparableText(name);
    QString credited,canonical,pattern="^";
    for(int i=0;i<credits.size();++i){
        const auto credit=credits[i].toObject();const auto entity=credit["artist"].toObject();
        const auto label=credit["name"].toString(entity["name"].toString());
        const auto official=entity["name"].toString(label);
        if(label.isEmpty()||official.isEmpty()||label.size()>512||official.size()>512)return false;
        const auto join=credit["joinphrase"].toString();
        credited+=label+join;canonical+=official+join;
        if(credits.size()<=8){
            if(i)pattern+="(?:\\s*(?:,\\s*&?|&)\\s*|\\s+/\\s+|\\s+(?:and|x|feat\\.?|ft\\.?|featuring|vs\\.?)\\s+)";
            pattern+="(?:"+QRegularExpression::escape(comparableText(label))+"|"+QRegularExpression::escape(comparableText(official))+")";
        }
    }
    if(wanted==comparableText(credited)||wanted==comparableText(canonical))return true;
    // Equivalent join phrases may separate the same complete, ordered credits.
    // Artist names themselves (including commas/& inside a band name) stay intact.
    if(credits.size()<=8&&QRegularExpression(pattern+"$").match(wanted).hasMatch())return true;
    const auto first=credits.first().toObject();const auto lead=first["artist"].toObject()["name"].toString(first["name"].toString());
    const auto join=comparableText(first["joinphrase"].toString());
    // ICY sometimes omits an explicitly featured guest, never another co-lead.
    return QRegularExpression("^(?:feat\\.?|ft\\.?|featuring)$").match(join).hasMatch()
        &&(wanted==comparableText(lead)||wanted==comparableText(first["name"].toString()));
}

QPair<QString, QString> MusicBrainzClient::titleVersion(const QString &title)
{
    // Only a terminal, explicitly labelled version is separated; never remove arbitrary parentheses.
    static const QRegularExpression suffix(
        "\\s+[\\(\\[]([^\\)\\]]*\\b(?:live|remix|mix|edit|acoustic|demo|instrumental|karaoke|remaster(?:ed)?|extended|cover|re-?record(?:ed|ing)|version)\\b[^\\)\\]]*)[\\)\\]]$",
        QRegularExpression::CaseInsensitiveOption);
    const auto match = suffix.match(title);
    return match.hasMatch() ? qMakePair(title.left(match.capturedStart()).trimmed(), match.captured(1))
                            : qMakePair(title, QString());
}

QueryData MusicBrainzClient::extractData(const QString &raw)
{
    QueryData result;
    auto text = raw.normalized(QString::NormalizationForm_C).simplified();
    if (text.size() > 512 || text.contains(QRegularExpression("[\\x00-\\x08\\x0b-\\x1f]")))
        return result;
    text.remove(QRegularExpression("<[^>]*>"));
    text = text.trimmed();
    const QStringList separators = {QStringLiteral(" - "), QString::fromUtf8(" \xe2\x80\x93 "), QString::fromUtf8(" \xe2\x80\x94 ")};
    int stationAt=-1,separatorSize=0;
    for(const auto &separator:separators){const auto at=text.lastIndexOf(separator);if(at>stationAt){stationAt=at;separatorSize=separator.size();}}
    if(stationAt>=0&&stationCaption(text.mid(stationAt+separatorSize))){
        const auto before=text.left(stationAt);const QString by=" by ";const auto at=before.indexOf(by,0,Qt::CaseInsensitive);
        bool unambiguous=at>0&&at==before.lastIndexOf(by,-1,Qt::CaseInsensitive);
        for(const auto &separator:separators)unambiguous&=!before.contains(separator);
        if(unambiguous){result.artist=before.mid(at+by.size()).trimmed();result.title=before.left(at).trimmed();}
        else result.title=text; // Unknown station payload: preserve it, do not invent artist/title.
        return result;
    }
    for (const auto &separator : separators) {
        const auto at = text.indexOf(separator);
        if (at >= 0) {
            result.artist = text.left(at).trimmed();
            result.title = text.mid(at + separator.size()).trimmed();
            return result;
        }
    }
    result.title = text;
    return result;
}
bool MusicBrainzClient::isValidTrack(const QueryData &data)
{
    if (data.title.size() < 2 || data.title.startsWith("http", Qt::CaseInsensitive))
        return false;
    static const QRegularExpression noise("^(werbung|reklama|advertisement|commercial|jingle|station id)$|https?://|www\\.|^[^\\s]+\\.(fm|com|pl|net|org|de|uk)$", QRegularExpression::CaseInsensitiveOption);
    return !noise.match(data.title).hasMatch() && !stationCaption(data.title) && data.title.contains(QRegularExpression("[\\p{L}\\p{N}]"));
}
void MusicBrainzClient::searchRecording(const QString &query, quint64 token)
{
    searchRecordingPage(query, 0, token);
}
void MusicBrainzClient::searchRecordingPage(const QString &query, int offset, quint64 token, bool alternative)
{
    const auto data = extractData(query);
    if (!isValidTrack(data)) {
        QTimer::singleShot(0, this, [this, token] { emit searchFinished(token, {}); });
        return;
    }
    const auto literal = [](QString value) {
        value.replace("\\", "\\\\");
        value.replace("\"", "\\\"");
        return '"' + value + '"';
    };
    const auto title=titleVersion(data.title).first;
    QString search = "recording:" + literal(alternative?normalizedInitialism(title):title);
    if (!data.artist.isEmpty()) {
        if(!alternative)search += " AND artist:" + literal(data.artist);
        else {
            // A credited phrase can differ from ICY. Search a named artist field,
            // then verify the complete credit locally; never use an unfiltered title search.
            const auto anchor=data.artist.split(QRegularExpression("\\s*,\\s*|\\s+(?:&|/|and|x|feat\\.?|ft\\.?|featuring)\\s+",QRegularExpression::CaseInsensitiveOption),Qt::SkipEmptyParts).value(0,data.artist);
            search += " AND (artistname:"+literal(anchor)+" OR creditname:"+literal(anchor)+")";
        }
    }
    // Align the indexed search with existing local exclusions; keep explicit live/version queries intact.
    search += " AND NOT video:true";
    const auto hint = comparableText(titleVersion(data.title).second);
    static const QRegularExpression liveMarker(R"(\blive\b)");
    if (hint.isEmpty() || (hint.contains("remaster") && !liveMarker.match(hint).hasMatch())) search += " AND NOT comment:live";
    QList<QPair<QString, QString>> parameters{{"query", search}, {"fmt", "json"}, {"limit", "5"}};
    if (offset > 0) parameters.append({"offset", QString::number(offset)});
    const auto url = JsonRequestQueue::withQuery(m_base.resolved(QUrl("recording")), parameters);
    QElapsedTimer elapsed; elapsed.start();
    m_requests.request(url, this, token, [this, url, query, offset, elapsed, alternative](auto id, const auto &result) {
        emit diagnostic(id, {{"phase", "search-response"}, {"input", query}, {"url", url.toString(QUrl::FullyEncoded)},
            {"http", result.status}, {"error", result.error}, {"requestedOffset", offset},
            {"strategy",alternative?"artist-fields":"credited-phrase"}, {"elapsedMs",elapsed.elapsed()}, {"reportedTotal", result.data["count"].toInt(-1)}, {"returned", result.data["recordings"].toArray().size()}});
        if (!result.error.isEmpty()) emit requestFailed(id, result.error);
        emit searchFinished(id, result.data);
    });
    emit diagnostic(token, {{"phase", "search-request"}, {"input", query}, {"lucene",search}, {"url",url.toString(QUrl::FullyEncoded)}, {"requestedOffset",offset}, {"strategy",alternative?"artist-fields":"credited-phrase"}});
}
void MusicBrainzClient::getRecordingByID(const QString &mbid, quint64 token)
{
    const auto url = JsonRequestQueue::withQuery(m_base.resolved(QUrl("recording/" + QString::fromLatin1(QUrl::toPercentEncoding(mbid)))), {{"inc", "artists+releases+release-groups"}, {"fmt", "json"}});
    QElapsedTimer elapsed; elapsed.start();
    m_requests.request(url, this, token, [this, url, elapsed](auto id, const auto &result) {
        emit diagnostic(id, {{"phase", "lookup-response"}, {"url", url.toString(QUrl::FullyEncoded)},
            {"elapsedMs",elapsed.elapsed()}, {"http", result.status}, {"error", result.error}});
        if (!result.error.isEmpty()) emit requestFailed(id, result.error);
        emit lookupFinished(id, result.data);
    });
}
void MusicBrainzClient::getReleaseGroupByID(const QString &mbid, quint64 token)
{
    const auto url = JsonRequestQueue::withQuery(m_base.resolved(QUrl("release-group/" + QString::fromLatin1(QUrl::toPercentEncoding(mbid)))),
        {{"inc","artists"},{"fmt","json"}});
    QElapsedTimer elapsed; elapsed.start();
    m_requests.request(url, this, token, [this,url,elapsed](auto id,const auto &result){
        emit diagnostic(id, {{"phase","group-response"},{"url",url.toString(QUrl::FullyEncoded)},
            {"http",result.status},{"elapsedMs",elapsed.elapsed()},{"error",result.error}});
        emit groupFinished(id,result.data,result.status,result.error);
    });
}
