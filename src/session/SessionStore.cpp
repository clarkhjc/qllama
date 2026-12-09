#include "session/SessionStore.h"
#include "session/InputHistory.h"
#include "common/I18n.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>

#include <algorithm>

namespace {

QString dateToJson(const QDateTime & dt) {
    return dt.toString(Qt::ISODateWithMs);
}

QDateTime dateFromJson(const QJsonValue & v) {
    const QString s = v.toString();
    QDateTime dt = QDateTime::fromString(s, Qt::ISODateWithMs);
    if (!dt.isValid()) {
        dt = QDateTime::fromString(s, Qt::ISODate);
    }
    return dt;
}

// Session IDs are concatenated directly into file names: reject path separators and "."/"..",
// preventing a corrupted/tampered index.json from reading or writing files outside the sessions directory.
bool safeSessionId(const QString & id) {
    if (id.isEmpty() || id == QStringLiteral(".") || id == QStringLiteral("..")
        || id == QStringLiteral("index")) {
        return false; // "index" would collide with the index.json index file
    }
    for (const QChar c : id) {
        if (c == QLatin1Char('/') || c == QLatin1Char('\\') || c.unicode() == 0) {
            return false;
        }
    }
    return true;
}

} // namespace

SessionStore::SessionStore(const QString & dir) : m_dir(dir) {
    QDir().mkpath(m_dir);
}

QString SessionStore::defaultDir() {
    return QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation))
        .filePath("sessions");
}

QString SessionStore::filePath(const QString & id) const {
    if (!safeSessionId(id)) {
        return {};
    }
    return QDir(m_dir).filePath(id + ".json");
}

QString SessionStore::indexPath() const {
    return QDir(m_dir).filePath("index.json");
}

SessionMeta SessionStore::metaFromJson(const QJsonObject & obj) {
    SessionMeta meta;
    meta.id        = obj.value("id").toString();
    meta.title     = obj.value("title").toString();
    meta.createdAt = dateFromJson(obj.value("createdAt"));
    meta.updatedAt = dateFromJson(obj.value("updatedAt"));
    if (!meta.updatedAt.isValid()) {
        meta.updatedAt = meta.createdAt;
    }
    if (!meta.updatedAt.isValid()) {
        meta.updatedAt = QDateTime::currentDateTime();
    }
    return meta;
}

QJsonObject SessionStore::metaToJson(const SessionMeta & meta) {
    QJsonObject obj;
    obj.insert("id", meta.id);
    obj.insert("title", meta.title);
    obj.insert("createdAt", dateToJson(meta.createdAt));
    obj.insert("updatedAt", dateToJson(meta.updatedAt));
    return obj;
}

Session SessionStore::sessionFromJson(const QJsonObject & obj) {
    Session s;
    s.meta           = metaFromJson(obj);
    s.titleManual    = obj.value("titleManual").toBool(false);
    s.contextSummary = obj.value("contextSummary").toString();
    const QJsonArray messages = obj.value("messages").toArray();
    s.messages.reserve(messages.size());
    for (const QJsonValue & v : messages) {
        const QJsonObject mo = v.toObject();
        ChatMessage m;
        m.role    = mo.value("role").toString().toStdString();
        m.content = mo.value("content").toString().toStdString();
        m.timestampMs = (qint64) mo.value("timestampMs").toDouble(0);
        const QJsonArray images = mo.value("imagePaths").toArray();
        m.imagePaths.reserve(images.size());
        for (const QJsonValue & iv : images) {
            m.imagePaths.push_back(iv.toString().toStdString());
        }
        s.messages.append(m);
    }

    if (obj.contains("inputHistory")) {
        const QJsonArray history = obj.value("inputHistory").toArray();
        for (const QJsonValue & v : history) {
            // Same trimming / adjacent dedupe / cap rules as newly sent prompts.
            InputHistory::append(s.inputHistory, v.toString());
        }
    } else {
        // Sessions written before input history existed: rebuild it from the visible user messages.
        for (const ChatMessage & m : s.messages) {
            if (m.role != "user") {
                continue;
            }
            QString entry = QString::fromStdString(m.content);
            entry.remove(QStringLiteral("<__media__>"));
            InputHistory::append(s.inputHistory, entry);
        }
    }
    return s;
}

QJsonObject SessionStore::sessionToJson(const Session & session) {
    QJsonObject obj = metaToJson(session.meta);
    obj.insert("version", 1);
    obj.insert("titleManual", session.titleManual);
    obj.insert("contextSummary", session.contextSummary);
    QJsonArray messages;
    for (const ChatMessage & m : session.messages) {
        QJsonObject mo;
        mo.insert("role", QString::fromStdString(m.role));
        mo.insert("content", QString::fromStdString(m.content));
        if (m.timestampMs > 0) {
            mo.insert("timestampMs", (double) m.timestampMs);
        }
        QJsonArray images;
        for (const std::string & p : m.imagePaths) {
            images.append(QString::fromStdString(p));
        }
        mo.insert("imagePaths", images);
        messages.append(mo);
    }
    obj.insert("messages", messages);
    QJsonArray inputHistory;
    for (const QString & entry : session.inputHistory) {
        inputHistory.append(entry);
    }
    obj.insert("inputHistory", inputHistory);
    return obj;
}

