#include "ui/ModelManageDialog.h"
#include "common/I18n.h"
#include "ui/ModelListModel.h"
#include "common/Theme.h"

#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QCursor>
#include <QDesktopServices>
#include <QDir>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QInputDialog>
#include <QItemSelectionModel>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QSettings>
#include <QSortFilterProxyModel>
#include <QTableView>
#include <QTimer>
#include <QUrlQuery>
#include <QDebug>

#include <algorithm>
#include <cstring>

namespace {

// Sort proxy: numeric columns (downloads/likes) sort by raw value; all other columns sort by display text
class ModelSortProxy : public QSortFilterProxyModel {
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;

protected:
    bool lessThan(const QModelIndex & left, const QModelIndex & right) const override {
        const int col = left.column();
        if (col == ModelListModel::DownloadsColumn || col == ModelListModel::LikesColumn) {
            return left.data(ModelListModel::RawValueRole).toLongLong()
                 < right.data(ModelListModel::RawValueRole).toLongLong();
        }
        return QSortFilterProxyModel::lessThan(left, right);
    }
};

// Human-readable file size
static QString formatBytes(qint64 n) {
    if (n >= 1073741824) {
        return QStringLiteral("%1 GB").arg(n / 1073741824.0, 0, 'f', 2);
    }
    if (n >= 1048576) {
        return QStringLiteral("%1 MB").arg(n / 1048576.0, 0, 'f', 1);
    }
    if (n >= 1024) {
        return QStringLiteral("%1 KB").arg(n / 1024.0, 0, 'f', 0);
    }
    return QStringLiteral("%1 B").arg(n);
}

// Extract a plain-text intro from the README: strip YAML front matter / HTML comments / images /
// Markdown markup, collapse whitespace, and truncate to about 280 characters.
static QString readmeSummary(QString md) {
    if (md.startsWith(QStringLiteral("---"))) {
        const int end = md.indexOf(QStringLiteral("\n---"), 3);
        if (end >= 0) {
            const int nl = md.indexOf('\n', end + 4);
            md = nl >= 0 ? md.mid(nl + 1) : QString();
        }
    }
    static const QRegularExpression reComment("<!--.*?-->",
                                              QRegularExpression::DotMatchesEverythingOption);
    md.remove(reComment);
    static const QRegularExpression reImage(R"(!\[[^\]]*\]\([^)]*\))");
    md.remove(reImage);
    static const QRegularExpression reLink(R"(\[([^\]]*)\]\([^)]*\))");
    md.replace(reLink, QStringLiteral("\\1"));
    static const QRegularExpression reHtml("<[^>]+>");
    md.remove(reHtml);
    static const QRegularExpression reHeading(R"(^\s{0,3}#{1,6}\s*)",
                                              QRegularExpression::MultilineOption);
    md.remove(reHeading);
    static const QRegularExpression reBullet(R"(^\s*[-*+]\s+)",
                                             QRegularExpression::MultilineOption);
    md.remove(reBullet);
    md.remove(QLatin1Char('`'));
    md.remove(QStringLiteral("**"));
    md.remove(QStringLiteral("__"));
    static const QRegularExpression reSpaces("\\s+");
    md.replace(reSpaces, QStringLiteral(" "));
    md = md.trimmed();
    if (md.size() > 280) {
        md = md.left(280) + QStringLiteral("…");
    }
    return md;
}

} // namespace

