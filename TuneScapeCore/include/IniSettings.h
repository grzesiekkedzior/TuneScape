#ifndef INISETTINGS_H
#define INISETTINGS_H

#include <QFile>

namespace ini_settings {

// QSettings caches parsed sections across instances; a later writer may not
// see a FormatError already raised in an earlier reader. Check for incomplete
// section headers before modifying the file, and let QSettings parse the rest.
inline bool canUpdate(const QString &path)
{
    QFile input(path);
    if (!input.exists())
        return true;
    if (!input.open(QIODevice::ReadOnly))
        return false;
    while (!input.atEnd()) {
        const auto line = input.readLine().trimmed();
        if (line.startsWith('[') && !line.contains(']'))
            return false;
    }
    return input.error() == QFileDevice::NoError;
}

}
#endif
