#ifndef CHESSGUI_HEURISTICSEARCH_H
#define CHESSGUI_HEURISTICSEARCH_H

//
// Internal interface between the classical evaluation (heuristiceval.cpp) and
// the search built around it (heuristicsearch.cpp). Nothing here is part of the
// evaluator's public API, and no other file should include it.
//

#include "fastboard.h"
#include "heuristiceval.h"
#include "rules.h"

#include <array>
#include <optional>

namespace HeuristicSearch {

// Moves a position can hold, which sizes every move buffer the evaluator and
// the search hand to FastBoard::generatePseudoLegalMoves.
constexpr int MaxMoves = 256;

// +1 for White, -1 for Black: turns a score from White's point of view into the
// side to move's, which is what a negamax search needs.
[[nodiscard]] constexpr int signFor(Rules::Color color) {
    return color == Rules::Color::White ? 1 : -1;
}

[[nodiscard]] constexpr int signFor(FastColor color) {
    return color == White ? 1 : -1;
}

// Fast endgame draw & KPK probe shared between classical and NNUE leaf scoring.
// Returns true and writes White's score into `whiteOut` for unforceable
// insufficient material, wrong-coloured bishop+rook-pawn endings, and 3-piece
// KPK positions.
[[nodiscard]] bool tryEvaluateExactEndgame(const FastBoard &pos, int &whiteOut);

// The static score of a position (`pos` holds its incremental Zobrist and pawn
// keys), in centipawns from White's point of view, and the same value in
// `breakdown` with its per-term contributions when the caller wants them.
int evaluateBoard(const FastBoard &pos, bool inCheck,
                  HeuristicEval::EvalBreakdown *breakdown);

// Runtime POPCNT dispatch helpers for tests and verification.
enum class ClassicalEvalBackend { Auto, Generic, Popcnt };
[[nodiscard]] bool classicalEvalHasPopcntDispatch();
[[nodiscard]] bool classicalEvalRuntimeHasPopcnt();
int evaluateBoardWithBackend(const FastBoard &pos, bool inCheck,
                             HeuristicEval::EvalBreakdown *breakdown,
                             ClassicalEvalBackend backend);

// Drops the cache of pawn-structure scores the evaluation keeps by pawn key,
// which the search does together with its own caches.
void clearPawnCache();

// True when the side to move has at least one legal move, without the full scan
// `Rules::hasLegalMove` would do.
[[nodiscard]] bool hasAnyLegalMove(const Rules &rules);

// Static exchange evaluation of `move`: material the exchange is worth for the mover.
[[nodiscard]] int seeValue(const Rules &rules, const Rules::Move &move);

// Ordering score for a move, used by the search and testable in unit tests.
[[nodiscard]] int moveOrderingScore(const Rules &rules, const Rules::Move &move,
                                    const Rules::Move &tableMove = {},
                                    const Rules::Move &killer0 = {},
                                    const Rules::Move &killer1 = {});

// Test helpers to inspect transposition table behavior.
struct TranspositionEntry {
    int depth = 0;
    int score = 0;
    int staticEval = 0;
    int flag = 0;
    uint8_t generation = 0;
    Rules::Move move{};
};

void storeTransposition(quint64 key, int depth, int score, int flag,
                        const Rules::Move &move);
void storeTranspositionAtGeneration(quint64 key, int depth, int score, int flag,
                                    const Rules::Move &move, uint8_t generation,
                                    int staticEval = -32768);
[[nodiscard]] bool probeTranspositionEntry(quint64 key,
                                           TranspositionEntry &outEntry);
[[nodiscard]] uint8_t transpositionGeneration();
void setTranspositionGeneration(uint8_t generation);
void advanceTranspositionGeneration();
[[nodiscard]] quint64 ttKeyForPosition(const Rules &rules, bool useNnue);
// Writes the slot of `key` the way two workers interleaving on it would leave
// it: the key word of the first entry with the payload of the second. A probe
// has to reject it rather than hand the second payload to the first position.
void storeTornTransposition(quint64 key, int depth, int score, int flag,
                            const Rules::Move &move, int otherDepth, int otherScore, int otherFlag,
                            const Rules::Move &otherMove);
[[nodiscard]] bool probeTranspositionMove(quint64 key, Rules::Move &outMove);

struct NullMoveStats {
    qint64 totalAttempts = 0;
    qint64 nestedAttempts = 0;
    qint64 consecutiveAttempts = 0;
};
void resetNullMoveStats(bool enabled);
[[nodiscard]] NullMoveStats nullMoveStats();

// Taken by the evaluator: drops the transposition table and the evaluation
// cache, which it must do whenever the weights change because every cached
// score was computed with the previous ones.
void clearCaches();

// Thread-safe snapshot of the active EvalParams for concurrent search threads
// and evaluation calls.
[[nodiscard]] HeuristicEval::EvalParams snapshotEvalParams();

class ScopedEvalParamsSnapshot {
public:
    explicit ScopedEvalParamsSnapshot(const HeuristicEval::EvalParams &snapshot);
    ScopedEvalParamsSnapshot(const ScopedEvalParamsSnapshot &) = delete;
    ScopedEvalParamsSnapshot &operator=(const ScopedEvalParamsSnapshot &) = delete;
    ~ScopedEvalParamsSnapshot();

private:
    const HeuristicEval::EvalParams *prev_ = nullptr;
};

} // namespace HeuristicSearch

#endif // CHESSGUI_HEURISTICSEARCH_H