ModelManageDialog::ModelManageDialog(const AppConfig & config, QWidget * parent) : QDialog(parent) {
    Q_UNUSED(config); // Model save directory is persisted separately (QSettings models/saveDir)
    ui.setupUi(this); // UI layout lives in ui/modelmanagedialog.ui (edited with Qt Designer)

    // List: model/view (data model + sort proxy + QTableView)
    m_model = new ModelListModel(this);
    m_proxy = new ModelSortProxy(this);
    m_proxy->setSourceModel(m_model);
    ui.table->setModel(m_proxy);
    ui.table->setSortingEnabled(true);
    ui.table->sortByColumn(ModelListModel::UpdatedColumn, Qt::DescendingOrder); // Default: most recently updated
    ui.table->verticalHeader()->setVisible(false);
    ui.table->horizontalHeader()->setSectionResizeMode(ModelListModel::IdColumn, QHeaderView::Stretch);
    for (int i = 1; i < ModelListModel::ColumnCount; i++) {
        ui.table->horizontalHeader()->setSectionResizeMode(i, QHeaderView::ResizeToContents);
    }

    // Hovered row -> show metadata and fetch the README intro (300ms debounce, results cached)
    ui.table->viewport()->setMouseTracking(true);
    ui.table->viewport()->installEventFilter(this);
    connect(ui.table, &QTableView::entered, this, &ModelManageDialog::onRowHovered);
    m_descTimer = new QTimer(this);
    m_descTimer->setSingleShot(true);
    m_descTimer->setInterval(300);
    connect(m_descTimer, &QTimer::timeout, this, [this] {
        if (m_hoverId.isEmpty()) {
            return;
        }
        const auto it = m_descCache.constFind(m_hoverId);
        if (it != m_descCache.constEnd()) {
            showModelTooltip(); // Already cached
            return;
        }
        if (!m_descRequested.contains(m_hoverId)) {
            fetchDescription(m_hoverId, m_listMirror);
        }
    });

    ui.searchEdit->setClearButtonEnabled(true);
    ui.refreshBtn->setIcon(Theme::icon("play-circle"));
    ui.downloadBtn->setIcon(Theme::icon("download"));
    ui.openBtn->setIcon(Theme::icon("message-circle"));
    ui.closeBtn->setIcon(Theme::icon("x-circle"));
    ui.cancelDownloadBtn->setIcon(Theme::icon("x-circle"));
    ui.progressBar->setVisible(false);
    ui.cancelDownloadBtn->setVisible(false);

    // Persist the save directory: default ~/Documents/agents/models; user changes are remembered
    const QString savedDir = QSettings().value("models/saveDir").toString();
    ui.saveDirEdit->setText(savedDir.isEmpty() ? QDir::home().filePath("Documents/agents/models")
                                               : savedDir);
    ui.saveDirEdit->setClearButtonEnabled(true);
    ui.browseSaveDirBtn->setIcon(Theme::icon("folder"));
    connect(ui.browseSaveDirBtn, &QPushButton::clicked, this, &ModelManageDialog::browseSaveDir);
    connect(ui.cancelDownloadBtn, &QPushButton::clicked, this, &ModelManageDialog::cancelDownload);

    connect(ui.refreshBtn, &QPushButton::clicked, this, &ModelManageDialog::onRefresh);
    connect(ui.table, &QTableView::doubleClicked, this, &ModelManageDialog::onRowDoubleClicked);
    connect(ui.table->selectionModel(), &QItemSelectionModel::currentRowChanged, this,
            [this](const QModelIndex &, const QModelIndex &) { updateSelectionActions(); });
    connect(ui.openBtn, &QPushButton::clicked, this, &ModelManageDialog::onOpenPage);
    connect(ui.copyBtn, &QPushButton::clicked, this, &ModelManageDialog::onCopyId);
    connect(ui.downloadBtn, &QPushButton::clicked, this, &ModelManageDialog::onDownloadGguf);
    // The close button goes through reject() (blocked while downloading); do not call accept() directly, which would bypass closeEvent
    connect(ui.closeBtn, &QPushButton::clicked, this, [this] { reject(); });
    ui.openBtn->setEnabled(false);
    ui.copyBtn->setEnabled(false);
    ui.downloadBtn->setEnabled(false);

    // Debug/screenshot: QLLAMA_MODELS_SEARCH pre-fills the search box before the initial refresh
    const QByteArray testSearch = qgetenv("QLLAMA_MODELS_SEARCH");
    if (!testSearch.isEmpty()) {
        ui.searchEdit->setText(QString::fromUtf8(testSearch));
    }

    // Fetch once when the page opens
    QTimer::singleShot(200, this, &ModelManageDialog::onRefresh);

    // Debug: with QLLAMA_TEST_DOWNLOAD="repo-id|file-name", automatically download that file (tests the download pipeline);
    // QLLAMA_TEST_SAVEDIR overrides the save directory
    const QByteArray testSaveDir = qgetenv("QLLAMA_TEST_SAVEDIR");
    if (!testSaveDir.isEmpty()) {
        ui.saveDirEdit->setText(QString::fromUtf8(testSaveDir));
    }
    const QByteArray test = qgetenv("QLLAMA_TEST_DOWNLOAD");
    const int sep = test.indexOf('|');
    if (sep > 0) {
        const QString testId = QString::fromUtf8(test.left(sep));
        const QString testFile = QString::fromUtf8(test.mid(sep + 1));
        QTimer::singleShot(600, this, [this, testId, testFile] {
            startDownload(testId, testFile);
        });
    }

    I18n::retranslateTree(this); // Translate static .ui texts into the current language
}

