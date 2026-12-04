#pragma once

// Session storage: one JSON file per session (<id>.json); index.json records the list and titles.
// The directory defaults to the app data directory (macOS: ~/Library/Application Support/qllama/sessions).
// Session files are written atomically with QSaveFile; when index.json is missing or corrupted, it is rebuilt by scanning the directory.

#include "session/Session.h"

#include <QString>
#include <QVector>

class QJsonObject;

class SessionStore {
public:
    explicit SessionStore(const QString & dir = defaultDir());

    static QString defaultDir();

    // Re-read the index from disk (sorted by updatedAt descending)
    void reload();

    // In-memory session index (including new sessions not yet written to disk)
    const QVector<SessionMeta> & sessions() const { return m_sessions; }

    // Insert/update metadata in the in-memory index (no disk write; used to show new sessions before their first save)
    void addOrUpdateMeta(const SessionMeta & meta);

    // Look up metadata by id
    bool meta(const QString & id, SessionMeta & out) const;

    bool load(const QString & id, Session & out) const;
    bool save(const Session & session); // Atomically write the session file and refresh the index
    bool remove(const QString & id);

    // Export: Markdown (human-readable) or JSON (matches the storage format)
    bool exportMarkdown(const Session & session, const QString & path, QString * err = nullptr) const;
    bool exportJson(const Session & session, const QString & path, QString * err = nullptr) const;

    QString dir() const { return m_dir; }

private:
    static SessionMeta metaFromJson(const QJsonObject & obj);
    static QJsonObject metaToJson(const SessionMeta & meta);
    static Session sessionFromJson(const QJsonObject & obj);
    static QJsonObject sessionToJson(const Session & session);

    QString filePath(const QString & id) const;
    QString indexPath() const;
    bool writeIndex() const;

    QString              m_dir;
    QVector<SessionMeta> m_sessions;
};
