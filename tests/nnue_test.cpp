//
// Unit tests for the clean-room Stockfish 16 HalfKAv2_hm NNUE reader and
// incremental evaluator.
//

#include <QtTest/QtTest>

#include <QTemporaryFile>

#include <cstring>

#include "fastboard.h"
#include "heuristiceval.h"
#include "heuristicsearch.h"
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
    void testSimdBackendsBitExact();
    void testMergedLazyUpdatesAndFinnyDualStore();
    void testEndgameGuardsAndRule50DampingInNnueSearch();
    void testTtIsolatesNnueAndClassicalModes();
    void testTtStaticEvalHalfmoveScalingConsistency();
};

namespace {

bool buildSyntheticNnueFile(QTemporaryFile &synthFile, bool extremeFc0Bias = false) {
    if (!synthFile.open()) {
        return false;
    }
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

    if (!writeU32(Nnue::ExpectedVersion) || !writeU32(0u)) {
        return false;
    }
    const QByteArray desc("synthetic-test");
    if (!writeU32(static_cast<std::uint32_t>(desc.size())) ||
        synthFile.write(desc) != desc.size() ||
        !writeU32(Nnue::ExpectedFeatureHash)) {
        return false;
    }

    if (!writeLeb128Small(Nnue::L1, 1u) ||
        !writeLeb128Small(
            static_cast<std::size_t>(Nnue::InputDimensions) * Nnue::L1, 2u) ||
        !writeLeb128Small(
            static_cast<std::size_t>(Nnue::InputDimensions) * Nnue::PsqtBuckets, 3u)) {
        return false;
    }

    std::array<std::int32_t, Nnue::L2Padded> fc0Bias{};
    if (extremeFc0Bias) {
        // Cover negative, zero, positive, int16-boundary and saturated fc0Out values
        // so vectorized SqrClippedReLU || ClippedReLU is tested across every edge case.
        fc0Bias = {-50000, -32768, -12000, -4096, -512, -1, 0, 1,
                   512, 4096, 8191, 8192, 12000, 32767, 50000, 2048};
    }

    QByteArray fc0W(Nnue::L2Padded * Nnue::L1, '\x01');
    QByteArray fc1W(Nnue::L3 * Nnue::L2Input, '\x01');
    QByteArray fc2W(Nnue::L3, '\x01');
    if (extremeFc0Bias) {
        std::uint32_t s = 42u;
        for (char &b : fc0W) {
            s = s * 1664525u + 1013904223u;
            b = static_cast<char>(static_cast<int>((s >> 24) & 31u) - 16);
        }
        for (char &b : fc1W) {
            s = s * 1664525u + 1013904223u;
            b = static_cast<char>(static_cast<int>((s >> 24) & 31u) - 16);
        }
        for (char &b : fc2W) {
            s = s * 1664525u + 1013904223u;
            b = static_cast<char>(static_cast<int>((s >> 24) & 31u) - 16);
        }
    }
    const QByteArray zeroFc1Bias(Nnue::L3 * 4, '\0');

    for (int s = 0; s < Nnue::LayerStacks; ++s) {
        if (!writeU32(Nnue::ExpectedStackHash)) {
            return false;
        }
        for (std::int32_t b : fc0Bias) {
            if (!writeU32(static_cast<std::uint32_t>(b))) {
                return false;
            }
        }
        if (synthFile.write(fc0W) != fc0W.size() ||
            synthFile.write(zeroFc1Bias) != zeroFc1Bias.size() ||
            synthFile.write(fc1W) != fc1W.size() ||
            !writeU32(0u) ||
            synthFile.write(fc2W) != fc2W.size()) {
            return false;
        }
    }
    return synthFile.flush();
}

} // namespace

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

    // Guard against king-bucket mirroring and OutputScale scaling regressions
    // (which can cancel out on the starting position while corrupting openings
    // and endgames).
    auto evalFen = [&net](const char *fen) {
        Rules r;
        if (!r.loadFen(QString::fromLatin1(fen))) {
            qFatal("Invalid FEN in NnueTest: %s", fen);
        }
        return net.evaluateRules(r);
    };
    const int after1e4 = evalFen("rnbqkbnr/pppppppp/8/8/4P3/8/PPPP1PPP/RNBQKBNR b KQkq - 0 1");
    const int after1g4 = evalFen("rnbqkbnr/pppppppp/8/8/6P1/8/PPPPPP1P/RNBQKBNR b KQkq - 0 1");
    const int bongcloud = evalFen("rnbqkbnr/pppp1ppp/8/4p3/4P3/8/PPPPKPPP/RNBQ1BNR b kq - 1 2");
    const int kpkWin = evalFen("3k4/8/4K3/4P3/8/8/8/8 w - - 0 1");
    const int kpkDraw = evalFen("8/8/8/4k3/8/4K3/4P3/8 w - - 0 1");
    const int wrongBishop = evalFen("7k/8/8/8/8/8/7P/5B1K w - - 0 1");

    QVERIFY2(after1e4 > after1g4 + 50,
             qPrintable(QStringLiteral("1.e4 (%1) should far outperform 1.g4 (%2)")
                            .arg(after1e4).arg(after1g4)));
    QVERIFY2(bongcloud < -80,
             qPrintable(QStringLiteral("1.e4 e5 2.Ke2 should be bad for White: %1").arg(bongcloud)));
    QVERIFY2(kpkWin > 500,
             qPrintable(QStringLiteral("Winning KPK endgame should score > +500: %1").arg(kpkWin)));
    QVERIFY2(std::abs(kpkDraw) < 80,
             qPrintable(QStringLiteral("Drawn KPK endgame should score near 0: %1").arg(kpkDraw)));
    QVERIFY2(std::abs(wrongBishop) < 100,
             qPrintable(QStringLiteral("Wrong-colored bishop + rook pawn should be drawn: %1")
                            .arg(wrongBishop)));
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
        QString expected;
        if (Nnue::isSimdBackendSupported(Nnue::SimdBackend::Avx512Vnni)) {
            expected = QStringLiteral("AVX-512-VNNI");
        } else if (Nnue::isSimdBackendSupported(Nnue::SimdBackend::Avx512)) {
            expected = QStringLiteral("AVX-512");
        } else {
            expected = QStringLiteral("AVX2");
        }
        QCOMPARE(QString::fromLatin1(backend), expected);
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

