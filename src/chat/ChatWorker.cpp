#include "chat/ChatWorker.h"
#include "chat/ImageHistory.h"
#include "chat/ImageScaling.h"

#include <algorithm>
#include <exception>

namespace {

// Images are downscaled before mtmd loads them. This reduces both the vision encode cost
// and (for dynamic-resolution projectors) the number of image tokens in the context.
constexpr int kImageMaxSide = 1280;

void prepareImages(std::vector<ChatMessage> & messages, const ChatOptions & opts, bool hasVision) {
    // Older images become text so they no longer occupy the vision context. The first
    // such turn still triggers a full KV recompute because the previous KV holds media.
    ImageHistory::demoteOlderImages(messages, opts.history_image_turns);
    if (!hasVision) {
        return;
    }
    for (ChatMessage & message : messages) {
        for (std::string & path : message.imagePaths) {
            path = ImageScaling::scaledPath(QString::fromStdString(path), kImageMaxSide)
                       .toStdString();
        }
    }
}

// Check whether the byte sequence is complete UTF-8 (no truncated multi-byte sequence at the end)
bool isCompleteUtf8(const std::string & s) {
    if (s.empty()) {
        return true;
    }
    size_t i = s.size();
    size_t cont = 0;
    while (i > 0 && (static_cast<unsigned char>(s[i - 1]) & 0xC0) == 0x80) {
        cont++;
        i--;
    }
    if (i == 0) {
        return true; // All continuation bytes; treat as complete to avoid a deadlock
    }
    unsigned char lead = static_cast<unsigned char>(s[i - 1]);
    size_t expected = 0;
    if ((lead & 0x80) == 0x00) {
        expected = 1;
    } else if ((lead & 0xE0) == 0xC0) {
        expected = 2;
    } else if ((lead & 0xF0) == 0xE0) {
        expected = 3;
    } else if ((lead & 0xF8) == 0xF0) {
        expected = 4;
    } else {
        return true; // Invalid lead byte; treat as complete
    }
    return (cont + 1) >= expected;
}
} // namespace

ChatWorker::ChatWorker(QObject * parent) : QObject(parent) {}

void ChatWorker::loadModel(const QString & path, const ChatOptions & opts) {
    try {
        std::string err;
        if (!m_chat.load(path.toStdString(), opts, err, &m_stop)) {
            // Closing the window or clicking stop sets the flag; treat loading as cancelled without an error box
            if (m_stop.load(std::memory_order_relaxed)) {
                emit modelLoadCancelled();
            } else {
                emit modelLoadFailed(QString::fromUtf8(err.c_str()));
            }
            return;
        }
        emit modelLoaded(QString::fromUtf8(m_chat.modelDesc().c_str()), m_chat.hasVision());
        emit contextUpdated(0, (int) m_chat.contextCapacity());
    } catch (const std::exception & e) {
        // llama.cpp C++ helper APIs such as chat templates may throw; convert them into a failure signal
        emit modelLoadFailed(QString::fromUtf8(e.what()));
    } catch (...) {
        emit modelLoadFailed(QStringLiteral("模型加载时发生未知异常"));
    }
}

void ChatWorker::unloadModel() {
    m_chat.unload();
    emit contextUpdated(0, 0);
    emit modelUnloaded();
}

void ChatWorker::generate(const QVector<ChatMessage> & history, const ChatOptions & opts) {
    // The UI clears the stop flag before a request is queued. If it is already set here, the request has not executed
    // but the user clicked stop (or closed the window): finish with a normal empty reply and do not start decoding.
    if (m_stop.load(std::memory_order_relaxed)) {
        emit generationFinished(QString(), ChatResult{});
        return;
    }

    std::vector<ChatMessage> msgs;
    msgs.reserve((size_t) history.size());
    for (const ChatMessage & m : history) {
        msgs.push_back(m);
    }
    prepareImages(msgs, opts, m_chat.hasVision());

    std::string fullText;
    std::string pending; // Buffer for incomplete UTF-8 sequences to avoid replacement characters in streaming display
    ChatResult result;
    std::string err;

    try {
        const bool ok = m_chat.chat(msgs, opts,
            [this, &fullText, &pending](const std::string & piece) {
                fullText += piece;
                pending += piece;
                if (isCompleteUtf8(pending)) {
                    emit tokenReady(QString::fromUtf8(pending.data(), (int) pending.size()));
                    pending.clear();
                }
            },
            m_stop, result, err,
            [this](size_t used, size_t capacity) {
                emit contextUpdated((int) used, (int) capacity);
            });

        if (ok) {
            emit generationFinished(QString::fromUtf8(fullText.data(), (int) fullText.size()), result);
        } else if (m_stop.load(std::memory_order_relaxed)) {
            // User-initiated stop (may occur when aborted during prompt decoding/image encoding):
            // treat it as normal completion; render the generated text as usual and show no error
            emit generationFinished(QString::fromUtf8(fullText.data(), (int) fullText.size()), result);
        } else {
            emit generationFailed(QString::fromUtf8(err.c_str()));
        }
    } catch (const std::exception & e) {
        emit generationFailed(QString::fromUtf8(e.what()));
    } catch (...) {
        emit generationFailed(QStringLiteral("生成时发生未知异常"));
    }
}

