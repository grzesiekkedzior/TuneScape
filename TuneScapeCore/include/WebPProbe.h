#ifndef WEBPPROBE_H
#define WEBPPROBE_H

#include <QBuffer>
#include <QImageReader>

namespace webp_probe {
// Original 16x16 blue tile with a yellow square, encoded losslessly for TuneScape.
inline QByteArray sample()
{
    return QByteArray::fromBase64(QByteArrayLiteral(
        "UklGRjAAAABXRUJQVlA4TCMAAAAvD8ADAA/wROaP/E/3/McSyKRtJNS/yznoVWYhov8TYLLHBAA="));
}

inline bool canDecode()
{
    if (!QImageReader::supportedImageFormats().contains("webp"))
        return false;
    QBuffer input;
    input.setData(sample());
    if (!input.open(QIODevice::ReadOnly))
        return false;
    QImageReader reader(&input);
    reader.setDecideFormatFromContent(true);
    if (reader.format() != "webp")
        return false;
    const auto image = reader.read();
    return image.size() == QSize(16, 16) && image.pixel(0, 0) != image.pixel(8, 8);
}
}
#endif