QString ModelManageDialog::apiHost(bool mirror) const {
    return mirror ? "https://hf-mirror.com" : "https://huggingface.co";
}

namespace {
// Closing while a download is in progress: confirm first, then cancel the download and discard the temp file (atomic writes keep the old model intact)
bool confirmCancelDownload(QWidget * parent) {
    return QMessageBox::question(
               parent, I18n::t("取消下载"),
               I18n::t("模型正在下载。\n确定要取消下载并关闭吗？未完成的临时文件将被删除。"),
               QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
           == QMessageBox::Yes;
}
} // namespace

void ModelManageDialog::closeEvent(QCloseEvent * event) {
    if (m_downloading) {
        if (!confirmCancelDownload(this)) {
            event->ignore();
            return;
        }
        cancelDownload();
    }
    QDialog::closeEvent(event);
}

void ModelManageDialog::reject() {
    // Both Esc and the close button end up here: ask while downloading, cancel on confirmation, then close
    if (m_downloading) {
        if (!confirmCancelDownload(this)) {
            return;
        }
        cancelDownload();
    }
    QDialog::reject();
}

// Cancel download: disconnect the reply and discard the QSaveFile temp file, restoring an idle UI.
// The old model file is never replaced, so cancelling is safe.
void ModelManageDialog::cancelDownload() {
    if (!m_downloading) {
        return;
    }
    m_downloadCancelled = true;
    if (m_reply) {
        QNetworkReply * reply = m_reply;
        m_reply = nullptr;
        reply->disconnect(this); // Stop handling its finished / progress signals
        reply->abort();
        reply->deleteLater();
    }
    if (m_downloadFile) {
        if (m_downloadFile->isOpen()) {
            m_downloadFile->cancelWriting();
        }
        m_downloadFile.reset();
    }
    m_downloading = false;
    setBusy(false);
    ui.progressBar->setVisible(false);
    ui.cancelDownloadBtn->setVisible(false);
    ui.statusLabel->setText(I18n::t("已取消下载"));
}

// Disable interaction during downloads/queries (the table is locked too, so switching repos before the file tree returns cannot mix repos)
void ModelManageDialog::setBusy(bool busy) {
    m_busy = busy;
    ui.refreshBtn->setEnabled(!busy);
    ui.downloadBtn->setEnabled(!busy && !m_selectedId.isEmpty());
    ui.searchEdit->setEnabled(!busy);
    ui.countSpin->setEnabled(!busy);
    ui.table->setEnabled(!busy);
    ui.saveDirEdit->setEnabled(!busy);
    ui.browseSaveDirBtn->setEnabled(!busy);
}

// Update button enabled state and m_selectedId from the current selection
void ModelManageDialog::updateSelectionActions() {
    const QModelIndex current = ui.table->currentIndex();
    m_selectedId = current.isValid()
                       ? current.sibling(current.row(), ModelListModel::IdColumn).data().toString()
                       : QString();
    const bool has = !m_selectedId.isEmpty();
    ui.openBtn->setEnabled(has);
    ui.copyBtn->setEnabled(has);
    ui.downloadBtn->setEnabled(has && !m_busy);
}

void ModelManageDialog::onRefresh() {
    fetchModels(false);
}

void ModelManageDialog::fetchModels(bool useMirror) {
    const QString host = apiHost(useMirror);
    QUrl url(host + "/api/models");
    QUrlQuery query;
    query.addQueryItem("sort", "lastModified");
    query.addQueryItem("direction", "-1");
    query.addQueryItem("limit", QString::number(ui.countSpin->value()));
    const QString search = ui.searchEdit->text().trimmed();
    if (!search.isEmpty()) {
        query.addQueryItem("search", search);
    }
    url.setQuery(query);

    ui.statusLabel->setText(useMirror ? I18n::t("官方站不可达，正在通过镜像 hf-mirror.com 拉取…")
                                      : I18n::t("正在从 Hugging Face 拉取最新模型…"));
    ui.refreshBtn->setEnabled(false);

    QNetworkRequest req(url);
    req.setTransferTimeout(15000);
    QNetworkReply * reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, useMirror] {
        handleModelsReply(reply, useMirror);
    });
}

