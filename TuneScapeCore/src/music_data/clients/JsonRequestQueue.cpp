#include "include/music_data/clients/JsonRequestQueue.h"
#include "include/AppVersion.h"
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonArray>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrlQuery>
#include <QSslConfiguration>
#include <climits>

using namespace music_data;

JsonRequestQueue::JsonRequestQueue(int spacingMs, int timeoutMs, QObject *parent)
    : QObject(parent), m_spacing(qMax(0, spacingMs)), m_timeout(qMax(1, timeoutMs))
{
    m_clock.start();
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &JsonRequestQueue::pump);
}

JsonRequestQueue::~JsonRequestQueue() { cancel(); }

qint64 JsonRequestQueue::backoffRemainingMs() const
{
    return qMax(qint64(0), m_blockedUntil - m_clock.elapsed());
}

QUrl JsonRequestQueue::withQuery(QUrl url, const QList<QPair<QString, QString>> &items)
{
    QUrlQuery query;
    for (const auto &item : items)
        query.addQueryItem(item.first, item.second);
    // QUrlQuery deliberately leaves '+' literal; form-style API parsers do not.
    url.setQuery(query.query(QUrl::FullyEncoded).replace("+", "%2B"), QUrl::StrictMode);
    return url;
}

void JsonRequestQueue::request(const QUrl &url, QObject *receiver, quint64 token, Completion completion)
{
    if (!receiver)
        return;
    if (auto *cached = m_cache.object(url)) {
        if (cached->expires > m_clock.elapsed()) {
            const auto epoch = m_epoch;
            const auto result = cached->result;
            QTimer::singleShot(0, this, [this, epoch, target = QPointer<QObject>(receiver), token, completion, result, url] {
                if (epoch == m_epoch && target) {
                    emit diagnostic(token,{{"phase","cache"},{"url",url.toString(QUrl::FullyEncoded)},
                        {"http",result.status},{"networkError",result.networkError},{"error",result.error}},{});
                    if(epoch!=m_epoch||!target)return;
                    completion(token, result);
                }
            });
            return;
        }
        m_cache.remove(url);
    }
    if (!url.isValid() || (url.scheme() != "http" && url.scheme() != "https") || m_jobs.size() >= 32) {
        const auto epoch = m_epoch;
        QTimer::singleShot(0, this, [this, epoch, target = QPointer<QObject>(receiver), token, completion] {
            if (epoch == m_epoch && target)
                completion(token, {{}, tr("Metadata request unavailable"), 0});
        });
        return;
    }
    if (!m_jobs.contains(url))
        m_waiting.enqueue(url);
    m_jobs[url].append({receiver, token, std::move(completion)});
    pump();
}

void JsonRequestQueue::cancel()
{
    ++m_epoch;
    m_timer.stop();
    const auto cancelled=m_jobs;
    m_jobs.clear();
    m_waiting.clear();
    auto *reply = m_reply.data();
    m_reply.clear();
    m_bytes.clear();
    if (reply) {
        disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        reply->deleteLater();
    }
    for(auto job=cancelled.cbegin();job!=cancelled.cend();++job)
        for(const auto &subscriber:job.value())if(subscriber.receiver)
            emit diagnostic(subscriber.token,{{"phase","cancelled"},{"url",job.key().toString(QUrl::FullyEncoded)}},{});
}

