//
// Unit tests for the clean-room Stockfish 16 HalfKAv2_hm NNUE reader and
// incremental evaluator.
//

#include <QtTest/QtTest>

#include <QTemporaryFile>

#include "fastboard.h"
#include "heuristiceval.h"
#include "nnue.h"
#include "rules.h"
#include "uciparser.h"

class NnueTest : public QObject {
    Q_OBJECT

private slots:
    void testInvalidFileIsRejected();
    void testLoadAndEvaluateReferencePositions();
    void testColorSymmetry();
    void testIncrementalUpdateMatchesFullRefresh();
    void testSearchWithActiveNetwork();
};

void NnueTest::testInvalidFileIsRejected() {
    Nnue::Network net;
    QString error;
    QVERIFY(!net.loadFromFile(QStringLiteral("/nonexistent/path/bad.nnue"), &error));
    QVERIFY(!net.isLoaded());
    QVERIFY(!error.isEmpty());

    QTemporaryFile bogus;
    QVERIFY(bogus.open());
    bogus.write("not a valid nnue file", 21);
    bogus.flush();
    QVERIFY(!net.loadFromFile(bogus.fileName(), &error));
    QVERIFY(!net.isLoaded());
    QVERIFY(!error.isEmpty());
}

void NnueTest::testLoadAndEvaluateReferencePositions() {
    const QString path = Nnue::findDefaultNetworkPath();
    if (path.isEmpty()) {
        QSKIP("Stockfish 16 NNUE file not present (CHESSGUI_DOWNLOAD_NNUE=OFF).");
    }

    Nnue::Network net;
    QString error;
    QVERIFY2(net.loadFromFile(path, &error), qPrintable(error));
    QVERIFY(net.isLoaded());
    QVERIFY(!net.description().isEmpty());

    // Starting position: slight White advantage (~+10..+80 cp).
    Rules start;
    const int startCp = net.evaluateRules(start);
    qDebug() << "SF16 NNUE starting position cp:" << startCp;
    QVERIFY2(startCp > -50 && startCp < 100,
             qPrintable(QStringLiteral("Unexpected start cp: %1").arg(startCp)));

    // White up a clean queen: strongly positive.
    Rules whiteUpQueen;
    QVERIFY(whiteUpQueen.loadFen(
        QStringLiteral("rnb1kbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1")));
    const int whiteQueenCp = net.evaluateRules(whiteUpQueen);
    qDebug() << "SF16 NNUE White up a queen cp:" << whiteQueenCp;
    QVERIFY2(whiteQueenCp > 600,
             qPrintable(QStringLiteral("Unexpected whiteUpQueen cp: %1").arg(whiteQueenCp)));

    // Black up a clean queen: strongly negative.
    Rules blackUpQueen;
    QVERIFY(blackUpQueen.loadFen(
        QStringLiteral("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNB1KBNR b KQkq - 0 1")));
    const int blackQueenCp = net.evaluateRules(blackUpQueen);
    qDebug() << "SF16 NNUE Black up a queen cp:" << blackQueenCp;
    QVERIFY2(blackQueenCp < -600,
             qPrintable(QStringLiteral("Unexpected blackUpQueen cp: %1").arg(blackQueenCp)));
}

void NnueTest::testColorSymmetry() {
    const QString path = Nnue::findDefaultNetworkPath();
    if (path.isEmpty()) {
        QSKIP("Stockfish 16 NNUE file not present.");
    }

    Nnue::Network net;
    QVERIFY(net.loadFromFile(path));

    // Vertically mirrored, color-swapped positions must evaluate to the exact
    // opposite centipawn score.
    Rules whitePos;
    QVERIFY(whitePos.loadFen(
        QStringLiteral("r1bqk2r/pppp1ppp/2n2n2/2b1p3/2B1P3/5N2/PPPP1PPP/RNBQK2R w KQkq - 4 4")));
    Rules blackPos;
    QVERIFY(blackPos.loadFen(
        QStringLiteral("rnbqk2r/pppp1ppp/5n2/2b1p3/2B1P3/2N2N2/PPPP1PPP/R1BQK2R b KQkq - 4 4")));

    const int whiteCp = net.evaluateRules(whitePos);
    const int blackCp = net.evaluateRules(blackPos);
    QCOMPARE(whiteCp, -blackCp);
}

