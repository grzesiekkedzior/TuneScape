#ifndef UPDATECHECKER_H
#define UPDATECHECKER_H

#include "AppConfig.h"
#include <QElapsedTimer>
#include <QTimer>
#include <QUrl>
#include <QVersionNumber>
#include <functional>

class QNetworkAccessManager;
class QNetworkReply;

class UpdateChecker final : public QObject
{
    Q_OBJECT
public:
    enum class Status { Current, Available, Ignored, InvalidResponse, Unavailable, RateLimited };
    struct Result {
        Status status = Status::Unavailable;
        QString version;
        QUrl releaseNotes;
    };

    explicit UpdateChecker(AppConfig &config, QObject *parent = nullptr);
    ~UpdateChecker() override;

    // C++ fixture injection only: the production constructor pins the official HTTPS endpoint.
    struct TestInput {
        QUrl loopback;
        QString installedVersion;
        std::function<QDateTime()> utc;
        std::function<qint64()> monotonicMs;
        int startupDelayMs = 0;
        int timeoutMs = 10000;
    };
    UpdateChecker(AppConfig &config, TestInput input, QObject *parent = nullptr);

    static Result evaluate(const QString &installed, const QByteArray &body);
    static QUrl downloadUrl();
    QString installedVersion() const { return m_installed; }
    bool automaticEnabled() const { return m_prefs.automatic; }
    bool shouldNotify(const Result &result) const;
    bool setAutomaticEnabled(bool enabled);
    bool skipVersion(const QString &version);
    void startAutomatic();
    void checkManually();
    void shutdown();

signals:
    void completed(const UpdateChecker::Result &result, bool manual);

private slots:
    void checkAutomatic();

private:
    UpdateChecker(AppConfig &config, TestInput input, bool fixture, QObject *parent);
    QDateTime utcNow() const;
    qint64 monotonicMs() const;
    qint64 rateLimitRemaining(qint64 now) const;
    qint64 checkDelay(qint64 now) const;
    void schedule();
    void begin(bool manual);
    void drain();
    bool consumeAvailable();
    qint64 honorRateLimit(const QNetworkReply &reply, int status);
    void finish(bool timedOut = false);
    void closeRequest();

    AppConfig &m_config;
    AppConfig::UpdatePreferences m_prefs;
    QUrl m_endpoint;
    QString m_installed;
    std::function<QDateTime()> m_utc;
    std::function<qint64()> m_monotonic;
    const bool m_fixture;
    const int m_startupDelayMs;
    const int m_timeoutMs;
    QElapsedTimer m_clock;
    QTimer m_scheduler;
    QTimer m_timeout;
    QNetworkAccessManager *m_manager = nullptr;
    QNetworkReply *m_reply = nullptr;
    QByteArray m_body;
    qint64 m_firstCheck = 0;
    qint64 m_autoDue = -1;
    qint64 m_manualAgain = 0;
    qint64 m_rateLimitDue = 0;
    qint64 m_startedAt = 0;
    qint64 m_received = 0;
    bool m_automaticStarted = false;
    bool m_manual = false;
    bool m_tooLarge = false;
    bool m_stopped = false;
};

Q_DECLARE_METATYPE(UpdateChecker::Result)

#endif
