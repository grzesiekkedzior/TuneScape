#include "include/NetworkErrorLog.h"
#include "include/RotatingLog.h"
#include "include/RetryAfter.h"

#include <QDateTime>
#include <QDir>
#include <QJsonDocument>
#include <QLockFile>
#include <QMetaEnum>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QUuid>
#include <algorithm>
#include <limits>
#include <utility>

namespace {
constexpr int MaxBuckets = 128;
constexpr int MaxPending = 256;
using Component = NetworkErrorLog::Component;
using Kind = NetworkErrorLog::Kind;
using Detail = NetworkErrorLog::Detail;

const char *name(Component c)
{
    switch (c) {
    case Component::JsonRequestQueue: return "JsonRequestQueue";
    case Component::MusicBrainzClient: return "MusicBrainzClient";
    case Component::CoverArtClient: return "CoverArtClient";
    case Component::RadioBrowserApi: return "RadioBrowserApi";
    case Component::IconLoader: return "IconLoader";
    case Component::StreamReader: return "StreamReader";
    case Component::StreamRecorder: return "StreamRecorder";
    case Component::PlaybackController: return "PlaybackController";
    case Component::MediaPlayer: return "QMediaPlayer";
    case Component::UpdateChecker: return "UpdateChecker";
    }
    return "Network";
}

const char *name(Kind k)
{
    switch (k) {
    case Kind::Failure: return "transport-error";
    case Kind::Timeout: return "timeout";
    case Kind::InvalidResponse: return "invalid-response";
    case Kind::DnsFailure: return "dns-failure";
    case Kind::Interrupted: return "connection-interrupted";
    case Kind::RetryScheduled: return "retry-scheduled";
    case Kind::RetryFinished: return "retry-finished";
    case Kind::RetryExhausted: return "retry-exhausted";
    case Kind::RetryRecovered: return "retry-recovered";
    case Kind::Recovered: return "recovered";
    case Kind::Deadline: return "operation-deadline";
    case Kind::MediaFailure: return "media-source-error";
    case Kind::RateLimited: return "rate-limited";
    }
    return "network-event";
}

const char *name(Detail detail)
{
    switch (detail) {
    case Detail::None: return "";
    case Detail::Html: return "html-instead-of-image";
    case Detail::UnsupportedImage: return "unsupported-image-format";
    case Detail::InvalidImage: return "invalid-image-data";
    case Detail::InvalidDimensions: return "image-dimensions-out-of-bounds";
    case Detail::ImageDownloadLimit: return "image-download-limit";
    }
    return "";
}

QString origin(const QUrl &url)
{
    if (url.host().isEmpty() || (url.scheme() != "http" && url.scheme() != "https"))
        return {};
    return url.toString(QUrl::RemoveUserInfo | QUrl::RemovePath | QUrl::RemoveQuery
                        | QUrl::RemoveFragment | QUrl::FullyEncoded);
}
}

NetworkErrorLog::NetworkErrorLog(int windowMs) : m_windowMs(qMax(1, windowMs))
{
    m_clock.start();
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(5000);
    m_timer.setSingleShot(true);
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        QMutexLocker lock(&m_mutex);
        m_summaryScheduled = false;
        summarize(m_clock.elapsed());
        scheduleSummary();
    });
}

NetworkErrorLog::~NetworkErrorLog()
{
    shutdown();
}

NetworkErrorLog &NetworkErrorLog::instance()
{
    static NetworkErrorLog log;
    return log;
}

void NetworkErrorLog::initialize(const QString &appLocalData)
{
    if (appLocalData.isEmpty())
        return;
    QMutexLocker lock(&m_mutex);
    if (!m_directory.isEmpty())
        return;
    m_directory = appLocalData;
    m_accepting = true;
    m_session = QUuid::createUuid().toString(QUuid::WithoutBraces);
}

