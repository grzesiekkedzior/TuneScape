#include "include/UpdateChecker.h"
#include "include/NetworkErrorLog.h"
#include "include/RetryAfter.h"
#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QTimeZone>
#include <limits>
#include <utility>

namespace {
constexpr auto Project = "https://github.com/grzesiekkedzior/TuneScape";
constexpr auto Api = "https://api.github.com/repos/grzesiekkedzior/TuneScape/releases/latest";
constexpr qint64 Day = 24 * 60 * 60 * 1000;
constexpr qint64 MaxBody = 512 * 1024;
constexpr qint64 ManualCooldown = 3000;
constexpr qint64 RateLimitFallback = 60 * 1000;

QVersionNumber stableVersion(const QString &text)
{
    static const QRegularExpression pattern(QStringLiteral(R"(\Av?(?:0|[1-9][0-9]{0,9})\.(?:0|[1-9][0-9]{0,9})\.(?:0|[1-9][0-9]{0,9})\z)"));
    if (text.size() > 33 || !pattern.match(text).hasMatch())
        return {};
    qsizetype suffix = 0;
    const auto number = text.startsWith('v') ? text.mid(1) : text;
    const auto parsed = QVersionNumber::fromString(number, &suffix);
    return suffix == number.size() && parsed.segmentCount() == 3 ? parsed : QVersionNumber{};
}

bool prereleaseTag(const QString &tag)
{
    static const QRegularExpression pattern(QStringLiteral(R"(\Av?([0-9]+\.[0-9]+\.[0-9]+)-(?:alpha|beta|rc)(?:[.-]?[0-9]+)?\z)"),
                                             QRegularExpression::CaseInsensitiveOption);
    return tag.size() < 64 && pattern.match(tag).hasMatch();
}

QUrl fixtureEndpoint(const QUrl &url)
{
    if (url.isValid() && (url.scheme() == "http" || url.scheme() == "https")
        && (url.host() == "127.0.0.1" || url.host() == "::1") && url.port() > 0
        && url.authority() == (url.host() == "::1" ? QStringLiteral("[::1]:") : QStringLiteral("127.0.0.1:"))
                              + QString::number(url.port()) && !url.hasFragment())
        return url;
    return {};
}

QDateTime httpDate(const QByteArray &header)
{
    auto value = QString::fromLatin1(header);
    if (value.endsWith(" GMT", Qt::CaseInsensitive)) {
        value.chop(4);
        value += " +0000";
    }
    return QDateTime::fromString(value, Qt::RFC2822Date);
}
}

UpdateChecker::UpdateChecker(AppConfig &config, QObject *parent)
    : UpdateChecker(config, TestInput{{}, QCoreApplication::applicationVersion(), {}, {}, 5000, 10000}, false, parent)
{}

UpdateChecker::UpdateChecker(AppConfig &config, TestInput input, QObject *parent)
    : UpdateChecker(config, std::move(input), true, parent)
{}

UpdateChecker::UpdateChecker(AppConfig &config, TestInput input, bool fixture, QObject *parent)
    : QObject(parent), m_config(config), m_prefs(config.updatePreferences()),
      m_endpoint(fixture ? fixtureEndpoint(input.loopback) : QUrl(QLatin1String(Api))),
      m_installed(std::move(input.installedVersion)), m_utc(std::move(input.utc)),
      m_monotonic(std::move(input.monotonicMs)), m_fixture(fixture),
      m_startupDelayMs(qMax(0, input.startupDelayMs)), m_timeoutMs(qBound(1, input.timeoutMs, 10000))
{
    m_clock.start();
    if (m_prefs.rateLimitUntilUtc.isValid()) {
        // Convert a restored UTC deadline once. A later wall-clock jump must not
        // shorten an API cooldown that was still active when this process started.
        const auto remaining = utcNow().msecsTo(m_prefs.rateLimitUntilUtc);
        if (remaining > 0)
            m_rateLimitDue = monotonicMs() + remaining;
    }
    m_scheduler.setSingleShot(true);
    m_timeout.setSingleShot(true);
    m_timeout.setTimerType(Qt::PreciseTimer);
    connect(&m_scheduler, &QTimer::timeout, this, &UpdateChecker::checkAutomatic);
    connect(&m_timeout, &QTimer::timeout, this, [this] { finish(true); });
}

