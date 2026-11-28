#ifndef METADATADEBUGLOG_H
#define METADATADEBUGLOG_H

#include <QFile>
#include <QJsonObject>
#include <QLockFile>
#include <QStringList>
#include <memory>

namespace music_data {

// Used by the metadata pipeline on the application thread. A disabled instance
// does not create directories or files.
class MetadataDebugLog
{
public:
    static constexpr qint64 MaxFileSize = 5'000'000;
    static MetadataDebugLog &instance();
    bool enableFromArguments(const QStringList &arguments, const QString &appLocalDataPath);
    bool isEnabled() const { return m_file.isOpen(); }
    void write(const QString &source, quint64 track, const QJsonObject &fields);

private:
    bool rotate();
    bool open();
    void fail(const char *operation);

    std::unique_ptr<QLockFile> m_lock;
    QFile m_file;
    QString m_session;
};

} // namespace music_data

#endif
