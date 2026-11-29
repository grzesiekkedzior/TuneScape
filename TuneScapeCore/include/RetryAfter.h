#ifndef RETRYAFTER_H
#define RETRYAFTER_H

#include <QByteArray>
#include <QDateTime>
#include <algorithm>
#include <limits>

namespace retry_after {
// Saturate so a server-supplied value cannot overflow elapsed time arithmetic.
inline qint64 delayMs(QByteArray value, const QDateTime &reference = QDateTime::currentDateTimeUtc())
{
    constexpr qint64 maxDelay = std::numeric_limits<qint64>::max() / 4;
    value = value.trimmed();
    bool numeric = false;
    const auto seconds = value.toLongLong(&numeric);
    if (numeric)
        return qBound(qint64(0), seconds, maxDelay / 1000) * 1000;
    if (!value.isEmpty() && std::all_of(value.cbegin(), value.cend(), [](char c) { return c >= '0' && c <= '9'; }))
        return maxDelay;
    auto date = QString::fromLatin1(value);
    if (date.endsWith(" GMT", Qt::CaseInsensitive)) {
        date.chop(4);
        date += " +0000";
    }
    const auto target = QDateTime::fromString(date, Qt::RFC2822Date);
    return target.isValid() ? qBound(qint64(0), reference.msecsTo(target), maxDelay) : -1;
}
}
#endif
