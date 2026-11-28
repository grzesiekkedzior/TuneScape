#include "include/IconLoader.h"
#include "include/NetworkErrorLog.h"
#include "include/RetryAfter.h"

#include <QBuffer>
#include <QFutureWatcher>
#include <QImageReader>
#include <QNetworkReply>
#include <QtConcurrentRun>
#include <algorithm>
#include <utility>

namespace {

constexpr int MaxActive = 4;
constexpr qsizetype MaxDownloadBytes = 2 * 1024 * 1024;
constexpr int MaxSourceSide = 4096;
constexpr int MaxCachedSide = 480;
constexpr qint64 MaxFailureTtlMs = 24 * 60 * 60 * 1000;
using Detail = NetworkErrorLog::Detail;

struct Decoded {
    QImage image;
    Detail detail = Detail::None;
};

Decoded decodeIcon(QByteArray bytes, bool reportsHtml)
{
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    reader.setDecideFormatFromContent(true);
    if (reader.format().isEmpty()) {
        const auto prefix = bytes.left(1024).trimmed().toLower();
        return {{}, (reportsHtml || prefix.startsWith("<html") || prefix.startsWith("<!doctype html"))
            ? Detail::Html : Detail::UnsupportedImage};
    }
    const QSize source = reader.size();
    if (source.isEmpty())
        return {{}, Detail::InvalidImage};
    if (source.width() > MaxSourceSide || source.height() > MaxSourceSide)
        return {{}, Detail::InvalidDimensions};

    const QSize limit(MaxCachedSide, MaxCachedSide);
    if (source.width() > limit.width() || source.height() > limit.height())
        reader.setScaledSize(source.scaled(limit, Qt::KeepAspectRatio).expandedTo(QSize(1, 1)));

    auto image = reader.read();
    if (image.isNull())
        return {{}, Detail::InvalidImage};
    if (image.width() > limit.width() || image.height() > limit.height())
        image = image.scaled(limit, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    image.setDevicePixelRatio(1);
    return {image.convertToFormat(QImage::Format_ARGB32_Premultiplied)};
}

QPixmap renderIcon(const QImage &image, const QSize &size, qreal dpr)
{
    if (image.isNull())
        return {};
    const QSize pixels(qBound(1, qRound(size.width() * dpr), MaxCachedSide),
                       qBound(1, qRound(size.height() * dpr), MaxCachedSide));
    auto pixmap = QPixmap::fromImage(image.scaled(pixels, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    pixmap.setDevicePixelRatio(dpr);
    return pixmap;
}

} // namespace

IconLoader::IconLoader(QObject *parent, qsizetype cacheBytes, int timeoutMs)
    : IconLoader(parent, cacheBytes, timeoutMs, {})
{}

IconLoader::IconLoader(QObject *parent, qsizetype cacheBytes, int timeoutMs, FailureCachePolicy policy)
    : QObject(parent)
    , m_cache(cacheBytes)
    , m_timeoutMs(timeoutMs)
    , m_failurePolicy(policy)
{
    m_decoder.setMaxThreadCount(1);
    m_pump.setSingleShot(true);
    connect(&m_pump, &QTimer::timeout, this, &IconLoader::pump);
}

IconLoader::~IconLoader()
{
    m_pump.stop();
    for (auto &job : m_pending) {
        for (const auto &sub : job.subscribers)
            disconnect(sub.destroyed);
        releaseReply(job);
    }
}

IconLoader::RequestId IconLoader::request(const QUrl &url, const QSize &size, qreal dpr,
                                         QObject *receiver, Completion completion, Priority priority)
{
    const auto id = ++m_nextId;
    const QUrl key = url.adjusted(QUrl::RemoveFragment);
    if (!m_pending.contains(key)) {
        auto &queue = priority == Priority::Visible ? m_waiting : m_background;
        queue.enqueue(key);
    } else if (priority == Priority::Visible && m_background.removeAll(key)) {
        m_waiting.enqueue(key);
    }
    auto destroyed = connect(receiver, &QObject::destroyed, this, [this, id] { cancel(id); });
    m_pending[key].subscribers.insert(id, {size, qBound(qreal(1), dpr, qreal(4)), receiver,
                                          destroyed, std::move(completion)});
    m_requests.insert(id, key);
    m_pump.start(0);
    return id;
}

void IconLoader::cancel(RequestId id)
{
    const auto request = m_requests.find(id);
    if (request == m_requests.end())
        return;

    const auto url = request.value();
    m_requests.erase(request);
    auto pending = m_pending.find(url);
    if (pending == m_pending.end() || !pending->subscribers.contains(id))
        return;
    auto &job = pending.value();
    disconnect(job.subscribers.take(id).destroyed);
    if (!job.subscribers.isEmpty() || (job.active && !job.reply))
        return;

    if (job.active)
        --m_active;
    releaseReply(job);
    m_pending.remove(url);
    m_waiting.removeAll(url);
    m_background.removeAll(url);
    m_pump.start(0);
}

void IconLoader::pump()
{
    const auto process = [this](QQueue<QUrl> &queue) {
        for (auto remaining = queue.size(); remaining > 0 && !queue.isEmpty(); --remaining) {
            const QUrl url = queue.dequeue();
            if (const auto *cached = m_cache.object(url)) {
                finish(url, *cached, false);
                continue;
            }
            if (const auto *expiry = m_failures.object(url)) {
                if (!expiry->hasExpired()) {
                    finish(url, {}, false);
                    continue;
                }
                m_failures.remove(url);
            }
            if (!url.isValid() || url.host().isEmpty()
                       || (url.scheme() != "http" && url.scheme() != "https")) {
                finish(url, {}, false);
            } else if (m_active < MaxActive) {
                start(url, m_pending[url]);
            } else {
                queue.enqueue(url);
            }
        }
    };
    process(m_waiting);
    process(m_background);
}

void IconLoader::start(const QUrl &url, Pending &job)
{
    job.active = true;
    ++m_active;
    job.elapsed.start();
    auto *reply = m_network.get(QNetworkRequest(url));
    job.reply = reply;
    reply->setReadBufferSize(MaxDownloadBytes + 1);
    connect(reply, &QNetworkReply::readyRead, this, [this, url, reply] { read(url, reply); });
    connect(reply, &QNetworkReply::finished, this, [this, url, reply] { downloaded(url, reply); });
    QTimer::singleShot(m_timeoutMs, reply, [this, url, reply] {
        const auto it = m_pending.constFind(url);
        if (it != m_pending.cend() && it->reply == reply) {
            reply->setProperty("iconStopReason", "timeout");
            finish(url, {}, true, m_failurePolicy.transientMs);
        }
    });
    if (reply->isFinished())
        downloaded(url, reply);
}

bool IconLoader::read(const QUrl &url, QNetworkReply *reply)
{
    auto it = m_pending.find(url);
    if (it == m_pending.end() || it->reply != reply)
        return false;
    if (reply->bytesAvailable() > MaxDownloadBytes - it->bytes.size()) {
        reply->setProperty("iconStopReason", "size-limit");
        finish(url, {}, true, m_failurePolicy.invalidMs);
        return false;
    }
    it->bytes.append(reply->readAll());
    return true;
}

void IconLoader::downloaded(const QUrl &url, QNetworkReply *reply)
{
    if (!read(url, reply))
        return;
    if (reply->error() != QNetworkReply::NoError) {
        const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto ttl = status == 404 ? qint64(m_failurePolicy.invalidMs)
            : (status == 429 || status == 503) ? qMax(qint64(m_failurePolicy.serverBackoffMs),
                                                       retry_after::delayMs(reply->rawHeader("Retry-After")))
            : qint64(m_failurePolicy.transientMs);
        finish(url, {}, true, ttl);
        return;
    }

    auto &job = m_pending[url];
    auto imageEvent = NetworkErrorLog::fromReply(NetworkErrorLog::Component::IconLoader, *reply);
    imageEvent.kind = NetworkErrorLog::Kind::InvalidResponse;
    imageEvent.responseBytes = job.bytes.size();
    if (!job.subscribers.isEmpty())
        imageEvent.operation = job.subscribers.cbegin().key();
    const auto elapsed = job.elapsed;
    releaseReply(job);
    const bool reportsHtml = imageEvent.contentType == "text/html" || imageEvent.contentType == "application/xhtml+xml";
    auto *watcher = new QFutureWatcher<Decoded>(this);
    connect(watcher, &QFutureWatcher<Decoded>::finished, this, [this, watcher, url, imageEvent, elapsed]() mutable {
        const auto decoded = watcher->result();
        watcher->deleteLater();
        if (decoded.image.isNull() && m_pending.contains(url)) {
            imageEvent.elapsedMs = elapsed.elapsed();
            imageEvent.detail = decoded.detail;
            NetworkErrorLog::instance().record(imageEvent);
        }
        finish(url, decoded.image, true, m_failurePolicy.invalidMs);
    });
    watcher->setFuture(QtConcurrent::run(&m_decoder, decodeIcon, std::move(job.bytes), reportsHtml));
}

void IconLoader::finish(const QUrl &url, const QImage &image, bool remember, qint64 failureTtlMs)
{
    auto job = m_pending.take(url);
    if (job.active)
        --m_active;
    releaseReply(job);
    if (remember) {
        const auto keyBytes = url.toEncoded().size();
        if (!image.isNull())
            m_cache.insert(url, new QImage(image), qMax(qsizetype(1024), image.sizeInBytes() + keyBytes));
        else if (failureTtlMs > 0)
            m_failures.insert(url, new QDeadlineTimer(qMin(failureTtlMs, MaxFailureTtlMs)),
                              qMax(qsizetype(512), keyBytes));
    }
    for (auto it = job.subscribers.cbegin(); it != job.subscribers.cend(); ++it) {
        disconnect(it->destroyed);
    }
    m_pump.start(0);
    // Keep the source alive if a completion triggers another request and evicts this cache entry.
    const QImage source = image;
    struct RenderedIcon {
        QSize size;
        qreal dpr;
        QPixmap pixmap;
    };
    QList<RenderedIcon> rendered;
    for (auto it = job.subscribers.cbegin(); it != job.subscribers.cend(); ++it) {
        if (!m_requests.remove(it.key()) || !it->receiver)
            continue;
        const auto sameSize = [&it](const auto &item) {
            return item.size == it->size && item.dpr == it->dpr;
        };
        const auto cached = std::find_if(rendered.cbegin(), rendered.cend(), sameSize);
        if (cached != rendered.cend()) {
            it->completion(it.key(), cached->pixmap);
        } else {
            const auto pixmap = renderIcon(source, it->size, it->dpr);
            rendered.append({it->size, it->dpr, pixmap});
            it->completion(it.key(), pixmap);
        }
    }
}

void IconLoader::releaseReply(Pending &job)
{
    auto *reply = job.reply.data();
    job.reply.clear();
    if (!reply)
        return;
    disconnect(reply, nullptr, this, nullptr);
    const bool cancelled = !reply->isFinished();
    const auto stopReason = reply->property("iconStopReason").toString();
    if (!cancelled || !stopReason.isEmpty()) {
        auto event = NetworkErrorLog::fromReply(NetworkErrorLog::Component::IconLoader, *reply);
        if (stopReason == "timeout")
            event.kind = NetworkErrorLog::Kind::Timeout;
        else if (stopReason == "size-limit") {
            event.kind = NetworkErrorLog::Kind::InvalidResponse;
            event.detail = Detail::ImageDownloadLimit;
        }
        if (!cancelled)
            event.responseBytes = job.bytes.size();
        if (!job.subscribers.isEmpty())
            event.operation = job.subscribers.cbegin().key();
        event.elapsedMs = job.elapsed.elapsed();
        NetworkErrorLog::instance().record(event);
    }
    if (cancelled)
        reply->abort();
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QJsonObject event{{"phase","image-http"},{"url",reply->request().url().toString(QUrl::FullyEncoded)},
        {"finalUrl",reply->url().toString(QUrl::FullyEncoded)},
        {"userAgent",QString::fromLatin1(reply->request().rawHeader("User-Agent"))},
        {"http",status},
        {"protocol",reply->attribute(QNetworkRequest::Http2WasUsedAttribute).toBool()
            ? "HTTP/2" : status > 0 ? "HTTP/1.x" : "unknown"},
        {"networkError",int(reply->error())},{"error",reply->error()==QNetworkReply::NoError?QString():reply->errorString()},
        {"elapsedMs",job.elapsed.elapsed()},{"bytes",job.bytes.size()},
        {"cancelled",cancelled},{"stopReason",reply->property("iconStopReason").toString()}};
    // Observers must not reenter the pending-job mutation above.
    QTimer::singleShot(0,this,[this,event]{emit diagnostic(event);});
    reply->deleteLater();
}