void ModelManageDialog::handleModelsReply(QNetworkReply * reply, bool wasMirror) {
    reply->deleteLater();
    ui.refreshBtn->setEnabled(!m_busy);

    if (reply->error() != QNetworkReply::NoError) {
        if (!wasMirror) {
            fetchModels(true); // Official site failed (common on this machine); fall back to the mirror automatically
            return;
        }
        ui.statusLabel->setText(I18n::t("拉取失败：%1").arg(reply->errorString()));
        return;
    }

    const QByteArray data = reply->readAll();
    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(data, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isArray()) {
        ui.statusLabel->setText(I18n::t("数据解析失败"));
        return;
    }

    const QJsonArray arr = doc.array();
    QVector<ModelEntry> models;
    models.reserve(arr.size());
    for (const QJsonValue & value : arr) {
        const QJsonObject obj = value.toObject();
        ModelEntry entry;
        entry.id           = obj["id"].toString();
        entry.pipelineTag  = obj["pipeline_tag"].toString();
        entry.downloads    = (qlonglong) obj["downloads"].toDouble();
        entry.likes        = (qlonglong) obj["likes"].toDouble();
        entry.lastModified = obj["lastModified"].toString().left(10);
        models.append(entry);
    }
    m_model->setModels(models);
    ui.table->setCurrentIndex(QModelIndex()); // Clear the selection (also refreshes button state)
    updateSelectionActions();

    // The list source decides which site is used for README fetches (official / mirror)
    m_listMirror = wasMirror;
    m_hoverId.clear();
    if (m_descTimer) {
        m_descTimer->stop();
    }
    if (m_hoverTip) {
        m_hoverTip->hide();
    }

    // Debug: QLLAMA_TEST_HOVER=1 fetches the intro of the first model; set it to a repo ID to fetch that model
    if (qEnvironmentVariableIsSet("QLLAMA_TEST_HOVER")) {
        const QString testId = qEnvironmentVariable("QLLAMA_TEST_HOVER");
        QTimer::singleShot(300, this, [this, testId] {
            const QString id = (testId.isEmpty() || testId == "1")
                                   ? m_model->idAt(0)
                                   : testId;
            if (id.isEmpty()) {
                return;
            }
            m_hoverId = id;
            m_hoverBase = QStringLiteral("<b>%1</b>").arg(id.toHtmlEscaped());
            fetchDescription(id, m_listMirror);
        });
    }

    ui.statusLabel->setText(I18n::t("已拉取 %1 条模型（按最近更新排序）%2")
                                .arg(arr.size())
                                .arg(wasMirror ? I18n::t(" · 经镜像 hf-mirror.com") : QString()));

    // Debug: with QLLAMA_DUMP_GEOMETRY=1, print the first few models
    if (qEnvironmentVariableIsSet("QLLAMA_DUMP_GEOMETRY")) {
        for (int i = 0; i < std::min<int>(5, arr.size()); i++) {
            qInfo().noquote() << "HFMODEL:" << arr[i].toObject()["id"].toString()
                              << "downloads:" << arr[i].toObject()["downloads"].toDouble();
        }
    }
}

void ModelManageDialog::onDownloadGguf() {
    if (m_selectedId.isEmpty() || m_busy) {
        return;
    }
    fetchTree(false, m_selectedId); // Capture the repo ID at click time; later replies/downloads use only it
}

// Query the repo file tree for GGUF files. repoId is fixed when the request starts,
// so a reply that arrives later never reads a changed m_selectedId (which would mix the old file list with a new repo).
void ModelManageDialog::fetchTree(bool useMirror, const QString & repoId) {
    if (repoId.isEmpty()) {
        return;
    }
    const QString host = apiHost(useMirror);
    QUrl url(host + "/api/models/" + repoId + "/tree/main?recursive=true");
    ui.statusLabel->setText(I18n::t("正在查询仓库文件列表…"));
    setBusy(true);

    QNetworkRequest req(url);
    req.setTransferTimeout(15000);
    QNetworkReply * reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, useMirror, repoId] {
        handleTreeReply(reply, useMirror, repoId);
    });
}