void ChatWorker::compressContext(const QVector<ChatMessage> & history, const ChatOptions & opts) {
    if (m_stop.load(std::memory_order_relaxed)) {
        emit compressionCancelled();
        return;
    }
    // Assemble a plain-text transcript; truncate when too long so the summary request itself fits in the context
    QString transcript;
    const int maxChars = std::max<int>(400, (int) opts.n_ctx / 2);
    for (const ChatMessage & m : history) {
        const char * role = m.role == "user" ? "用户：" : m.role == "assistant" ? "助手：" : "系统：";
        // Image placeholder markers are not summarizable text: passing them into the summary request as-is would make
        // <__media__> appear in the prompt without corresponding image paths, triggering a multimodal count validation failure
        QString content = QString::fromUtf8(m.content.c_str());
        content.remove(QStringLiteral("<__media__>"));
        transcript += QString::fromUtf8(role);
        transcript += content;
        transcript += "\n\n";
        if (transcript.size() >= maxChars) {
            break;
        }
    }
    if (transcript.size() > maxChars) {
        transcript = transcript.right(maxChars); // Keep the most recent content (character-based truncation to avoid splitting UTF-8)
    }

    std::vector<ChatMessage> msgs = {
        {"system",
         "你是一个严谨的对话摘要器。只依据用户提供的对话记录写摘要，禁止编造、扩写或续写新内容。"
         "输出 3-5 条要点，每条一行，总长不超过 200 字；"
         "直接陈述事实与结论，不要使用“用户问/助手答”的问答形式；"
         "使用对话的主要语言输出。"},
        {"user", ("对话记录：\n" + transcript + "\n\n请写出摘要要点：").toStdString()},
    };

    ChatOptions sumOpts = opts;
    sumOpts.n_predict        = 260;
    sumOpts.temperature      = 0.2f;
    sumOpts.top_k            = 20;
    sumOpts.top_p            = 0.90f;
    sumOpts.enable_thinking  = false;
    sumOpts.auto_trim        = true;

    std::string summary;
    std::string err;
    ChatResult result;
    // Compression also responds to stop/quit: closing the window can abort summary decoding (mutually exclusive with generation)
    try {
        const bool ok = m_chat.chat(msgs, sumOpts,
            [&summary](const std::string & piece) { summary += piece; },
            m_stop, result, err, {});

        // Distinguish the cases:
        // - result.stopped: the generation loop ended early due to user stop and the summary is incomplete, so it must be discarded;
        // - ok is true and stopped is false: the summary was generated completely and should be saved even if the stop flag is set at this moment,
        //   otherwise a summary that just finished generating while the callback has not been emitted would be misjudged as cancelled.
        // - !ok and stopped: prompt/image decoding was aborted, which is likewise treated as cancellation.
        const bool cancelled = result.stopped
                               || (!ok && m_stop.load(std::memory_order_relaxed));
        if (cancelled) {
            emit contextUpdated(0, (int) m_chat.contextCapacity());
            emit compressionCancelled();
            return;
        }
        if (!ok || summary.empty()) {
            emit compressionFailed(QString::fromUtf8(err.empty() ? "摘要生成为空" : err.c_str()));
            return;
        }
    } catch (const std::exception & e) {
        if (m_stop.load(std::memory_order_relaxed)) {
            emit contextUpdated(0, (int) m_chat.contextCapacity());
            emit compressionCancelled();
        } else {
            emit compressionFailed(QString::fromUtf8(e.what()));
        }
        return;
    } catch (...) {
        if (m_stop.load(std::memory_order_relaxed)) {
            emit contextUpdated(0, (int) m_chat.contextCapacity());
            emit compressionCancelled();
        } else {
            emit compressionFailed(QStringLiteral("摘要生成时发生未知异常"));
        }
        return;
    }
    // After compression the KV holds the summary conversation; the next regular conversation automatically recomputes in full
    emit contextUpdated(0, (int) m_chat.contextCapacity());
    // Defensive: the model may echo image markers from the input, so the summary body must not carry them either
    QString summaryText = QString::fromUtf8(summary.data(), (int) summary.size());
    summaryText.remove(QStringLiteral("<__media__>"));
    emit compressionFinished(summaryText);
}

void ChatWorker::stopGeneration() {
    m_stop.store(true, std::memory_order_relaxed);
}

void ChatWorker::resetStop() {
    m_stop.store(false, std::memory_order_relaxed);
}
