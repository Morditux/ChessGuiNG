//
// Standalone UCI CLI wrapper around ChessGui's internal engine for automated
// SPRT tournaments (fastchess / cutechess-cli) and benchmarking without Qt GUI.
//
// Usage:
//   chessgui-uci                  interactive UCI loop on stdin/stdout
//   chessgui-uci bench [DEPTH] [THREADS] [--classical]
//

#include "benchpositions.h"
#include "heuristiceval.h"
#include "nnue.h"
#include "rules.h"
#include "uciparser.h"

#include <QCoreApplication>
#include <QString>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <clocale>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int MaxDepth = 64;
constexpr int DefaultQuiescenceDepth = 64;

std::mutex g_outMutex;

void emitLine(const std::string &line) {
    std::lock_guard<std::mutex> lock(g_outMutex);
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

std::string toLowerAscii(std::string s) {
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

std::string trim(const std::string &s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::vector<std::string> splitTokens(const std::string &line) {
    std::istringstream iss(line);
    std::vector<std::string> tokens;
    std::string tok;
    while (iss >> tok) {
        tokens.push_back(tok);
    }
    return tokens;
}

std::optional<Rules::Move> firstLegalMove(const Rules &position) {
    Rules::Move moves[256];
    const int count = position.generatePseudoLegalMoves(moves, 256);
    Rules probe = position.detachedCopy();
    for (int i = 0; i < count; ++i) {
        Rules::Undo undo;
        if (probe.makeMove(moves[i], undo)) {
            probe.unmakeMove(moves[i], undo);
            return moves[i];
        }
    }
    return std::nullopt;
}

std::string formatInfoLine(const HeuristicEval::IterationInfo &info) {
    std::ostringstream oss;
    oss << "info depth " << info.depth
        << " seldepth " << info.seldepth
        << " multipv " << info.multiPv
        << " score ";
    if (info.mateIn.has_value()) {
        oss << "mate " << *info.mateIn;
    } else {
        oss << "cp " << info.centipawns;
    }
    const qint64 elapsed = std::max<qint64>(0, info.elapsedMilliseconds);
    const qint64 nps = elapsed > 0 ? (info.nodes * 1000) / elapsed
                                   : info.nodes * 1000;
    oss << " nodes " << info.nodes
        << " nps " << nps
        << " hashfull " << info.hashfull
        << " time " << elapsed;
    if (!info.principalVariation.empty()) {
        oss << " pv";
        for (const Rules::Move &m : info.principalVariation) {
            oss << ' ' << UciParser::toUciMove(m.from, m.to, m.promotion).toStdString();
        }
    }
    return oss.str();
}

int runBench(int depth, int threads, int hashMb, bool useNnue) {
    using Clock = std::chrono::steady_clock;

    depth = std::clamp(depth, 1, MaxDepth);
    threads = std::clamp(threads, 1, 16);
    hashMb = std::clamp(hashMb, 4, 4096);

    HeuristicEval::setTranspositionTableMegabytes(hashMb);
    HeuristicEval::setSearchThreads(threads);

    HeuristicEval::SearchLimits limits;
    limits.maxThreads = threads;
    limits.singleThreaded = (threads == 1);
    limits.useNnue = useNnue && (Nnue::activeNetwork() != nullptr);

    std::uint64_t totalNodes = 0;
    const auto benchStart = Clock::now();
    for (const BenchSuite::Position &pos : BenchSuite::Positions) {
        Rules rules;
        if (!rules.loadFen(QString::fromLatin1(pos.fen))) {
            emitLine(std::string("info string illegal bench FEN: ") + pos.label);
            return 1;
        }
        HeuristicEval::clearSearchCache();
        const auto res =
            HeuristicEval::search(rules, depth, DefaultQuiescenceDepth, limits);
        totalNodes += static_cast<std::uint64_t>(std::max<qint64>(0, res.nodes));
    }
    const double ms = std::chrono::duration<double, std::milli>(
                          Clock::now() - benchStart)
                          .count();
    const double nps = ms > 0.0 ? (static_cast<double>(totalNodes) * 1000.0 / ms)
                                : 0.0;

    std::ostringstream oss;
    oss << totalNodes << " nodes " << static_cast<std::uint64_t>(nps) << " nps";
    emitLine(oss.str());
    return 0;
}

class UciRunner {
public:
    UciRunner() {
        const QString defaultNnue = Nnue::findDefaultNetworkPath();
        if (!defaultNnue.isEmpty() && Nnue::loadActiveNetwork(defaultNnue)) {
            useNnue_ = true;
        }
        HeuristicEval::setTranspositionTableMegabytes(hashMb_);
        HeuristicEval::setSearchThreads(threads_);
        position_.reset();
    }

    ~UciRunner() {
        stopAndJoin();
    }

    bool handleLine(const std::string &rawLine) {
        const std::string line = trim(rawLine);
        if (line.empty()) {
            return true;
        }
        const std::vector<std::string> tokens = splitTokens(line);
        if (tokens.empty()) {
            return true;
        }

        const std::string &cmd = tokens[0];
        if (cmd == "uci") {
            handleUci();
        } else if (cmd == "isready") {
            emitLine("readyok");
        } else if (cmd == "ucinewgame") {
            stopAndJoin();
            HeuristicEval::clearSearchCache();
        } else if (cmd == "setoption") {
            handleSetOption(line);
        } else if (cmd == "position") {
            stopAndJoin();
            handlePosition(tokens);
        } else if (cmd == "go") {
            handleGo(tokens);
        } else if (cmd == "ponderhit") {
            if (activePonder_) {
                activePonder_ = false;
                if (ponderHitTimeNs_ != nullptr) {
                    const qint64 nowNs =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
                    ponderHitTimeNs_->store(nowNs, std::memory_order_release);
                }
                ponderHitFlag_.store(true, std::memory_order_release);
            }
        } else if (cmd == "stop") {
            stopAndJoin();
        } else if (cmd == "bench") {
            stopAndJoin();
            int depth = 8;
            int threads = threads_;
            bool useNnue = useNnue_;
            if (tokens.size() >= 2) {
                depth = std::atoi(tokens[1].c_str());
            }
            if (tokens.size() >= 3) {
                threads = std::atoi(tokens[2].c_str());
            }
            for (std::size_t i = 1; i < tokens.size(); ++i) {
                if (tokens[i] == "--classical") {
                    useNnue = false;
                }
            }
            runBench(depth, threads, hashMb_, useNnue);
        } else if (cmd == "quit") {
            stopAndJoin();
            return false;
        }
        return true;
    }

    [[nodiscard]] bool hasNnue() const {
        return Nnue::activeNetwork() != nullptr;
    }

private:
    void stopAndJoin() {
        stopFlag_.store(true, std::memory_order_release);
        ponderHitFlag_.store(true, std::memory_order_release);
        activePonder_ = false;
        ponderHitTimeNs_.reset();
        if (searchThread_.joinable()) {
            searchThread_.join();
        }
    }

    void handleUci() const {
        const bool nnueActive = useNnue_ && Nnue::activeNetwork() != nullptr;
        emitLine(nnueActive ? "id name ChessGui Engine (NNUE)"
                            : "id name ChessGui Engine (Classical)");
        emitLine("id author ChessGui");
        emitLine("option name Threads type spin default 1 min 1 max 16");
        emitLine("option name Hash type spin default 32 min 4 max 4096");
        emitLine("option name MultiPV type spin default 1 min 1 max 8");
        emitLine(std::string("option name Use NNUE type check default ") +
                 (useNnue_ ? "true" : "false"));
        emitLine(std::string("option name EvalFile type string default ") +
                 (nnuePath_.empty() ? "<empty>" : nnuePath_));
        emitLine("option name Move Overhead type spin default 10 min 0 max 5000");
        emitLine("option name Clear Hash type button");
        emitLine("uciok");
    }

    void handleSetOption(const std::string &line) {
        const auto namePos = line.find("name ");
        if (namePos == std::string::npos) {
            return;
        }
        const std::string remainder = line.substr(namePos + 5);
        const auto valuePos = remainder.find(" value ");
        const std::string name =
            trim(valuePos == std::string::npos ? remainder
                                               : remainder.substr(0, valuePos));
        const std::string value =
            valuePos == std::string::npos ? std::string()
                                          : trim(remainder.substr(valuePos + 7));
        const std::string lname = toLowerAscii(name);

        stopAndJoin();

        if (lname == "threads") {
            threads_ = std::clamp(std::atoi(value.c_str()), 1, 16);
            HeuristicEval::setSearchThreads(threads_);
        } else if (lname == "hash") {
            hashMb_ = std::clamp(std::atoi(value.c_str()), 4, 4096);
            HeuristicEval::setTranspositionTableMegabytes(hashMb_);
        } else if (lname == "multipv") {
            multiPv_ = std::clamp(std::atoi(value.c_str()), 1, 8);
        } else if (lname == "use nnue") {
            const std::string lv = toLowerAscii(value);
            const bool enabled = (lv == "true" || lv == "1");
            if (useNnue_ != enabled) {
                useNnue_ = enabled;
                HeuristicEval::clearSearchCache();
            }
        } else if (lname == "evalfile") {
            if (value.empty() || toLowerAscii(value) == "<empty>") {
                nnuePath_.clear();
                const QString def = Nnue::findDefaultNetworkPath();
                if (!def.isEmpty() && Nnue::loadActiveNetwork(def)) {
                    HeuristicEval::clearSearchCache();
                }
            } else {
                QString err;
                if (Nnue::loadActiveNetwork(QString::fromStdString(value), &err)) {
                    nnuePath_ = value;
                    HeuristicEval::clearSearchCache();
                } else {
                    emitLine(std::string("info string Failed to load EvalFile: ") +
                             err.toStdString());
                }
            }
        } else if (lname == "move overhead") {
            moveOverheadMs_ = std::clamp(std::atoi(value.c_str()), 0, 5000);
        } else if (lname == "clear hash") {
            HeuristicEval::clearSearchCache();
        }
    }

    void handlePosition(const std::vector<std::string> &tokens) {
        if (tokens.size() < 2) {
            return;
        }
        std::size_t idx = 1;
        if (tokens[idx] == "startpos") {
            position_.reset();
            ++idx;
        } else if (tokens[idx] == "fen") {
            ++idx;
            std::string fen;
            while (idx < tokens.size() && tokens[idx] != "moves") {
                if (!fen.empty()) {
                    fen += ' ';
                }
                fen += tokens[idx++];
            }
            if (!position_.loadFen(QString::fromStdString(fen))) {
                position_.reset();
                emitLine("info string invalid FEN, reset to startpos");
            }
        } else {
            return;
        }

        if (idx < tokens.size() && tokens[idx] == "moves") {
            ++idx;
            while (idx < tokens.size()) {
                const auto parsed =
                    UciParser::parseMove(QString::fromStdString(tokens[idx]));
                if (!parsed.has_value() || !position_.tryMove(*parsed)) {
                    emitLine(std::string("info string illegal move in position: ") +
                             tokens[idx]);
                    break;
                }
                ++idx;
            }
        }
    }

    void handleGo(const std::vector<std::string> &tokens) {
        stopAndJoin();

        int maxDepth = MaxDepth;
        qint64 maxNodes = 0;
        int movetimeMs = 0;
        qint64 wtime = -1;
        qint64 btime = -1;
        qint64 winc = 0;
        qint64 binc = 0;
        int movesToGo = 0;
        bool hasClock = false;
        bool infinite = false;
        bool ponder = false;

        for (std::size_t i = 1; i < tokens.size(); ++i) {
            const std::string &tok = tokens[i];
            if (tok == "depth" && i + 1 < tokens.size()) {
                maxDepth = std::clamp(std::atoi(tokens[++i].c_str()), 1, MaxDepth);
            } else if (tok == "nodes" && i + 1 < tokens.size()) {
                maxNodes = std::max<qint64>(1, std::atoll(tokens[++i].c_str()));
            } else if (tok == "movetime" && i + 1 < tokens.size()) {
                movetimeMs = std::max(1, std::atoi(tokens[++i].c_str()));
            } else if (tok == "wtime" && i + 1 < tokens.size()) {
                wtime = std::max<qint64>(0, std::atoll(tokens[++i].c_str()));
                hasClock = true;
            } else if (tok == "btime" && i + 1 < tokens.size()) {
                btime = std::max<qint64>(0, std::atoll(tokens[++i].c_str()));
                hasClock = true;
            } else if (tok == "winc" && i + 1 < tokens.size()) {
                winc = std::max<qint64>(0, std::atoll(tokens[++i].c_str()));
            } else if (tok == "binc" && i + 1 < tokens.size()) {
                binc = std::max<qint64>(0, std::atoll(tokens[++i].c_str()));
            } else if (tok == "movestogo" && i + 1 < tokens.size()) {
                movesToGo = std::max(1, std::atoi(tokens[++i].c_str()));
            } else if (tok == "ponder") {
                ponder = true;
            } else if (tok == "infinite") {
                infinite = true;
                maxDepth = MaxDepth;
            }
        }

        int softMs = 0;
        int hardMs = movetimeMs;
        if (movetimeMs > 0) {
            hardMs = std::max(1, movetimeMs - std::min(moveOverheadMs_, movetimeMs / 2));
        } else if (hasClock) {
            const bool whiteToMove =
                position_.currentPlayer() == Rules::Color::White;
            const qint64 remaining = whiteToMove ? std::max<qint64>(0, wtime)
                                                 : std::max<qint64>(0, btime);
            const qint64 inc = whiteToMove ? winc : binc;
            const qint64 usable = std::max<qint64>(
                10, remaining - static_cast<qint64>(moveOverheadMs_));
            const int horizon = movesToGo > 0 ? movesToGo : 30;
            const qint64 baseOpt = usable / horizon + (inc * 3) / 4;
            const qint64 maxAllowed = std::max<qint64>(10, usable / 3);
            const qint64 clampedHard =
                std::clamp<qint64>(baseOpt * 3, 15, maxAllowed);
            const qint64 clampedSoft =
                std::clamp<qint64>(baseOpt, 10, clampedHard);
            softMs = static_cast<int>(std::min<qint64>(clampedSoft, 600000));
            hardMs = static_cast<int>(std::min<qint64>(clampedHard, 600000));
        }

        Rules posSnapshot = position_;
        const int threads = threads_;
        const int multiPv = multiPv_;
        const bool useNnue = useNnue_;

        stopFlag_.store(false, std::memory_order_release);
        ponderHitFlag_.store(false, std::memory_order_release);
        auto ponderHitTimeNs = std::make_shared<std::atomic<qint64>>(0);
        ponderHitTimeNs_ = ponderHitTimeNs;
        activePonder_ = ponder;
        const int searchSoftMs = ponder ? 0 : softMs;
        const int searchHardMs = ponder ? 0 : hardMs;
        searchThread_ = std::thread([this, posSnapshot, maxDepth, maxNodes,
                                     searchSoftMs, searchHardMs, softMs, hardMs,
                                     infinite, ponder, ponderHitTimeNs, threads,
                                     multiPv, useNnue]() {
            auto waitForStopOrPonderHit = [this, infinite, ponder]() {
                while ((infinite || ponder) &&
                       !stopFlag_.load(std::memory_order_acquire) &&
                       !ponderHitFlag_.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            };

            const Rules::Color sideToMove = posSnapshot.currentPlayer();
            if (posSnapshot.isCheckmate(sideToMove)) {
                emitLine("info depth 0 score mate 0");
                waitForStopOrPonderHit();
                emitLine("bestmove 0000");
                return;
            }
            if (posSnapshot.isStalemate(sideToMove) ||
                posSnapshot.isInsufficientMaterial() ||
                posSnapshot.isFiftyMoveRule() ||
                posSnapshot.isThreefoldRepetition()) {
                emitLine("info depth 0 score cp 0");
                waitForStopOrPonderHit();
                emitLine("bestmove 0000");
                return;
            }

            HeuristicEval::SearchLimits limits;
            limits.maxNodes = maxNodes;
            limits.softMilliseconds = searchSoftMs;
            limits.maxMilliseconds = searchHardMs;
            if (ponder) {
                limits.ponderHitTimeNs = ponderHitTimeNs;
                limits.ponderSoftMilliseconds = softMs;
                limits.ponderMaxMilliseconds = hardMs;
            }
            limits.maxThreads = threads;
            limits.singleThreaded = (threads == 1);
            limits.multiPv = multiPv;
            limits.useNnue = useNnue;
            limits.shouldStop = [this]() {
                return stopFlag_.load(std::memory_order_relaxed);
            };
            limits.onIteration =
                [](const HeuristicEval::IterationInfo &info) {
                    emitLine(formatInfoLine(info));
                };

            const HeuristicEval::SearchResult res = HeuristicEval::search(
                posSnapshot, maxDepth, DefaultQuiescenceDepth, limits);

            std::optional<Rules::Move> bestMove = res.bestMove;
            std::optional<Rules::Move> ponderMove;
            if (res.principalVariation.size() >= 2) {
                ponderMove = res.principalVariation[1];
            }

            if (!bestMove.has_value()) {
                HeuristicEval::SearchLimits fallbackLimits;
                fallbackLimits.maxThreads = 1;
                fallbackLimits.singleThreaded = true;
                fallbackLimits.useNnue = useNnue;
                const HeuristicEval::SearchResult fb =
                    HeuristicEval::search(posSnapshot, 1, 0, fallbackLimits);
                bestMove = fb.bestMove;
                if (!bestMove.has_value()) {
                    bestMove = firstLegalMove(posSnapshot);
                }
            }

            if (!bestMove.has_value()) {
                waitForStopOrPonderHit();
                emitLine("bestmove 0000");
                return;
            }

            waitForStopOrPonderHit();
            std::string line =
                "bestmove " +
                UciParser::toUciMove(bestMove->from, bestMove->to,
                                     bestMove->promotion)
                    .toStdString();
            if (ponderMove.has_value()) {
                line += " ponder " +
                        UciParser::toUciMove(ponderMove->from, ponderMove->to,
                                             ponderMove->promotion)
                            .toStdString();
            }
            emitLine(line);
        });
    }

    Rules position_;
    int threads_ = 1;
    int hashMb_ = 32;
    int multiPv_ = 1;
    int moveOverheadMs_ = 10;
    bool useNnue_ = false;
    std::string nnuePath_;
    std::atomic<bool> stopFlag_{false};
    std::atomic<bool> ponderHitFlag_{false};
    std::shared_ptr<std::atomic<qint64>> ponderHitTimeNs_;
    bool activePonder_ = false;
    std::thread searchThread_;
};

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");

    if (argc >= 2 && std::string(argv[1]) == "bench") {
        int depth = 8;
        int threads = 1;
        bool classical = false;
        std::string nnuePath;
        int positional = 0;
        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--classical") {
                classical = true;
            } else if (arg == "--nnue" && i + 1 < argc) {
                nnuePath = argv[++i];
            } else if (arg[0] != '-') {
                if (positional == 0) {
                    depth = std::atoi(arg.c_str());
                } else if (positional == 1) {
                    threads = std::atoi(arg.c_str());
                }
                ++positional;
            }
        }
        bool nnueLoaded = false;
        if (!classical) {
            const QString path = nnuePath.empty()
                                     ? Nnue::findDefaultNetworkPath()
                                     : QString::fromStdString(nnuePath);
            if (!path.isEmpty()) {
                nnueLoaded = Nnue::loadActiveNetwork(path);
            }
        }
        return runBench(depth, threads, 32, !classical && nnueLoaded);
    }

    UciRunner runner;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!runner.handleLine(line)) {
            break;
        }
    }
    return 0;
}