void SessionStore::reload() {
    m_sessions.clear();
    bool indexLoaded = false;

    QFile indexFile(indexPath());
    if (indexFile.open(QIODevice::ReadOnly)) {
        QJsonParseError pe;
        const QJsonDocument doc = QJsonDocument::fromJson(indexFile.readAll(), &pe);
        if (pe.error == QJsonParseError::NoError && doc.isObject()) {
            const QJsonArray arr = doc.object().value("sessions").toArray();
            for (const QJsonValue & v : arr) {
                const SessionMeta meta = metaFromJson(v.toObject());
                if (!safeSessionId(meta.id) || !QFileInfo::exists(filePath(meta.id))) {
                    continue; // Invalid ID or the session file was deleted externally: drop it from the index
                }
                m_sessions.append(meta);
            }
            indexLoaded = true;
        }
    }

    if (!indexLoaded) {
        // Index missing or corrupted: rebuild it by scanning session files
        const QFileInfoList files = QDir(m_dir).entryInfoList({"*.json"}, QDir::Files);
        for (const QFileInfo & fi : files) {
            if (fi.fileName() == QStringLiteral("index.json")) {
                continue;
            }
            QFile f(fi.absoluteFilePath());
            if (!f.open(QIODevice::ReadOnly)) {
                continue;
            }
            const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
            if (!doc.isObject()) {
                continue;
            }
            SessionMeta meta = metaFromJson(doc.object());
            if (!safeSessionId(meta.id)) {
                meta.id = fi.completeBaseName();
            }
            if (!safeSessionId(meta.id)) {
                continue;
            }
            if (!meta.updatedAt.isValid()) {
                meta.updatedAt = fi.lastModified();
            }
            m_sessions.append(meta);
        }
        std::sort(m_sessions.begin(), m_sessions.end(), [](const SessionMeta & a, const SessionMeta & b) {
            return a.updatedAt > b.updatedAt;
        });
        // The same id may map to multiple files (e.g. a stray exported copy): keep the most recently updated one
        QVector<SessionMeta> unique;
        QSet<QString> seenIds;
        for (const SessionMeta & meta : m_sessions) {
            if (!seenIds.contains(meta.id)) {
                seenIds.insert(meta.id);
                unique.append(meta);
            }
        }
        m_sessions = unique;
        writeIndex();
    }

    std::sort(m_sessions.begin(), m_sessions.end(), [](const SessionMeta & a, const SessionMeta & b) {
        return a.updatedAt > b.updatedAt;
    });

    // The index may miss session files (e.g. the last index.json write failed):
    // scan the directory and add sessions missing from the index so "orphan sessions" do not disappear from the list
    QSet<QString> knownIds;
    for (const SessionMeta & m : m_sessions) {
        knownIds.insert(m.id);
    }
    bool added = false;
    const QFileInfoList files = QDir(m_dir).entryInfoList({"*.json"}, QDir::Files);
    for (const QFileInfo & fi : files) {
        if (fi.fileName() == QStringLiteral("index.json")) {
            continue;
        }
        if (knownIds.contains(fi.completeBaseName())) {
            continue;
        }
        QFile f(fi.absoluteFilePath());
        if (!f.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
        if (!doc.isObject()) {
            continue;
        }
        SessionMeta meta = metaFromJson(doc.object());
        if (!safeSessionId(meta.id)) {
            meta.id = fi.completeBaseName();
        }
        if (!safeSessionId(meta.id) || knownIds.contains(meta.id)) {
            continue;
        }
        m_sessions.append(meta);
        knownIds.insert(meta.id);
        added = true;
    }
    if (added) {
        std::sort(m_sessions.begin(), m_sessions.end(),
                  [](const SessionMeta & a, const SessionMeta & b) {
                      return a.updatedAt > b.updatedAt;
                  });
        writeIndex();
    }
}

void SessionStore::addOrUpdateMeta(const SessionMeta & meta) {
    if (!safeSessionId(meta.id)) {
        return;
    }
    for (int i = 0; i < m_sessions.size(); i++) {
        if (m_sessions[i].id == meta.id) {
            m_sessions[i] = meta;
            std::sort(m_sessions.begin(), m_sessions.end(),
                      [](const SessionMeta & a, const SessionMeta & b) {
                          return a.updatedAt > b.updatedAt;
                      });
            return;
        }
    }
    m_sessions.append(meta);
    std::sort(m_sessions.begin(), m_sessions.end(), [](const SessionMeta & a, const SessionMeta & b) {
        return a.updatedAt > b.updatedAt;
    });
}

bool SessionStore::meta(const QString & id, SessionMeta & out) const {
    for (const SessionMeta & m : m_sessions) {
        if (m.id == id) {
            out = m;
            return true;
        }
    }
    return false;
}

bool SessionStore::load(const QString & id, Session & out) const {
    if (!safeSessionId(id)) {
        return false;
    }
    QFile f(filePath(id));
    if (!f.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    if (!doc.isObject()) {
        return false;
    }
    out = sessionFromJson(doc.object());
    if (out.meta.id.isEmpty()) {
        out.meta.id = id;
    }
    return true;
}

bool SessionStore::save(const Session & session) {
    if (!safeSessionId(session.meta.id)) {
        return false;
    }
    Session copy = session;
    if (!copy.meta.createdAt.isValid()) {
        copy.meta.createdAt = QDateTime::currentDateTime();
    }
    if (!copy.meta.updatedAt.isValid()) {
        copy.meta.updatedAt = QDateTime::currentDateTime();
    }

    QSaveFile f(filePath(copy.meta.id));
    if (!f.open(QIODevice::WriteOnly)) {
        return false;
    }
    const QByteArray data = QJsonDocument(sessionToJson(copy)).toJson(QJsonDocument::Indented);
    if (f.write(data) != data.size() || !f.commit()) {
        return false;
    }

    addOrUpdateMeta(copy.meta);
    // Report failure to the caller when the index write fails: the next startup's reload still scans the directory and recovers orphan sessions,
    // but the list state is untrustworthy for the rest of this run, so do not pretend the save succeeded
    if (!writeIndex()) {
        return false;
    }
    return true;
}

bool SessionStore::remove(const QString & id) {
    if (!safeSessionId(id)) {
        return false;
    }
    const QString path = filePath(id);
    if (QFileInfo::exists(path) && !QFile::remove(path)) {
        return false;
    }
    for (int i = 0; i < m_sessions.size(); i++) {
        if (m_sessions[i].id == id) {
            m_sessions.removeAt(i);
            break;
        }
    }
    // The session file is already deleted, but still report failure if the index write fails:
    // on restart, reload scans the directory, rebuilds the index, and removes this orphan entry.
    return writeIndex();
}

bool SessionStore::writeIndex() const {
    QJsonArray arr;
    for (const SessionMeta & meta : m_sessions) {
        if (safeSessionId(meta.id)) {
            arr.append(metaToJson(meta));
        }
    }
    QJsonObject root;
    root.insert("version", 1);
    root.insert("sessions", arr);

    QSaveFile f(indexPath());
    if (!f.open(QIODevice::WriteOnly)) {
        return false;
    }
    const QByteArray data = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (f.write(data) != data.size() || !f.commit()) {
        return false;
    }
    return true;
}

bool SessionStore::exportJson(const Session & session, const QString & path, QString * err) const {
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        if (err) {
            *err = f.errorString();
        }
        return false;
    }
    const QByteArray data = QJsonDocument(sessionToJson(session)).toJson(QJsonDocument::Indented);
    if (f.write(data) != data.size() || !f.commit()) {
        if (err) {
            *err = f.errorString();
        }
        return false;
    }
    return true;
}

bool SessionStore::exportMarkdown(const Session & session, const QString & path, QString * err) const {
    QString md;
    const QString title = session.meta.title.isEmpty() ? I18n::t("新对话") : session.meta.title;
    md += QStringLiteral("# %1\n\n").arg(title);
    const QDateTime created = session.meta.createdAt;
    if (created.isValid()) {
        md += QStringLiteral("> %1\n\n").arg(created.toString("yyyy-MM-dd HH:mm"));
    }

    if (!session.contextSummary.isEmpty()) {
        md += QStringLiteral("## %1\n\n%2\n\n").arg(I18n::t("历史摘要"), session.contextSummary);
    }

    for (const ChatMessage & m : session.messages) {
        if (m.role == "system") {
            continue;
        }
        if (m.role == "user") {
            md += QStringLiteral("## %1\n\n").arg(I18n::t("你"));
        } else if (m.role == "assistant") {
            md += QStringLiteral("## %1\n\n").arg(I18n::t("助手"));
        } else {
            continue;
        }
        for (const std::string & p : m.imagePaths) {
            md += QStringLiteral("![%1](%2)\n\n")
                      .arg(I18n::t("图片"), QString::fromStdString(p));
        }
        QString content = QString::fromStdString(m.content);
        content.remove(QStringLiteral("<__media__>")); // Images are emitted separately from imagePaths
        if (!content.trimmed().isEmpty()) {
            md += content.trimmed() + QStringLiteral("\n\n");
        }
    }

    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        if (err) {
            *err = f.errorString();
        }
        return false;
    }
    const QByteArray data = md.toUtf8();
    if (f.write(data) != data.size() || !f.commit()) {
        if (err) {
            *err = f.errorString();
        }
        return false;
    }
    return true;
}
