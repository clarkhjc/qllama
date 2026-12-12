#include "ui/ConfigDialog.h"
#include "common/I18n.h"
#include "common/Logging.h"
#include "common/Theme.h"

#include <QCheckBox>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QIcon>
#include <QLineEdit>
#include <QPushButton>
#include <QScreen>
#include <QSpinBox>
#include <QStyle>
#include <QTabBar>
#include <QTimer>
#include <QUrl>

ConfigDialog::ConfigDialog(const AppConfig & config, QWidget * parent) : QDialog(parent) {
    ui.setupUi(this); // UI layout lives in ui/configdialog.ui (edited with Qt Designer)

    // Keep tabs compact (do not stretch to fill the row); QLLAMA_CONFIG_TAB selects the initial page for screenshots/debugging
    ui.tabs->tabBar()->setExpanding(false);
    if (qEnvironmentVariableIsSet("QLLAMA_CONFIG_TAB")) {
        ui.tabs->setCurrentIndex(qEnvironmentVariableIntValue("QLLAMA_CONFIG_TAB"));
    }

    // Tab contents live in a scroll area: scroll when content is taller than the screen, keeping the bottom "Cancel/OK" buttons always visible
    ui.tabsScroll->viewport()->setAutoFillBackground(false);
    if (const QScreen * scr = screen()) {
        const int maxH = qMax(420, scr->availableGeometry().height() - 140); // Reserve room for title bar / menu bar / Dock
        setMaximumHeight(maxH);
        resize(width(), qMin(maxH, 700)); // The scroll area handles content overflow
    }

    // One-click clear buttons for text fields
    ui.mmprojEdit->setClearButtonEnabled(true);
    ui.systemPromptEdit->setClearButtonEnabled(true);

    // Center form labels vertically against their fields. QFormLayout gives labels only
    // their sizeHint height, so taller spin boxes look top-aligned even with AlignVCenter.
    // Giving each label the field's height makes the label text center in the same row.
    for (QFormLayout * form : {ui.basicFormLayout, ui.imageOptionsLayout, ui.samplingLayout,
                               ui.perfLayout}) {
        form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        for (int row = 0; row < form->rowCount(); ++row) {
            QLayoutItem * labelItem = form->itemAt(row, QFormLayout::LabelRole);
            QLayoutItem * fieldItem = form->itemAt(row, QFormLayout::FieldRole);
            if (!labelItem || !fieldItem || !labelItem->widget() || !fieldItem->widget()) {
                continue;
            }
            labelItem->widget()->setMinimumHeight(fieldItem->widget()->sizeHint().height());
        }
    }

    // Constrain numeric input width: QFormLayout stretches fields, and overly wide spin boxes are hard to read
    const QList<QAbstractSpinBox *> spinBoxes = {
        ui.tempSpin, ui.ctxSpin, ui.nPredictSpin, ui.topKSpin, ui.topPSpin, ui.minPSpin,
        ui.gpuLayersSpin, ui.batchSpin, ui.threadsSpin,
        ui.imageTokensSpin, ui.imageHistoryTurnsSpin,
    };
    for (QAbstractSpinBox * spin : spinBoxes) {
        spin->setMaximumWidth(360);
    }

    // —— Populate controls from the current config ——
    ui.tempSpin->setValue(config.chat.temperature);
    ui.ctxSpin->setValue((int) config.chat.n_ctx);
    ui.nPredictSpin->setValue(config.chat.n_predict);
    ui.systemPromptEdit->setText(config.systemPrompt);

    // Theme (currently active value; buttons preview immediately when clicked)
    m_theme = Theme::normalized(config.theme);
    ui.themeLightBtn->setChecked(m_theme == "light");
    ui.themeDarkBtn->setChecked(m_theme == "dark");
    ui.themePinkBtn->setChecked(m_theme == "pink");

    // Language (buttons preview immediately when clicked)
    m_language = I18n::normalized(config.language);
    ui.langZhBtn->setChecked(m_language == "zh");
    ui.langEnBtn->setChecked(m_language == "en");

    ui.mmprojEdit->setText(QString::fromStdString(config.chat.mmprojPath));
    ui.topKSpin->setValue(config.chat.top_k);
    ui.topPSpin->setValue(config.chat.top_p);
    ui.minPSpin->setValue(config.chat.min_p);
    ui.gpuLayersSpin->setValue(config.chat.n_gpu_layers);
    ui.batchSpin->setValue((int) config.chat.n_batch);
    ui.threadsSpin->setValue(config.chat.n_threads);
    ui.imageTokensSpin->setValue(config.chat.image_max_tokens);
    ui.imageHistoryTurnsSpin->setValue(config.chat.history_image_turns);
    const bool seedRandom = config.chat.seed == LLAMA_DEFAULT_SEED;
    ui.seedRandomCheck->setChecked(seedRandom);
    ui.seedSpin->setEnabled(!seedRandom);
    if (!seedRandom) {
        ui.seedSpin->setValue((int) config.chat.seed);
    }
    ui.thinkCheck->setChecked(config.chat.enable_thinking);
    ui.autoTrimCheck->setChecked(config.chat.auto_trim);

    // —— Connections ——
    connect(ui.browseMmprojBtn, &QPushButton::clicked, this, &ConfigDialog::browseMmproj);
    connect(ui.mmprojEdit, &QLineEdit::textEdited, this, &ConfigDialog::mmprojPathChangedByUser);
    connect(ui.seedRandomCheck, &QCheckBox::toggled, ui.seedSpin, &QSpinBox::setDisabled);
    connect(ui.buttonBox, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(ui.buttonBox, &QDialogButtonBox::rejected, this, &QDialog::reject);

    // Theme buttons: apply immediately on click (live preview; the main window restores the original theme on cancel)
    connect(ui.themeLightBtn, &QPushButton::clicked, this, [this] { setTheme("light"); });
    connect(ui.themeDarkBtn, &QPushButton::clicked, this, [this] { setTheme("dark"); });
    connect(ui.themePinkBtn, &QPushButton::clicked, this, [this] { setTheme("pink"); });

    // Language buttons: preview immediately on click (the main window restores the original language on cancel)
    connect(ui.langZhBtn, &QPushButton::clicked, this, [this] { setLanguage("zh"); });
    connect(ui.langEnBtn, &QPushButton::clicked, this, [this] { setLanguage("en"); });

    // —— Icons (monochrome SVGs tinted per theme, see Theme::icon) ——
    // objectName lets QSS distinguish primary/secondary buttons; after renaming at runtime, re-polish for styles to apply
    QPushButton * okBtn = ui.buttonBox->button(QDialogButtonBox::Ok);
    QPushButton * cancelBtn = ui.buttonBox->button(QDialogButtonBox::Cancel);
    okBtn->setObjectName("configOkBtn");
    cancelBtn->setObjectName("configCancelBtn");
    okBtn->setIconSize(QSize(15, 15));
    cancelBtn->setIconSize(QSize(15, 15));
    for (QPushButton * btn : {okBtn, cancelBtn}) {
        btn->style()->unpolish(btn);
        btn->style()->polish(btn);
    }
    refreshIcons();
    ui.tabs->setIconSize(QSize(16, 16));

    // Static widget texts (.ui Chinese -> current language) + dynamic texts
    I18n::retranslateTree(this);
    refreshTexts();

    // Debug: QLLAMA_DUMP_GEOMETRY=1 prints label/field geometry to verify vertical alignment
    if (qEnvironmentVariableIsSet("QLLAMA_DUMP_GEOMETRY")) {
        QTimer::singleShot(250, this, [this] {
            auto center = [](const QWidget * w) {
                return w->mapTo(w->window(), w->rect().center());
            };
            qInfo().noquote() << "ALIGN tempLabel:" << ui.tempLabel->geometry() << center(ui.tempLabel)
                              << "tempSpin:" << ui.tempSpin->geometry() << center(ui.tempSpin);
            qInfo().noquote() << "ALIGN topKLabel:" << ui.topKLabel->geometry() << center(ui.topKLabel)
                              << "topKSpin:" << ui.topKSpin->geometry() << center(ui.topKSpin);
        });
    }

    // —— Open log: reveal the log file in Finder ——
    connect(ui.openLogBtn, &QPushButton::clicked, this, [] {
        const QString path = logFilePath();
        if (QFileInfo::exists(path)) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
        }
    });
}

