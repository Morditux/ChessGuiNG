//
// Dialog for selecting and configuring ChessGui's built-in chess engine.
//

#ifndef CHESSGUI_BUILTINENGINEDIALOG_H
#define CHESSGUI_BUILTINENGINEDIALOG_H

#include <QDialog>
#include <QString>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;

class BuiltinEngineDialog : public QDialog {
    Q_OBJECT

public:
    explicit BuiltinEngineDialog(int threads, int hashMegabytes, bool useNnue,
                                 const QString &nnuePath,
                                 QWidget *parent = nullptr);

    [[nodiscard]] int threads() const;
    [[nodiscard]] int hashMegabytes() const;
    [[nodiscard]] bool useNnue() const;
    [[nodiscard]] QString nnuePath() const;

private slots:
    void browseForNnueFile();
    void updateNnueControls();
    void restoreDefaults();

private:
    QSpinBox *threadsSpin_ = nullptr;
    QSpinBox *hashSpin_ = nullptr;
    QCheckBox *useNnueCheck_ = nullptr;
    QLineEdit *nnuePathEdit_ = nullptr;
    QPushButton *browseNnueButton_ = nullptr;
    QLabel *statusLabel_ = nullptr;
};

#endif // CHESSGUI_BUILTINENGINEDIALOG_H
