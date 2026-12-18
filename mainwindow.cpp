//
// Created by mordicus on 23/08/2026.
//

#include "mainwindow.h"

#include "evalparamsdialog.h"
#include "analysisreportdialog.h"
#include "builtinengine.h"
#include "builtinenginedialog.h"
#include "chessboard.h"
#include "computergamedialog.h"
#include "computergamesettings.h"
#include "engineconfigurationdialog.h"
#include "engineoutputwidget.h"
#include "evaluationbar.h"
#include "evaluationgraph.h"
#include "gamecontroller.h"
#include "gatewayclient.h"
#include "movelistwidget.h"
#include "pendulumwidget.h"
#include "playerstrip.h"
#include "pgnfile.h"
#include "pgnselectdialog.h"
#include "positioneditordialog.h"
#include "promotiondialog.h"
#include "remoteenginedialog.h"
#include "uciengine.h"
#include "ucioptionsdialog.h"
#include "uciparser.h"
#include "visionworker.h"

#include <QAbstractButton>
#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QCheckBox>
#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QKeyEvent>
#include <QListWidget>
#include <QTimer>
#include <QMenu>
#include <QMenuBar>
#include <QMimeData>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPalette>
#include <QPixmap>
#include <QRegularExpression>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSplitter>
#include <QThread>
#include <QToolButton>
#include <QToolBar>
#include <QUrl>
#include <QVariant>
#include <QVBoxLayout>
#include <QWidgetAction>

namespace {
// A closed section must return all space except its header to the move list.
// Recompute the cap when system font/style metrics change.
class HistorySection : public QWidget {
public:
    explicit HistorySection(QWidget *parent) : QWidget(parent) {}

    void updateHeight(QToolButton *header, bool expanded) {
        header_ = header;
        expanded_ = expanded;
        setMaximumHeight(expanded_ ? QWIDGETSIZE_MAX : header_->sizeHint().height());
    }

protected:
    void changeEvent(QEvent *event) override {
        QWidget::changeEvent(event);
        if (header_ && (event->type() == QEvent::FontChange ||
                        event->type() == QEvent::StyleChange)) {
            updateHeight(header_, expanded_);
        }
    }

private:
    QToolButton *header_ = nullptr;
    bool expanded_ = false;
};

// A dropped file is a game when it has the PGN suffix.
bool isPgnPath(const QString &path) {
    return QFileInfo(path).suffix().compare(QLatin1String("pgn"),
                                            Qt::CaseInsensitive) == 0;
}
} // namespace

MainWindow::MainWindow(QWidget *parent, const QString &configFilePath)
    : QWidget(parent)
    , gameController_(new GameController(this))
    , config_(configFilePath)
    , networkManager_(new QNetworkAccessManager(this))
    , visionWorker_(new VisionWorker(findModelPath()))
    , visionThread_(new QThread(this)) {
    visionWorker_->moveToThread(visionThread_);
    connect(visionThread_, &QThread::finished, visionWorker_, &QObject::deleteLater);
    connect(visionWorker_, &VisionWorker::finished, this, &MainWindow::onVisionResult);
    visionThread_->start();

    setupUi();

    connect(whiteToPlayCheckBox_, &QCheckBox::toggled,
            this, &MainWindow::setWhiteToMove);
    connect(showComputerMoveCheckBox_, &QCheckBox::toggled,
            this, &MainWindow::setComputerMovePreviewEnabled);
    connect(showRecommendedMoveCheckBox_, &QCheckBox::toggled,
            this, &MainWindow::setRecommendedMovePreviewEnabled);
    connect(highlightLastMoveCheckBox_, &QCheckBox::toggled,
            this, &MainWindow::setLastMoveHighlightingEnabled);
    connect(highlightCheckCheckBox_, &QCheckBox::toggled,
            this, &MainWindow::setCheckHighlightingEnabled);
    connect(showComputerMoveAction_, &QAction::toggled,
            this, &MainWindow::setComputerMovePreviewEnabled);
    connect(showRecommendedMoveAction_, &QAction::toggled,
            this, &MainWindow::setRecommendedMovePreviewEnabled);
    connect(highlightLastMoveAction_, &QAction::toggled,
            this, &MainWindow::setLastMoveHighlightingEnabled);
    connect(highlightCheckAction_, &QAction::toggled,
            this, &MainWindow::setCheckHighlightingEnabled);
    connect(engineLineArrowsAction_, &QAction::toggled,
            this, &MainWindow::setEngineLineArrowsEnabled);

    connect(gameController_, &GameController::positionChanged, this, [this] {
        board_->setRules(gameController_->rules());
        board_->setUserArrows(gameController_->arrowsAtCursor());
        board_->setSquareAnnotations(gameController_->squaresAtCursor());
        board_->setAuditAnnotation(gameController_->auditAt(gameController_->moveCursor()));
        const QSignalBlocker blocker(whiteToPlayCheckBox_);
        whiteToPlayCheckBox_->setChecked(
            gameController_->rules().currentPlayer() == Rules::Color::White);
        moveListWidget_->setCurrentMove(gameController_->moveCursor());
        currentMoveLabel_->setText(moveListWidget_->currentMoveText());
        evaluationGraph_->setCurrentPly(gameController_->moveCursor());
        updateNavigationActions();
        refreshAuditUi();
        refreshPlayerStrips();
    });
    connect(gameController_, &GameController::annotationsChanged, this, [this] {
        board_->setUserArrows(gameController_->arrowsAtCursor());
        board_->setSquareAnnotations(gameController_->squaresAtCursor());
        board_->setAuditAnnotation(gameController_->auditAt(gameController_->moveCursor()));
    });
    connect(gameController_, &GameController::historyChanged, this, [this](const QString &text) {
        Q_UNUSED(text)
        pgnHeaderTextEdit_->setPlainText(gameController_->pgnHeaderText());
        moveListWidget_->setPgn(gameController_->pgnMoves(),
                                gameController_->moveCursor());
        QVector<AuditAnnotation> annotations = auditAnnotationsByPly();
        moveListWidget_->setAuditAnnotations(annotations);
        evaluationGraph_->setAuditAnnotations(annotations);
        evaluationGraph_->setCurrentPly(gameController_->moveCursor());
        currentMoveLabel_->setText(moveListWidget_->currentMoveText());
        refreshPlayerStrips();
        updateGameInformationSection();
        refreshVariations();
    });
    connect(gameController_, &GameController::evaluationCurveChanged, this, [this] {
        evaluationGraph_->setEvaluations(gameController_->evaluationCurve());
        // How much of it the background analysis has already scored, so the
        // graph can draw the rest as provisional.
        evaluationGraph_->setAnalysedCount(
            gameController_->evaluationCurveAnalysedCount());
    });
    connect(evaluationGraph_, &EvaluationGraph::plySelected, this, [this](int ply) {
        gameController_->goToMove(ply);
    });
    connect(moveListWidget_, &MoveListWidget::moveSelected, this, [this](int plyIndex) {
        gameController_->goToMove(plyIndex);
    });
    connect(gameController_, &GameController::evaluationChanged, this, [this](double value) {
        evaluationBar_->setValue(value);
    });
    connect(gameController_, &GameController::evaluationScoreChanged, this,
            [this](const QString &scoreText) {
                evaluationBar_->setScoreText(scoreText);
            });
    connect(gameController_, &GameController::evaluationBreakdownChanged, this,
            [this](const HeuristicEval::EvalBreakdown &breakdown) {
                evaluationBar_->setToolTip(evaluationBreakdownText(breakdown));
            });
    connect(gameController_, &GameController::evaluationCurveProgressChanged,
            this, [this](int completed, int total) {
                updateCurveProgress(completed, total);
            });
    connect(cancelCurveButton_, &QPushButton::clicked, this,
            [this] { gameController_->cancelEvaluationCurve(); });
    connect(gameController_, &GameController::statusMessage, this, [this](const QString &message) {
        setActivityMessage(message);
    });
    connect(gameController_, &GameController::auditStateChanged, this, [this](bool) {
        refreshAuditUi();
        updateNavigationActions();
    });
    connect(gameController_, &GameController::auditProgressChanged, this,
            [this](int completedPositions, int totalPositions) {
                if (analysisReportDialog_) {
                    analysisReportDialog_->setProgress(completedPositions,
                                                       totalPositions);
                }
            });
    connect(gameController_, &GameController::auditReportChanged, this, [this] {
        if (analysisReportDialog_) {
            analysisReportDialog_->setReport(gameController_->auditReport());
        }
    });
    connect(gameController_, &GameController::computerGameStateChanged, this, [this](bool active) {
        whitePendulum_->stop();
        blackPendulum_->stop();
        whiteToPlayCheckBox_->setEnabled(!active);
        if (active) {
            const ComputerGameSettings &settings =
                gameController_->currentComputerGameSettings();
            whitePendulum_->setRemainingMilliseconds(settings.timeLimitMilliseconds);
            blackPendulum_->setRemainingMilliseconds(settings.timeLimitMilliseconds);
            {
                const QSignalBlocker blocker(whiteToPlayCheckBox_);
                whiteToPlayCheckBox_->setChecked(true);
            }
            engineOutputWidget_->setControlButtonsEnabled(false, false, true);
        }
        updateNavigationActions();
    });
    connect(gameController_, &GameController::computerTurnBegan, this, [this] {
        PendulumWidget *computerClock =
            gameController_->computerColor() == Rules::Color::White
                ? whitePendulum_
                : blackPendulum_;
        PendulumWidget *humanClock =
            gameController_->computerColor() == Rules::Color::White
                ? blackPendulum_
                : whitePendulum_;
        humanClock->stop();
        computerClock->start();
    });
    connect(gameController_, &GameController::humanTurnBegan, this, [this] {
        PendulumWidget *computerClock =
            gameController_->computerColor() == Rules::Color::White
                ? whitePendulum_
                : blackPendulum_;
        PendulumWidget *humanClock =
            gameController_->computerColor() == Rules::Color::White
                ? blackPendulum_
                : whitePendulum_;
        computerClock->stop();
        humanClock->start();
    });
    connect(gameController_, &GameController::clockIncrementGranted, this,
            [this](Rules::Color color, qint64 milliseconds) {
                PendulumWidget *clock = color == Rules::Color::White
                                            ? whitePendulum_
                                            : blackPendulum_;
                clock->addMilliseconds(milliseconds);
            });
    connect(gameController_, &GameController::gameFinished, this, [this](const QString &, const QString &message) {
        setActivityMessage(message);
        updateNavigationActions();
    });
    connect(gameController_, &GameController::computerMovePreviewChanged, this, [this](const std::optional<Rules::Move> &move) {
        board_->setComputerMovePreview(move);
    });
    connect(gameController_, &GameController::recommendedMovePreviewChanged, this, [this](const std::optional<Rules::Move> &move) {
        board_->setRecommendedMovePreview(move);
    });

    if (!visionWorker_->isReady()) {
        setActivityMessage(visionWorker_->errorString());
    }

    updateEvaluation();

    loadConfiguration(configFilePath);
    refreshEngineStateUi();
    refreshPlayerStrips();
    refreshEvaluationGraph();
    updateGameInformationSection();

    connect(uciEngine(), &UciEngine::stateChanged,
            this, [this](UciEngine::State) {
                refreshEngineStateUi();
            });
    connect(gatewayClient(), &ChessGatewayClient::stateChanged,
            this, [this](ChessGatewayClient::State) {
                refreshEngineStateUi();
            });
    connect(builtinEngine(), &BuiltinEngine::stateChanged,
            this, [this](BuiltinEngine::State) {
                refreshEngineStateUi();
            });

    connect(engineOutputWidget_, &EngineOutputWidget::startClicked, this, &MainWindow::startEngineAnalysis);
    connect(engineOutputWidget_, &EngineOutputWidget::pauseClicked, this, &MainWindow::pauseEngineAnalysis);
    connect(engineOutputWidget_, &EngineOutputWidget::stopClicked, this, &MainWindow::stopEngineAnalysis);
    connect(engineOutputWidget_, &EngineOutputWidget::analysisSettingsChanged,
            this, &MainWindow::setAnalysisSettings);
    connect(engineOutputWidget_, &EngineOutputWidget::analysisLinesChanged,
            this, &MainWindow::refreshEngineLineArrows);
    connect(engineOutputWidget_, &EngineOutputWidget::lineHovered,
            board_, &ChessBoard::setHighlightedEngineLine);
    connect(engineOutputWidget_, &EngineOutputWidget::lineSelected, this,
            [this](int, const QString &pv) { playEngineLine(pv); });

    connect(uciEngine(), &UciEngine::engineLoaded, this, &MainWindow::onEngineLoaded);
    connect(gatewayClient(), &ChessGatewayClient::engineLoaded,
            this, &MainWindow::onEngineLoaded);
    connect(builtinEngine(), &BuiltinEngine::engineLoaded,
            this, &MainWindow::onEngineLoaded);
    connect(uciEngine(), &UciEngine::analysisUpdated, this, &MainWindow::onEngineAnalysisUpdated);
    connect(gatewayClient(), &ChessGatewayClient::analysisUpdated,
            this, &MainWindow::onEngineAnalysisUpdated);
    connect(builtinEngine(), &BuiltinEngine::analysisUpdated,
            this, &MainWindow::onEngineAnalysisUpdated);
    connect(uciEngine(), &UciEngine::rawLineReceived, engineOutputWidget_, &EngineOutputWidget::appendUciLog);
    connect(gatewayClient(), &ChessGatewayClient::rawLineReceived,
            engineOutputWidget_, &EngineOutputWidget::appendUciLog);
    connect(builtinEngine(), &BuiltinEngine::rawLineReceived,
            engineOutputWidget_, &EngineOutputWidget::appendUciLog);
    connect(uciEngine(), &UciEngine::rawLineSent, engineOutputWidget_, [this](const QString &line) {
        engineOutputWidget_->appendUciLog(tr(">> ") + line);
    });
    connect(gatewayClient(), &ChessGatewayClient::rawLineSent,
            engineOutputWidget_, [this](const QString &line) {
                engineOutputWidget_->appendUciLog(tr(">> ") + line);
            });
    connect(builtinEngine(), &BuiltinEngine::rawLineSent,
            engineOutputWidget_, [this](const QString &line) {
                engineOutputWidget_->appendUciLog(tr(">> ") + line);
            });
    connect(uciEngine(), &UciEngine::bestMoveReceived, engineOutputWidget_, &EngineOutputWidget::setBestMove);
    connect(gatewayClient(), &ChessGatewayClient::bestMoveReceived,
            engineOutputWidget_, &EngineOutputWidget::setBestMove);
    connect(builtinEngine(), &BuiltinEngine::bestMoveReceived,
            engineOutputWidget_, &EngineOutputWidget::setBestMove);
    connect(uciEngine(), &UciEngine::errorOccurred, this, &MainWindow::onEngineError);
    connect(gatewayClient(), &ChessGatewayClient::errorOccurred,
            this, &MainWindow::onEngineError);
    connect(builtinEngine(), &BuiltinEngine::errorOccurred,
            this, &MainWindow::onEngineError);
}

MainWindow::~MainWindow() {
    visionThread_->quit();
    visionThread_->wait();
    saveConfiguration();
}

EvaluationBar *MainWindow::evaluationBar() const {
    return evaluationBar_;
}

ChessBoard *MainWindow::chessBoard() const {
    return board_;
}

PendulumWidget *MainWindow::whitePendulum() const {
    return whitePendulum_;
}

PendulumWidget *MainWindow::blackPendulum() const {
    return blackPendulum_;
}

MoveListWidget *MainWindow::moveListWidget() const {
    return moveListWidget_;
}

QTextEdit *MainWindow::pgnHeaderTextEdit() const {
    return pgnHeaderTextEdit_;
}

QTextEdit *MainWindow::messageLogTextEdit() const {
    return messageLog_;
}

EngineOutputWidget *MainWindow::engineOutputWidget() const {
    return engineOutputWidget_;
}

UciEngine *MainWindow::uciEngine() const {
    return gameController_->engine();
}

ChessGatewayClient *MainWindow::gatewayClient() const {
    return gameController_->gatewayClient();
}

BuiltinEngine *MainWindow::builtinEngine() const {
    return gameController_->builtinEngine();
}

GameController *MainWindow::gameController() const {
    return gameController_;
}

QSplitter *MainWindow::mainSplitter() const {
    return mainSplitter_;
}

QSplitter *MainWindow::topSplitter() const {
    return topSplitter_;
}

QSplitter *MainWindow::rightSplitter() const {
    return rightSplitter_;
}

const AppConfig &MainWindow::config() const {
    return config_;
}

AppConfig &MainWindow::config() {
    return config_;
}

QString MainWindow::uciEnginePath() const {
    return uciEnginePath_;
}

QString MainWindow::initialFen() const {
    return gameController_->initialFen();
}

QCheckBox *MainWindow::whiteToPlayCheckBox() const {
    return whiteToPlayCheckBox_;
}

QCheckBox *MainWindow::showComputerMoveCheckBox() const {
    return showComputerMoveCheckBox_;
}

QCheckBox *MainWindow::showRecommendedMoveCheckBox() const {
    return showRecommendedMoveCheckBox_;
}