void NnueTest::testSimdBackendsBitExact() {
    const char *fens[] = {
        "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
        "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
        "r1bqk2r/pppp1ppp/2n2n2/2b1p3/2B1P3/5N2/PPPP1PPP/RNBQK2R b KQkq - 4 4",
        "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1",
        "rnbq1k1r/pp1Pbppp/2p5/8/2B5/8/PPP1NnPP/RNBQK2R w KQ - 1 8",
    };
    const Nnue::SimdBackend allBackends[] = {
        Nnue::SimdBackend::Scalar,
        Nnue::SimdBackend::Sse41,
        Nnue::SimdBackend::Avx2,
        Nnue::SimdBackend::Avx512,
        Nnue::SimdBackend::Avx512Vnni,
        Nnue::SimdBackend::Neon,
    };

    auto verifyNetwork = [&](const Nnue::Network &net) {
        for (const char *fen : fens) {
            Rules rules;
            QVERIFY2(rules.loadFen(QString::fromLatin1(fen)), fen);
            const HeuristicSearch::FastBoard pos =
                HeuristicSearch::FastBoard::fromRules(rules);
            const int scalarScore =
                net.evaluateBoardWithBackend(pos, Nnue::SimdBackend::Scalar);
            const int autoScore = net.evaluateBoard(pos);
            QCOMPARE(autoScore, scalarScore);

            for (const Nnue::SimdBackend backend : allBackends) {
                if (!Nnue::isSimdBackendSupported(backend)) {
                    continue;
                }
                QCOMPARE(net.evaluateBoardWithBackend(pos, backend), scalarScore);
            }
        }

        // Incremental move sequences covering quiet moves, captures,
        // promotions, en passant, castling, king moves and null move: verify
        // accumulator values, PSQT and evaluation match a full refresh and the
        // scalar backend at every single step.
        struct SeqTest {
            const char *fen;
            std::vector<const char *> moves;
            bool includeNullMove;
        };
        const SeqTest sequences[] = {
            // Opening + castling + capture + king move
            {"r1bqk2r/pppp1ppp/2n2n2/2b1p3/2B1P3/5N2/PPPP1PPP/RNBQK2R w KQkq - 4 4",
             {"e1g1", "e8g8", "c2c3", "d7d5", "e4d5", "f6d5", "f1e1", "g8h8"},
             true},
            // En passant capture
            {"rnbqkbnr/ppp1p1pp/8/3pPp2/8/8/PPPP1PPP/RNBQKBNR w KQkq f6 0 3",
             {"e5f6", "g8f6", "d2d4", "c7c5"},
             false},
            // Underpromotion & queen promotion with capture
            {"3r4/2P3k1/8/8/8/8/6p1/4K2R w K - 0 1",
             {"c7d8q", "g2g1n", "e1d2", "g7f7"},
             false},
            // Castling queenside
            {"r3k2r/pppq1ppp/2n1bn2/3pp3/1b2P3/2NPBP2/PPPQ2PP/R3K2R w KQkq - 0 10",
             {"e1c1", "e8c8", "a2a3", "b4c3", "d2c3"},
             true},
        };

        for (const SeqTest &seq : sequences) {
            Rules rules;
            QVERIFY2(rules.loadFen(QString::fromLatin1(seq.fen)), seq.fen);
            HeuristicSearch::FastBoard pos =
                HeuristicSearch::FastBoard::fromRules(rules);
            Nnue::Accumulator incAcc;
            net.refreshAccumulator(pos, incAcc);

            auto checkStep = [&](const HeuristicSearch::FastBoard &board,
                                 const Nnue::Accumulator &acc) {
                Nnue::Accumulator refAcc;
                net.refreshAccumulator(board, refAcc);
                QCOMPARE(acc.values, refAcc.values);
                QCOMPARE(acc.psqt, refAcc.psqt);
                const int incScore = net.evaluateFromAccumulator(board, acc);
                const int scalarScore =
                    net.evaluateBoardWithBackend(board, Nnue::SimdBackend::Scalar);
                QCOMPARE(incScore, scalarScore);
                for (const Nnue::SimdBackend backend : allBackends) {
                    if (!Nnue::isSimdBackendSupported(backend)) {
                        continue;
                    }
                    QCOMPARE(net.evaluateBoardWithBackend(board, backend),
                             scalarScore);
                }
            };

            checkStep(pos, incAcc);

            for (const char *uci : seq.moves) {
                const auto parsed = UciParser::parseMove(QString::fromLatin1(uci));
                QVERIFY2(parsed.has_value(), uci);
                const HeuristicSearch::FastColor mover =
                    static_cast<HeuristicSearch::FastColor>(pos.sideToMove);
                const HeuristicSearch::FastMove fmove =
                    HeuristicSearch::toFastMove(*parsed);
                HeuristicSearch::FastUndo undo;
                QVERIFY2(pos.makeMove(fmove, undo), uci);
                const Nnue::DirtyUpdate upd =
                    Nnue::buildDirtyUpdate(fmove, undo, mover);
                Nnue::Accumulator nextAcc;
                net.updateAccumulator(pos, incAcc, upd, nextAcc);
                incAcc = nextAcc;
                checkStep(pos, incAcc);
            }

            if (seq.includeNullMove &&
                !pos.isInCheck(static_cast<HeuristicSearch::FastColor>(pos.sideToMove))) {
                HeuristicSearch::FastNullUndo nullUndo;
                QVERIFY(pos.makeNullMove(nullUndo));
                checkStep(pos, incAcc);
                pos.unmakeNullMove(nullUndo);
                checkStep(pos, incAcc);
            }
        }
    };

    // 1. Always test an extreme synthetic network (negative/saturated fc0Out).
    QTemporaryFile synthFile;
    QVERIFY(buildSyntheticNnueFile(synthFile, /*extremeFc0Bias=*/true));
    Nnue::Network synthNet;
    QString error;
    QVERIFY2(synthNet.loadFromFile(synthFile.fileName(), &error),
             qPrintable(error));
    verifyNetwork(synthNet);

    // 2. Also test the real Stockfish 16 NNUE network when available.
    const QString realPath = Nnue::findDefaultNetworkPath();
    if (!realPath.isEmpty()) {
        Nnue::Network realNet;
        QVERIFY2(realNet.loadFromFile(realPath, &error), qPrintable(error));
        verifyNetwork(realNet);
    }
}