void ModelManageDialog::handleTreeReply(QNetworkReply * reply, bool wasMirror,
                                        const QString & repoId) {
    reply->deleteLater();
    setBusy(false);

    if (reply->error() != QNetworkReply::NoError) {
        if (!wasMirror) {
            fetchTree(true, repoId); // Fall back to the mirror; the repo ID stays the same
            return;
        }
        ui.statusLabel->setText(I18n::t("查询文件列表失败：%1").arg(reply->errorString()));
        return;
    }

    const QByteArray data = reply->readAll();
    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(data, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isArray()) {
        ui.statusLabel->setText(I18n::t("文件列表解析失败"));
        return;
    }

    // Collect GGUF files (including subdirectory paths), sorted by size descending
    struct GgufFile {
        QString path;
        qint64 size = 0;
    };
    QVector<GgufFile> ggufs;
    const QJsonArray arr = doc.array();
    for (const auto & v : arr) {
        const QJsonObject f = v.toObject();
        const QString path = f["path"].toString();
        if (f["type"].toString() == "file" && path.toLower().endsWith(".gguf")) {
            ggufs.append({path, (qint64) f["size"].toDouble()});
        }
    }
    std::sort(ggufs.begin(), ggufs.end(), [](const GgufFile & a, const GgufFile & b) {
        return a.size > b.size;
    });

    if (ggufs.isEmpty()) {
        ui.statusLabel->setText(I18n::t("该仓库没有 GGUF 文件（试试搜索 gguf 找量化仓库）"));
        return;
    }

    if (qEnvironmentVariableIsSet("QLLAMA_DUMP_GEOMETRY")) {
        for (const auto & g : ggufs) {
            qInfo().noquote() << "HFGGUF:" << g.path << formatBytes(g.size);
        }
    }

    // Let the user pick a file (list at most 20)
    QStringList choices;
    for (int i = 0; i < std::min<int>(20, ggufs.size()); i++) {
        choices << QStringLiteral("%1  （%2）").arg(ggufs[i].path, formatBytes(ggufs[i].size));
    }
    bool ok = false;
    const QString choice = QInputDialog::getItem(this, I18n::t("选择要下载的 GGUF 文件"),
        repoId, choices, 0, false, &ok);
    if (!ok || choice.isEmpty()) {
        return;
    }
    const int idx = choices.indexOf(choice);
    if (idx < 0) {
        return;
    }
    startDownload(repoId, ggufs[idx].path, false, false, ggufs[idx].size);
}

// Choose the save directory
void ModelManageDialog::browseSaveDir() {
    const QString dir = QFileDialog::getExistingDirectory(this, I18n::t("选择模型保存目录"),
        ui.saveDirEdit->text().isEmpty() ? QDir::homePath() : ui.saveDirEdit->text());
    if (!dir.isEmpty()) {
        ui.saveDirEdit->setText(dir);
        QSettings().setValue("models/saveDir", dir);
    }
}