void NnueTest::testIncrementalUpdateMatchesFullRefresh() {
    const QString path = Nnue::findDefaultNetworkPath();
    if (path.isEmpty()) {
        QSKIP("Stockfish 16 NNUE file not present.");
    }

    Nnue::Network net;
    QVERIFY(net.loadFromFile(path));

    // Exercise normal moves, captures, kingside/queenside castling, en passant,
    // king moves, and promotions (both quiet and capture).
    struct Case {
        const char *fen;
        const char *uci;
    };
    const Case cases[] = {
        // Quiet pawn push
        {"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1", "e2e4"},
        // Capture
        {"rnbqkbnr/ppp1pppp/8/3p4/4P3/8/PPPP1PPP/RNBQKBNR w KQkq d6 0 2", "e4d5"},
        // En passant capture
        {"rnbqkbnr/ppp1p1pp/8/3pPp2/8/8/PPPP1PPP/RNBQKBNR w KQkq f6 0 3", "e5f6"},
        // White kingside castling
        {"r3k2r/pppppppp/8/8/8/8/PPPPPPPP/R3K2R w KQkq - 0 1", "e1g1"},
        // White queenside castling
        {"r3k2r/pppppppp/8/8/8/8/PPPPPPPP/R3K2R w KQkq - 0 1", "e1c1"},
        // Black kingside castling
        {"r3k2r/pppppppp/8/8/8/8/PPPPPPPP/R3K2R b KQkq - 0 1", "e8g8"},
        // Black queenside castling
        {"r3k2r/pppppppp/8/8/8/8/PPPPPPPP/R3K2R b KQkq - 0 1", "e8c8"},
        // Quiet promotion
        {"4k3/P7/8/8/8/8/8/4K3 w - - 0 1", "a7a8q"},
        // Capture underpromotion
        {"1n2k3/P7/8/8/8/8/8/4K3 w - - 0 1", "a7b8n"},
        // King move crossing the horizontal mirror boundary (d1 -> e1)
        {"4k3/8/8/8/8/8/8/3K4 w - - 0 1", "d1e1"},
    };

    for (const Case &c : cases) {
        Rules rules;
        QVERIFY2(rules.loadFen(QString::fromLatin1(c.fen)), c.fen);
        const auto parsedMove = UciParser::parseMove(QString::fromLatin1(c.uci));
        QVERIFY2(parsedMove.has_value(), c.uci);

        HeuristicSearch::FastBoard board =
            HeuristicSearch::FastBoard::fromRules(rules);
        Nnue::Accumulator rootAcc;
        net.refreshAccumulator(board, rootAcc);

        const auto movingColor =
            static_cast<HeuristicSearch::FastColor>(board.sideToMove);
        const HeuristicSearch::FastMove fastMove =
            HeuristicSearch::toFastMove(*parsedMove);
        HeuristicSearch::FastUndo undo;
        QVERIFY2(board.makeMove(fastMove, undo), c.uci);

        const Nnue::DirtyUpdate update =
            Nnue::buildDirtyUpdate(fastMove, undo, movingColor);
        Nnue::Accumulator incrementalAcc;
        net.updateAccumulator(board, rootAcc, update, incrementalAcc);

        Nnue::Accumulator refreshedAcc;
        net.refreshAccumulator(board, refreshedAcc);

        QCOMPARE(incrementalAcc.values, refreshedAcc.values);
        QCOMPARE(incrementalAcc.psqt, refreshedAcc.psqt);
        QCOMPARE(net.evaluateFromAccumulator(board, incrementalAcc),
                 net.evaluateFromAccumulator(board, refreshedAcc));
    }
}

void NnueTest::testSearchWithActiveNetwork() {
    const QString path = Nnue::findDefaultNetworkPath();
    if (path.isEmpty()) {
        QSKIP("Stockfish 16 NNUE file not present.");
    }

    QVERIFY(Nnue::loadActiveNetwork(path));
    QVERIFY(Nnue::activeNetwork() != nullptr);

    // Mate in 1 is still found cleanly with NNUE active.
    Rules mateInOne;
    QVERIFY(mateInOne.loadFen(
        QStringLiteral("6k1/5ppp/8/8/8/8/5PPP/4R1K1 w - - 0 1")));
    const HeuristicEval::SearchResult mateResult =
        HeuristicEval::search(mateInOne, 3, 2);
    QVERIFY(mateResult.mateIn.has_value());
    QCOMPARE(*mateResult.mateIn, 1);
    QVERIFY(mateResult.bestMove.has_value());
    QCOMPARE(UciParser::toUciMove(mateResult.bestMove->from,
                                  mateResult.bestMove->to,
                                  mateResult.bestMove->promotion),
             QStringLiteral("e1e8"));

    // Multi-ply search on the starting position returns a valid move and reasonable score.
    Rules start;
    const HeuristicEval::SearchResult startResult =
        HeuristicEval::search(start, 4, 4);
    QVERIFY(startResult.bestMove.has_value());
    QVERIFY(start.isValidMove(*startResult.bestMove));
    QVERIFY(startResult.centipawns > -150 && startResult.centipawns < 150);

    Nnue::unloadActiveNetwork();
    QVERIFY(Nnue::activeNetwork() == nullptr);
}

QTEST_GUILESS_MAIN(NnueTest)
#include "nnue_test.moc"
