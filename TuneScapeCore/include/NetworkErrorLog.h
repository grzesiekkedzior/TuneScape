#ifndef NETWORKERRORLOG_H
#define NETWORKERRORLOG_H

#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QMutex>
#include <QObject>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>

class QNetworkReply;

class NetworkErrorLog final : public QObject
{
public:
    enum class Component { JsonRequestQueue, MusicBrainzClient, CoverArtClient, RadioBrowserApi, IconLoader,
                           StreamReader, StreamRecorder, PlaybackController, MediaPlayer, UpdateChecker };
    enum class Kind { Failure, Timeout, InvalidResponse, DnsFailure, Interrupted, RetryScheduled,
                      RetryFinished, RetryExhausted, RetryRecovered, Recovered, Deadline, MediaFailure, RateLimited };
    enum class Detail { None, Html, UnsupportedImage, InvalidImage, InvalidDimensions, ImageDownloadLimit };
    struct Event {
        Component component = Component::JsonRequestQueue;
        Kind kind = Kind::Failure;
        QUrl url;
        quint64 operation = 0;
        quint64 session = 0;
        int status = 0;
        int networkError = -1;
        int mediaError = -1;
        int attempt = 0;
        int maxAttempts = 0;
        qint64 elapsedMs = -1;
        qint64 backoffMs = -1;
        bool http2 = false;
        QString contentType;
        qint64 responseBytes = -1;
        qint64 retryAfterMs = -1;
        Detail detail = Detail::None;
    };
    static constexpr qint64 MaxFileSize = 1'000'000;
    explicit NetworkErrorLog(int windowMs = 30000);
    ~NetworkErrorLog() override;
    static NetworkErrorLog &instance();
    void initialize(const QString &appLocalData);
    void record(const Event &event);
    // From a live reply, before it is aborted or disposed of. No raw strings are persisted.
    static Event fromReply(Component component, const QNetworkReply &reply);
    static bool notable(const Event &event);
    void flush();
    void shutdown();

private:
    struct Bucket { qint64 until; int repeats; QJsonObject summary; };
    void summarize(qint64 now);
    void scheduleSummary();
    void enqueue(QJsonObject event);
    void drain();
    QMutex m_mutex;
    QElapsedTimer m_clock;
    QTimer m_timer;
    QThreadPool m_pool;
    QHash<QString, Bucket> m_buckets;
    QList<QByteArray> m_pending;
    QString m_directory;
    QString m_session;
    const int m_windowMs;
    int m_dropped = 0;
    bool m_draining = false;
    bool m_summaryScheduled = false;
    bool m_accepting = false;
};
#endif
