#ifndef ALBUMCHOICESTORE_H
#define ALBUMCHOICESTORE_H
#include "include/music_data/models/QueryData.h"
#include <QString>
namespace music_data {
class AlbumChoiceStore
{
public:
    explicit AlbumChoiceStore(QString path = {});
    QString choice(const QueryData &query, QString *error = nullptr) const;
    QString setChoice(const QueryData &query, const QString &releaseGroupId);
    static QString key(const QueryData &query);
private:
    QString m_path;
};
}
#endif