UpdateChecker::~UpdateChecker() { shutdown(); }

QUrl UpdateChecker::downloadUrl()
{
    return QUrl(QStringLiteral("https://sourceforge.net/projects/tunescape/files/"));
}

UpdateChecker::Result UpdateChecker::evaluate(const QString &installed, const QByteArray &body)
{
    const Result invalid{Status::InvalidResponse, {}, {}};
    if (body.size() > MaxBody)
        return invalid;
    const auto json = QJsonDocument::fromJson(body);
    if (!json.isObject())
        return invalid;
    const auto release = json.object();
    const auto tag = release.value("tag_name").toString();
    const auto draft = release.value("draft");
    const auto prerelease = release.value("prerelease");
    if (tag.isEmpty() || !draft.isBool() || !prerelease.isBool())
        return invalid;
    if (draft.toBool() || prerelease.toBool() || prereleaseTag(tag))
        return {Status::Ignored, {}, {}};
    const auto currentVersion = stableVersion(installed);
    const auto releaseVersion = stableVersion(tag);
    if (currentVersion.isNull() || releaseVersion.isNull())
        return invalid;
    // Compare the exact text against the only destination this release is allowed to name.
    // Browser navigation uses the reconstructed URL, never the untrusted JSON value.
    const auto trusted = QLatin1String(Project) + QStringLiteral("/releases/tag/") + tag;
    if (release.value("html_url").toString() != trusted)
        return invalid;
    return {releaseVersion > currentVersion ? Status::Available : Status::Current,
            releaseVersion.toString(), QUrl(trusted)};
}

QDateTime UpdateChecker::utcNow() const { return m_utc ? m_utc() : QDateTime::currentDateTimeUtc(); }
qint64 UpdateChecker::monotonicMs() const { return m_monotonic ? m_monotonic() : m_clock.elapsed(); }

bool UpdateChecker::shouldNotify(const Result &result) const
{
    return m_prefs.automatic && result.status == Status::Available && result.version != m_prefs.skippedVersion;
}

bool UpdateChecker::skipVersion(const QString &version)
{
    const auto canonical = stableVersion(version);
    if (canonical.isNull() || !m_config.setSkippedUpdate(canonical.toString()))
        return false;
    m_prefs.skippedVersion = canonical.toString();
    return true;
}

bool UpdateChecker::setAutomaticEnabled(bool enabled)
{
    const bool persisted = m_config.setAutomaticUpdates(enabled);
    // Even if the disk is unavailable, turning it off takes effect for this process.
    m_prefs.automatic = enabled && persisted;
    if (!m_prefs.automatic) {
        m_scheduler.stop();
        if (m_reply && !m_manual)
            closeRequest();
    } else {
        schedule();
    }
    return persisted;
}

void UpdateChecker::startAutomatic()
{
    if (m_stopped || m_automaticStarted)
        return;
    m_automaticStarted = true;
    m_firstCheck = monotonicMs() + m_startupDelayMs;
    schedule();
}

qint64 UpdateChecker::rateLimitRemaining(qint64 now) const
{
    return qMax(qint64(0), m_rateLimitDue - now);
}

qint64 UpdateChecker::checkDelay(qint64 now) const
{
    return qMax(qMax(m_firstCheck, m_autoDue) - now, rateLimitRemaining(now));
}

