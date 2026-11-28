#ifndef JSONREQUESTQUEUE_H
#define JSONREQUESTQUEUE_H

#include "include/NetworkErrorLog.h"
#include <QCache>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QPointer>
#include <QQueue>
#include <QTimer>
#include <functional>

namespace music_data {
// Bounded JSON transport. One instance serves all requests to MusicBrainz.
class JsonRequestQueue : public QObject
{
    Q_OBJECT
public:
    struct Result { QJsonObject data; QString error; int status = 0; int networkError = 0; };
    struct RetryPolicy {
        int maxAttempts = 1;
        int operationBudgetMs = 120000;
        int serverBackoffMs = 30000;
        int retryDelayMs = 1000;
        static RetryPolicy musicBrainz() { return {3, 120000, 30000, 1000}; }
    };
    using Completion = std::function<void(quint64, const Result &)>;
    explicit JsonRequestQueue(int spacingMs, int timeoutMs, QObject *parent = nullptr);
    JsonRequestQueue(int spacingMs, int timeoutMs, RetryPolicy policy, NetworkErrorLog::Component component,
                     QObject *parent = nullptr, QString backoffFile = {});
    ~JsonRequestQueue() override;
    void request(const QUrl &url, QObject *receiver, quint64 token, Completion completion);
    void cancel();
    qint64 backoffRemainingMs() const;
    int operationBudgetMs() const { return m_policy.operationBudgetMs; }
    static QUrl withQuery(QUrl url, const QList<QPair<QString, QString>> &items);

signals:
    // Opt-in observation only; raw bytes are not retained in the cache or logged by default.
    void diagnostic(quint64 token, const QJsonObject &event, const QByteArray &body);
    void retryScheduled(quint64 token, qint64 delayWithAttemptMs);

private:
    struct Subscriber {
        QPointer<QObject> receiver;
        quint64 token;
        Completion completion;
        QMetaObject::Connection destroyed;
    };
    struct Job {
        QList<Subscriber> subscribers;
        quint64 operation = 0;
        qint64 deadline = 0;
        qint64 readyAt = 0;
        int attempts = 0;
        Result lastError;
        QUrl wireUrl;
        QList<QUrl> redirects;
        bool hadRetry = false;
    };
    struct Cached { Result result; qint64 expires; };
    void pump();
    void prune(const QUrl &url);
    void abortReply();
    static void detach(const Job &job);
    void complete(const Job &job, quint64 epoch, const Result &result);
    void waitUntil(qint64 time);
    qint64 savedBackoffRemainingMs() const;
    void saveBackoff(qint64 delayMs);
    QNetworkAccessManager m_network;
    QTimer m_timer;
    QElapsedTimer m_clock;
    QCache<QUrl, Cached> m_cache{2 * 1024 * 1024};
    QHash<QUrl, Job> m_jobs;
    QQueue<QUrl> m_waiting;
    QPointer<QNetworkReply> m_reply;
    QUrl m_activeUrl;
    QByteArray m_bytes;
    quint64 m_epoch = 0;
    quint64 m_nextOperation = 0;
    qint64 m_lastStart = -1000;
    qint64 m_blockedUntil = 0;
    int m_spacing;
    int m_timeout;
    RetryPolicy m_policy;
    NetworkErrorLog::Component m_component;
    QString m_backoffFile;
    bool m_needsRecovery = false;
};
}
#endif