void ModelManageDialog::startDownload(const QString & modelId, const QString & filePath,
                                      bool useMirror, bool forceOverwrite, qint64 expectedSize) {
    // Target directory: <chosen save directory>/<repo name>/
    const QString repoName = modelId.section('/', -1);
    const QString saveDirText = ui.saveDirEdit->text().trimmed();
    QDir modelsDir(saveDirText.isEmpty()
                       ? QDir::home().filePath("Documents/agents/models")
                       : saveDirText);
    const QString targetDir = modelsDir.filePath(repoName);
    if (!modelsDir.mkpath(repoName)) {
        ui.statusLabel->setText(I18n::t("无法创建目录：%1").arg(targetDir));
        return;
    }
    const QString fileName = QFileInfo(filePath).fileName();
    const QString localPath = QDir(targetDir).filePath(fileName);
    QSettings().setValue("models/saveDir", modelsDir.absolutePath());

    if (qEnvironmentVariableIsSet("QLLAMA_DUMP_GEOMETRY")) {
        qInfo().noquote() << "DLDIR: saveDirEdit='" << ui.saveDirEdit->text()
                          << "' targetDir='" << targetDir << "' localPath='" << localPath << "'";
    }

    if (QFileInfo::exists(localPath) && !forceOverwrite) {
        const auto answer = QMessageBox::question(this, I18n::t("文件已存在"),
            I18n::t("模型文件已存在：\n%1\n\n是否覆盖？").arg(localPath),
            QMessageBox::Yes | QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            return;
        }
    }

    // Download URL (keep path slashes, percent-encode the rest)
    const QString host = apiHost(useMirror);
    const QString urlPath = QStringLiteral("/%1/resolve/main/%2").arg(modelId, filePath);
    const QUrl url(host + QUrl::toPercentEncoding(urlPath, "/"));

    // Defensive cleanup of any unfinished previous write (normal paths call cancelWriting)
    if (m_downloadFile) {
        if (m_downloadFile->isOpen()) {
            m_downloadFile->cancelWriting();
        }
        m_downloadFile.reset();
    }

    // QSaveFile writes a temp file in the same directory, then atomically replaces the target via commit() after verification;
    // a failed download or mirror switch only discards the temp file and never deletes the existing old model.
    m_downloadFile = std::make_unique<QSaveFile>(localPath);
    if (!m_downloadFile->open(QIODevice::WriteOnly)) {
        m_downloading = false;
        setBusy(false);
        ui.progressBar->setVisible(false);
        ui.cancelDownloadBtn->setVisible(false);
        ui.statusLabel->setText(I18n::t("无法写入文件：%1").arg(localPath));
        return;
    }
    m_downloadWritten = 0;
    m_downloadHead.clear();
    m_downloadIoError = false;
    m_downloadCancelled = false;

    m_downloading = true;
    setBusy(true);
    ui.progressBar->setVisible(true);
    ui.progressBar->setRange(0, 100);
    ui.progressBar->setValue(0);
    ui.cancelDownloadBtn->setVisible(true);
    ui.cancelDownloadBtn->setEnabled(true);
    ui.statusLabel->setText(I18n::t("开始下载：%1%2").arg(
        fileName, useMirror ? I18n::t("（经镜像）") : QString()));

    QNetworkRequest req(url);
    // Fail after 30 seconds without data transfer (normal downloads keep data flowing, so this never misfires;
    // when the official site is unreachable it fails fast and retries via the mirror)
    req.setTransferTimeout(30000);
    QNetworkReply * reply = m_nam.get(req);
    m_reply = reply;
    connect(reply, &QNetworkReply::readyRead, this, [this, reply] {
        const QByteArray chunk = reply->readAll();
        if (!m_downloadFile || m_downloadFile->write(chunk) != chunk.size()) {
            m_downloadIoError = true; // Disk full or write failure: abort this download
            reply->abort();
        } else {
            m_downloadWritten += chunk.size();
            if (m_downloadHead.size() < 4) {
                m_downloadHead.append(chunk.left(4 - m_downloadHead.size()));
            }
        }
    });
    connect(reply, &QNetworkReply::downloadProgress, this, [this, fileName](qint64 received, qint64 total) {
        if (total > 0) {
            ui.progressBar->setRange(0, 1000);
            ui.progressBar->setValue((int) (received * 1000 / total));
        }
        ui.statusLabel->setText(I18n::t("下载中 %1 / %2 · %3")
                                    .arg(formatBytes(received), formatBytes(total), fileName));
    });
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, modelId, filePath, useMirror, localPath, expectedSize] {
                handleDownloadFinished(reply, modelId, filePath, useMirror, localPath, expectedSize);
            });
}

void ModelManageDialog::resetDownloadState() {
    if (m_reply) {
        m_reply = nullptr;
    }
    if (m_downloadFile) {
        if (m_downloadFile->isOpen()) {
            m_downloadFile->cancelWriting(); // Discard only the temp file; the target file stays untouched
        }
        m_downloadFile.reset();
    }
    m_downloading = false;
    setBusy(false);
    ui.progressBar->setVisible(false);
    ui.cancelDownloadBtn->setVisible(false);
}

