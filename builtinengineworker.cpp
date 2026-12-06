//
// Background worker that plays moves using the built-in HeuristicEval search.
//

#include "builtinengineworker.h"

#include <QMetaType>
#include <QRandomGenerator>

#include <algorithm>
#include <limits>
#include <vector>

#include "uciparser.h"

namespace {

constexpr int MateAvoidRandomThreshold = HeuristicEval::MateScore - 512;

std::vector<Rules::Move> collectLegalMoves(const Rules &position) {
    std::vector<Rules::Move> result;
    const Rules::Color side = position.currentPlayer();
    for (int row = 0; row < 8; ++row) {
        for (int col = 0; col < 8; ++col) {
            const Rules::Position from{row, col};
            const auto piece = position.pieceAt(from);
            if (!piece.has_value() || piece->color != side) {
                continue;
            }
            const auto destinations = position.legalMoves(from);
            for (const Rules::Position &to : destinations) {
                const bool isPromotion =
                    piece->type == Rules::PieceType::Pawn &&
                    (to.row == 0 || to.row == 7);
                if (isPromotion) {
                    result.push_back({from, to, Rules::PieceType::Queen});
                    result.push_back({from, to, Rules::PieceType::Rook});
                    result.push_back({from, to, Rules::PieceType::Bishop});
                    result.push_back({from, to, Rules::PieceType::Knight});
                } else {
                    result.push_back({from, to, Rules::PieceType::None});
                }
            }
        }
    }
    return result;
}

} // namespace

BuiltinEngineWorker::BuiltinEngineWorker(QObject *parent)
    : QObject(parent) {
    qRegisterMetaType<ComputerGameSettings::BuiltinDifficulty>(
        "ComputerGameSettings::BuiltinDifficulty");
}

BuiltinEngineWorker::SearchConfig BuiltinEngineWorker::configForDifficulty(
    ComputerGameSettings::BuiltinDifficulty difficulty,
    qint64 remainingMilliseconds,
    qint64 incrementMilliseconds) {
    SearchConfig config;
    const qint64 safeRemaining = std::max<qint64>(0, remainingMilliseconds);
    const qint64 safeIncrement = std::max<qint64>(0, incrementMilliseconds);

    switch (difficulty) {
    case ComputerGameSettings::BuiltinDifficulty::Beginner:
        config.maxDepth = 2;
        config.quiescenceDepth = 2;
        config.maxMilliseconds = 150;
        config.useBook = false;
        config.randomnessCp = 120;
        break;
    case ComputerGameSettings::BuiltinDifficulty::Intermediate:
        config.maxDepth = 4;
        config.quiescenceDepth = 4;
        config.maxMilliseconds = 500;
        config.useBook = true;
        config.randomnessCp = 0;
        break;
    case ComputerGameSettings::BuiltinDifficulty::Club:
        config.maxDepth = 6;
        config.quiescenceDepth = 6;
        config.maxMilliseconds = 1500;
        config.useBook = true;
        config.randomnessCp = 0;
        break;
    case ComputerGameSettings::BuiltinDifficulty::Strong: {
        config.maxDepth = 12;
        config.quiescenceDepth = 8;
        const qint64 budget = safeRemaining > 0
                                  ? (safeRemaining / 25) + (safeIncrement * 3) / 4
                                  : 1500;
        config.maxMilliseconds =
            static_cast<int>(std::clamp<qint64>(budget, 200, 4000));
        config.useBook = true;
        config.randomnessCp = 0;
        break;
    }
    }

    // Never spend more than a quarter of the remaining clock on a single move
    // so the built-in opponent does not flag in low-time situations.
    if (safeRemaining > 0) {
        const int clockCap =
            static_cast<int>(std::max<qint64>(50, safeRemaining / 4));
        config.maxMilliseconds = std::min(config.maxMilliseconds, clockCap);
    }

    return config;
}

bool BuiltinEngineWorker::usesOpeningBook(
    ComputerGameSettings::BuiltinDifficulty difficulty) {
    return difficulty != ComputerGameSettings::BuiltinDifficulty::Beginner;
}

void BuiltinEngineWorker::beginRequest(quint64 requestId) {
    const quint64 cancelled =
        pendingCancel_.exchange(0, std::memory_order_relaxed);
    stopRequested_.store(cancelled == requestId, std::memory_order_relaxed);
    activeRequest_.store(requestId, std::memory_order_relaxed);
}

void BuiltinEngineWorker::endRequest(quint64 requestId) {
    quint64 current = requestId;
    activeRequest_.compare_exchange_strong(current, 0,
                                           std::memory_order_relaxed);
    stopRequested_.store(false, std::memory_order_relaxed);
}

HeuristicEval::SearchLimits BuiltinEngineWorker::limitsFor(
    quint64 requestId, int maxMilliseconds) const {
    HeuristicEval::SearchLimits limits;
    limits.maxMilliseconds = maxMilliseconds;
    limits.shouldStop = [this, requestId] {
        return stopRequested_.load(std::memory_order_relaxed) ||
               activeRequest_.load(std::memory_order_relaxed) != requestId;
    };
    return limits;
}

