// Dialog for configuring a new game against a UCI engine or the built-in engine.

#include "computergamedialog.h"

#include <QComboBox>
#include <QDate>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRandomGenerator>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QVBoxLayout>

ComputerGameDialog::ComputerGameDialog(
    const QString &engineName,
    bool externalEngineAvailable,
    ComputerGameSettings::BuiltinDifficulty defaultDifficulty,
    QWidget *parent)
    : QDialog(parent)
    , externalEngineName_(engineName)
    , externalEngineAvailable_(externalEngineAvailable) {
    setWindowTitle(tr("Play against computer"));
    setModal(true);
    setMinimumWidth(460);
    resize(540, 540);

    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(12, 12, 12, 12);
    mainLayout->setSpacing(10);

    engineLabel_ = new QLabel(this);
    engineLabel_->setWordWrap(true);
    mainLayout->addWidget(engineLabel_);

    auto *pgnGroup = new QGroupBox(tr("PGN information"), this);
    auto *pgnLayout = new QFormLayout(pgnGroup);
    pgnLayout->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    eventEdit_ = new QLineEdit(tr("Casual Game"), pgnGroup);
    eventEdit_->setObjectName(QStringLiteral("eventEdit"));
    pgnLayout->addRow(tr("Event:"), eventEdit_);

    siteEdit_ = new QLineEdit(tr("ChessGui"), pgnGroup);
    siteEdit_->setObjectName(QStringLiteral("siteEdit"));
    pgnLayout->addRow(tr("Site:"), siteEdit_);

    dateEdit_ = new QLineEdit(
        QDate::currentDate().toString(Qt::ISODate).replace(QChar('-'), QChar('.')),
        pgnGroup);
    dateEdit_->setObjectName(QStringLiteral("dateEdit"));
    dateEdit_->setPlaceholderText(tr("YYYY.MM.DD"));
    pgnLayout->addRow(tr("Date:"), dateEdit_);

    roundEdit_ = new QLineEdit(tr("1"), pgnGroup);
    roundEdit_->setObjectName(QStringLiteral("roundEdit"));
    pgnLayout->addRow(tr("Round:"), roundEdit_);

    playerNameEdit_ = new QLineEdit(tr("Player"), pgnGroup);
    playerNameEdit_->setObjectName(QStringLiteral("playerNameEdit"));
    pgnLayout->addRow(tr("Your name:"), playerNameEdit_);

    engineNameEdit_ = new QLineEdit(engineName, pgnGroup);
    engineNameEdit_->setObjectName(QStringLiteral("engineNameEdit"));
    connect(engineNameEdit_, &QLineEdit::textEdited, this,
            [this](const QString &) { engineNameEdited_ = true; });
    pgnLayout->addRow(tr("Engine name:"), engineNameEdit_);

    mainLayout->addWidget(pgnGroup);

    auto *gameGroup = new QGroupBox(tr("Game settings"), this);
    auto *gameLayout = new QFormLayout(gameGroup);
    gameLayout->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    opponentCombo_ = new QComboBox(gameGroup);
    opponentCombo_->setObjectName(QStringLiteral("opponentCombo"));
    if (externalEngineAvailable_) {
        const QString label = externalEngineName_.isEmpty()
                                  ? tr("UCI Engine")
                                  : externalEngineName_;
        opponentCombo_->addItem(tr("UCI engine — %1").arg(label), false);
    }
    opponentCombo_->addItem(tr("Built-in engine (ChessGui)"), true);
    opponentCombo_->setCurrentIndex(0);
    opponentCombo_->setToolTip(
        tr("Choose between the loaded UCI engine and the built-in opponent"));
    gameLayout->addRow(tr("Opponent:"), opponentCombo_);

    difficultyCombo_ = new QComboBox(gameGroup);
    difficultyCombo_->setObjectName(QStringLiteral("difficultyCombo"));
    difficultyCombo_->addItem(
        tr("Beginner (~1000 Elo)"),
        static_cast<int>(ComputerGameSettings::BuiltinDifficulty::Beginner));
    difficultyCombo_->addItem(
        tr("Intermediate (~1500 Elo)"),
        static_cast<int>(ComputerGameSettings::BuiltinDifficulty::Intermediate));
    difficultyCombo_->addItem(
        tr("Club (~1900 Elo)"),
        static_cast<int>(ComputerGameSettings::BuiltinDifficulty::Club));
    difficultyCombo_->addItem(
        tr("Strong (~2100 Elo)"),
        static_cast<int>(ComputerGameSettings::BuiltinDifficulty::Strong));
    const int defaultDiffIndex =
        difficultyCombo_->findData(static_cast<int>(defaultDifficulty));
    difficultyCombo_->setCurrentIndex(defaultDiffIndex >= 0 ? defaultDiffIndex : 2);
    difficultyCombo_->setToolTip(
        tr("Playing strength of the built-in opponent"));
    gameLayout->addRow(tr("Difficulty:"), difficultyCombo_);

    connect(opponentCombo_, &QComboBox::currentIndexChanged, this,
            [this](int) { updateOpponentUi(); });
    connect(difficultyCombo_, &QComboBox::currentIndexChanged, this,
            [this](int) { updateOpponentUi(); });
    updateOpponentUi();

    colorCombo_ = new QComboBox(gameGroup);
    colorCombo_->setObjectName(QStringLiteral("colorCombo"));
    colorCombo_->addItem(tr("White"));
    colorCombo_->addItem(tr("Black"));
    colorCombo_->addItem(tr("Random"));
    colorCombo_->setToolTip(tr("Choose the side controlled by you"));
    gameLayout->addRow(tr("You play:"), colorCombo_);

    timeControlCombo_ = new QComboBox(gameGroup);
    timeControlCombo_->setObjectName(QStringLiteral("timeControlCombo"));
    timeControlCombo_->addItem(tr("2 hours / player"),
                               QVariant::fromValue<qint64>(7200000));
    timeControlCombo_->addItem(tr("1 hour / player"),
                               QVariant::fromValue<qint64>(3600000));
    timeControlCombo_->addItem(tr("30 minutes / player"),
                               QVariant::fromValue<qint64>(1800000));
    timeControlCombo_->addItem(tr("15 minutes / player"),
                               QVariant::fromValue<qint64>(900000));
    timeControlCombo_->addItem(tr("Blitz — 5 minutes / player"),
                               QVariant::fromValue<qint64>(300000));
    // The custom entry carries a negative value: a real base time is never
    // negative, so it can never be mistaken for a preset.
    timeControlCombo_->addItem(tr("Custom…"),
                               QVariant::fromValue<qint64>(-1));
    timeControlCombo_->setCurrentIndex(0);
    gameLayout->addRow(tr("Time control:"), timeControlCombo_);

    incrementCombo_ = new QComboBox(gameGroup);
    incrementCombo_->setObjectName(QStringLiteral("incrementCombo"));
    incrementCombo_->addItem(tr("No increment"), QVariant::fromValue<qint64>(0));
    incrementCombo_->addItem(tr("1 second"), QVariant::fromValue<qint64>(1000));
    incrementCombo_->addItem(tr("2 seconds"), QVariant::fromValue<qint64>(2000));
    incrementCombo_->addItem(tr("3 seconds"), QVariant::fromValue<qint64>(3000));
    incrementCombo_->addItem(tr("5 seconds"), QVariant::fromValue<qint64>(5000));
    incrementCombo_->addItem(tr("10 seconds"), QVariant::fromValue<qint64>(10000));
    incrementCombo_->addItem(tr("15 seconds"), QVariant::fromValue<qint64>(15000));
    incrementCombo_->addItem(tr("30 seconds"), QVariant::fromValue<qint64>(30000));
    incrementCombo_->addItem(tr("60 seconds"), QVariant::fromValue<qint64>(60000));
    incrementCombo_->setCurrentIndex(0);
    incrementCombo_->setToolTip(
        tr("Time added to a player's clock after every move played"));
    gameLayout->addRow(tr("Increment:"), incrementCombo_);

    customMinutesSpin_ = new QSpinBox(gameGroup);
    customMinutesSpin_->setObjectName(QStringLiteral("customMinutesSpin"));
    customMinutesSpin_->setRange(1, 600);
    customMinutesSpin_->setValue(10);
    customMinutesSpin_->setSuffix(tr(" min"));
    customMinutesSpin_->setToolTip(
        tr("Base time given to each player when the custom control is used"));
    gameLayout->addRow(tr("Custom base time:"), customMinutesSpin_);

    customIncrementSpin_ = new QSpinBox(gameGroup);
    customIncrementSpin_->setObjectName(QStringLiteral("customIncrementSpin"));
    customIncrementSpin_->setRange(0, 180);
    customIncrementSpin_->setValue(0);
    customIncrementSpin_->setSuffix(tr(" s"));
    customIncrementSpin_->setToolTip(
        tr("Increment used with the custom base time"));
    gameLayout->addRow(tr("Custom increment:"), customIncrementSpin_);

    connect(timeControlCombo_, &QComboBox::currentIndexChanged, this,
            [this](int) { updateCustomTimeEnabled(); });
    updateCustomTimeEnabled();

    auto *timeDescription = new QLabel(
        tr("Each player receives the base time, plus the selected increment "
           "after every move."),
        gameGroup);
    timeDescription->setWordWrap(true);
    gameLayout->addRow(QString(), timeDescription);
    mainLayout->addWidget(gameGroup);

    auto *buttonBox = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    buttonBox->button(QDialogButtonBox::Ok)->setText(tr("Start"));
    buttonBox->button(QDialogButtonBox::Ok)->setDefault(true);
    connect(buttonBox, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttonBox, &QDialogButtonBox::rejected, this, &QDialog::reject);
    mainLayout->addWidget(buttonBox);

    eventEdit_->setFocus();
}

