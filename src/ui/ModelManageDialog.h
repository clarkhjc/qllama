#pragma once

#include "ui/ConfigDialog.h"

#include <QByteArray>
#include <QDialog>
#include <QHash>
#include <QModelIndex>
#include <QNetworkAccessManager>
#include <QSaveFile>
#include <QSet>

#include <memory>

#include "ui_modelmanagedialog.h"

class QNetworkReply;
class QSortFilterProxyModel;
class QTimer;
class QLabel;
class ModelListModel;

// Model management page: fetch the latest model list from Hugging Face, download GGUF files, and set one as the current model.
// Falls back to the hf-mirror.com mirror when huggingface.co is unreachable.
// The list uses model/view: ModelListModel (data) + QSortFilterProxyModel (sorting) + QTableView.
class ModelManageDialog : public QDialog {
    Q_OBJECT
public:
    explicit ModelManageDialog(const AppConfig & config, QWidget * parent = nullptr);

signals:
    // Download finished (local file path); the main window sets it as the current model
    void modelDownloaded(const QString & localPath);

protected:
    void closeEvent(QCloseEvent * event) override;
    void reject() override; // Esc / close button: must also be blocked during a download
    bool eventFilter(QObject * watched, QEvent * event) override;

private slots:
    void onRefresh();
    void onRowDoubleClicked(const QModelIndex & index);
    void onRowHovered(const QModelIndex & index);
    void onOpenPage();
    void onCopyId();
    void onDownloadGguf();
    void cancelDownload();
    void browseSaveDir();

private:
    QString apiHost(bool mirror) const;
    void fetchModels(bool useMirror);
    void handleModelsReply(QNetworkReply * reply, bool wasMirror);
    void fetchTree(bool useMirror, const QString & repoId);
    void handleTreeReply(QNetworkReply * reply, bool wasMirror, const QString & repoId);
    void startDownload(const QString & modelId, const QString & filePath,
                       bool useMirror = false, bool forceOverwrite = false,
                       qint64 expectedSize = 0);
    void handleDownloadFinished(QNetworkReply * reply, const QString & modelId,
                                const QString & filePath, bool wasMirror,
                                const QString & localPath, qint64 expectedSize);
    void resetDownloadState();
    void setBusy(bool busy);
    void updateSelectionActions();

    // —— Hover tooltip with model intro (first README paragraph) ——
    QString hoverBaseHtml(const QModelIndex & index) const;
    void fetchDescription(const QString & id, bool useMirror);
    void handleDescriptionReply(QNetworkReply * reply, const QString & id, bool wasMirror);
    void showModelTooltip();
    QLabel * hoverTip(); // Custom opaque tooltip (QToolTip is system-translucent on macOS)

    Ui::ModelManageDialog ui;
    QNetworkAccessManager m_nam;
    ModelListModel *        m_model = nullptr;
    QSortFilterProxyModel * m_proxy = nullptr;
    QString m_selectedId;
    bool m_busy = false;            // List query or download in progress (disables interaction globally)
    bool m_downloading = false;
    bool m_downloadCancelled = false;
    bool m_downloadIoError = false; // Local file write failed during download (disk full / permission denied)
    // A new object is created for every download attempt: after QSaveFile::cancelWriting() the same object
    // cannot be reopened ("already open"), so mirror retries must use a fresh instance.
    std::unique_ptr<QSaveFile> m_downloadFile;
    QNetworkReply * m_reply = nullptr; // Current download reply, used to cancel the download
    qint64 m_downloadWritten = 0;   // Bytes successfully written to the temp file
    QByteArray m_downloadHead;      // First 4 bytes of the file, used to verify the GGUF magic

    QTimer * m_descTimer = nullptr;   // Hover debounce
    QLabel * m_hoverTip = nullptr;    // Custom hover tooltip
    QString  m_hoverId;
    QString  m_hoverBase;             // Metadata HTML for the current row
    bool     m_listMirror = false;    // The list was fetched successfully from the mirror
    QHash<QString, QString> m_descCache;   // Model intro cache (empty string = no README)
    QSet<QString>           m_descRequested;
};
