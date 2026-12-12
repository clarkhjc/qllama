#include "chat/ImageHistory.h"

#include <algorithm>
#include <filesystem>

namespace {

std::string imageName(const std::string & path) {
    std::error_code ec;
    const std::string name = std::filesystem::path(path).filename().string();
    return name.empty() ? std::string("image") : name;
}

} // namespace

namespace ImageHistory {

void demoteOlderImages(std::vector<ChatMessage> & messages, int keepTurns) {
    const int keep = std::max(1, keepTurns);

    std::vector<size_t> userMessages;
    userMessages.reserve(messages.size());
    for (size_t i = 0; i < messages.size(); ++i) {
        if (messages[i].role == "user") {
            userMessages.push_back(i);
        }
    }
    if (userMessages.size() <= (size_t) keep) {
        return;
    }

    const std::string marker = mtmd_default_marker();
    const size_t demoteCount = userMessages.size() - (size_t) keep;
    for (size_t i = 0; i < demoteCount; ++i) {
        ChatMessage & message = messages[userMessages[i]];
        if (message.imagePaths.empty() && message.content.find(marker) == std::string::npos) {
            continue;
        }

        std::string content = std::move(message.content);
        std::string missingMarkers; // Paths without a matching marker are prepended in order
        for (const std::string & path : message.imagePaths) {
            const std::string placeholder =
                "[历史图片：" + imageName(path) + "（视觉内容已省略）]";
            const size_t pos = content.find(marker);
            if (pos == std::string::npos) {
                missingMarkers += placeholder;
            } else {
                content.replace(pos, marker.size(), placeholder);
            }
        }
        // Malformed history may contain more markers than image paths; drop the extras too.
        size_t pos = 0;
        while ((pos = content.find(marker, pos)) != std::string::npos) {
            const std::string placeholder = "[历史图片（视觉内容已省略）]";
            content.replace(pos, marker.size(), placeholder);
            pos += placeholder.size();
        }
        message.content = missingMarkers + content;
        message.imagePaths.clear();
    }
}

} // namespace ImageHistory
