#include "include/music_data/clients/JsonRequestQueue.h"
#include "include/AppVersion.h"
#include "include/music_data/MetadataDebugLog.h"
#include "include/RetryAfter.h"
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QUrlQuery>
#include <QSslConfiguration>
#include <algorithm>
#include <climits>
#include <limits>
#include <utility>

using namespace music_data;
using NetLog = NetworkErrorLog;

namespace {
constexpr qint64 MaxSavedBackoffMs = 24 * 60 * 60 * 1000;

bool retryable(int status, QNetworkReply::NetworkError error, bool timedOut, bool tooLarge)
{
    if (tooLarge || error == QNetworkReply::SslHandshakeFailedError)
        return false;
    if (status >= 400)
        return status == 429 || status == 502 || status == 503 || status == 504;
    return timedOut || error == QNetworkReply::TimeoutError || error == QNetworkReply::RemoteHostClosedError
        || error == QNetworkReply::TemporaryNetworkFailureError || error == QNetworkReply::ContentReSendError;
}
}

JsonRequestQueue::JsonRequestQueue(int spacingMs, int timeoutMs, QObject *parent)
    : JsonRequestQueue(spacingMs, timeoutMs, {}, NetLog::Component::JsonRequestQueue, parent)
{}

JsonRequestQueue::JsonRequestQueue(int spacingMs, int timeoutMs, RetryPolicy policy, NetLog::Component component,
                                   QObject *parent, QString backoffFile)
    : QObject(parent), m_spacing(qMax(0, spacingMs)), m_timeout(qMax(1, timeoutMs)),
      m_policy{qBound(1, policy.maxAttempts, 3), qMax(1, policy.operationBudgetMs),
               qMax(0, policy.serverBackoffMs), qBound(0, policy.retryDelayMs, 30000)}, m_component(component),
      m_backoffFile(std::move(backoffFile))
{
    m_clock.start();
    m_timer.setSingleShot(true);
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &JsonRequestQueue::pump);
}

JsonRequestQueue::~JsonRequestQueue() { cancel(); }

qint64 JsonRequestQueue::backoffRemainingMs() const
{
    return qMax(savedBackoffRemainingMs(), m_blockedUntil - m_clock.elapsed());
}

qint64 JsonRequestQueue::savedBackoffRemainingMs() const
{
    if (m_backoffFile.isEmpty())
        return 0;
    QFile file(m_backoffFile);
    if (!file.open(QIODevice::ReadOnly) || file.size() > 32)
        return 0;
    bool ok = false;
    const auto until = file.read(32).trimmed().toLongLong(&ok);
    const auto now = QDateTime::currentMSecsSinceEpoch();
    // Reject past, corrupt and implausibly distant values (e.g. after a clock change).
    return ok && until > now && until <= now + MaxSavedBackoffMs ? until - now : 0;
}

void JsonRequestQueue::saveBackoff(qint64 delayMs)
{
    if (m_backoffFile.isEmpty() || delayMs <= 0
        || !QDir().mkpath(QFileInfo(m_backoffFile).absolutePath()))
        return;
    QLockFile lock(m_backoffFile + ".lock");
    lock.setStaleLockTime(0);
    if (!lock.tryLock(0))
        return; // The in-memory backoff remains in force even without persistence.
    const auto remaining = qMin(delayMs, MaxSavedBackoffMs);
    if (savedBackoffRemainingMs() >= remaining)
        return;
    const auto value = QByteArray::number(QDateTime::currentMSecsSinceEpoch() + remaining) + '\n';
    QSaveFile file(m_backoffFile);
    if (file.open(QIODevice::WriteOnly) && file.write(value) == value.size())
        (void)file.commit();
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
                    const QJsonObject event{{"phase","cache"},{"url",url.toString(QUrl::FullyEncoded)},
                        {"http",result.status},{"networkError",result.networkError},{"error",result.error}};
                    auto &log = MetadataDebugLog::instance();
                    if (log.isEnabled()) {
                        auto entry = event;
                        entry["cache"] = "hit";
                        entry["attempt"] = 0;
                        entry["backoffMs"] = backoffRemainingMs();
                        entry["pendingJobs"] = m_jobs.size();
                        log.write("json-transport", token, entry);
                    }
                    emit diagnostic(token,event,{});
                    if(epoch!=m_epoch||!target)return;
                    completion(token, result);
                }
            });
            return;
        }
        m_cache.remove(url);
    }
    const bool coalesced = m_jobs.contains(url);
    if (!url.isValid() || (url.scheme() != "http" && url.scheme() != "https") || (!coalesced && m_jobs.size() >= 32)) {
        const auto epoch = m_epoch;
        QTimer::singleShot(0, this, [this, epoch, target = QPointer<QObject>(receiver), token, completion] {
            if (epoch == m_epoch && target)
                completion(token, {{}, tr("Metadata request unavailable"), 0});
        });
        return;
    }
    if (!coalesced) {
        Job job;
        job.operation = ++m_nextOperation;
        job.deadline = m_clock.elapsed() + m_policy.operationBudgetMs;
        job.wireUrl = url;
        m_jobs.insert(url, job);
        m_waiting.enqueue(url);
    }
    auto &job = m_jobs[url];
    job.subscribers.append({receiver, token, std::move(completion),
        connect(receiver, &QObject::destroyed, this, [this, url] { prune(url); })});
    auto &log = MetadataDebugLog::instance();
    if (log.isEnabled())
        log.write("json-transport", token, {{"phase", "queued"}, {"url", url.toString(QUrl::FullyEncoded)},
            {"cache", "miss"}, {"coalesced", coalesced}, {"pendingJobs", m_jobs.size()},
            {"queueDepth", m_waiting.size()}, {"backoffMs", backoffRemainingMs()}});
    pump();
}