NetworkErrorLog::Event NetworkErrorLog::fromReply(Component component, const QNetworkReply &reply)
{
    Event event;
    event.component = component;
    event.url = reply.url();
    event.status = reply.attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    event.networkError = int(reply.error());
    event.http2 = reply.attribute(QNetworkRequest::Http2WasUsedAttribute).toBool();
    static const QRegularExpression mediaType(R"(^[a-z0-9][a-z0-9!#$&^_.+-]{0,39}/[a-z0-9][a-z0-9!#$&^_.+-]{0,59}$)");
    const auto mime = QString::fromLatin1(reply.rawHeader("Content-Type").split(';').value(0)).trimmed().toLower();
    if (mediaType.match(mime).hasMatch())
        event.contentType = mime;
    event.retryAfterMs = retry_after::delayMs(reply.rawHeader("Retry-After"));
    return event;
}

bool NetworkErrorLog::notable(const Event &event)
{
    if (event.kind != Kind::Failure)
        return true;
    if (event.status == 429 || event.status >= 500)
        return true;
    if (event.status >= 400 || event.networkError <= QNetworkReply::NoError
        || event.networkError == QNetworkReply::OperationCanceledError)
        return false;
    return true;
}

void NetworkErrorLog::record(const Event &event)
{
    if (!notable(event))
        return;
    QMutexLocker lock(&m_mutex);
    if (!m_accepting)
        return;
    const auto now = m_clock.elapsed();
    const bool recovery = event.kind == Kind::Recovered || event.kind == Kind::RetryRecovered;
    const bool grouped = !recovery && event.kind != Kind::RetryScheduled
        && event.kind != Kind::RetryFinished
        && event.kind != Kind::RetryExhausted;
    const auto host = event.url.host();
    const auto key = QStringLiteral("%1/%2/%3/%4/%5/%6/%7")
        .arg(int(event.component)).arg(host).arg(int(event.kind)).arg(event.status)
        .arg(event.networkError).arg(event.mediaError).arg(int(event.detail));
    if (grouped) {
        auto found = m_buckets.find(key);
        if (found != m_buckets.end() && found->until > now) {
            if (found->repeats < std::numeric_limits<int>::max())
                ++found->repeats;
            scheduleSummary();
            return;
        }
        summarize(now);
    }
    const auto kind = QString::fromLatin1(name(event.kind));
    const auto component = QString::fromLatin1(name(event.component));
    QString message = kind;
    if (event.status > 0)
        message += QStringLiteral(" (HTTP %1)").arg(event.status);
    if (event.networkError > 0) {
        const auto error = QMetaEnum::fromType<QNetworkReply::NetworkError>().valueToKey(event.networkError);
        if (error)
            message += QStringLiteral(": ") + QString::fromLatin1(error);
    }
    QJsonObject row{{"level", recovery ? "info" : "warning"},
                    {"component", component}, {"event", kind}, {"message", message}};
    if (!host.isEmpty())
        row["host"] = host;
    const auto url = origin(event.url);
    if (!url.isEmpty())
        row["url"] = url;
    if (event.status > 0)
        row["http"] = event.status;
    if (event.networkError >= 0)
        row["networkError"] = event.networkError;
    if (event.mediaError >= 0)
        row["mediaError"] = event.mediaError;
    if (event.http2 || event.status > 0)
        row["protocol"] = event.http2 ? "HTTP/2" : "HTTP/1.x";
    if (!event.contentType.isEmpty())
        row["contentType"] = event.contentType;
    if (event.detail != Detail::None)
        row["detail"] = QString::fromLatin1(name(event.detail));
    if (grouped) {
        if (m_buckets.size() >= MaxBuckets) {
            const auto oldest = std::min_element(m_buckets.begin(), m_buckets.end(),
                [](const Bucket &a, const Bucket &b) { return a.until < b.until; });
            if (oldest->repeats) {
                oldest->summary["repeats"] = oldest->repeats;
                enqueue(oldest->summary);
            }
            m_buckets.erase(oldest);
        }
        auto summary = row;
        // These per-reply fields apply only to the first occurrence, not the whole bucket.
        summary.remove("contentType");
        summary["errorType"] = kind;
        summary["event"] = "repeated-errors";
        m_buckets.insert(key, {now + m_windowMs, 0, std::move(summary)});
    }
    if (event.operation)
        row["operation"] = QString::number(event.operation);
    if (event.session)
        row["sourceSession"] = QString::number(event.session);
    if (event.attempt > 0)
        row["attempt"] = event.attempt;
    if (event.kind == Kind::RetryScheduled && event.attempt > 0)
        row["nextAttempt"] = event.attempt + 1;
    if (event.maxAttempts > 0)
        row["maxAttempts"] = event.maxAttempts;
    if (event.elapsedMs >= 0)
        row["elapsedMs"] = event.elapsedMs;
    if (event.backoffMs >= 0)
        row["backoffMs"] = event.backoffMs;
    if (event.responseBytes >= 0)
        row["responseBytes"] = event.responseBytes;
    if (event.retryAfterMs >= 0)
        row["retryAfterMs"] = event.retryAfterMs;
    enqueue(std::move(row));
}

