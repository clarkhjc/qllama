#include "chat/ImageHistory.h"
#include "chat/ImageScaling.h"
#include "chat/Markdown.h"
#include "common/I18n.h"
#include "common/ModelFiles.h"
#include "session/InputHistory.h"
#include "session/SessionStore.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QTemporaryDir>

#include <cstdio>

namespace {

int g_failures = 0;

void check(bool condition, const char * message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        g_failures++;
    }
}

void testMarkdownPipeFallback() {
    // Regression: for a line starting with | whose next line is not a table separator, the old implementation neither matched a table
    // nor consumed the line (the paragraph loop skipped it), causing an infinite loop in toHtml.
    const QString html = Markdown::toHtml(QStringLiteral("| col1 | col2 |\nplain text"));
    check(html.contains(QStringLiteral("col1")), "pipe line must be rendered, not skipped forever");
    check(html.contains(QStringLiteral("plain text")), "text after pipe line must be rendered");

    const QString onlyPipes = Markdown::toHtml(QStringLiteral("| a |\n| b |"));
    check(onlyPipes.contains(QStringLiteral("| a |")) && onlyPipes.contains(QStringLiteral("| b |")),
          "consecutive non-table pipe lines must all be consumed");
}

void testMarkdownEscaping() {
    const QString html = Markdown::toHtml(QStringLiteral(
        "<img src=\"file:///tmp/example.png\">\n\n"
        "[unsafe](file:///tmp/example.txt) [safe](https://example.com?a=1&b=2)"));

    check(html.contains(QStringLiteral("&lt;img")), "raw HTML must be escaped");
    check(!html.contains(QStringLiteral("<img")), "raw img element must not pass through");
    check(!html.contains(QStringLiteral("<a href=\"file:")), "file links must not be clickable");
    check(html.contains(QStringLiteral("<a href=\"https://example.com")),
          "https links must remain clickable");
}

void testMarkdownSyntaxHighlighting() {
    const QString cpp = Markdown::toHtml(QStringLiteral(
        "```cpp\n"
        "int main() { // entry\n"
        "    const char * s = \"hi\";\n"
        "    return 0;\n"
        "}\n"
        "```"));
    check(cpp.contains(QStringLiteral("<span style=\"color:")),
          "cpp code block must contain highlighted spans");
    check(cpp.contains(QStringLiteral("int")) && cpp.contains(QStringLiteral("main")),
          "keywords and function names must be preserved");
    check(cpp.contains(QStringLiteral("&quot;hi&quot;")),
          "string contents must be escaped inside the highlight span");
    check(!cpp.contains(QStringLiteral("<script>")), "code must not inject raw HTML");

    const QString python = Markdown::toHtml(QStringLiteral(
        "```python\n"
        "def f(x):\n"
        "    return 1  # note\n"
        "```"));
    check(python.contains(QStringLiteral("def")) && python.contains(QStringLiteral("return")),
          "python keywords must be rendered");
    check(python.contains(QStringLiteral("# note")), "python comments must be preserved");

    const QString plain = Markdown::toHtml(QStringLiteral("```\n<b>raw</b>\n```"));
    check(plain.contains(QStringLiteral("&lt;b&gt;")), "plain code block must still be escaped");

    const QString unknown = Markdown::toHtml(QStringLiteral("```unknownlang\nfoo\n```"));
    check(unknown.contains(QStringLiteral("foo")), "unknown language must still render its code");
}

void testAtomicDownloadReplacement() {
    // Regression: downloads must write to a temp file first and must not damage an existing old model on failure/mirror switch;
    // the target is replaced atomically only after a complete write. This directly verifies QSaveFile's cancel and retry behavior.
    QTemporaryDir tmp;
    check(tmp.isValid(), "temporary directory must be created for download test");
    if (!tmp.isValid()) {
        return;
    }

    const QString path = tmp.filePath(QStringLiteral("model.gguf"));
    QFile original(path);
    check(original.open(QIODevice::WriteOnly), "old model must be writable");
    check(original.write("old-model") == 9, "old model must be written");
    original.close();

    QSaveFile download(path);
    check(download.open(QIODevice::WriteOnly), "download temp file must open");
    check(download.write("partial") == 7, "partial download must be written");
    download.cancelWriting(); // Simulate a network failure / mirror switch

    QFile untouched(path);
    check(untouched.open(QIODevice::ReadOnly), "old model must still exist after cancel");
    check(untouched.readAll() == QByteArray("old-model"),
          "failed download must not modify the existing model");
    untouched.close();

    // A mirror retry creates a new QSaveFile (the same object cannot be reopened after cancelWriting)
    QSaveFile retry(path);
    check(retry.open(QIODevice::WriteOnly), "a fresh QSaveFile must open for the mirror retry");
    check(retry.write("new-model") == 9, "mirror download must be written");
    check(retry.commit(), "successful download must replace the target atomically");

    QFile replaced(path);
    check(replaced.open(QIODevice::ReadOnly), "replaced model must be readable");
    check(replaced.readAll() == QByteArray("new-model"),
          "successful download must replace the old model");
}

