#include <QAction>
#include <QCheckBox>
#include <QDir>
#include <QLineEdit>
#include <QPushButton>
#include <QSignalSpy>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QtTest>

#include "appconfig.h"
#include "builtinengine.h"
#include "builtinenginedialog.h"
#include "builtinengineworker.h"
#include "engineoutputwidget.h"
#include "gamecontroller.h"
#include "heuristiceval.h"
#include "mainwindow.h"
#include "rules.h"
#include "uciparser.h"

class BuiltinEngineTest : public QObject {
    Q_OBJECT

private slots:
    void testHandshakeAndOptions() {
        BuiltinEngine engine;
        QSignalSpy loadedSpy(&engine, &EngineBackend::engineLoaded);
        QSignalSpy stateSpy(&engine, &EngineBackend::stateChanged);

        QVERIFY(!engine.isConnected());
        QVERIFY(engine.startEngine());
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), EngineBackend::State::Ready, 2000);
        QVERIFY(engine.isConnected());
        QVERIFY(loadedSpy.count() >= 1);

        QStringList optionNames;
        for (const UciOption &opt : engine.options()) {
            optionNames.append(opt.name);
        }
        QVERIFY(optionNames.contains(QStringLiteral("Threads")));
        QVERIFY(optionNames.contains(QStringLiteral("Hash")));
        QVERIFY(optionNames.contains(QStringLiteral("MultiPV")));
        QVERIFY(optionNames.contains(QStringLiteral("Use NNUE")));
        QVERIFY(optionNames.contains(QStringLiteral("EvalFile")));
        QVERIFY(optionNames.contains(QStringLiteral("Move Overhead")));
        QVERIFY(optionNames.contains(QStringLiteral("Clear Hash")));

        engine.stopEngine();
        QCOMPARE(engine.state(), EngineBackend::State::Disconnected);
        QVERIFY(!engine.isConnected());
    }

    void testFixedDepthAnalysisAndStreaming() {
        BuiltinEngine engine;
        engine.setThreads(1);
        QVERIFY(engine.startEngine());
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), EngineBackend::State::Ready, 2000);

        QList<EngineAnalysisLine> lines;
        connect(&engine, &EngineBackend::analysisUpdated, this,
                [&lines](const EngineAnalysisLine &line) { lines.append(line); });
        QSignalSpy bestMoveSpy(&engine, &EngineBackend::bestMoveReceived);

        // White to move, mate in 1 with Qa8# (or Qf7#? Let's use simple queen mate).
        // White: Kh1, Qa1; Black: Kg8, pawns f7, g7, h7 -> Qa8#? No, rook on d1 -> Rd8#.
        const QString mateInOneFen = QStringLiteral("6k1/5ppp/8/8/8/8/8/3R3K w - - 0 1");
        engine.sendPosition(mateInOneFen);
        engine.startAnalysis(3, 1);

        QTRY_VERIFY_WITH_TIMEOUT(bestMoveSpy.count() >= 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), EngineBackend::State::Ready, 2000);

        QCOMPARE(bestMoveSpy.last().at(0).toString(), QStringLiteral("d1d8"));
        QVERIFY(!lines.isEmpty());
        bool sawMate = false;
        for (const EngineAnalysisLine &line : lines) {
            if (line.mateIn.has_value() && *line.mateIn == 1) {
                sawMate = true;
            }
        }
        QVERIFY(sawMate);
    }

    void testMultiPvAnalysis() {
        BuiltinEngine engine;
        engine.setThreads(1);
        QVERIFY(engine.startEngine());
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), EngineBackend::State::Ready, 2000);

        QList<EngineAnalysisLine> lines;
        connect(&engine, &EngineBackend::analysisUpdated, this,
                [&lines](const EngineAnalysisLine &line) { lines.append(line); });
        QSignalSpy bestMoveSpy(&engine, &EngineBackend::bestMoveReceived);

        engine.sendPosition();
        engine.startAnalysis(3, 3);

        QTRY_VERIFY_WITH_TIMEOUT(bestMoveSpy.count() >= 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), EngineBackend::State::Ready, 2000);

        QSet<int> depth3MultiPvs;
        QSet<QString> depth3FirstMoves;
        for (const EngineAnalysisLine &line : lines) {
            if (line.depth == 3) {
                depth3MultiPvs.insert(line.multipv);
                const QString firstMove = line.pv.section(QChar(' '), 0, 0);
                if (!firstMove.isEmpty()) {
                    depth3FirstMoves.insert(firstMove);
                }
            }
        }
        QCOMPARE(depth3MultiPvs.size(), 3);
        QVERIFY(depth3MultiPvs.contains(1));
        QVERIFY(depth3MultiPvs.contains(2));
        QVERIFY(depth3MultiPvs.contains(3));
        QCOMPARE(depth3FirstMoves.size(), 3);
    }

    void testInfiniteAnalysisAndStop() {
        BuiltinEngine engine;
        engine.setThreads(1);
        QVERIFY(engine.startEngine());
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), EngineBackend::State::Ready, 2000);

        QSignalSpy analysisSpy(&engine, &EngineBackend::analysisUpdated);
        QSignalSpy bestMoveSpy(&engine, &EngineBackend::bestMoveReceived);

        engine.sendPosition();
        engine.startAnalysis(0, 1);

        QTRY_VERIFY_WITH_TIMEOUT(analysisSpy.count() >= 1, 5000);
        engine.stopAnalysis();

        QTRY_VERIFY_WITH_TIMEOUT(bestMoveSpy.count() >= 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), EngineBackend::State::Ready, 2000);
        const QString best = bestMoveSpy.last().at(0).toString();
        QVERIFY(!best.isEmpty());
        QVERIFY(best != QStringLiteral("(none)"));
    }

    void testTerminalPositions() {
        BuiltinEngine engine;
        QVERIFY(engine.startEngine());
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), EngineBackend::State::Ready, 2000);

        // Checkmate (Fool's mate).
        {
            QList<EngineAnalysisLine> lines;
            const auto conn = connect(
                &engine, &EngineBackend::analysisUpdated, this,
                [&lines](const EngineAnalysisLine &line) { lines.append(line); });
            QSignalSpy bestMoveSpy(&engine, &EngineBackend::bestMoveReceived);

            engine.sendPosition(QString(), {QStringLiteral("f2f3"), QStringLiteral("e7e5"),
                                            QStringLiteral("g2g4"), QStringLiteral("d8h4")});
            engine.startAnalysis(4, 1);
            QTRY_VERIFY_WITH_TIMEOUT(bestMoveSpy.count() >= 1, 2000);
            disconnect(conn);

            QCOMPARE(bestMoveSpy.last().at(0).toString(), QStringLiteral("(none)"));
            QVERIFY(!lines.isEmpty());
            QVERIFY(lines.last().mateIn.has_value());
            QCOMPARE(*lines.last().mateIn, 0);
        }

        // Stalemate.
        {
            QList<EngineAnalysisLine> lines;
            const auto conn = connect(
                &engine, &EngineBackend::analysisUpdated, this,
                [&lines](const EngineAnalysisLine &line) { lines.append(line); });
            QSignalSpy bestMoveSpy(&engine, &EngineBackend::bestMoveReceived);

            engine.sendPosition(QStringLiteral("7k/5Q2/6K1/8/8/8/8/8 b - - 0 1"));
            engine.startAnalysis(4, 1);
            QTRY_VERIFY_WITH_TIMEOUT(bestMoveSpy.count() >= 1, 2000);
            disconnect(conn);

            QCOMPARE(bestMoveSpy.last().at(0).toString(), QStringLiteral("(none)"));
            QVERIFY(!lines.isEmpty());
            QVERIFY(lines.last().scoreCp.has_value());
            QCOMPARE(*lines.last().scoreCp, 0.0);
        }
    }

    void testSetOptionHandling() {
        BuiltinEngine engine;
        QVERIFY(engine.startEngine());
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), EngineBackend::State::Ready, 2000);

        engine.setOption(QStringLiteral("Threads"), 2);
        engine.setOption(QStringLiteral("Hash"), 16);
        engine.setOption(QStringLiteral("Use NNUE"), QStringLiteral("false"));
        engine.setOption(QStringLiteral("Move Overhead"), 25);
        engine.setOption(QStringLiteral("Clear Hash"), QVariant());

        QCOMPARE(engine.threads(), 2);
        QCOMPARE(engine.hashMegabytes(), 16);
        QCOMPARE(engine.moveOverheadMs(), 25);
        QCOMPARE(HeuristicEval::transpositionTableMegabytes(), 16);
        QVERIFY(!engine.useNnue());
        QCOMPARE(engine.engineName(), QStringLiteral("ChessGui Engine (Classical)"));

        const QMap<QString, QString> vals = engine.currentOptionValues();
        QCOMPARE(vals.value(QStringLiteral("Threads")), QStringLiteral("2"));
        QCOMPARE(vals.value(QStringLiteral("Hash")), QStringLiteral("16"));
        QCOMPARE(vals.value(QStringLiteral("Use NNUE")), QStringLiteral("false"));
        QCOMPARE(vals.value(QStringLiteral("Move Overhead")), QStringLiteral("25"));

        // Restore default hash size so subsequent tests stay on default.
        engine.setOption(QStringLiteral("Hash"), BuiltinEngine::DefaultHashMegabytes);
    }

    void testGameControllerWholeGameAuditWithBuiltinEngine() {
        GameController controller;
        controller.builtinEngine()->setThreads(1);
        controller.setGameAuditDepth(3);

        QVERIFY(controller.loadPgn(QStringLiteral(
            "[Event \"Test\"]\n[White \"A\"]\n[Black \"B\"]\n[Result \"0-1\"]\n\n"
            "1. f3 e5 2. g4 Qh4# 0-1\n")));
        QVERIFY(!controller.canStartGameAudit());

        QVERIFY(controller.startBuiltinEngine());
        QTRY_VERIFY_WITH_TIMEOUT(controller.isEngineConnected(), 2000);
        QVERIFY(controller.isUsingBuiltinEngine());
        QVERIFY(controller.canStartGameAudit());

        QSignalSpy auditDoneSpy(&controller, &GameController::auditCompleted);
        QVERIFY(controller.startGameAudit());
        QTRY_VERIFY_WITH_TIMEOUT(auditDoneSpy.count() >= 1, 10000);
        QVERIFY(auditDoneSpy.last().at(0).toBool());

        const AuditReport &report = controller.auditReport();
        QVERIFY(report.valid);
        QCOMPARE(report.plies, 4);
        QCOMPARE(report.analysedPositions, 5);
        QVERIFY(!report.findings.isEmpty());
    }

    void testBuiltinEngineDialogControlsAndDefaults() {
        BuiltinEngineDialog dialog(4, 64, false, QStringLiteral("/tmp/test.nnue"));
        QCOMPARE(dialog.threads(), 4);
        QCOMPARE(dialog.hashMegabytes(), 64);
        QVERIFY(!dialog.useNnue());
        QCOMPARE(dialog.nnuePath(), QStringLiteral("/tmp/test.nnue"));

        auto *nnueEdit = dialog.findChild<QLineEdit *>(QStringLiteral("builtinNnuePathEdit"));
        QVERIFY(nnueEdit != nullptr);
        QVERIFY(!nnueEdit->isEnabled());

        auto *useNnueCheck = dialog.findChild<QCheckBox *>(QStringLiteral("builtinUseNnueCheck"));
        QVERIFY(useNnueCheck != nullptr);
        useNnueCheck->setChecked(true);
        QVERIFY(nnueEdit->isEnabled());

        auto *restoreButton =
            dialog.findChild<QPushButton *>(QStringLiteral("restoreDefaultsButton"));
        QVERIFY(restoreButton != nullptr);
        restoreButton->click();

        QCOMPARE(dialog.threads(), 0);
        QCOMPARE(dialog.hashMegabytes(), BuiltinEngine::DefaultHashMegabytes);
        QVERIFY(dialog.useNnue());
        QVERIFY(dialog.nnuePath().isEmpty());
    }

    void testAppConfigPersistence() {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString path = tempDir.filePath(QStringLiteral("chessGui.conf"));

        AppConfig config(path);
        QVERIFY(!config.useBuiltinEngine());
        QCOMPARE(config.builtinThreads(), 0);
        QCOMPARE(config.builtinHashMb(), 32);
        QVERIFY(config.builtinUseNnue());
        QVERIFY(config.builtinNnuePath().isEmpty());

        config.setUseBuiltinEngine(true);
        config.setBuiltinThreads(99);
        QCOMPARE(config.builtinThreads(), 16);
        config.setBuiltinThreads(3);
        config.setBuiltinHashMb(1);
        QCOMPARE(config.builtinHashMb(), 4);
        config.setBuiltinHashMb(64);
        config.setBuiltinUseNnue(false);
        config.setBuiltinNnuePath(QStringLiteral(" /path/to/custom.nnue "));
        QVERIFY(config.save());

        AppConfig reloaded(path);
        QVERIFY(reloaded.load());
        QVERIFY(reloaded.useBuiltinEngine());
        QCOMPARE(reloaded.builtinThreads(), 3);
        QCOMPARE(reloaded.builtinHashMb(), 64);
        QVERIFY(!reloaded.builtinUseNnue());
        QCOMPARE(reloaded.builtinNnuePath(), QStringLiteral("/path/to/custom.nnue"));

        reloaded.resetToDefaults();
        QVERIFY(!reloaded.useBuiltinEngine());
        QCOMPARE(reloaded.builtinThreads(), 0);
        QCOMPARE(reloaded.builtinHashMb(), 32);
        QVERIFY(reloaded.builtinUseNnue());
        QVERIFY(reloaded.builtinNnuePath().isEmpty());
    }

    void testMainWindowMenuAndPersistence() {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString configPath = tempDir.filePath(QStringLiteral("chessGui.conf"));

        {
            MainWindow window(nullptr, configPath);
            QAction *builtinAction = window.configureBuiltinEngineAction();
            QVERIFY(builtinAction != nullptr);
            QCOMPARE(builtinAction->text(), QStringLiteral("Built-in Engine..."));

            QVERIFY(!window.gameController()->isUsingBuiltinEngine());
            QVERIFY(window.loadBuiltinEngine());
            QTRY_VERIFY_WITH_TIMEOUT(window.gameController()->isEngineConnected(), 2000);
            QVERIFY(window.gameController()->isUsingBuiltinEngine());
            QVERIFY(window.config().useBuiltinEngine());
            QVERIFY(window.engineOutputWidget()->engineName().startsWith(
                QStringLiteral("ChessGui Engine")));

            // Load a short game and confirm Analyze Game is enabled with the built-in engine.
            QVERIFY(window.loadPgnContent(QStringLiteral("1. e4 e5 2. Nf3 Nc6 *")));
            QVERIFY(window.analyzeGameAction()->isEnabled());

            QAction *uciOptionsAction =
                window.findChild<QAction *>(QStringLiteral("uciOptionsAction"));
            QVERIFY(uciOptionsAction != nullptr);
            QVERIFY(uciOptionsAction->isEnabled());
        }

        // Reopen with the same config file: built-in engine must auto-activate.
        {
            MainWindow reopened(nullptr, configPath);
            QTRY_VERIFY_WITH_TIMEOUT(reopened.gameController()->isEngineConnected(), 2000);
            QVERIFY(reopened.gameController()->isUsingBuiltinEngine());
        }
    }

    void testGoNodesAndPonderAndStrongClock() {
        // Strong mode scales past the old 2500/5000 ms caps on long clocks.
        const auto longCfg = BuiltinEngineWorker::configForDifficulty(
            ComputerGameSettings::BuiltinDifficulty::Strong, 600000, 5000);
        QVERIFY(longCfg.softMilliseconds > 2500);
        QVERIFY(longCfg.maxMilliseconds > 5000);
        QVERIFY(longCfg.maxMilliseconds <= 600000 / 4);

        // Short clock still stays bounded by remaining / 4.
        const auto shortCfg = BuiltinEngineWorker::configForDifficulty(
            ComputerGameSettings::BuiltinDifficulty::Strong, 800, 0);
        QVERIFY(shortCfg.maxMilliseconds <= 200);
        QVERIFY(shortCfg.softMilliseconds <= shortCfg.maxMilliseconds);

        // Hash ceiling raised to 4096 MB in AppConfig and BuiltinEngine.
        QCOMPARE(BuiltinEngine::MaxHashMegabytes, 4096);
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        AppConfig config(tempDir.filePath(QStringLiteral("chessGui.conf")));
        config.setBuiltinHashMb(1024);
        QCOMPARE(config.builtinHashMb(), 1024);
        config.setBuiltinHashMb(99999);
        QCOMPARE(config.builtinHashMb(), 4096);

        BuiltinEngine engine;
        engine.setThreads(1);
        QVERIFY(engine.startEngine());
        QTRY_COMPARE_WITH_TIMEOUT(engine.state(), EngineBackend::State::Ready, 2000);

        // Move Overhead reduces the usable clock budget in Strong mode.
        const auto noOverhead = BuiltinEngineWorker::configForDifficulty(
            ComputerGameSettings::BuiltinDifficulty::Strong, 4000, 0, 0);
        const auto withOverhead = BuiltinEngineWorker::configForDifficulty(
            ComputerGameSettings::BuiltinDifficulty::Strong, 4000, 0, 1000);
        QVERIFY(withOverhead.maxMilliseconds < noOverhead.maxMilliseconds);

        // Verify go nodes <N> completes cleanly.
        {
            QSignalSpy bestMoveSpy(&engine, &EngineBackend::bestMoveReceived);
            QSignalSpy logSpy(&engine, &EngineBackend::rawLineReceived);
            engine.sendPosition();
            engine.sendRawCommand(QStringLiteral("go nodes 2000"));
            QTRY_VERIFY_WITH_TIMEOUT(bestMoveSpy.count() >= 1, 5000);
            const QString best = bestMoveSpy.last().at(0).toString();
            QVERIFY(!best.isEmpty() && best != QStringLiteral("(none)"));
            bool sawHashfull = false;
            for (const QList<QVariant> &entry : logSpy) {
                if (entry.at(0).toString().contains(QStringLiteral(" hashfull "))) {
                    sawHashfull = true;
                    break;
                }
            }
            QVERIFY(sawHashfull);
        }

        // Verify go infinite on a terminal position waits for stop before bestmove.
        {
            QSignalSpy analysisSpy(&engine, &EngineBackend::analysisUpdated);
            QSignalSpy bestMoveSpy(&engine, &EngineBackend::bestMoveReceived);
            engine.sendPosition(QString(), {QStringLiteral("f2f3"), QStringLiteral("e7e5"),
                                            QStringLiteral("g2g4"), QStringLiteral("d8h4")});
            engine.sendRawCommand(QStringLiteral("go infinite"));
            QTRY_VERIFY_WITH_TIMEOUT(analysisSpy.count() >= 1, 2000);
            QTest::qWait(50);
            QCOMPARE(bestMoveSpy.count(), 0);
            engine.sendRawCommand(QStringLiteral("stop"));
            QTRY_VERIFY_WITH_TIMEOUT(bestMoveSpy.count() >= 1, 2000);
            QCOMPARE(bestMoveSpy.last().at(0).toString(), QStringLiteral("(none)"));
        }

        // Verify go ponder on a terminal position waits for ponderhit before bestmove.
        {
            QSignalSpy analysisSpy(&engine, &EngineBackend::analysisUpdated);
            QSignalSpy bestMoveSpy(&engine, &EngineBackend::bestMoveReceived);
            engine.sendPosition(QStringLiteral("7k/5Q2/6K1/8/8/8/8/8 b - - 0 1"));
            engine.sendRawCommand(QStringLiteral("go ponder wtime 400 btime 400"));
            QTRY_VERIFY_WITH_TIMEOUT(analysisSpy.count() >= 1, 2000);
            QTest::qWait(50);
            QCOMPARE(bestMoveSpy.count(), 0);
            engine.sendRawCommand(QStringLiteral("ponderhit"));
            QTRY_VERIFY_WITH_TIMEOUT(bestMoveSpy.count() >= 1, 2000);
            QCOMPARE(bestMoveSpy.last().at(0).toString(), QStringLiteral("(none)"));
        }

        // Verify go ponder keeps running until ponderhit triggers the clock.
        {
            QSignalSpy analysisSpy(&engine, &EngineBackend::analysisUpdated);
            QSignalSpy bestMoveSpy(&engine, &EngineBackend::bestMoveReceived);
            engine.sendPosition();
            engine.sendRawCommand(
                QStringLiteral("go ponder wtime 400 btime 400 winc 0 binc 0"));
            QTRY_VERIFY_WITH_TIMEOUT(analysisSpy.count() >= 1, 5000);
            QCOMPARE(bestMoveSpy.count(), 0);
            engine.sendRawCommand(QStringLiteral("ponderhit"));
            QTRY_VERIFY_WITH_TIMEOUT(bestMoveSpy.count() >= 1, 5000);
            const QString best = bestMoveSpy.last().at(0).toString();
            QVERIFY(!best.isEmpty() && best != QStringLiteral("(none)"));
        }
    }
};

QTEST_MAIN(BuiltinEngineTest)
#include "builtinengine_test.moc"
