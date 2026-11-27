#include "include/music_data/services/AlbumChoiceStore.h"
#include "include/music_data/clients/MusicBrainzClient.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QStandardPaths>
#include <QLockFile>
#include <QUuid>
using namespace music_data;
namespace {
bool load(const QString &path, QJsonObject &choices, QString &error)
{
    QFile file(path);
    if (!file.exists()) return true;
    if (!file.open(QIODevice::ReadOnly)) { error = file.errorString(); return false; }
    if (file.size() > 256 * 1024) { error = QObject::tr("Album choice file is too large"); return false; }
    QJsonParseError parse;
    const auto bytes=file.readAll();
    if(file.error()!=QFile::NoError){error=file.errorString();return false;}
    const auto document = QJsonDocument::fromJson(bytes, &parse);
    const auto root = document.object();
    if (parse.error != QJsonParseError::NoError || !document.isObject() || root["version"].toInt() != 1 || !root["choices"].isObject()) {
        error = QObject::tr("Invalid album choice file; existing data was preserved"); return false;
    }
    choices = root["choices"].toObject();
    return true;
}
}
AlbumChoiceStore::AlbumChoiceStore(QString path)
    : m_path(path.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/album-choices.json" : std::move(path)) {}
QString AlbumChoiceStore::key(const QueryData &query)
{
    // Keep the full version suffix: a choice for studio must not become a choice for Live/Remix.
    const auto normalized = MusicBrainzClient::comparableText(query.artist) + QChar(0x1f) + MusicBrainzClient::comparableText(query.title);
    return QString::fromLatin1(QCryptographicHash::hash(normalized.toUtf8(), QCryptographicHash::Sha256).toHex());
}
QString AlbumChoiceStore::choice(const QueryData &query, QString *error) const
{
    if(error)error->clear();
    QJsonObject choices; QString failure;
    if (!load(m_path, choices, failure)) { if (error) *error = failure; return {}; }
    const auto id = choices[key(query)].toString();
    if (QUuid(id).isNull()) return {};
    return QUuid(id).toString(QUuid::WithoutBraces);
}
QString AlbumChoiceStore::setChoice(const QueryData &query, const QString &releaseGroupId)
{
    if (!releaseGroupId.isEmpty() && QUuid(releaseGroupId).isNull()) return QObject::tr("Invalid album identifier");
    if (!QDir().mkpath(QFileInfo(m_path).absolutePath())) return QObject::tr("Cannot create album choice directory");
    QLockFile lock(m_path+".lock");
    if(!lock.tryLock(0))return QObject::tr("Album choices are being updated; try again.");
    QJsonObject choices; QString error;
    if (!load(m_path, choices, error)) return error;
    if (releaseGroupId.isEmpty()) choices.remove(key(query));
    else choices[key(query)] = QUuid(releaseGroupId).toString(QUuid::WithoutBraces);
    if (choices.size() > 1000) return QObject::tr("Album choice limit reached");
    const auto bytes = QJsonDocument(QJsonObject{{"version",1},{"choices",choices}}).toJson(QJsonDocument::Compact);
    QSaveFile file(m_path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly)) return file.errorString();
    if (file.write(bytes) != bytes.size()) { error = file.errorString(); file.cancelWriting(); return error; }
    if (!file.commit()) return file.errorString();
    return {};
}
