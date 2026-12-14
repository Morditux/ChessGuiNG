//
// Unit tests for the clean-room Stockfish 16 HalfKAv2_hm NNUE reader and
// incremental evaluator.
//

#include <QtTest/QtTest>

#include <QTemporaryFile>

#include <cstring>

#include "fastboard.h"
#include "heuristiceval.h"
#include "nnue.h"
#include "rules.h"
#include "uciparser.h"

class NnueTest : public QObject {
    Q_OBJECT

private slots:
    void testInvalidFileIsRejected();
    void testSyntheticNetworkLazySearchAndNullMove();
    void testLoadAndEvaluateReferencePositions();
    void testColorSymmetry();
    void testIncrementalUpdateMatchesFullRefresh();
    void testFinnyTableAndFusedPerspectiveMatchFullRefresh();
    void testSimdBackendAndMultiPlySearch();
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

void NnueTest::testSyntheticNetworkLazySearchAndNullMove() {
    // Build a small deterministic valid Stockfish 16 HalfKAv2_hm .nnue file so
    // incremental accumulator updates, FinnyTable, and zero-copy null-move
    // indirection are always exercised even when CHESSGUI_DOWNLOAD_NNUE=OFF.
    QTemporaryFile synthFile;
    QVERIFY(synthFile.open());

    auto writeU32 = [&synthFile](std::uint32_t v) {
        char buf[4] = {
            static_cast<char>(v & 0xFFu),
            static_cast<char>((v >> 8) & 0xFFu),
            static_cast<char>((v >> 16) & 0xFFu),
            static_cast<char>((v >> 24) & 0xFFu),
        };
        return synthFile.write(buf, 4) == 4;
    };
    auto writeLeb128Small = [&synthFile, &writeU32](std::size_t count,
                                                    std::uint32_t seed) {
        static constexpr char Magic[] = "COMPRESSED_LEB128";
        if (synthFile.write(Magic, 17) != 17 ||
            !writeU32(static_cast<std::uint32_t>(count))) {
            return false;
        }
        // Single-byte signed LEB128 values in [-64, 63] have MSB=0.
        QByteArray chunk(65536, '\0');
        std::size_t written = 0;
        std::uint32_t state = seed;
        while (written < count) {
            const std::size_t n =
                std::min<std::size_t>(static_cast<std::size_t>(chunk.size()),
                                      count - written);
            char *dst = chunk.data();
            for (std::size_t i = 0; i < n; ++i) {
                state = state * 1664525u + 1013904223u;
                const int val = static_cast<int>((state >> 26) & 31u) - 16; // [-16, 15]
                dst[i] = static_cast<char>(val & 0x7F);
            }
            if (synthFile.write(dst, static_cast<qint64>(n)) !=
                static_cast<qint64>(n)) {
                return false;
            }
            written += n;
        }
        return true;
    };

    QVERIFY(writeU32(Nnue::ExpectedVersion));
    QVERIFY(writeU32(0u));
    const QByteArray desc("synthetic-test");
    QVERIFY(writeU32(static_cast<std::uint32_t>(desc.size())));
    QCOMPARE(synthFile.write(desc), desc.size());
    QVERIFY(writeU32(Nnue::ExpectedFeatureHash));

    QVERIFY(writeLeb128Small(Nnue::L1, 1u));
    QVERIFY(writeLeb128Small(
        static_cast<std::size_t>(Nnue::InputDimensions) * Nnue::L1, 2u));
    QVERIFY(writeLeb128Small(
        static_cast<std::size_t>(Nnue::InputDimensions) * Nnue::PsqtBuckets, 3u));

    const QByteArray zeroFc0Bias(Nnue::L2Padded * 4, '\0');
    const QByteArray onesFc0W(Nnue::L2Padded * Nnue::L1, '\x01');
    const QByteArray zeroFc1Bias(Nnue::L3 * 4, '\0');
    const QByteArray onesFc1W(Nnue::L3 * Nnue::L2Input, '\x01');
    const QByteArray onesFc2W(Nnue::L3, '\x01');
    for (int s = 0; s < Nnue::LayerStacks; ++s) {
        QVERIFY(writeU32(Nnue::ExpectedStackHash));
        QCOMPARE(synthFile.write(zeroFc0Bias), zeroFc0Bias.size());
        QCOMPARE(synthFile.write(onesFc0W), onesFc0W.size());
        QCOMPARE(synthFile.write(zeroFc1Bias), zeroFc1Bias.size());
        QCOMPARE(synthFile.write(onesFc1W), onesFc1W.size());
        QVERIFY(writeU32(0u)); // fc2Bias
        QCOMPARE(synthFile.write(onesFc2W), onesFc2W.size());
    }
    QVERIFY(synthFile.flush());

    QString error;
    QVERIFY2(Nnue::loadActiveNetwork(synthFile.fileName(), &error),
             qPrintable(error));
    QVERIFY(Nnue::activeNetwork() != nullptr);

    // Search a rich tactical position at depth 6 (exercises NMP null-moves,
    // king moves, captures, promotions, and lazy accumulator chains) and
    // verify strict single-threaded determinism.
    Rules kiwipete;
    QVERIFY(kiwipete.loadFen(QStringLiteral(
        "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1")));

    HeuristicEval::SearchLimits limits;
    limits.singleThreaded = true;
    limits.maxThreads = 1;
    limits.useNnue = true;

    HeuristicEval::clearSearchCache();
    const auto r1 = HeuristicEval::search(kiwipete, 6, 4, limits);
    HeuristicEval::clearSearchCache();
    const auto r2 = HeuristicEval::search(kiwipete, 6, 4, limits);

    QVERIFY(r1.bestMove.has_value());
    QVERIFY(kiwipete.isValidMove(*r1.bestMove));
    QCOMPARE(r1.nodes, r2.nodes);
    QCOMPARE(r1.centipawns, r2.centipawns);
    QVERIFY(r2.bestMove.has_value());
    QCOMPARE(UciParser::toUciMove(r1.bestMove->from, r1.bestMove->to,
                                  r1.bestMove->promotion),
             UciParser::toUciMove(r2.bestMove->from, r2.bestMove->to,
                                  r2.bestMove->promotion));

    Nnue::unloadActiveNetwork();
    QVERIFY(Nnue::activeNetwork() == nullptr);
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

void NnueTest::testFinnyTableAndFusedPerspectiveMatchFullRefresh() {
    const QString path = Nnue::findDefaultNetworkPath();
    if (path.isEmpty()) {
        QSKIP("Stockfish 16 NNUE file not present.");
    }

    Nnue::Network net;
    QVERIFY(net.loadFromFile(path));

    Rules rules;
    QVERIFY(rules.loadFen(QStringLiteral(
        "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1")));
    HeuristicSearch::FastBoard pos = HeuristicSearch::FastBoard::fromRules(rules);

    Nnue::FinnyTable finny;
    Nnue::Accumulator cachedAcc;
    net.refreshPerspectiveWithCache(pos, 0, cachedAcc, finny);
    net.refreshPerspectiveWithCache(pos, 1, cachedAcc, finny);

    Nnue::Accumulator refAcc;
    net.refreshAccumulator(pos, refAcc);
    QCOMPARE(cachedAcc.values, refAcc.values);
    QCOMPARE(cachedAcc.psqt, refAcc.psqt);

    // Exercise king moves across buckets, across horizontal mirror boundary
    // (d1 <-> e1), castling, and FinnyTable cache hits/diffs, verifying
    // FinnyTable + fused updatePerspective stay bit-exact with refreshPerspective.
    const char *uciSeq[] = {
        "e1g1", "e8c8", "f1e1", "d8e8", "g1f1", "c8d8", "f1g1", "d8c8"};
    for (const char *uci : uciSeq) {
        const auto parsed = UciParser::parseMove(QString::fromLatin1(uci));
        QVERIFY(parsed.has_value());
        const HeuristicSearch::FastMove fm = HeuristicSearch::toFastMove(*parsed);
        const auto movingColor =
            static_cast<HeuristicSearch::FastColor>(pos.sideToMove);
        HeuristicSearch::FastUndo undo;
        QVERIFY(pos.makeMove(fm, undo));
        const Nnue::DirtyUpdate update =
            Nnue::buildDirtyUpdate(fm, undo, movingColor);

        Nnue::Accumulator nextAcc;
        for (int p = 0; p < 2; ++p) {
            if (update.kingMoved[p]) {
                net.refreshPerspectiveWithCache(pos, p, nextAcc, finny);
            } else {
                net.updatePerspective(pos.kingSq[p], p, cachedAcc, update,
                                      nextAcc);
            }
        }
        net.refreshAccumulator(pos, refAcc);
        QVERIFY2(nextAcc.values == refAcc.values, uci);
        QVERIFY2(nextAcc.psqt == refAcc.psqt, uci);
        cachedAcc = nextAcc;
    }
}

void NnueTest::testSimdBackendAndMultiPlySearch() {
    const char *backend = Nnue::activeSimdBackend();
    QVERIFY(backend != nullptr);
    QVERIFY(std::strlen(backend) > 0);
#if defined(__x86_64__) || defined(_M_X64)
#if defined(__GNUC__) || defined(__clang__)
    if (__builtin_cpu_supports("avx2")) {
        QCOMPARE(QString::fromLatin1(backend), QStringLiteral("AVX2"));
    }
#endif
#endif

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
        HeuristicEval::search(start, 6, 4);
    QVERIFY(startResult.bestMove.has_value());
    QVERIFY(start.isValidMove(*startResult.bestMove));
    QVERIFY(startResult.centipawns > -150 && startResult.centipawns < 150);

    Nnue::unloadActiveNetwork();
    QVERIFY(Nnue::activeNetwork() == nullptr);
}

QTEST_GUILESS_MAIN(NnueTest)
#include "nnue_test.moc"