void NnueTest::testMergedLazyUpdatesAndFinnyDualStore() {
    QTemporaryFile synthFile;
    Nnue::Network net;
    QString error;
    const QString realPath = Nnue::findDefaultNetworkPath();
    if (!realPath.isEmpty()) {
        QVERIFY2(net.loadFromFile(realPath, &error), qPrintable(error));
    } else {
        QVERIFY(buildSyntheticNnueFile(synthFile, /*extremeFc0Bias=*/false));
        QVERIFY2(net.loadFromFile(synthFile.fileName(), &error), qPrintable(error));
    }

    // 1. Multi-ply merged updates (5 plies, no king moves, including repeated
    // piece movement and recapture so feature cancellation is exercised).
    Rules rules;
    QVERIFY(rules.loadFen(QStringLiteral(
        "r1bqk2r/pppp1ppp/2n2n2/2b1p3/2B1P3/5N2/PPPP1PPP/RNBQK2R w KQkq - 4 4")));
    HeuristicSearch::FastBoard pos = HeuristicSearch::FastBoard::fromRules(rules);

    Nnue::Accumulator rootAcc;
    net.refreshAccumulator(pos, rootAcc);
    Nnue::Accumulator seqAcc = rootAcc;

    const char *uciSeq[] = {"b1c3", "d7d6", "c3d5", "f6d5", "c4d5"};
    std::array<Nnue::DirtyUpdate, 5> updates{};
    std::array<const Nnue::DirtyUpdate *, 5> updatePtrs{};

    for (int i = 0; i < 5; ++i) {
        const auto parsed = UciParser::parseMove(QString::fromLatin1(uciSeq[i]));
        QVERIFY(parsed.has_value());
        const HeuristicSearch::FastMove fm = HeuristicSearch::toFastMove(*parsed);
        const auto movingColor =
            static_cast<HeuristicSearch::FastColor>(pos.sideToMove);
        HeuristicSearch::FastUndo undo;
        QVERIFY(pos.makeMove(fm, undo));
        updates[i] = Nnue::buildDirtyUpdate(fm, undo, movingColor);
        updatePtrs[i] = &updates[i];
        Nnue::Accumulator nextSeq;
        net.updateAccumulator(pos, seqAcc, updates[i], nextSeq);
        seqAcc = nextSeq;
    }

    Nnue::Accumulator mergedAcc;
    for (int p = 0; p < 2; ++p) {
        net.updatePerspectiveMerged(pos.kingSq[p], p, rootAcc,
                                    updatePtrs.data(), 5, mergedAcc);
    }
    Nnue::Accumulator fullRef;
    net.refreshAccumulator(pos, fullRef);

    QCOMPARE(mergedAcc.values, seqAcc.values);
    QCOMPARE(mergedAcc.psqt, seqAcc.psqt);
    QCOMPARE(mergedAcc.values, fullRef.values);
    QCOMPARE(mergedAcc.psqt, fullRef.psqt);

    // 2. FinnyTable dual-store on both small (<=8) and large (>8) board diffs
    // within the same king bucket.
    Nnue::FinnyTable finny;
    Nnue::Accumulator accA;
    net.refreshPerspectiveWithCache(pos, 0, accA, finny);
    net.refreshPerspectiveWithCache(pos, 1, accA, finny);
    QCOMPARE(accA.values, fullRef.values);
    QCOMPARE(accA.psqt, fullRef.psqt);

    // Same king squares (e1/e8) but many pieces changed (>8 feature diff -> chunked dual-store).
    Rules sparseSameKings;
    QVERIFY(sparseSameKings.loadFen(
        QStringLiteral("4k3/pp3ppp/8/8/8/8/PP3PPP/4K3 w - - 0 1")));
    const HeuristicSearch::FastBoard posB =
        HeuristicSearch::FastBoard::fromRules(sparseSameKings);
    Nnue::Accumulator accB;
    net.refreshPerspectiveWithCache(posB, 0, accB, finny);
    net.refreshPerspectiveWithCache(posB, 1, accB, finny);
    Nnue::Accumulator refB;
    net.refreshAccumulator(posB, refB);
    QCOMPARE(accB.values, refB.values);
    QCOMPARE(accB.psqt, refB.psqt);
}

