//
// Developer probe and deterministic benchmark tool for the internal engine.
//
//   evalprobe breakdown < positions.txt   per-term breakdown of every position
//   evalprobe bench [options]             deterministic 36-position engine bench
//     --depth N        search depth (default: 8)
//     --qdepth N       quiescence depth (default: 64)
//     --threads N      worker threads (default: 1, strictly deterministic)
//     --hash MB        transposition table size in MB (default: 32)
//     --classical      force classical evaluation even if NNUE is available
//     --nnue PATH      load a specific .nnue network file
//     --verbose, -v    print per-position breakdown
//     --micro          also run static evaluation micro-benchmarks
//   evalprobe score < positions.txt       static score of every position
//   evalprobe kpk < fens.txt              win/draw of king-pawn-king positions
//   evalprobe signature DEPTH < fens.txt  cold single-thread search signature
//                                         (score, move, nodes, mate distance),
//                                         the values the reference tests pin
//   Any command also takes `key=value` arguments that override a weight of the
//   classical evaluation (the keys of chessGui.conf) before it runs.
//
// Position files hold one "label | FEN" per line; blank lines and lines
// starting with '#' are skipped. Build it with -DCHESSGUI_BUILD_TOOLS=ON.
//

#include "benchpositions.h"
#include "evalparamfields.h"
#include "fastboard.h"
#include "heuristiceval.h"
#include "kpkbitbase.h"
#include "nnue.h"
#include "rules.h"
#include "uciparser.h"

#include <QCoreApplication>
#include <QString>

#include <algorithm>
#include <chrono>
#include <clocale>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

std::string trim(const std::string &text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

constexpr std::uint64_t FnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t FnvPrime = 1099511628211ULL;

void fnvMixU64(std::uint64_t &hash, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        hash ^= (value & 0xFFu);
        hash *= FnvPrime;
        value >>= 8;
    }
}

void fnvMixString(std::uint64_t &hash, const std::string &s) {
    for (unsigned char c : s) {
        hash ^= c;
        hash *= FnvPrime;
    }
    hash ^= 0xFFu;
    hash *= FnvPrime;
}

struct BenchOptions {
    int depth = 8;
    int qdepth = 64;
    int threads = 1;
    int hashMb = 32;
    bool classical = false;
    bool verbose = false;
    bool micro = false;
    std::string nnuePath;
};

