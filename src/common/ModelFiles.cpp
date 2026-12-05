#include "common/ModelFiles.h"

#include <QDir>
#include <QFileInfo>

#include <algorithm>

QString findMmprojForModel(const QString & modelPath) {
    if (modelPath.trimmed().isEmpty()) {
        return {};
    }

    const QFileInfo modelInfo(modelPath);
    const QDir dir = modelInfo.absoluteDir();
    const QString modelName = modelInfo.completeBaseName();

    QString best;
    int bestScore = -1;
    const QStringList entries = dir.entryList({"*.gguf"}, QDir::Files, QDir::Name);
    for (const QString & name : entries) {
        if (!name.contains("mmproj", Qt::CaseInsensitive)) {
            continue;
        }
        const QString candidate = dir.filePath(name);
        // Selecting a projector as the main model must not make it its own projector.
        if (QFileInfo(candidate).canonicalFilePath() == modelInfo.canonicalFilePath()) {
            continue;
        }

        const QString candidateName = QFileInfo(name).completeBaseName();
        int score = 0;
        const int max = std::min(modelName.size(), candidateName.size());
        while (score < max
               && modelName.at(score).toCaseFolded() == candidateName.at(score).toCaseFolded()) {
            ++score;
        }
        if (score > bestScore) {
            bestScore = score;
            best = candidate;
        }
    }
    return best;
}