QCheckBox *MainWindow::highlightLastMoveCheckBox() const {
    return highlightLastMoveCheckBox_;
}

QCheckBox *MainWindow::highlightCheckCheckBox() const {
    return highlightCheckCheckBox_;
}

QToolButton *MainWindow::flipBoardButton() const {
    return flipBoardButton_;
}

QAction *MainWindow::flipBoardAction() const {
    return flipBoardAction_;
}

QAction *MainWindow::highlightLastMoveAction() const {
    return highlightLastMoveAction_;
}

QAction *MainWindow::highlightCheckAction() const {
    return highlightCheckAction_;
}

QListWidget *MainWindow::variationList() const {
    return variationList_;
}

QAction *MainWindow::engineLineArrowsAction() const {
    return engineLineArrowsAction_;
}

QAction *MainWindow::animateMovesAction() const {
    return animateMovesAction_;
}

QAction *MainWindow::editPositionAction() const {
    return editPositionAction_;
}

QAction *MainWindow::rotatePositionAction() const {
    return rotatePositionAction_;
}

QActionGroup *MainWindow::boardThemeGroup() const {
    return boardThemeGroup_;
}

QLabel *MainWindow::visionStatusLabel() const {
    return visionStatusLabel_;
}

QAction *MainWindow::clearAnnotationsAction() const {
    return clearAnnotationsAction_;
}

QAction *MainWindow::claimDrawAction() const {
    return claimDrawAction_;
}

QAction *MainWindow::takeBackAction() const {
    return takeBackAction_;
}

QAction *MainWindow::resignAction() const {
    return resignAction_;
}

QAction *MainWindow::offerDrawAction() const {
    return offerDrawAction_;
}

QAction *MainWindow::analyzeGameAction() const {
    return analyzeGameAction_;
}

QAction *MainWindow::analysisReportAction() const {
    return analysisReportAction_;
}

QAction *MainWindow::configureBuiltinEngineAction() const {
    return configureBuiltinEngineAction_;
}

QAction *MainWindow::firstMoveAction() const {
    return firstMoveAction_;
}

QAction *MainWindow::lastMoveAction() const {
    return lastMoveAction_;
}

QAction *MainWindow::copyFenAction() const {
    return copyFenAction_;
}

QAction *MainWindow::copyPgnAction() const {
    return copyPgnAction_;
}

QString MainWindow::loadedPgnContent() const {
    return loadedPgnContent_;
}

QStringList MainWindow::loadedPgnGames() const {
    return loadedPgnGames_;
}

int MainWindow::selectedPgnGameIndex() const {
    return selectedPgnGameIndex_;
}

bool MainWindow::loadEngine(const QString &enginePath) {
    if (enginePath.isEmpty()) {
        return false;
    }

    if (engineOutputWidget_) {
        engineOutputWidget_->clear();
    }

    // A local engine replaces any remote engine session.
    gameController_->stopEngine();

    if (gameController_->startEngine(enginePath)) {
        uciEnginePath_ = enginePath;
        if (engineOutputWidget_) {
            engineOutputWidget_->setEngineName(uciEngine()->engineName());
            engineOutputWidget_->setEngineStatus(tr("Initializing"));
        }
        // A local engine replaces any remote or built-in engine selection.
        gameController_->clearRemoteEngine();
        config_.setUseBuiltinEngine(false);
        config_.setUciEnginePath(enginePath);
        config_.setRemoteEngine(QString(), 9000, QString());
        config_.save();
        return true;
    }

    return false;
}

bool MainWindow::loadBuiltinEngine() {
    if (engineOutputWidget_) {
        engineOutputWidget_->clear();
    }

    // The built-in engine replaces any local or remote engine session.
    gameController_->stopEngine();
    gameController_->clearRemoteEngine();
    uciEnginePath_.clear();

    applyBuiltinEngineConfig();

    if (gameController_->startBuiltinEngine()) {
        if (engineOutputWidget_) {
            engineOutputWidget_->setEngineName(builtinEngine()->engineName());
            engineOutputWidget_->setEngineStatus(tr("Initializing"));
        }
        config_.setUseBuiltinEngine(true);
        config_.setUciEnginePath(QString());
        config_.setRemoteEngine(QString(), 9000, QString());
        config_.save();
        return true;
    }

    return false;
}

void MainWindow::loadConfiguration(const QString &configFilePath) {
    if (!configFilePath.isEmpty()) {
        config_.setFilePath(configFilePath);
    }

    if (!config_.exists()) {
        // Configuration file chessGui.conf does not exist: create it with default settings
        config_.ensureConfigFileExists();
    } else {
        config_.load();
    }

    if (!config_.windowGeometry().isEmpty()) {
        restoreGeometry(config_.windowGeometry());
    } else {
        if (config_.windowSize().isValid() && config_.windowSize().width() > 0 && config_.windowSize().height() > 0) {
            resize(config_.windowSize());
        }
        if (!config_.windowPos().isNull()) {
            move(config_.windowPos());
        }
    }

    if (engineOutputWidget_) {
        // Restore the details view first: its visibility emits a resize signal,
        // so splitter sizes are applied afterwards to preserve the user's layout.
        const auto page = config_.engineDetailsPage() ==
                                  AppConfig::EngineDetailsPage::UciLog
                              ? EngineOutputWidget::DetailsPage::UciLog
                              : EngineOutputWidget::DetailsPage::Variations;
        engineOutputWidget_->setDetailsPage(page);
        engineOutputWidget_->setDetailsVisible(config_.engineDetailsVisible());
        // The analysis limits are shared by the header controls and the
        // controller, so both are restored from the same stored values.
        engineOutputWidget_->setDepthLimit(config_.analysisDepth());
        engineOutputWidget_->setMultiPv(config_.analysisMultiPv());
        gameController_->setAnalysisSettings(config_.analysisDepth(),
                                             config_.analysisMultiPv());
        gameController_->setGameAuditDepth(config_.auditDepth());
    }

    if (mainSplitter_ && !config_.mainSplitterSizes().isEmpty()) {
        mainSplitter_->setSizes(config_.mainSplitterSizes());
    }
    if (topSplitter_ && !config_.topSplitterSizes().isEmpty()) {
        topSplitter_->setSizes(config_.topSplitterSizes());
    }
    // Apply visibility before geometry. Collapsed sections retain their headers.
    for (const int section : {0, 2}) {
        auto *button = section == 0 ? gameInformationButton_ : messageLogButton_;
        const bool expanded = section == 0 ? config_.gameInformationExpanded()
                                            : config_.messageLogExpanded();
        const QSignalBlocker blocker(button);
        button->setChecked(expanded);
        auto *content = section == 0 ? pgnHeaderTextEdit_ : messageLog_;
        content->setVisible(expanded);
        button->setArrowType(expanded ? Qt::DownArrow : Qt::RightArrow);
        static_cast<HistorySection *>(rightSplitter_->widget(section))->updateHeight(button, expanded);
        rightSplitter_->widget(section)->layout()->activate();
    }
    QList<int> historySizes = config_.rightSplitterSizes();
    if (historySizes.size() != 3) {
        historySizes = config_.rightSplitterExpandedSizes();
    }
    for (const int section : {0, 2}) {
        auto *button = section == 0 ? gameInformationButton_ : messageLogButton_;
        const int previousSize = historySizes.at(section);
        if (!button->isChecked()) {
            historySizes[section] = button->sizeHint().height();
        } else if (historySizes[section] <= button->sizeHint().height()) {
            historySizes[section] = config_.rightSplitterExpandedSizes().at(section);
        }
        historySizes[1] = qMax(1, historySizes.at(1) + previousSize - historySizes.at(section));
    }
    rightSplitter_->setSizes(historySizes);

    HeuristicEval::setParams(config_.evalParams());
    if (config_.evalParamsWereReset()) {
        setActivityMessage(tr("The evaluation weights were reset to the new "
                              "defaults of this version."));
    }
    HeuristicEval::setSearchThreads(config_.evalSearchThreads());
    gameController_->setEvaluationDepth(config_.evalDepth());
    // Apply the gauge preferences directly and sync the menu without letting
    // the toggled() signal write the configuration back while it is loading.
    evaluationBar_->setShowEvaluationText(config_.showEvaluationScore());
    evaluationBar_->setShowCenterLine(config_.showCentreLine());
    {
        const QSignalBlocker scoreBlocker(showEvaluationScoreAction_);
        const QSignalBlocker centreLineBlocker(showCentreLineAction_);
        showEvaluationScoreAction_->setChecked(config_.showEvaluationScore());
        showCentreLineAction_->setChecked(config_.showCentreLine());
    }

    setComputerMovePreviewEnabled(config_.computerMovePreviewEnabled());
    setRecommendedMovePreviewEnabled(config_.recommendedMovePreviewEnabled());
    setLastMoveHighlightingEnabled(config_.highlightLastMoveEnabled());
    setCheckHighlightingEnabled(config_.highlightCheckEnabled());
    setEngineLineArrowsEnabled(config_.engineLineArrowsEnabled());
    setMoveAnimationsEnabled(config_.animateMovesEnabled());
    {
        const ChessBoard::BoardTheme theme =
            ChessBoard::themeFromKey(config_.boardTheme());
        board_->setBoardTheme(theme);
        if (boardThemeGroup_ != nullptr) {
            const QSignalBlocker blocker(boardThemeGroup_);
            for (QAction *action : boardThemeGroup_->actions()) {
                if (action->data().toInt() == static_cast<int>(theme)) {
                    action->setChecked(true);
                    break;
                }
            }
        }
    }

    applyBuiltinEngineConfig();

    if (config_.useBuiltinEngine()) {
        loadBuiltinEngine();
    } else {
        gameController_->setRemoteEngine(config_.remoteEngineHost(),
                                         config_.remoteEnginePort(),
                                         config_.remoteEngineId(),
                                         config_.remoteEngineName(),
                                         config_.remoteEngineAccessKey());

        if (!config_.uciEnginePath().isEmpty() && QFile::exists(config_.uciEnginePath())) {
            loadEngine(config_.uciEnginePath());
        }
    }
}

void MainWindow::rememberExpandedHistorySizes() {
    auto expandedSizes = config_.rightSplitterExpandedSizes();
    const auto sizes = rightSplitter_->sizes();
    // Explicit visibility also works while the whole window is hidden.
    for (const int section : {0, 2}) {
        const auto *content = section == 0 ? pgnHeaderTextEdit_ : messageLog_;
        if (!content->isHidden() && sizes.at(section) > 0) {
            expandedSizes[section] = sizes.at(section);
        }
    }
    expandedSizes[1] = sizes.at(1);
    config_.setRightSplitterExpandedSizes(expandedSizes);
}

void MainWindow::setHistorySectionExpanded(int section, bool expanded, bool persist) {
    rememberExpandedHistorySizes();
    auto sizes = rightSplitter_->sizes();
    const int previousSize = sizes.at(section);
    auto *content = section == 0 ? pgnHeaderTextEdit_ : messageLog_;
    auto *button = section == 0 ? gameInformationButton_ : messageLogButton_;
    content->setVisible(expanded);
    button->setArrowType(expanded ? Qt::DownArrow : Qt::RightArrow);
    static_cast<HistorySection *>(rightSplitter_->widget(section))->updateHeight(button, expanded);
    rightSplitter_->widget(section)->layout()->activate();
    sizes[section] = expanded ? config_.rightSplitterExpandedSizes().at(section)
                              : button->sizeHint().height();
    sizes[1] = qMax(1, sizes.at(1) + previousSize - sizes.at(section));
    rightSplitter_->setSizes(sizes);

    if (!persist) {
        // The window changed the section on its own; the stored preference
        // must survive so it can be restored once there is content again.
        return;
    }

    config_.setGameInformationExpanded(gameInformationButton_->isChecked());
    config_.setMessageLogExpanded(messageLogButton_->isChecked());
}

void MainWindow::updateGameInformationSection() {
    if (gameInformationTouched_ || !gameInformationButton_ || !rightSplitter_) {
        return;
    }

    // An empty "Game information" box shows nothing while costing a quarter of
    // the window height: keep it collapsed until the PGN carries headers, then
    // restore the preference the user saved.
    const bool hasHeaders = !gameController_->pgnHeaderText().trimmed().isEmpty();
    const bool expanded = hasHeaders && config_.gameInformationExpanded();
    if (gameInformationButton_->isChecked() == expanded) {
        return;
    }

    const QSignalBlocker blocker(gameInformationButton_);
    gameInformationButton_->setChecked(expanded);
    setHistorySectionExpanded(0, expanded, false);
}

void MainWindow::saveConfiguration() {
    config_.setWindowPos(pos());
    config_.setWindowSize(size());
    config_.setWindowGeometry(saveGeometry());
    if (mainSplitter_) {
        config_.setMainSplitterSizes(mainSplitter_->sizes());
    }
    if (topSplitter_) {
        config_.setTopSplitterSizes(topSplitter_->sizes());
    }
    if (rightSplitter_) {
        rememberExpandedHistorySizes();
        config_.setGameInformationExpanded(gameInformationButton_->isChecked());
        config_.setMessageLogExpanded(messageLogButton_->isChecked());
        config_.setRightSplitterSizes(rightSplitter_->sizes());
    }
    config_.setUciEnginePath(uciEnginePath_);
    config_.setComputerMovePreviewEnabled(gameController_->isComputerMovePreviewEnabled());
    config_.setRecommendedMovePreviewEnabled(gameController_->isRecommendedMovePreviewEnabled());
    config_.setHighlightLastMoveEnabled(board_->lastMoveHighlightingEnabled());
    config_.setHighlightCheckEnabled(board_->checkHighlightingEnabled());
    config_.setAnimateMovesEnabled(board_->moveAnimationsEnabled());
    config_.setBoardTheme(ChessBoard::themeKey(board_->boardTheme()));
    if (engineOutputWidget_) {
        config_.setEngineDetailsPage(
            engineOutputWidget_->detailsPage() == EngineOutputWidget::DetailsPage::UciLog
                ? AppConfig::EngineDetailsPage::UciLog
                : AppConfig::EngineDetailsPage::Variations);
        config_.setEngineDetailsVisible(engineOutputWidget_->detailsVisible());
    }
    config_.save();
}

void MainWindow::closeEvent(QCloseEvent *event) {
    if (!confirmDiscardingUnsavedGame()) {
        event->ignore();
        return;
    }
    saveConfiguration();
    QWidget::closeEvent(event);
}

bool MainWindow::hasUnsavedGame() const {
    // An empty game has nothing to lose, and a game that still matches the
    // last saved or loaded PGN is already on disk.
    return !gameController_->pgnMoves().isEmpty() &&
           gameController_->pgnText() != persistedPgnText_;
}

bool MainWindow::confirmDiscardingUnsavedGame() {
    if (!hasUnsavedGame()) {
        return true;
    }

    const QMessageBox::StandardButton choice = QMessageBox::warning(
        this,
        tr("Unsaved game"),
        tr("The current game has not been saved yet."),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel,
        QMessageBox::Save);

    if (choice == QMessageBox::Save) {
        return savePgnFile();
    }
    return choice == QMessageBox::Discard;
}