void NnueTest::testEndgameGuardsAndRule50DampingInNnueSearch() {
    QTemporaryFile synthFile;
    QString error;
    const QString realPath = Nnue::findDefaultNetworkPath();
    if (!realPath.isEmpty()) {
        QVERIFY2(Nnue::loadActiveNetwork(realPath, &error), qPrintable(error));
    } else {
        QVERIFY(buildSyntheticNnueFile(synthFile, /*extremeFc0Bias=*/false));
        QVERIFY2(Nnue::loadActiveNetwork(synthFile.fileName(), &error),
                 qPrintable(error));
    }
    QVERIFY(Nnue::activeNetwork() != nullptr);

    HeuristicEval::SearchLimits limits;
    limits.singleThreaded = true;
    limits.maxThreads = 1;
    limits.useNnue = true;

    // 1. Insufficient / unforceable material (K+N+N vs K) must score 0.
    {
        Rules knnVsK;
        QVERIFY(knnVsK.loadFen(QStringLiteral("4k3/8/8/8/8/8/2NN4/4K3 w - - 0 1")));
        HeuristicEval::clearSearchCache();
        const auto res = HeuristicEval::search(knnVsK, 0, 0, limits);
        QCOMPARE(res.centipawns, 0);
    }

    // 2. Wrong-coloured bishop + rook-pawn ending (light-squared Bf1 + h2 pawn,
    // promotion square h8 is dark) must score 0 when the defending king holds
    // the corner, stay winning when the defending king is cut off far away, and
    // stay winning with the right-coloured dark-squared Bg1 + h2 pawn.
    {
        Rules wrongBishopInCorner;
        QVERIFY(wrongBishopInCorner.loadFen(
            QStringLiteral("7k/8/8/8/8/8/7P/5B1K w - - 0 1")));
        HeuristicEval::clearSearchCache();
        const auto wrongCornerRes =
            HeuristicEval::search(wrongBishopInCorner, 0, 0, limits);
        QCOMPARE(wrongCornerRes.centipawns, 0);

        Rules wrongBishopFarKing;
        QVERIFY(wrongBishopFarKing.loadFen(
            QStringLiteral("8/8/P7/1KB5/8/8/8/7k w - - 0 1")));
        HeuristicEval::clearSearchCache();
        const auto wrongFarRes =
            HeuristicEval::search(wrongBishopFarKing, 0, 0, limits);
        QVERIFY2(wrongFarRes.centipawns > 300,
                 qPrintable(QStringLiteral(
                                "Expected winning score with far defending king, got %1")
                                .arg(wrongFarRes.centipawns)));

        Rules rightBishop;
        QVERIFY(rightBishop.loadFen(
            QStringLiteral("7k/8/8/8/8/8/7P/6BK w - - 0 1")));
        HeuristicEval::clearSearchCache();
        const auto rightRes = HeuristicEval::search(rightBishop, 0, 0, limits);
        QVERIFY(rightRes.centipawns != 0);
    }

    // 3. 3-piece KPK endgame must follow KpkBitbase (win vs draw) in NNUE mode.
    {
        Rules kpkWin;
        QVERIFY(kpkWin.loadFen(QStringLiteral("8/8/8/8/8/4K3/4P3/4k3 w - - 0 1")));
        HeuristicEval::clearSearchCache();
        const auto winRes = HeuristicEval::search(kpkWin, 0, 0, limits);
        QVERIFY2(winRes.centipawns >= 400,
                 qPrintable(QStringLiteral("Expected KPK win score, got %1")
                                .arg(winRes.centipawns)));

        Rules kpkDraw;
        QVERIFY(kpkDraw.loadFen(QStringLiteral("8/8/8/4k3/4P3/4K3/8/8 b - - 0 1")));
        HeuristicEval::clearSearchCache();
        const auto drawRes = HeuristicEval::search(kpkDraw, 0, 0, limits);
        QCOMPARE(drawRes.centipawns, 0);
    }

    // 4. Rule-50 damping: eval * (200 - halfmoveClock) / 200.
    {
        Rules hm0, hm50, hm90;
        QVERIFY(hm0.loadFen(
            QStringLiteral("rnb1kbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1")));
        QVERIFY(hm50.loadFen(
            QStringLiteral("rnb1kbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 50 26")));
        QVERIFY(hm90.loadFen(
            QStringLiteral("rnb1kbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 90 46")));
        HeuristicEval::clearSearchCache();
        const int s0 = HeuristicEval::search(hm0, 0, 0, limits).centipawns;
        HeuristicEval::clearSearchCache();
        const int s50 = HeuristicEval::search(hm50, 0, 0, limits).centipawns;
        HeuristicEval::clearSearchCache();
        const int s90 = HeuristicEval::search(hm90, 0, 0, limits).centipawns;

        QCOMPARE(s50, (s0 * 150) / 200);
        QCOMPARE(s90, (s0 * 110) / 200);
        if (s0 != 0) {
            QVERIFY(std::abs(s90) < std::abs(s50));
            QVERIFY(std::abs(s50) < std::abs(s0));
        }
    }

    Nnue::unloadActiveNetwork();
}