void ModelManageDialog::handleDownloadFinished(QNetworkReply * reply, const QString & modelId,
                                               const QString & filePath, bool useMirror,
                                               const QString & localPath, qint64 expectedSize) {
    if (m_reply == reply) {
        m_reply = nullptr;
    }
    if (m_downloadCancelled) {
        reply->deleteLater();
        return;
    }

    auto failDownload = [this](const QString & msg) {
        resetDownloadState();
        ui.statusLabel->setText(msg);
    };

    // Handle local write failures first: retrying the mirror will not help with disk problems
    if (m_downloadIoError) {
        failDownload(I18n::t("无法写入文件：%1（已删除不完整文件）")
                         .arg(localPath + QStringLiteral("\n") + reply->errorString()));
        reply->deleteLater();
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        if (!useMirror) {
            // Official site failed (common on this machine): discard the temp file and re-download in full via the mirror.
            // The old model file was never touched, so even another mirror failure cannot lose data.
            resetDownloadState();
            // Disconnect the old reply so its late signals cannot affect the just-started mirror download
            reply->disconnect(this);
            reply->deleteLater();
            ui.statusLabel->setText(I18n::t("官方站不可达，改用镜像 hf-mirror.com 重试…"));
            startDownload(modelId, filePath, true, true, expectedSize);
            return;
        }
        failDownload(I18n::t("下载失败：%1（已删除不完整文件）").arg(reply->errorString()));
        reply->deleteLater();
        return;
    }

    // Only read the remaining data after the network succeeds; failed/aborted replies are never readAll'd,
    // otherwise Qt warns "device not open" for an unreadable QNetworkReply.
    if (!m_downloadIoError) {
        const QByteArray tail = reply->readAll();
        if (!m_downloadFile || m_downloadFile->write(tail) != tail.size()) {
            m_downloadIoError = true;
        } else {
            m_downloadWritten += tail.size();
            if (m_downloadHead.size() < 4) {
                m_downloadHead.append(tail.left(4 - m_downloadHead.size()));
            }
        }
    }
    if (m_downloadIoError) {
        failDownload(I18n::t("无法写入文件：%1（已删除不完整文件）")
                         .arg(localPath + QStringLiteral("\n") + reply->errorString()));
        reply->deleteLater();
        return;
    }

    // Integrity checks:
    // 1) The repo file tree size is authoritative for the final byte count (Content-Length may be the pre-compression length);
    // 2) The GGUF magic prevents an HTTP 200 HTML error page from being committed as a model.
    const qint64 actual = m_downloadWritten;
    const qint64 contentLength = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
    const bool uncompressed = reply->rawHeader("Content-Encoding").isEmpty();
    const qint64 expected = expectedSize > 0 ? expectedSize
                                             : (uncompressed ? contentLength : 0);
    const bool magicOk = m_downloadHead.size() >= 4
                         && std::memcmp(m_downloadHead.constData(), "GGUF", 4) == 0;
    if (actual <= 0 || (expected > 0 && actual != expected) || !magicOk) {
        if (!magicOk && actual > 0) {
            failDownload(I18n::t("下载内容不是有效的 GGUF 文件（已删除不完整文件）"));
        } else {
            failDownload(I18n::t("下载不完整：预期 %1 字节，实际 %2 字节（已删除不完整文件）")
                             .arg(expected).arg(actual));
        }
        reply->deleteLater();
        return;
    }

    // Replace the target file only after a complete, verified download (atomic commit)
    if (!m_downloadFile || !m_downloadFile->commit()) {
        const QString ioErr = m_downloadFile ? m_downloadFile->errorString() : QString();
        failDownload(I18n::t("无法写入文件：%1").arg(localPath + QStringLiteral("\n") + ioErr));
        reply->deleteLater();
        return;
    }
    m_downloadFile.reset();
    m_downloading = false;
    setBusy(false);
    ui.progressBar->setVisible(false);
    ui.cancelDownloadBtn->setVisible(false);
    ui.statusLabel->setText(I18n::t("下载完成：%1").arg(localPath));
    qInfo().noquote() << "HF download complete:" << localPath << "size:" << actual;
    emit modelDownloaded(localPath);
    accept(); // Close the page on success and return to the main window to load the model
    reply->deleteLater();
}

void ModelManageDialog::onRowDoubleClicked(const QModelIndex & index) {
    const QString id = index.sibling(index.row(), ModelListModel::IdColumn).data().toString();
    if (!id.isEmpty()) {
        QDesktopServices::openUrl(QUrl("https://huggingface.co/" + id));
    }
}

void ModelManageDialog::onOpenPage() {
    if (!m_selectedId.isEmpty()) {
        QDesktopServices::openUrl(QUrl("https://huggingface.co/" + m_selectedId));
    }
}

void ModelManageDialog::onCopyId() {
    if (!m_selectedId.isEmpty()) {
        QApplication::clipboard()->setText(m_selectedId);
        ui.statusLabel->setText(I18n::t("已复制模型 ID：%1").arg(m_selectedId));
    }
}

// —— Hover tooltip with model intro ——

// Hide the tip when the mouse leaves the list / the page closes
bool ModelManageDialog::eventFilter(QObject * watched, QEvent * event) {
    if (watched == ui.table->viewport() && event->type() == QEvent::Leave) {
        m_hoverId.clear();
        if (m_descTimer) {
            m_descTimer->stop();
        }
        if (m_hoverTip) {
            m_hoverTip->hide();
        }
    }
    return QDialog::eventFilter(watched, event);
}

