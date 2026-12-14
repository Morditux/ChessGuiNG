//
// Dialog for selecting and configuring ChessGui's built-in chess engine.
//

#include "builtinenginedialog.h"

#include "builtinengine.h"
#include "nnue.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

BuiltinEngineDialog::BuiltinEngineDialog(int threads, int hashMegabytes,
                                         bool useNnue, const QString &nnuePath,
                                         QWidget *parent)
    : QDialog(parent) {
    setWindowTitle(tr("Built-in Engine"));
    setModal(true);
    resize(540, 340);

    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(12, 12, 12, 12);
    mainLayout->setSpacing(10);

    auto *description = new QLabel(
        tr("Select and configure ChessGui's built-in engine for live analysis, "
           "MultiPV variations, and whole-game analysis."),
        this);
    description->setWordWrap(true);
    mainLayout->addWidget(description);

    auto *searchGroup = new QGroupBox(tr("Search"), this);
    auto *searchForm = new QFormLayout(searchGroup);
    searchForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    threadsSpin_ = new QSpinBox(searchGroup);
    threadsSpin_->setObjectName(QStringLiteral("builtinThreadsSpin"));
    threadsSpin_->setRange(BuiltinEngine::MinThreads, BuiltinEngine::MaxThreads);
    threadsSpin_->setSpecialValueText(tr("Automatic"));
    threadsSpin_->setValue(
        qBound(BuiltinEngine::MinThreads, threads, BuiltinEngine::MaxThreads));
    threadsSpin_->setAccessibleName(tr("Built-in engine threads"));
    threadsSpin_->setToolTip(
        tr("Number of worker threads used during analysis. Automatic follows "
           "the available hardware threads; one makes searches deterministic."));
    searchForm->addRow(tr("Threads:"), threadsSpin_);

    hashSpin_ = new QSpinBox(searchGroup);
    hashSpin_->setObjectName(QStringLiteral("builtinHashSpin"));
    hashSpin_->setRange(BuiltinEngine::MinHashMegabytes,
                        BuiltinEngine::MaxHashMegabytes);
    hashSpin_->setSuffix(tr(" MB"));
    hashSpin_->setValue(qBound(BuiltinEngine::MinHashMegabytes, hashMegabytes,
                               BuiltinEngine::MaxHashMegabytes));
    hashSpin_->setAccessibleName(tr("Hash table size"));
    hashSpin_->setToolTip(
        tr("Memory allocated to the transposition table, in megabytes."));
    searchForm->addRow(tr("Hash table:"), hashSpin_);

    mainLayout->addWidget(searchGroup);

    auto *evalGroup = new QGroupBox(tr("Evaluation"), this);
    auto *evalLayout = new QVBoxLayout(evalGroup);

    useNnueCheck_ = new QCheckBox(
        tr("Use NNUE neural network evaluation"), evalGroup);
    useNnueCheck_->setObjectName(QStringLiteral("builtinUseNnueCheck"));
    useNnueCheck_->setChecked(useNnue);
    useNnueCheck_->setToolTip(
        tr("When disabled, the built-in engine falls back to the classical "
           "heuristic evaluator configured in Settings > Evaluation params."));
    connect(useNnueCheck_, &QCheckBox::toggled,
            this, &BuiltinEngineDialog::updateNnueControls);
    evalLayout->addWidget(useNnueCheck_);

    auto *nnueRow = new QHBoxLayout;
    auto *nnueLabel = new QLabel(tr("NNUE network:"), evalGroup);
    nnuePathEdit_ = new QLineEdit(evalGroup);
    nnuePathEdit_->setObjectName(QStringLiteral("builtinNnuePathEdit"));
    nnuePathEdit_->setText(nnuePath.trimmed());
    nnuePathEdit_->setPlaceholderText(tr("Default bundled network"));
    nnuePathEdit_->setClearButtonEnabled(true);
    nnuePathEdit_->setAccessibleName(tr("NNUE network file"));
    connect(nnuePathEdit_, &QLineEdit::textChanged,
            this, &BuiltinEngineDialog::updateNnueControls);

    browseNnueButton_ = new QPushButton(tr("Browse…"), evalGroup);
    browseNnueButton_->setObjectName(QStringLiteral("browseNnueButton"));
    browseNnueButton_->setAutoDefault(false);
    connect(browseNnueButton_, &QPushButton::clicked,
            this, &BuiltinEngineDialog::browseForNnueFile);

    nnueRow->addWidget(nnueLabel);
    nnueRow->addWidget(nnuePathEdit_, 1);
    nnueRow->addWidget(browseNnueButton_);
    evalLayout->addLayout(nnueRow);

    statusLabel_ = new QLabel(evalGroup);
    statusLabel_->setObjectName(QStringLiteral("builtinNnueStatusLabel"));
    statusLabel_->setWordWrap(true);
    evalLayout->addWidget(statusLabel_);

    mainLayout->addWidget(evalGroup, 1);

    auto *buttonBox = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel |
            QDialogButtonBox::RestoreDefaults,
        this);
    buttonBox->button(QDialogButtonBox::Ok)->setDefault(true);
    QPushButton *restoreButton =
        buttonBox->button(QDialogButtonBox::RestoreDefaults);
    restoreButton->setObjectName(QStringLiteral("restoreDefaultsButton"));
    connect(buttonBox, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttonBox, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(restoreButton, &QPushButton::clicked,
            this, &BuiltinEngineDialog::restoreDefaults);
    mainLayout->addWidget(buttonBox);

    updateNnueControls();
}