// Theme buttons: apply and reset icons (Theme::apply swaps the QSS globally)
void ConfigDialog::setTheme(const QString & name) {
    m_theme = Theme::normalized(name);
    Theme::apply(m_theme);
    refreshIcons();
}

// Language buttons: apply and retranslate the UI
void ConfigDialog::setLanguage(const QString & code) {
    m_language = I18n::normalized(code);
    I18n::setLanguage(m_language);
    I18n::retranslateTree(this);
    refreshTexts();
    emit languageChanged(m_language);
}

// Refresh texts set in code after a language switch
void ConfigDialog::refreshTexts() {
    ui.buttonBox->button(QDialogButtonBox::Ok)->setText(I18n::t("确定"));
    ui.buttonBox->button(QDialogButtonBox::Cancel)->setText(I18n::t("取消"));
    ui.openLogBtn->setToolTip(I18n::t("日志文件：%1").arg(logFilePath()));
}

void ConfigDialog::refreshIcons() {
    ui.browseMmprojBtn->setIcon(Theme::icon("folder"));
    // The OK button has a gradient primary background; use the white icon variant for contrast
    ui.buttonBox->button(QDialogButtonBox::Ok)->setIcon(Theme::icon("check-white"));
    ui.buttonBox->button(QDialogButtonBox::Cancel)->setIcon(Theme::icon("x"));
    ui.openLogBtn->setIcon(Theme::icon("folder"));
    ui.tabs->setTabIcon(0, Theme::icon("star"));     // Basic config
    ui.tabs->setTabIcon(1, Theme::icon("settings")); // Full config
}

