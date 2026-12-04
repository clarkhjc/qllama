#pragma once

#include <QAbstractTableModel>
#include <QString>
#include <QVector>

// Hugging Face model entry
struct ModelEntry {
    QString id;
    QString pipelineTag;
    qlonglong downloads = 0;
    qlonglong likes = 0;
    QString lastModified; // YYYY-MM-DD
};

// Model list data model (used with QTableView + QSortFilterProxyModel).
// Numeric columns display as 1.2M / 345K, while sorting uses the raw value from RawValueRole.
class ModelListModel : public QAbstractTableModel {
    Q_OBJECT
public:
    enum Column {
        IdColumn = 0,
        TagColumn,
        DownloadsColumn,
        LikesColumn,
        UpdatedColumn,
        ColumnCount,
    };
    enum Role {
        RawValueRole = Qt::UserRole + 1, // Raw value for numeric columns (used for sorting)
    };

    explicit ModelListModel(QObject * parent = nullptr);

    int      rowCount(const QModelIndex & parent = QModelIndex()) const override;
    int      columnCount(const QModelIndex & parent = QModelIndex()) const override;
    QVariant data(const QModelIndex & index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation,
                        int role = Qt::DisplayRole) const override;

    void setModels(const QVector<ModelEntry> & models);
    QString idAt(int row) const;

private:
    QVector<ModelEntry> m_models;
};