int BuiltinEngineDialog::threads() const {
    return threadsSpin_ != nullptr ? threadsSpin_->value() : 0;
}

int BuiltinEngineDialog::hashMegabytes() const {
    return hashSpin_ != nullptr ? hashSpin_->value()
                                : BuiltinEngine::DefaultHashMegabytes;
}

bool BuiltinEngineDialog::useNnue() const {
    return useNnueCheck_ != nullptr && useNnueCheck_->isChecked();
}

QString BuiltinEngineDialog::nnuePath() const {
    return nnuePathEdit_ != nullptr ? nnuePathEdit_->text().trimmed()
                                    : QString();
}

void BuiltinEngineDialog::browseForNnueFile() {
    const QString current = nnuePath();
    const QString startDir =
        current.isEmpty() ? QString() : QFileInfo(current).absolutePath();
    const QString selected = QFileDialog::getOpenFileName(
        this,
        tr("Select NNUE Network File"),
        startDir,
        tr("NNUE Networks (*.nnue);;All Files (*)"));
    if (!selected.isEmpty()) {
        nnuePathEdit_->setText(selected);
    }
}

void BuiltinEngineDialog::updateNnueControls() {
    const bool nnueEnabled = useNnue();
    if (nnuePathEdit_ != nullptr) {
        nnuePathEdit_->setEnabled(nnueEnabled);
    }
    if (browseNnueButton_ != nullptr) {
        browseNnueButton_->setEnabled(nnueEnabled);
    }
    if (statusLabel_ == nullptr) {
        return;
    }

    if (!nnueEnabled) {
        statusLabel_->setText(
            tr("Classical heuristic evaluator active (NNUE disabled)."));
        return;
    }

    const QString simd = QString::fromLatin1(Nnue::activeSimdBackend());
    const QString customPath = nnuePath();
    if (!customPath.isEmpty()) {
        statusLabel_->setText(
            tr("Custom network: %1 (%2)")
                .arg(QFileInfo(customPath).fileName(), simd));
        return;
    }

    if (const auto active = Nnue::activeNetwork(); active != nullptr) {
        statusLabel_->setText(
            tr("Active network: %1 (%2)")
                .arg(QFileInfo(active->loadedPath()).fileName(), simd));
        return;
    }

    const QString defaultPath = Nnue::findDefaultNetworkPath();
    if (!defaultPath.isEmpty()) {
        statusLabel_->setText(
            tr("Default network available: %1 (%2)")
                .arg(QFileInfo(defaultPath).fileName(), simd));
    } else {
        statusLabel_->setText(
            tr("No NNUE network found; falling back to classical evaluation."));
    }
}

void BuiltinEngineDialog::restoreDefaults() {
    if (threadsSpin_ != nullptr) {
        threadsSpin_->setValue(0);
    }
    if (hashSpin_ != nullptr) {
        hashSpin_->setValue(BuiltinEngine::DefaultHashMegabytes);
    }
    if (useNnueCheck_ != nullptr) {
        useNnueCheck_->setChecked(true);
    }
    if (nnuePathEdit_ != nullptr) {
        nnuePathEdit_->clear();
    }
    updateNnueControls();
}
