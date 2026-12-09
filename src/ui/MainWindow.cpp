#include "ui/MainWindow.h"
#include "common/I18n.h"
#include "common/ModelFiles.h"
#include "chat/Markdown.h"
#include "session/InputHistory.h"
#include "ui/ModelManageDialog.h"
#include "common/Theme.h"

#include <QAction>
#include <QBuffer>
#include <QByteArrayView>
#include <QCheckBox>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QIcon>
#include <QImage>
#include <QInputDialog>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QLabel>
#include <QLinearGradient>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QScrollBar>
#include <QSettings>
#include <QShowEvent>
#include <QSpinBox>
#include <QSplitter>
#include <QStatusBar>
#include <QStyle>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTextCursor>
#include <QTextEdit>
#include <QTextFragment>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>

#include <algorithm>

// Convert a local image to a data URI for embedding in the chat HTML
static QString imageDataUri(const QString & path, int maxWidth = 320) {
    QImage img(path);
    if (img.isNull()) {
        return {};
    }
    if (img.width() > maxWidth) {
        img = img.scaledToWidth(maxWidth, Qt::SmoothTransformation);
    }
    QByteArray png;
    QBuffer buf(&png);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return "data:image/png;base64," + QString::fromLatin1(png.toBase64());
}

// Circular gradient avatar: Feather icon + gradient background → PNG data URI (cached by "icon + colors + size").
// Rendered at 3–4x the target display size (still sharp on Retina 2x), avoiding jaggies from upscaling small bitmaps;
// the welcome page logo is displayed at 72px and message avatars at 26px, taking 256px / 128px respectively.
static QString avatarDataUri(const QString & svgPath, const QColor & c1, const QColor & c2, int S) {
    static QHash<QString, QString> cache;
    const QString key = svgPath + c1.name() + c2.name() + QString::number(S);
    const auto it = cache.constFind(key);
    if (it != cache.constEnd()) {
        return it.value();
    }
    const int iconSize = S * 53 / 100; // Icon occupies 53% of the circle, consistent with the original 34/64 ratio
    QPixmap pm(S, S);
    pm.fill(Qt::transparent);
    {
        QPainter p(&pm);
        p.setRenderHint(QPainter::Antialiasing);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        QLinearGradient g(0, 0, S, S);
        g.setColorAt(0.0, c1);
        g.setColorAt(1.0, c2);
        p.setBrush(g);
        p.setPen(Qt::NoPen);
        p.drawEllipse(0, 0, S, S);
        // Rasterize the SVG icon at high resolution before drawing (QIcon renders SVG as vectors internally)
        const QPixmap iconPm = QIcon(svgPath).pixmap(QSize(iconSize, iconSize));
        p.drawPixmap((S - iconSize) / 2, (S - iconSize) / 2, iconSize, iconSize, iconPm);
    }
    QByteArray png;
    QBuffer buf(&png);
    buf.open(QIODevice::WriteOnly);
    pm.save(&buf, "PNG");
    const QString uri = "data:image/png;base64," + QString::fromLatin1(png.toBase64());
    cache.insert(key, uri);
    return uri;
}

// Empty-state welcome page (on startup / after clearing the chat)
static QString welcomeHtml() {
    const ThemePalette & t = Theme::palette();
    const QString logo = avatarDataUri(":/assets/icons/message-circle-white.svg",
                                       t.avatarAssistant1, t.avatarAssistant2, 256);
    const QString subtitle = I18n::t("选择模型并点击「加载模型」，然后开始对话")
                             + QStringLiteral("<br>")
                             + I18n::t("支持 Markdown 渲染 · 图片问答 · 长对话上下文复用");
    return QStringLiteral(
        "<div style=\"text-align:center;margin-top:70px;\">"
        "<img src=\"%1\" width=\"72\" height=\"72\">"
        "<div style=\"font-size:20px;font-weight:600;color:%2;margin-top:16px;\">%4</div>"
        "<div style=\"color:%3;margin-top:10px;font-size:13px;\">%5</div>"
        "</div>").arg(logo, Theme::css(t.welcomeTitle), Theme::css(t.welcomeSubtitle),
                       I18n::t("qllama · 本地大模型对话"), subtitle);
}

// Message time text: prefer the message's own timestamp (to preserve the original time when the session is rebuilt);
// 0 means legacy data has no timestamp, so fall back to the current time.
static QString messageTimeText(qint64 timestampMs) {
    const qint64 ms = timestampMs > 0 ? timestampMs : QDateTime::currentMSecsSinceEpoch();
    return QDateTime::fromMSecsSinceEpoch(ms).toLocalTime().toString(QStringLiteral("HH:mm"));
}

// Stable identity of a message's action target at link creation time. Message actions carry this
// token so a click on a stale document (for example while a compression rebuild replaces the chat)
// is rejected instead of being applied to whichever message now occupies the same index.
static QString messageLinkToken(const ChatMessage & message) {
    QCryptographicHash hash(QCryptographicHash::Sha1);
    const QByteArrayView separator("\x1f", 1);
    hash.addData(QByteArrayView(message.role.data(), (qsizetype) message.role.size()));
    hash.addData(separator);
    hash.addData(QByteArrayView(message.content.data(), (qsizetype) message.content.size()));
    hash.addData(separator);
    const qint64 timestamp = message.timestampMs;
    hash.addData(QByteArrayView(reinterpret_cast<const char *>(&timestamp), sizeof(timestamp)));
    for (const std::string & path : message.imagePaths) {
        hash.addData(separator);
        hash.addData(QByteArrayView(path.data(), (qsizetype) path.size()));
    }
    return QString::fromLatin1(hash.result().toHex().left(12));
}