void JsonRequestQueue::pump()
{
    if (m_reply || m_waiting.isEmpty())
        return;
    const auto delay = qMax(m_lastStart + m_spacing, m_blockedUntil) - m_clock.elapsed();
    if (delay > 0) {
        m_timer.start(int(qMin(delay, qint64(INT_MAX))));
        return;
    }
    const auto url = m_waiting.dequeue();
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      AppVersion::userAgent() + QStringLiteral(" (https://github.com/grzesiekkedzior/TuneScape)"));
    request.setRawHeader("Accept", "application/json");
    m_lastStart = m_clock.elapsed();
    const auto started=m_lastStart;
    auto *reply = m_network.get(request);
    m_reply = reply;
    connect(reply,&QNetworkReply::redirected,reply,[reply](const QUrl &target){
        auto redirects=reply->property("metadataRedirects").toStringList();redirects.append(target.toString(QUrl::FullyEncoded));
        reply->setProperty("metadataRedirects",redirects);
    });
    m_bytes.clear();
    const auto epoch = m_epoch;
    const auto read = [this, reply] {
        constexpr qint64 MaxBytes = 1024 * 1024;
        if (m_bytes.size() + reply->bytesAvailable() > MaxBytes) {
            reply->setProperty("metadataTooLarge", true);
            reply->abort();
        } else {
            m_bytes += reply->readAll();
        }
    };
    connect(reply, &QNetworkReply::readyRead, this, read);
    QTimer::singleShot(m_timeout, reply, [reply] {
        if (!reply->isFinished()) {
            reply->setProperty("metadataTimeout", true);
            reply->abort();
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, url, reply, epoch, read, started] {
        if (epoch != m_epoch || m_reply != reply)
            return;
        if (reply->isOpen() && !reply->property("metadataTooLarge").toBool())
            read();
        Result result;
        result.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        result.networkError=int(reply->error());
        if (reply->error() == QNetworkReply::NoError && result.status == 200) {
            QJsonParseError error;
            const auto doc = QJsonDocument::fromJson(m_bytes, &error);
            if (error.error == QJsonParseError::NoError && doc.isObject())
                result.data = doc.object();
            else
                result.error = tr("Invalid metadata JSON");
        } else {
            result.error = reply->property("metadataTimeout").toBool() ? tr("Metadata request timed out")
                         : reply->property("metadataTooLarge").toBool() ? tr("Metadata response too large")
                         : reply->errorString();
        }
        qint64 ttl = result.error.isEmpty() ? 600000 : result.status == 404 ? 300000 : 30000;
        if (result.status == 429 || result.status == 503) {
            const auto retry = reply->rawHeader("Retry-After");
            bool number = false;
            const auto seconds = retry.toLongLong(&number);
            qint64 retryMs = qBound(qint64(0), seconds, qint64(86400)) * 1000;
            if (!number) {
                auto date = QString::fromLatin1(retry).trimmed();
                // IMF-fixdate uses GMT; Qt's RFC2822 parser requires a numeric zone.
                if (date.endsWith(" GMT", Qt::CaseInsensitive)) { date.chop(4); date += " +0000"; }
                const auto target = QDateTime::fromString(date, Qt::RFC2822Date);
                retryMs = qBound(qint64(0), QDateTime::currentDateTimeUtc().msecsTo(target), qint64(86400000));
            }
            ttl = qMax(ttl, retryMs); // Milliseconds avoid starting before an absolute Retry-After date.
            m_blockedUntil = qMax(m_blockedUntil, m_clock.elapsed() + ttl);
        }
        const auto subscribers = m_jobs.take(url);
        const auto body=m_bytes;
        QJsonObject event{{"phase","http"},{"url",url.toString(QUrl::FullyEncoded)},
            {"finalUrl",reply->url().toString(QUrl::FullyEncoded)},
            {"userAgent",QString::fromLatin1(reply->request().rawHeader("User-Agent"))},
            {"http",result.status},{"networkError",result.networkError},{"error",result.error},
            {"elapsedMs",m_clock.elapsed()-started},{"bytes",body.size()},
            {"retryAfter",QString::fromLatin1(reply->rawHeader("Retry-After"))},
            {"redirects",QJsonArray::fromStringList(reply->property("metadataRedirects").toStringList())},
            {"tlsProtocol",int(reply->sslConfiguration().sessionProtocol())},
            {"timedOut",reply->property("metadataTimeout").toBool()},{"tooLarge",reply->property("metadataTooLarge").toBool()},
            {"backoffMs",qMax(qint64(0),m_blockedUntil-m_clock.elapsed())}};
        m_cache.insert(url, new Cached{result, m_clock.elapsed() + ttl}, int(m_bytes.size() + url.toEncoded().size() + 512));
        event["cacheCost"]=m_cache.totalCost();event["cacheLimit"]=m_cache.maxCost();event["pendingJobs"]=m_jobs.size();
        m_reply.clear();
        m_bytes.clear();
        reply->deleteLater();
        // One observation per actual reply, even when several subscribers share its URL.
        emit diagnostic(subscribers.isEmpty()?0:subscribers.first().token,event,body);
        for (const auto &subscriber : subscribers) {
            if (epoch != m_epoch)
                break;
            if (subscriber.receiver) {
                subscriber.completion(subscriber.token, result);
            }
        }
        pump();
    });
}