void testSessionRoundTrip() {
    QTemporaryDir tmp;
    check(tmp.isValid(), "temporary session directory must be created");
    if (!tmp.isValid()) {
        return;
    }

    Session input;
    input.meta.id = QStringLiteral("round-trip");
    input.meta.title = QStringLiteral("Round Trip");
    input.meta.createdAt = QDateTime::currentDateTimeUtc();
    input.meta.updatedAt = input.meta.createdAt;
    input.titleManual = true;
    input.contextSummary = QStringLiteral("summary");
    input.messages = {
        {QStringLiteral("user").toStdString(), QStringLiteral("hello").toStdString(),
         {QStringLiteral("/tmp/image.png").toStdString()}},
        {QStringLiteral("assistant").toStdString(), QStringLiteral("world").toStdString(), {}},
    };
    input.messages[0].timestampMs = 1720000000123LL;
    input.messages[1].timestampMs = 1720000000456LL;
    input.inputHistory = {QStringLiteral("first prompt"), QStringLiteral("second prompt")};

    SessionStore writer(tmp.path());
    check(writer.save(input), "session save must succeed");

    SessionStore reader(tmp.path());
    reader.reload();
    check(reader.sessions().size() == 1, "saved session must appear after reload");

    Session output;
    check(reader.load(input.meta.id, output), "saved session must load");
    check(output.meta.title == input.meta.title, "session title must round-trip");
    check(output.contextSummary == input.contextSummary, "summary must round-trip");
    check(output.messages.size() == 2, "messages must round-trip");
    check(output.messages.size() == 2
              && output.messages[0].imagePaths.size() == 1,
          "image paths must round-trip");
    check(output.messages.size() == 2
              && output.messages[0].timestampMs == input.messages[0].timestampMs
              && output.messages[1].timestampMs == input.messages[1].timestampMs,
          "message timestamps must round-trip");
    check(output.inputHistory == input.inputHistory, "input history must round-trip");

    check(QFile::remove(QDir(tmp.path()).filePath(QStringLiteral("index.json"))),
          "index must be removable for recovery test");
    SessionStore recovered(tmp.path());
    recovered.reload();
    check(recovered.sessions().size() == 1, "session index must be rebuilt from session files");

    const QString blockedPath = tmp.filePath(QStringLiteral("not-a-directory"));
    QFile blocker(blockedPath);
    check(blocker.open(QIODevice::WriteOnly), "blocker file must be created");
    blocker.close();
    SessionStore broken(blockedPath);
    check(!broken.save(input), "save must fail when the session directory is not writable");
}

void testSessionRemove() {
    QTemporaryDir tmp;
    check(tmp.isValid(), "temporary session directory must be created for remove test");
    if (!tmp.isValid()) {
        return;
    }

    Session session;
    session.meta.id = QStringLiteral("remove-me");
    session.meta.title = QStringLiteral("Remove Me");
    session.meta.createdAt = session.meta.updatedAt = QDateTime::currentDateTimeUtc();

    SessionStore store(tmp.path());
    check(store.save(session), "session must save before remove");
    check(store.remove(session.meta.id), "session remove must succeed");
    check(store.sessions().isEmpty(), "removed session must disappear from the index");

    SessionStore reloaded(tmp.path());
    reloaded.reload();
    check(reloaded.sessions().isEmpty(), "removed session must stay gone after reload");

    // Regression: remove() must not return true when the index write fails (the old implementation ignored writeIndex's return value).
    const QString blockedPath = tmp.filePath(QStringLiteral("blocked"));
    QFile blocker(blockedPath);
    check(blocker.open(QIODevice::WriteOnly), "blocker file must be created for remove test");
    blocker.close();
    SessionStore broken(blockedPath);
    check(!broken.remove(QStringLiteral("missing")),
          "remove must report failure when the index cannot be written");
}