ComputerGameSettings ComputerGameDialog::settings() const {
    ComputerGameSettings result;
    result.event = eventEdit_->text();
    result.site = siteEdit_->text();
    result.date = dateEdit_->text();
    result.round = roundEdit_->text();
    result.playerName = playerNameEdit_->text();
    result.engineName = engineNameEdit_->text();
    result.useBuiltinEngine = isBuiltinSelected();
    result.builtinDifficulty = selectedDifficulty();

    const qint64 presetMilliseconds = timeControlCombo_->currentData().toLongLong();
    if (presetMilliseconds < 0) {
        result.timeLimitMilliseconds =
            static_cast<qint64>(customMinutesSpin_->value()) * 60000;
        result.incrementMilliseconds =
            static_cast<qint64>(customIncrementSpin_->value()) * 1000;
    } else {
        result.timeLimitMilliseconds = presetMilliseconds;
        result.incrementMilliseconds = incrementCombo_->currentData().toLongLong();
    }

    switch (colorCombo_->currentIndex()) {
    case 0:
        result.enginePlaysWhite = false;
        break;
    case 1:
        result.enginePlaysWhite = true;
        break;
    default:
        result.enginePlaysWhite = QRandomGenerator::global()->bounded(2) == 0;
        break;
    }

    return result;
}

