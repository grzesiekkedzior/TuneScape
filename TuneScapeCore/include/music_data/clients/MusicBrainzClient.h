#ifndef MUSICBRAINZCLIENT_H
#define MUSICBRAINZCLIENT_H
#include "JsonRequestQueue.h"
#include "include/music_data/models/QueryData.h"
#include <QJsonArray>
namespace music_data {
class MusicBrainzClient : public QObject
{
    Q_OBJECT
public:
    explicit MusicBrainzClient(QObject *parent = nullptr);
    MusicBrainzClient(QObject *parent, QUrl base, int timeoutMs = 8000, JsonRequestQueue::RetryPolicy policy = {},
                      QString backoffFile = {});
    void searchRecording(const QString &query, quint64 token = 0);
    void searchRecordingPage(const QString &query, int offset, quint64 token, bool alternative = false);
    void getRecordingByID(const QString &mbid, quint64 token = 0);
    void getReleaseGroupByID(const QString &mbid, quint64 token);
    void cancel() { m_requests.cancel(); }
    JsonRequestQueue &requests() { return m_requests; }
    QUrl baseUrl() const { return m_base; }
    static QueryData extractData(const QString &raw);
    static bool isValidTrack(const QueryData &data);
    static QString comparableText(const QString &text);
    static QString comparableTitle(const QString &text);
    static bool matchesArtist(const QString &name, const QJsonArray &credits);
    static QPair<QString, QString> titleVersion(const QString &title);
signals:
    void diagnostic(quint64 token, const QJsonObject &event);
    void searchFinished(quint64 token, const QJsonObject &result);
    void lookupFinished(quint64 token, const QJsonObject &result);
    void groupFinished(quint64 token, const QJsonObject &result, int status, const QString &error);
    void requestFailed(quint64 token, const QString &message);
private:
    QUrl m_base;
    JsonRequestQueue m_requests;
};
}
#endif