void NnueTest::testTtIsolatesNnueAndClassicalModes() {
    QTemporaryFile synthFile;
    QString error;
    const QString realPath = Nnue::findDefaultNetworkPath();
    if (!realPath.isEmpty()) {
        QVERIFY2(Nnue::loadActiveNetwork(realPath, &error), qPrintable(error));
    } else {
        QVERIFY(buildSyntheticNnueFile(synthFile, /*extremeFc0Bias=*/false));
        QVERIFY2(Nnue::loadActiveNetwork(synthFile.fileName(), &error),
                 qPrintable(error));
    }
    QVERIFY(Nnue::activeNetwork() != nullptr);

    constexpr int TtExact = 1;
    HeuristicEval::SearchLimits nnueLimits;
    nnueLimits.singleThreaded = true;
    nnueLimits.maxThreads = 1;
    nnueLimits.useNnue = true;
    nnueLimits.preserveGeneration = true;

    HeuristicEval::SearchLimits classicalLimits = nnueLimits;
    classicalLimits.useNnue = false;

    // Verify cross-mode isolation on a non-PV child (where negamax takes TT
    // exact/lower cutoffs directly) and verify same-mode reuse succeeds.
    Rules rootPos;
    QVERIFY(rootPos.loadFen(QStringLiteral(
        "r1bqkbnr/pppp1ppp/2n5/4p3/4P3/5N2/PPPP1PPP/RNBQKB1R w KQkq - 2 3")));

    // Capture clean reference results first so we can choose a non-PV move.
    HeuristicEval::clearSearchCache();
    const auto nnueClean = HeuristicEval::search(rootPos, 4, 0, nnueLimits);
    HeuristicEval::clearSearchCache();
    const auto classicalClean =
        HeuristicEval::search(rootPos, 4, 0, classicalLimits);

    // Choose a legal move that is not the chosen PV move in either mode.
    std::optional<Rules::Move> nonPvMove;
    for (const char *uci : {"h2h3", "a2a3", "g2g3", "b2b3", "c2c3"}) {
        const auto cand = UciParser::parseMove(QString::fromLatin1(uci));
        if (cand.has_value() && cand != nnueClean.bestMove &&
            cand != classicalClean.bestMove) {
            nonPvMove = cand;
            break;
        }
    }
    QVERIFY(nonPvMove.has_value());
    Rules nonPvChild = rootPos;
    QVERIFY(nonPvChild.tryMove(*nonPvMove));

    const quint64 classicalKey = HeuristicSearch::ttKeyForPosition(rootPos, false);
    const quint64 nnueKey = HeuristicSearch::ttKeyForPosition(rootPos, true);
    QVERIFY2(classicalKey != nnueKey, "Classical and NNUE TT keys must differ");

    const quint64 childClassicalKey =
        HeuristicSearch::ttKeyForPosition(nonPvChild, false);
    const quint64 childNnueKey =
        HeuristicSearch::ttKeyForPosition(nonPvChild, true);
    QVERIFY2(childClassicalKey != childNnueKey,
             "Child classical and NNUE TT keys must differ");

    // 1. Classical TT bound on child must NOT change NNUE search at all,
    //    whereas it DOES prune h1h2 immediately in classical search.
    HeuristicEval::clearSearchCache();
    HeuristicSearch::storeTranspositionAtGeneration(
        childClassicalKey, 10, 5000, TtExact, Rules::Move{},
        HeuristicSearch::transpositionGeneration(), 5000);
    const auto nnueWithForeign =
        HeuristicEval::search(rootPos, 4, 0, nnueLimits);
    QCOMPARE(nnueWithForeign.nodes, nnueClean.nodes);
    QCOMPARE(nnueWithForeign.centipawns, nnueClean.centipawns);
    QCOMPARE(nnueWithForeign.bestMove, nnueClean.bestMove);

    HeuristicEval::clearSearchCache();
    HeuristicSearch::storeTranspositionAtGeneration(
        childClassicalKey, 10, 5000, TtExact, Rules::Move{},
        HeuristicSearch::transpositionGeneration(), 5000);
    const auto classicalWithOwn =
        HeuristicEval::search(rootPos, 4, 0, classicalLimits);
    QVERIFY2(classicalWithOwn.nodes < classicalClean.nodes,
             qPrintable(QStringLiteral("Expected classical TT cutoff: %1 < %2")
                            .arg(classicalWithOwn.nodes)
                            .arg(classicalClean.nodes)));

    // 2. NNUE TT bound on child must NOT change classical search at all,
    //    whereas it DOES prune h1h2 immediately in NNUE search.
    HeuristicEval::clearSearchCache();
    HeuristicSearch::storeTranspositionAtGeneration(
        childNnueKey, 10, 5000, TtExact, Rules::Move{},
        HeuristicSearch::transpositionGeneration(), 5000);
    const auto classicalWithForeign =
        HeuristicEval::search(rootPos, 4, 0, classicalLimits);
    QCOMPARE(classicalWithForeign.nodes, classicalClean.nodes);
    QCOMPARE(classicalWithForeign.centipawns, classicalClean.centipawns);
    QCOMPARE(classicalWithForeign.bestMove, classicalClean.bestMove);

    HeuristicEval::clearSearchCache();
    HeuristicSearch::storeTranspositionAtGeneration(
        childNnueKey, 10, 5000, TtExact, Rules::Move{},
        HeuristicSearch::transpositionGeneration(), 5000);
    const auto nnueWithOwn = HeuristicEval::search(rootPos, 4, 0, nnueLimits);
    QVERIFY2(nnueWithOwn.nodes < nnueClean.nodes,
             qPrintable(QStringLiteral("Expected NNUE TT cutoff: %1 < %2")
                            .arg(nnueWithOwn.nodes)
                            .arg(nnueClean.nodes)));

    // 3. Effective mode check: with no NNUE network loaded, useNnue=true falls
    //    back to the classical evaluator and therefore shares the classical TT.
    Nnue::unloadActiveNetwork();
    HeuristicEval::clearSearchCache();
    HeuristicSearch::storeTranspositionAtGeneration(
        childClassicalKey, 10, 5000, TtExact, Rules::Move{},
        HeuristicSearch::transpositionGeneration(), 5000);
    const auto fallbackWithClassical =
        HeuristicEval::search(rootPos, 4, 0, nnueLimits);
    QVERIFY2(fallbackWithClassical.nodes < classicalClean.nodes,
             "Fallback classical search should use classical TT key");
}