void JsonRequestQueue::detach(const Job &job)
{
    for (const auto &subscriber : job.subscribers)
        disconnect(subscriber.destroyed);
}

void JsonRequestQueue::complete(const Job &job, quint64 epoch, const Result &result)
{
    for (const auto &subscriber : job.subscribers) {
        if (epoch != m_epoch)
            break;
        if (subscriber.receiver)
            subscriber.completion(subscriber.token, result);
    }
}

void JsonRequestQueue::abortReply()
{
    auto *reply = m_reply.data();
    m_reply.clear();
    m_activeUrl.clear();
    m_bytes.clear();
    if (!reply)
        return;
    disconnect(reply, nullptr, this, nullptr);
    reply->abort();
    reply->deleteLater();
}

void JsonRequestQueue::prune(const QUrl &url)
{
    const auto job = m_jobs.find(url);
    if (job == m_jobs.end())
        return;
    auto &subscribers = job->subscribers;
    subscribers.erase(std::remove_if(subscribers.begin(), subscribers.end(),
        [](const Subscriber &subscriber) { return !subscriber.receiver; }), subscribers.end());
    if (!subscribers.isEmpty())
        return;
    m_jobs.erase(job);
    m_waiting.removeAll(url);
    if (m_reply && url == m_activeUrl)
        abortReply();
    pump();
}

void JsonRequestQueue::cancel()
{
    ++m_epoch;
    m_timer.stop();
    const auto cancelled=m_jobs;
    m_jobs.clear();
    m_waiting.clear();
    abortReply();
    for (auto job = cancelled.cbegin(); job != cancelled.cend(); ++job) {
        detach(job.value());
        for (const auto &subscriber : job->subscribers) {
            if (!subscriber.receiver)
                continue;
            const QJsonObject event{{"phase", "cancelled"}, {"url", job.key().toString(QUrl::FullyEncoded)}};
            MetadataDebugLog::instance().write("json-transport", subscriber.token, event);
            emit diagnostic(subscriber.token, event, {});
        }
    }
}

void JsonRequestQueue::waitUntil(qint64 time)
{
    m_timer.start(int(qBound(qint64(1), time - m_clock.elapsed(), qint64(INT_MAX))));
}

