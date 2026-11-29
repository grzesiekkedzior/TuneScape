#ifndef RESOLVERSERVICE_H
#define RESOLVERSERVICE_H
#include "include/music_data/clients/CoverArtClient.h"
#include "include/music_data/clients/MusicBrainzClient.h"
#include "include/music_data/clients/ExternalLinksClient.h"
#include "include/music_data/models/Track.h"
#include "AlbumChoiceStore.h"
#include <QJsonArray>
#include <QTimer>
namespace music_data {
class ResolverService : public QObject
{
    Q_OBJECT
public:
    ResolverService(MusicBrainzClient *mbc, CoverArtClient *cac, ExternalLinksClient *elc, QObject *parent = nullptr, int searchBudgetMs = 10000, QString choicePath = {});
    ~ResolverService() override;
    void resolveTrack(const QString &query);
    void cancel();
    quint64 token() const { return m_generation; }
    QString chooseAlbum(const QString &id, quint64 expectedToken);
    QString useAutomaticAlbum(quint64 expectedToken);
    void previewAlbum(const QString &id, quint64 expectedToken, QObject *receiver, std::function<void(QUrl,QString)> completion);
signals:
    void diagnostic(quint64 token, const QJsonObject &event);
    void trackReady(const Track &track);
    void cleared();
    void error(const QString &message);
private:
    void handleSearchResult(quint64 token, const QJsonObject &json);
    void handleLookupResult(quint64 token, const QJsonObject &json);
    void handleCoverResult(quint64 token, const QJsonObject &json);
    void handleLinksResult(quint64 token, const QMap<QString, QList<QUrl>> &links);
    void checkReady();
    void trace(quint64 token, QJsonObject event);
    void publish();
    void beginSearch();
    void startSearchDeadline();
    void handleSavedGroup(quint64 token, const QJsonObject &json, int status, const QString &error);
    void collectAlbums(const QMap<QString,QJsonObject> &recordings);
    bool applySavedAlbum();
    bool selectRepresentative(const QMap<QString,QJsonObject> &recordings, bool partial, const QString &artistId = {});
    void startGroupCover(const QString &fallback = {}, const QString &artistId = {});
    bool tryCoverFallback(quint64 token, int status);
    MusicBrainzClient *m_musicBrainzClient;
    CoverArtClient *m_coverArtClient;
    ExternalLinksClient *m_externalLinksClient;
    enum class Stage { Idle, Preference, Search, Lookup, Enrich };
    Stage m_stage = Stage::Idle;
    quint64 m_generation = 0;
    QString m_key;
    QString m_recording;
    QString m_searchQuery;
    QJsonArray m_searchRows;
    QMap<QString,QJsonObject> m_searchCandidates;
    QTimer m_searchDeadline;
    QElapsedTimer m_searchClock;
    int m_searchPages = 0;
    int m_searchTotal = -1;
    bool m_alternativeSearch = false;
    int m_previousSearchRows = 0;
    qsizetype m_previousSearchBytes = 0;
    int m_searchBudgetMs;
    AlbumChoiceStore m_choices;
    QString m_savedAlbum;
    QString m_coverFallback;
    QJsonObject m_savedGroup;
    QCache<QString,bool> m_missingGroups{128};
    QueryData m_query;
    Track m_track;
    bool m_coverReady = false;
    bool m_linksReady = false;
};
}
#endif