void MainWindow::keyPressEvent(QKeyEvent *event) {
    if (event->key() == Qt::Key_Escape) {
        clearBoardAnnotations();
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_Home && !event->isAutoRepeat()) {
        goToStart();
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_End && !event->isAutoRepeat()) {
        goToEnd();
        event->accept();
        return;
    }
    if (event->matches(QKeySequence::Paste)) {
        pasteFromClipboard();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

bool MainWindow::isSupportedImagePath(const QString &path) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    return suffix == QLatin1String("png") ||
           suffix == QLatin1String("jpg") ||
           suffix == QLatin1String("jpeg") ||
           suffix == QLatin1String("bmp") ||
           suffix == QLatin1String("webp");
}

bool MainWindow::isRemoteImageUrl(const QUrl &url) {
    const QString scheme = url.scheme().toLower();
    return url.isValid() &&
           (scheme == QLatin1String("http") ||
            scheme == QLatin1String("https"));
}

bool MainWindow::hasImagePayload(const QMimeData *mime) {
    if (mime == nullptr) {
        return false;
    }

    if (mime->hasImage()) {
        return true;
    }

    static const char *imageFormats[] = {
        "image/png",
        "image/jpeg",
        "image/webp",
        "image/bmp"
    };

    for (const char *format : imageFormats) {
        if (mime->hasFormat(QLatin1String(format))) {
            return true;
        }
    }

    return false;
}

QImage MainWindow::imageFromMimeData(const QMimeData *mime) {
    if (mime == nullptr) {
        return {};
    }

    if (mime->hasImage()) {
        const QVariant payload = mime->imageData();
        if (payload.canConvert<QImage>()) {
            const QImage image = qvariant_cast<QImage>(payload);
            if (!image.isNull()) {
                return image;
            }
        }

        if (payload.canConvert<QPixmap>()) {
            const QImage image = qvariant_cast<QPixmap>(payload).toImage();
            if (!image.isNull()) {
                return image;
            }
        }
    }

    static const char *imageFormats[] = {
        "image/png",
        "image/jpeg",
        "image/webp",
        "image/bmp"
    };

    for (const char *format : imageFormats) {
        if (!mime->hasFormat(QLatin1String(format))) {
            continue;
        }

        QImage image;
        if (image.loadFromData(mime->data(QLatin1String(format)))) {
            return image;
        }
    }

    return {};
}

QUrl MainWindow::remoteImageUrlFromMimeData(const QMimeData *mime) {
    if (mime == nullptr) {
        return {};
    }

    if (mime->hasHtml()) {
        static const QRegularExpression imageSource(
            QStringLiteral("<img[^>]+src\\s*=\\s*['\\\"]([^'\\\"]+)"),
            QRegularExpression::CaseInsensitiveOption);
        const QRegularExpressionMatch match = imageSource.match(mime->html());
        if (match.hasMatch()) {
            const QUrl url = QUrl::fromUserInput(match.captured(1));
            if (isRemoteImageUrl(url)) {
                return url;
            }
        }
    }

    const QString text = mime->text().trimmed();
    if (!text.isEmpty()) {
        const QUrl url = QUrl::fromUserInput(text);
        if (isRemoteImageUrl(url)) {
            return url;
        }
    }

    return {};
}

QString MainWindow::findModelPath() {
    const QString relativePath = QStringLiteral("model/chess-tiles-v2.onnx");
    QStringList candidates;
    candidates << QCoreApplication::applicationDirPath() + QLatin1Char('/') + relativePath;
    candidates << QDir::currentPath() + QLatin1Char('/') + relativePath;

#ifdef CHESSGUI_SOURCE_MODEL_PATH
    candidates << QStringLiteral(CHESSGUI_SOURCE_MODEL_PATH);
#endif

    for (const QString &candidate : candidates) {
        if (QFileInfo::exists(candidate)) {
            return QFileInfo(candidate).absoluteFilePath();
        }
    }

    return candidates.constFirst();
}

bool MainWindow::hasSupportedImage(const QMimeData *mime) const {
    if (mime == nullptr) {
        return false;
    }

    if (hasImagePayload(mime)) {
        return true;
    }

    if (mime->hasUrls()) {
        for (const QUrl &url : mime->urls()) {
            if ((url.isLocalFile() && isSupportedImagePath(url.toLocalFile())) ||
                isRemoteImageUrl(url)) {
                return true;
            }
        }
    }

    return !remoteImageUrlFromMimeData(mime).isEmpty();
}

bool MainWindow::hasSupportedDrop(const QMimeData *mime) const {
    if (hasSupportedImage(mime)) {
        return true;
    }

    if (mime != nullptr && mime->hasUrls()) {
        for (const QUrl &url : mime->urls()) {
            if (url.isLocalFile() && isPgnPath(url.toLocalFile())) {
                return true;
            }
        }
    }

    return false;
}

bool MainWindow::handleMimeData(const QMimeData *mime) {
    if (mime == nullptr) {
        return false;
    }

    const QImage image = imageFromMimeData(mime);
    if (!image.isNull()) {
        processImage(image, tr("Imported image"));
        return true;
    }

    if (mime->hasUrls()) {
        for (const QUrl &url : mime->urls()) {
            if (url.isLocalFile()) {
                const QString localPath = url.toLocalFile();
                if (isSupportedImagePath(localPath)) {
                    loadImageFile(localPath);
                    return true;
                }

                // A dropped game replaces the current one exactly like the
                // "Load PGN..." action does.
                if (isPgnPath(localPath)) {
                    return loadPgnFile(localPath);
                }
                continue;
            }

            if (isRemoteImageUrl(url)) {
                loadRemoteImage(url);
                return true;
            }
        }
    }

    const QUrl remoteUrl = remoteImageUrlFromMimeData(mime);
    if (!remoteUrl.isEmpty()) {
        loadRemoteImage(remoteUrl);
        return true;
    }

    return false;
}

bool MainWindow::loadImageFile(const QString &filePath) {
    QString path = filePath;
    if (path.isEmpty()) {
        path = QFileDialog::getOpenFileName(
            this,
            tr("Load chessboard screenshot"),
            QString(),
            tr("Images (*.png *.jpg *.jpeg *.bmp *.webp)"));
    }

    if (path.isEmpty()) {
        return false;
    }

    const QImage image(path);
    if (image.isNull()) {
        setActivityMessage(
            tr("Could not load the image:\n%1").arg(path));
        return false;
    }

    processImage(image, QFileInfo(path).fileName());
    return true;
}

void MainWindow::loadRemoteImage(const QUrl &url) {
    if (!isRemoteImageUrl(url)) {
        return;
    }

    if (remoteImageReply_ != nullptr) {
        remoteImageReply_->abort();
        remoteImageReply_->deleteLater();
        remoteImageReply_ = nullptr;
    }

    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QStringLiteral("ChessGui/1.0"));

    setActivityMessage(tr("Downloading image…"));
    remoteImageReply_ = networkManager_->get(request);
    QNetworkReply *reply = remoteImageReply_;

    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        if (reply != remoteImageReply_) {
            reply->deleteLater();
            return;
        }

        remoteImageReply_ = nullptr;
        const QNetworkReply::NetworkError error = reply->error();
        const QString errorText = reply->errorString();
        const QByteArray payload = reply->readAll();
        const QUrl sourceUrl = reply->url();
        reply->deleteLater();

        if (error != QNetworkReply::NoError) {
            setActivityMessage(
                tr("Could not download image: %1").arg(errorText));
            return;
        }

        const QImage image = QImage::fromData(payload);
        if (image.isNull()) {
            setActivityMessage(
                tr("The remote resource is not a supported image."));
            return;
        }

        processImage(image, sourceUrl.toString());
    });
}

void MainWindow::processImage(const QImage &sourceImage,
                              const QString &displayName) {
    if (sourceImage.isNull()) {
        setActivityMessage(tr("The image is empty."));
        return;
    }

    if (!visionWorker_->isReady()) {
        setActivityMessage(visionWorker_->errorString());
        return;
    }

    if (gameController_->isEngineAnalyzing()) {
        gameController_->stopAnalysis();
        resumeAnalysisAfterVision_ = true;
    }

    setActivityMessage(
        tr("Analyzing %1…").arg(displayName));

    ++visionRequestId_;
    const QImage image = sourceImage.convertToFormat(QImage::Format_ARGB32);
    const quint64 requestId = visionRequestId_;
    QMetaObject::invokeMethod(visionWorker_, [this, image, requestId] {
        visionWorker_->processImage(image, requestId);
    });
}

void MainWindow::adjustEnginePanelSize() {
    // Only respond to section toggles once the window is laid out. Before the
    // window is shown the splitter sizes and the widget size hints are not
    // meaningful, and resizing here would discard the restored configuration.
    if (!isVisible() || !mainSplitter_ || !engineOutputWidget_) {
        return;
    }
    const QList<int> sizes = mainSplitter_->sizes();
    if (sizes.size() != 2) {
        return;
    }
    mainSplitter_->setSizes({sizes.first(), engineOutputWidget_->sizeHint().height()});
}

void MainWindow::syncEvaluationBarGeometry() {
    if (!board_ || !evaluationBar_ || !gaugeLayout_) {
        return;
    }

    // The board centres its squares inside a widget that also carries the rank
    // and file labels, so the gauge follows the painted squares rather than
    // the widget: otherwise it overhangs the board by the centring slack.
    const QRect squares = board_->paintedBoardRect();
    if (squares.isEmpty()) {
        return;
    }

    gaugeLayout_->setContentsMargins(
        0, squares.top(), 0, qMax(0, board_->height() - squares.bottom() - 1));
}

QString MainWindow::evaluationBreakdownText(
    const HeuristicEval::EvalBreakdown &breakdown) const {
    // The gauge only shows a number, so the tooltip breaks the heuristic score
    // down into the terms that produced it.
    const auto pawns = [](int centipawns) {
        return QStringLiteral("%1%2")
            .arg(centipawns >= 0 ? QStringLiteral("+") : QString())
            .arg(centipawns / 100.0, 0, 'f', 2);
    };
    QStringList lines;
    lines << tr("Material: %1").arg(pawns(breakdown.material));
    lines << tr("Piece placement: %1").arg(pawns(breakdown.placement));
    lines << tr("Pawn structure: %1").arg(pawns(breakdown.pawns));
    lines << tr("Space: %1").arg(pawns(breakdown.space));
    lines << tr("Mobility: %1").arg(pawns(breakdown.mobility));
    lines << tr("King safety: %1").arg(pawns(breakdown.kingSafety));
    lines << tr("Threats: %1").arg(pawns(breakdown.threats));
    lines << tr("Outposts: %1").arg(pawns(breakdown.outposts));
    lines << tr("Bad bishops: %1").arg(pawns(breakdown.badBishops));
    lines << tr("Connected rooks: %1").arg(pawns(breakdown.connectedRooks));
    lines << tr("Endgame mop-up: %1").arg(pawns(breakdown.mopUp));
    lines << tr("Tempo: %1").arg(pawns(breakdown.tempo));
    lines << tr("In check: %1").arg(pawns(breakdown.inCheck));
    if (breakdown.scaleFactor < 64) {
        lines << tr("Endgame reduced to %1%").arg(
            qRound(breakdown.scaleFactor * 100.0 / 64.0));
    }
    lines << tr("Total: %1").arg(pawns(breakdown.total));
    return lines.join(QChar('\n'));
}

void MainWindow::applyBoardOrientation() {
    if (!board_) {
        return;
    }

    // The strip shown above the board always belongs to the camp displayed on
    // that edge, so flipping the board swaps the two strips and their clocks.
    // Both strips span the full board width, which keeps their clocks aligned.
    if (boardPanelLayout_ && whiteStrip_ && blackStrip_) {
        QWidget *top = board_->boardFlipped() ? whiteStrip_ : blackStrip_;
        QWidget *bottom = board_->boardFlipped() ? blackStrip_ : whiteStrip_;

        boardPanelLayout_->removeWidget(top);
        boardPanelLayout_->removeWidget(bottom);
        boardPanelLayout_->insertWidget(0, top);
        boardPanelLayout_->addWidget(bottom);
    }

    // The gauge reads like the board next to it: its bottom section is the
    // camp displayed at the bottom of the board.
    if (evaluationBar_) {
        evaluationBar_->setFlipped(board_->boardFlipped());
    }
}

void MainWindow::refreshEvaluationGraph() {
    if (!evaluationGraph_) {
        return;
    }

    evaluationGraph_->setEvaluations(gameController_->evaluationCurve());
    evaluationGraph_->setAnalysedCount(
        gameController_->evaluationCurveAnalysedCount());
    evaluationGraph_->setCurrentPly(gameController_->moveCursor());
    evaluationGraph_->setAuditAnnotations(auditAnnotationsByPly());
}

void MainWindow::updateEvaluationGraphVisibility() {
    if (!evaluationGraph_ || !moveListWidget_ || !movesSection_) {
        return;
    }

    // The curve must never take room from the move list: on a short panel it
    // is hidden rather than leaving the list without a single visible move.
    const int needed = evaluationGraph_->sizeHint().height() +
                       moveListWidget_->fontMetrics().height() * 4;
    evaluationGraph_->setVisible(movesSection_->height() >= needed);
}

QVector<AuditAnnotation> MainWindow::auditAnnotationsByPly() const {
    QVector<AuditAnnotation> annotations;
    const int plies = gameController_->uciMoves().size();
    annotations.reserve(plies + 1);
    for (int ply = 0; ply <= plies; ++ply) {
        annotations.append(gameController_->auditAt(ply));
    }
    return annotations;
}

QString MainWindow::playerNameFor(Rules::Color color) const {
    const QString tag = color == Rules::Color::White ? QStringLiteral("White")
                                                     : QStringLiteral("Black");
    // An empty tag falls back to the colour of the strip.
    return PgnFile::tagValue(gameController_->pgnHeaderText(), tag);
}

void MainWindow::refreshPlayerStrips() {
    if (!whiteStrip_ || !blackStrip_) {
        return;
    }

    const Rules::Color toMove = gameController_->rules().currentPlayer();
    whiteStrip_->setActive(toMove == Rules::Color::White);
    blackStrip_->setActive(toMove == Rules::Color::Black);

    // Shown in whole pawns, so that a bishop for a knight does not read as a
    // fraction of a pawn. Only the leading side carries the value.
    const int balance =
        qRound(gameController_->materialBalance(Rules::Color::White) / 100.0);
    whiteStrip_->setMaterialDifference(balance);
    blackStrip_->setMaterialDifference(-balance);

    whiteStrip_->setPlayerName(playerNameFor(Rules::Color::White));
    blackStrip_->setPlayerName(playerNameFor(Rules::Color::Black));
}

void MainWindow::onVisionResult(const VisionResult &result) {
    if (result.requestId != visionRequestId_) {
        // A newer image was requested while this one was being processed.
        return;
    }

    if (!result.result.has_value()) {
        resumeAnalysisAfterVision_ = false;
        setActivityMessage(result.errorMessage);
        return;
    }

    const FenRecognizer::Result &recognized = *result.result;

    QStringList fenFields = recognized.fen.split(QChar(' '), Qt::SkipEmptyParts);
    if (fenFields.size() >= 2) {
        // The FEN side-to-move field is a protocol token, not a UI string.
        fenFields[1] = whiteToPlayCheckBox_->isChecked()
                           ? QStringLiteral("w")
                           : QStringLiteral("b");
    }
    const QString fen = fenFields.join(QChar(' '));

    if (!gameController_->loadFen(fen,
                                  tr("Position detected from image."))) {
        resumeAnalysisAfterVision_ = false;
        setActivityMessage(tr("The detected FEN is invalid."));
        return;
    }

    clearLoadedPgnSource();

    if (resumeAnalysisAfterVision_) {
        resumeAnalysisAfterVision_ = false;
        gameController_->startAnalysis();
    }

        const QString confidence =
            tr("mean confidence %1%, minimum %2%")
                .arg(recognized.meanConfidence * 100.0f, 0, 'f', 1)
                .arg(recognized.minConfidence * 100.0f, 0, 'f', 1);
        const QString warning = recognized.minConfidence < 0.70f
                                    ? tr(" — please verify (Ctrl+E to edit)")
                                    : QString();
        setActivityMessage(
            tr("Chessboard detected (%1), orientation %2, %3%4")
                .arg(result.snapped ? tr("aligned")
                                    : tr("raw"))
                .arg(recognized.orientation == FenRecognizer::Orientation::Flipped180
                         ? tr("flipped 180°")
                         : tr("auto"))
                .arg(confidence)
                .arg(warning));
}

bool MainWindow::eventFilter(QObject *watched, QEvent *event) {
    if (watched == board_ && event->type() == QEvent::Resize) {
        syncEvaluationBarGeometry();
    }

    if (watched == movesSection_ && event->type() == QEvent::Resize) {
        updateEvaluationGraphVisibility();
    }

    // The arrow keys belong to the game navigation, never to the focus chain: a
    // focused button consumes a Left or Right it receives by walking that chain
    // (QAbstractButton::keyPressEvent calls focusNextPrevChild), and at either end
    // of the game the matching navigation action is disabled, so no shortcut
    // claims the key. The focus used to drift from one button to the next until it
    // reached the analysis spin boxes, which then swallowed the arrows for good.
    // The key is only dropped when the navigation cannot use it, so an enabled
    // shortcut keeps handling it as before.
    if (event->type() == QEvent::KeyPress) {
        auto *button = qobject_cast<QAbstractButton *>(watched);
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        const QAction *navigation = keyEvent->key() == Qt::Key_Left      ? stepBackAction_
                                    : keyEvent->key() == Qt::Key_Right   ? stepForwardAction_
                                                                         : nullptr;
        // Qt answers the arrows of the numeric keypad with the same shortcut as
        // the plain ones, so both spellings have to be kept from the focus chain.
        const bool navigationKey = keyEvent->modifiers() == Qt::NoModifier ||
                                   keyEvent->modifiers() == Qt::KeypadModifier;
        if (button != nullptr && button->window() == this && navigation != nullptr &&
            !navigation->isEnabled() && navigationKey) {
            return true;
        }
    }

    if (watched == this &&
        (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove)) {
        auto *dragEvent = static_cast<QDropEvent *>(event);
        if (hasSupportedDrop(dragEvent->mimeData())) {
            dragEvent->acceptProposedAction();
        } else {
            dragEvent->ignore();
        }
        return true;
    }

    if (watched == this && event->type() == QEvent::Drop) {
        auto *dropEvent = static_cast<QDropEvent *>(event);
        if (!hasSupportedDrop(dropEvent->mimeData())) {
            dropEvent->ignore();
            return true;
        }

        dropEvent->acceptProposedAction();
        handleMimeData(dropEvent->mimeData());
        return true;
    }

    return QWidget::eventFilter(watched, event);
}

void MainWindow::updateEvaluation() {
    gameController_->updateEvaluation();
}

void MainWindow::loadPgn() {
    loadPgnFile();
}