void JsonRequestQueue::pump()
{
    auto now = m_clock.elapsed();
    const auto epoch = m_epoch;
    const auto pending = m_waiting; // Completion may enqueue or cancel jobs.
    for (const auto &url : pending) {
        const auto it = m_jobs.constFind(url);
        if (it == m_jobs.cend() || !m_waiting.contains(url) || it->deadline > now)
            continue;
        const auto job = m_jobs.take(url);
        m_waiting.removeAll(url);
        detach(job);
        NetLog::Event expiry{m_component, NetLog::Kind::Deadline, url};
        expiry.operation = job.operation;
        expiry.attempt = job.attempts;
        expiry.maxAttempts = m_policy.maxAttempts;
        expiry.backoffMs = backoffRemainingMs();
        NetLog::instance().record(expiry);
        complete(job, epoch, !job.lastError.error.isEmpty()
            ? job.lastError : Result{{}, tr("Metadata operation time budget exceeded")});
        if (epoch != m_epoch)
            return;
    }
    if (m_waiting.isEmpty()) {
        m_timer.stop();
        return;
    }
    now = m_clock.elapsed();
    m_blockedUntil = qMax(m_blockedUntil, now + savedBackoffRemainingMs());
    const auto earliestStart = qMax(m_lastStart + m_spacing, m_blockedUntil);
    auto wake = std::numeric_limits<qint64>::max();
    qsizetype selected = -1;
    for (qsizetype i = 0; i < m_waiting.size(); ++i) {
        const auto &job = m_jobs[m_waiting.at(i)];
        wake = qMin(wake, job.deadline);
        if (!m_reply) {
            const auto start = qMax(earliestStart, job.readyAt);
            wake = qMin(wake, start);
            if (start <= now && selected < 0)
                selected = i;
        }
    }
    if (selected < 0) {
        waitUntil(wake);
        return;
    }
    const auto url = m_waiting.takeAt(selected);
    auto &job = m_jobs[url];
    ++job.attempts;
    const auto attemptTimeout = int(qBound(qint64(1), job.deadline - now, qint64(m_timeout)));
    m_activeUrl = url;
    if (m_waiting.isEmpty())
        m_timer.stop();
    else {
        auto deadline = std::numeric_limits<qint64>::max();
        for (const auto &waiting : std::as_const(m_waiting))
            deadline = qMin(deadline, m_jobs[waiting].deadline);
        waitUntil(deadline);
    }
    QNetworkRequest request(job.wireUrl);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      AppVersion::userAgent() + QStringLiteral(" (https://github.com/grzesiekkedzior/TuneScape)"));
    request.setRawHeader("Accept", "application/json");
    if (m_component == NetLog::Component::MusicBrainzClient) {
        // Follow same-origin redirects via this queue rather than having Qt
        // start an unpaced request (e.g. a lookup of a merged MBID).
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    }
    m_lastStart = m_clock.elapsed();
    const auto started=m_lastStart;
    auto *reply = m_network.get(request);
    m_reply = reply;
    connect(reply,&QNetworkReply::redirected,reply,[reply](const QUrl &target){
        auto redirects=reply->property("metadataRedirects").toStringList();redirects.append(target.toString(QUrl::FullyEncoded));
        reply->setProperty("metadataRedirects",redirects);
    });
    m_bytes.clear();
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
    QTimer::singleShot(attemptTimeout, Qt::PreciseTimer, reply, [reply] {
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
        const auto now = m_clock.elapsed();
        const bool timedOut = reply->property("metadataTimeout").toBool();
        const bool tooLarge = reply->property("metadataTooLarge").toBool();
        const bool transient = retryable(result.status, reply->error(), timedOut, tooLarge);
        qint64 ttl = result.error.isEmpty() ? 600000 : result.status == 404 ? 300000 : 30000;
        if (result.status == 429 || result.status == 503 || result.status == 502 || result.status == 504) {
            const auto delay = qMax(qint64(0), retry_after::delayMs(reply->rawHeader("Retry-After")));
            const auto backoff = result.status == 429 || result.status == 503
                ? qMax(qint64(m_policy.serverBackoffMs), delay) : delay;
            ttl = qMax(ttl, backoff);
            m_blockedUntil = qMax(m_blockedUntil, now + backoff);
            if (result.status == 429 || result.status == 503)
                saveBackoff(backoff);
        }
        auto job = m_jobs.take(url);
        const auto token = job.subscribers.isEmpty() ? 0 : job.subscribers.first().token;
        const auto nextStart = qMax(m_lastStart + m_spacing, m_blockedUntil);
        const auto retryAt = qMax(nextStart,
            now + qint64(m_policy.retryDelayMs) * (job.attempts > 1 ? 2 : 1));
        const bool retry = transient && job.attempts < m_policy.maxAttempts && retryAt < job.deadline;
        const auto redirect = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
        const auto target = redirect.isEmpty() ? QUrl() : reply->url().resolved(redirect).adjusted(QUrl::RemoveFragment);
        const bool follow = m_component == NetLog::Component::MusicBrainzClient
            && result.status >= 300 && result.status < 400 && target.isValid()
            && target.scheme() == url.scheme() && target.host() == url.host()
            && target.port(target.scheme() == "https" ? 443 : 80) == url.port(url.scheme() == "https" ? 443 : 80)
            && target.userInfo().isEmpty() && target != url && !job.redirects.contains(target)
            && job.attempts < m_policy.maxAttempts && nextStart < job.deadline;
        const bool reschedule = retry || follow;
        if (!follow && m_component == NetLog::Component::MusicBrainzClient && result.status >= 300 && result.status < 400)
            result.error = tr("Unexpected or excessive metadata redirect");
        const auto body=m_bytes;
        QJsonObject event{{"phase","http"},{"url",url.toString(QUrl::FullyEncoded)},
            {"finalUrl",reply->url().toString(QUrl::FullyEncoded)},
            {"userAgent",QString::fromLatin1(reply->request().rawHeader("User-Agent"))},
            {"http",result.status},{"networkError",result.networkError},{"error",result.error},
            {"elapsedMs",m_clock.elapsed()-started},{"bytes",body.size()},
            {"retryAfter",QString::fromLatin1(reply->rawHeader("Retry-After"))},
            {"redirects",QJsonArray::fromStringList(reply->property("metadataRedirects").toStringList())},
            {"tlsProtocol",int(reply->sslConfiguration().sessionProtocol())},
            {"timedOut",timedOut},{"tooLarge",tooLarge},
            {"backoffMs",qMax(qint64(0),m_blockedUntil-m_clock.elapsed())}};
        event["attempt"] = job.attempts; // Qt-internal retries are not observed here.
        event["maxAttempts"] = m_policy.maxAttempts;
        event["willRetry"] = retry;
        event["willRedirect"] = follow;
        if (reschedule) {
            if (follow) {
                job.wireUrl = target;
                job.redirects.append(target);
                job.readyAt = nextStart;
            } else {
                job.lastError = result;
                job.hadRetry = true;
                job.readyAt = retryAt;
            }
            m_jobs.insert(url, job);
            m_waiting.enqueue(url);
        } else {
            detach(job);
            m_cache.insert(url, new Cached{result, now + ttl}, int(m_bytes.size() + url.toEncoded().size() + 512));
        }
        event["cacheCost"]=m_cache.totalCost();event["cacheLimit"]=m_cache.maxCost();event["pendingJobs"]=m_jobs.size();
        auto &log = MetadataDebugLog::instance();
        if (log.isEnabled()) {
            auto entry = event;
            entry["queueDepth"] = m_waiting.size();
            entry["protocol"] = reply->attribute(QNetworkRequest::Http2WasUsedAttribute).toBool()
                ? "HTTP/2" : result.status > 0 ? "HTTP/1.x" : "unknown";
            log.write("json-transport", token, entry);
        }
        auto failure = NetLog::fromReply(m_component, *reply);
        failure.operation = job.operation;
        failure.session = token;
        failure.attempt = job.attempts;
        failure.maxAttempts = m_policy.maxAttempts;
        failure.elapsedMs = now - started;
        failure.backoffMs = backoffRemainingMs();
        if (!tooLarge)
            failure.responseBytes = body.size();
        if (timedOut || result.networkError == QNetworkReply::TimeoutError)
            failure.kind = NetLog::Kind::Timeout;
        else if (tooLarge || (result.status < 400 && result.networkError == QNetworkReply::NoError && !result.error.isEmpty()))
            failure.kind = NetLog::Kind::InvalidResponse;
        if (!follow && !result.error.isEmpty() && NetLog::notable(failure)) {
            m_needsRecovery = true;
            NetLog::instance().record(failure);
        }
        if (retry) {
            failure.kind = NetLog::Kind::RetryScheduled;
            failure.backoffMs = retryAt - now;
            NetLog::instance().record(failure);
        } else if (transient && m_policy.maxAttempts > 1) {
            failure.kind = job.attempts == m_policy.maxAttempts ? NetLog::Kind::RetryExhausted : NetLog::Kind::Deadline;
            NetLog::instance().record(failure);
        } else if (result.error.isEmpty() && std::exchange(m_needsRecovery, false)) {
            failure.kind = job.hadRetry ? NetLog::Kind::RetryRecovered : NetLog::Kind::Recovered;
            NetLog::instance().record(failure);
        } else if (!follow && job.hadRetry && !result.error.isEmpty()) {
            failure.kind = NetLog::Kind::RetryFinished;
            NetLog::instance().record(failure);
        }
        m_reply.clear();
        m_activeUrl.clear();
        m_bytes.clear();
        reply->deleteLater();
        // One observation per actual reply, even when several subscribers share its URL.
        emit diagnostic(token,event,body);
        if (retry) {
            const auto delayWithAttempt = qMin(job.deadline, retryAt + m_timeout) - now;
            for (const auto &subscriber : job.subscribers) {
                if (epoch != m_epoch || !m_jobs.contains(url))
                    break;
                if (subscriber.receiver)
                    emit retryScheduled(subscriber.token, delayWithAttempt);
            }
        } else if (!follow) {
            complete(job, epoch, result);
        }
        pump();
    });
}
