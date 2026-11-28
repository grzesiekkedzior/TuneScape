#include "include/music_data/clients/CoverArtClient.h"
using namespace music_data;
CoverArtClient::CoverArtClient(QObject *parent, QUrl base, int timeoutMs)
    : QObject(parent), m_base(base), m_requests(0, timeoutMs, {},
        NetworkErrorLog::Component::CoverArtClient, this) {}
void CoverArtClient::getCover(const QString &mbid, quint64 token)
{
    request(m_base.resolved(QUrl(QString::fromLatin1(QUrl::toPercentEncoding(mbid)))), token);
}
void CoverArtClient::getReleaseGroupCover(const QString &mbid, quint64 token)
{
    request(m_base.resolved(QUrl("../release-group/" + QString::fromLatin1(QUrl::toPercentEncoding(mbid)))), token);
}
void CoverArtClient::previewGroup(const QString &mbid, QObject *receiver, quint64 token, JsonRequestQueue::Completion completion)
{
    m_requests.request(m_base.resolved(QUrl("../release-group/" + QString::fromLatin1(QUrl::toPercentEncoding(mbid)))), receiver, token, std::move(completion));
}
void CoverArtClient::request(const QUrl &url, quint64 token)
{
    m_requests.request(url, this, token, [this](auto id, const auto &result) {
        if (!result.error.isEmpty()) emit requestFailed(id, result.status, result.error);
        emit coverFinished(id, result.data);
    });
}