void testSessionRejectsUnsafeIds() {
    // Regression: session IDs are concatenated directly into file names; a corrupted/tampered index must not read or write files outside the sessions directory.
    QTemporaryDir tmp;
    check(tmp.isValid(), "temporary directory must be created for unsafe id test");
    if (!tmp.isValid()) {
        return;
    }

    SessionStore store(tmp.path());
    Session evil;
    evil.meta.id = QStringLiteral("../escape");
    evil.meta.createdAt = evil.meta.updatedAt = QDateTime::currentDateTimeUtc();
    check(!store.save(evil), "save must reject path traversal ids");
    check(!store.load(QStringLiteral("../escape"), evil), "load must reject path traversal ids");
    check(!store.remove(QStringLiteral("../escape")), "remove must reject path traversal ids");

    Session badAbsolute;
    badAbsolute.meta.id = QStringLiteral("/tmp/qllama-evil");
    badAbsolute.meta.createdAt = badAbsolute.meta.updatedAt = QDateTime::currentDateTimeUtc();
    check(!store.save(badAbsolute), "save must reject absolute paths in ids");
    check(store.sessions().isEmpty(), "unsafe ids must not enter the session index");
}

void testImageScaling() {
    QTemporaryDir tmp;
    check(tmp.isValid(), "temporary directory must be created for image scaling test");
    if (!tmp.isValid()) {
        return;
    }

    QImage large(2000, 1000, QImage::Format_RGB32);
    large.fill(Qt::red);
    const QString source = tmp.filePath(QStringLiteral("source.png"));
    check(large.save(source, "PNG"), "large test image must be writable");

    const QString cacheDir = tmp.filePath(QStringLiteral("cache"));
    const QString scaled = ImageScaling::scaledPath(source, 1280, cacheDir);
    check(scaled != source, "large images must be replaced by a cached copy");
    check(QFileInfo::exists(scaled), "the scaled copy must exist on disk");

    QImageReader reader(scaled);
    const QSize size = reader.size();
    check(size.isValid() && qMax(size.width(), size.height()) <= 1280,
          "the scaled copy must have a long edge of at most 1280 px");
    check(qAbs(size.width() - 1280) <= 1 && qAbs(size.height() - 640) <= 1,
          "the scaled copy must preserve the aspect ratio");
    check(ImageScaling::scaledPath(source, 1280, cacheDir) == scaled,
          "a second call must reuse the cached copy");

    QImage small(100, 50, QImage::Format_RGB32);
    small.fill(Qt::blue);
    const QString smallPath = tmp.filePath(QStringLiteral("small.png"));
    check(small.save(smallPath, "PNG"), "small test image must be writable");
    check(ImageScaling::scaledPath(smallPath, 1280, cacheDir) == smallPath,
          "images within the limit must not be re-encoded");
}

void testImageHistoryDemotion() {
    const std::string marker = mtmd_default_marker();
    std::vector<ChatMessage> messages = {
        {"user", marker + "first", {"/tmp/a.png"}},
        {"assistant", "ok", {}},
        {"user", "text only", {}},
        {"assistant", "ok", {}},
        {"user", marker + marker + "current", {"/tmp/b.png", "/tmp/c.png"}},
    };

    ImageHistory::demoteOlderImages(messages, 1);
    check(messages[0].imagePaths.empty(), "older images must be dropped from the request");
    check(messages[0].content.find(marker) == std::string::npos,
          "older image markers must be replaced with text");
    check(messages[0].content.find("a.png") != std::string::npos,
          "the placeholder must retain the image name");
    check(messages[4].imagePaths.size() == 2, "the newest message must keep its images");
    check(messages[4].content.find(marker) != std::string::npos,
          "the newest message must keep its media markers");

    // keepTurns is clamped to at least 1, so the current image is never demoted.
    std::vector<ChatMessage> clamped = {
        {"user", marker + "current", {"/tmp/only.png"}},
    };
    ImageHistory::demoteOlderImages(clamped, 0);
    check(clamped[0].imagePaths.size() == 1, "keepTurns=0 must still keep the current image");

    // Malformed history with stray markers: replace them too, even without matching paths.
    std::vector<ChatMessage> malformed = {
        {"user", marker + marker + "hello", {}},
        {"user", "current", {}},
    };
    ImageHistory::demoteOlderImages(malformed, 1);
    check(malformed[0].content.find(marker) == std::string::npos,
          "stray media markers must also be replaced");
}