std::optional<Rules::Move> BuiltinEngineWorker::chooseMove(
    const Rules &position, const SearchConfig &config,
    const HeuristicEval::SearchLimits &limits) const {
    const HeuristicEval::SearchResult primary =
        HeuristicEval::search(position, config.maxDepth,
                              config.quiescenceDepth, limits);
    if (limits.shouldStop && limits.shouldStop()) {
        return std::nullopt;
    }

    // When randomness is disabled, or when a forced mate is on the board, play
    // the engine's best move directly.
    if (!primary.bestMove.has_value()) {
        // Under heavy CPU load or very low remaining time, the time budget may
        // expire before the first iteration completes. Fall back to a fast
        // 1-ply search without a time limit so a legal position never fails.
        const HeuristicEval::SearchResult fallback =
            HeuristicEval::search(position, 1, 0);
        if (fallback.bestMove.has_value()) {
            return fallback.bestMove;
        }
        const std::vector<Rules::Move> fallbackMoves = collectLegalMoves(position);
        return fallbackMoves.empty()
                   ? std::nullopt
                   : std::optional<Rules::Move>(fallbackMoves.front());
    }

    if (config.randomnessCp <= 0 || primary.mateIn.has_value() ||
        std::abs(primary.centipawns) >= MateAvoidRandomThreshold) {
        return primary.bestMove;
    }

    // Beginner variety: score each legal move with a 1-ply reply search and
    // pick randomly among the candidates within `randomnessCp` of the best.
    const std::vector<Rules::Move> legalMoves = collectLegalMoves(position);
    if (legalMoves.size() <= 1) {
        return primary.bestMove;
    }

    const int sideSign =
        position.currentPlayer() == Rules::Color::White ? 1 : -1;
    struct Candidate {
        Rules::Move move;
        int score = 0;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(legalMoves.size());
    int bestScore = std::numeric_limits<int>::min();

    for (const Rules::Move &move : legalMoves) {
        if (limits.shouldStop && limits.shouldStop()) {
            return std::nullopt;
        }
        Rules next = position;
        if (!next.tryMove(move)) {
            continue;
        }
        const int childDepth = std::max(1, config.maxDepth - 1);
        const HeuristicEval::SearchResult reply =
            HeuristicEval::search(next, childDepth, config.quiescenceDepth, limits);
        if (limits.shouldStop && limits.shouldStop()) {
            return std::nullopt;
        }
        const int moverScore = sideSign * reply.centipawns;
        bestScore = std::max(bestScore, moverScore);
        candidates.push_back({move, moverScore});
    }

    if (candidates.empty()) {
        return primary.bestMove;
    }

    // Avoid blundering into a forced mate when a safe move exists.
    if (bestScore >= MateAvoidRandomThreshold) {
        return primary.bestMove;
    }

    std::vector<Rules::Move> pool;
    pool.reserve(candidates.size());
    for (const Candidate &candidate : candidates) {
        if (candidate.score >= bestScore - config.randomnessCp) {
            pool.push_back(candidate.move);
        }
    }

    if (pool.empty()) {
        return primary.bestMove;
    }

    const std::size_t index =
        static_cast<std::size_t>(QRandomGenerator::global()->bounded(
            static_cast<quint32>(pool.size())));
    return pool.at(index);
}

void BuiltinEngineWorker::findBestMove(
    quint64 requestId, const QString &initialFen, const QStringList &uciMoves,
    ComputerGameSettings::BuiltinDifficulty difficulty,
    qint64 remainingMilliseconds, qint64 incrementMilliseconds) {
    beginRequest(requestId);

    Rules position;
    if (initialFen.isEmpty() || !position.loadFen(initialFen)) {
        position.reset();
    }

    for (const QString &uci : uciMoves) {
        const auto move = UciParser::parseMove(uci);
        if (!move.has_value() || !position.tryMove(*move)) {
            endRequest(requestId);
            emit searchFailed(
                requestId,
                tr("Could not replay the current position for the built-in engine."));
            return;
        }
    }

    const SearchConfig config = configForDifficulty(
        difficulty, remainingMilliseconds, incrementMilliseconds);
    const HeuristicEval::SearchLimits limits =
        limitsFor(requestId, config.maxMilliseconds);

    const std::optional<Rules::Move> bestMove =
        chooseMove(position, config, limits);
    const bool wasCancelled = stopRequested_.load(std::memory_order_relaxed) ||
                              activeRequest_.load(std::memory_order_relaxed) !=
                                  requestId;
    endRequest(requestId);

    if (wasCancelled) {
        emit searchCancelled(requestId);
        return;
    }

    if (!bestMove.has_value()) {
        emit searchFailed(
            requestId,
            tr("The built-in engine could not find a legal move."));
        return;
    }

    const QString uciText = UciParser::toUciMove(
        bestMove->from, bestMove->to, bestMove->promotion);
    emit bestMoveReady(requestId, uciText);
}

void BuiltinEngineWorker::cancelRequest(quint64 requestId) {
    if (activeRequest_.load(std::memory_order_relaxed) == requestId) {
        stopRequested_.store(true, std::memory_order_relaxed);
        return;
    }
    pendingCancel_.store(requestId, std::memory_order_relaxed);
}

void BuiltinEngineWorker::stop() {
    stopRequested_.store(true, std::memory_order_relaxed);
}

bool BuiltinEngineWorker::isBusy() const {
    return activeRequest_.load(std::memory_order_relaxed) != 0;
}