// Metadata for the hovered row (title + type/downloads/likes/updated), used as the tooltip header
QString ModelManageDialog::hoverBaseHtml(const QModelIndex & index) const {
    const int row = index.row();
    auto cell = [&index, row](int column) {
        return index.sibling(row, column).data().toString();
    };
    const QString meta = I18n::t("类型 %1 · 下载 %2 · 点赞 %3 · 更新 %4")
                             .arg(cell(ModelListModel::TagColumn).toHtmlEscaped(),
                                  cell(ModelListModel::DownloadsColumn),
                                  cell(ModelListModel::LikesColumn),
                                  cell(ModelListModel::UpdatedColumn));
    return QStringLiteral("<b>%1</b><br><span style=\"color:#b0b0c0;\">%2</span>")
        .arg(cell(ModelListModel::IdColumn).toHtmlEscaped(), meta);
}

void ModelManageDialog::onRowHovered(const QModelIndex & index) {
    if (!index.isValid()) {
        return;
    }
    const QString id = index.sibling(index.row(), ModelListModel::IdColumn).data().toString();
    if (id.isEmpty() || id == m_hoverId) {
        return;
    }
    m_hoverId = id;
    m_hoverBase = hoverBaseHtml(index);
    if (m_hoverTip && m_hoverTip->isVisible()) {
        m_hoverTip->hide(); // Hide the old tip when moving to a new row; the debounce shows the new one later
    }
    m_descTimer->start(); // Debounce: fetch the README only after hovering for 300ms
}

// Fetch the model README (try the list's source site first; on failure switch to the other site)
void ModelManageDialog::fetchDescription(const QString & id, bool useMirror) {
    m_descRequested.insert(id);
    QNetworkRequest req(QUrl(apiHost(useMirror) + "/" + id + "/raw/main/README.md"));
    req.setTransferTimeout(8000);
    QNetworkReply * reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, id, useMirror] {
        handleDescriptionReply(reply, id, useMirror);
    });
}

void ModelManageDialog::handleDescriptionReply(QNetworkReply * reply, const QString & id,
                                               bool wasMirror) {
    reply->deleteLater();
    if (reply->error() != QNetworkReply::NoError) {
        if (!wasMirror) {
            fetchDescription(id, true); // Official site failed -> retry once via the mirror
            return;
        }
        m_descCache.insert(id, QString()); // Neither site has a README
    } else {
        m_descCache.insert(id, readmeSummary(QString::fromUtf8(reply->readAll())));
    }
    if (qEnvironmentVariableIsSet("QLLAMA_TEST_HOVER")) {
        qInfo().noquote() << "DESC:" << id << "=>" << m_descCache.value(id).left(120);
    }
    if (id == m_hoverId) {
        showModelTooltip(); // The mouse is still hovering that row
    }
}

// Custom tooltip: QToolTip is a system translucent window on macOS and nearby text bleeds through,
// so use a frameless ToolTip-type QLabel whose opaque background is fully controlled by QSS.
QLabel * ModelManageDialog::hoverTip() {
    if (!m_hoverTip) {
        m_hoverTip = new QLabel(this, Qt::ToolTip | Qt::FramelessWindowHint);
        m_hoverTip->setObjectName("modelHoverTip");
        m_hoverTip->setTextFormat(Qt::RichText);
        m_hoverTip->setWordWrap(true); // Wrap within the fixed width (width on rich-text tables is unreliable)
        m_hoverTip->setAttribute(Qt::WA_ShowWithoutActivating);
        m_hoverTip->setAttribute(Qt::WA_TransparentForMouseEvents);
        m_hoverTip->setFocusPolicy(Qt::NoFocus);
    }
    return m_hoverTip;
}

void ModelManageDialog::showModelTooltip() {
    if (m_hoverId.isEmpty()) {
        return;
    }
    const QString desc = m_descCache.value(m_hoverId);
    const QString body = desc.isEmpty() ? I18n::t("（暂无模型介绍）")
                                        : desc.toHtmlEscaped();
    const QString html = QStringLiteral("%1<br><br>%2").arg(m_hoverBase, body);
    QLabel * tip = hoverTip();
    tip->setFixedWidth(430);
    tip->setText(html);
    tip->adjustSize();
    // Show below-right of the cursor, clamped to the screen
    QPoint pos = QCursor::pos() + QPoint(14, 18);
    if (const QScreen * scr = screen()) {
        const QRect avail = scr->availableGeometry();
        pos.setX(qBound(avail.left(), pos.x(), avail.right() - tip->width()));
        pos.setY(qBound(avail.top(), pos.y(), avail.bottom() - tip->height()));
    }
    tip->move(pos);
    tip->show();
    tip->raise();
}