void UpdateChecker::schedule()
{
    if (!m_automaticStarted || m_stopped || !m_prefs.automatic || m_reply)
        return;
    // The first wake establishes a monotonic heartbeat from the persisted UTC timestamp.
    const auto now = monotonicMs();
    const auto delay = m_autoDue < 0 ? m_firstCheck - now : checkDelay(now);
    m_scheduler.start(int(qBound(qint64(1), delay, qint64(std::numeric_limits<int>::max()))));
}

void UpdateChecker::checkAutomatic()
{
    if (!m_automaticStarted || m_stopped || !m_prefs.automatic || m_reply)
        return;
    const auto now = monotonicMs();
    const auto utc = utcNow();
    if (!utc.isValid()) {
        m_scheduler.start(int(Day));
        return;
    }
    if (m_autoDue < 0) {
        if (m_prefs.lastAutomaticUtc > utc) {
            // A clock rollback must not trigger a burst or postpone the check indefinitely.
            m_prefs.lastAutomaticUtc = utc;
            if (!m_config.setLastAutomaticUpdate(utc))
                qWarning("Cannot persist rebased TuneScape update timestamp");
        }
        const auto elapsed = m_prefs.lastAutomaticUtc.isValid() ? m_prefs.lastAutomaticUtc.msecsTo(utc) : Day;
        m_autoDue = now + Day - qBound(qint64(0), elapsed, Day);
    }
    if (checkDelay(now) > 0) {
        schedule();
        return;
    }
    m_autoDue = now + Day;
    // Persist before sending, even if the subsequent request fails. Don't spam across restarts
    // if the preferences file cannot safely be written.
    if (!m_config.setLastAutomaticUpdate(utc)) {
        qWarning("Cannot persist TuneScape update timestamp; automatic check deferred");
        schedule();
        return;
    }
    m_prefs.lastAutomaticUtc = utc;
    begin(false);
}

void UpdateChecker::checkManually()
{
    if (m_stopped)
        return;
    if (m_reply) {
        if (!m_manual) {
            m_manual = true; // join the existing check rather than launching another
            m_manualAgain = monotonicMs() + ManualCooldown;
        }
        return;
    }
    const auto now = monotonicMs();
    if (now < m_manualAgain)
        return;
    m_manualAgain = now + ManualCooldown;
    if (rateLimitRemaining(now) > 0) {
        emit completed({Status::RateLimited, {}, {}}, true);
        return;
    }
    begin(true);
}

void UpdateChecker::begin(bool manual)
{
    if (m_endpoint.isEmpty() || stableVersion(m_installed).isNull()) {
        schedule();
        emit completed({Status::InvalidResponse, {}, {}}, manual);
        return;
    }
    m_scheduler.stop();
    m_manual = manual;
    m_startedAt = monotonicMs();
    m_tooLarge = false;
    m_received = 0;
    m_manager = new QNetworkAccessManager(this);
    if (m_fixture)
        m_manager->setProxy(QNetworkProxy::NoProxy);
    QNetworkRequest request(m_endpoint);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    request.setRawHeader("User-Agent", "TuneScape/" + m_installed.toLatin1() + " (" + Project + ")");
    request.setRawHeader("Accept", "application/vnd.github+json");
    request.setRawHeader("X-GitHub-Api-Version", "2026-03-10");
    m_reply = m_manager->get(request);
    m_reply->setReadBufferSize(64 * 1024);
    connect(m_reply, &QNetworkReply::metaDataChanged, this, &UpdateChecker::drain);
    connect(m_reply, &QNetworkReply::readyRead, this, &UpdateChecker::drain);
    connect(m_reply, &QNetworkReply::finished, this, [this] { finish(); });
    m_timeout.start(m_timeoutMs);
}

void UpdateChecker::drain()
{
    if (m_reply && !consumeAvailable())
        finish();
}

bool UpdateChecker::consumeAvailable()
{
    const auto length = m_reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
    const auto bytes = m_reply->bytesAvailable();
    if (length > MaxBody || bytes > MaxBody - m_received) {
        m_tooLarge = true;
        return false;
    }
    if (bytes > 0) {
        const auto data = m_reply->read(bytes);
        m_received += data.size();
        if (m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200)
            m_body += data;
    }
    return true;
}