bool MainWindow::loadPgnFile(const QString &filePath) {
    QString path = filePath;
    if (path.isEmpty()) {
        path = QFileDialog::getOpenFileName(
            this,
            tr("Load PGN File"),
            QString(),
            tr("PGN Files (*.pgn);;All Files (*)")
        );
    }

    if (path.isEmpty()) {
        return false;
    }

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        QMessageBox::warning(this, tr("Error"),
                             tr("Could not open file:\n%1").arg(path));
        return false;
    }

    const QString content = QString::fromUtf8(file.readAll());
    file.close();

    return loadPgnContent(content);
}

bool MainWindow::loadPgnContent(const QString &pgnContent, int selectedGameIndex) {
    const QVector<PgnFile::GameSegment> segments =
        PgnFile::splitGameSegments(pgnContent);
    QStringList games;
    for (const PgnFile::GameSegment &segment : segments) {
        games.append(segment.text);
    }

    QString game;
    int selectedIndex = -1;
    if (games.size() <= 1) {
        if (selectedGameIndex > 0) {
            return false;
        }
        game = games.isEmpty() ? pgnContent : games.first();
        selectedIndex = segments.isEmpty() ? -1 : 0;
    } else if (selectedGameIndex >= 0) {
        if (selectedGameIndex >= games.size()) {
            return false;
        }
        selectedIndex = selectedGameIndex;
        game = games.at(selectedIndex);
    } else {
        PgnSelectDialog dialog(games, this);
        if (dialog.exec() != QDialog::Accepted) {
            return false;
        }
        selectedIndex = dialog.selectedIndex();
        if (selectedIndex < 0 || selectedIndex >= games.size()) {
            return false;
        }
        game = games.at(selectedIndex);
    }

    if (!gameController_->loadPgn(game)) {
        QMessageBox::warning(this, tr("Error"),
                             tr("Failed to parse PGN content."));
        return false;
    }

    rememberLoadedPgnSource(pgnContent, segments, selectedIndex);
    persistedPgnText_ = gameController_->pgnText();
    return true;
}

void MainWindow::clearLoadedPgnSource() {
    loadedPgnContent_.clear();
    loadedPgnGames_.clear();
    loadedPgnGameSegments_.clear();
    selectedPgnGameIndex_ = -1;
}

void MainWindow::rememberLoadedPgnSource(
    const QString &content,
    const QVector<PgnFile::GameSegment> &segments,
    int selectedGameIndex) {
    loadedPgnContent_ = content;
    loadedPgnGames_.clear();
    loadedPgnGames_.reserve(segments.size());
    for (const PgnFile::GameSegment &segment : segments) {
        loadedPgnGames_.append(segment.text);
    }
    loadedPgnGameSegments_ = segments;
    selectedPgnGameIndex_ = selectedGameIndex >= 0 &&
                                    selectedGameIndex < segments.size()
                                ? selectedGameIndex
                                : -1;
}

void MainWindow::savePgn() {
    savePgnFile();
}

bool MainWindow::savePgnFile(const QString &filePath) {
    const QString currentGame = gameController_->pgnText();
    if (currentGame.trimmed().isEmpty()) {
        QMessageBox::information(this, tr("Save PGN"),
                                 tr("There is no game to save."));
        return false;
    }

    QString path = filePath;
    if (path.isEmpty()) {
        path = QFileDialog::getSaveFileName(
            this,
            tr("Save PGN File"),
            QString(),
            tr("PGN Files (*.pgn);;All Files (*)")
        );
    }

    if (path.isEmpty()) {
        return false;
    }

    if (!path.endsWith(QStringLiteral(".pgn"), Qt::CaseInsensitive)) {
        path += QStringLiteral(".pgn");
    }

    const bool replacingLoadedGame =
        loadedPgnGameSegments_.size() > 1 &&
        selectedPgnGameIndex_ >= 0 &&
        selectedPgnGameIndex_ < loadedPgnGameSegments_.size();
    QString pgnToSave = currentGame;
    if (replacingLoadedGame) {
        pgnToSave = PgnFile::replaceGame(loadedPgnContent_,
                                         loadedPgnGameSegments_,
                                         selectedPgnGameIndex_,
                                         currentGame);
    }

    QFile file(path);
    const QIODevice::OpenMode writeMode =
        replacingLoadedGame ? QIODevice::WriteOnly
                            : QIODevice::WriteOnly | QIODevice::Text;
    if (!file.open(writeMode)) {
        QMessageBox::warning(this, tr("Error"),
                             tr("Could not open file for writing:\n%1").arg(path));
        return false;
    }

    file.write(pgnToSave.toUtf8());
    file.close();

    if (!loadedPgnGameSegments_.isEmpty()) {
        const QVector<PgnFile::GameSegment> savedSegments =
            PgnFile::splitGameSegments(pgnToSave);
        if (savedSegments.size() == loadedPgnGameSegments_.size()) {
            rememberLoadedPgnSource(pgnToSave, savedSegments,
                                    selectedPgnGameIndex_);
        }
    }

    setActivityMessage(tr("Game saved to %1").arg(path));
    persistedPgnText_ = gameController_->pgnText();
    return true;
}

void MainWindow::copyFen() {
    const QString fen = gameController_->rules().toFen();
    QGuiApplication::clipboard()->setText(fen);
    setActivityMessage(tr("FEN copied to clipboard."));
}

void MainWindow::copyPgn() {
    const QString pgn = gameController_->pgnText();
    QGuiApplication::clipboard()->setText(pgn);
    setActivityMessage(tr("PGN copied to clipboard."));
}

bool MainWindow::pasteFen(const QString &fenText) {
    QString fen = fenText;
    if (fen.isEmpty()) {
        fen = QGuiApplication::clipboard()->text().trimmed();
    }

    if (fen.isEmpty()) {
        return false;
    }

    if (!gameController_->loadFen(fen, tr("Position loaded from FEN."))) {
        return false;
    }

    clearLoadedPgnSource();
    return true;
}

void MainWindow::pasteFromClipboard() {
    const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
    if (handleMimeData(mime)) {
        return;
    }

    const QString text = mime != nullptr ? mime->text().trimmed() : QString();
    if (!text.isEmpty() && pasteFen(text)) {
        setActivityMessage(tr("FEN pasted from clipboard."));
        return;
    }

    setActivityMessage(
        tr("The clipboard does not contain an image or a valid FEN."));
}

void MainWindow::setWhiteToMove(bool whiteToMove) {
    if (gameController_->isComputerGameActive() ||
        gameController_->isComputerGamePending()) {
        const QSignalBlocker blocker(whiteToPlayCheckBox_);
        whiteToPlayCheckBox_->setChecked(
            gameController_->rules().currentPlayer() == Rules::Color::White);
        return;
    }

    if ((whiteToMove && gameController_->rules().currentPlayer() == Rules::Color::Black) ||
        (!whiteToMove && gameController_->rules().currentPlayer() == Rules::Color::White)) {
        clearLoadedPgnSource();
    }
    gameController_->setSideToMove(whiteToMove);
}

