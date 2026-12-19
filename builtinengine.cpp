//
// In-process UCI engine backend powered by ChessGui's built-in NNUE /
// classical HeuristicEval search.
//

#include "builtinengine.h"

#include <QMetaObject>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

#include "builtinengineworker.h"
#include "heuristiceval.h"
#include "nnue.h"
#include "rules.h"
#include "uciparser.h"

namespace {

constexpr int MaxAnalysisDepth = 64;
constexpr int AnalysisQuiescenceDepth = 64;

struct SearchJob {
    quint64 searchId = 0;
    QString initialFen;
    QStringList moves;
    int maxDepth = MaxAnalysisDepth;
    qint64 maxNodes = 0;
    int softMilliseconds = 0;
    int maxMilliseconds = 0;
    int maxThreads = 0;
    int multiPv = 1;
    bool useNnue = true;
    bool infinite = false;
    bool ponder = false;
};

bool replayPosition(const QString &initialFen, const QStringList &moves,
                    Rules &position) {
    if (initialFen.isEmpty() || !position.loadFen(initialFen)) {
        position.reset();
    }
    for (const QString &uci : moves) {
        const auto move = UciParser::parseMove(uci);
        if (!move.has_value() || !position.tryMove(*move)) {
            return false;
        }
    }
    return true;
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

QString formatInfoLine(const HeuristicEval::IterationInfo &info) {
    QString scorePart;
    if (info.mateIn.has_value()) {
        scorePart = QStringLiteral("mate %1").arg(*info.mateIn);
    } else {
        scorePart = QStringLiteral("cp %1").arg(info.centipawns);
    }

    const qint64 elapsed = std::max<qint64>(0, info.elapsedMilliseconds);
    const qint64 nps = elapsed > 0
                           ? (info.nodes * 1000) / elapsed
                           : info.nodes * 1000;

    QStringList pvTokens;
    pvTokens.reserve(static_cast<int>(info.principalVariation.size()));
    for (const Rules::Move &move : info.principalVariation) {
        pvTokens.append(
            UciParser::toUciMove(move.from, move.to, move.promotion));
    }

    QString line = QStringLiteral("info depth %1 seldepth %2 multipv %3 score %4 "
                                  "nodes %5 nps %6 hashfull %7 time %8")
                       .arg(info.depth)
                       .arg(info.seldepth)
                       .arg(info.multiPv)
                       .arg(scorePart)
                       .arg(info.nodes)
                       .arg(nps)
                       .arg(info.hashfull)
                       .arg(elapsed);
    if (!pvTokens.isEmpty()) {
        line += QStringLiteral(" pv ") + pvTokens.join(QChar(' '));
    }
    return line;
}

} // namespace

BuiltinEngine::BuiltinEngine(QObject *parent)
    : EngineBackend(displayNameForEvaluator(true), parent) {
}

BuiltinEngine::~BuiltinEngine() {
    blockSignals(true);
    stopEngine();
    if (workerThread_ != nullptr) {
        workerThread_->quit();
        workerThread_->wait();
    }
}

QString BuiltinEngine::displayNameForEvaluator(bool useNnue) {
    if (useNnue && Nnue::activeNetwork() != nullptr) {
        return QStringLiteral("ChessGui Engine (NNUE)");
    }
    return QStringLiteral("ChessGui Engine (Classical)");
}

void BuiltinEngine::ensureWorkerStarted() {
    if (workerThread_ != nullptr) {
        return;
    }
    workerThread_ = new QThread(this);
    worker_ = new QObject;
    worker_->moveToThread(workerThread_);
    connect(workerThread_, &QThread::finished, worker_, &QObject::deleteLater);
    workerThread_->start();
}

void BuiltinEngine::cancelActiveSearch() {
    ++activeSearchId_;
    activePonder_ = false;
    activePonderHitTimeNs_.reset();
    if (activePonderHitFlag_ != nullptr) {
        activePonderHitFlag_->store(true, std::memory_order_release);
        activePonderHitFlag_.reset();
    }
    if (activeCancelFlag_ != nullptr) {
        activeCancelFlag_->store(true, std::memory_order_release);
        activeCancelFlag_.reset();
    }
}

bool BuiltinEngine::startEngine() {
    stopEngine();
    ensureWorkerStarted();

    const QString name = displayNameForEvaluator(useNnue_);
    setDefaultEngineName(name);
    resetEngineSession();
    currentMultiPv_ = 1;
    multiPv_ = 1;
    currentFen_.clear();
    currentMoves_.clear();

    active_ = true;
    ++sessionId_;
    setState(State::Initializing);
    sendRawCommand(QStringLiteral("uci"));
    return true;
}

void BuiltinEngine::stopEngine() {
    cancelActiveSearch();
    ++sessionId_;
    active_ = false;
    clearSearchState();
    currentFen_.clear();
    currentMoves_.clear();
    setState(State::Disconnected);
}

bool BuiltinEngine::isConnected() const {
    return active_ && state_ != State::Disconnected &&
           state_ != State::Initializing;
}

void BuiltinEngine::setThreads(int threads) {
    threads_ = std::clamp(threads, MinThreads, MaxThreads);
}

int BuiltinEngine::threads() const {
    return threads_;
}

int BuiltinEngine::effectiveThreads() const {
    return threads_ > 0 ? threads_ : HeuristicEval::searchThreads();
}

void BuiltinEngine::setHashMegabytes(int megabytes) {
    hashMegabytes_ = std::clamp(megabytes, MinHashMegabytes, MaxHashMegabytes);
    HeuristicEval::setTranspositionTableMegabytes(hashMegabytes_);
}

int BuiltinEngine::hashMegabytes() const {
    return hashMegabytes_;
}

void BuiltinEngine::setUseNnue(bool enabled) {
    if (useNnue_ != enabled) {
        useNnue_ = enabled;
        clearHash();
    }
    updateActiveEngineName();
}

bool BuiltinEngine::useNnue() const {
    return useNnue_;
}

void BuiltinEngine::setMoveOverheadMs(int ms) {
    moveOverheadMs_ = std::clamp(ms, MinMoveOverheadMs, MaxMoveOverheadMs);
}

int BuiltinEngine::moveOverheadMs() const {
    return moveOverheadMs_;
}

bool BuiltinEngine::setNnuePath(const QString &filePath, QString *errorOut) {
    const QString trimmed = filePath.trimmed();
    if (trimmed.isEmpty() ||
        trimmed.compare(QStringLiteral("<empty>"), Qt::CaseInsensitive) == 0) {
        nnuePath_.clear();
        const QString defaultPath = Nnue::findDefaultNetworkPath();
        if (!defaultPath.isEmpty()) {
            const auto active = Nnue::activeNetwork();
            if (active == nullptr || active->loadedPath() != defaultPath) {
                if (Nnue::loadActiveNetwork(defaultPath)) {
                    clearHash();
                }
            }
        }
        updateActiveEngineName();
        return true;
    }

    QString loadError;
    if (!Nnue::loadActiveNetwork(trimmed, &loadError)) {
        if (errorOut != nullptr) {
            *errorOut = loadError;
        }
        return false;
    }

    nnuePath_ = trimmed;
    clearHash();
    updateActiveEngineName();
    return true;
}

QString BuiltinEngine::nnuePath() const {
    return nnuePath_;
}

void BuiltinEngine::clearHash() {
    cancelActiveSearch();
    if (worker_ != nullptr && workerThread_ != nullptr &&
        workerThread_->isRunning()) {
        QMetaObject::invokeMethod(
            worker_,
            []() { HeuristicEval::clearSearchCache(); },
            Qt::QueuedConnection);
        return;
    }
    HeuristicEval::clearSearchCache();
}

QMap<QString, QString> BuiltinEngine::currentOptionValues() const {
    QMap<QString, QString> values;
    values.insert(QStringLiteral("Threads"), QString::number(effectiveThreads()));
    values.insert(QStringLiteral("Hash"), QString::number(hashMegabytes_));
    values.insert(QStringLiteral("MultiPV"), QString::number(multiPv_));
    values.insert(QStringLiteral("Use NNUE"),
                  useNnue_ ? QStringLiteral("true") : QStringLiteral("false"));
    values.insert(QStringLiteral("EvalFile"), nnuePath_);
    values.insert(QStringLiteral("Move Overhead"),
                  QString::number(moveOverheadMs_));
    return values;
}

void BuiltinEngine::updateActiveEngineName() {
    const QString name = displayNameForEvaluator(useNnue_);
    setDefaultEngineName(name);
    if (active_) {
        engineName_ = name;
    }
}

bool BuiltinEngine::canSendUciCommands() const {
    return active_;
}

void BuiltinEngine::transmitUciCommand(const QString &command) {
    if (!active_) {
        return;
    }

    const QString trimmed = command.trimmed();
    if (trimmed.isEmpty()) {
        return;
    }

    if (trimmed == QStringLiteral("uci")) {
        handleUciCommand();
    } else if (trimmed == QStringLiteral("isready")) {
        ensureWorkerStarted();
        const quint64 expectedSession = sessionId_;
        QMetaObject::invokeMethod(
            worker_,
            [this, expectedSession]() {
                QMetaObject::invokeMethod(
                    this,
                    [this, expectedSession]() {
                        if (!active_ || sessionId_ != expectedSession) {
                            return;
                        }
                        handleLine(QStringLiteral("readyok"));
                    },
                    Qt::QueuedConnection);
            },
            Qt::QueuedConnection);
    } else if (trimmed == QStringLiteral("ucinewgame")) {
        clearHash();
    } else if (trimmed == QStringLiteral("stop")) {
        if (activeCancelFlag_ != nullptr) {
            activeCancelFlag_->store(true, std::memory_order_release);
        }
    } else if (trimmed == QStringLiteral("ponderhit")) {
        if (activePonder_) {
            activePonder_ = false;
            if (activePonderHitTimeNs_ != nullptr) {
                const qint64 nowNs =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
                activePonderHitTimeNs_->store(nowNs, std::memory_order_release);
            }
            if (activePonderHitFlag_ != nullptr) {
                activePonderHitFlag_->store(true, std::memory_order_release);
            }
        }
    } else if (trimmed == QStringLiteral("quit")) {
        cancelActiveSearch();
    } else if (trimmed.startsWith(QStringLiteral("position "))) {
        handlePositionCommand(trimmed);
    } else if (trimmed.startsWith(QStringLiteral("setoption "))) {
        handleSetOptionCommand(trimmed);
    } else if (trimmed == QStringLiteral("go") ||
               trimmed.startsWith(QStringLiteral("go "))) {
        handleGoCommand(trimmed);
    }
}

void BuiltinEngine::handleUciCommand() {
    const quint64 expectedSession = sessionId_;
    const QString name = displayNameForEvaluator(useNnue_);
    const int defaultThreads = std::clamp(effectiveThreads(), 1, MaxThreads);
    const QString defaultEvalFile = nnuePath_.isEmpty()
                                        ? QStringLiteral("<empty>")
                                        : nnuePath_;

    QTimer::singleShot(0, this, [this, expectedSession, name, defaultThreads,
                                 defaultEvalFile]() {
        if (!active_ || sessionId_ != expectedSession) {
            return;
        }
        handleLine(QStringLiteral("id name %1").arg(name));
        handleLine(QStringLiteral("id author ChessGui"));
        handleLine(
            QStringLiteral("option name Threads type spin default %1 min 1 max %2")
                .arg(defaultThreads)
                .arg(MaxThreads));
        handleLine(
            QStringLiteral("option name Hash type spin default %1 min %2 max %3")
                .arg(hashMegabytes_)
                .arg(MinHashMegabytes)
                .arg(MaxHashMegabytes));
        handleLine(
            QStringLiteral("option name MultiPV type spin default %1 min 1 max 8")
                .arg(multiPv_));
        handleLine(
            QStringLiteral("option name Use NNUE type check default %1")
                .arg(useNnue_ ? QStringLiteral("true")
                              : QStringLiteral("false")));
        handleLine(
            QStringLiteral("option name EvalFile type string default %1")
                .arg(defaultEvalFile));
        handleLine(
            QStringLiteral("option name Move Overhead type spin default %1 min %2 max %3")
                .arg(moveOverheadMs_)
                .arg(MinMoveOverheadMs)
                .arg(MaxMoveOverheadMs));
        handleLine(QStringLiteral("option name Clear Hash type button"));
        handleLine(QStringLiteral("uciok"));
    });
}

void BuiltinEngine::handlePositionCommand(const QString &command) {
    currentFen_.clear();
    currentMoves_.clear();

    const QStringList tokens =
        command.split(QChar(' '), Qt::SkipEmptyParts);
    if (tokens.size() < 2) {
        return;
    }

    int idx = 1;
    if (tokens[idx] == QStringLiteral("startpos")) {
        ++idx;
    } else if (tokens[idx] == QStringLiteral("fen")) {
        ++idx;
        QStringList fenParts;
        while (idx < tokens.size() && tokens[idx] != QStringLiteral("moves")) {
            fenParts.append(tokens[idx]);
            ++idx;
        }
        currentFen_ = fenParts.join(QChar(' '));
    }

    if (idx < tokens.size() && tokens[idx] == QStringLiteral("moves")) {
        ++idx;
        while (idx < tokens.size()) {
            currentMoves_.append(tokens[idx]);
            ++idx;
        }
    }
}

void BuiltinEngine::handleSetOptionCommand(const QString &command) {
    // UCI format: setoption name <id> [value <x>]
    const int namePos = command.indexOf(QStringLiteral("name "));
    if (namePos < 0) {
        return;
    }
    const QString remainder = command.mid(namePos + 5);
    const int valuePos = remainder.indexOf(QStringLiteral(" value "));
    const QString name =
        (valuePos >= 0 ? remainder.left(valuePos) : remainder).trimmed();
    const QString value =
        valuePos >= 0 ? remainder.mid(valuePos + 7).trimmed() : QString();

    if (name.compare(QStringLiteral("Threads"), Qt::CaseInsensitive) == 0) {
        bool ok = false;
        const int parsed = value.toInt(&ok);
        if (ok) {
            setThreads(parsed);
        }
    } else if (name.compare(QStringLiteral("Hash"), Qt::CaseInsensitive) == 0) {
        bool ok = false;
        const int parsed = value.toInt(&ok);
        if (ok) {
            setHashMegabytes(parsed);
        }
    } else if (name.compare(QStringLiteral("MultiPV"), Qt::CaseInsensitive) == 0) {
        bool ok = false;
        const int parsed = value.toInt(&ok);
        if (ok) {
            multiPv_ = std::clamp(parsed, 1, 8);
        }
    } else if (name.compare(QStringLiteral("Use NNUE"), Qt::CaseInsensitive) == 0) {
        const bool enabled =
            value.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0 ||
            value == QStringLiteral("1");
        setUseNnue(enabled);
    } else if (name.compare(QStringLiteral("EvalFile"), Qt::CaseInsensitive) == 0) {
        QString err;
        if (!setNnuePath(value, &err)) {
            emit errorOccurred(
                err.isEmpty()
                    ? tr("Could not load NNUE network: %1").arg(value)
                    : err);
        }
    } else if (name.compare(QStringLiteral("Move Overhead"), Qt::CaseInsensitive) == 0) {
        bool ok = false;
        const int parsed = value.toInt(&ok);
        if (ok) {
            setMoveOverheadMs(parsed);
        }
    } else if (name.compare(QStringLiteral("Clear Hash"), Qt::CaseInsensitive) == 0) {
        clearHash();
    }
}

void BuiltinEngine::handleGoCommand(const QString &command) {
    ensureWorkerStarted();
    cancelActiveSearch();

    SearchJob job;
    job.searchId = ++activeSearchId_;
    job.initialFen = currentFen_;
    job.moves = currentMoves_;
    job.maxDepth = MaxAnalysisDepth;
    job.maxThreads = effectiveThreads();
    job.multiPv = multiPv_;
    job.useNnue = useNnue_;

    qint64 wtime = -1;
    qint64 btime = -1;
    qint64 winc = 0;
    qint64 binc = 0;
    bool hasTimedClock = false;

    const QStringList tokens = command.split(QChar(' '), Qt::SkipEmptyParts);
    for (int i = 1; i < tokens.size(); ++i) {
        const QString &tok = tokens[i];
        if (tok == QStringLiteral("depth") && i + 1 < tokens.size()) {
            bool ok = false;
            const int d = tokens[++i].toInt(&ok);
            if (ok && d > 0) {
                job.maxDepth = std::clamp(d, 1, MaxAnalysisDepth);
            }
        } else if (tok == QStringLiteral("nodes") && i + 1 < tokens.size()) {
            bool ok = false;
            const qint64 n = tokens[++i].toLongLong(&ok);
            if (ok && n > 0) {
                job.maxNodes = n;
            }
        } else if (tok == QStringLiteral("ponder")) {
            job.ponder = true;
        } else if (tok == QStringLiteral("infinite")) {
            job.infinite = true;
            job.maxDepth = MaxAnalysisDepth;
        } else if (tok == QStringLiteral("movetime") && i + 1 < tokens.size()) {
            bool ok = false;
            const int ms = tokens[++i].toInt(&ok);
            if (ok && ms > 0) {
                job.maxMilliseconds =
                    std::max(1, ms - std::min(moveOverheadMs_, ms / 2));
            }
        } else if (tok == QStringLiteral("wtime") && i + 1 < tokens.size()) {
            bool ok = false;
            const qint64 ms = tokens[++i].toLongLong(&ok);
            if (ok) {
                wtime = std::max<qint64>(0, ms);
                hasTimedClock = true;
            }
        } else if (tok == QStringLiteral("btime") && i + 1 < tokens.size()) {
            bool ok = false;
            const qint64 ms = tokens[++i].toLongLong(&ok);
            if (ok) {
                btime = std::max<qint64>(0, ms);
                hasTimedClock = true;
            }
        } else if (tok == QStringLiteral("winc") && i + 1 < tokens.size()) {
            bool ok = false;
            const qint64 ms = tokens[++i].toLongLong(&ok);
            if (ok) {
                winc = std::max<qint64>(0, ms);
            }
        } else if (tok == QStringLiteral("binc") && i + 1 < tokens.size()) {
            bool ok = false;
            const qint64 ms = tokens[++i].toLongLong(&ok);
            if (ok) {
                binc = std::max<qint64>(0, ms);
            }
        }
    }

    if (hasTimedClock) {
        Rules probe;
        replayPosition(job.initialFen, job.moves, probe);
        const bool whiteToMove = probe.currentPlayer() == Rules::Color::White;
        const qint64 remaining = whiteToMove ? std::max<qint64>(0, wtime)
                                             : std::max<qint64>(0, btime);
        const qint64 increment = whiteToMove ? winc : binc;
        const auto cfg = BuiltinEngineWorker::configForDifficulty(
            ComputerGameSettings::BuiltinDifficulty::Strong,
            remaining, increment, moveOverheadMs_);
        job.maxDepth = job.ponder ? MaxAnalysisDepth : cfg.maxDepth;
        job.softMilliseconds = cfg.softMilliseconds;
        job.maxMilliseconds = cfg.maxMilliseconds;
    }

    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    auto ponderHitFlag = std::make_shared<std::atomic<bool>>(false);
    auto ponderHitTimeNs = std::make_shared<std::atomic<qint64>>(0);
    activeCancelFlag_ = cancelFlag;
    activePonderHitFlag_ = ponderHitFlag;
    activePonderHitTimeNs_ = ponderHitTimeNs;
    activePonder_ = job.ponder;

    QMetaObject::invokeMethod(
        worker_,
        [this, job, cancelFlag, ponderHitFlag, ponderHitTimeNs]() {
            const quint64 searchId = job.searchId;
            auto postInfo = [this, searchId](const QString &line) {
                QMetaObject::invokeMethod(
                    this,
                    [this, searchId, line]() {
                        onWorkerInfoLine(searchId, line);
                    },
                    Qt::QueuedConnection);
            };
            auto postFinished = [this, searchId](const QString &bestMove,
                                                 const QString &ponder) {
                QMetaObject::invokeMethod(
                    this,
                    [this, searchId, bestMove, ponder]() {
                        onWorkerSearchFinished(searchId, bestMove, ponder);
                    },
                    Qt::QueuedConnection);
            };
            auto waitForStopOrPonderHit = [&]() {
                while ((job.infinite || job.ponder) &&
                       !cancelFlag->load(std::memory_order_acquire) &&
                       !ponderHitFlag->load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            };

            Rules position;
            if (!replayPosition(job.initialFen, job.moves, position)) {
                postFinished(QStringLiteral("(none)"), QString());
                return;
            }

            // Terminal positions emit an exact UCI score immediately (matching
            // Stockfish and the game audit's zero-depth mate handling).
            const Rules::Color sideToMove = position.currentPlayer();
            if (position.isCheckmate(sideToMove)) {
                postInfo(QStringLiteral("info depth 0 score mate 0"));
                waitForStopOrPonderHit();
                postFinished(QStringLiteral("(none)"), QString());
                return;
            }
            if (position.isStalemate(sideToMove) ||
                position.isInsufficientMaterial() ||
                position.isFiftyMoveRule() ||
                position.isThreefoldRepetition()) {
                postInfo(QStringLiteral("info depth 0 score cp 0"));
                waitForStopOrPonderHit();
                postFinished(QStringLiteral("(none)"), QString());
                return;
            }

            HeuristicEval::SearchLimits limits;
            limits.maxNodes = job.maxNodes;
            limits.softMilliseconds = job.ponder ? 0 : job.softMilliseconds;
            limits.maxMilliseconds = job.ponder ? 0 : job.maxMilliseconds;
            if (job.ponder) {
                limits.ponderHitTimeNs = ponderHitTimeNs;
                limits.ponderSoftMilliseconds = job.softMilliseconds;
                limits.ponderMaxMilliseconds = job.maxMilliseconds;
            }
            limits.maxThreads = job.maxThreads;
            limits.multiPv = job.multiPv;
            limits.useNnue = job.useNnue;
            limits.shouldStop = [cancelFlag]() {
                return cancelFlag->load(std::memory_order_relaxed);
            };

            bool emittedAnyInfo = false;
            limits.onIteration =
                [&postInfo, &emittedAnyInfo,
                 cancelFlag](const HeuristicEval::IterationInfo &info) {
                    if (cancelFlag->load(std::memory_order_relaxed)) {
                        return;
                    }
                    emittedAnyInfo = true;
                    postInfo(formatInfoLine(info));
                };

            HeuristicEval::SearchResult res = HeuristicEval::search(
                position, job.maxDepth, AnalysisQuiescenceDepth, limits);

            std::optional<Rules::Move> bestMove = res.bestMove;
            std::optional<Rules::Move> ponderMove;
            if (res.principalVariation.size() >= 2) {
                ponderMove = res.principalVariation[1];
            }

            if (!bestMove.has_value()) {
                if (!cancelFlag->load(std::memory_order_relaxed)) {
                    HeuristicEval::SearchLimits fallbackLimits;
                    fallbackLimits.maxThreads = 1;
                    fallbackLimits.useNnue = job.useNnue;
                    const HeuristicEval::SearchResult fallback =
                        HeuristicEval::search(position, 1, 0, fallbackLimits);
                    bestMove = fallback.bestMove;
                    if (!emittedAnyInfo && bestMove.has_value()) {
                        HeuristicEval::IterationInfo info;
                        info.depth = 1;
                        info.seldepth = 1;
                        info.multiPv = 1;
                        const bool whiteToMove =
                            position.currentPlayer() == Rules::Color::White;
                        info.centipawns = whiteToMove ? fallback.centipawns
                                                      : -fallback.centipawns;
                        if (fallback.mateIn.has_value()) {
                            info.mateIn = whiteToMove ? *fallback.mateIn
                                                      : -(*fallback.mateIn);
                        }
                        info.nodes = fallback.nodes;
                        info.principalVariation = {*bestMove};
                        postInfo(formatInfoLine(info));
                    }
                }
                if (!bestMove.has_value()) {
                    bestMove = firstLegalMove(position);
                }
            }

            const QString bestUci =
                bestMove.has_value()
                    ? UciParser::toUciMove(bestMove->from, bestMove->to,
                                           bestMove->promotion)
                    : QStringLiteral("(none)");
            const QString ponderUci =
                ponderMove.has_value()
                    ? UciParser::toUciMove(ponderMove->from, ponderMove->to,
                                           ponderMove->promotion)
                    : QString();

            waitForStopOrPonderHit();
            postFinished(bestUci, ponderUci);
        },
        Qt::QueuedConnection);
}

void BuiltinEngine::onWorkerInfoLine(quint64 searchId, const QString &line) {
    if (!active_ || searchId != activeSearchId_) {
        return;
    }
    handleLine(line);
}

void BuiltinEngine::onWorkerSearchFinished(quint64 searchId,
                                           const QString &bestMove,
                                           const QString &ponder) {
    if (!active_ || searchId != activeSearchId_) {
        return;
    }
    activeCancelFlag_.reset();
    activePonderHitFlag_.reset();
    activePonderHitTimeNs_.reset();
    activePonder_ = false;

    QString line = QStringLiteral("bestmove %1").arg(bestMove);
    if (!ponder.isEmpty()) {
        line += QStringLiteral(" ponder ") + ponder;
    }
    handleLine(line);
}
