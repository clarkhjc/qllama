#pragma once

#include "chat/LlamaChat.h"

#include <vector>

// Context-saving transformations for multimodal history.
namespace ImageHistory {

// Replace images in user messages older than the newest `keepTurns` user messages with
// textual placeholders. The newest message keeps its images so the current question can
// still be answered; `keepTurns` is clamped to at least 1.
void demoteOlderImages(std::vector<ChatMessage> & messages, int keepTurns);

} // namespace ImageHistory
