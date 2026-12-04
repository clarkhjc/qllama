#pragma once

// Session data structure: a session = message history + context summary.
// Persistence format is documented in SessionStore.cpp (one JSON file per session).

#include "chat/LlamaChat.h"

#include <QDateTime>
#include <QString>
#include <QVector>

// Session metadata (shown in the session list + persisted in index.json)
struct SessionMeta {
    QString   id;        // UUID (no braces)
    QString   title;     // Empty = default "New Chat"
    QDateTime createdAt;
    QDateTime updatedAt; // Time of the last content change; the list sorts by it descending
};

struct Session {
    SessionMeta          meta;
    bool                 titleManual = false; // Once the user renames it, no automatic titles are generated
    QString              contextSummary;      // Summary of compressed history
    QVector<ChatMessage> messages;
};