int breakdownCommand() {
    std::string line;
    int failures = 0;
    while (std::getline(std::cin, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const auto bar = line.find('|');
        const std::string label =
            bar == std::string::npos ? std::string() : trim(line.substr(0, bar));
        const std::string fen =
            trim(bar == std::string::npos ? line : line.substr(bar + 1));

        Rules rules;
        if (!rules.loadFen(QString::fromStdString(fen))) {
            std::printf("%s | illegal FEN: %s\n", label.c_str(), fen.c_str());
            ++failures;
            continue;
        }
        const auto b = HeuristicEval::evaluateBreakdown(rules);
        std::printf("%s | %s\n", label.c_str(), fen.c_str());
        std::printf("  total %+d  material %+d  placement %+d  pawns %+d  "
                    "space %+d  mobility %+d  kingSafety %+d\n",
                    b.total, b.material, b.placement, b.pawns, b.space,
                    b.mobility, b.kingSafety);
        std::printf("  threats %+d  outposts %+d  badBishops %+d  "
                    "connectedRooks %+d  mopUp %+d  tempo %+d  inCheck %+d\n",
                    b.threats, b.outposts, b.badBishops, b.connectedRooks,
                    b.mopUp, b.tempo, b.inCheck);
    }
    return failures == 0 ? 0 : 1;
}

// "label | FEN" or a bare FEN.
bool nextPosition(std::string *label, std::string *fen) {
    std::string line;
    while (std::getline(std::cin, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const auto bar = line.find('|');
        *label = bar == std::string::npos ? std::string()
                                          : trim(line.substr(0, bar));
        *fen = trim(bar == std::string::npos ? line : line.substr(bar + 1));
        return true;
    }
    return false;
}

int scoreCommand() {
    std::string label;
    std::string fen;
    while (nextPosition(&label, &fen)) {
        Rules rules;
        if (!rules.loadFen(QString::fromStdString(fen))) {
            std::printf("illegal | %s\n", fen.c_str());
            continue;
        }
        std::printf("%+d | %s\n", HeuristicEval::evaluateCentipawns(rules),
                    fen.c_str());
    }
    return 0;
}

// King and pawn against king positions: "win" or "draw" for the side with the
// pawn, straight from the bitbase.
int kpkCommand() {
    std::string label;
    std::string fen;
    while (nextPosition(&label, &fen)) {
        Rules rules;
        if (!rules.loadFen(QString::fromStdString(fen))) {
            std::printf("illegal | %s\n", fen.c_str());
            continue;
        }
        Rules::Position pawn;
        Rules::Position kings[2];
        Rules::Color pawnColor = Rules::Color::White;
        for (int row = 0; row < 8; ++row) {
            for (int column = 0; column < 8; ++column) {
                const auto piece = rules.pieceAt({row, column});
                if (!piece) {
                    continue;
                }
                if (piece->type == Rules::PieceType::Pawn) {
                    pawn = {row, column};
                    pawnColor = piece->color;
                } else if (piece->type == Rules::PieceType::King) {
                    kings[piece->color == Rules::Color::White ? 0 : 1] = {row, column};
                }
            }
        }
        const int own = pawnColor == Rules::Color::White ? 0 : 1;
        std::printf("%s | %s\n",
                    KpkBitbase::isWin(pawnColor, rules.currentPlayer(), pawn,
                                      kings[own], kings[1 - own])
                        ? "win" : "draw",
                    fen.c_str());
    }
    return 0;
}

int signatureCommand(int depth) {
    HeuristicEval::setSearchThreads(1);
    std::string label;
    std::string fen;
    while (nextPosition(&label, &fen)) {
        Rules rules;
        if (!rules.loadFen(QString::fromStdString(fen))) {
            std::printf("illegal | %s\n", fen.c_str());
            continue;
        }
        HeuristicEval::clearSearchCache();
        const auto result = HeuristicEval::search(rules, depth);
        const QString move =
            result.bestMove ? Rules::toUci(*result.bestMove) : QStringLiteral("-");
        if (result.mateIn.has_value()) {
            std::printf("%d %s %lld %d | %s\n", result.centipawns,
                        move.toLatin1().constData(),
                        static_cast<long long>(result.nodes),
                        *result.mateIn, fen.c_str());
        } else {
            std::printf("%d %s %lld - | %s\n", result.centipawns,
                        move.toLatin1().constData(),
                        static_cast<long long>(result.nodes), fen.c_str());
        }
    }
    return 0;
}

void runMicroBenchmarks(bool nnueLoaded) {
    using Clock = std::chrono::steady_clock;
    Rules rules;
    rules.loadFen(QString::fromLatin1(BenchSuite::Positions[3].fen));
    constexpr int Calls = 200000;

    long long sink = 0;
    const auto start = Clock::now();
    for (int i = 0; i < Calls; ++i) {
        sink += HeuristicEval::evaluateCentipawns(rules);
    }
    const double us = std::chrono::duration<double, std::micro>(
                          Clock::now() - start).count();
    std::printf("\nMicro-benchmarks (%d calls on %s):\n", Calls,
                BenchSuite::Positions[3].label);
    std::printf("  evaluateCentipawns:           %.3f us/call (checksum %lld)\n",
                us / Calls, sink);

    if (nnueLoaded) {
        const auto net = Nnue::activeNetwork();
        if (net != nullptr) {
            const HeuristicSearch::FastBoard fb =
                HeuristicSearch::FastBoard::fromRules(rules);

            long long nnueSink = 0;
            const auto ns = Clock::now();
            for (int i = 0; i < Calls; ++i) {
                nnueSink += net->evaluateBoard(fb);
            }
            const double nus = std::chrono::duration<double, std::micro>(
                                   Clock::now() - ns).count();
            std::printf("  nnue evaluateBoard:           %.3f us/call (checksum %lld)\n",
                        nus / Calls, nnueSink);

            Nnue::Accumulator acc;
            net->refreshAccumulator(fb, acc);
            long long incSink = 0;
            const auto is = Clock::now();
            for (int i = 0; i < Calls; ++i) {
                incSink += net->evaluateFromAccumulator(fb, acc);
            }
            const double ius = std::chrono::duration<double, std::micro>(
                                   Clock::now() - is).count();
            std::printf("  nnue evaluateFromAccumulator: %.3f us/call (checksum %lld)\n",
                        ius / Calls, incSink);

            // Legal move sequence micro-benchmarks across openings, middlegames
            // and endgames: measure update-only, update+inference, and
            // inference-only separately for quiet moves and captures.
            struct SeqCase {
                const char *name;
                const char *fen;
                const char *uci;
            };
            const SeqCase seqCases[] = {
                {"opening_quiet (startpos e2e4)", BenchSuite::Positions[0].fen, "e2e4"},
                {"opening_quiet (qgd h2h3)", BenchSuite::Positions[3].fen, "h2h3"},
                {"opening_cap   (qgd d4c5)", "r1bq1rk1/pp2bppp/2n1pn2/2pp4/2PP4/2N2N2/PP2BPPP/R2QKB1R w KQ - 0 10", "d4c5"},
                {"middle_quiet  (iqp h2h3)", BenchSuite::Positions[16].fen, "h2h3"},
                {"middle_cap    (kiwipete d5e6)", BenchSuite::Positions[6].fen, "d5e6"},
                {"endgame_quiet (rook h4h5)", BenchSuite::Positions[24].fen, "h4h5"},
                {"endgame_cap   (minor c3d5)", "8/pp3kpp/2p1b3/3p4/3P1P2/2P1N3/PP4PP/6K1 w - - 0 30", "e3d5"},
            };
            constexpr int SeqCalls = 100000;
            std::printf("\n  NNUE legal-move sequence micro-benchmarks (%d calls each):\n",
                        SeqCalls);
            for (const SeqCase &sc : seqCases) {
                Rules seqRules;
                if (!seqRules.loadFen(QString::fromLatin1(sc.fen))) {
                    continue;
                }
                const auto parsed = UciParser::parseMove(QString::fromLatin1(sc.uci));
                if (!parsed.has_value()) {
                    continue;
                }
                HeuristicSearch::FastBoard before =
                    HeuristicSearch::FastBoard::fromRules(seqRules);
                const HeuristicSearch::FastColor mover =
                    static_cast<HeuristicSearch::FastColor>(before.sideToMove);
                const HeuristicSearch::FastMove fmove =
                    HeuristicSearch::toFastMove(*parsed);
                HeuristicSearch::FastBoard after = before;
                HeuristicSearch::FastUndo undo;
                if (!after.makeMove(fmove, undo)) {
                    continue;
                }
                const Nnue::DirtyUpdate upd =
                    Nnue::buildDirtyUpdate(fmove, undo, mover);
                Nnue::Accumulator srcAcc;
                Nnue::Accumulator dstAcc;
                net->refreshAccumulator(before, srcAcc);
                net->updateAccumulator(after, srcAcc, upd, dstAcc);

                // Inference only on child position.
                long long infSink = 0;
                const auto tInf = Clock::now();
                for (int i = 0; i < SeqCalls; ++i) {
                    infSink += net->evaluateFromAccumulator(after, dstAcc);
                }
                const double infUs =
                    std::chrono::duration<double, std::micro>(Clock::now() - tInf).count() /
                    SeqCalls;

                // Update only (both perspectives).
                long long updSink = 0;
                const auto tUpd = Clock::now();
                for (int i = 0; i < SeqCalls; ++i) {
                    net->updateAccumulator(after, srcAcc, upd, dstAcc);
                    updSink += dstAcc.psqt[0][0];
                }
                const double updUs =
                    std::chrono::duration<double, std::micro>(Clock::now() - tUpd).count() /
                    SeqCalls;

                // Update + inference.
                long long bothSink = 0;
                const auto tBoth = Clock::now();
                for (int i = 0; i < SeqCalls; ++i) {
                    net->updateAccumulator(after, srcAcc, upd, dstAcc);
                    bothSink += net->evaluateFromAccumulator(after, dstAcc);
                }
                const double bothUs =
                    std::chrono::duration<double, std::micro>(Clock::now() - tBoth).count() /
                    SeqCalls;

                std::printf("    %-32s  upd=%.3f  inf=%.3f  upd+inf=%.3f us  (sub=%d add=%d, chk=%lld)\n",
                            sc.name, updUs, infUs, bothUs,
                            upd.removedCount, upd.addedCount,
                            infSink + updSink + bothSink);
            }
        }
    }
}

int benchCommand(const BenchOptions &opts) {
    using Clock = std::chrono::steady_clock;

    const int depth = std::clamp(opts.depth, 1, 64);
    const int qdepth = std::clamp(opts.qdepth, 0, 64);
    const int threads = std::clamp(opts.threads, 1, 16);
    const int hashMb = std::clamp(opts.hashMb, 4, 4096);

    HeuristicEval::setTranspositionTableMegabytes(hashMb);
    HeuristicEval::setSearchThreads(threads);

    bool nnueLoaded = false;
    if (!opts.classical) {
        QString nnuePath = opts.nnuePath.empty()
                               ? Nnue::findDefaultNetworkPath()
                               : QString::fromStdString(opts.nnuePath);
        if (!nnuePath.isEmpty()) {
            QString err;
            if (!Nnue::loadActiveNetwork(nnuePath, &err)) {
                std::fprintf(stderr, "Failed to load NNUE network '%s': %s\n",
                             nnuePath.toLocal8Bit().constData(),
                             err.toLocal8Bit().constData());
                if (!opts.nnuePath.empty()) {
                    return 1;
                }
            } else {
                nnueLoaded = true;
            }
        }
    } else {
        Nnue::unloadActiveNetwork();
    }

    const bool useNnue = !opts.classical && nnueLoaded;
    std::printf("ChessGui Engine Benchmark\n");
    std::printf("  Evaluator : %s%s\n",
                useNnue ? "NNUE" : "Classical",
                useNnue ? (std::string(" (") + Nnue::activeSimdBackend() + ")").c_str()
                        : "");
    std::printf("  Settings  : depth=%d qdepth=%d threads=%d hash=%dMB positions=%zu\n",
                depth, qdepth, threads, hashMb, BenchSuite::Positions.size());

    if (opts.verbose) {
        std::printf("\n%-20s %-12s %5s %10s %9s %10s %7s  %s\n",
                    "position", "category", "depth", "nodes", "ms",
                    "nps", "score", "move");
    }

    std::uint64_t totalNodes = 0;
    double totalMs = 0.0;
    int totalCompletedDepth = 0;
    int validPositions = 0;
    std::uint64_t signature = FnvOffsetBasis;
    std::vector<double> perPosNps;
    perPosNps.reserve(BenchSuite::Positions.size());

    HeuristicEval::SearchLimits limits;
    limits.maxThreads = threads;
    limits.singleThreaded = (threads == 1);
    limits.useNnue = useNnue;

    // Warm up lazy static tables (TT allocation, KpkBitbase) before timing.
    {
        Rules warmup;
        warmup.loadFen(QString::fromLatin1(BenchSuite::Positions[0].fen));
        (void)HeuristicEval::search(warmup, std::min(depth, 6), 0, limits);
        Rules kpkWarmup;
        kpkWarmup.loadFen(QString::fromLatin1(BenchSuite::Positions[34].fen));
        (void)HeuristicEval::evaluateCentipawns(kpkWarmup);
    }

    for (const BenchSuite::Position &pos : BenchSuite::Positions) {
        Rules rules;
        if (!rules.loadFen(QString::fromLatin1(pos.fen))) {
            std::fprintf(stderr, "ERROR: illegal benchmark FEN '%s': %s\n",
                         pos.label, pos.fen);
            return 1;
        }

        HeuristicEval::clearSearchCache();
        const auto start = Clock::now();
        const auto res = HeuristicEval::search(rules, depth, qdepth, limits);
        const double ms = std::chrono::duration<double, std::milli>(
                              Clock::now() - start).count();

        const double nps = ms > 0.0 ? (static_cast<double>(res.nodes) * 1000.0 / ms)
                                    : 0.0;
        const std::string moveStr =
            res.bestMove ? Rules::toUci(*res.bestMove).toStdString() : "-";

        totalNodes += static_cast<std::uint64_t>(std::max<qint64>(0, res.nodes));
        totalMs += ms;
        totalCompletedDepth += res.depth;
        ++validPositions;
        perPosNps.push_back(nps);

        fnvMixU64(signature, static_cast<std::uint64_t>(res.nodes));
        fnvMixU64(signature, static_cast<std::uint64_t>(static_cast<std::int64_t>(res.centipawns)));
        fnvMixU64(signature, static_cast<std::uint64_t>(static_cast<std::int64_t>(res.mateIn.value_or(0))));
        fnvMixString(signature, moveStr);

        if (opts.verbose) {
            std::printf("%-20s %-12s %5d %10lld %9.2f %10.0f %+7d  %s\n",
                        pos.label, pos.category, res.depth,
                        static_cast<long long>(res.nodes), ms,
                        nps, res.centipawns, moveStr.c_str());
        }
    }

    const double overallNps =
        totalMs > 0.0 ? (static_cast<double>(totalNodes) * 1000.0 / totalMs) : 0.0;
    double medianNps = 0.0;
    if (!perPosNps.empty()) {
        std::sort(perPosNps.begin(), perPosNps.end());
        const std::size_t mid = perPosNps.size() / 2;
        medianNps = (perPosNps.size() % 2 == 1)
                        ? perPosNps[mid]
                        : 0.5 * (perPosNps[mid - 1] + perPosNps[mid]);
    }
    const double meanDepth =
        validPositions > 0
            ? static_cast<double>(totalCompletedDepth) / validPositions
            : 0.0;

    std::printf("\nSummary:\n");
    std::printf("  Positions   : %d\n", validPositions);
    std::printf("  Mean depth  : %.2f\n", meanDepth);
    std::printf("  Total nodes : %llu\n",
                static_cast<unsigned long long>(totalNodes));
    std::printf("  Total time  : %.1f ms\n", totalMs);
    std::printf("  Overall NPS : %.0f nps\n", overallNps);
    std::printf("  Median NPS  : %.0f nps\n", medianNps);
    std::printf("  Signature   : %016llx\n",
                static_cast<unsigned long long>(signature));
    std::printf("%llu nodes %.0f nps\n",
                static_cast<unsigned long long>(totalNodes), overallNps);

    if (opts.micro) {
        runMicroBenchmarks(nnueLoaded);
    }

    if (nnueLoaded) {
        Nnue::unloadActiveNetwork();
    }
    return 0;
}

bool parseBenchArgs(int argc, char **argv, BenchOptions &opts,
                    std::vector<std::string> &overrides) {
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        auto consumeValue = [&](const std::string &flag, std::string &out) -> bool {
            if (arg == flag) {
                if (i + 1 >= argc) {
                    std::fprintf(stderr, "missing value for %s\n", flag.c_str());
                    return false;
                }
                out = argv[++i];
                return true;
            }
            const std::string prefix = flag + "=";
            if (arg.rfind(prefix, 0) == 0) {
                out = arg.substr(prefix.size());
                return true;
            }
            return false;
        };

        std::string val;
        if (arg == "--classical") {
            opts.classical = true;
        } else if (arg == "--verbose" || arg == "-v") {
            opts.verbose = true;
        } else if (arg == "--micro") {
            opts.micro = true;
        } else if (arg == "--depth" || arg.rfind("--depth=", 0) == 0) {
            if (!consumeValue("--depth", val)) {
                return false;
            }
            opts.depth = std::atoi(val.c_str());
        } else if (arg == "--qdepth" || arg.rfind("--qdepth=", 0) == 0) {
            if (!consumeValue("--qdepth", val)) {
                return false;
            }
            opts.qdepth = std::atoi(val.c_str());
        } else if (arg == "--threads" || arg.rfind("--threads=", 0) == 0) {
            if (!consumeValue("--threads", val)) {
                return false;
            }
            opts.threads = std::atoi(val.c_str());
        } else if (arg == "--hash" || arg.rfind("--hash=", 0) == 0) {
            if (!consumeValue("--hash", val)) {
                return false;
            }
            opts.hashMb = std::atoi(val.c_str());
        } else if (arg == "--nnue" || arg.rfind("--nnue=", 0) == 0) {
            if (!consumeValue("--nnue", val)) {
                return false;
            }
            opts.nnuePath = val;
        } else if (arg.find('=') != std::string::npos && arg[0] != '-') {
            overrides.push_back(arg);
        } else {
            std::fprintf(stderr, "unknown bench argument: %s\n", arg.c_str());
            return false;
        }
    }
    return true;
}

bool applyOverrides(const std::vector<std::string> &overrides) {
    if (overrides.empty()) {
        return true;
    }
    HeuristicEval::EvalParams params = HeuristicEval::params();
    for (const std::string &argument : overrides) {
        const auto equals = argument.find('=');
        if (equals == std::string::npos) {
            continue;
        }
        bool found = false;
        for (const EvalParamFields::Field &field : EvalParamFields::all()) {
            if (argument.substr(0, equals) == field.key) {
                params.*field.member = std::atoi(argument.c_str() + equals + 1);
                found = true;
            }
        }
        if (!found) {
            std::fprintf(stderr, "unknown weight: %s\n", argument.c_str());
            return false;
        }
    }
    HeuristicEval::setParams(params);
    return true;
}

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    const std::string command = argc > 1 ? argv[1] : "";

    if (command == "bench" || command == "--bench") {
        BenchOptions opts;
        std::vector<std::string> overrides;
        if (!parseBenchArgs(argc, argv, opts, overrides) ||
            !applyOverrides(overrides)) {
            return 2;
        }
        return benchCommand(opts);
    }

    std::vector<std::string> overrides;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.find('=') != std::string::npos && arg[0] != '-') {
            overrides.push_back(arg);
        }
    }
    if (!applyOverrides(overrides)) {
        return 2;
    }

    if (command == "breakdown") {
        return breakdownCommand();
    }
    if (command == "score") {
        return scoreCommand();
    }
    if (command == "kpk") {
        return kpkCommand();
    }
    if (command == "signature" && argc > 2) {
        return signatureCommand(std::atoi(argv[2]));
    }
    std::fprintf(
        stderr,
        "usage: evalprobe breakdown < positions.txt\n"
        "       evalprobe bench [--depth N] [--qdepth N] [--threads N]\n"
        "                       [--hash MB] [--classical] [--nnue PATH]\n"
        "                       [--verbose] [--micro]\n"
        "       evalprobe score < positions.txt\n"
        "       evalprobe kpk < fens.txt\n"
        "       evalprobe signature DEPTH < fens.txt\n");
    return 2;
}
