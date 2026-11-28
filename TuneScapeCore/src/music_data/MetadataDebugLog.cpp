#include "include/music_data/MetadataDebugLog.h"
#include "include/RotatingLog.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QUrl>
#include <QUuid>

using namespace music_data;

namespace {
constexpr auto DebugOption = "--metadata-debug";
constexpr auto FileName = "musicbrainz.log";

QString safeUrl(const QString &value)
{
    if (value.isEmpty())
        return {};
    auto url = QUrl(value);
    if ((url.scheme() != "http" && url.scheme() != "https") || url.host().isEmpty())
        return QStringLiteral("[invalid URL]");

    // Only known public API routes may retain their path. CDN redirects can
    // contain signed URLs, including secrets in path components.
    static const QRegularExpression musicBrainzRoute(
        R"(^/ws/2/(?:recording|release-group|artist)(?:/[A-Fa-f0-9-]{36})?/?$)");
    static const QRegularExpression coverArtRoute(R"(^/(?:release|release-group)/[A-Fa-f0-9-]{36}/?$)");
    if (!((url.host() == "musicbrainz.org" && musicBrainzRoute.match(url.path()).hasMatch())
          || (url.host() == "coverartarchive.org" && coverArtRoute.match(url.path()).hasMatch())))
        url.setPath({});
    return url.toString(QUrl::RemoveUserInfo | QUrl::RemoveQuery | QUrl::RemoveFragment | QUrl::FullyEncoded);
}

QString safeText(QString value)
{
    // Network error strings and ICY fields can contain URLs. URL fields are
    // logged separately, using only the sanitized public address.
    // Qt can display unescaped spaces in the URL of a transfer error.
    static const QRegularExpression transferUrl(
        R"(\bError transferring\s+[a-z][a-z0-9+.-]*://[^\r\n]*(?=\s+-\s+)|\bError transferring\s+[a-z][a-z0-9+.-]*://[^\r\n]*$)",
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression embeddedUrl(R"([a-z][a-z0-9+.-]*://[^\s"'<>]+)",
                                                QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression credentials(
        R"((?:proxy-authorization|authorization|set-cookie|cookie|password|passwd|access[_-]?token|refresh[_-]?token|api[_-]?key|client[_-]?secret|secret|token)\s*[:=][^\r\n]*|\b(?:bearer|basic)\s+[A-Za-z0-9._~+/=-]+)",
        QRegularExpression::CaseInsensitiveOption);
    value.replace(transferUrl, QStringLiteral("Error transferring [URL]"));
    value.replace(embeddedUrl, QStringLiteral("[URL]"));
    value.replace(credentials, QStringLiteral("[redacted]"));
    if (value.size() > 4096)
        value = value.left(4096) + QStringLiteral("…");
    return value;
}

QJsonObject safeFields(const QJsonObject &input)
{
    static const QRegularExpression excludedField(
        QStringLiteral("authorization|cookie|password|passwd|secret|token|api[_-]?key|header|body|credential"),
        QRegularExpression::CaseInsensitiveOption);
    QJsonObject result;
    for (auto field = input.begin(); field != input.end(); ++field) {
        const auto name = field.key();
        const auto value = field.value();
        // Only scalar diagnostic fields and the existing redirect list.
        // Response bodies, headers, cookies, and credentials are never persisted.
        if (name.compare("redirects", Qt::CaseInsensitive) == 0) {
            QJsonArray redirects;
            for (const auto &redirect : value.toArray())
                redirects.append(safeUrl(redirect.toString()));
            result.insert(name, redirects);
        } else if (name.contains(excludedField)) {
            continue;
        } else if (value.isString()) {
            result.insert(name, name.endsWith("url", Qt::CaseInsensitive) ? safeUrl(value.toString())
                                                                         : safeText(value.toString()));
        } else if (value.isDouble() || value.isBool() || value.isNull()) {
            result.insert(name, value);
        }
    }
    return result;
}
} // namespace

MetadataDebugLog &MetadataDebugLog::instance()
{
    static MetadataDebugLog log;
    return log;
}

bool MetadataDebugLog::enableFromArguments(const QStringList &arguments, const QString &appLocalDataPath)
{
    if (isEnabled() || !arguments.contains(QLatin1String(DebugOption)))
        return isEnabled();
    if (appLocalDataPath.isEmpty())
        return false;

    const QDir appData(appLocalDataPath);
    if (!appData.mkpath(QStringLiteral("logs"))) {
        qWarning() << "Cannot create MusicBrainz diagnostic directory:" << appData.filePath("logs");
        return false;
    }
    // Keep the lock outside logs so the directory contains at most three logs.
    auto lock = std::make_unique<QLockFile>(appData.filePath("musicbrainz-log.lock"));
    lock->setStaleLockTime(0); // Another live TuneScape must not lose its lock based on age.
    if (!lock->tryLock()) {
        qWarning() << "Cannot lock MusicBrainz diagnostic log:" << appData.filePath("logs");
        return false;
    }
    m_lock = std::move(lock);
    m_file.setFileName(appData.filePath(QStringLiteral("logs/") + QLatin1String(FileName)));
    if (!open() || (m_file.size() > MaxFileSize && !rotate())) {
        fail("open/rotate");
        return false;
    }
    m_session = QUuid::createUuid().toString(QUuid::WithoutBraces);
    write(QStringLiteral("application"), 0, {{"phase", "enabled"}});
    return isEnabled();
}

bool MetadataDebugLog::open()
{
    return rotating_log::open(m_file);
}

bool MetadataDebugLog::rotate()
{
    return rotating_log::rotate(m_file);
}

void MetadataDebugLog::fail(const char *operation)
{
    qWarning() << "MusicBrainz diagnostic logging stopped:" << operation << m_file.fileName();
    m_file.close();
    m_lock.reset();
}

void MetadataDebugLog::write(const QString &source, quint64 track, const QJsonObject &fields)
{
    if (!isEnabled())
        return;
    auto event = safeFields(fields);
    event.insert("utc", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    event.insert("session", m_session);
    event.insert("source", source);
    if (track)
        event.insert("track", QString::number(track));
    const auto line = QJsonDocument(event).toJson(QJsonDocument::Compact) + '\n';
    if (line.size() > MaxFileSize)
        return;
    if (m_file.size() > MaxFileSize - line.size() && !rotate()) {
        fail("rotate");
        return;
    }
    if (m_file.write(line) != line.size() || !m_file.flush())
        fail("write");
}