// Click the first fragment whose anchor matches href with real mouse events. The debug self-test
// uses this to exercise QTextBrowser's link pipeline (openLinks/openExternalLinks) instead of
// calling the slot directly, so a navigation regression cannot hide. The fragment is first located
// through the document, so links below the fold are scrolled into view before the click.
static bool clickChatAnchor(QTextBrowser * view, const QString & href) {
    if (!view || href.isEmpty()) {
        return false;
    }
    QTextDocument * doc = view->document();
    bool found = false;
    for (QTextBlock block = doc->begin(); block.isValid() && !found; block = block.next()) {
        for (auto it = block.begin(); !it.atEnd(); ++it) {
            const QTextFragment fragment = it.fragment();
            if (!fragment.isValid() || fragment.charFormat().anchorHref() != href) {
                continue;
            }
            QTextCursor cur(doc);
            cur.setPosition(fragment.position() + std::max(0, fragment.length() - 1));
            view->setTextCursor(cur); // Also scrolls the link into view
            view->ensureCursorVisible();
            found = true;
            break;
        }
    }
    if (!found) {
        return false;
    }
    // anchorAt() is the same hit test QTextBrowser uses for a real click; scan the visible
    // viewport for the fragment that was just scrolled into view.
    for (int y = 0; y < view->viewport()->height(); y += 2) {
        for (int x = 0; x < view->viewport()->width(); x += 2) {
            const QPoint pos(x, y);
            if (view->anchorAt(pos) != href) {
                continue;
            }
            const QPoint global = view->viewport()->mapToGlobal(pos);
            QMouseEvent press(QEvent::MouseButtonPress, QPointF(pos), QPointF(global),
                              Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QMouseEvent release(QEvent::MouseButtonRelease, QPointF(pos), QPointF(global),
                                Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(view->viewport(), &press);
            QCoreApplication::sendEvent(view->viewport(), &release);
            return true;
        }
    }
    return false;
}

// Assistant message header (with/without the "generating" status marker).
// A non-empty actionUrl adds the "regenerate" link; the live streaming header passes an empty URL.
static QString assistantHeaderHtml(bool generating, qint64 timestampMs = 0,
                                   const QString & actionUrl = {}) {
    const ThemePalette & t = Theme::palette();
    const QString avatar = avatarDataUri(":/assets/icons/zap-white.svg",
                                         t.avatarAssistant1, t.avatarAssistant2, 128);
    const QString timeStr = messageTimeText(timestampMs);
    const QString action = (!generating && !actionUrl.isEmpty())
        ? QStringLiteral(" <a href=\"%1\" style=\"color:%2;text-decoration:none;font-size:11px;margin-left:4px;\">%3</a>")
              .arg(actionUrl, Theme::css(t.link), I18n::t("重新生成"))
        : QString();
    return QStringLiteral(
        "<div style=\"margin:14px 0 6px 0;\">"
        "<img src=\"%1\" width=\"26\" height=\"26\" style=\"vertical-align:middle;margin-right:8px;\">"
        "<b style=\"color:%2;\">%6</b>&nbsp;"
        "<span style=\"color:%3;font-size:11px;margin-left:8px;\">%4</span>"
        "%5%7</div>")
        .arg(avatar, Theme::css(t.assistantName), Theme::css(t.textMuted), timeStr,
             generating ? QStringLiteral("<span style=\"color:%1;margin-left:8px;\">%2</span>")
                              .arg(Theme::css(t.textSecondary), I18n::t("正在生成…"))
                        : QString(),
             I18n::t("助手"), action);
}

// Assistant message bubble (Markdown HTML wrapper): left-aligned, hugging the content width.
// The background is placed on the table cell so the bubble background also covers the margin area of block elements
// (on a div, dark themes show thin transparent gaps).
static QString assistantBubbleHtml(const QString & innerHtml) {
    const ThemePalette & t = Theme::palette();
    return QStringLiteral(
        "<table width=\"100%\" cellspacing=\"0\" cellpadding=\"0\"><tr><td style=\"padding:0;\">"
        "<table cellspacing=\"0\" cellpadding=\"0\"><tr><td style=\"background:%1;border:1px solid %2;"
        "border-radius:4px 16px 16px 16px;padding:12px 16px;\">%3"
        "</td></tr></table></td></tr></table>")
        .arg(Theme::css(t.assistantBubble), Theme::css(t.assistantBubbleBorder), innerHtml);
}

// History summary card (shown at the top of the chat after context compression)
static QString summaryHtml(const QString & summary) {
    const ThemePalette & t = Theme::palette();
    return QStringLiteral(
               "<div style=\"margin:14px 0 6px 0;\">"
               "<span style=\"color:%1;font-weight:600;font-size:13px;\">%2</span></div>"
               "<table width=\"100%\" cellspacing=\"0\" cellpadding=\"0\"><tr><td "
               "style=\"background-color:%3;border-left:3px solid %4;padding:8px 14px;"
               "color:%5;font-size:13px;\">%6</td></tr></table>")
        .arg(Theme::css(t.heading), I18n::t("历史摘要"), Theme::css(t.quoteBg),
             Theme::css(t.quoteBorder), Theme::css(t.quoteText), Markdown::toHtml(summary));
}

// Model status indicator light: styles are defined in QSS (QLabel#statusDot[state=...])
// state: idle / loading / ok / error
static void setStatusDot(QLabel * dot, const char * state) {
    dot->setProperty("state", QLatin1String(state));
    dot->style()->unpolish(dot);
    dot->style()->polish(dot);
}

// Color monitor values by usage: green <50%, yellow <80%, red ≥80%
static QString coloredPct(double pct, bool withDot = true) {
    const ThemePalette & t = Theme::palette();
    const QColor color = pct < 50.0 ? t.monitorOk : pct < 80.0 ? t.monitorWarn : t.monitorBad;
    return QStringLiteral("<span style=\"color:%1;\">%2</span>")
        .arg(Theme::css(color))
        .arg(withDot ? QStringLiteral("● %1%").arg(pct, 0, 'f', 0) : QString::number(pct, 'f', 0));
}

MainWindow::MainWindow(bool selfTest, const QString & selfTestPrompt, const QStringList & selfTestImages,
                       bool configScreenshot, QWidget * parent)
    : QMainWindow(parent), m_selfTest(selfTest), m_selfTestPrompt(selfTestPrompt), m_selfTestImages(selfTestImages) {
    ui.setupUi(this); // UI layout is in ui/mainwindow.ui (edited with Qt Designer)
    setWindowIcon(QIcon(":/assets/icons/appicon.png"));

    // Fit the initial window into the available screen area, otherwise the right side of the
    // model bar (and other content) ends up off-screen on smaller laptop displays.
    if (const QScreen * scr = screen()) {
        const QRect avail = scr->availableGeometry();
        const QSize fitted(qMin(width(), qMax(720, avail.width() - 40)),
                           qMin(height(), qMax(480, avail.height() - 80)));
        if (fitted != size()) {
            resize(fitted);
        }
        move(avail.center() - QPoint(fitted.width() / 2, fitted.height() / 2));
    }
    m_config.theme = Theme::currentName(); // Startup theme is applied by main(); sync it into the config here
    m_config.language = I18n::current();   // Startup language is likewise applied by main()
    if (qEnvironmentVariableIsSet("QLLAMA_TEST_CTX")) {
        m_config.chat.n_ctx = (uint32_t) qEnvironmentVariableIntValue("QLLAMA_TEST_CTX");
    }

    // Transparent scroll areas so the window background shows through
    ui.chatView->viewport()->setAutoFillBackground(false);
    ui.input->viewport()->setAutoFillBackground(false);
    // Message headers carry qllama:// links for edit/regenerate. Handle them ourselves so normal
    // external links still open in the browser instead of being treated as message actions.
    // openLinks must be off too: otherwise QTextBrowser navigates to the anchor right after
    // emitting anchorClicked, replacing (and clearing) the whole chat document.
    ui.chatView->setOpenExternalLinks(false);
    ui.chatView->setOpenLinks(false);
    connect(ui.chatView, &QTextBrowser::anchorClicked, this, &MainWindow::onChatAnchorClicked);

    // —— Button icons (Feather icons, tinted for the current theme, see Theme::icon) ——
    refreshIcons();
    const QList<QPushButton *> iconBtns = {
        ui.toggleSessionBtn, ui.newSessionBtn,
        ui.browseModelBtn, ui.loadBtn, ui.unloadBtn, ui.manageModelsBtn, ui.clearBtn,
        ui.configBtn, ui.addImageBtn, ui.sendBtn, ui.stopBtn,
    };
    for (QPushButton * b : iconBtns) {
        b->setIconSize(QSize(15, 15));
    }

    // —— Worker thread ——
    m_thread = new QThread(this);
    m_worker = new ChatWorker; // No parent; deleted via deleteLater when the thread finishes
    m_worker->moveToThread(m_thread);
    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread->start();

    connect(this, &MainWindow::loadRequested,     m_worker, &ChatWorker::loadModel);
    connect(this, &MainWindow::unloadRequested,   m_worker, &ChatWorker::unloadModel);
    connect(this, &MainWindow::generateRequested, m_worker, &ChatWorker::generate);
    connect(this, &MainWindow::compressRequested, m_worker, &ChatWorker::compressContext);
    connect(this, &MainWindow::stopRequested,     m_worker, &ChatWorker::stopGeneration,
            Qt::DirectConnection); // Must be direct: queued signals cannot be processed while generation is blocking

    connect(m_worker, &ChatWorker::modelLoaded,        this, &MainWindow::onModelLoaded);
    connect(m_worker, &ChatWorker::modelLoadFailed,    this, &MainWindow::onModelLoadFailed);
    connect(m_worker, &ChatWorker::modelLoadCancelled, this, &MainWindow::onModelLoadCancelled);
    connect(m_worker, &ChatWorker::modelUnloaded,      this, &MainWindow::onModelUnloaded);
    connect(m_worker, &ChatWorker::tokenReady,         this, &MainWindow::onTokenReady);
    connect(m_worker, &ChatWorker::contextUpdated,     this, &MainWindow::updateContextLabel);
    connect(m_worker, &ChatWorker::generationFinished, this, &MainWindow::onGenerationFinished);
    connect(m_worker, &ChatWorker::generationFailed,   this, &MainWindow::onGenerationFailed);
    connect(m_worker, &ChatWorker::compressionFinished, this, &MainWindow::onCompressionFinished);
    connect(m_worker, &ChatWorker::compressionFailed,  this, &MainWindow::onCompressionFailed);
    connect(m_worker, &ChatWorker::compressionCancelled, this, &MainWindow::onCompressionCancelled);

    // —— Widget connections ——
    connect(ui.browseModelBtn, &QPushButton::clicked, this, &MainWindow::browseModel);
    connect(ui.loadBtn,        &QPushButton::clicked, this, &MainWindow::onLoadModel);
    connect(ui.unloadBtn,      &QPushButton::clicked, this, &MainWindow::onUnloadModel);
    connect(ui.clearBtn,       &QPushButton::clicked, this, &MainWindow::onClearChat);
    connect(ui.configBtn,      &QPushButton::clicked, this, &MainWindow::onConfig);
    connect(ui.manageModelsBtn, &QPushButton::clicked, this, &MainWindow::onManageModels);
    connect(ui.addImageBtn,    &QPushButton::clicked, this, &MainWindow::onAddImages);
    connect(ui.sendBtn,        &QPushButton::clicked, this, &MainWindow::onSend);
    connect(ui.stopBtn,        &QPushButton::clicked, this, &MainWindow::onStop);
    ui.input->installEventFilter(this); // Enter sends directly
    // The send button is enabled dynamically based on input text / attached images / model and generation state
    connect(ui.input, &QTextEdit::textChanged, this, &MainWindow::updateSendButton);
    ui.modelPath->setClearButtonEnabled(true);
    // The model path fills all remaining space in the model row
    ui.modelRowLayout->setStretchFactor(ui.modelPath, 1);

    // —— Session management: restore the last session or create a new one (self-test/config-screenshot modes do not read or write session files) ——
    initSessions(!m_selfTest && !configScreenshot);

    // Model status indicator (gray = not loaded, yellow = loading, green = loaded, red = failed; colors in QSS)
    setStatusDot(ui.statusDot, "idle");

    // —— Context usage (status bar, left of the system monitor) ——
    m_contextLabel = new QLabel;
    m_contextLabel->setObjectName("contextLabel");
    statusBar()->addPermanentWidget(m_contextLabel);
    updateContextLabel(0, 0);

    // Manual context compression (summarize earlier conversation into a summary to continue a long chat)
    m_compressBtn = new QPushButton(I18n::t("压缩上下文"));
    m_compressBtn->setObjectName("compressBtn");
    m_compressBtn->setToolTip(I18n::t("将较早的对话压缩成摘要，继续长对话"));
    m_compressBtn->setEnabled(false);
    connect(m_compressBtn, &QPushButton::clicked, this, &MainWindow::onCompressContext);
    statusBar()->addPermanentWidget(m_compressBtn);

    // —— System monitor: CPU / memory / GPU (refreshed every 2 seconds, permanent on the right side of the status bar) ——
    m_monitorLabel = new QLabel;
    m_monitorLabel->setObjectName("monitorLabel");
    statusBar()->addPermanentWidget(m_monitorLabel); // addPermanentWidget right-aligns by default
    updateMonitorLabel();
    m_monitor = new SysMonitor(this);
    connect(m_monitor, &SysMonitor::statsUpdated, this, [this](double cpu, double mem, int gpu) {
        if (qEnvironmentVariableIsSet("QLLAMA_DUMP_GEOMETRY")) {
            static int dumpCount = 0;
            if (dumpCount++ < 3) {
                qInfo().noquote() << "MONITOR: cpu=" << cpu << " mem=" << mem << " gpu=" << gpu;
            }
        }
        m_lastCpu = cpu;
        m_lastMem = mem;
        m_lastGpu = gpu;
        updateMonitorLabel();
    });
    m_monitor->start(2000);

    statusBar()->showMessage(I18n::t("未加载模型"));

    prefillModelPath();
    updateActionStates();
    I18n::retranslateTree(this); // Static text in .ui is translated for the current language

    // —— Self-test mode: load model → two rounds of chat → screenshot → exit ——
    if (m_selfTest) {
        auto * timeout = new QTimer(this);
        timeout->setSingleShot(true);
        connect(timeout, &QTimer::timeout, this, [this] { selfTestFinish(false, "timeout"); });
        timeout->start(180000);
        QTimer::singleShot(500, this, &MainWindow::onLoadModel);
    }

    // —— Debug: with QLLAMA_OPEN_MODELS=1, open the model management page at startup ——
    if (qEnvironmentVariableIsSet("QLLAMA_OPEN_MODELS")) {
        QTimer::singleShot(300, this, &MainWindow::onManageModels);
    }

    // —— Config screenshot mode: open the config dialog, take a screenshot, then exit ——
    if (configScreenshot) {
        QTimer::singleShot(300, this, [this] {
            auto * dlg = new ConfigDialog(m_config, this);
            dlg->setAttribute(Qt::WA_DeleteOnClose);
            dlg->show();
            QTimer::singleShot(400, this, [this, dlg] {
                const QString shot = QDir::temp().absoluteFilePath("qllama_config.png");
                dlg->grab().save(shot);
                qInfo().noquote() << "CONFIG SCREENSHOT:" << shot;
                // Dump the dialog structure (labels + widget values) for headless verification
                for (const QLabel * lab : dlg->findChildren<QLabel *>()) {
                    if (!lab->text().isEmpty()) {
                        qInfo().noquote() << "  [label]" << lab->text();
                    }
                }
                for (const QLineEdit * le : dlg->findChildren<QLineEdit *>()) {
                    qInfo().noquote() << "  [text]" << (le->text().isEmpty() ? "(empty)" : le->text());
                }
                for (const QSpinBox * sb : dlg->findChildren<QSpinBox *>()) {
                    qInfo().noquote() << "  [int]" << sb->value() << "width" << sb->width();
                }
                for (const QDoubleSpinBox * ds : dlg->findChildren<QDoubleSpinBox *>()) {
                    qInfo().noquote() << "  [double]" << ds->value() << "width" << ds->width();
                }
                for (const QLineEdit * le : dlg->findChildren<QLineEdit *>()) {
                    qInfo().noquote() << "  [text width]" << le->width() << (le->objectName().isEmpty() ? "" : "(" + le->objectName() + ")");
                }
                for (const QCheckBox * cb : dlg->findChildren<QCheckBox *>()) {
                    qInfo().noquote() << "  [checkbox]" << cb->text() << "=" << cb->isChecked()
                                      << "y=" << cb->mapTo(dlg, QPoint(0, 0)).y();
                }
                qInfo().noquote() << "  [dialog size]" << dlg->size();
                dlg->close();
                close(); // Follow the normal close path (worker thread is reclaimed in closeEvent)
                QCoreApplication::exit(0);
            });
        });
    }
}

// —— Model path prefill ——
void MainWindow::prefillModelPath() {
    // Debug: QLLAMA_TEST_MODEL lets the self-test use a small model without touching the user's
    // saved model path. It is ignored in normal runs so a developer environment variable cannot
    // silently override the user's actual model selection.
    if (m_selfTest) {
        if (const QByteArray testModel = qgetenv("QLLAMA_TEST_MODEL");
            !testModel.trimmed().isEmpty() && QFileInfo::exists(QString::fromUtf8(testModel))) {
            ui.modelPath->setText(QString::fromUtf8(testModel));
            prefillMmprojForModel();
            return;
        }
    }

    // Prefer restoring the last used model; self-test mode always uses the candidate list so user state cannot interfere.
    const QString savedPath = QSettings().value("model/lastPath").toString();
    if (!m_selfTest && !savedPath.isEmpty() && QFileInfo::exists(savedPath)) {
        ui.modelPath->setText(savedPath);
        prefillMmprojForModel();
        return;
    }

    const QStringList candidates = {
        QDir::home().filePath("Documents/agents/models/gemma-3-4b-it-abliterated.q4_k_m.gguf"),
        QDir::home().filePath("Documents/agents/models/Qwen3.8-4B-Distill-Heretic-Abliterated-GGUF/model-Q4_K_M.gguf"),
    };
    // When self-test has images, prefer a multimodal model (mmproj present in the directory)
    if (!m_selfTestImages.isEmpty()) {
        for (const QString & p : candidates) {
            if (!QFileInfo::exists(p)) {
                continue;
            }
            if (!findMmprojForModel(p).isEmpty()) {
                ui.modelPath->setText(p);
                prefillMmprojForModel();
                return;
            }
        }
    }
    for (const QString & p : candidates) {
        if (QFileInfo::exists(p)) {
            ui.modelPath->setText(p);
            prefillMmprojForModel();
            return;
        }
    }
    // Fallback: scan the common models directory (including subdirectories)
    const QDir modelsDir(QDir::home().filePath("Documents/agents/models"));
    if (modelsDir.exists()) {
        QDirIterator it(modelsDir.absolutePath(), {"*.gguf"}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString p = it.next();
            if (QFileInfo(p).fileName().contains("mmproj", Qt::CaseInsensitive)) {
                continue;
            }
            ui.modelPath->setText(p);
            prefillMmprojForModel();
            return;
        }
    }
}

// —— User actions ——
void MainWindow::browseModel() {
    const QString path = QFileDialog::getOpenFileName(this, I18n::t("选择 GGUF 模型"),
        QFileInfo(ui.modelPath->text()).absolutePath(),
        I18n::t("GGUF 模型 (*.gguf);;所有文件 (*)"));
    if (!path.isEmpty()) {
        ui.modelPath->setText(path);
        QSettings().setValue("model/lastPath", path);
        prefillMmprojForModel();
    }
}

// Open the config page (compact / full configuration)
void MainWindow::onConfig() {
    if (isModelBusy() || m_generating || m_compressing) {
        return; // The button is disabled, but guard against programmatic triggers
    }
    const QString oldTheme = m_config.theme;
    const QString oldLanguage = m_config.language;
    const std::string oldMmproj = m_config.chat.mmprojPath;
    const bool oldMmprojAutoDetected = m_mmprojAutoDetected;
    ConfigDialog dlg(m_config, this);
    // Live language preview from the language buttons: retranslate the main window immediately
    connect(&dlg, &ConfigDialog::languageChanged, this, [this](const QString & code) {
        applyLanguage(code);
    });
    connect(&dlg, &ConfigDialog::mmprojPathChangedByUser, this, [this] {
        m_mmprojAutoDetected = false;
    });
    if (dlg.exec() == QDialog::Accepted) {
        m_config = dlg.config();
        // A projection model path edited in the config page counts as user-specified and is no longer overwritten by auto-detection
        if (m_config.chat.mmprojPath != oldMmproj) {
            m_mmprojAutoDetected = false;
        }
        if (m_config.theme != oldTheme) {
            // The theme was already previewed live in the config page; apply it for real here and rebuild the chat (HTML colors follow the theme)
            QSettings().setValue("ui/theme", m_config.theme);
            Theme::apply(m_config.theme);
            refreshIcons();
            rebuildChatView();
        }
        if (m_config.language != oldLanguage) {
            QSettings().setValue("ui/language", m_config.language);
            applyLanguage(m_config.language);
        }
        statusBar()->showMessage(I18n::t("配置已更新"), 3000);
    } else {
        // Cancelled: restore the theme and language from before the config page was opened (live preview may have changed them)
        m_mmprojAutoDetected = oldMmprojAutoDetected;
        Theme::apply(m_config.theme);
        applyLanguage(oldLanguage);
    }
}

// Open the model management page (latest model list from Hugging Face)
void MainWindow::onManageModels() {
    if (isModelBusy() || m_generating || m_compressing) {
        return; // The button is disabled, but guard against programmatic triggers
    }
    ModelManageDialog dlg(m_config, this);
    connect(&dlg, &ModelManageDialog::modelDownloaded, this, [this](const QString & localPath) {
        ui.modelPath->setText(localPath); // Set as the current model once the download completes
        QSettings().setValue("model/lastPath", localPath);
        prefillMmprojForModel();
        statusBar()->showMessage(I18n::t("已设为当前模型：%1（点击「加载模型」开始使用）").arg(localPath), 8000);
        if (qEnvironmentVariableIsSet("QLLAMA_DUMP_GEOMETRY")) {
            qInfo().noquote() << "MODELPATH SET:" << ui.modelPath->text();
        }
    });
    // Debug/screenshot: QLLAMA_MODELS_SCREENSHOT=<path> captures the page once the list has
    // loaded, then exits the app (used to refresh the README screenshots).
    const bool modelsScreenshot = qEnvironmentVariableIsSet("QLLAMA_MODELS_SCREENSHOT");
    if (modelsScreenshot) {
        QTimer::singleShot(6000, &dlg, [&dlg] {
            dlg.grab().save(qEnvironmentVariable("QLLAMA_MODELS_SCREENSHOT"));
            dlg.accept();
        });
    }
    dlg.exec();
    if (modelsScreenshot) {
        close(); // Stop the worker thread through closeEvent before quitting
        QCoreApplication::exit(0);
    }
}

// If the model's directory contains a projector GGUF (its name contains "mmproj"), auto-fill
// the projection model path. Names vary ("mmproj*.gguf", "<model>.mmproj-*.gguf", ...), so the
// whole file name is searched rather than only the prefix.
// A user-specified path is never overwritten; an auto-detected value is cleared when switching to a model without mmproj,
// so a stale projection model cannot make the new model fail to load.
void MainWindow::prefillMmprojForModel() {
    if (!m_config.chat.mmprojPath.empty() && !m_mmprojAutoDetected) {
        return; // Already user-specified
    }
    const QString mmproj = findMmprojForModel(ui.modelPath->text());
    if (!mmproj.isEmpty()) {
        m_config.chat.mmprojPath = mmproj.toStdString();
        m_mmprojAutoDetected = true;
    } else if (m_mmprojAutoDetected) {
        m_config.chat.mmprojPath.clear();
        m_mmprojAutoDetected = false;
    }
}

void MainWindow::onLoadModel() {
    if (m_modelState != ModelState::Idle || m_generating || m_compressing) {
        return;
    }
    const QString path = ui.modelPath->text().trimmed();
    if (path.isEmpty()) {
        return;
    }
    if (!QFileInfo::exists(path)) {
        QMessageBox::warning(this, I18n::t("错误"), I18n::t("模型文件不存在：\n%1").arg(path));
        return;
    }
    prefillMmprojForModel();
    if (!m_selfTest) {
        QSettings().setValue("model/lastPath", path); // Self-test must not pollute the user's real config
    }
    m_modelHasVision = false; // Multimodal sending is disallowed until loading completes
    setModelState(ModelState::Loading);
    setStatusDot(ui.statusDot, "loading"); // Loading
    statusBar()->showMessage(I18n::t("正在加载模型，请稍候……"));
    m_worker->resetStop(); // Must be cleared synchronously before the task is queued, so a stale stop flag cannot swallow this load
    emit loadRequested(path, m_config.chat);
}

void MainWindow::onUnloadModel() {
    if (m_modelState != ModelState::Loaded || m_generating || m_compressing) {
        return;
    }
    setModelState(ModelState::Unloading);
    setStatusDot(ui.statusDot, "loading");
    statusBar()->showMessage(I18n::t("正在卸载模型……"));
    emit unloadRequested();
}

void MainWindow::onSend() {
    const QString text = ui.input->toPlainText().trimmed();
    const bool hasImages = !m_attachedImages.isEmpty();
    // The worker thread is busy during compression: reject sends even if Enter bypasses the disabled send button,
    // otherwise the compression callback would rebuild the document and destroy the freshly created streaming anchors.
    if ((text.isEmpty() && !hasImages) || m_generating || m_compressing
        || !isModelLoaded()) {
        return;
    }
    for (const QString & path : m_attachedImages) {
        if (!QFileInfo::exists(path)) {
            QMessageBox::warning(this, I18n::t("无法发送图片"),
                                 I18n::t("图片文件不存在或已被移动：\n%1").arg(path));
            return;
        }
    }
    if (hasImages && !m_modelHasVision) {
        const QString msg = I18n::t("当前模型未加载 mmproj 投影模型，无法处理图片。\n请选择投影模型后重新加载。");
        if (m_selfTest) {
            selfTestFinish(false, msg);
        } else {
            QMessageBox::warning(this, I18n::t("无法发送图片"), msg);
        }
        return;
    }

    // Image message: content = one <__media__> marker per image + the text
    QString content = text;
    for (int i = 0; i < m_attachedImages.size(); i++) {
        content = QStringLiteral("<__media__>") + content;
    }

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    ChatMessage userMsg{"user", content.toStdString()};
    userMsg.timestampMs = nowMs;
    for (const QString & p : m_attachedImages) {
        userMsg.imagePaths.push_back(p.toStdString());
    }

    m_history.append(userMsg);
    appendUserMessage(text, m_attachedImages, nowMs, m_history.size() - 1);
    m_attachedImages.clear();
    refreshImageStrip();
    recordInputHistory(text);
    ui.input->clear();

    // Session: auto-title on the first message and persist immediately (so a crash cannot lose this question).
    // startGeneration() appends the streaming header, saves, and enqueues the request.
    autoTitleCurrentSession();
    startGeneration(buildRequestHistory());
}

// Build the request payload: optional system prompt + context summary, then the visible history.
// The worker receives a copy, so the UI can keep editing m_history while the request is queued.
QVector<ChatMessage> MainWindow::buildRequestHistory() const {
    QVector<ChatMessage> msgs;
    QString systemPrompt = m_config.systemPrompt;
    if (!m_contextSummary.isEmpty()) {
        // Summaries from old sessions may still contain image placeholders: strip them before injection, otherwise a <__media__> without
        // a matching image path makes the multimodal count check fail
        QString summary = m_contextSummary;
        summary.remove(QStringLiteral("<__media__>"));
        const QString block = I18n::t("[此前对话摘要]\n%1").arg(summary);
        systemPrompt = systemPrompt.isEmpty() ? block : systemPrompt + "\n\n" + block;
    }
    if (!systemPrompt.isEmpty()) {
        msgs.append(ChatMessage{"system", systemPrompt.toStdString()});
    }
    for (const ChatMessage & m : m_history) {
        msgs.append(m);
    }
    return msgs;
}

// Start one streaming turn on the current chat view: add the assistant header, mark the session
// dirty and persist it before the request is queued (a crash must not lose the latest edit).
void MainWindow::startGeneration(const QVector<ChatMessage> & history) {
    appendAssistantHeader(); // Records the assistant body start internally (streamed raw text, replaced with Markdown on completion)
    setGenerating(true);
    statusBar()->showMessage(I18n::t("生成中……"));
    scrollChatToBottom(); // Bring the user message and the "generating" marker into view immediately

    m_sessionDirty = true;
    // Branch requests keep the pre-branch conversation on disk as a rollback point until the reply
    // arrives. If the process crashes or the worker rejects the request, the old reply is still
    // recoverable; the success path saves the new history in onGenerationFinished().
    if (!m_branchBackupActive && !saveCurrentSession(false)) {
        QMessageBox::warning(
            this, I18n::t("会话保存失败"),
            I18n::t("本轮对话可以继续，但当前内容可能无法保存。\n"
                    "请检查磁盘空间或会话目录权限。"));
    }

    m_worker->resetStop(); // Executed in the same order as task enqueueing, so the previous round's stop flag cannot swallow this generation
    emit generateRequested(history, m_config.chat);
}

bool MainWindow::canModifyHistory() const {
    return isModelLoaded() && !m_generating && !m_compressing && !isModelBusy();
}

// Action URL for a message in the current history. The token lets the click handler verify that
// the message at this index is still the one that was rendered when the link was created.
QString MainWindow::messageActionUrl(const QString & action, int index) const {
    if (index < 0 || index >= m_history.size()) {
        return {};
    }
    return QStringLiteral("qllama://%1/%2?h=%3")
        .arg(action)
        .arg(index)
        .arg(messageLinkToken(m_history[index]));
}

// Restores the history snapshot taken before a branch truncated the conversation. Returns false
// when no snapshot was active; saveSucceeded reports whether the restored state reached disk.
bool MainWindow::restoreBranchBackup(bool & saveSucceeded) {
    saveSucceeded = false;
    if (!m_branchBackupActive) {
        return false;
    }
    m_history = m_branchBackup;
    m_sessionTitle = m_branchBackupTitle;
    m_branchBackup.clear();
    m_branchBackupTitle.clear();
    m_branchBackupActive = false;
    resetStreamingAnchors();
    rebuildChatView();
    m_sessionDirty = true;
    saveSucceeded = saveCurrentSession(false);
    return true;
}

// Message-level branch: remove the selected assistant reply and everything after it, then ask the
// model again. The KV cache still holds the prefix up to the user message, so the next prompt only
// re-decodes the final generation-prompt token instead of the whole conversation.
void MainWindow::regenerateAssistant(int messageIndex) {
    if (!canModifyHistory()) {
        statusBar()->showMessage(m_generating ? I18n::t("生成中，暂时无法修改对话")
                                              : I18n::t("请先加载模型并等待当前任务结束"),
                                 5000);
        return;
    }
    if (messageIndex < 0 || messageIndex >= m_history.size()
        || m_history[messageIndex].role != "assistant" || messageIndex == 0) {
        return;
    }
    // The prompt ends with the preceding user message: if it carries images, regeneration needs mmproj.
    const ChatMessage & prev = m_history[messageIndex - 1];
    if (prev.role == "user" && !prev.imagePaths.empty()) {
        if (!m_modelHasVision) {
            QMessageBox::warning(
                this, I18n::t("无法重新生成"),
                I18n::t("当前模型未加载 mmproj 投影模型，无法处理图片。\n请选择投影模型后重新加载。"));
            return;
        }
        // That user message becomes the last message of the request, so the worker treats a
        // missing image as an error. Validate before dropping the reply instead of failing afterwards.
        for (const std::string & path : prev.imagePaths) {
            if (!QFileInfo::exists(QString::fromStdString(path))) {
                QMessageBox::warning(
                    this, I18n::t("无法重新生成"),
                    I18n::t("这条消息引用的图片已不存在：\n%1\n请先编辑该消息并移除失效的图片。")
                        .arg(QString::fromStdString(path)));
                return;
            }
        }
    }

    const int trailing = m_history.size() - messageIndex - 1;
    if (trailing > 0
        && QMessageBox::question(
               this, I18n::t("重新生成"),
               I18n::t("重新生成这条回复会删除它之后的 %1 条消息。是否继续？").arg(trailing),
               QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) {
        return;
    }

    // Keep a snapshot so a rejected/failed request can restore the conversation instead of
    // permanently losing the old reply (and the turns that followed it).
    m_branchBackup = m_history;
    m_branchBackupTitle = m_sessionTitle;
    m_branchBackupActive = true;

    m_history.resize(messageIndex); // Drop the old reply and the turns that depended on it
    resetStreamingAnchors();
    rebuildChatView();
    m_sessionDirty = true;
    startGeneration(buildRequestHistory());
}

// Message-level edit: ask for new text, then branch from the edited message.
void MainWindow::editUserMessage(int messageIndex) {
    if (!canModifyHistory()) {
        statusBar()->showMessage(m_generating ? I18n::t("生成中，暂时无法修改对话")
                                              : I18n::t("请先加载模型并等待当前任务结束"),
                                 5000);
        return;
    }
    if (messageIndex < 0 || messageIndex >= m_history.size()
        || m_history[messageIndex].role != "user") {
        return;
    }

    const int following = m_history.size() - messageIndex - 1;
    if (following > 0
        && QMessageBox::question(
               this, I18n::t("编辑消息"),
               I18n::t("编辑这条消息会删除它之后的 %1 条消息，并从这条消息重新生成。是否继续？")
                   .arg(following),
               QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) {
        return;
    }

    QString content = QString::fromStdString(m_history[messageIndex].content);
    content.remove(QStringLiteral("<__media__>")); // Markers are display-invisible; rebuild them from imagePaths
    bool ok = false;
    const QString edited = QInputDialog::getMultiLineText(
        this, I18n::t("编辑消息"), I18n::t("修改后将从这条消息重新生成，后续回复会被替换。"),
        content.trimmed(), &ok);
    if (!ok) {
        return;
    }
    applyUserMessageEdit(messageIndex, edited);
}

// Apply an edited user message: drop it and everything after it, preserve still-valid images,
// rebuild the view and regenerate. The KV cache can reuse everything before the edited text.
void MainWindow::applyUserMessageEdit(int messageIndex, const QString & text) {
    if (!canModifyHistory() || messageIndex < 0 || messageIndex >= m_history.size()
        || m_history[messageIndex].role != "user") {
        return;
    }

    const ChatMessage original = m_history[messageIndex];
    // Drop images that were moved/deleted: the edited message becomes the last message of the
    // request, and a missing "current" image would make every subsequent generation fail.
    std::vector<std::string> keptImages;
    int missingImages = 0;
    for (const std::string & path : original.imagePaths) {
        if (QFileInfo::exists(QString::fromStdString(path))) {
            keptImages.push_back(path);
        } else {
            missingImages++;
        }
    }

    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty() && keptImages.empty()) {
        QMessageBox::warning(this, I18n::t("编辑消息"), I18n::t("消息内容不能为空。"));
        return;
    }
    if (!keptImages.empty() && !m_modelHasVision) {
        QMessageBox::warning(
            this, I18n::t("无法发送图片"),
            I18n::t("当前模型未加载 mmproj 投影模型，无法处理图片。\n请选择投影模型后重新加载。"));
        return;
    }
    if (missingImages > 0) {
        QMessageBox::warning(this, I18n::t("编辑消息"),
                             I18n::t("%1 张图片已不存在，将被忽略。").arg(missingImages));
    }

    QString newContent = trimmed;
    for (size_t i = 0; i < keptImages.size(); i++) {
        newContent.prepend(QStringLiteral("<__media__>"));
    }

    // Keep a snapshot so a rejected/failed request can restore the original message and everything
    // after it instead of permanently losing the old branch.
    m_branchBackup = m_history;
    m_branchBackupTitle = m_sessionTitle;
    m_branchBackupActive = true;

    m_history.resize(messageIndex); // Drop the old version and everything after it
    ChatMessage editedMsg = original;
    editedMsg.content = newContent.toStdString();
    editedMsg.imagePaths = keptImages;
    if (editedMsg.timestampMs <= 0) {
        editedMsg.timestampMs = QDateTime::currentMSecsSinceEpoch();
    }
    m_history.append(editedMsg);
    recordInputHistory(trimmed); // An edited prompt counts as sent; image-only edits are skipped
    if (messageIndex == 0 && !m_titleManual) {
        m_sessionTitle.clear(); // The auto title is derived from the first user message
    }

    resetStreamingAnchors();
    rebuildChatView();
    autoTitleCurrentSession();
    m_sessionDirty = true;
    startGeneration(buildRequestHistory());
}

// QTextBrowser anchor handler: qllama://edit/<index>?h=<token> and
// qllama://regenerate/<index>?h=<token> are message actions; every other link keeps the previous
// behavior and opens externally.
void MainWindow::onChatAnchorClicked(const QUrl & url) {
    if (url.scheme() == QStringLiteral("qllama")) {
        const QString action = url.host();
        if (action != QStringLiteral("edit") && action != QStringLiteral("regenerate")) {
            return;
        }
        bool ok = false;
        const int index = url.path().mid(1).toInt(&ok);
        const QString token = QUrlQuery(url).queryItemValue(QStringLiteral("h"));
        // The document may have been rebuilt (compression, theme/language switch, restored branch)
        // between rendering the link and the click. Only act when the message at this index is the
        // exact message the link was created for.
        if (!ok || index < 0 || index >= m_history.size() || token.isEmpty()
            || token != messageLinkToken(m_history[index])) {
            statusBar()->showMessage(I18n::t("对话已更新，请重新点击消息操作"), 5000);
            return;
        }
        if (action == QStringLiteral("edit")) {
            editUserMessage(index);
        } else {
            regenerateAssistant(index);
        }
        return;
    }
    if (url.scheme().isEmpty()) {
        // In-document anchors: scroll instead of asking the browser to open a relative URL
        if (url.hasFragment()) {
            ui.chatView->scrollToAnchor(url.fragment());
        }
        return;
    }
    QDesktopServices::openUrl(url);
}

void MainWindow::onStop() {
    emit stopRequested(); // DirectConnection; takes effect immediately in the generation loop / load progress callbacks
    statusBar()->showMessage(m_modelState == ModelState::Loading
                                 ? I18n::t("正在取消加载模型……")
                                 : I18n::t("正在停止……"));
}

void MainWindow::onClearChat() {
    // Clearing during generation/compression/loading would destroy the streaming anchors and compression counters; ignore it
    if (m_generating || m_compressing || isModelBusy()) {
        return;
    }
    m_history.clear();
    m_inputHistory.clear();
    resetInputHistory();
    m_contextSummary.clear();
    m_pendingCompressCount = 0;
    // All old position offsets become invalid after clearing the document; reset the streaming anchor fields
    resetStreamingAnchors();
    ui.chatView->clear();
    appendChatHtml(welcomeHtml());
    updateContextLabel(0, m_ctxCapacity); // Chat cleared; the next generation recomputes everything
    updateCompressButton();
    if (m_sessionPersisted) {
        // Persisted session: overwrite the file after clearing (keep the session entry)
        m_sessionDirty = true;
        saveCurrentSession();
    } else {
        // Empty session never persisted: keep the “unpersisted” state; on leave, startNewSession/switchToSession
        // removes the index entry automatically, avoiding an empty session after every new-chat + clear.
        m_sessionDirty = false;
    }
}

void MainWindow::onAddImages() {
    const QStringList paths = QFileDialog::getOpenFileNames(this, I18n::t("选择图片"), QDir::homePath(),
        I18n::t("图片 (*.png *.jpg *.jpeg *.bmp *.gif);;所有文件 (*)"));
    for (const QString & p : paths) {
        if (!m_attachedImages.contains(p)) {
            m_attachedImages.append(p);
        }
    }
    refreshImageStrip();
}

// —— Session management ——

// Initialize the session sidebar: restore layout state, connect signals, restore the last session or create one.
// With persist=false (self-test/config screenshot), use in-memory sessions only and never read or write user data.
void MainWindow::initSessions(bool persist) {
    m_sessionPersist = persist;

    // Sidebar visibility and splitter widths
    QSettings settings;
    ui.sessionPanel->setVisible(settings.value("ui/sessionPanelVisible", true).toBool());
    const QByteArray splitterState = settings.value("ui/splitterState").toByteArray();
    if (splitterState.isEmpty() || !ui.splitter->restoreState(splitterState)) {
        ui.splitter->setSizes({210, 940});
    }
    ui.splitter->setStretchFactor(0, 0);
    ui.splitter->setStretchFactor(1, 1);

    connect(ui.newSessionBtn, &QPushButton::clicked, this, &MainWindow::onNewSession);
    connect(ui.toggleSessionBtn, &QPushButton::clicked, this, &MainWindow::onToggleSessionPanel);
    connect(ui.sessionList, &QListWidget::currentRowChanged, this, &MainWindow::onSessionActivated);
    ui.sessionList->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(ui.sessionList, &QListWidget::customContextMenuRequested,
            this, &MainWindow::onSessionContextMenu);
    updateSessionPanelButton();

    if (!m_sessionPersist) {
        m_currentSessionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        m_sessionPersisted = false;
        SessionMeta meta;
        meta.id        = m_currentSessionId;
        meta.createdAt = meta.updatedAt = QDateTime::currentDateTime();
        m_store.addOrUpdateMeta(meta);
        refreshSessionList();
        rebuildChatView();
        return;
    }

    m_store.reload();
    refreshSessionList();

    // Restore the last opened session; on failure fall back to the most recent session, then create a new one
    const QString lastId = settings.value("session/lastId").toString();
    bool restored = !lastId.isEmpty() && switchToSession(lastId);
    if (!restored && !m_store.sessions().isEmpty()) {
        restored = switchToSession(m_store.sessions().first().id);
    }
    if (!restored) {
        startNewSession();
    }
    qInfo().noquote() << "SESSIONS: directory" << m_store.dir() << "sessions:" << m_store.sessions().size()
                      << "current:" << m_currentSessionId;
}

void MainWindow::refreshSessionList() {
    const QString selectedId = m_currentSessionId;
    ui.sessionList->blockSignals(true);
    ui.sessionList->clear();
    int selectedRow = -1;
    int row = 0;
    for (const SessionMeta & meta : m_store.sessions()) {
        auto * item = new QListWidgetItem(Theme::icon("message-circle"), sessionDisplayTitle(meta));
        item->setData(Qt::UserRole, meta.id);
        item->setToolTip(meta.updatedAt.isValid()
                             ? meta.updatedAt.toString(QStringLiteral("yyyy-MM-dd HH:mm"))
                             : QString());
        ui.sessionList->addItem(item);
        if (meta.id == selectedId) {
            selectedRow = row;
        }
        row++;
    }
    if (selectedRow >= 0) {
        ui.sessionList->setCurrentRow(selectedRow);
    }
    ui.sessionList->blockSignals(false);
}

bool MainWindow::startNewSession() {
    const QString oldId = m_currentSessionId;
    // Persist the old session first if it has unsaved changes; on failure cancel the new session so the in-memory conversation is not overwritten
    if (!saveCurrentSession()) {
        return false;
    }
    // If the old session is an empty session "created but never sent a message", remove it from the list on leave to avoid an unopenable ghost entry
    if (m_sessionPersist && !oldId.isEmpty() && !m_sessionPersisted) {
        m_store.remove(oldId);
    }

    m_currentSessionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_sessionPersisted = false;
    m_sessionTitle.clear();
    m_titleManual    = false;
    m_sessionDirty   = false;
    m_history.clear();
    m_inputHistory.clear();
    resetInputHistory();
    m_contextSummary.clear();
    m_pendingCompressCount = 0;
    resetStreamingAnchors();
    m_attachedImages.clear();
    refreshImageStrip();

    SessionMeta meta;
    meta.id        = m_currentSessionId;
    meta.createdAt = meta.updatedAt = QDateTime::currentDateTime();
    m_store.addOrUpdateMeta(meta);
    refreshSessionList();
    updateContextLabel(0, m_ctxCapacity);
    updateCompressButton();
    rebuildChatView();
    if (m_sessionPersist) {
        QSettings().setValue("session/lastId", m_currentSessionId);
    }
    return true;
}

bool MainWindow::switchToSession(const QString & id) {
    if (id.isEmpty()) {
        return false;
    }
    if (id == m_currentSessionId) {
        if (m_sessionPersist) {
            QSettings().setValue("session/lastId", id);
        }
        return true;
    }
    const QString oldId = m_currentSessionId;
    // On save failure (disk full / permission issues), cancel the switch and keep the current conversation fully in memory
    if (!saveCurrentSession()) {
        return false;
    }

    Session session;
    if (!m_store.load(id, session)) {
        return false;
    }
    // Target session loaded successfully; now remove the old session's never-persisted empty entry
    if (m_sessionPersist && !oldId.isEmpty() && !m_sessionPersisted) {
        m_store.remove(oldId);
    }
    m_currentSessionId = id;
    m_sessionPersisted = true;
    m_sessionTitle     = session.meta.title;
    m_titleManual      = session.titleManual;
    m_sessionDirty     = false;
    m_history          = session.messages;
    m_inputHistory     = session.inputHistory;
    resetInputHistory();
    m_contextSummary   = session.contextSummary;
    m_pendingCompressCount = 0;
    resetStreamingAnchors();
    // Attached images are input state and do not carry over across session switches
    m_attachedImages.clear();
    refreshImageStrip();

    refreshSessionList();
    updateContextLabel(0, m_ctxCapacity); // The KV cache is fully recomputed after switching
    updateCompressButton();
    rebuildChatView();
    if (m_sessionPersist) {
        QSettings().setValue("session/lastId", id);
    }
    return true;
}

bool MainWindow::saveCurrentSession(bool showError) {
    if (!m_sessionPersist || !m_sessionDirty || m_currentSessionId.isEmpty()) {
        return true;
    }
    Session session = currentSessionSnapshot();
    SessionMeta old;
    if (m_store.meta(m_currentSessionId, old)) {
        session.meta.createdAt = old.createdAt; // Preserve the original creation time
    }
    if (m_store.save(session)) {
        m_sessionDirty = false;
        m_sessionPersisted = true;
        refreshSessionList();
        qInfo().noquote() << "SESSIONS: saved" << m_currentSessionId
                          << m_history.size() << "条消息";
        return true;
    }

    statusBar()->showMessage(I18n::t("会话保存失败"), 5000);
    if (showError) {
        QMessageBox::warning(
            this, I18n::t("会话保存失败"),
            I18n::t("无法保存当前对话。\n请检查磁盘空间或会话目录权限。"));
    }
    return false;
}

Session MainWindow::currentSessionSnapshot() const {
    Session session;
    session.meta.id        = m_currentSessionId;
    session.meta.title     = m_sessionTitle;
    session.meta.createdAt = QDateTime::currentDateTime();
    session.meta.updatedAt = QDateTime::currentDateTime();
    session.titleManual    = m_titleManual;
    session.contextSummary = m_contextSummary;
    session.messages       = m_history;
    session.inputHistory   = m_inputHistory;
    return session;
}

// Auto-generate the session title from the first user message (never overwrite after a manual rename)
void MainWindow::autoTitleCurrentSession() {
    if (m_titleManual || !m_sessionTitle.isEmpty() || m_history.size() != 1) {
        return;
    }
    QString title = QString::fromStdString(m_history.first().content);
    title.remove(QStringLiteral("<__media__>")); // Image markers do not go into the title
    title = title.simplified();
    if (title.isEmpty()) {
        title = I18n::t("图片对话");
    }
    if (title.size() > 24) {
        title = title.left(24) + QStringLiteral("…");
    }
    m_sessionTitle = title;

    SessionMeta meta;
    if (m_store.meta(m_currentSessionId, meta)) {
        meta.title     = title;
        meta.updatedAt = QDateTime::currentDateTime();
        m_store.addOrUpdateMeta(meta);
    }
}

void MainWindow::renameSession(const QString & id) {
    if (id.isEmpty()) {
        return;
    }
    QString oldTitle;
    if (id == m_currentSessionId) {
        oldTitle = m_sessionTitle;
    } else {
        SessionMeta meta;
        if (m_store.meta(id, meta)) {
            oldTitle = meta.title;
        }
    }

    bool ok = false;
    const QString title = QInputDialog::getText(this, I18n::t("重命名对话"), I18n::t("对话名称"),
                                                QLineEdit::Normal, oldTitle, &ok)
                              .trimmed();
    if (!ok || title.isEmpty()) {
        return;
    }

    if (id == m_currentSessionId) {
        m_sessionTitle = title;
        m_titleManual  = true;
        m_sessionDirty = true;
        saveCurrentSession();
        return;
    }

    Session session;
    if (!m_store.load(id, session)) {
        return;
    }
    session.meta.title     = title;
    session.meta.updatedAt = QDateTime::currentDateTime();
    session.titleManual    = true;
    if (!m_store.save(session)) {
        QMessageBox::warning(
            this, I18n::t("会话保存失败"),
            I18n::t("无法保存当前对话。\n请检查磁盘空间或会话目录权限。"));
        return;
    }
    refreshSessionList();
}

void MainWindow::deleteSession(const QString & id) {
    if (id.isEmpty()) {
        return;
    }
    QString title;
    if (id == m_currentSessionId) {
        title = m_sessionTitle;
    } else {
        SessionMeta meta;
        if (m_store.meta(id, meta)) {
            title = sessionDisplayTitle(meta);
        }
    }
    if (title.isEmpty()) {
        title = I18n::t("新对话");
    }

    const auto ret = QMessageBox::question(
        this, I18n::t("删除对话"),
        I18n::t("确定要删除对话“%1”吗？此操作不可恢复。").arg(title),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (ret != QMessageBox::Yes) {
        return;
    }
    if (!m_store.remove(id)) {
        QMessageBox::warning(this, I18n::t("删除对话"), I18n::t("无法删除对话：%1").arg(id));
        return;
    }

    if (id != m_currentSessionId) {
        refreshSessionList();
        return;
    }

    // Deleting the current session: clear in-memory state, then switch to the most recent remaining session, or create a new one if none remains
    m_currentSessionId.clear();
    m_sessionDirty = false;
    m_sessionPersisted = false;
    m_history.clear();
    m_contextSummary.clear();
    resetStreamingAnchors();
    m_attachedImages.clear();
    refreshImageStrip();
    if (!m_store.sessions().isEmpty() && switchToSession(m_store.sessions().first().id)) {
        return;
    }
    startNewSession();
}

void MainWindow::exportSession(const QString & id) {
    if (id.isEmpty()) {
        return;
    }
    Session session;
    if (id == m_currentSessionId) {
        session = currentSessionSnapshot();
        SessionMeta old;
        if (m_store.meta(id, old)) {
            session.meta.createdAt = old.createdAt;
        }
    } else if (!m_store.load(id, session)) {
        QMessageBox::warning(this, I18n::t("导出失败"), I18n::t("无法读取会话：%1").arg(id));
        return;
    }

    QString name = session.meta.title.isEmpty() ? QStringLiteral("qllama-chat") : session.meta.title;
    name.replace(QRegularExpression(QStringLiteral("[\\\\/:*?\"<>|\\n\\r\\t]")), "_");
    name = name.left(60);

    const QString mdFilter   = I18n::t("Markdown 文件 (*.md)");
    const QString jsonFilter = I18n::t("JSON 文件 (*.json)");
    QString selectedFilter;
    QString path = QFileDialog::getSaveFileName(
        this, I18n::t("导出对话"), QDir::home().filePath(name + ".md"),
        mdFilter + ";;" + jsonFilter, &selectedFilter);
    if (path.isEmpty()) {
        return;
    }

    // Honor the user-selected filter and append the extension automatically
    const bool json = selectedFilter == jsonFilter;
    if (json && !path.endsWith(".json", Qt::CaseInsensitive)) {
        path += ".json";
    } else if (!json && !path.endsWith(".md", Qt::CaseInsensitive)) {
        path += ".md";
    }

    QString err;
    const bool ok = json ? m_store.exportJson(session, path, &err)
                         : m_store.exportMarkdown(session, path, &err);
    if (!ok) {
        QMessageBox::warning(this, I18n::t("导出失败"), err);
        return;
    }
    statusBar()->showMessage(I18n::t("已导出：%1").arg(path), 5000);
}

void MainWindow::onNewSession() {
    if (m_generating || m_compressing || isModelBusy()) {
        return;
    }
    startNewSession();
}

void MainWindow::onSessionActivated(int row) {
    if (row < 0 || m_generating || m_compressing || isModelBusy()) {
        return;
    }
    const QListWidgetItem * item = ui.sessionList->item(row);
    if (!item) {
        return;
    }
    const QString id = item->data(Qt::UserRole).toString();
    if (id.isEmpty() || id == m_currentSessionId) {
        return;
    }
    if (!switchToSession(id)) {
        refreshSessionList();
        statusBar()->showMessage(I18n::t("无法打开会话"), 5000);
    }
}

void MainWindow::onSessionContextMenu(const QPoint & pos) {
    const QListWidgetItem * item = ui.sessionList->itemAt(pos);
    if (!item) {
        return;
    }
    const QString id = item->data(Qt::UserRole).toString();

    QMenu menu(this);
    QAction * renameAct = menu.addAction(I18n::t("重命名"));
    QAction * exportAct = menu.addAction(I18n::t("导出…"));
    menu.addSeparator();
    QAction * deleteAct = menu.addAction(I18n::t("删除"));
    QAction * chosen = menu.exec(ui.sessionList->viewport()->mapToGlobal(pos));

    if (chosen == renameAct) {
        renameSession(id);
    } else if (chosen == exportAct) {
        exportSession(id);
    } else if (chosen == deleteAct) {
        deleteSession(id);
    }
}

void MainWindow::onToggleSessionPanel() {
    // Use isHidden() rather than isVisible(): the latter is always false while the window has not been shown
    const bool visible = ui.sessionPanel->isHidden();
    ui.sessionPanel->setVisible(visible);
    updateSessionPanelButton();
    QSettings().setValue("ui/sessionPanelVisible", visible);
}

void MainWindow::updateSessionPanelButton() {
    ui.toggleSessionBtn->setToolTip(
        ui.sessionPanel->isHidden() ? I18n::t("显示对话列表") : I18n::t("隐藏对话列表"));
}

void MainWindow::resetStreamingAnchors() {
    m_assistantStartPos     = -1;
    m_assistantHeaderStart  = -1;
    m_assistantHeaderEnd    = -1;
    m_assistantTimestampMs  = 0;
}

QString MainWindow::sessionDisplayTitle(const SessionMeta & meta) const {
    return meta.title.isEmpty() ? I18n::t("新对话") : meta.title;
}

// Rebuild the image thumbnail strip (click a thumbnail to remove it)
void MainWindow::refreshImageStrip() {
    while (QLayoutItem * item = ui.imageStrip->takeAt(0)) {
        if (QWidget * w = item->widget()) {
            w->deleteLater();
        }
        delete item;
    }
    for (int i = 0; i < m_attachedImages.size(); i++) {
        const QString & path = m_attachedImages[i];
        auto * btn = new QPushButton;
        const QPixmap pm(path);
        btn->setIcon(QIcon(pm.isNull() ? QPixmap()
                                       : pm.scaled(56, 56, Qt::KeepAspectRatio, Qt::SmoothTransformation)));
        btn->setIconSize(QSize(56, 56));
        btn->setFixedSize(72, 72);
        btn->setObjectName("thumbBtn");
        btn->setToolTip(I18n::t("点击移除：%1").arg(path));
        const int idx = i;
        connect(btn, &QPushButton::clicked, this, [this, idx] {
            m_attachedImages.removeAt(idx);
            refreshImageStrip();
        });
        ui.imageStrip->addWidget(btn);
    }
    ui.imageStrip->addStretch(1);
    ui.imageScrollArea->setVisible(!m_attachedImages.isEmpty());
    updateSendButton(); // Image-only messages must also have a usable send button
}

// —— Worker thread callbacks ——
void MainWindow::onModelLoaded(const QString & info, bool hasVision) {
    m_modelHasVision = hasVision;
    setModelState(ModelState::Loaded);
    setStatusDot(ui.statusDot, "ok"); // Loaded
    QString summary = I18n::t("已加载 %1%2 · 上下文 %3 · 温度 %4")
                          .arg(info, hasVision ? I18n::t(" · 多模态") : QString())
                          .arg(m_config.chat.n_ctx)
                          .arg(m_config.chat.temperature, 0, 'f', 2);
    statusBar()->showMessage(summary);
    if (m_selfTest && !m_closing) {
        qInfo().noquote() << "SELFTEST model loaded:" << info << "multimodal:" << hasVision;
        QTimer::singleShot(500, this, [this] {
            const QString prompt = m_selfTestPrompt.isEmpty()
                                       ? QStringLiteral("请用 Markdown 回复：一个标题、一个列表和一段代码")
                                       : m_selfTestPrompt;
            for (const QString & img : m_selfTestImages) {
                if (!img.isEmpty() && !m_attachedImages.contains(img)) {
                    m_attachedImages.append(img); // Attach the image to the first round
                }
            }
            if (!m_selfTestImages.isEmpty()) {
                refreshImageStrip();
            }
            selfTestAsk(prompt);
        });
    }
}

void MainWindow::onModelLoadFailed(const QString & err) {
    // LlamaChat::load() unloads the old model before loading, so on failure the UI must sync to the
    // "no model" state; otherwise send/unload/compress buttons stay enabled and hit null-pointer paths.
    m_modelHasVision = false;
    setModelState(ModelState::Idle);
    updateContextLabel(0, 0);
    setStatusDot(ui.statusDot, "error"); // Load failed
    statusBar()->showMessage(I18n::t("模型加载失败"));
    if (!m_closing) {
        QMessageBox::critical(this, I18n::t("加载失败"), err);
        if (m_selfTest) {
            selfTestFinish(false, "model load failed: " + err);
        }
    }
}

void MainWindow::onModelLoadCancelled() {
    // User clicked stop during loading (or closed the window): return to the stable "no model" state
    m_modelHasVision = false;
    setModelState(ModelState::Idle);
    updateContextLabel(0, 0);
    setStatusDot(ui.statusDot, "idle");
    statusBar()->showMessage(I18n::t("已取消加载模型"));
    if (m_selfTest && !m_closing) {
        selfTestFinish(false, I18n::t("已取消加载模型"));
    }
}

void MainWindow::onModelUnloaded() {
    m_modelHasVision = false;
    setModelState(ModelState::Idle);
    updateContextLabel(0, 0);
    setStatusDot(ui.statusDot, "idle"); // Not loaded
    statusBar()->showMessage(I18n::t("未加载模型"));
}

void MainWindow::onTokenReady(const QString & piece) {
    // Streaming: append directly to the end of the document (the assistant message is always the last block)
    QTextCursor cur(ui.chatView->document());
    cur.movePosition(QTextCursor::End);
    cur.insertText(piece);
    ui.chatView->setTextCursor(cur); // Scroll to the bottom automatically
}

void MainWindow::onGenerationFinished(const QString & text, const ChatResult & result) {
    // A branch that produced no content at all (stopped before the first token, or the model
    // emitted EOG immediately) is treated as "nothing happened": keep the old reply instead of
    // replacing it with an empty assistant message.
    if (m_branchBackupActive && text.isEmpty() && result.generated_tokens == 0) {
        finishAssistantHeader();
        bool saved = false;
        restoreBranchBackup(saved);
        appendChatHtml(QStringLiteral(
            "<div style=\"color:%1;font-size:11px;margin:6px 0 14px 0;\">%2</div>")
            .arg(Theme::css(Theme::palette().monitorWarn),
                 I18n::t("未生成任何内容，已恢复修改前的对话。")));
        setGenerating(false);
        statusBar()->showMessage(saved ? I18n::t("未生成回复，已恢复修改前的对话")
                                       : I18n::t("未生成回复，已恢复修改前的对话，但会话保存失败"),
                                 saved ? 5000 : 8000);
        scrollChatToBottom();
        if (m_selfTest && !m_closing) {
            selfTestFinish(false, "branch produced no reply");
        }
        return;
    }

    // The branch (if any) is committed: the request completed, so the old reply is intentionally gone.
    m_branchBackup.clear();
    m_branchBackupTitle.clear();
    m_branchBackupActive = false;

    // The reply about to be appended becomes m_history[m_history.size()]; give its header the
    // regenerate action for that index. On failure no message is appended, so no action is added.
    ChatMessage assistantMsg{"assistant", text.toStdString()};
    assistantMsg.timestampMs = m_assistantTimestampMs > 0
                                   ? m_assistantTimestampMs
                                   : QDateTime::currentMSecsSinceEpoch();
    const QString actionUrl = QStringLiteral("qllama://regenerate/%1?h=%2")
                                  .arg(m_history.size())
                                  .arg(messageLinkToken(assistantMsg));
    finishAssistantHeader(actionUrl); // Remove the "generating" marker

    // Replace the streamed raw text (everything from the start position to the end of the document) with Markdown rendering;
    // the assistant message is left-aligned: the bubble hugs the content width
    QTextCursor cur(ui.chatView->document());
    const int docEnd = ui.chatView->document()->characterCount() - 1;
    if (m_assistantStartPos >= 0 && m_assistantStartPos <= docEnd) {
        cur.setPosition(m_assistantStartPos);
        cur.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
        cur.removeSelectedText();
        if (!text.isEmpty()) {
            cur.insertHtml(assistantBubbleHtml(Markdown::toHtml(text)));
        }
    } else if (!text.isEmpty()) {
        // Fallback: the start position is invalid (e.g. the chat was cleared during generation); append directly
        cur.movePosition(QTextCursor::End);
        cur.insertText(text);
    }
    m_assistantStartPos = -1;

    // Always append the assistant message (including empty replies) to keep the conversation history symmetric; empty content is skipped when rendering.
    // Reuse the header creation timestamp so rebuilding the chat does not turn it into "current time".
    m_history.append(assistantMsg);
    m_assistantTimestampMs = 0;
    // Stats line (replaces the divider): generated tokens, speed, tokens decoded this round
    const QString statLine = I18n::t("生成 %1 token · %2 tok/s · 本轮解码 %3 token")
                                 .arg(result.generated_tokens)
                                 .arg(result.tokens_per_sec, 0, 'f', 1)
                                 .arg(result.prompt_tokens);
    appendChatHtml(QStringLiteral(
        "<div style=\"color:%1;font-size:11px;margin:4px 0 14px 0;\">%2</div>")
        .arg(Theme::css(Theme::palette().statText), statLine));
    setGenerating(false);
    const QString stats = I18n::t("解码 %1 token · 生成 %2 token · %3 tok/s")
                              .arg(result.prompt_tokens)
                              .arg(result.generated_tokens)
                              .arg(result.tokens_per_sec, 0, 'f', 1);
    statusBar()->showMessage(stats);
    // Context trimming / truncation notice
    if (result.omitted_messages > 0) {
        appendChatHtml(QStringLiteral(
            "<div style=\"color:%1;font-size:11px;margin:-6px 0 14px 0;\">%2</div>")
            .arg(Theme::css(Theme::palette().monitorWarn),
                 I18n::t("已省略较早的 %1 条消息以适配上下文（界面仍保留显示）")
                     .arg(result.omitted_messages)));
        statusBar()->showMessage(
            I18n::t("上下文已满：本次发送省略了 %1 条较早消息").arg(result.omitted_messages), 8000);
    }
    if (result.context_limit_reached) {
        appendChatHtml(QStringLiteral(
            "<div style=\"color:%1;font-size:11px;margin:-6px 0 14px 0;\">%2</div>")
            .arg(Theme::css(Theme::palette().monitorWarn),
                 I18n::t("已达上下文上限，回复被截断")));
    }
    if (result.missing_images > 0) {
        // When a historical image was moved/deleted, skip just that image instead of failing the whole turn
        appendChatHtml(QStringLiteral(
            "<div style=\"color:%1;font-size:11px;margin:-6px 0 14px 0;\">%2</div>")
            .arg(Theme::css(Theme::palette().monitorWarn),
                 I18n::t("已忽略 %1 张无法读取的历史图片").arg(result.missing_images)));
    }
    ui.input->setFocus();
    scrollChatToBottom(); // Scroll to the bottom after Markdown replacement + stats line append

    // The assistant reply is now in history: persist it. During shutdown, closeEvent saves uniformly and handles failures,
    // avoiding a second "session save failed" dialog inside the event pump.
    m_sessionDirty = true;
    saveCurrentSession(!m_closing);

    if (m_selfTest && !m_closing) {
        m_selfTestTurn++;
        qInfo().noquote() << QString("SELFTEST turn %1: decoded %2 tokens · generated %3 tokens · %4 tok/s")
                                 .arg(m_selfTestTurn)
                                 .arg(result.prompt_tokens)
                                 .arg(result.generated_tokens)
                                 .arg(result.tokens_per_sec, 0, 'f', 1);
        qInfo().noquote() << "SELFTEST reply:" << text;
        if (m_selfTestTurn == 1) {
            // Debug: with QLLAMA_TEST_LANG_SWITCH=en|zh, switch language between the two rounds
            const QByteArray switchLang = qgetenv("QLLAMA_TEST_LANG_SWITCH");
            if (!switchLang.isEmpty()) {
                applyLanguage(QString::fromUtf8(switchLang));
                qInfo().noquote() << "LANGSWITCH:" << m_config.language;
            }
            // Debug: with QLLAMA_TEST_THEME_SWITCH=<light|dark|pink>, switch theme between the two rounds,
            // verifying the full path of "live switching + rebuilding the chat with the new palette"
            const QByteArray switchTo = qgetenv("QLLAMA_TEST_THEME_SWITCH");
            if (!switchTo.isEmpty()) {
                Theme::apply(QString::fromUtf8(switchTo));
                m_config.theme = Theme::currentName();
                refreshIcons();
                rebuildChatView();
                qInfo().noquote() << "THEMESWITCH:" << m_config.theme;
            }
            // Debug: with QLLAMA_TEST_REGENERATE=1, exercise the message-level regenerate path
            // (including the qllama:// anchor handler) before the normal follow-up rounds.
            if (qEnvironmentVariableIsSet("QLLAMA_TEST_REGENERATE")) {
                const int index = m_history.size() - 1;
                const QString href = messageActionUrl(QStringLiteral("regenerate"), index);
                qInfo().noquote() << "SELFTEST regenerate:" << index;
                QTimer::singleShot(300, this, [this, href] {
                    // No direct-call fallback: a failed real click must fail the self-test, otherwise
                    // a regression in QTextBrowser's link pipeline could hide behind the action logic.
                    if (!clickChatAnchor(ui.chatView, href)) {
                        selfTestFinish(false, "regenerate anchor not clickable: " + href);
                        return;
                    }
                    qInfo().noquote() << "SELFTEST regenerate: clicked" << href;
                });
                return;
            }
            // Debug: with QLLAMA_TEST_EDIT=1, exercise the edit branch without opening the input dialog.
            if (qEnvironmentVariableIsSet("QLLAMA_TEST_EDIT")) {
                qInfo().noquote() << "SELFTEST edit: 0";
                QTimer::singleShot(300, this, [this] {
                    applyUserMessageEdit(0, QStringLiteral("Say hello in exactly two words."));
                });
                return;
            }
            // Second round verifies incremental KV reuse for a long conversation
            QTimer::singleShot(500, this, [this] { selfTestAsk("你刚才说了什么？"); });
        } else if (m_selfTestTurn == 2) {
            // Third round verifies that the template suffix after EOG still resumes precisely with the new user message
            QTimer::singleShot(500, this, [this] { selfTestAsk("请再回答一次：第三轮"); });
        } else {
            if (qEnvironmentVariableIsSet("QLLAMA_TEST_COMPRESS")) {
                m_selfTestCompressPending = true;
                QTimer::singleShot(300, this, &MainWindow::onCompressContext);
            } else {
                QTimer::singleShot(500, this, &MainWindow::selfTestCaptureAndFinish);
            }
        }
    }
}

void MainWindow::onGenerationFailed(const QString & err) {
    finishAssistantHeader(); // Remove the "generating" marker; no history entry is created
    // On failure, discard the partial reply already streamed but not written to history, keeping UI and history consistent
    QTextCursor cur(ui.chatView->document());
    const int docEnd = ui.chatView->document()->characterCount() - 1;
    if (m_assistantStartPos >= 0 && m_assistantStartPos <= docEnd) {
        cur.setPosition(m_assistantStartPos);
        cur.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
        cur.removeSelectedText();
    }
    m_assistantStartPos = -1;
    m_assistantTimestampMs = 0;

    // A failed branch request must not permanently destroy the reply (and later turns) that the
    // user asked to replace: restore the snapshot taken before the history was truncated.
    bool restoredSaved = false;
    const bool restoredBranch = restoreBranchBackup(restoredSaved);

    QString failure = I18n::t("生成失败：%1").arg(err.toHtmlEscaped());
    if (restoredBranch) {
        failure += QStringLiteral("<br>") + I18n::t("已恢复修改前的对话。");
    }
    appendChatHtml(QStringLiteral("<div style=\"color:%1;margin:6px 0;\">%2</div>")
                            .arg(Theme::css(Theme::palette().errorText), failure));
    setGenerating(false);
    if (!restoredBranch) {
        statusBar()->showMessage(I18n::t("生成失败"));
    } else if (restoredSaved) {
        statusBar()->showMessage(I18n::t("生成失败，已恢复修改前的对话"));
    } else {
        statusBar()->showMessage(I18n::t("生成失败，已恢复修改前的对话，但会话保存失败"), 8000);
    }
    scrollChatToBottom();
    if (m_selfTest && !m_closing) {
        selfTestFinish(false, "generation failed: " + err);
    }
}

// —— Internal helpers ——
void MainWindow::setGenerating(bool on) {
    m_generating = on;
    updateActionStates();
}

void MainWindow::setCompressing(bool on) {
    m_compressing = on;
    updateActionStates();
}

void MainWindow::setModelState(ModelState state) {
    m_modelState = state;
    updateActionStates();
}

// All operations that can change model/generation/compression state refresh buttons from this single place,
// so loading, unloading, generation and compression do not each maintain their own inconsistent enable conditions.
void MainWindow::updateActionStates() {
    if (!ui.sendBtn) {
        return;
    }
    const bool busy = isModelBusy();
    const bool working = m_generating || m_compressing;
    const bool loaded = isModelLoaded();

    ui.loadBtn->setEnabled(m_modelState == ModelState::Idle && !working);
    ui.unloadBtn->setEnabled(loaded && !working);
    ui.stopBtn->setEnabled(working || m_modelState == ModelState::Loading);
    ui.configBtn->setEnabled(!busy && !working);
    ui.addImageBtn->setEnabled(!busy && !working);
    ui.browseModelBtn->setEnabled(!busy && !working);
    ui.manageModelsBtn->setEnabled(!busy && !working);
    // Lock the model path during loading/unloading/generation to avoid inconsistent state
    ui.modelPath->setEnabled(!busy && !working);
    // Disallow clear/switch/new session while busy: streaming anchors and results are bound to the current document
    ui.clearBtn->setEnabled(!busy && !working);
    ui.sessionList->setEnabled(!busy && !working);
    ui.newSessionBtn->setEnabled(!busy && !working);
    updateSendButton();
    updateCompressButton();
}

void MainWindow::updateSendButton() {
    if (!ui.sendBtn) {
        return;
    }
    const bool hasInput = !ui.input->toPlainText().trimmed().isEmpty()
                          || !m_attachedImages.isEmpty();
    ui.sendBtn->setEnabled(hasInput && isModelLoaded() && !m_generating && !m_compressing);
}

// Self-test end: take a screenshot, then follow the normal exit path
void MainWindow::selfTestCaptureAndFinish() {
    QTimer::singleShot(300, this, [this] {
        const QString shotDir = QDir::temp().absoluteFilePath("qllama_selftest_chat.png");
        const QString winDir  = QDir::temp().absoluteFilePath("qllama_selftest_win.png");
        ui.chatView->grab().save(shotDir);
        grab().save(winDir);
        selfTestFinish(true, QString("screenshots saved: %1 / %2").arg(shotDir, winDir));
    });
}

// —— Self-test mode ——
void MainWindow::selfTestAsk(const QString & prompt) {
    ui.input->setPlainText(prompt);
    onSend();
}

void MainWindow::selfTestFinish(bool ok, const QString & reason) {
    qInfo().noquote() << (ok ? "SELFTEST PASS:" : "SELFTEST FAIL:") << reason;
    const int code = ok ? 0 : 1;
    QTimer::singleShot(200, this, [this, code] {
        close();                    // Follow the normal close path (worker thread is reclaimed in closeEvent)
        QCoreApplication::exit(code);
    });
}

// Append chat HTML in a fresh, explicitly left-aligned block.
// QTextEdit::append() creates the new block from the widget's *current* cursor format: if the user
// clicked a right-aligned image/bubble, the following assistant header would inherit right alignment.
// Inserting the block ourselves keeps the chat layout independent of where the visible cursor sits.
void MainWindow::appendChatHtml(const QString & html) {
    QTextDocument * doc = ui.chatView->document();
    QTextCursor cur(doc);
    cur.movePosition(QTextCursor::End);
    if (!doc->isEmpty()) {
        QTextBlockFormat fmt;
        fmt.setAlignment(Qt::AlignLeft);
        cur.insertBlock(fmt, QTextCharFormat());
    }
    cur.insertHtml(html);
}

void MainWindow::appendUserMessage(const QString & text, const QStringList & imagePaths,
                                   qint64 timestampMs, int messageIndex) {
    // User messages right-aligned: name + avatar on the right, bubble hugging the content width.
    // Structure: one 100%-wide table; both the header row and the bubble row are right-aligned cells —
    // div text-align is unreliable in QTextDocument (when in the same block as a table it gets
    // stuffed into the shared cell structure, and alignment degrades to the bubble content width).
    const ThemePalette & t = Theme::palette();
    const QString avatar = avatarDataUri(":/assets/icons/user-white.svg",
                                         t.avatarUser1, t.avatarUser2, 128);
    const QString timeStr = messageTimeText(timestampMs);
    // messageIndex >= 0 adds an "edit" link carrying the message identity token; callers that
    // only render static content pass -1.
    const QString actionUrl = messageActionUrl(QStringLiteral("edit"), messageIndex);
    const QString action = actionUrl.isEmpty()
        ? QString()
        : QStringLiteral(" <a href=\"%1\" style=\"color:%2;text-decoration:none;font-size:11px;\">%3</a>&nbsp;")
              .arg(actionUrl, Theme::css(t.link), I18n::t("编辑"));
    const QString headerRow = QStringLiteral(
        "<tr><td align=\"right\" style=\"padding:14px 0 6px 0;\">"
        "<span style=\"color:%1;font-size:11px;\">%2</span>&nbsp;"
        "<b style=\"color:%3;\">%5</b>"
        "%6"
        "<img src=\"%4\" width=\"26\" height=\"26\" style=\"vertical-align:middle;margin-left:8px;\">"
        "</td></tr>")
        .arg(Theme::css(t.textMuted), timeStr, Theme::css(t.userName), avatar,
             I18n::t("你"), action);

    QString bodyRows;
    // Image row (right-aligned)
    if (!imagePaths.isEmpty()) {
        QString imgs;
        for (const QString & p : imagePaths) {
            const QString uri = imageDataUri(p);
            if (uri.isEmpty()) {
                continue;
            }
            imgs += QStringLiteral(
                        "<div style=\"text-align:right;\"><img src=\"%1\" "
                        "style=\"max-width:320px;border-radius:10px;margin:2px 0;\"></div>")
                        .arg(uri);
        }
        bodyRows += QStringLiteral("<tr><td align=\"right\" style=\"padding:0;\">%1</td></tr>").arg(imgs);
    }
    // Text bubble row: nested table so the bubble hugs the content width
    const QString esc = text.toHtmlEscaped().replace("\n", "<br>");
    if (!esc.isEmpty()) {
        bodyRows += QStringLiteral(
            "<tr><td align=\"right\" style=\"padding:0;\">"
            "<table cellspacing=\"0\" cellpadding=\"0\"><tr><td style=\"padding:0;\">"
            "<div style=\"background:%1;border-radius:16px 16px 4px 16px;"
            "padding:10px 14px;color:%2;\">%3</div>"
            "</td></tr></table></td></tr>")
            .arg(Theme::css(t.userBubble), Theme::css(t.userBubbleText), esc);
    }

    appendChatHtml(QStringLiteral(
        "<table width=\"100%\" cellspacing=\"0\" cellpadding=\"0\">%1%2</table>")
        .arg(headerRow, bodyRows));
}

// Scroll to the end of the chat.
// After inserting Markdown HTML / stats lines the document re-layouts asynchronously, so setting the scrollbar immediately would stop at the old maximum;
// therefore defer scrolling to the end of the event loop and call it twice to cover height changes after layout completes.
void MainWindow::scrollChatToBottom() {
    auto scrollNow = [this] {
        QScrollBar * sb = ui.chatView->verticalScrollBar();
        sb->setValue(sb->maximum());
    };
    QTimer::singleShot(0, this, scrollNow);
    QTimer::singleShot(50, this, scrollNow);
}

// Refresh the CPU/memory/GPU text in the status bar for the current language
void MainWindow::updateMonitorLabel() {
    if (!m_monitorLabel) {
        return;
    }
    const QColor na = Theme::palette().monitorNA;
    const QString dash = QStringLiteral("<span style=\"color:%1;\">—</span>").arg(Theme::css(na));
    auto fmt = [&dash](double pct) {
        return pct < 0 ? dash : coloredPct(pct);
    };
    const QString gpu = m_lastGpu >= 0 ? coloredPct(m_lastGpu) : dash;
    m_monitorLabel->setText(I18n::t("CPU %1 · 内存 %2 · GPU %3")
                                .arg(fmt(m_lastCpu), fmt(m_lastMem), gpu));
    m_monitorLabel->setToolTip(I18n::t("系统级：CPU 利用率 · 内存占用率（活动监视器口径）· GPU 利用率"));
}

// Status bar context usage: decoded tokens / n_ctx capacity (colored by usage)
void MainWindow::updateContextLabel(int used, int capacity) {
    m_ctxUsed = used;
    m_ctxCapacity = capacity;
    if (!m_contextLabel) {
        return;
    }
    if (capacity <= 0) {
        m_contextLabel->setText(I18n::t("上下文 —"));
        m_contextLabel->setToolTip(I18n::t("加载模型后显示上下文使用情况"));
        return;
    }
    const double pct = 100.0 * used / capacity;
    const ThemePalette & t = Theme::palette();
    const QColor color = pct < 50.0 ? t.monitorOk : pct < 80.0 ? t.monitorWarn : t.monitorBad;
    auto fmt = [](int n) {
        return n >= 1000 ? QStringLiteral("%1K").arg(n / 1000.0, 0, 'f', 1)
                         : QString::number(n);
    };
    m_contextLabel->setText(
        QStringLiteral("<span style=\"color:%1;\">●</span> %2")
            .arg(Theme::css(color),
                 I18n::t("上下文 %1 / %2 (%3%)")
                     .arg(fmt(used), fmt(capacity), QString::number(pct, 'f', 0))));
    m_contextLabel->setToolTip(
        I18n::t("上下文使用：已解码 %1 token / 容量 %2 token（%3%）。接近上限时请调大「上下文」或清空对话。")
            .arg(used)
            .arg(capacity)
            .arg(pct, 0, 'f', 0));
}

// —— Context summary compression ——

// Select the earliest batch of messages for the worker thread to summarize, keeping at least the latest complete round
void MainWindow::onCompressContext() {
    if (!isModelLoaded() || m_generating || m_compressing || m_history.size() < 3) {
        return;
    }
    const int keep = 2; // Keep the most recent user + assistant
    const int maxTake = m_history.size() - keep;
    if (maxTake <= 0) {
        statusBar()->showMessage(I18n::t("没有可压缩的较早消息"), 5000);
        return;
    }
    // Select by character budget (about n_ctx/3, so the summarization request itself fits in the context)
    const int budget = std::max(400, (int) m_config.chat.n_ctx / 3);
    int take = 0;
    int chars = m_contextSummary.size();
    while (take < maxTake) {
        const int len = (int) m_history[take].content.size() + 12;
        if (take > 0 && chars + len > budget) {
            break;
        }
        chars += len;
        take++;
    }
    if (take <= 0) {
        statusBar()->showMessage(I18n::t("没有可压缩的较早消息"), 5000);
        return;
    }

    QVector<ChatMessage> batch;
    if (!m_contextSummary.isEmpty()) {
        // If a summary already exists, recompress it together to avoid summaries stacking indefinitely
        batch.append(ChatMessage{"system", m_contextSummary.toStdString()});
    }
    for (int i = 0; i < take; i++) {
        batch.append(m_history[i]);
    }
    m_pendingCompressCount = take;
    m_worker->resetStop(); // Executed in the same order as enqueueing the compression request
    setCompressing(true);
    statusBar()->showMessage(I18n::t("正在压缩上下文……"));
    emit compressRequested(batch, m_config.chat);
}

void MainWindow::updateCompressButton() {
    if (!m_compressBtn) {
        return;
    }
    m_compressBtn->setEnabled(isModelLoaded() && !m_generating && !m_compressing
                              && !isModelBusy() && m_history.size() >= 3);
}

void MainWindow::onCompressionFinished(const QString & summary) {
    const int count = m_pendingCompressCount;
    m_pendingCompressCount = 0;
    m_contextSummary = summary;
    qInfo().noquote() << "COMPRESS SUMMARY:" << summary.left(200);
    if (count > 0 && count <= m_history.size()) {
        m_history.remove(0, count);
    }
    setCompressing(false);
    rebuildChatView();
    m_sessionDirty = true;
    const bool saved = saveCurrentSession(false);
    statusBar()->showMessage(saved
                                ? I18n::t("上下文已压缩：%1 条消息已并入摘要").arg(count)
                                : I18n::t("上下文已压缩，但会话保存失败：%1 条消息已并入摘要").arg(count),
                            8000);
    if (m_selfTestCompressPending) {
        m_selfTestCompressPending = false;
        selfTestCaptureAndFinish();
    }
}

void MainWindow::onCompressionFailed(const QString & err) {
    m_pendingCompressCount = 0;
    setCompressing(false);
    if (m_selfTestCompressPending) {
        m_selfTestCompressPending = false;
        if (!m_closing) {
            selfTestFinish(false, err);
        }
        return;
    }
    if (!m_closing) {
        QMessageBox::warning(this, I18n::t("上下文压缩失败"), err);
    }
}

void MainWindow::onCompressionCancelled() {
    // User stopped compression: keep the original history, write no empty summary, and show no error dialog
    m_pendingCompressCount = 0;
    setCompressing(false);
    statusBar()->showMessage(I18n::t("已停止压缩"), 5000);
    if (m_selfTestCompressPending) {
        m_selfTestCompressPending = false;
        if (!m_closing) {
            selfTestFinish(false, I18n::t("已停止压缩"));
        }
    }
}

// Switch UI language: retranslate static widgets + dynamic text + rebuild the chat
void MainWindow::applyLanguage(const QString & code) {
    I18n::setLanguage(code);
    m_config.language = I18n::normalized(code);
    QGuiApplication::setApplicationDisplayName(I18n::t("qllama 本地大模型对话"));
    I18n::retranslateTree(this);
    if (m_compressBtn) {
        m_compressBtn->setText(I18n::t("压缩上下文"));
        m_compressBtn->setToolTip(I18n::t("将较早的对话压缩成摘要，继续长对话"));
    }
    // Session list items and the collapse button tooltip are outside retranslateTree's coverage; refresh them manually
    updateSessionPanelButton();
    refreshSessionList();
    updateMonitorLabel();
    updateContextLabel(m_ctxUsed, m_ctxCapacity);
    if (m_generating) {
        statusBar()->showMessage(I18n::t("生成中……"));
    } else if (m_compressing) {
        statusBar()->showMessage(I18n::t("正在压缩上下文……"));
    } else if (m_modelState == ModelState::Loading) {
        statusBar()->showMessage(I18n::t("正在加载模型，请稍候……"));
    } else if (m_modelState == ModelState::Unloading) {
        statusBar()->showMessage(I18n::t("正在卸载模型……"));
    } else if (!isModelLoaded()) {
        statusBar()->showMessage(I18n::t("未加载模型"));
    } else {
        statusBar()->showMessage(I18n::t("已加载模型"));
    }
    rebuildChatView();
}

// Rebuild the entire chat for the current theme (called after a theme switch)
void MainWindow::rebuildChatView() {
    ui.chatView->clear();
    if (!m_contextSummary.isEmpty()) {
        appendChatHtml(summaryHtml(m_contextSummary)); // Keep the compressed history summary
    }
    if (m_history.isEmpty()) {
        if (m_contextSummary.isEmpty()) {
            appendChatHtml(welcomeHtml());
        }
        return;
    }
    for (int i = 0; i < m_history.size(); i++) {
        const ChatMessage & m = m_history[i];
        QString content = QString::fromStdString(m.content);
        if (m.role == "user") {
            content.remove(QStringLiteral("<__media__>")); // Image markers are not displayed
            QStringList images;
            for (const auto & p : m.imagePaths) {
                images << QString::fromStdString(p);
            }
            appendUserMessage(content.trimmed(), images, m.timestampMs, i);
        } else if (m.role == "assistant") {
            // The first message has no preceding prompt, so it gets no regenerate action.
            const QString actionUrl = i > 0 ? messageActionUrl(QStringLiteral("regenerate"), i)
                                            : QString();
            appendChatHtml(assistantHeaderHtml(false, m.timestampMs, actionUrl));
            if (!content.isEmpty()) {
                appendChatHtml(assistantBubbleHtml(Markdown::toHtml(content)));
            }
        }
    }
    scrollChatToBottom();
}

// Main window button icons: retint for the current theme
void MainWindow::refreshIcons() {
    ui.toggleSessionBtn->setIcon(Theme::icon("sidebar"));
    ui.newSessionBtn->setIcon(Theme::icon("plus"));
    ui.browseModelBtn->setIcon(Theme::icon("folder"));
    ui.loadBtn->setIcon(Theme::icon("play-circle-white"));
    ui.unloadBtn->setIcon(Theme::icon("x-circle"));
    ui.manageModelsBtn->setIcon(Theme::icon("download")); // Manage models: download from Hugging Face
    ui.clearBtn->setIcon(Theme::icon("trash-2"));
    ui.configBtn->setIcon(Theme::icon("sliders"));
    ui.addImageBtn->setIcon(Theme::icon("image"));
    ui.sendBtn->setIcon(Theme::icon("send-white"));
    ui.stopBtn->setIcon(Theme::icon("square-white"));
    // Session list item icons are tinted by the theme; rebuild them when the theme changes
    refreshSessionList();
}

void MainWindow::appendAssistantHeader() {
    QTextCursor cur(ui.chatView->document());
    cur.movePosition(QTextCursor::End);
    m_assistantHeaderStart = cur.position();
    m_assistantTimestampMs = QDateTime::currentMSecsSinceEpoch();
    appendChatHtml(assistantHeaderHtml(true, m_assistantTimestampMs)); // Includes the "generating" marker
    cur.movePosition(QTextCursor::End);
    m_assistantHeaderEnd = cur.position();
    // Insert a new empty paragraph: the reply body starts on the next line,
    // and does not inherit the "Assistant" label's color/bold character formatting.
    // Explicit left alignment also keeps the body independent of the previous block.
    QTextBlockFormat bodyFmt;
    bodyFmt.setAlignment(Qt::AlignLeft);
    cur.insertBlock(bodyFmt, QTextCharFormat());
    m_assistantStartPos = cur.position();
}

// After generation ends (success/failure/stop): remove the "generating" marker from the header,
// and correct the body start position in the document for the header length change
void MainWindow::finishAssistantHeader(const QString & actionUrl) {
    const int docEnd = ui.chatView->document()->characterCount() - 1;
    if (m_assistantHeaderStart < 0 || m_assistantHeaderEnd < m_assistantHeaderStart
        || m_assistantHeaderEnd > docEnd) {
        m_assistantHeaderStart = -1;
        m_assistantHeaderEnd = -1;
        return;
    }
    QTextCursor hc(ui.chatView->document());
    hc.setPosition(m_assistantHeaderStart);
    hc.setPosition(m_assistantHeaderEnd, QTextCursor::KeepAnchor);
    hc.removeSelectedText();
    hc.insertHtml(assistantHeaderHtml(false, m_assistantTimestampMs, actionUrl));
    const int newEnd = hc.position();
    m_assistantStartPos += newEnd - m_assistantHeaderEnd;
    m_assistantHeaderEnd = newEnd;
    m_assistantHeaderStart = -1;
}

// —— Events ——
void MainWindow::showEvent(QShowEvent * event) {
    QMainWindow::showEvent(event);
    static bool geometryDumped = false;
    if (!geometryDumped) {
        geometryDumped = true;
        // Debug: with QLLAMA_DUMP_GEOMETRY=1, print key widget geometry
        if (qEnvironmentVariableIsSet("QLLAMA_DUMP_GEOMETRY")) {
            qInfo().noquote() << "WINDOW size:" << size() << "min:" << minimumSizeHint()
                              << "hint:" << sizeHint() << "screen:" << screen()->availableGeometry();
            qInfo().noquote() << "GEOM input:" << ui.input->geometry()
                              << "| sendBtn:" << ui.sendBtn->geometry()
                              << "| stopBtn:" << ui.stopBtn->geometry()
                              << "| chatView:" << ui.chatView->geometry();
            qInfo().noquote() << "POLICY input:" << ui.input->sizePolicy()
                              << "| chatView:" << ui.chatView->sizePolicy()
                              << "| imageStrip hint:" << ui.imageStrip->sizeHint();
            qInfo().noquote() << "MONLABEL geom:" << m_monitorLabel->geometry()
                              << "text:" << m_monitorLabel->text()
                              << "| statusbar:" << statusBar()->size()
                              << "| modelPath:" << ui.modelPath->text();
        }
    }
}

void MainWindow::closeEvent(QCloseEvent * event) {
    // A second close event may arrive during processEvents (e.g. the user repeatedly clicks the title-bar close button)
    if (m_closing) {
        event->ignore();
        return;
    }
    m_closing = true;

    QSettings settings;
    settings.setValue("ui/splitterState", ui.splitter->saveState());
    settings.setValue("ui/sessionPanelVisible", !ui.sessionPanel->isHidden());
    if (!m_selfTest) {
        settings.setValue("model/lastPath", ui.modelPath->text().trimmed());
    }

    // Stop the current task first and wait for its result to return to the UI thread via queued signals.
    // The old implementation saved the session before wait(); while the main thread was blocked in wait(), generationFinished
    // could not be processed, and the last assistant reply was lost.
    emit stopRequested(); // DirectConnection: generation/compression/load loops see the stop flag immediately
    if (m_generating || m_compressing || isModelBusy()) {
        statusBar()->showMessage(I18n::t("正在停止并保存会话……"));
    }

    // Pump events to wait for the worker thread to become idle: this both ensures generation results reach m_history
    // and keeps the UI and window system responsive (model loading can abort quickly via the abort callback).
    QElapsedTimer waitTimer;
    waitTimer.start();
    while ((m_generating || m_compressing || isModelBusy()) && waitTimer.elapsed() < 30000) {
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
        QThread::msleep(5);
    }
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents); // Dispatch the final batch of result signals

    // If a branch request is still active (the worker did not finish within the wait window),
    // restore the pre-branch snapshot before saving so closing cannot persist a truncated chat.
    if (m_branchBackupActive) {
        m_history = m_branchBackup;
        m_sessionTitle = m_branchBackupTitle;
        m_branchBackup.clear();
        m_branchBackupTitle.clear();
        m_branchBackupActive = false;
        m_sessionDirty = true;
    }

    // Save the current session after the results are persisted; on save failure the user must explicitly choose whether to discard changes.
    if (!saveCurrentSession(false)) {
        const auto ret = QMessageBox::warning(
            this, I18n::t("会话保存失败"),
            I18n::t("当前对话尚未保存。\n是否放弃本次修改并退出？"),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (ret != QMessageBox::Yes) {
            // Cancel exit: the worker thread is still alive and the user can continue working (this generation may have stopped)
            m_closing = false;
            event->ignore();
            return;
        }
    } else if (m_sessionPersist && !m_sessionPersisted && m_history.isEmpty()) {
        // A new chat that never sent a message leaves no session entry
        m_store.remove(m_currentSessionId);
    }

    m_thread->quit();
    // Both llama_decode's abort callback and the generation loop check stopRequested.
    // Always wait for the thread to exit normally, so terminate cannot bypass llama/mtmd destruction and resource release;
    // keep pumping events while waiting so the last queued signals still arrive.
    while (!m_thread->wait(20)) {
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    }
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QMainWindow::closeEvent(event);
}

bool MainWindow::eventFilter(QObject * watched, QEvent * event) {
    if (watched == ui.input && event->type() == QEvent::InputMethod) {
        // While an IME preedit is active, Up/Down select candidates and must reach the input method.
        auto * ime = static_cast<QInputMethodEvent *>(event);
        m_inputComposing = !ime->preeditString().isEmpty();
    }
    if (watched == ui.input && event->type() == QEvent::KeyPress) {
        auto * ke = static_cast<QKeyEvent *>(event);
        const bool isEnter = ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter;
        if (isEnter && !(ke->modifiers() & Qt::ShiftModifier)) {
            onSend(); // Enter sends, Shift+Enter inserts a newline
            return true;
        }
        if (handleInputHistoryKey(ke)) {
            return true;
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

// Up/Down recall sent prompts (terminal convention). Up is only hijacked at the very start of the
// input, so caret movement inside multi-line drafts keeps working; once browsing, the arrows switch
// entries unconditionally and Esc restores the draft saved before browsing started.
bool MainWindow::handleInputHistoryKey(QKeyEvent * ke) {
    // Shift/Ctrl/Alt/Meta keep their editing meaning (selection, word jumps); keypad arrows are fine.
    const Qt::KeyboardModifiers mods =
        ke->modifiers() & (Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier);
    if (m_inputComposing || mods != Qt::NoModifier || m_inputHistory.isEmpty()) {
        return false;
    }
    if (ke->key() == Qt::Key_Escape && m_inputHistoryIndex >= 0) {
        restoreInputDraft();
        return true;
    }
    if (ke->key() == Qt::Key_Up) {
        if (m_inputHistoryIndex >= 0) {
            showInputHistory(qMax(0, m_inputHistoryIndex - 1)); // Stay on the oldest entry
            return true;
        }
        const QTextCursor cur = ui.input->textCursor();
        if (!cur.hasSelection() && cur.position() == 0) {
            m_inputDraft = ui.input->toPlainText();
            showInputHistory(m_inputHistory.size() - 1);
            return true;
        }
        return false;
    }
    if (ke->key() == Qt::Key_Down && m_inputHistoryIndex >= 0) {
        if (m_inputHistoryIndex + 1 < m_inputHistory.size()) {
            showInputHistory(m_inputHistoryIndex + 1);
        } else {
            restoreInputDraft(); // Walked past the newest entry: bring the draft back
        }
        return true;
    }
    return false;
}

void MainWindow::showInputHistory(int index) {
    if (index < 0 || index >= m_inputHistory.size()) {
        return;
    }
    m_inputHistoryIndex = index;
    setInputText(m_inputHistory.at(index));
}

void MainWindow::restoreInputDraft() {
    m_inputHistoryIndex = -1;
    const QString draft = m_inputDraft;
    m_inputDraft.clear();
    setInputText(draft);
}

void MainWindow::resetInputHistory() {
    if (m_inputHistoryIndex >= 0) {
        // Leave browsing by putting the pre-browse draft back: new/switch/clear session must not
        // leave a recalled prompt from the old context sitting in the input box.
        const QString draft = m_inputDraft;
        m_inputHistoryIndex = -1;
        m_inputDraft.clear();
        setInputText(draft);
        return;
    }
    m_inputHistoryIndex = -1;
    m_inputDraft.clear();
}

void MainWindow::setInputText(const QString & text) {
    ui.input->setPlainText(text);
    QTextCursor cur = ui.input->textCursor();
    cur.movePosition(QTextCursor::End);
    ui.input->setTextCursor(cur);
}

void MainWindow::recordInputHistory(const QString & text) {
    InputHistory::append(m_inputHistory, text);
    resetInputHistory();
}