AppConfig ConfigDialog::config() const {
    AppConfig c;
    c.systemPrompt = ui.systemPromptEdit->text().trimmed();
    c.theme        = m_theme;
    c.language     = m_language;

    ChatOptions & o = c.chat;
    o.n_ctx           = (uint32_t) ui.ctxSpin->value();
    o.n_batch         = (uint32_t) ui.batchSpin->value();
    o.n_gpu_layers    = ui.gpuLayersSpin->value();
    o.n_threads       = ui.threadsSpin->value();
    o.n_predict       = ui.nPredictSpin->value();
    o.temperature     = (float) ui.tempSpin->value();
    o.top_k           = ui.topKSpin->value();
    o.top_p           = (float) ui.topPSpin->value();
    o.min_p           = (float) ui.minPSpin->value();
    o.seed            = ui.seedRandomCheck->isChecked() ? LLAMA_DEFAULT_SEED : (uint32_t) ui.seedSpin->value();
    o.enable_thinking = ui.thinkCheck->isChecked();
    o.auto_trim       = ui.autoTrimCheck->isChecked();
    o.mmprojPath      = ui.mmprojEdit->text().trimmed().toStdString();
    o.image_max_tokens    = ui.imageTokensSpin->value();
    o.history_image_turns = ui.imageHistoryTurnsSpin->value();
    return c;
}

void ConfigDialog::browseMmproj() {
    const QString path = QFileDialog::getOpenFileName(this, I18n::t("选择多模态投影模型"),
        QFileInfo(ui.mmprojEdit->text()).absolutePath(),
        I18n::t("mmproj 模型 (*.gguf);;GGUF 模型 (*.gguf);;所有文件 (*)"));
    if (!path.isEmpty()) {
        ui.mmprojEdit->setText(path);
        emit mmprojPathChangedByUser();
    }
}
