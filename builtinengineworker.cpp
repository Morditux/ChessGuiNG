//
// Background worker that plays moves using the built-in HeuristicEval search.
//

#include "builtinengineworker.h"

#include <QMetaType>
#include <QRandomGenerator>

#include <algorithm>
#include <vector>

#include "uciparser.h"

namespace {

constexpr int MateAvoidRandomThreshold = HeuristicEval::MateScore - 512;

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

bool replayPosition(const QString &initialFen, const QStringList &uciMoves,
                    Rules &position) {
    if (initialFen.isEmpty() || !position.loadFen(initialFen)) {
        position.reset();
    }
    for (const QString &uci : uciMoves) {
        const auto move = UciParser::parseMove(uci);
        if (!move.has_value() || !position.tryMove(*move)) {
            return false;
        }
    }
    return true;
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
    qint64 incrementMilliseconds,
    qint64 moveOverheadMilliseconds) {
    SearchConfig config;
    const qint64 safeRemaining = std::max<qint64>(0, remainingMilliseconds);
    const qint64 safeIncrement = std::max<qint64>(0, incrementMilliseconds);
    const qint64 safeOverhead = std::max<qint64>(0, moveOverheadMilliseconds);
    const qint64 usableRemaining =
        safeRemaining > 0 ? std::max<qint64>(10, safeRemaining - safeOverhead)
                          : 0;

    switch (difficulty) {
    case ComputerGameSettings::BuiltinDifficulty::Beginner:
        config.maxDepth = 2;
        config.quiescenceDepth = 2;
        config.softMilliseconds = 80;
        config.maxMilliseconds = 150;
        config.useBook = false;
        config.randomnessCp = 120;
        break;
    case ComputerGameSettings::BuiltinDifficulty::Intermediate:
        config.maxDepth = 4;
        config.quiescenceDepth = 4;
        config.softMilliseconds = 250;
        config.maxMilliseconds = 500;
        config.useBook = true;
        config.randomnessCp = 0;
        break;
    case ComputerGameSettings::BuiltinDifficulty::Club:
        config.maxDepth = 8;
        config.quiescenceDepth = 6;
        config.softMilliseconds = 700;
        config.maxMilliseconds = 1500;
        config.useBook = true;
        config.randomnessCp = 0;
        break;
    case ComputerGameSettings::BuiltinDifficulty::Strong: {
        config.maxDepth = 24;
        config.quiescenceDepth = 64;
        const qint64 optimum =
            usableRemaining > 0
                ? (usableRemaining / 28) + (safeIncrement * 3) / 4
                : 1200;
        const qint64 maxAllowed =
            usableRemaining > 0 ? std::max<qint64>(250, usableRemaining / 4)
                                : 60000;
        const qint64 softCap = std::min<qint64>(maxAllowed, 600000);
        config.softMilliseconds =
            static_cast<int>(std::clamp<qint64>(optimum, 100, softCap));
        config.maxMilliseconds =
            static_cast<int>(std::clamp<qint64>(optimum * 3, 200, softCap));
        config.useBook = true;
        config.randomnessCp = 0;
        break;
    }
    }

    // Never spend more than a quarter of the remaining clock (minus move
    // overhead) on a single move so the built-in opponent does not flag in
    // low-time situations.
    if (safeRemaining > 0) {
        const int clockCap =
            static_cast<int>(std::max<qint64>(10, usableRemaining / 4));
        config.maxMilliseconds = std::min(config.maxMilliseconds, clockCap);
        config.softMilliseconds =
            std::min(config.softMilliseconds, config.maxMilliseconds);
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
    quint64 requestId, int softMilliseconds, int maxMilliseconds) const {
    HeuristicEval::SearchLimits limits;
    limits.softMilliseconds = softMilliseconds;
    limits.maxMilliseconds = maxMilliseconds;
    limits.shouldStop = [this, requestId] {
        return stopRequested_.load(std::memory_order_relaxed) ||
               activeRequest_.load(std::memory_order_relaxed) != requestId;
    };
    return limits;
}

std::pair<std::optional<Rules::Move>, std::optional<Rules::Move>>
BuiltinEngineWorker::chooseMove(
    const Rules &position, const SearchConfig &config,
    const HeuristicEval::SearchLimits &limits) const {
    if (config.randomnessCp > 0) {
        const std::vector<HeuristicEval::ScoredRootMove> scored =
            HeuristicEval::scoreRootMoves(position, config.maxDepth,
                                          config.quiescenceDepth, limits);
        if (limits.shouldStop && limits.shouldStop()) {
            return {std::nullopt, std::nullopt};
        }
        if (!scored.empty()) {
            const int bestScore = scored.front().centipawns;
            if (std::abs(bestScore) >= MateAvoidRandomThreshold ||
                scored.size() == 1) {
                return {scored.front().move, std::nullopt};
            }
            std::vector<Rules::Move> pool;
            pool.reserve(scored.size());
            for (const auto &entry : scored) {
                if (entry.centipawns >= bestScore - config.randomnessCp) {
                    pool.push_back(entry.move);
                }
            }
            if (!pool.empty()) {
                const std::size_t index = static_cast<std::size_t>(
                    QRandomGenerator::global()->bounded(
                        static_cast<quint32>(pool.size())));
                return {pool.at(index), std::nullopt};
            }
            return {scored.front().move, std::nullopt};
        }
    }

    const HeuristicEval::SearchResult primary =
        HeuristicEval::search(position, config.maxDepth,
                              config.quiescenceDepth, limits);
    if (limits.shouldStop && limits.shouldStop()) {
        return {std::nullopt, std::nullopt};
    }

    if (!primary.bestMove.has_value()) {
        // Under heavy CPU load or very low remaining time, the time budget may
        // expire before the first iteration completes. Fall back to a fast
        // 1-ply search without a time limit so a legal position never fails.
        const HeuristicEval::SearchResult fallback =
            HeuristicEval::search(position, 1, 0);
        if (fallback.bestMove.has_value()) {
            return {fallback.bestMove, std::nullopt};
        }
        return {firstLegalMove(position), std::nullopt};
    }

    std::optional<Rules::Move> ponderMove;
    if (primary.principalVariation.size() >= 2) {
        ponderMove = primary.principalVariation[1];
    }
    return {primary.bestMove, ponderMove};
}

void BuiltinEngineWorker::findBestMove(
    quint64 requestId, const QString &initialFen, const QStringList &uciMoves,
    ComputerGameSettings::BuiltinDifficulty difficulty,
    qint64 remainingMilliseconds, qint64 incrementMilliseconds) {
    beginRequest(requestId);

    Rules position;
    if (!replayPosition(initialFen, uciMoves, position)) {
        endRequest(requestId);
        emit searchFailed(
            requestId,
            tr("Could not replay the current position for the built-in engine."));
        return;
    }

    const SearchConfig config = configForDifficulty(
        difficulty, remainingMilliseconds, incrementMilliseconds);
    const HeuristicEval::SearchLimits limits =
        limitsFor(requestId, config.softMilliseconds, config.maxMilliseconds);

    const auto [bestMove, ponderMove] = chooseMove(position, config, limits);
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
    const QString ponderText =
        ponderMove.has_value()
            ? UciParser::toUciMove(ponderMove->from, ponderMove->to,
                                   ponderMove->promotion)
            : QString();
    emit bestMoveReady(requestId, uciText, ponderText);
}

void BuiltinEngineWorker::startPonder(quint64 requestId,
                                      const QString &initialFen,
                                      const QStringList &uciMoves,
                                      const QString &ponderMove) {
    beginRequest(requestId);

    Rules position;
    if (!replayPosition(initialFen, uciMoves, position)) {
        endRequest(requestId);
        return;
    }
    if (!ponderMove.isEmpty()) {
        const auto parsedPonder = UciParser::parseMove(ponderMove);
        if (parsedPonder.has_value()) {
            position.tryMove(*parsedPonder);
        }
    }

    HeuristicEval::SearchLimits limits = limitsFor(requestId, 0, 8000);
    limits.singleThreaded = true;
    (void)HeuristicEval::search(position, 16, 8, limits);

    endRequest(requestId);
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