void NnueTest::testTtStaticEvalHalfmoveScalingConsistency() {
    QTemporaryFile synthFile;
    QString error;
    const QString realPath = Nnue::findDefaultNetworkPath();
    if (!realPath.isEmpty()) {
        QVERIFY2(Nnue::loadActiveNetwork(realPath, &error), qPrintable(error));
    } else {
        QVERIFY(buildSyntheticNnueFile(synthFile, /*extremeFc0Bias=*/false));
        QVERIFY2(Nnue::loadActiveNetwork(synthFile.fileName(), &error),
                 qPrintable(error));
    }
    QVERIFY(Nnue::activeNetwork() != nullptr);

    HeuristicEval::SearchLimits nnueLimits;
    nnueLimits.singleThreaded = true;
    nnueLimits.maxThreads = 1;
    nnueLimits.useNnue = true;

    // Same target position reachable at hm=0 (via capture d4xe5) and at
    // hm=50, 89, 90, 99 (via quiet move Nc3-b1).
    auto makeTarget = [](int hm) {
        Rules r;
        const bool ok = r.loadFen(QStringLiteral(
            "rnb1kbnr/pppp1ppp/8/4P3/8/8/PPP1PPPP/RNBQKBNR b KQkq - %1 %2")
                                      .arg(hm)
                                      .arg(hm / 2 + 2));
        Q_ASSERT(ok);
        return r;
    };
    auto makeParent = [](int hm) {
        Rules r;
        if (hm == 0) {
            const bool ok = r.loadFen(QStringLiteral(
                "rnb1kbnr/pppp1ppp/8/4p3/3P4/8/PPP1PPPP/RNBQKBNR w KQkq - 0 1"));
            Q_ASSERT(ok);
            return r;
        }
        const bool ok = r.loadFen(QStringLiteral(
            "rnb1kbnr/pppp1ppp/8/4P3/8/2N5/PPP1PPPP/R1BQKBNR w KQkq - %1 %2")
                                      .arg(hm - 1)
                                      .arg((hm - 1) / 2 + 2));
        Q_ASSERT(ok);
        return r;
    };

    const int clocks[] = {0, 50, 89, 90, 99};

    // Unscaled static eval of target from Black's perspective at hm=0.
    HeuristicEval::clearSearchCache();
    const int unscaled =
        HeuristicEval::search(makeTarget(0), 0, 0, nnueLimits).centipawns;
    QVERIFY2(std::abs(unscaled) > 100,
             qPrintable(QStringLiteral("Expected large imbalance, got %1")
                            .arg(unscaled)));

    // Notice HeuristicEval::search returns White-relative centipawns; target
    // has Black to move, so side-to-move score is -unscaled.
    const int unscaledStm = -unscaled;

    // Cold scoreRootMoves(parent, 2, 0) populates TT staticEval for target(hm)
    // inside negamax at ply 1. Every clock must cache the exact same unscaled
    // static eval.
    for (int hm : clocks) {
        const Rules parent = makeParent(hm);
        const Rules target = makeTarget(hm);
        HeuristicEval::clearSearchCache();
        (void)HeuristicEval::scoreRootMoves(parent, 2, 0, nnueLimits);
        HeuristicSearch::TranspositionEntry entry;
        QVERIFY(HeuristicSearch::probeTranspositionEntry(
            HeuristicSearch::ttKeyForPosition(target, true), entry));
        QVERIFY2(entry.staticEval != -32768,
                 qPrintable(QStringLiteral("No cached staticEval at hm=%1").arg(hm)));
        QCOMPARE(entry.staticEval, unscaledStm);
    }

    // Warm check in both directions (hm=0 -> target(hm), hm=99 -> target(hm))
    // must leave the cached staticEval unscaled and produce the exact same
    // depth-0 scaled score on target(hm) when worker correction history is clear.
    for (int hm : clocks) {
        const Rules target = makeTarget(hm);
        const int expectedScaled = (unscaled * (200 - hm)) / 200;

        HeuristicEval::clearSearchCache();
        (void)HeuristicEval::scoreRootMoves(makeParent(0), 2, 0, nnueLimits);
        (void)HeuristicEval::scoreRootMoves(makeParent(hm), 2, 0, nnueLimits);
        HeuristicSearch::TranspositionEntry eFrom0;
        QVERIFY(HeuristicSearch::probeTranspositionEntry(
            HeuristicSearch::ttKeyForPosition(target, true), eFrom0));
        QCOMPARE(eFrom0.staticEval, unscaledStm);

        HeuristicEval::clearSearchCache();
        (void)HeuristicEval::scoreRootMoves(makeParent(99), 2, 0, nnueLimits);
        (void)HeuristicEval::scoreRootMoves(makeParent(hm), 2, 0, nnueLimits);
        HeuristicSearch::TranspositionEntry eFrom99;
        QVERIFY(HeuristicSearch::probeTranspositionEntry(
            HeuristicSearch::ttKeyForPosition(target, true), eFrom99));
        QCOMPARE(eFrom99.staticEval, unscaledStm);

        HeuristicEval::clearSearchCache();
        const int coldD0 =
            HeuristicEval::search(target, 0, 0, nnueLimits).centipawns;
        QCOMPARE(coldD0, expectedScaled);
    }

    // Exact endgame (KPK) and classical mode must NOT be attenuated.
    Rules kpkWin;
    QVERIFY(kpkWin.loadFen(QStringLiteral("8/8/8/8/8/4K3/4P3/4k3 w - - 99 60")));
    HeuristicEval::clearSearchCache();
    const auto kpkRes = HeuristicEval::search(kpkWin, 0, 0, nnueLimits);
    QVERIFY(kpkRes.centipawns >= 400);

    HeuristicEval::SearchLimits classicalLimits = nnueLimits;
    classicalLimits.useNnue = false;
    HeuristicEval::clearSearchCache();
    const int class0 =
        HeuristicEval::search(makeTarget(0), 0, 0, classicalLimits).centipawns;
    HeuristicEval::clearSearchCache();
    const int class99 =
        HeuristicEval::search(makeTarget(99), 0, 0, classicalLimits).centipawns;
    QCOMPARE(class99, class0);

    Nnue::unloadActiveNetwork();
}

QTEST_GUILESS_MAIN(NnueTest)
#include "nnue_test.moc"
