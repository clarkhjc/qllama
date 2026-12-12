#include "chat/ImageScaling.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QImageWriter>
#include <QSaveFile>
#include <QStandardPaths>

namespace {

constexpr int kCacheLimit = 256;

void pruneCache(const QDir & dir) {
    const QFileInfoList files =
        dir.entryInfoList({QStringLiteral("*.png")}, QDir::Files, QDir::Time);
    for (int i = kCacheLimit; i < files.size(); ++i) {
        QFile::remove(files[i].absoluteFilePath());
    }
}

} // namespace

namespace ImageScaling {

QString scaledPath(const QString & path, int maxSide, const QString & cacheDir) {
    if (path.isEmpty() || maxSide <= 0) {
        return path;
    }
    const QFileInfo info(path);
    if (!info.exists() || !info.isFile()) {
        return path;
    }

    QImageReader reader(path);
    reader.setAutoTransform(true); // Apply EXIF orientation before mtmd sees the image
    const QSize sourceSize = reader.size();
    if (sourceSize.isValid() && qMax(sourceSize.width(), sourceSize.height()) <= maxSide) {
        return path;
    }

    QString targetDir = cacheDir;
    if (targetDir.isEmpty()) {
        const QString cacheRoot = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
        if (cacheRoot.isEmpty()) {
            return path;
        }
        targetDir = cacheRoot + QStringLiteral("/scaled-images");
    }
    QDir dir(targetDir);
    if (!dir.exists() && !QDir().mkpath(targetDir)) {
        return path;
    }

    // Cache key: absolute path + size + mtime + target size. Reusing the cache keeps
    // historical images cheap to re-process on every turn.
    const QByteArray key = QCryptographicHash::hash(
        (info.absoluteFilePath() + QLatin1Char('|') + QString::number(info.size())
         + QLatin1Char('|') + QString::number(info.lastModified().toMSecsSinceEpoch())
         + QLatin1Char('|') + QString::number(maxSide)).toUtf8(),
        QCryptographicHash::Sha1).toHex().left(20);
    const QString cached = dir.filePath(QString::fromLatin1(key) + QStringLiteral(".png"));
    if (QFileInfo::exists(cached)) {
        return cached;
    }

    if (sourceSize.isValid()) {
        reader.setScaledSize(sourceSize.scaled(maxSide, maxSide, Qt::KeepAspectRatio));
    }
    QImage image = reader.read();
    if (image.isNull()) {
        return path;
    }
    if (qMax(image.width(), image.height()) > maxSide) {
        image = image.scaled(maxSide, maxSide, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        if (image.isNull()) {
            return path;
        }
    }

    QSaveFile out(cached);
    if (!out.open(QIODevice::WriteOnly)) {
        return path;
    }
    QImageWriter writer(&out, "png"); // Lossless: avoid a second JPEG generation
    if (!writer.write(image) || !out.commit()) {
        return path;
    }
    pruneCache(dir);
    return cached;
}

} // namespace ImageScaling
