#ifndef APPVERSION_H
#define APPVERSION_H

#include <QString>

namespace AppVersion {
inline QString number() { return QStringLiteral(TUNESCAPE_VERSION); }
inline QString userAgent() { return QStringLiteral("TuneScape/" TUNESCAPE_VERSION); }
}

#endif
