//
// In-process UCI engine backend powered by ChessGui's built-in NNUE /
// classical HeuristicEval search.
//
// Exposes the exact same EngineBackend interface as UciEngine (local external
// executable) and ChessGatewayClient (remote engine), so live analysis,
// MultiPV, whole-game audits, move previews, UCI options and the UCI log work
// identically with the built-in engine.
//

#ifndef CHESSGUI_BUILTINENGINE_H
#define CHESSGUI_BUILTINENGINE_H

#include <QMap>
#include <QString>
#include <QStringList>

#include <atomic>
#include <memory>

#include "enginebackend.h"

class QThread;

class BuiltinEngine : public EngineBackend {
    Q_OBJECT

public:
    using State = EngineBackend::State;

    static constexpr int DefaultHashMegabytes = 32;
    static constexpr int MinHashMegabytes = 4;
    static constexpr int MaxHashMegabytes = 4096;
    static constexpr int MinThreads = 0; // 0 = automatic
    static constexpr int MaxThreads = 16;
    static constexpr int DefaultMoveOverheadMs = 10;
    static constexpr int MinMoveOverheadMs = 0;
    static constexpr int MaxMoveOverheadMs = 5000;

    explicit BuiltinEngine(QObject *parent = nullptr);
    ~BuiltinEngine() override;

    bool startEngine();
    void stopEngine();

    [[nodiscard]] bool isConnected() const override;

    // Configuration persisted by AppConfig and edited through either
    // BuiltinEngineDialog or UciOptionsDialog.
    void setThreads(int threads);
    [[nodiscard]] int threads() const;
    [[nodiscard]] int effectiveThreads() const;

    void setHashMegabytes(int megabytes);
    [[nodiscard]] int hashMegabytes() const;

    void setUseNnue(bool enabled);
    [[nodiscard]] bool useNnue() const;

    void setMoveOverheadMs(int ms);
    [[nodiscard]] int moveOverheadMs() const;

    // Sets a custom NNUE network path (empty string selects the default
    // bundled/detected network). Returns true when the requested network is
    // loaded or when empty and falling back cleanly; returns false with an
    // error message if an explicit non-empty file fails to load.
    bool setNnuePath(const QString &filePath, QString *errorOut = nullptr);
    [[nodiscard]] QString nnuePath() const;

    void clearHash();

    // Current values of all exposed UCI options, for pre-populating
    // UciOptionsDialog without mixing external engine options.
    [[nodiscard]] QMap<QString, QString> currentOptionValues() const;

    [[nodiscard]] static QString displayNameForEvaluator(bool useNnue);

private slots:
    void onWorkerInfoLine(quint64 searchId, const QString &line);
    void onWorkerSearchFinished(quint64 searchId, const QString &bestMove,
                                const QString &ponder);

private:
    [[nodiscard]] bool canSendUciCommands() const override;
    void transmitUciCommand(const QString &command) override;

    void ensureWorkerStarted();
    void cancelActiveSearch();
    void handleUciCommand();
    void handlePositionCommand(const QString &command);
    void handleSetOptionCommand(const QString &command);
    void handleGoCommand(const QString &command);
    void updateActiveEngineName();

    QThread *workerThread_ = nullptr;
    QObject *worker_ = nullptr;
    bool active_ = false;
    quint64 sessionId_ = 0;
    quint64 activeSearchId_ = 0;
    std::shared_ptr<std::atomic<bool>> activeCancelFlag_;
    std::shared_ptr<std::atomic<bool>> activePonderHitFlag_;
    std::shared_ptr<std::atomic<qint64>> activePonderHitTimeNs_;
    bool activePonder_ = false;

    QString currentFen_;
    QStringList currentMoves_;

    int threads_ = 0; // 0 = automatic (follows HeuristicEval::searchThreads())
    int hashMegabytes_ = DefaultHashMegabytes;
    int multiPv_ = 1;
    int moveOverheadMs_ = DefaultMoveOverheadMs;
    bool useNnue_ = true;
    QString nnuePath_;
};

#endif // CHESSGUI_BUILTINENGINE_H