void MainWindow::playAgainstComputer() {
    const bool externalAvailable =
        (!gameController_->isUsingBuiltinEngine() &&
         gameController_->isEngineConnected()) ||
        gameController_->hasRemoteEngine();
    const ComputerGameSettings::BuiltinDifficulty savedDifficulty =
        ComputerGameSettings::builtinDifficultyFromKey(
            config_.builtinDifficulty());

    ComputerGameDialog dialog(currentEngineName(), externalAvailable,
                              savedDifficulty, this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    const ComputerGameSettings settings = dialog.settings();
    if (settings.useBuiltinEngine) {
        config_.setBuiltinDifficulty(
            ComputerGameSettings::builtinDifficultyKey(
                settings.builtinDifficulty));
        config_.save();
    }

    whitePendulum_->stop();
    blackPendulum_->stop();
    clearLoadedPgnSource();
    gameController_->startComputerGame(settings);
}

void MainWindow::loadUciEngine() {
    const QString fileName = QFileDialog::getOpenFileName(
        this,
        tr("Select UCI Chess Engine"),
        QString(),
        tr("Executables (*)")
    );

    if (fileName.isEmpty()) {
        return;
    }

    loadEngine(fileName);
}

void MainWindow::configureEngine() {
    if (gameController_->isUsingBuiltinEngine()) {
        configureBuiltinEngine();
        return;
    }

    const QString currentPath = uciEnginePath_.isEmpty()
                                     ? config_.uciEnginePath()
                                     : uciEnginePath_;
    const QList<UciOption> availableOptions = uciEngine()
                                                  ? uciEngine()->options()
                                                  : QList<UciOption>();
    EngineConfigurationDialog dialog(
        currentPath,
        availableOptions,
        config_.uciEngineOptions(),
        this);

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    const QString newPath = dialog.enginePath();
    config_.setUciEnginePath(newPath);
    config_.setUciEngineOptions(dialog.optionValues());

    if (newPath.isEmpty()) {
        stopEngine();
        uciEnginePath_.clear();
        config_.setUseBuiltinEngine(false);
        if (!config_.save()) {
            QMessageBox::warning(this, tr("Engine configuration"),
                                 tr("Could not save the engine configuration."));
        }
        return;
    }

    // A local engine replaces any remote or built-in engine selection.
    gameController_->clearRemoteEngine();
    config_.setUseBuiltinEngine(false);
    config_.setRemoteEngine(QString(), 9000, QString());

    const bool sameLoadedEngine = uciEngine()->isConnected() &&
                                  newPath == uciEnginePath_;
    if (sameLoadedEngine) {
        applyConfiguredEngineOptions();
        if (!config_.save()) {
            QMessageBox::warning(this, tr("Engine configuration"),
                                 tr("Could not save the engine configuration."));
        }
        return;
    }

    if (!loadEngine(newPath)) {
        // Keep the selected path in the configuration so it can be corrected
        // from this dialog and retried later.
        uciEnginePath_ = newPath;
        config_.save();
        QMessageBox::warning(
            this,
            tr("Engine configuration"),
            tr("Could not start the selected UCI engine."));
    }
}

void MainWindow::configureRemoteEngine() {
    RemoteEngineDialog dialog(config_.remoteEngineHost(),
                              config_.remoteEnginePort(),
                              config_.remoteEngineId(),
                              config_.remoteEngineAccessKey(),
                              this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    const QString host = dialog.host();
    const quint16 port = dialog.port();
    const QString engineId = dialog.engineId();
    const QString accessKey = dialog.accessKey();
    if (host.isEmpty() || port == 0 || engineId.isEmpty()) {
        return;
    }

    stopEngine();
    uciEnginePath_.clear();
    gameController_->setRemoteEngine(host, port, engineId, dialog.engineName(),
                                     accessKey);

    // The remote engine replaces any local or built-in engine selection.
    config_.setUseBuiltinEngine(false);
    config_.setUciEnginePath(QString());
    config_.setRemoteEngine(host, port, engineId,
                            dialog.engineName(), dialog.engineVersion(),
                            accessKey);

    if (!config_.save()) {
        QMessageBox::warning(this, tr("Remote engine configuration"),
                             tr("Could not save the remote engine configuration."));
    }
}

void MainWindow::configureBuiltinEngine() {
    BuiltinEngineDialog dialog(config_.builtinThreads(),
                               config_.builtinHashMb(),
                               config_.builtinUseNnue(),
                               config_.builtinNnuePath(),
                               this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    config_.setBuiltinThreads(dialog.threads());
    config_.setBuiltinHashMb(dialog.hashMegabytes());
    config_.setBuiltinUseNnue(dialog.useNnue());
    config_.setBuiltinNnuePath(dialog.nnuePath());

    if (builtinEngine() != nullptr) {
        builtinEngine()->setThreads(config_.builtinThreads());
        builtinEngine()->setHashMegabytes(config_.builtinHashMb());
        builtinEngine()->setUseNnue(config_.builtinUseNnue());
        QString nnueError;
        if (!builtinEngine()->setNnuePath(config_.builtinNnuePath(), &nnueError)) {
            QMessageBox::warning(
                this,
                tr("Built-in engine"),
                nnueError.isEmpty()
                    ? tr("Could not load the selected NNUE network file.")
                    : nnueError);
        }
    }

    const bool alreadyActive = gameController_->isUsingBuiltinEngine() &&
                               builtinEngine() != nullptr &&
                               builtinEngine()->isConnected();
    if (alreadyActive) {
        if (engineOutputWidget_) {
            engineOutputWidget_->setEngineName(builtinEngine()->engineName());
        }
        config_.setUseBuiltinEngine(true);
        if (!config_.save()) {
            QMessageBox::warning(this, tr("Engine configuration"),
                                 tr("Could not save the engine configuration."));
        }
        if (gameController_->isEngineAnalyzing() &&
            !gameController_->isGameAuditActive() &&
            !gameController_->isComputerGameActive()) {
            gameController_->startAnalysis();
        }
        return;
    }

    loadBuiltinEngine();
}

void MainWindow::configureUciOptions() {
    if (builtinEngine() != nullptr && builtinEngine()->isConnected()) {
        const QList<UciOption> options = builtinEngine()->options();
        UciOptionsDialog dialog(builtinEngine()->engineName(), options,
                                builtinEngine()->currentOptionValues(), this);
        if (dialog.exec() != QDialog::Accepted) {
            return;
        }

        const QMap<QString, QString> values = dialog.optionValues();
        for (const UciOption &option : options) {
            if (option.type != UciOption::Type::Button && values.contains(option.name)) {
                builtinEngine()->setOption(option.name, values.value(option.name));
            }
        }
        bool ok = false;
        if (const int threads = values.value(QStringLiteral("Threads")).toInt(&ok); ok) {
            config_.setBuiltinThreads(threads);
        }
        if (const int hash = values.value(QStringLiteral("Hash")).toInt(&ok); ok) {
            config_.setBuiltinHashMb(hash);
        }
        if (values.contains(QStringLiteral("Use NNUE"))) {
            const QString useNnueStr = values.value(QStringLiteral("Use NNUE"));
            config_.setBuiltinUseNnue(
                useNnueStr.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0 ||
                useNnueStr == QStringLiteral("1"));
        }
        if (values.contains(QStringLiteral("EvalFile"))) {
            const QString evalFile = values.value(QStringLiteral("EvalFile")).trimmed();
            config_.setBuiltinNnuePath(
                evalFile.compare(QStringLiteral("<empty>"), Qt::CaseInsensitive) == 0
                    ? QString()
                    : evalFile);
        }
        if (engineOutputWidget_) {
            engineOutputWidget_->setEngineName(
                BuiltinEngine::displayNameForEvaluator(config_.builtinUseNnue()));
        }
        if (!config_.save()) {
            QMessageBox::warning(this, tr("Engine configuration"),
                                 tr("Could not save the engine configuration."));
        }
        if (gameController_->isEngineAnalyzing() &&
            !gameController_->isGameAuditActive() &&
            !gameController_->isComputerGameActive()) {
            gameController_->startAnalysis();
        }
        return;
    }

    QList<UciOption> options;
    QString engineName;
    if (uciEngine() != nullptr && uciEngine()->isConnected()) {
        options = uciEngine()->options();
        engineName = uciEngine()->engineName();
    } else if (gatewayClient() != nullptr && gatewayClient()->isConnected()) {
        options = gatewayClient()->options();
        engineName = gatewayClient()->engineName();
    } else if (gameController_->hasRemoteEngine()) {
        engineName = config_.remoteEngineName();
    }

    UciOptionsDialog dialog(engineName, options, config_.uciEngineOptions(), this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    config_.setUciEngineOptions(dialog.optionValues());
    if (!config_.save()) {
        QMessageBox::warning(this, tr("Engine configuration"),
                             tr("Could not save the engine configuration."));
    }
    applyConfiguredEngineOptions();
}

void MainWindow::toggleAnalysis() {
    gameController_->toggleAnalysis();
}

void MainWindow::toggleGameAudit() {
    if (gameController_->isGameAuditActive()) {
        gameController_->cancelGameAudit();
    } else if (!gameController_->startGameAudit()) {
        setActivityMessage(tr("Game analysis is unavailable. Load a completed game and connect an engine."));
    }
}

void MainWindow::showAnalysisReport() {
    if (analysisReportDialog_ == nullptr) {
        auto *dialog = new AnalysisReportDialog(this);
        connect(dialog, &AnalysisReportDialog::runRequested,
                this, &MainWindow::toggleGameAudit);
        connect(dialog, &AnalysisReportDialog::cancelRequested,
                this, &MainWindow::toggleGameAudit);
        connect(dialog, &AnalysisReportDialog::depthChanged,
                this, &MainWindow::setGameAuditDepth);
        connect(dialog, &AnalysisReportDialog::plyActivated, this, [this](int ply) {
            if (ply == gameController_->moveCursor()) {
                return;
            }
            if (!gameController_->goToMove(ply)) {
                setActivityMessage(
                    tr("That move cannot be shown while a game is in progress."));
            }
        });
        analysisReportDialog_ = dialog;
    }

    analysisReportDialog_->setDepth(gameController_->gameAuditDepth());
    analysisReportDialog_->setReport(gameController_->auditReport());
    refreshAuditUi();
    analysisReportDialog_->show();
    analysisReportDialog_->raise();
    analysisReportDialog_->activateWindow();
}

void MainWindow::setGameAuditDepth(int depth) {
    gameController_->setGameAuditDepth(depth);

    config_.setAuditDepth(gameController_->gameAuditDepth());
    config_.save();

    if (analysisReportDialog_) {
        analysisReportDialog_->setDepth(gameController_->gameAuditDepth());
    }
    refreshAuditUi();
}
void MainWindow::startEngineAnalysis() {
    gameController_->startAnalysis();
}

void MainWindow::pauseEngineAnalysis() {
    gameController_->stopAnalysis();
}

void MainWindow::stopEngineAnalysis() {
    if (gameController_->isComputerGameActive()) {
        return;
    }

    gameController_->stopAnalysis();
    if (engineOutputWidget_) {
        engineOutputWidget_->clearAnalysis();
    }
}

void MainWindow::newGame() {
    gameController_->newGame();
    clearLoadedPgnSource();
    persistedPgnText_.clear();
    if (engineOutputWidget_) {
        engineOutputWidget_->clearAnalysis();
    }
    board_->setBoardFlipped(false);
}

void MainWindow::stepBack() {
    gameController_->stepBack();
}

void MainWindow::stepForward() {
    gameController_->stepForward();
}

void MainWindow::goToStart() {
    gameController_->goToStart();
}

void MainWindow::goToEnd() {
    gameController_->goToEnd();
}

void MainWindow::claimDraw() {
    gameController_->claimDraw();
}

void MainWindow::takeBack() {
    gameController_->takeBack();
}

void MainWindow::resignGame() {
    gameController_->resign();
}

void MainWindow::offerDraw() {
    gameController_->offerDraw();
}

void MainWindow::setAnalysisSettings(int depth, int multiPv) {
    gameController_->setAnalysisSettings(depth, multiPv);

    config_.setAnalysisDepth(gameController_->analysisDepth());
    config_.setAnalysisMultiPv(gameController_->analysisMultiPv());
    config_.save();
}

void MainWindow::clearBoardAnnotations() {
    if (board_) {
        board_->clearUserAnnotations();
    }
}

void MainWindow::updateNavigationActions() {
    const bool canBack = gameController_->canStepBack();
    const bool canForward = gameController_->canStepForward();
    if (firstMoveAction_) {
        firstMoveAction_->setEnabled(canBack);
    }
    if (stepBackAction_) {
        stepBackAction_->setEnabled(canBack);
    }
    if (stepForwardAction_) {
        stepForwardAction_->setEnabled(canForward);
    }
    if (lastMoveAction_) {
        lastMoveAction_->setEnabled(canForward);
    }
    if (claimDrawAction_) {
        claimDrawAction_->setEnabled(gameController_->canClaimDraw());
    }
    if (takeBackAction_) {
        takeBackAction_->setEnabled(gameController_->canTakeBack());
    }
    if (resignAction_) {
        resignAction_->setEnabled(gameController_->canResign());
    }
    if (offerDrawAction_) {
        offerDrawAction_->setEnabled(gameController_->canOfferDraw());
    }
    if (editPositionAction_) {
        editPositionAction_->setEnabled(!gameController_->isComputerGameActive() &&
                                        !gameController_->isGameAuditActive());
    }
    if (rotatePositionAction_) {
        rotatePositionAction_->setEnabled(!gameController_->isComputerGameActive() &&
                                          !gameController_->isComputerGamePending() &&
                                          !gameController_->isGameAuditActive());
    }
}

void MainWindow::stopEngine() {
    gameController_->stopEngine();
    if (engineOutputWidget_) {
        engineOutputWidget_->setEngineName(tr("UCI Engine"));
        engineOutputWidget_->setEngineStatus(tr("Disconnected"));
    }
    board_->clearMovePreviews();
}

void MainWindow::setComputerMovePreviewEnabled(bool enabled) {
    if (showComputerMoveCheckBox_ != nullptr) {
        const QSignalBlocker blocker(showComputerMoveCheckBox_);
        showComputerMoveCheckBox_->setChecked(enabled);
    }
    if (showComputerMoveAction_ != nullptr) {
        const QSignalBlocker blocker(showComputerMoveAction_);
        showComputerMoveAction_->setChecked(enabled);
    }

    gameController_->setComputerMovePreviewEnabled(enabled);

    config_.setComputerMovePreviewEnabled(enabled);
    config_.save();
}

void MainWindow::setRecommendedMovePreviewEnabled(bool enabled) {
    if (showRecommendedMoveCheckBox_ != nullptr) {
        const QSignalBlocker blocker(showRecommendedMoveCheckBox_);
        showRecommendedMoveCheckBox_->setChecked(enabled);
    }
    if (showRecommendedMoveAction_ != nullptr) {
        const QSignalBlocker blocker(showRecommendedMoveAction_);
        showRecommendedMoveAction_->setChecked(enabled);
    }

    gameController_->setRecommendedMovePreviewEnabled(enabled);

    config_.setRecommendedMovePreviewEnabled(enabled);
    config_.save();
}

void MainWindow::setLastMoveHighlightingEnabled(bool enabled) {
    if (highlightLastMoveCheckBox_ != nullptr) {
        const QSignalBlocker blocker(highlightLastMoveCheckBox_);
        highlightLastMoveCheckBox_->setChecked(enabled);
    }
    if (highlightLastMoveAction_ != nullptr) {
        const QSignalBlocker blocker(highlightLastMoveAction_);
        highlightLastMoveAction_->setChecked(enabled);
    }

    board_->setLastMoveHighlightingEnabled(enabled);

    config_.setHighlightLastMoveEnabled(enabled);
    config_.save();
}

void MainWindow::setCheckHighlightingEnabled(bool enabled) {
    if (highlightCheckCheckBox_ != nullptr) {
        const QSignalBlocker blocker(highlightCheckCheckBox_);
        highlightCheckCheckBox_->setChecked(enabled);
    }
    if (highlightCheckAction_ != nullptr) {
        const QSignalBlocker blocker(highlightCheckAction_);
        highlightCheckAction_->setChecked(enabled);
    }

    board_->setCheckHighlightingEnabled(enabled);

    config_.setHighlightCheckEnabled(enabled);
    config_.save();
}

void MainWindow::setEngineLineArrowsEnabled(bool enabled) {
    if (engineLineArrowsAction_ != nullptr) {
        const QSignalBlocker blocker(engineLineArrowsAction_);
        engineLineArrowsAction_->setChecked(enabled);
    }

    config_.setEngineLineArrowsEnabled(enabled);
    config_.save();
    refreshEngineLineArrows();
}

void MainWindow::setMoveAnimationsEnabled(bool enabled) {
    if (animateMovesAction_ != nullptr) {
        const QSignalBlocker blocker(animateMovesAction_);
        animateMovesAction_->setChecked(enabled);
    }
    if (board_ != nullptr) {
        board_->setMoveAnimationsEnabled(enabled);
    }
    config_.setAnimateMovesEnabled(enabled);
    config_.save();
}

void MainWindow::editPosition() {
    if (gameController_->isComputerGameActive() ||
        gameController_->isGameAuditActive()) {
        return;
    }

    PositionEditorDialog dialog(
        gameController_->rules().toFen(),
        board_ != nullptr ? board_->boardTheme() : ChessBoard::BoardTheme::Classic,
        board_ != nullptr ? board_->boardFlipped() : false,
        this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    if (gameController_->loadFen(dialog.fen(), tr("Position edited."))) {
        clearLoadedPgnSource();
    }
}

void MainWindow::rotatePosition180() {
    if (gameController_->isComputerGameActive() ||
        gameController_->isComputerGamePending() ||
        gameController_->isGameAuditActive()) {
        return;
    }

    if (gameController_->rotatePosition180()) {
        clearLoadedPgnSource();
    }
}

void MainWindow::refreshVariations() {
    if (variationList_ == nullptr || variationsSection_ == nullptr) {
        return;
    }
    const auto variations = gameController_->variations();
    const QSignalBlocker blocker(variationList_);
    variationList_->clear();
    for (const auto &variation : variations) {
        const QString text = variation.mainLine
                                 ? tr("Main line: %1").arg(variation.text)
                                 : variation.text;
        auto *item = new QListWidgetItem(text, variationList_);
        item->setData(Qt::UserRole, variation.nodeId);
        item->setData(Qt::UserRole + 1, variation.mainLine);
        item->setToolTip(
            variation.mainLine
                ? tr("The main line of the game at ply %1").arg(variation.ply)
                : tr("Variation from ply %1").arg(variation.ply));
    }
    variationList_->setEnabled(gameController_->canEditVariations());
    variationsSection_->setVisible(variationList_->count() > 0);
}

void MainWindow::showVariationMenu(const QPoint &position) {
    QListWidgetItem *item = variationList_->itemAt(position);
    if (item == nullptr || !gameController_->canEditVariations()) {
        return;
    }
    const int nodeId = item->data(Qt::UserRole).toInt();
    const bool isMainLine = item->data(Qt::UserRole + 1).toBool();

    QMenu menu(this);
    QAction *display = menu.addAction(tr("Display this line"));
    QAction *promote = menu.addAction(tr("Make main line"));
    promote->setEnabled(!isMainLine);
    QAction *remove = menu.addAction(tr("Delete variation"));
    QAction *chosen = menu.exec(variationList_->viewport()->mapToGlobal(position));
    if (chosen == display) {
        gameController_->selectVariation(nodeId);
    } else if (chosen == promote) {
        gameController_->promoteVariation(nodeId);
    } else if (chosen == remove) {
        gameController_->deleteVariation(nodeId);
    }
}

void MainWindow::refreshEngineLineArrows() {
    if (board_ == nullptr || engineOutputWidget_ == nullptr) {
        return;
    }
    std::vector<ChessBoard::EngineLineArrow> arrows;
    if (engineLineArrowsAction_ != nullptr && engineLineArrowsAction_->isChecked()) {
        const QList<EngineAnalysisLine> lines = engineOutputWidget_->analysisLines();
        // A single line is already the recommended-move arrow.
        if (lines.size() >= 2) {
            constexpr double MateCp = 100000.0;
            const auto scoreOf = [](const EngineAnalysisLine &line) {
                if (line.mateIn.has_value()) {
                    return *line.mateIn > 0 ? MateCp - *line.mateIn : -MateCp - *line.mateIn;
                }
                return line.scoreCp.value_or(0.0);
            };
            const double bestScore = scoreOf(lines.first());
            for (const auto &line : lines) {
                const auto move = UciParser::parseMove(
                    line.pv.section(QChar(' '), 0, 0));
                if (!move.has_value() || !board_->rules().isValidMove(*move)) {
                    continue;
                }
                arrows.push_back({*move, line.multipv,
                                  std::max(0.0, bestScore - scoreOf(line))});
            }
        }
    }
    board_->setEngineLineArrows(arrows);
}

void MainWindow::playEngineLine(const QString &pv) {
    const auto move = UciParser::parseMove(pv.section(QChar(' '), 0, 0));
    if (!move.has_value() || !gameController_->rules().isValidMove(*move)) {
        return;
    }
    gameController_->requestMove(move->from, move->to, move->promotion);
}

void MainWindow::onEngineLoaded(const QString &name, const QString &author) {
    Q_UNUSED(author)
    engineOutputWidget_->setEngineName(name);
    engineOutputWidget_->setEngineStatus(tr("Ready"));
    applyConfiguredEngineOptions();
}

void MainWindow::updateCurveProgress(int completed, int total) {
    if (curveProgressBar_ == nullptr || cancelCurveButton_ == nullptr) {
        return;
    }
    const bool running = gameController_->isEvaluationCurveComputing() && total > 1;

    // The graph follows every step, including the final one that settles the
    // whole curve and hides the progress bar again.
    evaluationGraph_->setAnalysedCount(
        gameController_->evaluationCurveAnalysedCount());

    curveProgressBar_->setVisible(running);
    cancelCurveButton_->setVisible(running);
    if (!running) {
        return;
    }
    curveProgressBar_->setRange(0, total);
    curveProgressBar_->setValue(completed);
}

void MainWindow::configureEvaluationParams() {
    EvalParamsDialog dialog(HeuristicEval::params(),
                            HeuristicEval::searchThreads(),
                            gameController_->evaluationDepth(),
                            HeuristicEval::DefaultSearchDepth, this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    HeuristicEval::setParams(dialog.params());
    HeuristicEval::setSearchThreads(dialog.searchThreads());
    gameController_->setEvaluationDepth(dialog.evaluationDepth());
    gameController_->refreshEvaluation();

    config_.setEvalParams(HeuristicEval::params());
    config_.setEvalSearchThreads(dialog.searchThreads());
    config_.setEvalDepth(dialog.evaluationDepth());
    config_.save();
}

void MainWindow::setShowEvaluationScore(bool show) {
    evaluationBar_->setShowEvaluationText(show);
    config_.setShowEvaluationScore(show);
    config_.save();
}

void MainWindow::setShowCentreLine(bool show) {
    evaluationBar_->setShowCenterLine(show);
    config_.setShowCentreLine(show);
    config_.save();
}

void MainWindow::applyBuiltinEngineConfig() {
    if (builtinEngine() == nullptr) {
        return;
    }
    builtinEngine()->setThreads(config_.builtinThreads());
    builtinEngine()->setHashMegabytes(config_.builtinHashMb());
    builtinEngine()->setUseNnue(config_.builtinUseNnue());
    QString nnueError;
    if (!builtinEngine()->setNnuePath(config_.builtinNnuePath(), &nnueError) &&
        !nnueError.isEmpty()) {
        setActivityMessage(nnueError);
    }
}

void MainWindow::applyConfiguredEngineOptions() {
    if (builtinEngine() != nullptr && builtinEngine()->isConnected()) {
        return;
    }

    const QMap<QString, QString> configuredOptions = config_.uciEngineOptions();

    if (uciEngine() != nullptr && uciEngine()->isConnected()) {
        for (const UciOption &option : uciEngine()->options()) {
            if (option.type != UciOption::Type::Button && configuredOptions.contains(option.name)) {
                uciEngine()->setOption(option.name, configuredOptions.value(option.name));
            }
        }
        return;
    }

    if (gatewayClient() != nullptr && gatewayClient()->isConnected()) {
        for (const UciOption &option : gatewayClient()->options()) {
            if (option.type != UciOption::Type::Button && configuredOptions.contains(option.name)) {
                gatewayClient()->setOption(option.name, configuredOptions.value(option.name));
            }
        }
    }
}

void MainWindow::refreshEngineStateUi() {
    const UciEngine::State state = gameController_->engineState();
    const bool connected = gameController_->isEngineConnected();
    const bool analyzing = gameController_->isEngineAnalyzing();

    if (toggleAnalysisAction_) {
        // The game analysis owns the engine while it runs; its own controls
        // stop it.
        const bool analysisAvailable =
            (connected || gameController_->hasRemoteEngine()) &&
            !gameController_->isGameAuditActive();
        toggleAnalysisAction_->setEnabled(analysisAvailable);
        toggleAnalysisAction_->setText(analyzing
                                           ? tr("Stop Analysis")
                                           : tr("Start Analysis"));
    }
    if (stopEngineAction_) {
        stopEngineAction_->setEnabled(state != UciEngine::State::Disconnected);
    }
    if (uciOptionsAction_) {
        uciOptionsAction_->setEnabled(connected ||
                                      gameController_->hasRemoteEngine());
    }

    if (gameController_->isComputerGameActive()) {
        engineOutputWidget_->setControlButtonsEnabled(false, false, connected);
    } else {
        switch (state) {
            case UciEngine::State::Disconnected:
                engineOutputWidget_->setControlButtonsEnabled(
                    gameController_->hasRemoteEngine(), false, false);
                break;
            case UciEngine::State::Connecting:
            case UciEngine::State::Authenticating:
            case UciEngine::State::Connected:
            case UciEngine::State::Initializing:
                engineOutputWidget_->setControlButtonsEnabled(false, false, false);
                break;
            case UciEngine::State::Ready:
                engineOutputWidget_->setControlButtonsEnabled(true, false, true);
                break;
            case UciEngine::State::Analyzing:
                engineOutputWidget_->setControlButtonsEnabled(false, true, true);
                break;
            case UciEngine::State::Stopping:
                engineOutputWidget_->setControlButtonsEnabled(false, false, false);
                break;
        }
    }

    QString statusStr;
    switch (state) {
        case UciEngine::State::Disconnected:
            statusStr = tr("Disconnected");
            break;
        case UciEngine::State::Connecting:
        case UciEngine::State::Authenticating:
        case UciEngine::State::Connected:
        case UciEngine::State::Initializing:
            statusStr = tr("Initializing");
            break;
        case UciEngine::State::Ready:
            statusStr = tr("Ready");
            break;
        case UciEngine::State::Analyzing:
            statusStr = tr("Analyzing");
            break;
        case UciEngine::State::Stopping:
            statusStr = tr("Stopping");
            break;
    }
    engineOutputWidget_->setEngineStatus(statusStr);
    refreshAuditUi();
}

void MainWindow::refreshAuditUi() {
    if (!analyzeGameAction_) return;
    const bool active = gameController_->isGameAuditActive();
    analyzeGameAction_->setEnabled(active || gameController_->canStartGameAudit());
    analyzeGameAction_->setText(active ? tr("Cancel Game Analysis") : tr("Analyze Game"));
    const QString description = active
        ? tr("Cancel the running game analysis")
        : tr("Analyze the main line at depth %1 and mark inaccuracies, mistakes and blunders")
              .arg(gameController_->gameAuditDepth());
    analyzeGameAction_->setToolTip(description);
    analyzeGameAction_->setStatusTip(description);

    if (analysisReportDialog_) {
        analysisReportDialog_->setAnalysisRunning(active);
        analysisReportDialog_->setAnalysisAvailable(active ||
                                                    gameController_->canStartGameAudit());
    }
    if (editPositionAction_) {
        editPositionAction_->setEnabled(!gameController_->isComputerGameActive() && !active);
    }
    if (rotatePositionAction_) {
        rotatePositionAction_->setEnabled(!gameController_->isComputerGameActive() &&
                                          !gameController_->isComputerGamePending() &&
                                          !active);
    }
}

void MainWindow::setActivityMessage(const QString &message) {
    visionStatusLabel_->setText(message);
    visionStatusLabel_->setToolTip(message);
    visionStatusLabel_->setAccessibleDescription(message);
    if (messageLog_) {
        messageLog_->append(message);
    }
}

QString MainWindow::currentEngineName() const {
    if (gameController_->isEngineConnected()) {
        return gameController_->engineName();
    }
    if (gameController_->hasRemoteEngine()) {
        return config_.remoteEngineName();
    }
    return uciEngine()->engineName();
}

void MainWindow::onEngineAnalysisUpdated(const EngineAnalysisLine &line) {
    engineOutputWidget_->updateAnalysisLine(line);
}

void MainWindow::onEngineError(const QString &errorMessage) {
    engineOutputWidget_->setEngineStatus(tr("Error"));
    engineOutputWidget_->appendUciLog(tr("ERROR: ") + errorMessage);
    board_->clearMovePreviews();
}

void MainWindow::setupUi() {
    setMinimumWidth(800);
    setMinimumHeight(600);
    setAcceptDrops(true);
    // The filter is installed on the application and every branch below is
    // restricted to this window, so the events of the dialogs stay untouched.
    qApp->installEventFilter(this);

    auto *menubar = new QMenuBar(this);
    const auto configureToolAction = [](QAction *action, const QString &iconPath,
                                        const QString &description) {
        action->setIcon(QIcon(iconPath));
        action->setToolTip(description);
        action->setStatusTip(description);
    };

    // Menu File: creating, opening, saving and leaving a game.
    auto *menuFile = new QMenu(tr("File"), this);
    newGameAction_ = menuFile->addAction(tr("New game"));
    newGameAction_->setObjectName(QStringLiteral("newGameAction"));
    configureToolAction(newGameAction_, QStringLiteral(":/icons/toolbar-new-game.svg"),
                        tr("Start a new game from the initial position"));
    newGameAction_->setShortcut(QKeySequence::New); // Ctrl+N
    newGameAction_->setShortcutContext(Qt::WindowShortcut);
    addAction(newGameAction_);
    connect(newGameAction_, &QAction::triggered, this, &MainWindow::newGame);
    menuFile->addSeparator();

    loadPgnAction_ = menuFile->addAction(tr("Load PGN..."));
    configureToolAction(loadPgnAction_, QStringLiteral(":/icons/toolbar-load-pgn.svg"),
                        tr("Load a PGN game"));
    loadPgnAction_->setShortcut(QKeySequence::Open); // Ctrl+O
    loadPgnAction_->setShortcutContext(Qt::WindowShortcut);
    addAction(loadPgnAction_);
    connect(loadPgnAction_, &QAction::triggered, this, &MainWindow::loadPgn);

    QAction *loadImageAction = menuFile->addAction(tr("Load screenshot..."));
    loadImageAction->setObjectName(QStringLiteral("loadScreenshotAction"));
    configureToolAction(loadImageAction,
                        QStringLiteral(":/icons/toolbar-load-screenshot.svg"),
                        tr("Load a chessboard screenshot"));
    loadImageAction->setShortcut(QKeySequence(tr("Ctrl+Shift+I")));
    loadImageAction->setShortcutContext(Qt::WindowShortcut);
    addAction(loadImageAction);
    connect(loadImageAction, &QAction::triggered, this, [this] {
        loadImageFile();
    });

    savePgnAction_ = menuFile->addAction(tr("Save PGN..."));
    configureToolAction(savePgnAction_, QStringLiteral(":/icons/toolbar-save-pgn.svg"),
                        tr("Save the current game to a PGN file"));
    savePgnAction_->setShortcut(QKeySequence::Save); // Ctrl+S
    savePgnAction_->setShortcutContext(Qt::WindowShortcut);
    addAction(savePgnAction_);
    connect(savePgnAction_, &QAction::triggered, this, &MainWindow::savePgn);
    menuFile->addSeparator();

    QAction *quitAction = menuFile->addAction(tr("Quit"));
    quitAction->setObjectName(QStringLiteral("quitAction"));
    configureToolAction(quitAction, QStringLiteral(":/icons/toolbar-quit.svg"),
                        tr("Quit ChessGui"));
    quitAction->setShortcut(QKeySequence::Quit); // Ctrl+Q
    quitAction->setShortcutContext(Qt::WindowShortcut);
    // Closing goes through the window so that an unsaved game is not lost.
    connect(quitAction, &QAction::triggered, this, &MainWindow::close);
    menubar->addMenu(menuFile);

    // Menu Games: the actions that drive a game in progress. Navigation,
    // board, clipboard and file actions have their own menus so that this one
    // stays short.
    auto *menuGames = new QMenu(tr("Games"), this);
    playAgainstComputerAction_ = menuGames->addAction(
        tr("Play against computer"));
    configureToolAction(playAgainstComputerAction_,
                        QStringLiteral(":/icons/toolbar-play-computer.svg"),
                        tr("Start a game against the computer"));
    playAgainstComputerAction_->setShortcut(QKeySequence(tr("Ctrl+Shift+N")));
    playAgainstComputerAction_->setShortcutContext(Qt::WindowShortcut);
    addAction(playAgainstComputerAction_);
    connect(playAgainstComputerAction_, &QAction::triggered,
            this, &MainWindow::playAgainstComputer);
    menuGames->addSeparator();

    takeBackAction_ = menuGames->addAction(tr("Take back move"));
    takeBackAction_->setObjectName(QStringLiteral("takeBackAction"));
    configureToolAction(takeBackAction_, QStringLiteral(":/icons/toolbar-take-back.svg"),
                        tr("Take back the last move and play a different one"));
    takeBackAction_->setShortcut(QKeySequence::Undo); // Ctrl+Z
    takeBackAction_->setShortcutContext(Qt::WindowShortcut);
    takeBackAction_->setEnabled(false);
    addAction(takeBackAction_);
    connect(takeBackAction_, &QAction::triggered, this, &MainWindow::takeBack);
    menuGames->addSeparator();

    resignAction_ = menuGames->addAction(tr("Resign"));
    resignAction_->setObjectName(QStringLiteral("resignAction"));
    resignAction_->setShortcut(QKeySequence(tr("Ctrl+R")));
    resignAction_->setShortcutContext(Qt::WindowShortcut);
    resignAction_->setToolTip(tr("Resign the game against the computer"));
    resignAction_->setStatusTip(resignAction_->toolTip());
    resignAction_->setEnabled(false);
    addAction(resignAction_);
    connect(resignAction_, &QAction::triggered, this, &MainWindow::resignGame);

    offerDrawAction_ = menuGames->addAction(tr("Offer draw"));
    offerDrawAction_->setObjectName(QStringLiteral("offerDrawAction"));
    offerDrawAction_->setShortcut(QKeySequence(tr("Ctrl+Shift+R")));
    offerDrawAction_->setShortcutContext(Qt::WindowShortcut);
    offerDrawAction_->setToolTip(
        tr("Offer a draw: the engine decides, or the two players agree"));
    offerDrawAction_->setStatusTip(offerDrawAction_->toolTip());
    offerDrawAction_->setEnabled(false);
    addAction(offerDrawAction_);
    connect(offerDrawAction_, &QAction::triggered, this, &MainWindow::offerDraw);

    claimDrawAction_ = menuGames->addAction(tr("Declare draw"));
    claimDrawAction_->setObjectName(QStringLiteral("claimDrawAction"));
    claimDrawAction_->setShortcut(QKeySequence(tr("Ctrl+D")));
    claimDrawAction_->setShortcutContext(Qt::WindowShortcut);
    claimDrawAction_->setToolTip(
        tr("Claim a draw by threefold repetition or the fifty-move rule"));
    claimDrawAction_->setStatusTip(claimDrawAction_->toolTip());
    claimDrawAction_->setEnabled(false);
    addAction(claimDrawAction_);
    connect(claimDrawAction_, &QAction::triggered, this, &MainWindow::claimDraw);

    menubar->addMenu(menuGames);

    // Menu Navigation: moving through the recorded moves.
    auto *menuNavigation = new QMenu(tr("Navigation"), this);
    firstMoveAction_ = menuNavigation->addAction(tr("Go to start"));
    firstMoveAction_->setObjectName(QStringLiteral("firstMoveAction"));
    configureToolAction(firstMoveAction_, QStringLiteral(":/icons/toolbar-first-move.svg"),
                        tr("Go to the beginning of the game"));
    firstMoveAction_->setShortcut(QKeySequence(Qt::Key_Home));
    firstMoveAction_->setShortcutContext(Qt::WindowShortcut);
    firstMoveAction_->setEnabled(false);
    addAction(firstMoveAction_);
    connect(firstMoveAction_, &QAction::triggered, this, &MainWindow::goToStart);

    stepBackAction_ = menuNavigation->addAction(tr("Step back"));
    stepBackAction_->setObjectName(QStringLiteral("stepBackAction"));
    configureToolAction(stepBackAction_, QStringLiteral(":/icons/toolbar-step-back.svg"),
                        tr("Go back one move in the game"));
    stepBackAction_->setShortcut(QKeySequence(Qt::Key_Left));
    stepBackAction_->setShortcutContext(Qt::WindowShortcut);
    stepBackAction_->setEnabled(false);
    addAction(stepBackAction_);
    connect(stepBackAction_, &QAction::triggered, this, &MainWindow::stepBack);

    stepForwardAction_ = menuNavigation->addAction(tr("Step forward"));
    stepForwardAction_->setObjectName(QStringLiteral("stepForwardAction"));
    configureToolAction(stepForwardAction_, QStringLiteral(":/icons/toolbar-step-forward.svg"),
                        tr("Go forward one move in the game"));
    stepForwardAction_->setShortcut(QKeySequence(Qt::Key_Right));
    stepForwardAction_->setShortcutContext(Qt::WindowShortcut);
    stepForwardAction_->setEnabled(false);
    addAction(stepForwardAction_);
    connect(stepForwardAction_, &QAction::triggered, this, &MainWindow::stepForward);

    lastMoveAction_ = menuNavigation->addAction(tr("Go to end"));
    lastMoveAction_->setObjectName(QStringLiteral("lastMoveAction"));
    configureToolAction(lastMoveAction_, QStringLiteral(":/icons/toolbar-last-move.svg"),
                        tr("Go to the end of the game"));
    lastMoveAction_->setShortcut(QKeySequence(Qt::Key_End));
    lastMoveAction_->setShortcutContext(Qt::WindowShortcut);
    lastMoveAction_->setEnabled(false);
    addAction(lastMoveAction_);
    connect(lastMoveAction_, &QAction::triggered, this, &MainWindow::goToEnd);
    menubar->addMenu(menuNavigation);

    // Menu Board: orientation, annotations and move previews.
    auto *menuBoard = new QMenu(tr("Board"), this);
    flipBoardAction_ = menuBoard->addAction(tr("Flip board"));
    flipBoardAction_->setObjectName(QStringLiteral("flipBoardAction"));
    configureToolAction(flipBoardAction_, QStringLiteral(":/icons/flip-board.svg"),
                        tr("Flip the board orientation"));
    flipBoardAction_->setCheckable(true);
    flipBoardAction_->setShortcut(QKeySequence(tr("Ctrl+F")));
    flipBoardAction_->setShortcutContext(Qt::WindowShortcut);
    addAction(flipBoardAction_);
    connect(flipBoardAction_, &QAction::toggled, this, [this](bool flipped) {
        if (board_ != nullptr) {
            board_->setBoardFlipped(flipped);
        }
    });

    clearAnnotationsAction_ = menuBoard->addAction(tr("Clear board annotations"));
    clearAnnotationsAction_->setObjectName(QStringLiteral("clearAnnotationsAction"));
    clearAnnotationsAction_->setShortcut(QKeySequence(Qt::Key_Escape));
    clearAnnotationsAction_->setShortcutContext(Qt::WindowShortcut);
    clearAnnotationsAction_->setToolTip(
        tr("Clear all user-drawn arrows and square highlights "
           "(Right-click/drag: green, Shift: red, Alt/Ctrl: blue, Shift+Alt/Ctrl: orange)"));
    clearAnnotationsAction_->setStatusTip(clearAnnotationsAction_->toolTip());
    addAction(clearAnnotationsAction_);
    connect(clearAnnotationsAction_, &QAction::triggered,
            this, &MainWindow::clearBoardAnnotations);

    editPositionAction_ = menuBoard->addAction(tr("Edit position..."));
    editPositionAction_->setObjectName(QStringLiteral("editPositionAction"));
    editPositionAction_->setShortcut(QKeySequence(tr("Ctrl+E")));
    editPositionAction_->setShortcutContext(Qt::WindowShortcut);
    editPositionAction_->setToolTip(
        tr("Open the interactive board editor to modify pieces, side to move or FEN"));
    editPositionAction_->setStatusTip(editPositionAction_->toolTip());
    addAction(editPositionAction_);
    connect(editPositionAction_, &QAction::triggered,
            this, &MainWindow::editPosition);

    rotatePositionAction_ = menuBoard->addAction(tr("Rotate position 180°"));
    rotatePositionAction_->setObjectName(QStringLiteral("rotatePositionAction"));
    rotatePositionAction_->setShortcut(QKeySequence(tr("Ctrl+Shift+E")));
    rotatePositionAction_->setShortcutContext(Qt::WindowShortcut);
    rotatePositionAction_->setToolTip(
        tr("Rotate the board position 180° (swaps ranks 1–8 and files a–h)"));
    rotatePositionAction_->setStatusTip(rotatePositionAction_->toolTip());
    addAction(rotatePositionAction_);
    connect(rotatePositionAction_, &QAction::triggered,
            this, &MainWindow::rotatePosition180);
    menuBoard->addSeparator();

    showComputerMoveAction_ = menuBoard->addAction(
        tr("Show computer's planned move"));
    showComputerMoveAction_->setObjectName(QStringLiteral("showComputerMoveAction"));
    showComputerMoveAction_->setCheckable(true);
    showComputerMoveAction_->setShortcut(QKeySequence(tr("Ctrl+Shift+M")));
    showComputerMoveAction_->setShortcutContext(Qt::WindowShortcut);
    showComputerMoveAction_->setToolTip(
        tr("Draw the computer's next planned move as a dashed arrow"));
    showComputerMoveAction_->setStatusTip(showComputerMoveAction_->toolTip());
    addAction(showComputerMoveAction_);

    showRecommendedMoveAction_ = menuBoard->addAction(
        tr("Show recommended move"));
    showRecommendedMoveAction_->setObjectName(QStringLiteral("showRecommendedMoveAction"));
    showRecommendedMoveAction_->setCheckable(true);
    showRecommendedMoveAction_->setShortcut(QKeySequence(tr("Ctrl+M")));
    showRecommendedMoveAction_->setShortcutContext(Qt::WindowShortcut);
    showRecommendedMoveAction_->setToolTip(
        tr("Draw the engine's recommended move as a solid arrow"));
    showRecommendedMoveAction_->setStatusTip(showRecommendedMoveAction_->toolTip());
    addAction(showRecommendedMoveAction_);

    highlightLastMoveAction_ = menuBoard->addAction(tr("Highlight last move"));
    highlightLastMoveAction_->setObjectName(QStringLiteral("highlightLastMoveAction"));
    highlightLastMoveAction_->setCheckable(true);
    highlightLastMoveAction_->setChecked(true);
    highlightLastMoveAction_->setShortcut(QKeySequence(tr("Ctrl+Shift+H")));
    highlightLastMoveAction_->setShortcutContext(Qt::WindowShortcut);
    highlightLastMoveAction_->setToolTip(
        tr("Highlight the squares of the last played move"));
    highlightLastMoveAction_->setStatusTip(highlightLastMoveAction_->toolTip());
    addAction(highlightLastMoveAction_);

    highlightCheckAction_ = menuBoard->addAction(tr("Highlight king in check"));
    highlightCheckAction_->setObjectName(QStringLiteral("highlightCheckAction"));
    highlightCheckAction_->setCheckable(true);
    highlightCheckAction_->setChecked(true);
    highlightCheckAction_->setShortcut(QKeySequence(tr("Ctrl+Shift+K")));
    highlightCheckAction_->setShortcutContext(Qt::WindowShortcut);
    highlightCheckAction_->setToolTip(
        tr("Highlight the king's square when that side is in check"));
    highlightCheckAction_->setStatusTip(highlightCheckAction_->toolTip());
    addAction(highlightCheckAction_);

    engineLineArrowsAction_ = menuBoard->addAction(tr("Show engine variations"));
    engineLineArrowsAction_->setObjectName(QStringLiteral("engineLineArrowsAction"));
    engineLineArrowsAction_->setCheckable(true);
    engineLineArrowsAction_->setChecked(true);
    engineLineArrowsAction_->setShortcut(QKeySequence(tr("Ctrl+Shift+L")));
    engineLineArrowsAction_->setShortcutContext(Qt::WindowShortcut);
    engineLineArrowsAction_->setToolTip(
        tr("Draw every engine variation (MultiPV) as an arrow: blue for the best line, "
           "green, amber or red according to how far the others are behind"));
    engineLineArrowsAction_->setStatusTip(engineLineArrowsAction_->toolTip());
    addAction(engineLineArrowsAction_);

    animateMovesAction_ = menuBoard->addAction(tr("Animate moves"));
    animateMovesAction_->setObjectName(QStringLiteral("animateMovesAction"));
    animateMovesAction_->setCheckable(true);
    animateMovesAction_->setChecked(true);
    animateMovesAction_->setToolTip(
        tr("Animate piece movement across the board"));
    animateMovesAction_->setStatusTip(animateMovesAction_->toolTip());
    connect(animateMovesAction_, &QAction::toggled,
            this, &MainWindow::setMoveAnimationsEnabled);

    menuBoard->addSeparator();
    auto *annotationsGuideMenu = menuBoard->addMenu(tr("Annotation colors"));
    annotationsGuideMenu->setObjectName(QStringLiteral("annotationColorsMenu"));
    for (const QString &hint : {
             tr("Right-click: square  |  Right-drag: arrow"),
             tr("Default: Green"),
             tr("Shift: Red"),
             tr("Alt / Ctrl: Blue"),
             tr("Shift + Alt / Ctrl: Orange"),
             tr("Esc or left-click empty square: Clear"),
         }) {
        QAction *entry = annotationsGuideMenu->addAction(hint);
        entry->setEnabled(false);
    }

    auto *themeMenu = menuBoard->addMenu(tr("Board theme"));
    themeMenu->setObjectName(QStringLiteral("boardThemeMenu"));
    boardThemeGroup_ = new QActionGroup(this);
    boardThemeGroup_->setExclusive(true);
    struct ThemeEntry {
        ChessBoard::BoardTheme theme;
        QString label;
    };
    const QList<ThemeEntry> themes = {
        {ChessBoard::BoardTheme::Classic, tr("Classic")},
        {ChessBoard::BoardTheme::Green,   tr("Green")},
        {ChessBoard::BoardTheme::Blue,    tr("Blue")},
        {ChessBoard::BoardTheme::Slate,   tr("Slate")},
    };
    for (const auto &entry : themes) {
        QAction *themeAction = themeMenu->addAction(entry.label);
        themeAction->setObjectName(
            QStringLiteral("boardTheme_%1").arg(ChessBoard::themeKey(entry.theme)));
        themeAction->setCheckable(true);
        themeAction->setData(static_cast<int>(entry.theme));
        if (entry.theme == ChessBoard::BoardTheme::Classic) {
            themeAction->setChecked(true);
        }
        boardThemeGroup_->addAction(themeAction);
    }
    connect(boardThemeGroup_, &QActionGroup::triggered, this, [this](QAction *action) {
        if (action == nullptr || board_ == nullptr) {
            return;
        }
        const auto theme = static_cast<ChessBoard::BoardTheme>(action->data().toInt());
        board_->setBoardTheme(theme);
        config_.setBoardTheme(ChessBoard::themeKey(theme));
        config_.save();
    });

    menubar->addMenu(menuBoard);

    // Menu Edit: clipboard actions.
    auto *menuEdit = new QMenu(tr("Edit"), this);
    copyFenAction_ = menuEdit->addAction(tr("Copy FEN"));
    copyFenAction_->setObjectName(QStringLiteral("copyFenAction"));
    configureToolAction(copyFenAction_, QStringLiteral(":/icons/toolbar-copy-fen.svg"),
                        tr("Copy current board position as FEN to clipboard"));
    copyFenAction_->setShortcut(QKeySequence(tr("Ctrl+Shift+F")));
    copyFenAction_->setShortcutContext(Qt::WindowShortcut);
    addAction(copyFenAction_);
    connect(copyFenAction_, &QAction::triggered, this, &MainWindow::copyFen);

    copyPgnAction_ = menuEdit->addAction(tr("Copy PGN"));
    copyPgnAction_->setObjectName(QStringLiteral("copyPgnAction"));
    configureToolAction(copyPgnAction_, QStringLiteral(":/icons/toolbar-copy-pgn.svg"),
                        tr("Copy current game as PGN to clipboard"));
    copyPgnAction_->setShortcut(QKeySequence(tr("Ctrl+Shift+C")));
    copyPgnAction_->setShortcutContext(Qt::WindowShortcut);
    addAction(copyPgnAction_);
    connect(copyPgnAction_, &QAction::triggered, this, &MainWindow::copyPgn);
    menuEdit->addSeparator();

    pasteFenAction_ = menuEdit->addAction(tr("Paste FEN or screenshot"));
    configureToolAction(pasteFenAction_, QStringLiteral(":/icons/toolbar-paste.svg"),
                        tr("Paste a FEN position or screenshot"));
    pasteFenAction_->setShortcut(QKeySequence::Paste); // Ctrl+V
    pasteFenAction_->setShortcutContext(Qt::WindowShortcut);
    addAction(pasteFenAction_);
    connect(pasteFenAction_, &QAction::triggered,
            this, &MainWindow::pasteFromClipboard);

    menubar->addMenu(menuEdit);

    // Menu Engine
    auto *menuEngine = new QMenu(tr("Engine"), this);
    QAction *loadEngineAction = menuEngine->addAction(tr("Load UCI Engine..."));
    configureToolAction(loadEngineAction,
                        QStringLiteral(":/icons/toolbar-load-engine.svg"),
                        tr("Load a UCI chess engine"));
    connect(loadEngineAction, &QAction::triggered, this, &MainWindow::loadUciEngine);

    configureRemoteEngineAction_ = menuEngine->addAction(tr("Remote Engine..."));
    configureRemoteEngineAction_->setObjectName(QStringLiteral("configureRemoteEngineAction"));
    configureToolAction(configureRemoteEngineAction_,
                        QStringLiteral(":/icons/toolbar-configure.svg"),
                        tr("Select a remote engine on a chessgateway server"));
    connect(configureRemoteEngineAction_, &QAction::triggered,
            this, &MainWindow::configureRemoteEngine);

    configureBuiltinEngineAction_ = menuEngine->addAction(tr("Built-in Engine..."));
    configureBuiltinEngineAction_->setObjectName(QStringLiteral("configureBuiltinEngineAction"));
    configureToolAction(configureBuiltinEngineAction_,
                        QStringLiteral(":/icons/toolbar-configure.svg"),
                        tr("Select and configure the built-in chess engine"));
    connect(configureBuiltinEngineAction_, &QAction::triggered,
            this, &MainWindow::configureBuiltinEngine);

    configureEngineAction_ = menuEngine->addAction(tr("Configure"));
    configureToolAction(configureEngineAction_,
                        QStringLiteral(":/icons/toolbar-configure.svg"),
                        tr("Configure the chess engine"));
    connect(configureEngineAction_, &QAction::triggered,
            this, &MainWindow::configureEngine);

    uciOptionsAction_ = menuEngine->addAction(tr("UCI Options..."));
    uciOptionsAction_->setObjectName(QStringLiteral("uciOptionsAction"));
    configureToolAction(uciOptionsAction_,
                        QStringLiteral(":/icons/toolbar-configure.svg"),
                        tr("Configure the UCI options of the active engine"));
    uciOptionsAction_->setEnabled(false);
    connect(uciOptionsAction_, &QAction::triggered,
            this, &MainWindow::configureUciOptions);

    toggleAnalysisAction_ = menuEngine->addAction(tr("Start Analysis"));
    configureToolAction(toggleAnalysisAction_,
                        QStringLiteral(":/icons/toolbar-analysis.svg"),
                        tr("Start or stop engine analysis"));
    toggleAnalysisAction_->setEnabled(false);
    connect(toggleAnalysisAction_, &QAction::triggered, this, &MainWindow::toggleAnalysis);

    analyzeGameAction_ = menuEngine->addAction(tr("Analyze Game"));
    analyzeGameAction_->setObjectName(QStringLiteral("analyzeGameAction"));
    configureToolAction(analyzeGameAction_,
                        QStringLiteral(":/icons/toolbar-analysis.svg"),
                        tr("Analyze the main line and mark the mistakes it contains"));
    analyzeGameAction_->setEnabled(false);
    connect(analyzeGameAction_, &QAction::triggered, this, &MainWindow::toggleGameAudit);

    analysisReportAction_ = menuEngine->addAction(tr("Analysis Report..."));
    analysisReportAction_->setObjectName(QStringLiteral("analysisReportAction"));
    analysisReportAction_->setToolTip(
        tr("Show the accuracy and the flagged moves of the game analysis"));
    analysisReportAction_->setStatusTip(analysisReportAction_->toolTip());
    connect(analysisReportAction_, &QAction::triggered,
            this, &MainWindow::showAnalysisReport);

    stopEngineAction_ = menuEngine->addAction(tr("Disconnect Engine"));
    configureToolAction(stopEngineAction_,
                        QStringLiteral(":/icons/toolbar-disconnect-engine.svg"),
                        tr("Disconnect the chess engine"));
    stopEngineAction_->setEnabled(false);
    connect(stopEngineAction_, &QAction::triggered, this, &MainWindow::stopEngine);

    menubar->addMenu(menuEngine);

    // Menu Settings
    auto *menuSettings = new QMenu(tr("Settings"), this);
    evaluationParamsAction_ = menuSettings->addAction(tr("Evaluation params..."));
    evaluationParamsAction_->setObjectName(QStringLiteral("evaluationParamsAction"));
    evaluationParamsAction_->setToolTip(
        tr("Edit the weights of the heuristic evaluator, its search depth and "
           "the number of threads it may use"));
    evaluationParamsAction_->setStatusTip(evaluationParamsAction_->toolTip());
    connect(evaluationParamsAction_, &QAction::triggered,
            this, &MainWindow::configureEvaluationParams);

    menuSettings->addSeparator();

    showEvaluationScoreAction_ = menuSettings->addAction(tr("Show the evaluation score"));
    showEvaluationScoreAction_->setObjectName(QStringLiteral("showEvaluationScoreAction"));
    showEvaluationScoreAction_->setCheckable(true);
    showEvaluationScoreAction_->setToolTip(
        tr("Show the score text inside the evaluation gauge"));
    showEvaluationScoreAction_->setStatusTip(showEvaluationScoreAction_->toolTip());
    connect(showEvaluationScoreAction_, &QAction::toggled,
            this, &MainWindow::setShowEvaluationScore);

    showCentreLineAction_ = menuSettings->addAction(tr("Show the gauge centre line"));
    showCentreLineAction_->setObjectName(QStringLiteral("showCentreLineAction"));
    showCentreLineAction_->setCheckable(true);
    showCentreLineAction_->setToolTip(
        tr("Mark the equal position in the middle of the evaluation gauge"));
    showCentreLineAction_->setStatusTip(showCentreLineAction_->toolTip());
    connect(showCentreLineAction_, &QAction::toggled,
            this, &MainWindow::setShowCentreLine);

    menubar->addMenu(menuSettings);
    menubar->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    auto *toolBar = new QToolBar(tr("Main toolbar"), this);
    toolBar->setObjectName(QStringLiteral("mainToolBar"));
    toolBar->setIconSize(QSize(24, 24));
    toolBar->setToolButtonStyle(Qt::ToolButtonIconOnly);
    toolBar->setMovable(false);
    toolBar->setFloatable(false);
    toolBar->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    toolBar->addAction(newGameAction_);
    toolBar->addAction(firstMoveAction_);
    toolBar->addAction(stepBackAction_);
    toolBar->addAction(stepForwardAction_);
    toolBar->addAction(lastMoveAction_);
    toolBar->addAction(takeBackAction_);
    toolBar->addAction(playAgainstComputerAction_);
    toolBar->addSeparator();
    toolBar->addAction(loadPgnAction_);
    toolBar->addAction(savePgnAction_);
    toolBar->addAction(copyFenAction_);
    toolBar->addAction(copyPgnAction_);
    toolBar->addAction(loadImageAction);
    toolBar->addAction(pasteFenAction_);
    toolBar->addSeparator();
    toolBar->addAction(loadEngineAction);
    toolBar->addAction(configureEngineAction_);
    toolBar->addAction(toggleAnalysisAction_);
    toolBar->addAction(analyzeGameAction_);
    toolBar->addAction(stopEngineAction_);
    // Quitting is destructive and now sits last, away from the editing tools.
    toolBar->addSeparator();
    toolBar->addAction(quitAction);

    auto *layout = new QGridLayout(this);
    setLayout(layout);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(menubar, 0, 0);
    layout->addWidget(toolBar, 1, 0);

    // Window-wide status line: activity messages and engine feedback stay
    // readable instead of being elided between the two clocks.
    auto *activityBar = new QFrame(this);
    activityBar->setObjectName(QStringLiteral("activityStatusBar"));
    activityBar->setFrameShape(QFrame::StyledPanel);
    auto *activityLayout = new QHBoxLayout(activityBar);
    activityLayout->setContentsMargins(6, 2, 6, 2);
    activityLayout->setSpacing(6);
    activityBarLayout_ = activityLayout;
    visionStatusLabel_ = new QLabel(activityBar);
    visionStatusLabel_->setObjectName(QStringLiteral("activityStatusLabel"));
    visionStatusLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    visionStatusLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    activityLayout->addWidget(visionStatusLabel_, 1);

    // Progress of the background evaluation curve: it is the one computation
    // that can take a while, and the user must be able to see it and stop it.
    curveProgressBar_ = new QProgressBar(activityBar);
    curveProgressBar_->setObjectName(QStringLiteral("curveProgressBar"));
    curveProgressBar_->setFixedWidth(160);
    curveProgressBar_->setFormat(tr("%v / %m"));
    curveProgressBar_->setToolTip(
        tr("Positions the background evaluation curve has scored"));
    curveProgressBar_->hide();
    activityLayout->addWidget(curveProgressBar_);

    cancelCurveButton_ = new QPushButton(tr("Cancel"), activityBar);
    cancelCurveButton_->setObjectName(QStringLiteral("cancelCurveButton"));
    cancelCurveButton_->setToolTip(
        tr("Stop scoring the evaluation curve; the curve keeps the static "
           "values it already has"));
    cancelCurveButton_->hide();
    activityLayout->addWidget(cancelCurveButton_);

    layout->addWidget(activityBar, 3, 0);

    // Main vertical splitter: splits top area (board + move history) and bottom area (engine output)
    mainSplitter_ = new QSplitter(Qt::Vertical, this);
    layout->addWidget(mainSplitter_, 2, 0);
    layout->setRowStretch(2, 1);

    // Top horizontal splitter: splits board on the left and move history on the right
    topSplitter_ = new QSplitter(Qt::Horizontal, mainSplitter_);

    // Left pane: Chess board with the evaluation gauge alongside it
    auto *boardContainer = new QWidget(topSplitter_);
    auto *boardLayout = new QHBoxLayout(boardContainer);
    boardLayout->setContentsMargins(8, 8, 8, 8);
    boardLayout->setSpacing(8);

    auto *boardPanel = new QWidget(boardContainer);
    auto *boardPanelLayout = new QVBoxLayout(boardPanel);
    boardPanelLayout->setContentsMargins(0, 0, 0, 0);
    boardPanelLayout->setSpacing(4);

    // The gauge shares a row with the board so that it measures the board
    // itself, and not the board plus the control bar above it.
    auto *boardRow = new QWidget(boardPanel);
    auto *boardRowLayout = new QHBoxLayout(boardRow);
    boardRowLayout->setContentsMargins(0, 0, 0, 0);
    boardRowLayout->setSpacing(6);

    // ChessBoard reserves 8 px at the top and 28 px at the bottom for the
    // rank and file labels: the gauge uses the same insets to stay aligned
    // with the painted squares.
    auto *gaugeColumn = new QWidget(boardRow);
    gaugeLayout_ = new QVBoxLayout(gaugeColumn);
    gaugeLayout_->setContentsMargins(0, 8, 0, 28);
    gaugeLayout_->setSpacing(0);

    evaluationBar_ = new EvaluationBar(gaugeColumn);
    evaluationBar_->setShowEvaluationText(true);
    gaugeLayout_->addWidget(evaluationBar_);

    board_ = new ChessBoard(boardRow);
    board_->setAcceptDrops(true);
    board_->installEventFilter(this);

    boardRowLayout->addWidget(gaugeColumn);
    boardRowLayout->addWidget(board_, 1);

    // One strip per player, shown above and below the board. The strips swap
    // with the board orientation so that a clock always belongs to the side
    // displayed on that edge.
    blackStrip_ = new PlayerStrip(PendulumWidget::PieceColor::Black, boardPanel);
    blackStrip_->setObjectName(QStringLiteral("blackPlayerStrip"));
    whiteStrip_ = new PlayerStrip(PendulumWidget::PieceColor::White, boardPanel);
    whiteStrip_->setObjectName(QStringLiteral("whitePlayerStrip"));
    blackPendulum_ = blackStrip_->clock();
    whitePendulum_ = whiteStrip_->clock();

    connect(whitePendulum_, &PendulumWidget::remainingMillisecondsChanged,
            this, [this](qint64 remaining) {
                gameController_->setRemainingTime(
                    remaining, blackPendulum_->remainingMilliseconds());
                if (remaining <= 0) {
                    gameController_->onClockExpired(Rules::Color::White);
                }
            });
    connect(blackPendulum_, &PendulumWidget::remainingMillisecondsChanged,
            this, [this](qint64 remaining) {
                gameController_->setRemainingTime(
                    whitePendulum_->remainingMilliseconds(), remaining);
                if (remaining <= 0) {
                    gameController_->onClockExpired(Rules::Color::Black);
                }
            });

    // The tools that act on the board live in the window status line, so both
    // player strips keep the same width and their clocks stay aligned.
    flipBoardButton_ = new QToolButton(this);
    flipBoardButton_->setText(tr("Flip board"));
    flipBoardButton_->setIcon(QIcon(QStringLiteral(":/icons/flip-board.svg")));
    flipBoardButton_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    flipBoardButton_->setCheckable(true);
    flipBoardButton_->setToolTip(tr("Flip the board orientation"));
    flipBoardButton_->setStatusTip(flipBoardButton_->toolTip());
    flipBoardButton_->setAccessibleName(tr("Flip board orientation"));
    flipBoardButton_->setAccessibleDescription(
        tr("Display the chessboard from the opposite side"));
    activityBarLayout_->addWidget(flipBoardButton_);

    auto *positionToolsButton = new QToolButton(this);
    positionToolsButton->setObjectName(QStringLiteral("positionToolsButton"));
    positionToolsButton->setText(tr("Position tools"));
    positionToolsButton->setIcon(
        QIcon(QStringLiteral(":/icons/toolbar-configure.svg")));
    positionToolsButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    positionToolsButton->setPopupMode(QToolButton::InstantPopup);
    positionToolsButton->setToolTip(
        tr("Change the side to move, move previews and last move highlighting"));
    positionToolsButton->setStatusTip(positionToolsButton->toolTip());
    positionToolsButton->setAccessibleName(tr("Position tools"));
    positionToolsButton->setAccessibleDescription(
        tr("Open position and move preview settings"));

    auto *positionToolsMenu = new QMenu(positionToolsButton);
    positionToolsMenu->setObjectName(QStringLiteral("positionToolsMenu"));
    positionToolsMenu->setAccessibleName(tr("Position tools"));
    positionToolsMenu->setAccessibleDescription(
        tr("Position and move preview settings"));
    positionToolsButton->setMenu(positionToolsMenu);
    activityBarLayout_->addWidget(positionToolsButton);

    whiteToPlayCheckBox_ = new QCheckBox(tr("White to play"), positionToolsMenu);
    whiteToPlayCheckBox_->setChecked(true);
    auto *whiteToPlayAction = new QWidgetAction(positionToolsMenu);
    whiteToPlayAction->setObjectName(QStringLiteral("whiteToPlayWidgetAction"));
    whiteToPlayAction->setDefaultWidget(whiteToPlayCheckBox_);
    positionToolsMenu->addAction(whiteToPlayAction);
    positionToolsMenu->addAction(rotatePositionAction_);
    positionToolsMenu->addSeparator();

    showComputerMoveCheckBox_ = new QCheckBox(
        tr("Show computer's planned move"), positionToolsMenu);
    showComputerMoveCheckBox_->setObjectName(QStringLiteral("showComputerMoveCheckBox"));
    showComputerMoveCheckBox_->setToolTip(
        tr("Draw the computer's next planned move as a dashed arrow"));
    showComputerMoveCheckBox_->setAccessibleDescription(
        tr("Show the computer's next planned move on the chessboard"));
    auto *computerMoveAction = new QWidgetAction(positionToolsMenu);
    computerMoveAction->setObjectName(QStringLiteral("showComputerMoveWidgetAction"));
    computerMoveAction->setDefaultWidget(showComputerMoveCheckBox_);
    positionToolsMenu->addAction(computerMoveAction);

    showRecommendedMoveCheckBox_ = new QCheckBox(
        tr("Show recommended move"), positionToolsMenu);
    showRecommendedMoveCheckBox_->setObjectName(QStringLiteral("showRecommendedMoveCheckBox"));
    showRecommendedMoveCheckBox_->setToolTip(
        tr("Draw the engine's recommended move as a solid arrow"));
    showRecommendedMoveCheckBox_->setAccessibleDescription(
        tr("Show the engine's recommended move on the chessboard"));
    auto *recommendedMoveAction = new QWidgetAction(positionToolsMenu);
    recommendedMoveAction->setObjectName(QStringLiteral("showRecommendedMoveWidgetAction"));
    recommendedMoveAction->setDefaultWidget(showRecommendedMoveCheckBox_);
    positionToolsMenu->addAction(recommendedMoveAction);

    highlightLastMoveCheckBox_ = new QCheckBox(
        tr("Highlight last move"), positionToolsMenu);
    highlightLastMoveCheckBox_->setObjectName(QStringLiteral("highlightLastMoveCheckBox"));
    highlightLastMoveCheckBox_->setChecked(true);
    highlightLastMoveCheckBox_->setToolTip(
        tr("Highlight the squares of the last played move"));
    highlightLastMoveCheckBox_->setAccessibleDescription(
        tr("Highlight the source and destination squares of the last move on the chessboard"));
    auto *highlightLastMoveAction = new QWidgetAction(positionToolsMenu);
    highlightLastMoveAction->setObjectName(QStringLiteral("highlightLastMoveWidgetAction"));
    highlightLastMoveAction->setDefaultWidget(highlightLastMoveCheckBox_);
    positionToolsMenu->addAction(highlightLastMoveAction);

    highlightCheckCheckBox_ = new QCheckBox(
        tr("Highlight king in check"), positionToolsMenu);
    highlightCheckCheckBox_->setObjectName(QStringLiteral("highlightCheckCheckBox"));
    highlightCheckCheckBox_->setChecked(true);
    highlightCheckCheckBox_->setToolTip(
        tr("Highlight the king's square when that side is in check"));
    highlightCheckCheckBox_->setAccessibleDescription(
        tr("Highlight the king's square when that side is in check on the chessboard"));
    auto *highlightCheckAction = new QWidgetAction(positionToolsMenu);
    highlightCheckAction->setObjectName(QStringLiteral("highlightCheckWidgetAction"));
    highlightCheckAction->setDefaultWidget(highlightCheckCheckBox_);
    positionToolsMenu->addAction(highlightCheckAction);

    auto *editPositionButton = new QToolButton(this);
    editPositionButton->setObjectName(QStringLiteral("editPositionButton"));
    editPositionButton->setDefaultAction(editPositionAction_);
    editPositionButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
    activityBarLayout_->addWidget(editPositionButton);

    connect(flipBoardButton_, &QToolButton::toggled,
            board_, &ChessBoard::setBoardFlipped);
    connect(board_, &ChessBoard::boardFlippedChanged,
            flipBoardButton_, &QToolButton::setChecked);
    // The menu action and the status-line button are two views of the same
    // orientation and stay in sync.
    connect(board_, &ChessBoard::boardFlippedChanged,
            flipBoardAction_, &QAction::setChecked);
    connect(board_, &ChessBoard::boardFlippedChanged, this, [this](bool) {
        applyBoardOrientation();
    });

    boardPanelLayout_ = boardPanelLayout;
    boardPanelLayout->addWidget(boardRow, 1);
    applyBoardOrientation();

    boardLayout->addWidget(boardPanel, 1);

    boardPanel->setAcceptDrops(true);
    boardPanel->installEventFilter(this);
    boardContainer->setAcceptDrops(true);
    boardContainer->installEventFilter(this);

    // Keep the three splitter sections, with secondary content behind headers.
    rightSplitter_ = new QSplitter(Qt::Vertical, topSplitter_);
    rightSplitter_->setChildrenCollapsible(false);

    const auto addHistorySection = [this](const QString &title, const QString &name,
                                          QToolButton *&button, QTextEdit *&content) {
        auto *section = new HistorySection(rightSplitter_);
        auto *layout = new QVBoxLayout(section);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
        button = new QToolButton(section);
        button->setObjectName(name);
        button->setText(title);
        button->setAccessibleName(title);
        button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        button->setArrowType(Qt::RightArrow);
        button->setCheckable(true);
        button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        layout->addWidget(button);
        content = new QTextEdit(section);
        content->setReadOnly(true);
        content->setAccessibleName(title);
        layout->addWidget(content, 1);
        content->hide();
        section->updateHeight(button, false);
        rightSplitter_->addWidget(section);
    };
    addHistorySection(tr("Game information"), QStringLiteral("gameInformationButton"),
                      gameInformationButton_, pgnHeaderTextEdit_);

    auto *movesSection = new QWidget(rightSplitter_);
    auto *movesLayout = new QVBoxLayout(movesSection);
    movesLayout->setContentsMargins(0, 0, 0, 0);
    auto *navigation = new QHBoxLayout;
    navigation->addWidget(new QLabel(tr("Moves"), movesSection));
    for (auto *action : {stepBackAction_, stepForwardAction_}) {
        auto *button = new QToolButton(movesSection);
        button->setDefaultAction(action);
        button->setArrowType(action == stepBackAction_ ? Qt::LeftArrow : Qt::RightArrow);
        button->setAccessibleName(action->text());
        navigation->addWidget(button);
    }
    currentMoveLabel_ = new QLabel(tr("Start"), movesSection);
    currentMoveLabel_->setObjectName(QStringLiteral("currentMoveLabel"));
    currentMoveLabel_->setAccessibleName(tr("Displayed move"));
    currentMoveLabel_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    navigation->addWidget(currentMoveLabel_, 1);
    movesLayout->addLayout(navigation);
    evaluationGraph_ = new EvaluationGraph(movesSection);
    movesLayout->addWidget(evaluationGraph_);
    moveListWidget_ = new MoveListWidget(movesSection);
    movesLayout->addWidget(moveListWidget_, 1);

    variationsSection_ = new QWidget(movesSection);
    variationsSection_->setObjectName(QStringLiteral("variationsSection"));
    auto *variationsLayout = new QVBoxLayout(variationsSection_);
    variationsLayout->setContentsMargins(0, 0, 0, 0);
    variationsLayout->setSpacing(2);
    auto *variationsLabel = new QLabel(tr("Variations"), variationsSection_);
    variationsLabel->setObjectName(QStringLiteral("variationsLabel"));
    variationsLayout->addWidget(variationsLabel);
    variationList_ = new QListWidget(variationsSection_);
    variationList_->setObjectName(QStringLiteral("variationList"));
    variationList_->setAccessibleName(tr("Variations"));
    variationList_->setToolTip(
        tr("Other lines of the game from the displayed line. Click one to display it; "
           "right-click to make it the main line or delete it."));
    variationList_->setContextMenuPolicy(Qt::CustomContextMenu);
    variationList_->setSelectionMode(QAbstractItemView::SingleSelection);
    variationList_->setUniformItemSizes(true);
    variationList_->setMaximumHeight(variationList_->fontMetrics().height() * 5 + 12);
    variationsLayout->addWidget(variationList_);
    variationsSection_->setVisible(false);
    movesLayout->addWidget(variationsSection_);
    // Displaying a line rebuilds the list, so the item that was activated goes
    // away: the selection is deferred until its signal has returned.
    const auto displayVariation = [this](QListWidgetItem *item) {
        if (item == nullptr) {
            return;
        }
        const int nodeId = item->data(Qt::UserRole).toInt();
        QTimer::singleShot(0, this, [this, nodeId] {
            gameController_->selectVariation(nodeId);
        });
    };
    connect(variationList_, &QListWidget::itemClicked, this, displayVariation);
    connect(variationList_, &QListWidget::itemActivated, this, displayVariation);
    connect(variationList_, &QWidget::customContextMenuRequested,
            this, &MainWindow::showVariationMenu);
    movesSection_ = movesSection;
    movesSection->installEventFilter(this);
    rightSplitter_->addWidget(movesSection);

    addHistorySection(tr("Log"), QStringLiteral("messageLogButton"),
                      messageLogButton_, messageLog_);
    connect(gameInformationButton_, &QToolButton::toggled, this, [this](bool expanded) {
        gameInformationTouched_ = true;
        setHistorySectionExpanded(0, expanded);
    });
    connect(messageLogButton_, &QToolButton::toggled, this, [this](bool expanded) {
        setHistorySectionExpanded(2, expanded);
    });
    rightSplitter_->setStretchFactor(0, 0);
    rightSplitter_->setStretchFactor(1, 1);
    rightSplitter_->setStretchFactor(2, 0);
    rightSplitter_->setSizes({140, 320, 120});

    topSplitter_->addWidget(boardContainer);
    topSplitter_->addWidget(rightSplitter_);
    topSplitter_->setAcceptDrops(true);
    topSplitter_->installEventFilter(this);
    topSplitter_->setStretchFactor(0, 3);
    topSplitter_->setStretchFactor(1, 1);

    // Bottom pane: Engine output widget (full width of MainWindow)
    engineOutputWidget_ = new EngineOutputWidget(mainSplitter_);

    connect(engineOutputWidget_, &EngineOutputWidget::analysisSectionToggled,
            this, &MainWindow::adjustEnginePanelSize);
    connect(engineOutputWidget_, &EngineOutputWidget::logSectionToggled,
            this, &MainWindow::adjustEnginePanelSize);
    connect(engineOutputWidget_, &EngineOutputWidget::detailsToggled,
            this, &MainWindow::adjustEnginePanelSize);

    mainSplitter_->addWidget(topSplitter_);
    mainSplitter_->addWidget(engineOutputWidget_);
    mainSplitter_->setAcceptDrops(true);
    mainSplitter_->installEventFilter(this);
    mainSplitter_->setStretchFactor(0, 3);
    mainSplitter_->setStretchFactor(1, 1);
    mainSplitter_->setSizes({420, 180});

    // Make the splitter handles visible: the default style draws a thin,
    // nearly invisible groove. The color is derived from the palette so it
    // contrasts on both light and dark themes. The stylesheet set on the
    // main splitter is inherited by the nested top splitter.
    const QPalette windowPalette = palette();
    const bool darkTheme = windowPalette.color(QPalette::Window).lightness() < 128;
    QColor handleColor = windowPalette.color(QPalette::Mid);
    handleColor = darkTheme ? handleColor.lighter(140) : handleColor.darker(125);
    const QColor hoverColor = darkTheme ? handleColor.lighter(140)
                                        : handleColor.darker(120);
    mainSplitter_->setStyleSheet(
        QStringLiteral("QSplitter::handle { background-color: %1; }"
                       "QSplitter::handle:hover { background-color: %2; }")
            .arg(handleColor.name(), hoverColor.name()));

    connect(board_, &ChessBoard::pieceMoved, this, &MainWindow::pieceMoved);
    connect(board_, &ChessBoard::userAnnotationsChanged, this, [this] {
        // Drawing on the board only changes arrows and squares: keep the
        // text comment of the move instead of resetting it.
        gameController_->setAnnotationsAtCursor(board_->userArrows(),
                                               board_->squareAnnotations(),
                                               gameController_->commentAtCursor());
    });

    setActivityMessage(
        tr("Paste or drop a chessboard screenshot to detect its position."));
}

void MainWindow::pieceMoved(QChar piece, Rules::Position oldPosition,
                            Rules::Position newPosition) {
    Q_UNUSED(piece)

    if (gameController_->isComputerGameActive() &&
        gameController_->rules().currentPlayer() != gameController_->computerColor()) {
        PendulumWidget *humanClock =
            gameController_->computerColor() == Rules::Color::White
                ? blackPendulum_
                : whitePendulum_;
        humanClock->stop();
    }

    Rules::PieceType promotion = Rules::PieceType::None;
    if (gameController_->isPromotionMove(oldPosition, newPosition)) {
        PromotionDialog dialog(gameController_->rules().currentPlayer(), this);
        if (dialog.exec() == QDialog::Accepted) {
            promotion = dialog.selectedPiece();
        } else {
            // Player cancelled promotion selection: refresh board to revert piece position.
            board_->setRules(gameController_->rules());
            board_->setUserArrows(gameController_->arrowsAtCursor());
            board_->setSquareAnnotations(gameController_->squaresAtCursor());
            board_->setAuditAnnotation(gameController_->auditAt(gameController_->moveCursor()));
            return;
        }
    }

    // The board never mutated its position cache: the controller is the only
    // source of truth, and a rejected move simply leaves the board unchanged.
    gameController_->requestMove(oldPosition, newPosition, promotion);
}
