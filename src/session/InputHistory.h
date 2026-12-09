#pragma once

// Recall list for sent prompts: kept oldest -> newest and browsed with Up/Down in the input box.
// Session loading (legacy migration) and the chat window share these rules so both enforce the
// same trimming, adjacent deduplication and size cap.

#include <QString>
#include <QStringList>

namespace InputHistory {

// Only the newest prompts are kept; older entries are dropped from the front.
inline constexpr int kMaxEntries = 100;

// Trim the prompt, ignore empty input and adjacent duplicates, and keep the list bounded.
inline void append(QStringList & history, const QString & text) {
    const QString entry = text.trimmed();
    if (entry.isEmpty() || (!history.isEmpty() && history.last() == entry)) {
        return;
    }
    history.append(entry);
    if (history.size() > kMaxEntries) {
        history.remove(0, history.size() - kMaxEntries);
    }
}

} // namespace InputHistory