void NetworkErrorLog::summarize(qint64 now)
{
    for (auto it = m_buckets.begin(); it != m_buckets.end();) {
        if (it->until > now) {
            ++it;
            continue;
        }
        if (it->repeats) {
            it->summary["repeats"] = it->repeats;
            enqueue(it->summary);
        }
        it = m_buckets.erase(it);
    }
}

void NetworkErrorLog::scheduleSummary()
{
    if (m_summaryScheduled || std::none_of(m_buckets.cbegin(), m_buckets.cend(),
                                            [](const Bucket &bucket) { return bucket.repeats > 0; }))
        return;
    m_summaryScheduled = true;
    QMetaObject::invokeMethod(this, [this] {
        QMutexLocker lock(&m_mutex);
        auto due = std::numeric_limits<qint64>::max();
        for (const auto &bucket : std::as_const(m_buckets))
            if (bucket.repeats > 0)
                due = qMin(due, bucket.until);
        if (due == std::numeric_limits<qint64>::max()) {
            m_summaryScheduled = false;
            return;
        }
        m_timer.start(int(qBound(qint64(1), due - m_clock.elapsed(), qint64(m_windowMs))));
    }, Qt::QueuedConnection);
}

void NetworkErrorLog::enqueue(QJsonObject event)
{
    if (m_pending.size() >= MaxPending) {
        if (m_dropped < std::numeric_limits<int>::max())
            ++m_dropped;
        return;
    }
    event["utc"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    event["session"] = m_session;
    m_pending.append(QJsonDocument(event).toJson(QJsonDocument::Compact) + '\n');
    if (!std::exchange(m_draining, true))
        m_pool.start([this] { drain(); });
}

void NetworkErrorLog::drain()
{
    for (;;) {
        QList<QByteArray> lines;
        QString directory;
        {
            QMutexLocker lock(&m_mutex);
            if (m_pending.isEmpty()) {
                m_draining = false;
                return;
            }
            lines.swap(m_pending);
            directory = m_directory;
            if (const auto dropped = std::exchange(m_dropped, 0)) {
                const QJsonObject row{{"level", "warning"}, {"component", "NetworkErrorLog"},
                    {"event", "dropped-events"}, {"repeats", dropped}, {"session", m_session},
                    {"utc", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)}};
                lines.append(QJsonDocument(row).toJson(QJsonDocument::Compact) + '\n');
            }
        }
        const QDir appData(directory);
        if (!appData.mkpath("logs"))
            continue;
        QLockFile lock(appData.filePath("network-errors-log.lock"));
        lock.setStaleLockTime(0);
        if (!lock.tryLock(100))
            continue; // Failure to log must not interrupt networking or wait on the GUI thread.
        QFile file(appData.filePath("logs/network-errors.log"));
        if (!rotating_log::open(file))
            continue;
        auto size = file.size();
        for (const auto &line : lines) {
            if (size > MaxFileSize - line.size()) {
                if (!file.flush() || !rotating_log::rotate(file))
                    break;
                size = file.size();
            }
            if (file.write(line) != line.size())
                break;
            size += line.size();
        }
        file.flush();
    }
}

void NetworkErrorLog::flush()
{
    m_pool.waitForDone();
}

void NetworkErrorLog::shutdown()
{
    m_timer.stop();
    {
        QMutexLocker lock(&m_mutex);
        m_accepting = false;
        summarize(std::numeric_limits<qint64>::max());
        m_summaryScheduled = false;
    }
    flush();
    QMutexLocker lock(&m_mutex);
    m_directory.clear();
}
