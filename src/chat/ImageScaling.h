#pragma once

#include <QString>

// Context-saving preprocessing for multimodal inputs.
namespace ImageScaling {

// Downscale an image so its long edge is at most `maxSide` pixels, writing a cached PNG
// into `cacheDir` (empty = the application's cache directory). Returns the cached path,
// or the original path when the image is already small enough or cannot be processed.
QString scaledPath(const QString & path, int maxSide, const QString & cacheDir = QString());

} // namespace ImageScaling