QComboBox *ComputerGameDialog::opponentCombo() const {
    return opponentCombo_;
}

QComboBox *ComputerGameDialog::difficultyCombo() const {
    return difficultyCombo_;
}

QComboBox *ComputerGameDialog::timeControlCombo() const {
    return timeControlCombo_;
}

QComboBox *ComputerGameDialog::incrementCombo() const {
    return incrementCombo_;
}

QSpinBox *ComputerGameDialog::customMinutesSpin() const {
    return customMinutesSpin_;
}

QSpinBox *ComputerGameDialog::customIncrementSpin() const {
    return customIncrementSpin_;
}

bool ComputerGameDialog::isBuiltinSelected() const {
    return opponentCombo_ == nullptr || opponentCombo_->currentData().toBool();
}

ComputerGameSettings::BuiltinDifficulty
ComputerGameDialog::selectedDifficulty() const {
    if (difficultyCombo_ == nullptr) {
        return ComputerGameSettings::BuiltinDifficulty::Club;
    }
    return static_cast<ComputerGameSettings::BuiltinDifficulty>(
        difficultyCombo_->currentData().toInt());
}

void ComputerGameDialog::updateOpponentUi() {
    const bool builtin = isBuiltinSelected();
    difficultyCombo_->setEnabled(builtin);

    if (builtin) {
        if (externalEngineAvailable_) {
            engineLabel_->setText(
                tr("The game will use the built-in ChessGui engine "
                   "(no external UCI engine required)."));
        } else {
            engineLabel_->setText(
                tr("No external UCI engine is loaded: the game will use the "
                   "built-in ChessGui engine."));
        }
        if (!engineNameEdited_) {
            const QSignalBlocker blocker(engineNameEdit_);
            engineNameEdit_->setText(
                ComputerGameSettings::builtinEngineDisplayName(
                    selectedDifficulty()));
        }
    } else {
        const QString display = externalEngineName_.isEmpty()
                                    ? tr("UCI Engine")
                                    : externalEngineName_;
        engineLabel_->setText(
            tr("The game will use the currently loaded UCI engine: %1")
                .arg(display));
        if (!engineNameEdited_) {
            const QSignalBlocker blocker(engineNameEdit_);
            engineNameEdit_->setText(externalEngineName_);
        }
    }
}

void ComputerGameDialog::updateCustomTimeEnabled() {
    const bool custom = timeControlCombo_->currentData().toLongLong() < 0;
    customMinutesSpin_->setEnabled(custom);
    customIncrementSpin_->setEnabled(custom);
    incrementCombo_->setEnabled(!custom);
}
