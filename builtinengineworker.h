//
// Background worker that plays moves using the built-in HeuristicEval search.
//
// Runs on a dedicated QThread owned by GameController so the GUI stays
// responsive while the built-in opponent is thinking, and polls atomic flags
// through SearchLimits::shouldStop so cancelling a turn or closing the window
// aborts promptly.
//

#ifndef CHESSGUI_BUILTINENGINEWORKER_H
#define CHESSGUI_BUILTINENGINEWORKER_H

#include <QObject>
#include <QString>
#include <QStringList>

#include <atomic>
#include <optional>

#include "computergamesettings.h"
#include "heuristiceval.h"
#include "rules.h"

class BuiltinEngineWorker : public QObject {
    Q_OBJECT

public:
    struct SearchConfig {
        int maxDepth = 8;
        int quiescenceDepth = 6;
        int softMilliseconds = 0;
        int maxMilliseconds = 1500;
        bool useBook = true;
        // When positive, legal moves within this centipawn window of the best
        // shallow score may be chosen at random to keep Beginner games human
        // and varied.
        int randomnessCp = 0;
    };

    explicit BuiltinEngineWorker(QObject *parent = nullptr);

    // Maps a difficulty preset and the engine's remaining clock to concrete
    // search parameters. Pure and deterministic for unit testing.
    [[nodiscard]] static SearchConfig configForDifficulty(
        ComputerGameSettings::BuiltinDifficulty difficulty,
        qint64 remainingMilliseconds,
        qint64 incrementMilliseconds,
        qint64 moveOverheadMilliseconds = 10);

    [[nodiscard]] static bool usesOpeningBook(
        ComputerGameSettings::BuiltinDifficulty difficulty);

public slots:
    // Replays `initialFen` + `uciMoves` (preserving repetition history) and
    // searches for a move according to `difficulty` and the remaining clock.
    void findBestMove(quint64 requestId, const QString &initialFen,
                      const QStringList &uciMoves,
                      ComputerGameSettings::BuiltinDifficulty difficulty,
                      qint64 remainingMilliseconds,
                      qint64 incrementMilliseconds);

    // Optional background pondering in Strong mode during the human's turn.
    // Warms the shared transposition table and exits cleanly when cancelled.
    void startPonder(quint64 requestId, const QString &initialFen,
                     const QStringList &uciMoves,
                     const QString &ponderMove);

    // Direct thread-safe cancellation (atomic flags only).
    void cancelRequest(quint64 requestId);
    void stop();
    [[nodiscard]] bool isBusy() const;

signals:
    void bestMoveReady(quint64 requestId, const QString &uciMove,
                       const QString &ponderMove);
    void searchCancelled(quint64 requestId);
    void searchFailed(quint64 requestId, const QString &reason);

private:
    void beginRequest(quint64 requestId);
    void endRequest(quint64 requestId);
    [[nodiscard]] HeuristicEval::SearchLimits limitsFor(
        quint64 requestId, int softMilliseconds, int maxMilliseconds) const;
    [[nodiscard]] std::pair<std::optional<Rules::Move>, std::optional<Rules::Move>>
    chooseMove(const Rules &position, const SearchConfig &config,
               const HeuristicEval::SearchLimits &limits) const;

    std::atomic<quint64> activeRequest_{0};
    std::atomic<bool> stopRequested_{false};
    std::atomic<quint64> pendingCancel_{0};
};

#endif // CHESSGUI_BUILTINENGINEWORKER_H