qint64 UpdateChecker::honorRateLimit(const QNetworkReply &reply, int status)
{
    const bool exhausted = reply.rawHeader("X-RateLimit-Remaining").trimmed() == "0";
    const bool limited = status == 403 || status == 429;
    if (!limited && !exhausted && status != 503)
        return -1;
    const auto serverTime = httpDate(reply.rawHeader("Date"));
    const auto utc = utcNow();
    const auto reference = serverTime.isValid() ? serverTime : utc;
    auto delay = retry_after::delayMs(reply.rawHeader("Retry-After"), reference);
    if (exhausted) {
        bool validReset = false;
        const auto epoch = reply.rawHeader("X-RateLimit-Reset").toLongLong(&validReset);
        if (validReset && epoch > 0 && epoch <= 253402300799LL)
            delay = qMax(delay, reference.msecsTo(QDateTime::fromSecsSinceEpoch(epoch, QTimeZone::utc())));
    }
    if (delay <= 0) {
        if (!limited && !exhausted)
            return -1;
        delay = RateLimitFallback;
    }
    const auto latestUtc = QDateTime(QDate(9999, 12, 31), QTime(23, 59, 59), QTimeZone::utc());
    if (utc.isValid() && utc < latestUtc) {
        delay = qMin(delay, utc.msecsTo(latestUtc)); // keep the deadline in the storable ISO range
        m_prefs.rateLimitUntilUtc = utc.addMSecs(delay);
        if (!m_config.setUpdateRateLimit(m_prefs.rateLimitUntilUtc))
            qWarning("Cannot persist TuneScape API rate limit");
    } else {
        delay = qMin(delay, latestUtc.toMSecsSinceEpoch());
    }
    m_rateLimitDue = monotonicMs() + delay;
    return delay;
}

void UpdateChecker::finish(bool timedOut)
{
    if (!m_reply)
        return;
    if (!timedOut && !m_tooLarge)
        consumeAvailable();
    auto event = NetworkErrorLog::fromReply(NetworkErrorLog::Component::UpdateChecker, *m_reply);
    event.elapsedMs = monotonicMs() - m_startedAt;
    event.responseBytes = m_received;
    if (!timedOut)
        event.backoffMs = honorRateLimit(*m_reply, event.status);
    Result result;
    bool log = true;
    if (timedOut) {
        event.kind = NetworkErrorLog::Kind::Timeout;
    } else if (event.status == 403 || event.status == 429) {
        event.kind = NetworkErrorLog::Kind::RateLimited;
        result.status = Status::RateLimited;
    } else if (m_tooLarge || (event.status >= 300 && event.status < 400)) {
        event.kind = NetworkErrorLog::Kind::InvalidResponse;
        result.status = Status::InvalidResponse;
    } else if (event.status == 200 && m_reply->error() == QNetworkReply::NoError) {
        result = evaluate(m_installed, m_body);
        event.kind = NetworkErrorLog::Kind::InvalidResponse;
        log = result.status == Status::InvalidResponse;
    }
    if (log)
        NetworkErrorLog::instance().record(event);
    const bool manual = m_manual;
    closeRequest();
    schedule();
    emit completed(result, manual);
}

void UpdateChecker::closeRequest()
{
    m_timeout.stop();
    if (auto *reply = std::exchange(m_reply, nullptr)) {
        disconnect(reply, nullptr, this, nullptr);
        if (!reply->isFinished())
            reply->abort();
        reply->deleteLater();
    }
    if (auto *manager = std::exchange(m_manager, nullptr))
        manager->deleteLater();
    m_body.clear();
}

void UpdateChecker::shutdown()
{
    m_stopped = true;
    m_scheduler.stop();
    closeRequest();
}
