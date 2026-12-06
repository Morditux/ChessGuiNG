// Dialog for configuring a new game against a UCI engine or the built-in engine.

#ifndef CHESSGUI_COMPUTERGAMEDIALOG_H
#define CHESSGUI_COMPUTERGAMEDIALOG_H

#include <QDialog>
#include <QString>
#include <QStringList>

#include "computergamesettings.h"

class QComboBox;
class QLabel;
class QLineEdit;
class QSpinBox;

class ComputerGameDialog : public QDialog {
    Q_OBJECT

public:
    explicit ComputerGameDialog(
        const QString &engineName,
        bool externalEngineAvailable = true,
        ComputerGameSettings::BuiltinDifficulty defaultDifficulty =
            ComputerGameSettings::BuiltinDifficulty::Club,
        QWidget *parent = nullptr);

    [[nodiscard]] ComputerGameSettings settings() const;

    [[nodiscard]] QComboBox *opponentCombo() const;
    [[nodiscard]] QComboBox *difficultyCombo() const;
    [[nodiscard]] QComboBox *timeControlCombo() const;
    [[nodiscard]] QComboBox *incrementCombo() const;
    [[nodiscard]] QSpinBox *customMinutesSpin() const;
    [[nodiscard]] QSpinBox *customIncrementSpin() const;

private:
    // Enables the difficulty selector only when the built-in opponent is
    // selected and keeps the default PGN engine name in sync.
    void updateOpponentUi();
    // Enables the free base time and increment fields only while the custom
    // time control is selected.
    void updateCustomTimeEnabled();
    [[nodiscard]] bool isBuiltinSelected() const;
    [[nodiscard]] ComputerGameSettings::BuiltinDifficulty selectedDifficulty() const;

    QString externalEngineName_;
    bool externalEngineAvailable_ = true;
    bool engineNameEdited_ = false;
    QLabel *engineLabel_ = nullptr;
    QComboBox *opponentCombo_ = nullptr;
    QComboBox *difficultyCombo_ = nullptr;
    QLineEdit *eventEdit_ = nullptr;
    QLineEdit *siteEdit_ = nullptr;
    QLineEdit *dateEdit_ = nullptr;
    QLineEdit *roundEdit_ = nullptr;
    QLineEdit *playerNameEdit_ = nullptr;
    QLineEdit *engineNameEdit_ = nullptr;
    QComboBox *colorCombo_ = nullptr;
    QComboBox *timeControlCombo_ = nullptr;
    QComboBox *incrementCombo_ = nullptr;
    QSpinBox *customMinutesSpin_ = nullptr;
    QSpinBox *customIncrementSpin_ = nullptr;
};

#endif // CHESSGUI_COMPUTERGAMEDIALOG_H
