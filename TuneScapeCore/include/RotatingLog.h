#ifndef ROTATINGLOG_H
#define ROTATINGLOG_H

#include <QFile>

namespace rotating_log {
inline bool open(QFile &file)
{
    return file.open(QIODevice::WriteOnly | QIODevice::Append,
                     QFileDevice::ReadOwner | QFileDevice::WriteOwner);
}

// The caller holds the interprocess lock while writing and rotating.
inline bool rotate(QFile &file)
{
    file.close();
    const auto current = file.fileName();
    const auto previous = current + QStringLiteral(".1");
    const auto oldest = current + QStringLiteral(".2");
    if ((QFile::exists(oldest) && !QFile::remove(oldest))
        || (QFile::exists(previous) && !QFile::rename(previous, oldest)))
        return false;
    return QFile::rename(current, previous) && open(file);
}
}
#endif
