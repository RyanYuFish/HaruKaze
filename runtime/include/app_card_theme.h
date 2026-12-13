#pragma once

#include <QtCore/qbytearray.h>
#include <QtCore/qcryptographichash.h>
#include <QtCore/qjsonarray.h>
#include <QtCore/qjsonobject.h>
#include <QtGui/qimage.h>

namespace AppCardTheme {
const char kField[] = "User-defined Theme";
const char kImageEntry[] = "res/card.png";
enum { Width = 388, Height = 456, MaxBytes = 2 * 1024 * 1024 };

struct Asset {
    int size = 0;
    QByteArray sha256;
    bool enabled() const { return size > 0; }
};

inline Asset fromManifest(const QJsonObject &manifest)
{
    Asset asset;
    const QJsonValue flag = manifest.value(QLatin1String(kField));
    if (manifest.value(QLatin1String("kind")).toString() != QLatin1String("process") ||
        !flag.isDouble() || flag.toDouble() != 1.0)
        return asset;
    const QJsonArray files = manifest.value(QLatin1String("files")).toArray();
    for (int i = 0; i < files.size(); ++i) {
        const QJsonObject file = files.at(i).toObject();
        if (file.value(QLatin1String("path")).toString() != QLatin1String(kImageEntry))
            continue;
        if (asset.enabled()) return Asset(); // Ambiguous duplicate declaration.
        const int size = file.value(QLatin1String("size")).toInt();
        if (size <= 0 || size > MaxBytes) return Asset();
        asset.sha256 = file.value(QLatin1String("sha256")).toString().toLatin1().toLower();
        if (asset.sha256.size() != 64 || QByteArray::fromHex(asset.sha256).toHex() != asset.sha256)
            return Asset();
        asset.size = size;
    }
    return asset;
}

inline QImage decode(const QByteArray &data, const Asset &asset)
{
    const unsigned char header[] = {
        137, 'P', 'N', 'G', 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R',
        0, 0, Width >> 8, Width & 255, 0, 0, Height >> 8, Height & 255
    };
    if (!asset.enabled() || data.size() != asset.size ||
        !data.startsWith(QByteArray::fromRawData(reinterpret_cast<const char *>(header), sizeof(header))) ||
        QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex() != asset.sha256)
        return QImage();
    const QImage image = QImage::fromData(data, "PNG");
    return image.width() == Width && image.height() == Height ? image : QImage();
}
}
