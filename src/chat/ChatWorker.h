#pragma once

#include "chat/LlamaChat.h"

#include <QObject>
#include <QString>
#include <QVector>
#include <atomic>

// Metatype registration declarations for cross-thread signal/slot connections (QueuedConnection)
Q_DECLARE_METATYPE(ChatOptions)
Q_DECLARE_METATYPE(ChatMessage)
Q_DECLARE_METATYPE(ChatResult)
Q_DECLARE_METATYPE(QVector<ChatMessage>)

// All blocking llama.cpp calls (model loading, generation) execute in the worker thread
// to avoid blocking the UI thread.
class ChatWorker : public QObject {
    Q_OBJECT
public:
    explicit ChatWorker(QObject * parent = nullptr);

public slots:
    void loadModel(const QString & path, const ChatOptions & opts);
    void unloadModel();
    void generate(const QVector<ChatMessage> & history, const ChatOptions & opts);
    // Compress earlier conversation into a summary (run a silent generation on the model)
    void compressContext(const QVector<ChatMessage> & history, const ChatOptions & opts);

    // Note: generation is a blocking call, so the worker thread's event loop will not process queued signals;
    // therefore this slot must be invoked with Qt::DirectConnection (it only sets an atomic flag, which is thread-safe).
    void stopGeneration();

    // Clear the stop flag synchronously before a new request is queued (write-only atomic variable, cross-thread safe).
    // Do not clear it at the start of generate/compress/load: if a request is queued but not yet executing,
    // a stop click from the user at that moment would be swallowed by the clear at the task entry.
    void resetStop();

signals:
    void modelLoaded(const QString & info, bool hasVision);
    void modelLoadFailed(const QString & err);
    void modelLoadCancelled(); // Loading aborted by stop/close (not an error)
    void modelUnloaded();
    void tokenReady(const QString & piece);
    void contextUpdated(int used, int capacity); // KV usage / n_ctx capacity
    void generationFinished(const QString & text, const ChatResult & result);
    void generationFailed(const QString & err);
    void compressionFinished(const QString & summary);
    void compressionFailed(const QString & err);
    void compressionCancelled(); // User stopped compression (not an error)

private:
    LlamaChat m_chat;
    std::atomic_bool m_stop{false};
};