void testSessionInputHistoryMigration() {
    // Sessions saved before input history existed have no "inputHistory" field; the input box must
    // still recall their prompts, derived from the user messages that compression has not removed.
    QTemporaryDir tmp;
    check(tmp.isValid(), "temporary directory must be created for input history migration test");
    if (!tmp.isValid()) {
        return;
    }

    auto userMessage = [](const QString & content) {
        QJsonObject m;
        m.insert("role", QStringLiteral("user"));
        m.insert("content", content);
        return m;
    };
    QJsonObject assistant;
    assistant.insert("role", QStringLiteral("assistant"));
    assistant.insert("content", QStringLiteral("hi"));

    QJsonArray messages;
    messages.append(userMessage(QStringLiteral("<__media__><__media__>hello")));
    messages.append(assistant);
    messages.append(userMessage(QStringLiteral("  hello  "))); // Becomes an adjacent duplicate after trimming
    messages.append(userMessage(QStringLiteral("second")));

    QJsonObject legacy;
    legacy.insert("id", QStringLiteral("legacy"));
    legacy.insert("title", QStringLiteral("Legacy"));
    legacy.insert("createdAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
    legacy.insert("updatedAt", legacy.value("createdAt"));
    legacy.insert("messages", messages);

    QFile file(QDir(tmp.path()).filePath(QStringLiteral("legacy.json")));
    check(file.open(QIODevice::WriteOnly), "legacy session file must open for writing");
    check(file.write(QJsonDocument(legacy).toJson(QJsonDocument::Compact)) > 0,
          "legacy session file must be written");
    file.close();

    SessionStore store(tmp.path());
    Session loaded;
    check(store.load(QStringLiteral("legacy"), loaded), "legacy session must load");
    check(loaded.inputHistory == QStringList({QStringLiteral("hello"), QStringLiteral("second")}),
          "legacy input history must strip media markers, trim and drop adjacent duplicates");

    check(store.save(loaded), "migrated session must save");
    SessionStore reread(tmp.path());
    Session again;
    check(reread.load(QStringLiteral("legacy"), again), "migrated session must reload");
    check(again.inputHistory == loaded.inputHistory,
          "migrated input history must be persisted explicitly");
}

void testInputHistoryRules() {
    QStringList history;
    InputHistory::append(history, QStringLiteral("  first  "));
    InputHistory::append(history, QStringLiteral("first"));
    InputHistory::append(history, QStringLiteral("   "));
    InputHistory::append(history, QStringLiteral("second"));
    check(history == QStringList({QStringLiteral("first"), QStringLiteral("second")}),
          "input history append must trim, drop empties and merge adjacent duplicates");

    for (int i = 0; i < InputHistory::kMaxEntries + 5; i++) {
        InputHistory::append(history, QStringLiteral("prompt %1").arg(i));
    }
    check(history.size() == InputHistory::kMaxEntries,
          "input history append must drop the oldest entries beyond the cap");
    check(history.last() == QStringLiteral("prompt %1").arg(InputHistory::kMaxEntries + 4),
          "the cap must keep the newest prompt");

    // A session file with an explicit (possibly malformed) history field must be sanitized on load,
    // not only the legacy migration path.
    QTemporaryDir tmp;
    check(tmp.isValid(), "temporary directory must be created for input history rules test");
    if (!tmp.isValid()) {
        return;
    }
    Session session;
    session.meta.id = QStringLiteral("rules");
    session.meta.createdAt = session.meta.updatedAt = QDateTime::currentDateTimeUtc();
    session.inputHistory << QStringLiteral("  alpha  ") << QStringLiteral("alpha") << QString();
    for (int i = 0; i < InputHistory::kMaxEntries + 3; i++) {
        session.inputHistory << QStringLiteral("p%1").arg(i);
    }
    SessionStore store(tmp.path());
    check(store.save(session), "session with an oversized input history must save");
    Session loaded;
    check(store.load(QStringLiteral("rules"), loaded), "session with an explicit input history must load");
    check(loaded.inputHistory.size() == InputHistory::kMaxEntries,
          "explicit input history must be capped on load");
    check(loaded.inputHistory.first() == QStringLiteral("p3"),
          "explicit input history must be trimmed and deduped before capping");
    check(loaded.inputHistory.last() == QStringLiteral("p%1").arg(InputHistory::kMaxEntries + 2),
          "load must keep the newest prompts");
}

void testI18nUniqueTranslations() {
    // Regression: two different Chinese strings once mapped to the same English "Generating…".
    // A reverse dictionary (English->Chinese) can keep only one value per duplicate, making translations nondeterministic;
    // ensuring unique forward translations keeps the reverse mapping stable.
    I18n::setLanguage(QStringLiteral("en"));
    const QString header = I18n::t(QStringLiteral("正在生成…"));
    const QString status = I18n::t(QStringLiteral("生成中……"));
    check(header != status, "distinct Chinese strings must have distinct English translations");
    I18n::setLanguage(QStringLiteral("zh"));
}

void testMmprojAutoDetection() {
    QTemporaryDir tmp;
    check(tmp.isValid(), "temporary directory must be created for mmproj detection test");
    if (!tmp.isValid()) {
        return;
    }

    auto makeFile = [](const QString & dirPath, const QString & name) {
        QDir().mkpath(dirPath);
        QFile file(QDir(dirPath).filePath(name));
        check(file.open(QIODevice::WriteOnly), "mmproj fixture file must be created");
        file.close();
        return file.fileName();
    };

    {
        // Regression: Hugging Face repos often put "mmproj" in the middle of the file name,
        // e.g. Huihui-Qwen3.5-2B-abliterated.mmproj-Q8_0.gguf; the old "mmproj*.gguf" filter missed it.
        const QString dir = tmp.filePath(QStringLiteral("middle"));
        const QString model = makeFile(dir, QStringLiteral("Huihui-Qwen3.5-2B-abliterated.Q8_0.gguf"));
        const QString mmproj = makeFile(dir, QStringLiteral("Huihui-Qwen3.5-2B-abliterated.mmproj-Q8_0.gguf"));
        check(findMmprojForModel(model) == mmproj,
              "projector with mmproj in the middle of its name must be detected");
    }
    {
        const QString dir = tmp.filePath(QStringLiteral("prefix"));
        const QString model = makeFile(dir, QStringLiteral("model-Q4_K_M.gguf"));
        const QString mmproj = makeFile(dir, QStringLiteral("mmproj-model-f16.gguf"));
        check(findMmprojForModel(model) == mmproj,
              "mmproj-prefixed projector must still be detected");
    }
    {
        const QString dir = tmp.filePath(QStringLiteral("case"));
        const QString model = makeFile(dir, QStringLiteral("Model.Q8_0.gguf"));
        const QString mmproj = makeFile(dir, QStringLiteral("Model.MMPROJ-f16.gguf"));
        check(findMmprojForModel(model) == mmproj,
              "projector detection must be case-insensitive");
    }
    {
        // Several projectors in one directory: prefer the one whose name matches the model best.
        const QString dir = tmp.filePath(QStringLiteral("multi"));
        const QString model = makeFile(dir, QStringLiteral("Qwen3-VL-8B-Instruct.Q8_0.gguf"));
        makeFile(dir, QStringLiteral("Qwen3-VL-2B-Instruct.mmproj-f16.gguf"));
        const QString expected = makeFile(dir, QStringLiteral("Qwen3-VL-8B-Instruct.mmproj-f16.gguf"));
        check(findMmprojForModel(model) == expected,
              "the projector sharing the longest name prefix with the model must win");
    }
    {
        const QString dir = tmp.filePath(QStringLiteral("none"));
        const QString model = makeFile(dir, QStringLiteral("text-only.Q8_0.gguf"));
        makeFile(dir, QStringLiteral("other.Q8_0.gguf"));
        check(findMmprojForModel(model).isEmpty(),
              "a directory without a projector must yield an empty path");
    }
    {
        // The selected file itself contains "mmproj" (user picked a projector as the main model):
        // it must not be returned as its own projector.
        const QString dir = tmp.filePath(QStringLiteral("self"));
        const QString model = makeFile(dir, QStringLiteral("model.mmproj.gguf"));
        check(findMmprojForModel(model).isEmpty(),
              "the selected model itself must not be treated as its projector");
    }
}

} // namespace

int main(int argc, char ** argv) {
    QCoreApplication app(argc, argv);
    I18n::setLanguage(QStringLiteral("zh"));

    testMarkdownPipeFallback();
    testMarkdownEscaping();
    testMarkdownSyntaxHighlighting();
    testAtomicDownloadReplacement();
    testSessionRoundTrip();
    testSessionRemove();
    testSessionRejectsUnsafeIds();
    testImageScaling();
    testImageHistoryDemotion();
    testSessionInputHistoryMigration();
    testInputHistoryRules();
    testI18nUniqueTranslations();
    testMmprojAutoDetection();

    if (g_failures == 0) {
        std::puts("qllama core tests: PASS");
    }
    return g_failures == 0 ? 0 : 1;
}
