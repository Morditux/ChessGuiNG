#include "heuristicsearch.h"
#include "nnue.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <vector>
#if defined(__linux__)
#include <sys/mman.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define CHESSGUI_PREFETCH(addr) __builtin_prefetch(addr)
#else
#define CHESSGUI_PREFETCH(addr) ((void)0)
#endif

using namespace HeuristicSearch;

constexpr int MateScore = HeuristicEval::MateScore;

namespace {

std::atomic<bool> g_collectNullMoveStats{false};
std::atomic<qint64> g_nmpTotalAttempts{0};
std::atomic<qint64> g_nmpNestedAttempts{0};
std::atomic<qint64> g_nmpConsecutiveAttempts{0};

constexpr int SearchInfinity = MateScore * 4;
constexpr int MateThreshold = MateScore - 256;
constexpr int MaxEvalScore = MateScore - 512;
constexpr int MaxSearchPly = 64;
constexpr int MaxDoubleExtensions = 5;
constexpr int DeltaPruningMargin = 200;
constexpr int MaxHistory = 16384;
constexpr int MaxGameRepHistory = 128;
constexpr int MaxTotalRepKeys = MaxGameRepHistory + MaxSearchPly + 4;
constexpr int MaxCheckExtensions = 8;

constexpr int TtEmpty = 0;
constexpr int TtExact = 1;
constexpr int TtLower = 2;
constexpr int TtUpper = 3;
constexpr int TtEvalOnlyDepth = -65;
constexpr int16_t TtNoEval = std::numeric_limits<int16_t>::min();

constexpr std::array<int, 7> OrderingPieceValues = {0, 100, 320, 330, 500, 900, 0};

constexpr int orderingPieceValue(FastPiece pt) {
    return OrderingPieceValues[static_cast<std::size_t>(pt)];
}

int valueToTable(int value, int ply) {
    if (value >= MateThreshold) {
        return std::min(32000, value + ply);
    }
    if (value <= -MateThreshold) {
        return std::max(-32000, value - ply);
    }
    return std::clamp(value, -32000, 32000);
}

int valueFromTable(int value, int ply) {
    if (value >= MateThreshold) {
        return value - ply;
    }
    if (value <= -MateThreshold) {
        return value + ply;
    }
    return value;
}

// ---------------------------------------------------------------------------
// 6-way compact lockless transposition table (64-byte cache-line buckets:
// 6 x 10-byte slots + 4-byte pad = +50% capacity vs 4-way 16-byte slots,
// naturally aligned with only 2 atomic ops per slot and zero cross-bucket
// false sharing).
// ---------------------------------------------------------------------------

constexpr int TtBucketWays = 6;
constexpr int MaxTtMegabytes = 4096;

struct alignas(64) TtBucket {
    std::atomic<uint64_t> data[TtBucketWays]{};  // 48 bytes (8-byte aligned)
    std::atomic<uint16_t> key16[TtBucketWays]{}; // 12 bytes (2-byte aligned)
    uint32_t pad = 0;                            //  4 bytes
};

static_assert(sizeof(TtBucket) == 64,
              "TtBucket must fit in a 64-byte cache line (6 x 10-byte slots + 4-byte pad)");

inline uint16_t ttKeyTag(quint64 key) {
    return static_cast<uint16_t>(key >> 48);
}

inline uint16_t ttDataFold16(uint64_t data) {
    return static_cast<uint16_t>(data ^ (data >> 16) ^ (data >> 32) ^
                                 (data >> 48));
}

constexpr uint8_t TtGenerationMask = 0x1F;

[[nodiscard]] constexpr uint8_t maskTtGeneration(uint8_t generation) {
    return static_cast<uint8_t>(generation & TtGenerationMask);
}

// Distinguishes NNUE and classical entries inside the shared transposition
// table without altering position, repetition or pawn hashes.
constexpr quint64 ClassicalTtKeySalt = 0x9E3779B97F4A7C15ULL;

[[nodiscard]] constexpr quint64 ttKeyForMode(quint64 posHash, bool useNnue) {
    return useNnue ? posHash : (posHash ^ ClassicalTtKeySalt);
}

inline uint64_t packEntry(int score, int staticEval, int depth, int flag,
                          bool ttPv, uint8_t generation, FastMove move) {
    const uint64_t scoreBits =
        static_cast<uint64_t>(static_cast<uint16_t>(static_cast<int16_t>(
            std::clamp(score, -32000, 32000))));
    const int16_t packedEval =
        (staticEval == TtNoEval)
            ? TtNoEval
            : static_cast<int16_t>(std::clamp(staticEval, -32000, 32000));
    const uint64_t evalBits =
        static_cast<uint64_t>(static_cast<uint16_t>(packedEval));
    const uint64_t moveBits = static_cast<uint64_t>(move);
    const uint64_t depthBits =
        static_cast<uint64_t>(std::clamp(depth + 65, 0, 255));
    const uint64_t flagBits = static_cast<uint64_t>(flag & 0x3);
    const uint64_t pvBit = ttPv ? 1ULL : 0ULL;
    const uint64_t genBits = static_cast<uint64_t>(maskTtGeneration(generation));
    return scoreBits | (evalBits << 16) | (moveBits << 32) |
           (depthBits << 48) | (flagBits << 56) | (pvBit << 58) |
           (genBits << 59);
}

inline int unpackScore(uint64_t data) {
    return static_cast<int>(static_cast<int16_t>(data & 0xFFFFu));
}

inline int unpackStaticEval(uint64_t data) {
    return static_cast<int>(static_cast<int16_t>((data >> 16) & 0xFFFFu));
}

inline FastMove unpackMove(uint64_t data) {
    return static_cast<FastMove>((data >> 32) & 0xFFFFu);
}

inline int unpackDepth(uint64_t data) {
    return static_cast<int>((data >> 48) & 0xFFu) - 65;
}

inline int unpackFlag(uint64_t data) {
    return static_cast<int>((data >> 56) & 0x3u);
}

inline bool unpackTtPv(uint64_t data) {
    return ((data >> 58) & 0x1u) != 0;
}

inline uint8_t unpackGeneration(uint64_t data) {
    return static_cast<uint8_t>((data >> 59) & 0x1Fu);
}

constexpr std::size_t HugePageThreshold = 2u * 1024u * 1024u;

struct TtArrayDeleter {
    bool usedPosixMemalign = false;
    void operator()(TtBucket *ptr) const noexcept {
        if (ptr == nullptr) {
            return;
        }
#if defined(__linux__)
        if (usedPosixMemalign) {
            std::free(ptr);
            return;
        }
#endif
        delete[] ptr;
    }
};

using TtBucketPtr = std::unique_ptr<TtBucket[], TtArrayDeleter>;

TtBucketPtr allocateTtBuckets(std::size_t count) {
    const std::size_t bytes = count * sizeof(TtBucket);
#if defined(__linux__)
    if (bytes >= HugePageThreshold) {
        void *raw = nullptr;
        if (::posix_memalign(&raw, HugePageThreshold, bytes) == 0 &&
            raw != nullptr) {
#ifdef MADV_HUGEPAGE
            ::madvise(raw, bytes, MADV_HUGEPAGE);
#endif
            std::memset(raw, 0, bytes);
            return TtBucketPtr(static_cast<TtBucket *>(raw),
                               TtArrayDeleter{true});
        }
    }
#endif
    return TtBucketPtr(new TtBucket[count](), TtArrayDeleter{false});
}

std::atomic<int> g_ttMegabytes{32};
std::atomic<uint64_t> g_cacheClearEpoch{1};

class TranspositionTable {
public:
    static TranspositionTable &instance() {
        static TranspositionTable table;
        return table;
    }

    [[nodiscard]] TtBucket *buckets() const {
        return buckets_.get();
    }

    [[nodiscard]] quint64 bucketMask() const {
        return bucketMask_;
    }

    [[nodiscard]] uint8_t generation() const {
        return maskTtGeneration(generation_.load(std::memory_order_relaxed));
    }

    void newSearch() {
        generation_.fetch_add(1, std::memory_order_relaxed);
    }

    void setGeneration(uint8_t generation) {
        generation_.store(generation, std::memory_order_relaxed);
    }

    class ScopedSearch {
    public:
        ScopedSearch() = default;
        ScopedSearch(const ScopedSearch &) = delete;
        ScopedSearch &operator=(const ScopedSearch &) = delete;
        ~ScopedSearch() {
            if (table_ != nullptr) {
                table_->releaseSearch();
            }
        }

        void acquire(TranspositionTable &table, int depth,
                     TtBucket *&outBuckets, quint64 &outMask,
                     uint8_t &outGeneration, bool preserveGeneration = false) {
            table.snapshotForSearch(depth, outBuckets, outMask, outGeneration,
                                    preserveGeneration);
            table_ = &table;
        }

    private:
        TranspositionTable *table_ = nullptr;
    };

    void ensureForDepth(int depth) {
        const std::size_t desiredBuckets = desiredBucketCount(depth);
        std::lock_guard<std::mutex> lock(mutex_);
        if (buckets_ != nullptr && bucketCount_ >= desiredBuckets) {
            return;
        }
        auto newBuckets = allocateTtBuckets(desiredBuckets);
        retireCurrentLocked();
        buckets_ = std::move(newBuckets);
        bucketCount_ = desiredBuckets;
        bucketMask_ = static_cast<quint64>(desiredBuckets - 1);
    }

    void snapshotForSearch(int depth, TtBucket *&outBuckets, quint64 &outMask,
                           uint8_t &outGeneration,
                           bool preserveGeneration = false) {
        const std::size_t desiredBuckets = desiredBucketCount(depth);
        std::lock_guard<std::mutex> lock(mutex_);
        activeSearches_.fetch_add(1, std::memory_order_acq_rel);
        if (buckets_ == nullptr || bucketCount_ < desiredBuckets) {
            auto newBuckets = allocateTtBuckets(desiredBuckets);
            retireCurrentLocked();
            buckets_ = std::move(newBuckets);
            bucketCount_ = desiredBuckets;
            bucketMask_ = static_cast<quint64>(desiredBuckets - 1);
        }
        if (!preserveGeneration) {
            generation_.fetch_add(1, std::memory_order_relaxed);
        }
        outBuckets = buckets_.get();
        outMask = bucketMask_;
        outGeneration =
            maskTtGeneration(generation_.load(std::memory_order_relaxed));
    }

    void releaseSearch() {
        if (activeSearches_.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
            hasRetired_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (activeSearches_.load(std::memory_order_acquire) == 0) {
                retired_.clear();
                hasRetired_.store(false, std::memory_order_release);
            }
        }
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (activeSearches_.load(std::memory_order_acquire) > 0) {
            retireCurrentLocked();
            bucketCount_ = 0;
            bucketMask_ = 0;
        } else if (buckets_ != nullptr && bucketCount_ > 0) {
            std::memset(static_cast<void *>(buckets_.get()), 0,
                        bucketCount_ * sizeof(TtBucket));
        }
        if (activeSearches_.load(std::memory_order_acquire) == 0 &&
            !retired_.empty()) {
            retired_.clear();
            hasRetired_.store(false, std::memory_order_release);
        }
        generation_.store(0, std::memory_order_relaxed);
    }

    void resizeMegabytes(int megabytes) {
        const int clamped = std::clamp(megabytes, 4, MaxTtMegabytes);
        g_ttMegabytes.store(clamped, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(mutex_);
        retireCurrentLocked();
        bucketCount_ = 0;
        bucketMask_ = 0;
    }

private:
    TranspositionTable() = default;

    void retireCurrentLocked() {
        if (buckets_ == nullptr) {
            return;
        }
        if (activeSearches_.load(std::memory_order_acquire) == 0) {
            buckets_.reset();
            if (!retired_.empty()) {
                retired_.clear();
                hasRetired_.store(false, std::memory_order_release);
            }
            return;
        }
        retired_.push_back(std::move(buckets_));
        hasRetired_.store(true, std::memory_order_release);
    }

    static std::size_t desiredBucketCount(int depth) {
        if (depth <= 5) {
            // 2 MB = 32,768 buckets (fast to zero during unit tests).
            return std::size_t{1} << 15;
        }
        int mb = g_ttMegabytes.load(std::memory_order_relaxed);
        if (const char *envMb = std::getenv("CHESSGUI_TT_MB")) {
            const int parsed = std::atoi(envMb);
            if (parsed >= 4 && parsed <= MaxTtMegabytes) {
                mb = parsed;
            }
        }
        const std::size_t bytes =
            static_cast<std::size_t>(std::clamp(mb, 4, MaxTtMegabytes)) *
            1024ULL * 1024ULL;
        const std::size_t rawBuckets =
            std::max<std::size_t>(std::size_t{1} << 15, bytes / sizeof(TtBucket));
        return std::bit_floor(rawBuckets);
    }

    std::mutex mutex_;
    TtBucketPtr buckets_;
    std::vector<TtBucketPtr> retired_;
    std::size_t bucketCount_ = 0;
    quint64 bucketMask_ = 0;
    std::atomic<uint8_t> generation_{0};
    std::atomic<int> activeSearches_{0};
    std::atomic<bool> hasRetired_{false};
};

// ---------------------------------------------------------------------------
// Precomputed logarithmic LMR table.
// ---------------------------------------------------------------------------

constexpr int LmrScale = 1024;

std::array<std::array<int, 64>, 64> buildLmrTable() {
    std::array<std::array<int, 64>, 64> table{};
    for (int d = 1; d < 64; ++d) {
        for (int m = 1; m < 64; ++m) {
            table[d][m] = static_cast<int>(
                LmrScale * (0.77 + std::log(static_cast<double>(d)) *
                                       std::log(static_cast<double>(m)) / 2.36));
        }
    }
    return table;
}

const std::array<std::array<int, 64>, 64> LmrTable = buildLmrTable();

// ---------------------------------------------------------------------------
// Persistent per-worker search memory (NNUE stack, Finny table, histories).
// ---------------------------------------------------------------------------

struct NnuePlyStack {
    std::array<Nnue::Accumulator, MaxSearchPly + 4> acc{};
    std::array<Nnue::DirtyUpdate, MaxSearchPly + 4> dirty{};
    std::array<int, MaxSearchPly + 4> slot{};
    std::array<int, MaxSearchPly + 4> parentSlot{};
};

constexpr int CorrHistSize = 16384;
constexpr int CorrHistMask = CorrHistSize - 1;
constexpr int CorrHistScale = 64;
constexpr int CorrHistMax = 128 * CorrHistScale; // +/-128 cp max correction
constexpr int CorrHistWeightScale = 512;
constexpr int PawnHistSize = 512;
constexpr int PawnHistMask = PawnHistSize - 1;
constexpr std::array<int, 3> ContHistOffsets = {1, 2, 4};

struct WorkerMemory {
    NnuePlyStack nnueStack;
    Nnue::FinnyTable finnyTable;
    int mainHistory[2][64][64]{};
    int captureHistory[16][64][7]{};
    FastMove counterMoves[16][64]{};
    // Continuation history at plies -1, -2, and -4 (indexed by ContHistOffsets).
    int16_t contHist[3][7][64][7][64]{};
    int16_t pawnHistory[PawnHistSize][16][64]{};
    int16_t pawnCorrHist[2][CorrHistSize]{};
    int16_t nonPawnCorrHist[2][2][CorrHistSize]{};
    int16_t contCorrHist[7][64][7][64]{};
    uint64_t seenEpoch = 0;

    void prepareForSearch(int /*targetDepth*/, uint64_t epoch) {
        if (seenEpoch != epoch) {
            std::memset(contHist, 0, sizeof(contHist));
            std::memset(pawnHistory, 0, sizeof(pawnHistory));
            std::memset(pawnCorrHist, 0, sizeof(pawnCorrHist));
            std::memset(nonPawnCorrHist, 0, sizeof(nonPawnCorrHist));
            std::memset(contCorrHist, 0, sizeof(contCorrHist));
            std::memset(mainHistory, 0, sizeof(mainHistory));
            std::memset(captureHistory, 0, sizeof(captureHistory));
            std::memset(counterMoves, 0, sizeof(counterMoves));
            seenEpoch = epoch;
            return;
        }
        // Age lightweight histories instead of wiping ~1.2 MB of continuation
        // and correction histories between consecutive moves of the same game;
        // both are gravity/EMA-damped and self-bounded.
        for (int c = 0; c < 2; ++c) {
            for (int f = 0; f < 64; ++f) {
                for (int t = 0; t < 64; ++t) {
                    mainHistory[c][f][t] /= 2;
                }
            }
        }
        for (int p = 0; p < 16; ++p) {
            for (int t = 0; t < 64; ++t) {
                for (int cap = 0; cap < 7; ++cap) {
                    captureHistory[p][t][cap] /= 2;
                }
            }
        }
    }
};

WorkerMemory &threadWorkerMemory() {
    thread_local std::unique_ptr<WorkerMemory> mem = std::make_unique<WorkerMemory>();
    return *mem;
}

struct SearchControl {
    const HeuristicEval::SearchLimits *limits = nullptr;
    std::atomic<bool> *limitReached = nullptr;
    std::chrono::steady_clock::time_point deadline{};
    bool hasDeadline = false;
    bool multiThreaded = false;
    alignas(64) std::atomic<qint64> sharedNodes{0};
};

struct SearchState {
    WorkerMemory *mem = nullptr;
    FastMove killers[MaxSearchPly + 2][2]{};
    FastMove excludedMove[MaxSearchPly + 2]{};
    uint8_t doubleExtensions[MaxSearchPly + 2]{};
    int pvLength[MaxSearchPly + 2]{};
    FastMove pvTable[MaxSearchPly + 2][MaxSearchPly + 2]{};
    int staticEvals[MaxSearchPly + 2]{};
    uint8_t prevMovedByte[MaxSearchPly + 2]{};
    int8_t prevToSq[MaxSearchPly + 2]{};
    TtBucket *table = nullptr;
    quint64 tableMask = 0;
    quint64 ttKeySalt = 0;
    uint8_t ttGen = 0;
    const SearchControl *control = nullptr;
    const Nnue::Network *nnue = nullptr;
    qint64 nodes = 0;
    qint64 uncreditedNodes = 0;
    qint64 lastTotalNodes = 0;
    int rootDepth = 0;
    int seldepth = 0;
    bool stopped = false;
    int nmpMinPly = 0;
    int rootKeyIndex = 0;
    int lastNullKeyIndex = -1;
    quint64 repKeys[MaxTotalRepKeys]{};

    void clearPerSearch() {
        std::memset(killers, 0, sizeof(killers));
        std::memset(excludedMove, 0, sizeof(excludedMove));
        std::memset(doubleExtensions, 0, sizeof(doubleExtensions));
        std::memset(pvLength, 0, sizeof(pvLength));
        std::fill(std::begin(staticEvals), std::end(staticEvals), TtNoEval);
        std::memset(prevMovedByte, 0, sizeof(prevMovedByte));
        std::memset(prevToSq, -1, sizeof(prevToSq));
        nodes = 0;
        uncreditedNodes = 0;
        lastTotalNodes = 0;
        seldepth = 0;
        stopped = false;
        nmpMinPly = 0;
        lastNullKeyIndex = -1;
    }
};

constexpr int LimitsPollInterval = 1024;

bool limitsReached(SearchState &state) {
    if (state.stopped) {
        return true;
    }
    ++state.nodes;
    ++state.uncreditedNodes;

    SearchControl *control = const_cast<SearchControl *>(state.control);
    if (control == nullptr) {
        return false;
    }
    if (control->limitReached != nullptr &&
        control->limitReached->load(std::memory_order_relaxed)) {
        state.stopped = true;
        return true;
    }

    const HeuristicEval::SearchLimits *limits = control->limits;
    const bool pollNow =
        state.nodes == 1 || (state.nodes % LimitsPollInterval) == 0;

    if (limits != nullptr && limits->maxNodes > 0) {
        if (!control->multiThreaded) {
            if (state.nodes >= limits->maxNodes) {
                state.stopped = true;
                if (control->limitReached != nullptr) {
                    control->limitReached->store(true, std::memory_order_relaxed);
                }
                return true;
            }
        } else {
            const qint64 syncStride =
                (state.lastTotalNodes + 16384 < limits->maxNodes) ? 4096 : 256;
            if (state.uncreditedNodes >= syncStride || state.nodes == 1) {
                const qint64 total =
                    control->sharedNodes.fetch_add(state.uncreditedNodes,
                                                   std::memory_order_relaxed) +
                    state.uncreditedNodes;
                state.uncreditedNodes = 0;
                state.lastTotalNodes = total;
                if (total >= limits->maxNodes) {
                    state.stopped = true;
                    if (control->limitReached != nullptr) {
                        control->limitReached->store(true,
                                                     std::memory_order_relaxed);
                    }
                    return true;
                }
            }
        }
    }

    if (!pollNow) {
        return false;
    }

    bool ponderTimedOut = false;
    if (limits != nullptr && limits->ponderHitTimeNs != nullptr &&
        limits->ponderMaxMilliseconds > 0) {
        const qint64 hitNs =
            limits->ponderHitTimeNs->load(std::memory_order_relaxed);
        if (hitNs > 0) {
            const qint64 nowNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            ponderTimedOut =
                nowNs >=
                hitNs + static_cast<qint64>(limits->ponderMaxMilliseconds) *
                            1'000'000LL;
        }
    }
    const bool timedOut =
        ponderTimedOut ||
        (control->hasDeadline &&
         std::chrono::steady_clock::now() >= control->deadline);
    const bool cancelled =
        limits != nullptr && limits->shouldStop && limits->shouldStop();
    if (!timedOut && !cancelled) {
        return false;
    }

    state.stopped = true;
    if (control->limitReached != nullptr) {
        control->limitReached->store(true, std::memory_order_relaxed);
    }
    return true;
}

inline void updatePv(SearchState &state, int ply, FastMove move) {
    if (ply >= MaxSearchPly) {
        return;
    }
    state.pvTable[ply][ply] = move;
    const int childLen = std::min(state.pvLength[ply + 1], MaxSearchPly - 1);
    for (int i = ply + 1; i < childLen; ++i) {
        state.pvTable[ply][i] = state.pvTable[ply + 1][i];
    }
    state.pvLength[ply] = std::max(ply + 1, childLen);
}

bool probeTable(const SearchState &state, quint64 key, int ply, int depth,
                int alpha, int beta, int halfmoveClock, FastMove &bestMove,
                bool &hasBestMove, int &value, int &staticEval, bool &ttPv,
                int &hitFlag, int &hitValue, int *hitDepth = nullptr) {
    staticEval = TtNoEval;
    hitFlag = TtEmpty;
    hitValue = 0;
    if (hitDepth != nullptr) {
        *hitDepth = -100;
    }
    if (state.table == nullptr) {
        return false;
    }

    const TtBucket &bucket = state.table[key & state.tableMask];
    const uint16_t tag = ttKeyTag(key);
    for (int i = 0; i < TtBucketWays; ++i) {
        const uint64_t data = bucket.data[i].load(std::memory_order_relaxed);
        const int flag = unpackFlag(data);
        if (flag == TtEmpty) {
            return false;
        }
        const uint16_t storedKey =
            bucket.key16[i].load(std::memory_order_relaxed);
        if (static_cast<uint16_t>(storedKey ^ ttDataFold16(data)) != tag) {
            continue;
        }

        const FastMove storedMove = unpackMove(data);
        if (storedMove != NoFastMove) {
            bestMove = storedMove;
            hasBestMove = true;
        }
        staticEval = unpackStaticEval(data);
        ttPv = ttPv || unpackTtPv(data);
        const int storedDepth = unpackDepth(data);
        if (storedDepth <= TtEvalOnlyDepth) {
            return false;
        }

        const int tableValue = valueFromTable(unpackScore(data), ply);
        hitFlag = flag;
        hitValue = tableValue;
        if (hitDepth != nullptr) {
            *hitDepth = storedDepth;
        }

        if (storedDepth < depth || halfmoveClock >= 90) {
            return false;
        }
        if (flag == TtExact) {
            value = tableValue;
            return true;
        }
        if (flag == TtLower && tableValue >= beta) {
            value = tableValue;
            return true;
        }
        if (flag == TtUpper && tableValue <= alpha) {
            value = tableValue;
            return true;
        }
        return false;
    }
    return false;
}

[[nodiscard]] inline quint64 ttKeyForState(const SearchState &state,
                                           quint64 posHash) {
    return posHash ^ state.ttKeySalt;
}

void storeTable(SearchState &state, quint64 key, int depth, int score,
                int staticEval, int flag, bool ttPv, FastMove move) {
    if (state.table == nullptr) {
        return;
    }
    TtBucket &bucket = state.table[key & state.tableMask];
    const uint16_t tag = ttKeyTag(key);
    const uint8_t currentGen = maskTtGeneration(state.ttGen);

    int replaceIdx = 0;
    int minPriority = std::numeric_limits<int>::max();
    int staleEvalIdx = -1;
    int staleEvalPriority = std::numeric_limits<int>::max();
    bool foundEmptySlot = false;

    for (int i = 0; i < TtBucketWays; ++i) {
        const uint64_t storedData =
            bucket.data[i].load(std::memory_order_relaxed);
        const int slotFlag = unpackFlag(storedData);
        if (slotFlag == TtEmpty) {
            replaceIdx = i;
            foundEmptySlot = true;
            break;
        }

        const uint16_t storedKey =
            bucket.key16[i].load(std::memory_order_relaxed);
        if (static_cast<uint16_t>(storedKey ^ ttDataFold16(storedData)) ==
            tag) {
            const FastMove moveToStore =
                move != NoFastMove ? move : unpackMove(storedData);
            const int existingEval = unpackStaticEval(storedData);
            const int evalToStore =
                staticEval != TtNoEval ? staticEval : existingEval;
            const bool pvToStore = ttPv || unpackTtPv(storedData);
            const int storedDepth = unpackDepth(storedData);
            const uint8_t storedGen = unpackGeneration(storedData);

            const bool shouldOverwriteScore =
                (depth > TtEvalOnlyDepth || storedDepth <= TtEvalOnlyDepth) &&
                (storedGen != currentGen || depth >= storedDepth - 1 ||
                 (flag == TtExact && depth >= storedDepth - 3));
            const int finalScore =
                shouldOverwriteScore ? score : unpackScore(storedData);
            const int finalDepth =
                shouldOverwriteScore ? depth : storedDepth;
            const int finalFlag =
                shouldOverwriteScore ? flag : slotFlag;

            const uint64_t newData =
                packEntry(finalScore, evalToStore, finalDepth, finalFlag,
                          pvToStore, currentGen, moveToStore);
            if (newData != storedData) {
                bucket.data[i].store(newData, std::memory_order_relaxed);
                bucket.key16[i].store(
                    static_cast<uint16_t>(tag ^ ttDataFold16(newData)),
                    std::memory_order_relaxed);
            }
            return;
        }

        const int storedDepth = unpackDepth(storedData);
        const int age = (static_cast<int>(currentGen) -
                         static_cast<int>(unpackGeneration(storedData))) &
                        TtGenerationMask;
        const int priority = storedDepth - 4 * age +
                             (unpackTtPv(storedData) ? 2 : 0) +
                             (slotFlag == TtExact ? 1 : 0);
        if (priority < minPriority) {
            minPriority = priority;
            replaceIdx = i;
        }
        if (depth <= TtEvalOnlyDepth && age >= 2 && storedDepth <= 0 &&
            priority < staleEvalPriority) {
            staleEvalPriority = priority;
            staleEvalIdx = i;
        }
    }

    // Never evict a valid searched entry just to cache a bare static eval,
    // except stale shallow entries from an earlier generation (age >= 2).
    if (depth <= TtEvalOnlyDepth && !foundEmptySlot) {
        if (staleEvalIdx < 0) {
            return;
        }
        replaceIdx = staleEvalIdx;
    }

    const uint64_t newData =
        packEntry(score, staticEval, depth, flag, ttPv, currentGen, move);
    bucket.data[replaceIdx].store(newData, std::memory_order_relaxed);
    bucket.key16[replaceIdx].store(
        static_cast<uint16_t>(tag ^ ttDataFold16(newData)),
        std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Lazy NNUE accumulator management.
// ---------------------------------------------------------------------------

void ensureAccumulatorReady(const FastBoard &pos, SearchState &state, int ply) {
    if (state.nnue == nullptr || state.mem == nullptr || ply > MaxSearchPly) {
        return;
    }
    NnuePlyStack &stack = state.mem->nnueStack;
    const int target = stack.slot[ply];
    for (int persp = 0; persp < 2; ++persp) {
        if (stack.acc[target].valid[persp]) {
            continue;
        }
        int chain[MaxSearchPly + 4];
        int chainLen = 0;
        int cur = target;
        bool needsRefresh = false;
        while (cur > 0) {
            if (stack.dirty[cur].kingMoved[persp]) {
                needsRefresh = true;
                break;
            }
            chain[chainLen++] = cur;
            const int prev = stack.parentSlot[cur];
            if (prev < 0) {
                needsRefresh = true;
                break;
            }
            if (stack.acc[prev].valid[persp]) {
                const int kingSq = pos.kingSq[persp];
                if (chainLen == 1) {
                    const int dstSlot = chain[0];
                    state.nnue->updatePerspective(
                        kingSq, persp, stack.acc[prev],
                        stack.dirty[dstSlot], stack.acc[dstSlot]);
                } else {
                    const Nnue::DirtyUpdate *updates[MaxSearchPly + 4];
                    for (int i = 0; i < chainLen; ++i) {
                        updates[i] = &stack.dirty[chain[chainLen - 1 - i]];
                    }
                    state.nnue->updatePerspectiveMerged(
                        kingSq, persp, stack.acc[prev], updates, chainLen,
                        stack.acc[target]);
                }
                break;
            }
            cur = prev;
        }
        if (needsRefresh || !stack.acc[target].valid[persp]) {
            state.nnue->refreshPerspectiveWithCache(
                pos, persp, stack.acc[target], state.mem->finnyTable);
        }
    }
}

inline int attenuateForFiftyMove(int score, int halfmoveClock) {
    if (halfmoveClock <= 0) {
        return score;
    }
    const int hm = std::min(halfmoveClock, 100);
    return (score * (200 - hm)) / 200;
}

inline bool isNnueScoreScalable(const FastBoard &pos,
                                const SearchState &state) {
    if (state.nnue == nullptr || pos.halfmoveClock <= 0) {
        return false;
    }
    const Bitboard majorsAndPawns =
        pos.byType[Pawn] | pos.byType[Rook] | pos.byType[Queen];
    const Bitboard knightsAndMajors =
        pos.byType[Knight] | pos.byType[Rook] | pos.byType[Queen];
    if (majorsAndPawns == 0 || knightsAndMajors == 0) {
        int exactDummy = 0;
        return !tryEvaluateExactEndgame(pos, exactDummy);
    }
    return true;
}

inline int decodeCachedStaticEval(const FastBoard &pos,
                                  const SearchState &state, int ttStaticEval) {
    return isNnueScoreScalable(pos, state)
               ? attenuateForFiftyMove(ttStaticEval, pos.halfmoveClock)
               : ttStaticEval;
}

struct LeafEval {
    int raw = 0;
    int cached = TtNoEval;
};

LeafEval evaluateLeaf(const FastBoard &pos, bool inCheck, SearchState &state,
                      int ply) {
    const FastColor side = static_cast<FastColor>(pos.sideToMove);
    int white = 0;
    bool scalable = false;
    bool cacheable = true;
    if (state.nnue != nullptr && state.mem != nullptr && ply <= MaxSearchPly) {
        if (!tryEvaluateExactEndgame(pos, white)) {
            ensureAccumulatorReady(pos, state, ply);
            const int accSlot = state.mem->nnueStack.slot[ply];
            if (state.mem->nnueStack.acc[accSlot].valid[0] &&
                state.mem->nnueStack.acc[accSlot].valid[1]) {
                white = state.nnue->evaluateFromAccumulator(
                    pos, state.mem->nnueStack.acc[accSlot]);
                scalable = true;
            } else {
                white = evaluateBoard(pos, inCheck, nullptr);
                // Do not store a classical fallback score in an NNUE TT slot.
                cacheable = false;
            }
        }
    } else {
        white = evaluateBoard(pos, inCheck, nullptr);
    }
    const int unscaled =
        std::clamp(signFor(side) * white, -MaxEvalScore, MaxEvalScore);
    const int raw = scalable ? attenuateForFiftyMove(unscaled, pos.halfmoveClock)
                             : unscaled;
    return {raw, cacheable ? unscaled : TtNoEval};
}

int leafScore(const FastBoard &pos, bool inCheck, SearchState &state, int ply) {
    return evaluateLeaf(pos, inCheck, state, ply).raw;
}

inline void pushLazyNnueMove(FastMove move, const FastUndo &undo,
                             FastColor movingColor, int parentPly,
                             SearchState &state) {
    if (state.nnue != nullptr && state.mem != nullptr &&
        parentPly + 1 <= MaxSearchPly) {
        NnuePlyStack &stack = state.mem->nnueStack;
        const int childSlot = parentPly + 1;
        stack.slot[childSlot] = childSlot;
        stack.parentSlot[childSlot] = stack.slot[parentPly];
        stack.acc[childSlot].valid = {false, false};
        stack.dirty[childSlot] =
            Nnue::buildDirtyUpdate(move, undo, movingColor);
    }
}

inline void pushLazyNnueNullMove(int parentPly, SearchState &state) {
    if (state.nnue != nullptr && state.mem != nullptr &&
        parentPly + 1 <= MaxSearchPly) {
        NnuePlyStack &stack = state.mem->nnueStack;
        stack.slot[parentPly + 1] = stack.slot[parentPly];
    }
}

bool isPathDraw(const FastBoard &pos, SearchState &state, int ply, bool inCheck) {
    const int curIdx = state.rootKeyIndex + ply;
    const quint64 repKey = pos.repetitionHash();
    state.repKeys[curIdx] = repKey;

    if (pos.halfmoveClock < 4) {
        return false;
    }
    if (pos.halfmoveClock >= 100 && (!inCheck || pos.hasAnyLegalMove())) {
        return true;
    }

    const int minIdx = std::max(state.lastNullKeyIndex + 1,
                                curIdx - pos.halfmoveClock);
    int preRootHits = 0;
    for (int idx = curIdx - 4; idx >= minIdx; idx -= 2) {
        if (state.repKeys[idx] == repKey) {
            if (idx >= state.rootKeyIndex) {
                return true;
            }
            if (++preRootHits >= 2) {
                return true;
            }
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// History heuristics & compact staged MovePicker.
// ---------------------------------------------------------------------------

inline void updateGravity(int &entry, int bonus) {
    const int clamped = std::clamp(bonus, -MaxHistory, MaxHistory);
    entry += clamped - (entry * std::abs(clamped)) / MaxHistory;
}

inline void updateGravityI16(int16_t &entry, int bonus) {
    int val = entry;
    const int clamped = std::clamp(bonus, -MaxHistory, MaxHistory);
    val += clamped - (val * std::abs(clamped)) / MaxHistory;
    entry = static_cast<int16_t>(std::clamp(val, -MaxHistory, MaxHistory));
}

inline void updateContinuationHistory(SearchState &state, int ply,
                                      uint8_t movedByte, int to, int bonus) {
    if (state.mem == nullptr) {
        return;
    }
    const int pt = static_cast<int>(pieceByteType(movedByte));
    for (int slot = 0; slot < static_cast<int>(ContHistOffsets.size()); ++slot) {
        const int prevPly = ply - ContHistOffsets[static_cast<std::size_t>(slot)];
        if (prevPly >= 0 && state.prevToSq[prevPly] >= 0) {
            const int prevPt = static_cast<int>(pieceByteType(state.prevMovedByte[prevPly]));
            const int prevTo = state.prevToSq[prevPly];
            updateGravityI16(state.mem->contHist[slot][prevPt][prevTo][pt][to], bonus);
        }
    }
}

inline int readContinuationHistory(const SearchState &state, int ply,
                                   FastPiece pt, int to) {
    if (state.mem == nullptr) {
        return 0;
    }
    int sum = 0;
    for (int slot = 0; slot < static_cast<int>(ContHistOffsets.size()); ++slot) {
        const int prevPly = ply - ContHistOffsets[static_cast<std::size_t>(slot)];
        if (prevPly >= 0 && state.prevToSq[prevPly] >= 0) {
            const int prevPt = static_cast<int>(pieceByteType(state.prevMovedByte[prevPly]));
            const int prevTo = state.prevToSq[prevPly];
            sum += state.mem->contHist[slot][prevPt][prevTo][static_cast<int>(pt)][to];
        }
    }
    return sum;
}

inline void updateCorrEntry(int16_t &entry, int weight, int target) {
    const int updated =
        (static_cast<int>(entry) * (CorrHistWeightScale - weight) +
         target * weight) /
        CorrHistWeightScale;
    entry = static_cast<int16_t>(
        std::clamp(updated, -CorrHistMax, CorrHistMax));
}

inline int applyCorrection(const SearchState &state, const FastBoard &pos,
                           int ply, int rawStaticEval) {
    if (state.mem == nullptr || std::abs(rawStaticEval) >= MateThreshold) {
        return rawStaticEval;
    }
    const int stm = pos.sideToMove;
    const int pawnC =
        state.mem->pawnCorrHist[stm]
                               [static_cast<std::size_t>(pos.pawnHash & CorrHistMask)];
    const int npWhiteC =
        state.mem->nonPawnCorrHist[stm][White]
                                  [static_cast<std::size_t>(pos.nonPawnHash[White] & CorrHistMask)];
    const int npBlackC =
        state.mem->nonPawnCorrHist[stm][Black]
                                  [static_cast<std::size_t>(pos.nonPawnHash[Black] & CorrHistMask)];
    int contC = 0;
    if (ply >= 2 && state.prevToSq[ply - 1] >= 0 && state.prevToSq[ply - 2] >= 0) {
        const int p1 = static_cast<int>(pieceByteType(state.prevMovedByte[ply - 1]));
        const int t1 = state.prevToSq[ply - 1];
        const int p2 = static_cast<int>(pieceByteType(state.prevMovedByte[ply - 2]));
        const int t2 = state.prevToSq[ply - 2];
        contC = state.mem->contCorrHist[p2][t2][p1][t1];
    }
    const int blended = (2 * pawnC + npWhiteC + npBlackC + contC) / (5 * CorrHistScale);
    const int corr = std::clamp(blended, -128, 128);
    return std::clamp(rawStaticEval + corr, -MaxEvalScore, MaxEvalScore);
}

inline void updateCorrection(SearchState &state, const FastBoard &pos, int ply,
                             int depth, int bestScore, int rawStaticEval) {
    if (state.mem == nullptr || std::abs(bestScore) >= MateThreshold ||
        std::abs(rawStaticEval) >= MateThreshold) {
        return;
    }
    const int stm = pos.sideToMove;
    const int weight = std::min(1 + depth * depth, 128);
    const int target =
        std::clamp(bestScore - rawStaticEval, -128, 128) * CorrHistScale;
    updateCorrEntry(
        state.mem->pawnCorrHist[stm]
                               [static_cast<std::size_t>(pos.pawnHash & CorrHistMask)],
        weight, target);
    updateCorrEntry(
        state.mem->nonPawnCorrHist[stm][White]
                                  [static_cast<std::size_t>(pos.nonPawnHash[White] & CorrHistMask)],
        weight, target);
    updateCorrEntry(
        state.mem->nonPawnCorrHist[stm][Black]
                                  [static_cast<std::size_t>(pos.nonPawnHash[Black] & CorrHistMask)],
        weight, target);
    if (ply >= 2 && state.prevToSq[ply - 1] >= 0 && state.prevToSq[ply - 2] >= 0) {
        const int p1 = static_cast<int>(pieceByteType(state.prevMovedByte[ply - 1]));
        const int t1 = state.prevToSq[ply - 1];
        const int p2 = static_cast<int>(pieceByteType(state.prevMovedByte[ply - 2]));
        const int t2 = state.prevToSq[ply - 2];
        updateCorrEntry(state.mem->contCorrHist[p2][t2][p1][t1], weight, target);
    }
}

constexpr uint16_t FlagTactical = 1u << 12;
constexpr uint16_t FlagLosing   = 1u << 13;
constexpr uint16_t FlagNeedsSee = 1u << 14;
constexpr uint16_t GainMask     = 0x0FFFu;

struct ScoredMove {
    FastMove move = NoFastMove;
    uint16_t meta = 0; // bits 0..11 = capture/promo gain, bits 12..14 = flags
    int32_t score = 0;

    [[nodiscard]] constexpr int gain() const {
        return static_cast<int>(meta & GainMask);
    }
    [[nodiscard]] constexpr bool isTactical() const {
        return (meta & FlagTactical) != 0;
    }
    [[nodiscard]] constexpr bool isLosing() const {
        return (meta & FlagLosing) != 0;
    }
    [[nodiscard]] constexpr bool needsSee() const {
        return (meta & FlagNeedsSee) != 0;
    }
};

static_assert(sizeof(ScoredMove) == 8,
              "ScoredMove must be 8 bytes so MovePicker fits in 2 KiB");

inline void partialInsertionSort(ScoredMove *begin, ScoredMove *end, int limit) {
    for (ScoredMove *sortedEnd = begin, *p = begin + 1; p < end; ++p) {
        if (p->score >= limit) {
            const ScoredMove tmp = *p;
            *p = *++sortedEnd;
            ScoredMove *q = sortedEnd;
            while (q != begin && (q - 1)->score < tmp.score) {
                *q = *(q - 1);
                --q;
            }
            *q = tmp;
        }
    }
}

inline void insertionSortAll(ScoredMove *begin, ScoredMove *end) {
    for (ScoredMove *p = begin + 1; p < end; ++p) {
        const ScoredMove tmp = *p;
        ScoredMove *q = p;
        while (q != begin && (q - 1)->score < tmp.score) {
            *q = *(q - 1);
            --q;
        }
        *q = tmp;
    }
}

inline bool isTacticalMove(const FastBoard &pos, FastMove move) {
    const int from = moveFrom(move);
    const int to = moveTo(move);
    return pos.board[to] != 0 || movePromo(move) != NoPiece ||
           (pieceByteType(pos.board[from]) == Pawn && to == pos.epSquare);
}

class MovePicker {
public:
    enum Stage : uint8_t {
        StageTtMove,
        StageGenTacticals,
        StageGoodTacticals,
        StageKiller0,
        StageKiller1,
        StageCounterMove,
        StageGenQuiets,
        StageQuiets,
        StageBadTacticals,
        StageEvasionTt,
        StageGenEvasions,
        StageEvasions,
        StageDone
    };

    MovePicker(const FastBoard &pos, Bitboard checkers,
               const SearchState &state, int ply, int depth, FastMove ttMove,
               bool tacticalOnly)
        : pos_(pos),
          cs_{checkers, 0},
          state_(state),
          ply_(ply),
          depth_(depth),
          ttMove_(ttMove),
          tacticalOnly_(tacticalOnly) {
        if (!tacticalOnly_) {
            if (ply < MaxSearchPly) {
                killer0_ = state.killers[ply][0];
                killer1_ = state.killers[ply][1];
            }
            if (state.mem != nullptr && ply > 0 && state.prevToSq[ply - 1] >= 0) {
                counterMove_ =
                    state.mem->counterMoves[state.prevMovedByte[ply - 1] & 15]
                                           [state.prevToSq[ply - 1]];
            }
        }
        if (cs_.checkers != 0) {
            stage_ = (ttMove_ != NoFastMove) ? StageEvasionTt : StageGenEvasions;
        } else if (ttMove_ == NoFastMove) {
            stage_ = StageGenTacticals;
        }
    }

    bool next(ScoredMove &out, int minGain = -1) {
        while (stage_ != StageDone) {
            switch (stage_) {
            case StageTtMove:
                stage_ = StageGenTacticals;
                if (tryEmitTtMove(out, /*enforceTacticalOnly=*/tacticalOnly_,
                                  minGain)) {
                    return true;
                }
                break;

            case StageGenTacticals:
                generateTacticals();
                stage_ = StageGoodTacticals;
                break;

            case StageGoodTacticals:
                while (cur_ < end_) {
                    int best = cur_;
                    for (int j = cur_ + 1; j < end_; ++j) {
                        if (moves_[j].score > moves_[best].score) {
                            best = j;
                        }
                    }
                    std::swap(moves_[cur_], moves_[best]);
                    ScoredMove sm = moves_[cur_++];
                    if (tacticalOnly_ && sm.gain() <= minGain) {
                        if (minGain >= 0 && sm.gain() > maxPrunedGain_) {
                            maxPrunedGain_ = sm.gain();
                        }
                        continue;
                    }
                    ensurePinned();
                    if (!isLegalNonCheckWithPinned(sm.move)) {
                        continue;
                    }
                    if (sm.needsSee()) {
                        if (!seeGe(pos_, sm.move, 0)) {
                            if (!tacticalOnly_) {
                                sm.meta = static_cast<uint16_t>(
                                    (sm.meta & ~FlagNeedsSee) | FlagLosing);
                                moves_[--badBegin_] = sm;
                            }
                            continue;
                        }
                        sm.meta = static_cast<uint16_t>(sm.meta & ~FlagNeedsSee);
                    }
                    out = sm;
                    return true;
                }
                stage_ = tacticalOnly_ ? StageDone : StageKiller0;
                break;

            case StageKiller0:
                stage_ = StageKiller1;
                if (killer0_ != NoFastMove && killer0_ != ttMove_ &&
                    !isTacticalMove(pos_, killer0_) &&
                    pos_.isPseudoLegalMove(killer0_) &&
                    isLegalNonCheckLazy(killer0_)) {
                    out = {killer0_, 0, 800'000};
                    return true;
                }
                break;

            case StageKiller1:
                stage_ = StageCounterMove;
                if (killer1_ != NoFastMove && killer1_ != ttMove_ &&
                    killer1_ != killer0_ &&
                    !isTacticalMove(pos_, killer1_) &&
                    pos_.isPseudoLegalMove(killer1_) &&
                    isLegalNonCheckLazy(killer1_)) {
                    out = {killer1_, 0, 799'000};
                    return true;
                }
                break;

            case StageCounterMove:
                stage_ = StageGenQuiets;
                if (counterMove_ != NoFastMove && counterMove_ != ttMove_ &&
                    counterMove_ != killer0_ && counterMove_ != killer1_ &&
                    !isTacticalMove(pos_, counterMove_) &&
                    pos_.isPseudoLegalMove(counterMove_) &&
                    isLegalNonCheckLazy(counterMove_)) {
                    out = {counterMove_, 0, 798'000};
                    return true;
                }
                break;

            case StageGenQuiets:
                generateQuiets();
                if (end_ > 0) {
                    ensurePinned();
                }
                stage_ = StageQuiets;
                break;

            case StageQuiets:
                while (cur_ < end_) {
                    out = moves_[cur_++];
                    if (isLegalQuietWithPinned(out.move)) {
                        return true;
                    }
                }
                cur_ = badBegin_;
                stage_ = StageBadTacticals;
                break;

            case StageBadTacticals:
                while (cur_ < MaxMoves) {
                    int best = cur_;
                    for (int j = cur_ + 1; j < MaxMoves; ++j) {
                        if (moves_[j].score > moves_[best].score) {
                            best = j;
                        }
                    }
                    std::swap(moves_[cur_], moves_[best]);
                    out = moves_[cur_++];
                    if (out.isLosing()) {
                        return true;
                    }
                    ensurePinned();
                    if (isLegalNonCheckWithPinned(out.move)) {
                        return true;
                    }
                }
                stage_ = StageDone;
                break;

            case StageEvasionTt:
                stage_ = StageGenEvasions;
                if (tryEmitTtMove(out, /*enforceTacticalOnly=*/false, -1)) {
                    return true;
                }
                break;

            case StageGenEvasions:
                ensurePinned();
                generateEvasions();
                stage_ = StageEvasions;
                break;

            case StageEvasions:
                while (cur_ < end_) {
                    out = moves_[cur_++];
                    const int from = moveFrom(out.move);
                    if (from != pos_.kingSq[pos_.sideToMove] &&
                        !(moveTo(out.move) == pos_.epSquare &&
                          pieceByteType(pos_.board[from]) == Pawn)) {
                        return true;
                    }
                    if (pos_.isLegalMove(out.move, cs_)) {
                        return true;
                    }
                }
                stage_ = StageDone;
                break;

            case StageDone:
                return false;
            }
        }
        return false;
    }

    int maxPrunedGain() const { return maxPrunedGain_; }
    Bitboard ensureAndGetPinned() {
        ensurePinned();
        return cs_.pinned;
    }

private:
    inline void ensurePinned() {
        if (!pinnedReady_) {
            cs_.pinned = (cs_.checkers & (cs_.checkers - 1)) != 0
                             ? Bitboard{0}
                             : pos_.computePinned(cs_.checkers);
            pinnedReady_ = true;
        }
    }

    // Lazy legality check for single-move stages (TT / killers / countermove)
    // when cs_.checkers == 0: uses the 1 KiB pseudo-attack tables to avoid
    // computing cs_.pinned or touching the 32 KiB lineBB table unless `from`
    // actually lies on a ray with our king.
    inline bool isLegalNonCheckLazy(FastMove m) {
        const int from = moveFrom(m);
        const int to = moveTo(m);
        const int kSq = pos_.kingSq[pos_.sideToMove];
        if (from == kSq ||
            (to == pos_.epSquare && pieceByteType(pos_.board[from]) == Pawn)) {
            return pos_.isLegalMove(m, cs_);
        }
        const Bitboard fromBit = squareBB(from);
        if (!pinnedReady_) {
            if (((g_attackTables.pseudoBishop[kSq] |
                  g_attackTables.pseudoRook[kSq]) &
                 fromBit) == 0) {
                return true;
            }
            ensurePinned();
        }
        return (cs_.pinned & fromBit) == 0 ||
               (g_attackTables.lineBB[kSq][from] & squareBB(to)) != 0;
    }

    // Zero-memory-read fast path once cs_.pinned is known (cs_.checkers == 0).
    inline bool isLegalNonCheckWithPinned(FastMove m) const {
        const int from = moveFrom(m);
        const int to = moveTo(m);
        const int kSq = pos_.kingSq[pos_.sideToMove];
        if (from == kSq ||
            (to == pos_.epSquare && pieceByteType(pos_.board[from]) == Pawn)) {
            return pos_.isLegalMove(m, cs_);
        }
        return (cs_.pinned & squareBB(from)) == 0 ||
               (g_attackTables.lineBB[kSq][from] & squareBB(to)) != 0;
    }

    // Zero-memory-read fast path for quiet moves (cs_.checkers == 0, never EP).
    inline bool isLegalQuietWithPinned(FastMove m) const {
        const int from = moveFrom(m);
        const int kSq = pos_.kingSq[pos_.sideToMove];
        if (from == kSq) {
            return pos_.isLegalMove(m, cs_);
        }
        return (cs_.pinned & squareBB(from)) == 0 ||
               (g_attackTables.lineBB[kSq][from] & squareBB(moveTo(m))) != 0;
    }

    bool tryEmitTtMove(ScoredMove &out, bool enforceTacticalOnly, int minGain) {
        if (ttMove_ == NoFastMove) {
            return false;
        }
        const int from = moveFrom(ttMove_);
        const int to = moveTo(ttMove_);
        const uint8_t fromByte = pos_.board[from];
        const uint8_t toByte = pos_.board[to];
        const FastPiece promo = movePromo(ttMove_);
        const bool isEp =
            toByte == 0 && pieceByteType(fromByte) == Pawn && to == pos_.epSquare;
        const bool isTac = toByte != 0 || promo != NoPiece || isEp;
        if (enforceTacticalOnly && !isTac) {
            return false;
        }
        int gain = 0;
        if (isTac) {
            if (toByte != 0) {
                gain += orderingPieceValue(pieceByteType(toByte));
            } else if (isEp) {
                gain += orderingPieceValue(Pawn);
            }
            if (promo != NoPiece) {
                gain += orderingPieceValue(promo);
            }
        }
        if (enforceTacticalOnly && gain <= minGain) {
            if (minGain >= 0 && gain > maxPrunedGain_) {
                maxPrunedGain_ = gain;
            }
            return false;
        }
        if (!pos_.isPseudoLegalMove(ttMove_)) {
            return false;
        }
        if (cs_.checkers == 0) {
            if (!isLegalNonCheckLazy(ttMove_)) {
                return false;
            }
        } else {
            ensurePinned();
            if (!pos_.isLegalMove(ttMove_, cs_)) {
                return false;
            }
        }
        out.move = ttMove_;
        out.meta = static_cast<uint16_t>(
            (isTac ? FlagTactical : 0u) | (static_cast<uint16_t>(gain) & GainMask));
        out.score = 2'000'000;
        return true;
    }

    void generateTacticals() {
        FastMove raw[MaxMoves];
        const int count = pos_.generateTacticalMoves(raw);
        cur_ = 0;
        end_ = 0;
        badBegin_ = MaxMoves;
        for (int i = 0; i < count; ++i) {
            const FastMove m = raw[i];
            if (m == ttMove_) {
                continue;
            }
            const int from = moveFrom(m);
            const int to = moveTo(m);
            const uint8_t fromByte = pos_.board[from];
            const uint8_t toByte = pos_.board[to];
            const FastPiece fromPt = pieceByteType(fromByte);
            const FastPiece toPt = pieceByteType(toByte);
            const FastPiece promo = movePromo(m);
            const bool isEp = toByte == 0 && fromPt == Pawn && to == pos_.epSquare;
            const bool isCapture = toByte != 0 || isEp;
            const int promoBonus = promo != NoPiece ? orderingPieceValue(promo) : 0;

            if (isCapture) {
                const int targetVal =
                    toByte != 0 ? orderingPieceValue(toPt) : orderingPieceValue(Pawn);
                const int fromVal = orderingPieceValue(fromPt);
                const int gain = targetVal + promoBonus;
                const int capHist =
                    state_.mem != nullptr
                        ? state_.mem->captureHistory[fromByte & 15][to]
                                                    [isEp ? Pawn : toPt]
                        : 0;
                const uint16_t seeFlag = targetVal < fromVal ? FlagNeedsSee : 0u;
                moves_[end_++] = {
                    m,
                    static_cast<uint16_t>(FlagTactical | seeFlag |
                                          (static_cast<uint16_t>(gain) & GainMask)),
                    1'000'000 + 16 * targetVal - fromVal + promoBonus + capHist / 16};
            } else {
                // Quiet promotion.
                if (promo == Queen) {
                    moves_[end_++] = {
                        m,
                        static_cast<uint16_t>(
                            FlagTactical | (static_cast<uint16_t>(promoBonus) & GainMask)),
                        900'000 + promoBonus};
                } else if (!tacticalOnly_) {
                    moves_[--badBegin_] = {
                        m,
                        static_cast<uint16_t>(
                            FlagTactical | (static_cast<uint16_t>(promoBonus) & GainMask)),
                        -250'000 + promoBonus};
                }
            }
        }
    }

    void generateQuiets() {
        FastMove raw[MaxMoves];
        const int count = pos_.generateQuietMoves(raw);
        const FastColor us = static_cast<FastColor>(pos_.sideToMove);
        const auto *mainHTable =
            state_.mem != nullptr ? state_.mem->mainHistory[us] : nullptr;
        const int16_t (*pawnHTable)[64] =
            state_.mem != nullptr
                ? state_.mem->pawnHistory[static_cast<std::size_t>(
                      pos_.pawnHash & PawnHistMask)]
                : nullptr;
        const int16_t (*ch0)[64] = nullptr;
        const int16_t (*ch1)[64] = nullptr;
        const int16_t (*ch2)[64] = nullptr;
        if (state_.mem != nullptr) {
            if (ply_ >= 1 && state_.prevToSq[ply_ - 1] >= 0) {
                const int prevPt =
                    static_cast<int>(pieceByteType(state_.prevMovedByte[ply_ - 1]));
                ch0 = state_.mem->contHist[0][prevPt][state_.prevToSq[ply_ - 1]];
            }
            if (ply_ >= 2 && state_.prevToSq[ply_ - 2] >= 0) {
                const int prevPt =
                    static_cast<int>(pieceByteType(state_.prevMovedByte[ply_ - 2]));
                ch1 = state_.mem->contHist[1][prevPt][state_.prevToSq[ply_ - 2]];
            }
            if (ply_ >= 4 && state_.prevToSq[ply_ - 4] >= 0) {
                const int prevPt =
                    static_cast<int>(pieceByteType(state_.prevMovedByte[ply_ - 4]));
                ch2 = state_.mem->contHist[2][prevPt][state_.prevToSq[ply_ - 4]];
            }
        }
        cur_ = 0;
        end_ = 0;
        for (int i = 0; i < count; ++i) {
            const FastMove m = raw[i];
            if (m == ttMove_ || m == killer0_ || m == killer1_ ||
                m == counterMove_) {
                continue;
            }
            if (end_ >= badBegin_) {
                break;
            }
            const int from = moveFrom(m);
            const int to = moveTo(m);
            const uint8_t fromByte = pos_.board[from];
            const int pt = static_cast<int>(pieceByteType(fromByte));
            int score = mainHTable != nullptr ? mainHTable[from][to] : 0;
            if (pawnHTable != nullptr) {
                score += pawnHTable[fromByte & 15][to] / 2;
            }
            if (ch0 != nullptr) {
                score += ch0[pt][to];
            }
            if (ch1 != nullptr) {
                score += ch1[pt][to];
            }
            if (ch2 != nullptr) {
                score += ch2[pt][to];
            }
            moves_[end_++] = {m, 0, score};
        }
        partialInsertionSort(moves_, moves_ + end_, -3500 * std::max(1, depth_));
    }

    void generateEvasions() {
        FastMove raw[MaxMoves];
        const int count = pos_.generateEvasions(raw, cs_);
        const FastColor us = static_cast<FastColor>(pos_.sideToMove);
        cur_ = 0;
        end_ = 0;
        for (int i = 0; i < count; ++i) {
            const FastMove m = raw[i];
            if (m == ttMove_) {
                continue;
            }
            const int from = moveFrom(m);
            const int to = moveTo(m);
            const uint8_t fromByte = pos_.board[from];
            const uint8_t toByte = pos_.board[to];
            const FastPiece fromPt = pieceByteType(fromByte);
            const FastPiece toPt = pieceByteType(toByte);
            const FastPiece promo = movePromo(m);
            const bool isEp = toByte == 0 && fromPt == Pawn && to == pos_.epSquare;
            const bool isCapture = toByte != 0 || isEp;
            const int promoBonus = promo != NoPiece ? orderingPieceValue(promo) : 0;

            if (isCapture) {
                const int targetVal =
                    toByte != 0 ? orderingPieceValue(toPt) : orderingPieceValue(Pawn);
                const int fromVal = orderingPieceValue(fromPt);
                const int gain = targetVal + promoBonus;
                const int capHist =
                    state_.mem != nullptr
                        ? state_.mem->captureHistory[fromByte & 15][to]
                                                    [isEp ? Pawn : toPt]
                        : 0;
                if (targetVal >= fromVal || seeGe(pos_, m, 0)) {
                    moves_[end_++] = {
                        m,
                        static_cast<uint16_t>(
                            FlagTactical | (static_cast<uint16_t>(gain) & GainMask)),
                        1'000'000 + 16 * targetVal - fromVal + promoBonus + capHist / 16};
                } else {
                    moves_[end_++] = {
                        m,
                        static_cast<uint16_t>(
                            FlagTactical | FlagLosing |
                            (static_cast<uint16_t>(gain) & GainMask)),
                        -200'000 + targetVal - fromVal};
                }
            } else if (promo != NoPiece) {
                const int score = promo == Queen ? (900'000 + promoBonus)
                                                 : (-250'000 + promoBonus);
                moves_[end_++] = {
                    m,
                    static_cast<uint16_t>(
                        FlagTactical | (static_cast<uint16_t>(promoBonus) & GainMask)),
                    score};
            } else {
                int score = 0;
                if (m == killer0_) {
                    score = 800'000;
                } else if (m == killer1_) {
                    score = 799'000;
                } else if (m == counterMove_) {
                    score = 798'000;
                } else {
                    const int mainH = state_.mem != nullptr
                                          ? state_.mem->mainHistory[us][from][to]
                                          : 0;
                    const int contH = readContinuationHistory(state_, ply_, fromPt, to);
                    score = mainH + contH;
                }
                moves_[end_++] = {m, 0, score};
            }
        }
        insertionSortAll(moves_, moves_ + end_);
    }

    const FastBoard &pos_;
    CheckState cs_{};
    const SearchState &state_;
    int ply_ = 0;
    int depth_ = 0;
    FastMove ttMove_ = NoFastMove;
    FastMove killer0_ = NoFastMove;
    FastMove killer1_ = NoFastMove;
    FastMove counterMove_ = NoFastMove;
    bool tacticalOnly_ = false;
    bool pinnedReady_ = false;
    Stage stage_ = StageTtMove;

    ScoredMove moves_[MaxMoves];
    int cur_ = 0;
    int end_ = 0;
    int badBegin_ = MaxMoves;
    int maxPrunedGain_ = -1;
};

// ---------------------------------------------------------------------------
// Quiescence & Negamax Search.
// ---------------------------------------------------------------------------

constexpr Bitboard CheckersUnknown = ~Bitboard{0};

int quiescence(FastBoard &pos, int depth, int alpha, int beta, int ply,
               bool pvNode, Bitboard precomputedCheckers,
               SearchState &state, int qply = 0) {
    if (limitsReached(state)) {
        return 0;
    }
    if (pvNode && ply < MaxSearchPly) {
        state.pvLength[ply] = ply;
    }
    if (ply > state.seldepth) {
        state.seldepth = ply;
    }

    const FastColor side = static_cast<FastColor>(pos.sideToMove);
    const Bitboard checkers =
        precomputedCheckers != CheckersUnknown ? precomputedCheckers
                                               : pos.computeCheckers();
    const bool inCheck = checkers != 0;

    if (isPathDraw(pos, state, ply, inCheck)) {
        return 0;
    }

    const bool useTable = state.table != nullptr;
    const quint64 key = useTable ? ttKeyForState(state, pos.hash) : 0;
    const int qTtDepth = inCheck ? 0 : -1;
    FastMove ttMove = NoFastMove;
    bool hasTtMove = false;
    int ttValue = 0;
    int ttStaticEval = TtNoEval;
    bool ttPv = pvNode;
    int hitFlag = TtEmpty;
    int hitValue = 0;

    if (useTable && probeTable(state, key, ply, qTtDepth, alpha, beta,
                             pos.halfmoveClock, ttMove, hasTtMove, ttValue,
                             ttStaticEval, ttPv, hitFlag, hitValue)) {
        if (!pvNode) {
            return ttValue;
        }
    }

    const int alphaOriginal = alpha;
    int best = -SearchInfinity;
    int rawStaticEval = TtNoEval;
    int cachedStaticEval = TtNoEval;
    int correctedStaticEval = TtNoEval;
    if (!inCheck) {
        if (ttStaticEval != TtNoEval) {
            cachedStaticEval = ttStaticEval;
            rawStaticEval = decodeCachedStaticEval(pos, state, ttStaticEval);
        } else {
            const LeafEval leaf = evaluateLeaf(pos, false, state, ply);
            rawStaticEval = leaf.raw;
            cachedStaticEval = leaf.cached;
        }
        correctedStaticEval = applyCorrection(state, pos, ply, rawStaticEval);
        int standPat = correctedStaticEval;
        if (!pvNode && pos.halfmoveClock < 90 &&
            (hitFlag == TtExact ||
             (hitFlag == TtLower && hitValue > standPat) ||
             (hitFlag == TtUpper && hitValue < standPat))) {
            standPat = hitValue;
        }
        if (standPat >= beta) {
            return standPat;
        }
        if (standPat > alpha) {
            alpha = standPat;
        }
        best = standPat;
    }

    if (depth <= 0 || ply >= MaxSearchPly) {
        if (!inCheck) {
            return best;
        }
        if (!pos.hasAnyLegalMove()) {
            return -MateScore + ply;
        }
        return applyCorrection(state, pos, ply, leafScore(pos, true, state, ply));
    }

    FastMove bestMove = NoFastMove;
    bool anyLegal = false;
    bool betaCutoff = false;
    CheckInfo ci{};
    bool ciReady = false;
    auto ensureCheckInfo = [&]() -> const CheckInfo & {
        if (!ciReady) {
            ci = pos.computeCheckInfo();
            ciReady = true;
        }
        return ci;
    };
    const int standPatBaseline = best;
    const bool allowDeltaPruning =
        !inCheck && pos.hasNonPawnMaterial(side) &&
        std::abs(standPatBaseline) < MateThreshold;

    MovePicker picker(pos, checkers, state, ply, /*depth=*/0, ttMove,
                      /*tacticalOnly=*/!inCheck);
    ScoredMove sm;
    while (picker.next(
        sm, (allowDeltaPruning && std::abs(alpha) < MateThreshold)
                ? (alpha - standPatBaseline - DeltaPruningMargin)
                : -1)) {
        const FastMove move = sm.move;
        if (!inCheck && (sm.isLosing() || (move == ttMove && !seeGe(pos, move, 0)))) {
            continue;
        }

        anyLegal = true;
        const int to = moveTo(move);
        const uint8_t movedByte = pos.board[moveFrom(move)];
        FastUndo undo;
        pos.makeMoveUnchecked(move, undo, /*updatePawnHash=*/true);
        if (useTable) {
            CHESSGUI_PREFETCH(&state.table[ttKeyForState(state, pos.hash) & state.tableMask]);
        }
        pushLazyNnueMove(move, undo, side, ply, state);
        state.prevMovedByte[ply] = movedByte;
        state.prevToSq[ply] = static_cast<int8_t>(to);
        const int score = -quiescence(pos, depth - 1, -beta, -alpha, ply + 1,
                                      pvNode, CheckersUnknown, state, qply + 1);
        pos.unmakeMove(move, undo);

        if (state.stopped) {
            return 0;
        }
        if (score > best) {
            best = score;
            bestMove = move;
            if (score > alpha) {
                alpha = score;
                if (pvNode) {
                    updatePv(state, ply, move);
                }
                if (score >= beta) {
                    betaCutoff = true;
                    break;
                }
            }
        }
    }

    // Search non-losing quiet checks at the first quiescence ply to resolve
    // forks, discovered checks and mating nets right at the search horizon.
    if (!betaCutoff && !inCheck && qply == 0 && !state.stopped &&
        std::abs(alpha) < MateThreshold &&
        std::abs(standPatBaseline) < MateThreshold &&
        pos.kingSq[oppositeColor(side)] < 64) {
        constexpr int MaxQuietChecks = 8;
        const CheckInfo &qci = ensureCheckInfo();
        FastMove quietRaw[MaxMoves];
        const int quietCount = pos.generateQuietChecks(quietRaw, qci);
        bool qcsReady = false;
        CheckState qcs{Bitboard{0}, Bitboard{0}};
        auto ensureQcs = [&]() -> const CheckState & {
            if (!qcsReady) {
                qcs.pinned = picker.ensureAndGetPinned();
                qcsReady = true;
            }
            return qcs;
        };
        int quietChecksSearched = 0;

        auto tryQuietCheck = [&](FastMove move, bool knownCheck) -> bool {
            if ((!knownCheck && !pos.givesCheck(move, qci)) ||
                !pos.isLegalMove(move, ensureQcs()) ||
                !seeGe(pos, move, 0)) {
                return false;
            }
            anyLegal = true;
            ++quietChecksSearched;
            const int to = moveTo(move);
            const uint8_t movedByte = pos.board[moveFrom(move)];
            FastUndo undo;
            pos.makeMoveUnchecked(move, undo, /*updatePawnHash=*/true);
            if (useTable) {
                CHESSGUI_PREFETCH(&state.table[ttKeyForState(state, pos.hash) & state.tableMask]);
            }
            pushLazyNnueMove(move, undo, side, ply, state);
            state.prevMovedByte[ply] = movedByte;
            state.prevToSq[ply] = static_cast<int8_t>(to);
            const int score = -quiescence(pos, depth - 1, -beta, -alpha,
                                          ply + 1, pvNode, CheckersUnknown,
                                          state, qply + 1);
            pos.unmakeMove(move, undo);
            if (state.stopped) {
                return true;
            }
            if (score > best) {
                best = score;
                bestMove = move;
                if (score > alpha) {
                    alpha = score;
                    if (pvNode) {
                        updatePv(state, ply, move);
                    }
                    if (score >= beta) {
                        betaCutoff = true;
                        return true;
                    }
                }
            }
            return false;
        };

        bool doneQuietChecks = false;
        if (ttMove != NoFastMove && !isTacticalMove(pos, ttMove) &&
            pos.isPseudoLegalMove(ttMove)) {
            doneQuietChecks = tryQuietCheck(ttMove, /*knownCheck=*/false);
        }
        for (int i = 0;
             !doneQuietChecks && i < quietCount &&
             quietChecksSearched < MaxQuietChecks;
             ++i) {
            const FastMove move = quietRaw[i];
            if (move == ttMove) {
                continue;
            }
            doneQuietChecks = tryQuietCheck(move, /*knownCheck=*/true);
        }
        if (state.stopped) {
            return 0;
        }
    }

    if (!anyLegal && inCheck) {
        return -MateScore + ply;
    }

    if (picker.maxPrunedGain() >= 0) {
        best = std::max(best,
                        std::min(alpha, standPatBaseline +
                                            picker.maxPrunedGain() +
                                            DeltaPruningMargin));
    }

    if (useTable && !state.stopped && best > -SearchInfinity) {
        const int flag = best <= alphaOriginal
                             ? TtUpper
                             : (best >= beta ? TtLower : TtExact);
        storeTable(state, key, qTtDepth, valueToTable(best, ply),
                   cachedStaticEval, flag, ttPv, bestMove);
    }
    return best;
}

int negamax(FastBoard &pos, int depth, int quiescenceDepth, int alpha, int beta,
            int ply, bool pvNode, bool cutNode, Bitboard precomputedCheckers,
            int extensionsUsed, SearchState &state) {
    if (depth <= 0 || ply >= MaxSearchPly) {
        return quiescence(pos, quiescenceDepth, alpha, beta, ply, pvNode,
                          precomputedCheckers, state);
    }

    if (limitsReached(state)) {
        return 0;
    }
    if (pvNode && ply < MaxSearchPly) {
        state.pvLength[ply] = ply;
    }
    if (ply > state.seldepth) {
        state.seldepth = ply;
    }

    const bool excludedNode =
        ply < MaxSearchPly && state.excludedMove[ply] != NoFastMove;
    if (!excludedNode && ply < MaxSearchPly) {
        state.doubleExtensions[ply] =
            ply > 0 ? state.doubleExtensions[ply - 1] : 0;
    }

    const FastColor side = static_cast<FastColor>(pos.sideToMove);
    const Bitboard checkers =
        precomputedCheckers != CheckersUnknown ? precomputedCheckers
                                               : pos.computeCheckers();
    const bool inCheck = checkers != 0;

    if (!excludedNode && isPathDraw(pos, state, ply, inCheck)) {
        return 0;
    }

    const bool upcomingRep =
        !excludedNode && !pvNode && !inCheck && alpha < 0 &&
        pos.halfmoveClock >= 3 &&
        pos.hasGameCycle(state.repKeys, state.rootKeyIndex + ply,
                         std::max(0, state.lastNullKeyIndex + 1));

    // Mate distance pruning.
    alpha = std::max(alpha, -MateScore + ply);
    beta = std::min(beta, MateScore - ply - 1);
    if (alpha >= beta) {
        return alpha;
    }

    const bool useTable = state.table != nullptr;
    const quint64 key = useTable ? ttKeyForState(state, pos.hash) : 0;
    FastMove ttMove = NoFastMove;
    bool hasTtMove = false;
    int ttValue = 0;
    int ttStaticEval = TtNoEval;
    bool ttPv = pvNode;
    int hitFlag = TtEmpty;
    int hitValue = 0;
    int hitDepth = -100;

    if (!excludedNode && useTable &&
        probeTable(state, key, ply, depth, alpha, beta, pos.halfmoveClock,
                   ttMove, hasTtMove, ttValue, ttStaticEval, ttPv, hitFlag,
                   hitValue, &hitDepth)) {
        if (!pvNode) {
            return ttValue;
        }
    }

    // Internal Iterative Reductions (IIR).
    if (!excludedNode && depth >= 4 && !hasTtMove && !inCheck) {
        --depth;
    }

    // Static evaluation (corrected by pawn correction history) & `improving` flag.
    int rawStaticEval = TtNoEval;
    int cachedStaticEval = TtNoEval;
    int correctedStaticEval = TtNoEval;
    int eval = 0;
    bool improving = false;
    if (inCheck) {
        state.staticEvals[ply] = TtNoEval;
    } else {
        if (ttStaticEval != TtNoEval) {
            cachedStaticEval = ttStaticEval;
            rawStaticEval = decodeCachedStaticEval(pos, state, ttStaticEval);
        } else {
            const LeafEval leaf = evaluateLeaf(pos, false, state, ply);
            rawStaticEval = leaf.raw;
            cachedStaticEval = leaf.cached;
            if (!excludedNode && useTable && hitFlag == TtEmpty &&
                !state.stopped && cachedStaticEval != TtNoEval) {
                storeTable(state, key, TtEvalOnlyDepth, 0, cachedStaticEval,
                           TtUpper, ttPv, NoFastMove);
            }
        }
        correctedStaticEval = applyCorrection(state, pos, ply, rawStaticEval);
        state.staticEvals[ply] = correctedStaticEval;
        eval = correctedStaticEval;
        if (pos.halfmoveClock < 90 &&
            (hitFlag == TtExact ||
             (hitFlag == TtLower && hitValue > eval) ||
             (hitFlag == TtUpper && hitValue < eval))) {
            eval = hitValue;
        }
        if (ply >= 2 && state.staticEvals[ply - 2] != TtNoEval) {
            improving = correctedStaticEval > state.staticEvals[ply - 2];
        }
    }

    // Reverse Futility Pruning (Static Null Move Pruning).
    if (!pvNode && !inCheck && !upcomingRep && depth <= 6 &&
        std::abs(beta) < MateThreshold && std::abs(eval) < MateThreshold) {
        const int rfpMargin = (improving ? 65 : 85) * depth;
        if (eval - rfpMargin >= beta) {
            return (eval + beta) / 2;
        }
    }

    // Razoring.
    if (!pvNode && !inCheck && !upcomingRep && depth <= 2 &&
        std::abs(alpha) < MateThreshold &&
        std::popcount(pos.occupancy()) > 6) {
        const int razorMargin = 300 + 250 * depth;
        if (eval + razorMargin <= alpha) {
            const int q = quiescence(pos, quiescenceDepth, alpha, alpha + 1,
                                     ply, false, Bitboard{0}, state);
            if (state.stopped) {
                return 0;
            }
            if (q <= alpha) {
                return q;
            }
        }
    }

    // Adaptive Null Move Pruning with zugzwang verification.
    if (!pvNode && !inCheck && !upcomingRep &&
        (ply == 0 || state.prevToSq[ply - 1] >= 0) &&
        depth >= 3 && eval >= beta && std::abs(beta) < MateThreshold &&
        pos.hasNonPawnMaterial(side) && ply >= state.nmpMinPly) {
        if (g_collectNullMoveStats.load(std::memory_order_relaxed)) {
            g_nmpTotalAttempts.fetch_add(1, std::memory_order_relaxed);
            if (state.lastNullKeyIndex >= 0) {
                g_nmpNestedAttempts.fetch_add(1, std::memory_order_relaxed);
            }
            if (ply > 0 && state.prevToSq[ply - 1] < 0) {
                g_nmpConsecutiveAttempts.fetch_add(1, std::memory_order_relaxed);
            }
        }
        const int R = 3 + depth / 6 + std::min((eval - beta) / 200, 3);
        const int nextDepth = std::max(0, depth - R);
        FastNullUndo nullUndo;
        pos.makeNullMoveUnchecked(nullUndo);
        pushLazyNnueNullMove(ply, state);
        const int prevLastNull = state.lastNullKeyIndex;
        state.lastNullKeyIndex = state.rootKeyIndex + ply;
        state.prevMovedByte[ply] = 0;
        state.prevToSq[ply] = -1;
        // Opponent cannot be in check immediately after a null move.
        const int nullScore =
            -negamax(pos, nextDepth, quiescenceDepth, -beta, -beta + 1,
                     ply + 1, false, !cutNode, Bitboard{0}, extensionsUsed, state);
        state.lastNullKeyIndex = prevLastNull;
        pos.unmakeNullMove(nullUndo);
        if (state.stopped) {
            return 0;
        }
        if (nullScore >= beta) {
            const int safeScore =
                nullScore >= MateThreshold ? beta : nullScore;
            if (depth < 10 && pos.nonPawnCount[side] > 1) {
                return safeScore;
            }
            // Verification search with null-move disabled for a subtree.
            const int prevNmpMinPly = state.nmpMinPly;
            state.nmpMinPly = ply + nextDepth * 3 / 4 + 1;
            const int verifyScore =
                negamax(pos, nextDepth, quiescenceDepth, beta - 1, beta,
                        ply, false, false, Bitboard{0}, extensionsUsed, state);
            state.nmpMinPly = prevNmpMinPly;
            if (state.stopped) {
                return 0;
            }
            if (verifyScore >= beta) {
                return safeScore;
            }
        }
    }

    // ProbCut on non-PV nodes: if a good capture beats beta + margin at reduced
    // depth, cut off early.
    if (!pvNode && !inCheck && !upcomingRep && !excludedNode && depth >= 5 &&
        std::abs(beta) < MateThreshold && std::abs(eval) < MateThreshold) {
        const int probCutBeta = beta + 200;
        const bool ttBlocksProbCut =
            hitFlag != TtEmpty && hitDepth >= depth - 3 &&
            hitValue < probCutBeta &&
            (hitFlag == TtUpper || hitFlag == TtExact);
        if (probCutBeta < MateThreshold && !ttBlocksProbCut) {
            const int minGain = probCutBeta - eval - 1;
            MovePicker pcPicker(pos, checkers, state, ply, /*depth=*/0, ttMove,
                                /*tacticalOnly=*/true);
            ScoredMove pcMove;
            while (pcPicker.next(pcMove, minGain)) {
                const FastMove move = pcMove.move;
                if (pcMove.isLosing() || !seeGe(pos, move, probCutBeta - eval)) {
                    continue;
                }
                const int to = moveTo(move);
                const uint8_t movedByte = pos.board[moveFrom(move)];
                FastUndo undo;
                pos.makeMoveUnchecked(move, undo, /*updatePawnHash=*/true);
                if (useTable) {
                    CHESSGUI_PREFETCH(&state.table[ttKeyForState(state, pos.hash) & state.tableMask]);
                }
                pushLazyNnueMove(move, undo, side, ply, state);
                state.prevMovedByte[ply] = movedByte;
                state.prevToSq[ply] = static_cast<int8_t>(to);

                int pcScore = -quiescence(pos, quiescenceDepth, -probCutBeta,
                                          -probCutBeta + 1, ply + 1, false,
                                          CheckersUnknown, state);
                if (pcScore >= probCutBeta && !state.stopped) {
                    pcScore = -negamax(pos, depth - 4, quiescenceDepth,
                                       -probCutBeta, -probCutBeta + 1, ply + 1,
                                       false, !cutNode, CheckersUnknown,
                                       extensionsUsed, state);
                }
                pos.unmakeMove(move, undo);
                if (state.stopped) {
                    return 0;
                }
                if (pcScore >= probCutBeta) {
                    if (useTable) {
                        storeTable(state, key, depth - 3,
                                   valueToTable(pcScore, ply), cachedStaticEval,
                                   TtLower, ttPv, move);
                    }
                    return pcScore;
                }
            }
        }
    }

    const int alphaOriginal = alpha;
    const bool ttCapture =
        ttMove != NoFastMove && isTacticalMove(pos, ttMove);
    const int corrMag =
        (!inCheck && rawStaticEval != TtNoEval && correctedStaticEval != TtNoEval)
            ? std::abs(correctedStaticEval - rawStaticEval)
            : 0;
    const std::size_t pawnHistIdx =
        static_cast<std::size_t>(pos.pawnHash & PawnHistMask);
    CheckInfo ci{};
    bool ciReady = false;
    auto ensureCheckInfo = [&]() -> const CheckInfo & {
        if (!ciReady) {
            ci = pos.computeCheckInfo();
            ciReady = true;
        }
        return ci;
    };
    int best = -SearchInfinity;
    FastMove bestMove = NoFastMove;
    bool anyLegal = false;
    bool quietPruned = false;
    int movesSearched = 0;
    int quietsSearched = 0;
    FastMove searchedQuiets[MaxMoves];
    int searchedQuietCount = 0;
    FastMove searchedCaptures[64];
    int searchedCaptureCount = 0;

    MovePicker picker(pos, checkers, state, ply, depth, ttMove,
                      /*tacticalOnly=*/false);
    ScoredMove sm;
    while (picker.next(sm)) {
        const FastMove move = sm.move;
        if (excludedNode && move == state.excludedMove[ply]) {
            continue;
        }
        anyLegal = true;
        const bool tactical = sm.isTactical();
        const bool losing = sm.isLosing();
        const int from = moveFrom(move);
        const int to = moveTo(move);
        const uint8_t movedByte = pos.board[from];
        const FastPiece movedPt = pieceByteType(movedByte);

        int quietHistory = 0;
        bool quietHistoryLoaded = false;
        auto ensureQuietHistory = [&]() {
            if (!quietHistoryLoaded && !tactical && state.mem != nullptr) {
                quietHistory =
                    state.mem->mainHistory[side][from][to] +
                    readContinuationHistory(state, ply, movedPt, to) +
                    state.mem->pawnHistory[pawnHistIdx][movedByte & 15][to] / 2;
                quietHistoryLoaded = true;
            }
            return quietHistory;
        };

        bool checkedGivesCheck = false;
        bool moveGivesCheck = false;
        auto ensureGivesCheck = [&]() {
            if (!checkedGivesCheck) {
                moveGivesCheck = pos.givesCheck(move, ensureCheckInfo());
                checkedGivesCheck = true;
            }
            return moveGivesCheck;
        };

        if (movesSearched >= 1 && !pvNode && !inCheck &&
            best > -MateThreshold && std::abs(alpha) < MateThreshold) {
            if (!tactical) {
                // Late Move Pruning (LMP) and Futility Pruning up to depth 4.
                if (depth <= 4) {
                    const int lmpLimit =
                        (3 + depth * depth) / (improving ? 1 : 2);
                    if (quietsSearched >= lmpLimit && !ensureGivesCheck()) {
                        quietPruned = true;
                        continue;
                    }
                    const int futMargin = 120 + 100 * depth;
                    if (eval + futMargin <= alpha && !ensureGivesCheck()) {
                        quietPruned = true;
                        best = std::max(best, eval + futMargin);
                        continue;
                    }
                }
                // History Pruning on late quiet moves (4 summed history tables).
                if (depth <= 3 && movesSearched >= 2 && state.mem != nullptr &&
                    ensureQuietHistory() < -4000 * depth &&
                    !ensureGivesCheck()) {
                    quietPruned = true;
                    continue;
                }
                // Quiet SEE Pruning modulated by quiet history.
                if (depth <= 5) {
                    const int qSeeThresh =
                        -50 * depth * depth -
                        (state.mem != nullptr
                             ? std::clamp(ensureQuietHistory() / 64, -200, 200)
                             : 0);
                    if (!seeGe(pos, move, qSeeThresh) && !ensureGivesCheck()) {
                        quietPruned = true;
                        continue;
                    }
                }
            } else if (losing && depth <= 3) {
                const FastPiece capPt =
                    pos.board[to] != 0 ? pieceByteType(pos.board[to]) : Pawn;
                const int capHist =
                    state.mem != nullptr
                        ? state.mem->captureHistory[movedByte & 15][to][capPt]
                        : 0;
                const int cSeeThresh =
                    -80 * depth * depth - std::clamp(capHist / 64, -200, 200);
                // SEE pruning of losing captures modulated by capture history.
                if (!seeGe(pos, move, cSeeThresh) && !ensureGivesCheck()) {
                    continue;
                }
            }
        }

        if (!tactical) {
            ++quietsSearched;
            if (searchedQuietCount < MaxMoves) {
                searchedQuiets[searchedQuietCount++] = move;
            }
        } else if (pos.board[to] != 0 ||
                   (movedPt == Pawn && to == pos.epSquare)) {
            if (searchedCaptureCount < 64) {
                searchedCaptures[searchedCaptureCount++] = move;
            }
        }

        // Singular Extensions + Multi-Cut + Negative Extensions on the TT move.
        int singularExtension = 0;
        bool hasSingularResult = false;
        const uint8_t savedDoubleExt =
            ply < MaxSearchPly ? state.doubleExtensions[ply] : 0;
        bool modifiedDoubleExt = false;
        if (ply > 0 && move == ttMove && !excludedNode && depth >= 7 &&
            hitDepth >= depth - 3 && hitFlag != TtEmpty && hitFlag != TtUpper &&
            std::abs(hitValue) < MateThreshold - 128 &&
            ply < 2 * state.rootDepth) {
            const int singularBeta = hitValue - 2 * depth;
            const int singularDepth = (depth - 1) / 2;

            state.excludedMove[ply] = move;
            const int singularScore =
                negamax(pos, singularDepth, quiescenceDepth, singularBeta - 1,
                        singularBeta, ply, false, cutNode, checkers,
                        extensionsUsed, state);
            state.excludedMove[ply] = NoFastMove;

            if (state.stopped) {
                return 0;
            }
            hasSingularResult = true;

            if (singularScore < singularBeta) {
                singularExtension = 1;
                if (!pvNode && singularScore < singularBeta - 20 &&
                    state.doubleExtensions[ply] < MaxDoubleExtensions) {
                    singularExtension = 2;
                    state.doubleExtensions[ply] =
                        static_cast<uint8_t>((ply > 0 ? state.doubleExtensions[ply - 1] : 0) + 1);
                    modifiedDoubleExt = true;
                }
            } else if (singularBeta >= beta) {
                return singularBeta;
            } else if (!pvNode && hitValue >= beta) {
                singularExtension = -2;
            } else if (cutNode) {
                singularExtension = -1;
            }
        }

        const bool moveIsCheck = ensureGivesCheck();
        FastUndo undo;
        pos.makeMoveUnchecked(move, undo, /*updatePawnHash=*/true);
        if (useTable) {
            CHESSGUI_PREFETCH(&state.table[ttKeyForState(state, pos.hash) & state.tableMask]);
        }
        pushLazyNnueMove(move, undo, side, ply, state);
        state.prevMovedByte[ply] = movedByte;
        state.prevToSq[ply] = static_cast<int8_t>(to);

        const Bitboard childCheckers =
            moveIsCheck ? pos.computeCheckers() : Bitboard{0};
        const bool givesCheck = moveIsCheck;

        int extension = singularExtension;
        int nextExt = extensionsUsed;
        if (!hasSingularResult && givesCheck && !inCheck &&
            extensionsUsed < MaxCheckExtensions && ply < 2 * state.rootDepth) {
            extension = 1;
            nextExt = extensionsUsed + 1;
        }
        const int newDepth = std::max(0, depth - 1 + extension);

        int reduction = 0;
        if (depth >= 3 && movesSearched >= (pvNode ? 3 : 2) &&
            (!tactical || losing)) {
            int r = LmrTable[std::min(depth, 63)][std::min(movesSearched + 1, 63)];
            if (pvNode || ttPv) {
                r -= LmrScale;
            }
            if (cutNode && !ttPv) {
                r += LmrScale;
            }
            if (!improving) {
                r += 768;
            }
            if (givesCheck || inCheck) {
                r -= LmrScale;
            }
            if (ttCapture && !tactical) {
                r += 640;
            }
            if (ply < MaxSearchPly &&
                (move == state.killers[ply][0] || move == state.killers[ply][1])) {
                r -= LmrScale;
            }
            if (corrMag > 40) {
                r -= std::min(512, (corrMag - 40) * 6);
            }
            if (!tactical && state.mem != nullptr) {
                r -= std::clamp(ensureQuietHistory() / 8, -2048, 2048);
            }
            reduction = std::clamp(r / LmrScale, 0, std::max(0, newDepth - 1));
        }

        int score = 0;
        if (movesSearched == 0) {
            score = -negamax(pos, newDepth, quiescenceDepth, -beta, -alpha,
                             ply + 1, pvNode, pvNode ? false : !cutNode,
                             childCheckers, nextExt, state);
        } else {
            score = -negamax(pos, newDepth - reduction, quiescenceDepth,
                             -alpha - 1, -alpha, ply + 1, false, true,
                             childCheckers, nextExt, state);
            if (reduction > 0 && score > alpha && !state.stopped) {
                // Deeper / shallower LMR re-search based on margin over best.
                int researchDepth = newDepth;
                if (best > -MateThreshold && std::abs(best) < MateThreshold &&
                    std::abs(score) < MateThreshold &&
                    ply < 2 * state.rootDepth) {
                    if (score > best + 35 + 2 * newDepth) {
                        researchDepth = newDepth + 1;
                    } else if (score < best + newDepth &&
                               newDepth - 1 > newDepth - reduction) {
                        researchDepth = newDepth - 1;
                    }
                }
                score = -negamax(pos, researchDepth, quiescenceDepth,
                                 -alpha - 1, -alpha, ply + 1, false, !cutNode,
                                 childCheckers, nextExt, state);
                if (!tactical && state.mem != nullptr && !state.stopped) {
                    const int lmrBonus = std::min(400, 32 * depth);
                    const int delta = score > alpha ? lmrBonus : -lmrBonus;
                    updateGravity(state.mem->mainHistory[side][from][to], delta);
                    updateGravityI16(
                        state.mem->pawnHistory[pawnHistIdx][movedByte & 15][to],
                        delta);
                    updateContinuationHistory(state, ply, movedByte, to, delta);
                }
            }
            if (pvNode && score > alpha && score < beta && !state.stopped) {
                score = -negamax(pos, newDepth, quiescenceDepth, -beta, -alpha,
                                 ply + 1, true, false, childCheckers, nextExt,
                                 state);
            }
        }

        pos.unmakeMove(move, undo);
        if (modifiedDoubleExt && ply < MaxSearchPly) {
            state.doubleExtensions[ply] = savedDoubleExt;
        }
        ++movesSearched;

        if (state.stopped) {
            return 0;
        }

        if (score > best) {
            best = score;
            bestMove = move;
            if (score > alpha) {
                alpha = score;
                if (pvNode) {
                    updatePv(state, ply, move);
                }
                if (score >= beta) {
                    const int bonus =
                        std::min(1600, 16 * depth * depth + 32 * depth - 16);
                    if (!tactical) {
                        if (ply < MaxSearchPly && state.killers[ply][0] != move) {
                            state.killers[ply][1] = state.killers[ply][0];
                            state.killers[ply][0] = move;
                        }
                        if (state.mem != nullptr) {
                            if (ply > 0 && state.prevToSq[ply - 1] >= 0) {
                                state.mem->counterMoves[state.prevMovedByte[ply - 1] & 15]
                                                       [state.prevToSq[ply - 1]] = move;
                            }
                            updateGravity(state.mem->mainHistory[side][from][to],
                                          bonus);
                            updateGravityI16(
                                state.mem->pawnHistory[pawnHistIdx][movedByte & 15][to],
                                bonus);
                            updateContinuationHistory(state, ply, movedByte, to,
                                                      bonus);
                            for (int q = 0; q < searchedQuietCount - 1; ++q) {
                                const FastMove qm = searchedQuiets[q];
                                const int qFrom = moveFrom(qm);
                                const int qTo = moveTo(qm);
                                const uint8_t qFromByte = pos.board[qFrom];
                                updateGravity(
                                    state.mem->mainHistory[side][qFrom][qTo],
                                    -bonus);
                                updateGravityI16(
                                    state.mem->pawnHistory[pawnHistIdx][qFromByte & 15][qTo],
                                    -bonus);
                                updateContinuationHistory(
                                    state, ply, qFromByte, qTo, -bonus);
                            }
                            for (int c = 0; c < searchedCaptureCount; ++c) {
                                const FastMove cm = searchedCaptures[c];
                                const int cTo = moveTo(cm);
                                const uint8_t cFromB = pos.board[moveFrom(cm)];
                                const FastPiece capPt =
                                    pos.board[cTo] != 0
                                        ? pieceByteType(pos.board[cTo])
                                        : Pawn;
                                updateGravity(
                                    state.mem->captureHistory[cFromB & 15][cTo][capPt],
                                    -bonus / 2);
                            }
                        }
                    } else if (state.mem != nullptr &&
                               (pos.board[to] != 0 ||
                                (movedPt == Pawn && to == pos.epSquare))) {
                        const FastPiece capPt =
                            pos.board[to] != 0 ? pieceByteType(pos.board[to]) : Pawn;
                        updateGravity(
                            state.mem->captureHistory[movedByte & 15][to][capPt],
                            bonus);
                        for (int c = 0; c < searchedCaptureCount - 1; ++c) {
                            const FastMove cm = searchedCaptures[c];
                            const int cTo = moveTo(cm);
                            const uint8_t cFromB = pos.board[moveFrom(cm)];
                            const FastPiece prevCapPt =
                                pos.board[cTo] != 0
                                    ? pieceByteType(pos.board[cTo])
                                    : Pawn;
                            updateGravity(
                                state.mem->captureHistory[cFromB & 15][cTo][prevCapPt],
                                -bonus);
                        }
                    }
                    break;
                }
            }
        }
    }

    if (!anyLegal) {
        return inCheck ? (-MateScore + ply) : 0;
    }

    if (!excludedNode && !state.stopped && best > -SearchInfinity) {
        const int flag = best <= alphaOriginal
                             ? TtUpper
                             : (best >= beta ? TtLower : TtExact);
        const FastMove ttMoveToStore =
            (flag == TtUpper) ? NoFastMove : bestMove;
        if (!inCheck &&
            (ttMoveToStore == NoFastMove || !isTacticalMove(pos, ttMoveToStore)) &&
            !(flag == TtLower && best <= correctedStaticEval) &&
            !(flag == TtUpper && best >= correctedStaticEval) &&
            !(flag == TtUpper && quietPruned)) {
            updateCorrection(state, pos, ply, depth, best, rawStaticEval);
        }
        if (useTable) {
            storeTable(state, key, depth, valueToTable(best, ply),
                       cachedStaticEval, flag, ttPv, ttMoveToStore);
        }
    }
    return best;
}

// ---------------------------------------------------------------------------
// Thread pool & Lazy SMP root orchestration.
// ---------------------------------------------------------------------------

constexpr int MaxSearchThreads = 64;

std::atomic<int> searchThreadOverride{0};

int hardwareThreads() {
    unsigned count = std::thread::hardware_concurrency();
    if (const char *overrideThreads = std::getenv("CHESSGUI_EVAL_THREADS")) {
        const int requested = std::atoi(overrideThreads);
        if (requested > 0) {
            count = static_cast<unsigned>(requested);
        }
    }
    return static_cast<int>(
        std::min(count == 0 ? 1u : count, static_cast<unsigned>(MaxSearchThreads)));
}

int rootWorkerLimit() {
    const int requested = searchThreadOverride.load(std::memory_order_relaxed);
    if (requested > 0) {
        return std::min(requested, MaxSearchThreads);
    }
    return hardwareThreads();
}

int computeHashfull(const TtBucket *table, quint64 tableMask, uint8_t currentGen) {
    if (table == nullptr) {
        return 0;
    }
    const std::size_t bucketCount = static_cast<std::size_t>(tableMask) + 1;
    const std::size_t sampleBuckets = std::min<std::size_t>(bucketCount, 1000);
    const uint8_t gen5 = maskTtGeneration(currentGen);
    int used = 0;
    for (std::size_t b = 0; b < sampleBuckets; ++b) {
        const TtBucket &bucket = table[b];
        for (int w = 0; w < TtBucketWays; ++w) {
            const uint64_t data = bucket.data[w].load(std::memory_order_relaxed);
            if (data != 0 && unpackFlag(data) != TtEmpty &&
                unpackGeneration(data) == gen5) {
                ++used;
            }
        }
    }
    const int totalSlots = static_cast<int>(sampleBuckets) * TtBucketWays;
    return totalSlots > 0 ? (used * 1000) / totalSlots : 0;
}

class SearchPool {
public:
    static SearchPool &instance() {
        static SearchPool pool;
        return pool;
    }

    [[nodiscard]] int size() const {
        return static_cast<int>(threads_.size()) + 1;
    }

    bool tryRun(int workerCount, const std::function<void(int)> &job,
                int waitMs = 50) {
        const int clampedWorkers = std::clamp(workerCount, 1, MaxSearchThreads);
        if (clampedWorkers <= 1) {
            job(0);
            return true;
        }

        std::unique_lock<std::timed_mutex> serialise(
            runMutex_, std::chrono::milliseconds(waitMs));
        if (!serialise.owns_lock()) {
            return false;
        }
        ensureHelpersLocked(clampedWorkers - 1);

        {
            std::lock_guard<std::mutex> lock(mutex_);
            job_ = &job;
            jobCount_ = clampedWorkers;
            next_ = 1; // Calling thread executes workerId 0 directly.
            remaining_ = clampedWorkers - 1;
            ++generation_;
        }
        wakeWorkers_.notify_all();

        job(0);

        std::unique_lock<std::mutex> lock(mutex_);
        done_.wait(lock, [this] { return remaining_ == 0; });
        return true;
    }

private:
    SearchPool() {
        const int initialHelpers = std::max(0, hardwareThreads() - 1);
        ensureHelpersLocked(initialHelpers);
    }

    void ensureHelpersLocked(int desiredHelpers) {
        const int capped = std::clamp(desiredHelpers, 0, MaxSearchThreads - 1);
        while (static_cast<int>(threads_.size()) < capped) {
            threads_.emplace_back([this] { workerLoop(); });
        }
    }

    ~SearchPool() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            quit_ = true;
            ++generation_;
        }
        wakeWorkers_.notify_all();
        for (std::thread &thread : threads_) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    void workerLoop() {
        int seenGeneration = 0;
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
            wakeWorkers_.wait(lock, [this, seenGeneration] {
                return generation_ != seenGeneration;
            });
            if (quit_) {
                return;
            }
            seenGeneration = generation_;
            lock.unlock();

            while (true) {
                int index;
                // Re-read the job pointer for every iteration instead of
                // caching it across the unlock: a worker can be preempted here
                // and a new run() can start (and finish) in the meantime, which
                // would leave a cached pointer dangling.
                const std::function<void(int)> *job;
                {
                    std::lock_guard<std::mutex> guard(mutex_);
                    if (next_ >= jobCount_) {
                        break;
                    }
                    index = next_++;
                    job = job_;
                }
                (*job)(index);

                std::lock_guard<std::mutex> guard(mutex_);
                if (--remaining_ == 0) {
                    done_.notify_one();
                }
            }
            lock.lock();
        }
    }

    std::vector<std::thread> threads_;
    std::timed_mutex runMutex_;
    std::mutex mutex_;
    std::condition_variable wakeWorkers_;
    std::condition_variable done_;
    const std::function<void(int)> *job_ = nullptr;
    int jobCount_ = 0;
    int next_ = 0;
    int remaining_ = 0;
    int generation_ = 0;
    bool quit_ = false;
};

struct RootIterationResult {
    int score = -SearchInfinity;
    FastMove move = NoFastMove;
    bool aborted = false;
};

void initSearchState(SearchState &state, const FastBoard &rootBoard,
                     const std::vector<quint64> &preRootKeys, int targetDepth,
                     TtBucket *table, quint64 tableMask, uint8_t ttGen,
                     SearchControl *control, const Nnue::Network *nnue,
                     uint64_t clearEpoch) {
    state.mem = &threadWorkerMemory();
    state.mem->prepareForSearch(targetDepth, clearEpoch);
    state.table = table;
    state.tableMask = tableMask;
    state.ttKeySalt = (nnue != nullptr) ? 0 : ClassicalTtKeySalt;
    state.ttGen = maskTtGeneration(ttGen);
    state.control = control;
    state.nnue = nnue;
    state.rootDepth = targetDepth;
    state.clearPerSearch();

    state.rootKeyIndex = static_cast<int>(preRootKeys.size());
    for (int i = 0; i < state.rootKeyIndex; ++i) {
        state.repKeys[i] = preRootKeys[static_cast<std::size_t>(i)];
    }
    state.repKeys[state.rootKeyIndex] = rootBoard.repetitionHash();

    if (nnue != nullptr) {
        state.mem->nnueStack.slot[0] = 0;
        state.mem->nnueStack.parentSlot[0] = -1;
        nnue->refreshPerspectiveWithCache(rootBoard, White,
                                          state.mem->nnueStack.acc[0],
                                          state.mem->finnyTable);
        nnue->refreshPerspectiveWithCache(rootBoard, Black,
                                          state.mem->nnueStack.acc[0],
                                          state.mem->finnyTable);
    }
}

RootIterationResult searchRootIteration(FastBoard &pos,
                                        const FastMove *orderedMoves,
                                        int moveCount, int depth,
                                        int quiescenceDepth, int alpha,
                                        int beta, SearchState &state,
                                        qint64 *rootMoveNodes = nullptr) {
    RootIterationResult out;
    const FastColor rootSide = static_cast<FastColor>(pos.sideToMove);
    state.rootDepth = depth;
    state.pvLength[0] = 0;

    for (int i = 0; i < moveCount; ++i) {
        if (state.stopped) {
            out.aborted = true;
            break;
        }
        const FastMove move = orderedMoves[i];
        const int to = moveTo(move);
        const uint8_t movedByte = pos.board[moveFrom(move)];
        const qint64 nodesBefore = state.nodes;
        FastUndo undo;
        pos.makeMoveUnchecked(move, undo, /*updatePawnHash=*/true);
        if (state.table != nullptr) {
            CHESSGUI_PREFETCH(&state.table[ttKeyForState(state, pos.hash) & state.tableMask]);
        }
        pushLazyNnueMove(move, undo, rootSide, 0, state);
        state.prevMovedByte[0] = movedByte;
        state.prevToSq[0] = static_cast<int8_t>(to);
        const Bitboard childCheckers = pos.computeCheckers();

        int score = 0;
        if (i == 0) {
            score = -negamax(pos, depth - 1, quiescenceDepth, -beta, -alpha,
                             1, true, false, childCheckers, 0, state);
        } else {
            score = -negamax(pos, depth - 1, quiescenceDepth, -alpha - 1,
                             -alpha, 1, false, true, childCheckers, 0, state);
            if (score > alpha && score < beta && !state.stopped) {
                score = -negamax(pos, depth - 1, quiescenceDepth, -beta,
                                 -alpha, 1, true, false, childCheckers, 0, state);
            }
        }
        pos.unmakeMove(move, undo);
        if (rootMoveNodes != nullptr) {
            rootMoveNodes[move & 0x0FFFu] += (state.nodes - nodesBefore);
        }

        if (state.stopped) {
            out.aborted = true;
            break;
        }
        if (score > out.score) {
            out.score = score;
            out.move = move;
            if (score > alpha) {
                alpha = score;
                if (score < beta) {
                    updatePv(state, 0, move);
                }
                if (score >= beta) {
                    break;
                }
            }
        }
    }
    return out;
}

RootIterationResult searchRootWithAspiration(FastBoard &pos,
                                             FastMove *orderedMoves,
                                             int moveCount, int iteration,
                                             int quiescenceDepth,
                                             bool hasPrevScore, int prevScore,
                                             int initialDelta,
                                             SearchState &state,
                                             FastMove *swapToFrontMove = nullptr,
                                             qint64 *rootMoveNodes = nullptr) {
    int alpha = -SearchInfinity;
    int beta = SearchInfinity;
    int delta = initialDelta;
    if (iteration >= 4 && hasPrevScore && std::abs(prevScore) < MateThreshold) {
        alpha = std::max(-SearchInfinity, prevScore - delta);
        beta = std::min(SearchInfinity, prevScore + delta);
    }

    RootIterationResult res;
    FastMove retryFrontMove =
        (swapToFrontMove != nullptr) ? *swapToFrontMove : NoFastMove;
    while (true) {
        if (retryFrontMove != NoFastMove) {
            for (int i = 0; i < moveCount; ++i) {
                if (orderedMoves[i] == retryFrontMove) {
                    std::swap(orderedMoves[0], orderedMoves[i]);
                    break;
                }
            }
        }
        res = searchRootIteration(pos, orderedMoves, moveCount, iteration,
                                  quiescenceDepth, alpha, beta, state,
                                  rootMoveNodes);
        if (res.aborted) {
            return res;
        }
        if (res.score <= alpha && alpha > -SearchInfinity) {
            if (std::abs(res.score) >= MateThreshold) {
                alpha = -SearchInfinity;
                beta = SearchInfinity;
                continue;
            }
            beta = (alpha + beta) / 2;
            alpha = std::max(res.score - delta, -SearchInfinity);
            delta += delta / 2 + 1;
            if (delta >= 500) {
                alpha = -SearchInfinity;
                beta = SearchInfinity;
            }
            continue;
        }
        if (res.score >= beta && beta < SearchInfinity) {
            if (res.move != NoFastMove) {
                retryFrontMove = res.move;
            }
            if (std::abs(res.score) >= MateThreshold) {
                alpha = -SearchInfinity;
                beta = SearchInfinity;
                continue;
            }
            beta = std::min(res.score + delta, SearchInfinity);
            delta += delta / 2 + 1;
            if (delta >= 500) {
                alpha = -SearchInfinity;
                beta = SearchInfinity;
            }
            continue;
        }
        return res;
    }
}

constexpr int MaxPvPlies = 16;

std::vector<Rules::Move> extractPrincipalVariation(const FastBoard &rootBoard,
                                                   FastMove firstMove,
                                                   TtBucket *table,
                                                   quint64 tableMask,
                                                   quint64 ttKeySalt = 0) {
    std::vector<Rules::Move> line;
    if (firstMove == NoFastMove) {
        return line;
    }
    line.push_back(toRulesMove(firstMove));
    if (table == nullptr) {
        return line;
    }

    FastBoard position = rootBoard;
    FastUndo undo;
    if (!position.makeMove(firstMove, undo)) {
        return line;
    }

    SearchState state;
    state.table = table;
    state.tableMask = tableMask;
    state.ttKeySalt = ttKeySalt;
    for (int ply = 1; ply < MaxPvPlies; ++ply) {
        FastMove move = NoFastMove;
        bool hasMove = false;
        int value = 0;
        int staticEval = TtNoEval;
        bool ttPv = false;
        int hitFlag = TtEmpty;
        int hitValue = 0;
        probeTable(state, ttKeyForState(state, position.hash), ply, 0,
                   -SearchInfinity, SearchInfinity, position.halfmoveClock,
                   move, hasMove, value, staticEval, ttPv, hitFlag, hitValue);
        if (!hasMove) {
            break;
        }
        if (!position.isPseudoLegalMove(move) ||
            !position.isLegalMove(move, position.computeCheckState())) {
            break;
        }
        position.makeMoveUnchecked(move, undo, false);
        line.push_back(toRulesMove(move));
    }
    return line;
}

std::vector<Rules::Move> extractPvFromState(const SearchState &state,
                                            FastMove firstMove,
                                            const FastBoard &rootBoard,
                                            TtBucket *table,
                                            quint64 tableMask) {
    if (firstMove != NoFastMove && state.pvLength[0] > 0 &&
        state.pvTable[0][0] == firstMove) {
        std::vector<Rules::Move> line;
        line.reserve(static_cast<std::size_t>(state.pvLength[0]));
        for (int i = 0; i < state.pvLength[0]; ++i) {
            const FastMove m = state.pvTable[0][i];
            if (m == NoFastMove) {
                break;
            }
            line.push_back(toRulesMove(m));
        }
        if (!line.empty()) {
            return line;
        }
    }
    return extractPrincipalVariation(rootBoard, firstMove, table, tableMask,
                                     state.ttKeySalt);
}

std::vector<quint64> collectPreRootRepetitionKeys(const Rules &rules) {
    std::vector<quint64> keys;
    const auto &hist = rules.repetitionHistory();
    if (hist.size() <= 1 || rules.halfmoveClock() <= 0) {
        return keys;
    }
    const int avail = static_cast<int>(hist.size()) - 1;
    const int count = std::min({avail, rules.halfmoveClock(), MaxGameRepHistory});
    keys.reserve(static_cast<std::size_t>(count));
    for (int i = avail - count; i < avail; ++i) {
        keys.push_back(hist[static_cast<std::size_t>(i)]);
    }
    return keys;
}

int legacyMoveOrderingScore(const FastBoard &pos, FastMove move,
                            FastMove tableMove, FastMove killer0,
                            FastMove killer1) {
    if (tableMove != NoFastMove && move == tableMove) {
        return 2'000'000;
    }
    const int from = moveFrom(move);
    const int to = moveTo(move);
    const uint8_t fromByte = pos.board[from];
    const uint8_t toByte = pos.board[to];
    const FastPiece fromPt = pieceByteType(fromByte);
    const FastPiece toPt = pieceByteType(toByte);
    const FastPiece promo = movePromo(move);
    const bool isEp = toByte == 0 && fromPt == Pawn && (from & 7) != (to & 7);
    const bool isCapture = toByte != 0 || isEp;

    if (isCapture) {
        const int targetVal =
            toByte != 0 ? orderingPieceValue(toPt) : orderingPieceValue(Pawn);
        const int fromVal = fromByte != 0 ? orderingPieceValue(fromPt) : 0;
        const int promoBonus = promo != NoPiece ? orderingPieceValue(promo) : 0;
        if (targetVal >= fromVal) {
            return 1'000'000 + 10 * targetVal - fromVal + promoBonus;
        }
        const int see = seeValueFast(pos, move);
        if (see >= 0) {
            return 1'000'000 + 10 * targetVal - fromVal + promoBonus;
        }
        return -100'000 + see;
    }
    if (promo != NoPiece) {
        return 900'000 + orderingPieceValue(promo);
    }
    if (move == killer0) {
        return 800'000;
    }
    if (move == killer1) {
        return 799'000;
    }
    return 0;
}

} // namespace

namespace HeuristicSearch {

int seeValue(const Rules &rules, const Rules::Move &move) {
    return seeValueFast(FastBoard::fromRules(rules), toFastMove(move));
}

int moveOrderingScore(const Rules &rules, const Rules::Move &move,
                      const Rules::Move &tableMove,
                      const Rules::Move &killer0,
                      const Rules::Move &killer1) {
    const FastBoard pos = FastBoard::fromRules(rules);
    return legacyMoveOrderingScore(pos, toFastMove(move),
                                   toFastMove(tableMove), toFastMove(killer0),
                                   toFastMove(killer1));
}

void storeTransposition(quint64 key, int depth, int score, int flag,
                        const Rules::Move &move) {
    TranspositionTable &table = TranspositionTable::instance();
    table.ensureForDepth(4);
    SearchState state;
    state.table = table.buckets();
    state.tableMask = table.bucketMask();
    state.ttGen = table.generation();
    storeTable(state, key, depth, score, TtNoEval, flag, false,
               toFastMove(move));
}

void storeTranspositionAtGeneration(quint64 key, int depth, int score, int flag,
                                    const Rules::Move &move, uint8_t generation,
                                    int staticEval) {
    TranspositionTable &table = TranspositionTable::instance();
    table.ensureForDepth(4);
    SearchState state;
    state.table = table.buckets();
    state.tableMask = table.bucketMask();
    state.ttGen = generation;
    storeTable(state, key, depth, score, staticEval, flag, false,
               toFastMove(move));
}

bool probeTranspositionEntry(quint64 key, TranspositionEntry &outEntry) {
    TranspositionTable &table = TranspositionTable::instance();
    if (table.buckets() == nullptr) {
        return false;
    }
    const TtBucket &bucket = table.buckets()[key & table.bucketMask()];
    const uint16_t tag = ttKeyTag(key);
    for (int i = 0; i < TtBucketWays; ++i) {
        const uint64_t data = bucket.data[i].load(std::memory_order_relaxed);
        const int flag = unpackFlag(data);
        if (flag == TtEmpty) {
            return false;
        }
        const uint16_t storedKey =
            bucket.key16[i].load(std::memory_order_relaxed);
        if (static_cast<uint16_t>(storedKey ^ ttDataFold16(data)) != tag) {
            continue;
        }
        outEntry.depth = unpackDepth(data);
        outEntry.score = unpackScore(data);
        outEntry.staticEval = unpackStaticEval(data);
        outEntry.flag = flag;
        outEntry.generation = unpackGeneration(data);
        const FastMove move = unpackMove(data);
        outEntry.move = move != NoFastMove ? toRulesMove(move) : Rules::Move{};
        return true;
    }
    return false;
}

uint8_t transpositionGeneration() {
    return TranspositionTable::instance().generation();
}

void setTranspositionGeneration(uint8_t generation) {
    TranspositionTable::instance().setGeneration(generation);
}

void advanceTranspositionGeneration() {
    TranspositionTable::instance().newSearch();
}

quint64 ttKeyForPosition(const Rules &rules, bool useNnue) {
    return ttKeyForMode(FastBoard::fromRules(rules).hash, useNnue);
}

void storeTornTransposition(quint64 key, int depth, int score, int flag,
                            const Rules::Move &move, int otherDepth,
                            int otherScore, int otherFlag,
                            const Rules::Move &otherMove) {
    TranspositionTable &table = TranspositionTable::instance();
    table.ensureForDepth(4);
    const uint64_t keyData =
        packEntry(score, TtNoEval, depth, flag, false, table.generation(),
                  toFastMove(move));
    const uint64_t otherData =
        packEntry(otherScore, TtNoEval, otherDepth, otherFlag, false,
                  table.generation(), toFastMove(otherMove));
    TtBucket &bucket = table.buckets()[key & table.bucketMask()];
    bucket.key16[0].store(
        static_cast<uint16_t>(ttKeyTag(key) ^ ttDataFold16(keyData)),
        std::memory_order_relaxed);
    bucket.data[0].store(otherData, std::memory_order_relaxed);
}

bool probeTranspositionMove(quint64 key, Rules::Move &outMove) {
    TranspositionTable &table = TranspositionTable::instance();
    if (table.buckets() == nullptr) {
        return false;
    }
    SearchState state;
    state.table = table.buckets();
    state.tableMask = table.bucketMask();
    bool hasBestMove = false;
    int value = 0;
    int staticEval = TtNoEval;
    bool ttPv = false;
    int hitFlag = TtEmpty;
    int hitValue = 0;
    FastMove bestMove = NoFastMove;
    probeTable(state, key, 0, 0, -SearchInfinity, SearchInfinity, 0, bestMove,
               hasBestMove, value, staticEval, ttPv, hitFlag, hitValue);
    if (hasBestMove) {
        outMove = toRulesMove(bestMove);
        return true;
    }
    return false;
}

void clearCaches() {
    g_cacheClearEpoch.fetch_add(1, std::memory_order_relaxed);
    TranspositionTable::instance().clear();
    clearPawnCache();
}

void resetNullMoveStats(bool enabled) {
    g_nmpTotalAttempts.store(0, std::memory_order_relaxed);
    g_nmpNestedAttempts.store(0, std::memory_order_relaxed);
    g_nmpConsecutiveAttempts.store(0, std::memory_order_relaxed);
    g_collectNullMoveStats.store(enabled, std::memory_order_release);
}

NullMoveStats nullMoveStats() {
    return {g_nmpTotalAttempts.load(std::memory_order_relaxed),
            g_nmpNestedAttempts.load(std::memory_order_relaxed),
            g_nmpConsecutiveAttempts.load(std::memory_order_relaxed)};
}

} // namespace HeuristicSearch

void HeuristicEval::clearSearchCache() {
    HeuristicSearch::clearCaches();
}

void HeuristicEval::setTranspositionTableMegabytes(int megabytes) {
    TranspositionTable::instance().resizeMegabytes(megabytes);
}

int HeuristicEval::transpositionTableMegabytes() {
    return g_ttMegabytes.load(std::memory_order_relaxed);
}

void HeuristicEval::setSearchThreads(int threads) {
    searchThreadOverride.store(threads > 0 ? std::min(threads, MaxSearchThreads) : 0,
                               std::memory_order_relaxed);
}

int HeuristicEval::searchThreads() {
    return rootWorkerLimit();
}

HeuristicEval::SearchResult HeuristicEval::search(const Rules &rules, int depth,
                                                  int quiescenceDepth) {
    return search(rules, depth, quiescenceDepth, SearchLimits{});
}

HeuristicEval::SearchResult HeuristicEval::search(const Rules &rules, int depth,
                                                  int quiescenceDepth,
                                                  const SearchLimits &limits) {
    SearchResult result;
    const auto searchStart = std::chrono::steady_clock::now();

    const EvalParams paramsSnap = snapshotEvalParams();
    const ScopedEvalParamsSnapshot paramsGuard(paramsSnap);

    FastBoard rootBoard = FastBoard::fromRules(rules);
    const FastColor side = static_cast<FastColor>(rootBoard.sideToMove);
    depth = std::clamp(depth, 0, MaxSearchPly);
    quiescenceDepth = std::clamp(quiescenceDepth, 0, MaxSearchPly);

    if (rules.isInsufficientMaterial() || rules.isFiftyMoveRule() ||
        rules.isThreefoldRepetition()) {
        const CheckState rootCs = rootBoard.computeCheckState();
        if (rootCs.checkers != 0 && !rootBoard.hasAnyLegalMove()) {
            result.centipawns = side == White ? -MateScore : MateScore;
            result.mateIn = 0;
        }
        return result;
    }

    const std::shared_ptr<const Nnue::Network> activeNnue =
        limits.useNnue ? Nnue::activeNetwork()
                       : std::shared_ptr<const Nnue::Network>{};
    const quint64 rootTtKeySalt =
        (activeNnue != nullptr) ? 0 : ClassicalTtKeySalt;

    const uint64_t clearEpoch =
        g_cacheClearEpoch.load(std::memory_order_relaxed);

    TtBucket *table = nullptr;
    quint64 tableMask = 0;
    uint8_t ttGen = 0;
    TranspositionTable::ScopedSearch ttGuard;
    if (depth >= 2) {
        ttGuard.acquire(TranspositionTable::instance(), depth, table,
                        tableMask, ttGen, limits.preserveGeneration);
    }

    FastMove rootTtMove = NoFastMove;
    if (table != nullptr) {
        SearchState probeState;
        probeState.table = table;
        probeState.tableMask = tableMask;
        probeState.ttKeySalt = rootTtKeySalt;
        bool hasMove = false;
        int dummyVal = 0;
        int dummyEval = TtNoEval;
        bool dummyPv = false;
        int dummyFlag = TtEmpty;
        int dummyHitVal = 0;
        probeTable(probeState, ttKeyForState(probeState, rootBoard.hash), 0, 0,
                   -SearchInfinity, SearchInfinity, rootBoard.halfmoveClock,
                   rootTtMove, hasMove, dummyVal, dummyEval, dummyPv,
                   dummyFlag, dummyHitVal);
        if (!hasMove) {
            rootTtMove = NoFastMove;
        }
    }

    const WorkerMemory &mem = threadWorkerMemory();
    const bool useHistories = (mem.seenEpoch == clearEpoch);
    auto scoreRootMove = [&](FastMove move) -> int {
        if (rootTtMove != NoFastMove && move == rootTtMove) {
            return 2'000'000;
        }
        const int from = moveFrom(move);
        const int to = moveTo(move);
        const uint8_t fromByte = rootBoard.board[from];
        const uint8_t toByte = rootBoard.board[to];
        const FastPiece fromPt = pieceByteType(fromByte);
        const FastPiece toPt = pieceByteType(toByte);
        const FastPiece promo = movePromo(move);
        const bool isEp =
            toByte == 0 && fromPt == Pawn && to == rootBoard.epSquare;
        const bool isCapture = toByte != 0 || isEp;
        if (isCapture) {
            const FastPiece capPt = isEp ? Pawn : toPt;
            const int targetVal = orderingPieceValue(capPt);
            const int fromVal = orderingPieceValue(fromPt);
            const int promoBonus =
                promo != NoPiece ? orderingPieceValue(promo) : 0;
            const int capHist =
                useHistories ? mem.captureHistory[fromByte & 15][to][capPt] : 0;
            if (targetVal >= fromVal || seeGe(rootBoard, move, 0)) {
                return 1'000'000 + 16 * targetVal - fromVal + promoBonus +
                       capHist / 16;
            }
            return -200'000 + targetVal - fromVal + capHist / 16;
        }
        if (promo != NoPiece) {
            const int promoBonus = orderingPieceValue(promo);
            return promo == Queen ? (900'000 + promoBonus)
                                  : (-250'000 + promoBonus);
        }
        return useHistories ? mem.mainHistory[side][from][to] : 0;
    };

    const CheckState rootCs = rootBoard.computeCheckState();
    FastMove pseudoMoves[MaxMoves];
    const int pseudoCount = rootCs.checkers != 0
                                ? rootBoard.generateEvasions(pseudoMoves, rootCs)
                                : rootBoard.generatePseudoLegalMoves(pseudoMoves);
    FastMove legalMoves[MaxMoves];
    int moveScores[MaxMoves];
    int moveCount = 0;
    for (int i = 0; i < pseudoCount; ++i) {
        if (rootBoard.isLegalMove(pseudoMoves[i], rootCs)) {
            legalMoves[moveCount] = pseudoMoves[i];
            moveScores[moveCount] = scoreRootMove(pseudoMoves[i]);
            ++moveCount;
        }
    }

    if (moveCount == 0) {
        if (rootCs.checkers != 0) {
            result.centipawns = side == White ? -MateScore : MateScore;
            result.mateIn = 0;
        }
        return result;
    }

    for (int i = 0; i < moveCount; ++i) {
        int bestIdx = i;
        for (int j = i + 1; j < moveCount; ++j) {
            if (moveScores[j] > moveScores[bestIdx]) {
                bestIdx = j;
            }
        }
        std::swap(legalMoves[i], legalMoves[bestIdx]);
        std::swap(moveScores[i], moveScores[bestIdx]);
    }

    const std::vector<quint64> preRootKeys = collectPreRootRepetitionKeys(rules);

    std::atomic<bool> limitReached{false};
    SearchControl controlStorage;
    SearchControl *control = nullptr;
    if (limits.maxNodes > 0 || limits.maxMilliseconds > 0 ||
        limits.shouldStop || limits.ponderHitTimeNs != nullptr) {
        controlStorage.limits = &limits;
        controlStorage.limitReached = &limitReached;
        if (limits.maxMilliseconds > 0) {
            controlStorage.hasDeadline = true;
            controlStorage.deadline =
                searchStart + std::chrono::milliseconds(limits.maxMilliseconds);
        }
        control = &controlStorage;
    }

    // Depth-0 (quiescence-only) fast path.
    if (depth == 0) {
        SearchState state;
        initSearchState(state, rootBoard, preRootKeys, 0, table, tableMask,
                        ttGen, control, activeNnue.get(), clearEpoch);
        const int best =
            quiescence(rootBoard, quiescenceDepth, -SearchInfinity,
                       SearchInfinity, 0, true, rootCs.checkers, state);
        result.nodes = state.nodes;
        result.aborted = state.stopped;
        if (state.stopped) {
            return result;
        }
        result.centipawns =
            std::clamp(signFor(side) * best, -MaxEvalScore, MaxEvalScore);
        return result;
    }

    const int effectiveMultiPv = std::clamp(limits.multiPv, 1, std::min(8, moveCount));
    const int threadBudget =
        limits.maxThreads > 0 ? std::min(limits.maxThreads, MaxSearchThreads)
                              : rootWorkerLimit();
    const int workers =
        (limits.singleThreaded || depth < 4)
            ? 1
            : std::min(threadBudget, MaxSearchThreads);

    // Launch Lazy SMP helper threads if running multi-threaded.
    alignas(64) std::atomic<bool> smpStop{false};
    alignas(64) std::atomic<qint64> helperNodes{0};
    SearchControl smpControl;
    SearchControl *helperControl = control;
    if (workers > 1) {
        smpControl.limits = limits.shouldStop || limits.maxNodes > 0 ||
                                    limits.maxMilliseconds > 0 ||
                                    limits.ponderHitTimeNs != nullptr
                                ? &limits
                                : nullptr;
        smpControl.limitReached = &smpStop;
        smpControl.multiThreaded = true;
        smpControl.hasDeadline = control != nullptr && control->hasDeadline;
        if (control != nullptr) {
            smpControl.deadline = control->deadline;
        }
        helperControl = &smpControl;
    }

    // The main search mutates the board and move ordering it searches on, so
    // every worker starts from immutable snapshots of both.
    const FastBoard rootSnapshot = rootBoard;
    FastMove rootMovesSnapshot[MaxMoves];
    std::memcpy(rootMovesSnapshot, legalMoves,
                sizeof(FastMove) * static_cast<std::size_t>(moveCount));

    auto reportIteration = [&](int iter, int seldepth, int pvIndex, int stmScore,
                               const std::vector<Rules::Move> &pv,
                               qint64 totalNodes) {
        if (!limits.onIteration) {
            return;
        }
        IterationInfo info;
        info.depth = iter;
        info.seldepth = std::max(iter, seldepth);
        info.multiPv = pvIndex;
        if (stmScore >= MateThreshold) {
            const int pliesToMate = MateScore - stmScore;
            info.mateIn = (pliesToMate + 1) / 2;
            info.centipawns = MateScore;
        } else if (stmScore <= -MateThreshold) {
            const int pliesToMate = MateScore + stmScore;
            info.mateIn = -((pliesToMate + 1) / 2);
            info.centipawns = -MateScore;
        } else {
            info.centipawns = std::clamp(stmScore, -MaxEvalScore, MaxEvalScore);
        }
        info.nodes = totalNodes;
        info.elapsedMilliseconds = static_cast<qint64>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - searchStart)
                .count());
        info.hashfull = computeHashfull(table, tableMask, ttGen);
        info.principalVariation = pv;
        limits.onIteration(info);
    };

    std::vector<Rules::Move> finalPv;

    struct WorkerVote {
        FastMove move = NoFastMove;
        int score = -SearchInfinity;
        int completedDepth = 0;
        std::vector<Rules::Move> pv;
    };
    std::array<WorkerVote, MaxSearchThreads> workerVotes{};
    std::array<std::atomic<int>, MaxSearchPly + 2> depthSearching{};

    struct DepthCountGuard {
        std::atomic<int> &counter;
        explicit DepthCountGuard(std::atomic<int> &c) : counter(c) {
            counter.fetch_add(1, std::memory_order_relaxed);
        }
        ~DepthCountGuard() {
            counter.fetch_sub(1, std::memory_order_relaxed);
        }
    };

    auto runMainSearch = [&](bool withHelpers) -> std::pair<int, FastMove> {
        FastBoard mainBoard = rootSnapshot;
        FastMove mainMoves[MaxMoves];
        std::memcpy(mainMoves, rootMovesSnapshot,
                    sizeof(FastMove) * static_cast<std::size_t>(moveCount));
        SearchState mainState;
        initSearchState(mainState, mainBoard, preRootKeys, depth, table,
                        tableMask, ttGen,
                        withHelpers ? &smpControl : control,
                        activeNnue.get(), clearEpoch);

        std::unique_ptr<std::array<qint64, 4096>> rootMoveNodes;
        if ((limits.softMilliseconds > 0 ||
             (limits.ponderHitTimeNs != nullptr &&
              limits.ponderSoftMilliseconds > 0)) &&
            effectiveMultiPv <= 1) {
            rootMoveNodes = std::make_unique<std::array<qint64, 4096>>();
            rootMoveNodes->fill(0);
        }
        qint64 *rootNodesPtr =
            rootMoveNodes != nullptr ? rootMoveNodes->data() : nullptr;

        int best = 0;
        FastMove bestMove = NoFastMove;
        bool completedAny = false;
        int stableCount = 0;
        int prevBestScore = 0;
        FastMove prevBestMove = NoFastMove;
        std::array<int, 8> prevMultiPvScores{};
        std::array<bool, 8> hasPrevMultiPvScore{};
        constexpr int InitialAspirationDelta = 40;

        for (int iteration = 1; iteration <= depth; ++iteration) {
            DepthCountGuard depthGuard(
                depthSearching[static_cast<std::size_t>(iteration)]);
            if (effectiveMultiPv <= 1) {
                const RootIterationResult rootRes = searchRootWithAspiration(
                    mainBoard, mainMoves, moveCount, iteration,
                    quiescenceDepth, completedAny, best, InitialAspirationDelta,
                    mainState, &bestMove, rootNodesPtr);
                if (rootRes.aborted) {
                    result.aborted = true;
                    break;
                }

                const int scoreDrop =
                    completedAny ? (prevBestScore - rootRes.score) : 0;
                best = rootRes.score;
                bestMove = rootRes.move;
                completedAny = true;
                result.depth = iteration;
                finalPv = extractPvFromState(mainState, bestMove, rootSnapshot,
                                             table, tableMask);
                workerVotes[0] = {bestMove, best, iteration, finalPv};

                if (table != nullptr) {
                    storeTable(mainState,
                               ttKeyForState(mainState, rootSnapshot.hash),
                               iteration, valueToTable(best, 0), TtNoEval,
                               TtExact, true, bestMove);
                }

                if (limits.onIteration) {
                    const qint64 totalNodes =
                        static_cast<qint64>(mainState.nodes) +
                        helperNodes.load(std::memory_order_relaxed);
                    reportIteration(iteration, mainState.seldepth, 1, best,
                                    finalPv, totalNodes);
                }

                if (bestMove == prevBestMove) {
                    ++stableCount;
                } else {
                    stableCount = 0;
                }

                auto effectiveTimeBudget = [&]() -> std::tuple<int, int, double> {
                    int softMs = limits.softMilliseconds;
                    int maxMs = limits.maxMilliseconds;
                    double elapsedMs =
                        std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - searchStart)
                            .count();
                    if (limits.ponderHitTimeNs != nullptr &&
                        limits.ponderSoftMilliseconds > 0) {
                        const qint64 hitNs =
                            limits.ponderHitTimeNs->load(std::memory_order_relaxed);
                        if (hitNs > 0) {
                            const qint64 nowNs =
                                std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count();
                            softMs = limits.ponderSoftMilliseconds;
                            maxMs = limits.ponderMaxMilliseconds;
                            elapsedMs =
                                static_cast<double>(nowNs - hitNs) / 1'000'000.0;
                        }
                    }
                    return {softMs, maxMs, elapsedMs};
                };
                const auto [activeSoftMs, activeMaxMs, elapsedMs] =
                    effectiveTimeBudget();
                if (activeSoftMs > 0) {
                    if (moveCount == 1) {
                        break;
                    }
                    double factor = 1.0;
                    if (iteration >= 5 && mainState.nodes > 0 &&
                        rootMoveNodes != nullptr) {
                        const double bestFrac =
                            static_cast<double>(
                                (*rootMoveNodes)[bestMove & 0x0FFFu]) /
                            static_cast<double>(mainState.nodes);
                        const double nodeTmFactor =
                            0.55 + 1.50 * (1.0 - std::clamp(bestFrac, 0.0, 1.0));
                        factor *= nodeTmFactor;
                    }
                    if (iteration >= 5 && stableCount >= 4 &&
                        std::abs(scoreDrop) < 15) {
                        factor *= 0.75;
                    } else if (iteration >= 4 && bestMove != prevBestMove) {
                        factor *= 1.30;
                    }
                    if (scoreDrop >= 70) {
                        factor = std::max(factor, 1.65);
                    } else if (scoreDrop >= 30) {
                        factor = std::max(factor, 1.30);
                    }
                    factor = std::clamp(factor, 0.45, 2.20);
                    const double softBound =
                        activeMaxMs > 0
                            ? std::min<double>(activeMaxMs,
                                               activeSoftMs * factor)
                            : (activeSoftMs * factor);
                    if (elapsedMs >= softBound) {
                        break;
                    }
                }

                prevBestScore = best;
                prevBestMove = bestMove;
            } else {
                struct PvCandidate {
                    FastMove move = NoFastMove;
                    int score = -SearchInfinity;
                    std::vector<Rules::Move> pv;
                };
                std::array<PvCandidate, 8> candidates{};
                bool iterAborted = false;

                for (int pvIdx = 0; pvIdx < effectiveMultiPv; ++pvIdx) {
                    const std::size_t idx = static_cast<std::size_t>(pvIdx);
                    const RootIterationResult pvRes = searchRootWithAspiration(
                        mainBoard, mainMoves + pvIdx, moveCount - pvIdx,
                        iteration, quiescenceDepth, hasPrevMultiPvScore[idx],
                        prevMultiPvScores[idx], InitialAspirationDelta,
                        mainState);
                    if (pvRes.aborted) {
                        result.aborted = true;
                        iterAborted = true;
                        break;
                    }
                    if (pvRes.move != NoFastMove) {
                        for (int i = pvIdx; i < moveCount; ++i) {
                            if (mainMoves[i] == pvRes.move) {
                                std::swap(mainMoves[pvIdx], mainMoves[i]);
                                break;
                            }
                        }
                    }
                    candidates[idx] = {
                        pvRes.move,
                        pvRes.score,
                        extractPvFromState(mainState, pvRes.move, rootSnapshot,
                                           table, tableMask)};
                }

                if (iterAborted) {
                    break;
                }

                std::stable_sort(
                    candidates.begin(), candidates.begin() + effectiveMultiPv,
                    [](const PvCandidate &a, const PvCandidate &b) {
                        return a.score > b.score;
                    });
                for (int pvIdx = 0; pvIdx < effectiveMultiPv; ++pvIdx) {
                    const std::size_t idx = static_cast<std::size_t>(pvIdx);
                    mainMoves[pvIdx] = candidates[idx].move;
                    prevMultiPvScores[idx] = candidates[idx].score;
                    hasPrevMultiPvScore[idx] = true;
                }

                const int scoreDrop =
                    completedAny ? (prevBestScore - candidates[0].score) : 0;
                best = candidates[0].score;
                bestMove = candidates[0].move;
                finalPv = candidates[0].pv;
                completedAny = true;
                result.depth = iteration;

                if (table != nullptr && bestMove != NoFastMove) {
                    storeTable(mainState,
                               ttKeyForState(mainState, rootSnapshot.hash),
                               iteration, valueToTable(best, 0), TtNoEval,
                               TtExact, true, bestMove);
                }

                if (limits.onIteration) {
                    const qint64 totalNodes =
                        static_cast<qint64>(mainState.nodes) +
                        helperNodes.load(std::memory_order_relaxed);
                    for (int pvIdx = 0; pvIdx < effectiveMultiPv; ++pvIdx) {
                        const auto &cand =
                            candidates[static_cast<std::size_t>(pvIdx)];
                        reportIteration(iteration, mainState.seldepth,
                                        pvIdx + 1, cand.score, cand.pv,
                                        totalNodes);
                    }
                }

                if (bestMove == prevBestMove) {
                    ++stableCount;
                } else {
                    stableCount = 0;
                }

                int activeSoftMs = limits.softMilliseconds;
                int activeMaxMs = limits.maxMilliseconds;
                double elapsedMs =
                    std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - searchStart)
                        .count();
                if (limits.ponderHitTimeNs != nullptr &&
                    limits.ponderSoftMilliseconds > 0) {
                    const qint64 hitNs =
                        limits.ponderHitTimeNs->load(std::memory_order_relaxed);
                    if (hitNs > 0) {
                        const qint64 nowNs =
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
                        activeSoftMs = limits.ponderSoftMilliseconds;
                        activeMaxMs = limits.ponderMaxMilliseconds;
                        elapsedMs =
                            static_cast<double>(nowNs - hitNs) / 1'000'000.0;
                    }
                }
                if (activeSoftMs > 0) {
                    const double softBound =
                        activeMaxMs > 0
                            ? std::min<double>(activeMaxMs, activeSoftMs)
                            : static_cast<double>(activeSoftMs);
                    if (elapsedMs >= softBound) {
                        break;
                    }
                }

                prevBestScore = best;
                prevBestMove = bestMove;
                (void)scoreDrop;
            }
        }

        result.nodes += mainState.nodes;
        if (withHelpers) {
            smpStop.store(true, std::memory_order_relaxed);
        }
        return {completedAny ? best : 0, completedAny ? bestMove : NoFastMove};
    };

    int finalBest = 0;
    FastMove finalMove = NoFastMove;

    static constexpr int SkipSize[16] = {
        1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4};
    static constexpr int SkipPhase[16] = {
        0, 1, 0, 1, 2, 3, 0, 1, 2, 3, 4, 5, 0, 1, 2, 3};

    bool ranInPool = false;
    if (workers > 1) {
        ranInPool = SearchPool::instance().tryRun(workers, [&](int workerId) {
            if (workerId == 0) {
                const auto [b, m] = runMainSearch(true);
                finalBest = b;
                finalMove = m;
                return;
            }

            const ScopedEvalParamsSnapshot helperParamsGuard(paramsSnap);
            FastBoard helperBoard = rootSnapshot;
            FastMove helperMoves[MaxMoves];
            std::memcpy(helperMoves, rootMovesSnapshot,
                        sizeof(FastMove) * static_cast<std::size_t>(moveCount));
            if (effectiveMultiPv <= 1 && moveCount > 2) {
                if ((workerId & 1) == 0) {
                    const int tailEnd = std::min(moveCount, 6);
                    const int shift =
                        1 + ((workerId / 2) % std::max(1, tailEnd - 1));
                    std::rotate(helperMoves + 1, helperMoves + shift,
                                helperMoves + tailEnd);
                } else {
                    const int alt =
                        1 + ((workerId / 2) % std::min(moveCount - 1, 2));
                    std::swap(helperMoves[0], helperMoves[alt]);
                }
            } else if (effectiveMultiPv > 1 && moveCount > effectiveMultiPv + 1) {
                const int tailStart = effectiveMultiPv;
                const int tailEnd = std::min(moveCount, tailStart + 4);
                const int shift =
                    tailStart + (workerId % std::max(1, tailEnd - tailStart));
                std::rotate(helperMoves + tailStart, helperMoves + shift,
                            helperMoves + tailEnd);
            }

            SearchState hState;
            initSearchState(hState, helperBoard, preRootKeys, depth, table,
                            tableMask, ttGen, helperControl, activeNnue.get(),
                            clearEpoch);

            int hBest = 0;
            std::array<int, 8> hPrevMultiPvScores{};
            std::array<bool, 8> hHasPrevMultiPvScore{};
            qint64 prevReportedNodes = 0;
            const int startIter = 1 + (workerId & 1);
            const int initDelta = 30 + 10 * (workerId & 3);
            const int skipIdx = (workerId - 1) & 15;
            const int maxThreadsPerDepth = std::max(1, workers / 2);

            for (int iter = startIter; iter <= depth; ++iter) {
                if (smpStop.load(std::memory_order_relaxed)) {
                    break;
                }
                if (iter > 1 && iter < depth) {
                    const int activeAtIter =
                        depthSearching[static_cast<std::size_t>(iter)].load(
                            std::memory_order_relaxed);
                    const bool scheduleSkip =
                        ((iter + SkipPhase[skipIdx]) / SkipSize[skipIdx]) % 2 == 1;
                    if (activeAtIter >= maxThreadsPerDepth && scheduleSkip) {
                        continue;
                    }
                }
                DepthCountGuard depthGuard(
                    depthSearching[static_cast<std::size_t>(iter)]);

                if (effectiveMultiPv <= 1) {
                    const RootIterationResult res = searchRootWithAspiration(
                        helperBoard, helperMoves, moveCount, iter,
                        quiescenceDepth, iter > startIter, hBest, initDelta,
                        hState);
                    if (res.aborted) {
                        break;
                    }
                    hBest = res.score;
                    if (res.move != NoFastMove) {
                        for (int i = 0; i < moveCount; ++i) {
                            if (helperMoves[i] == res.move) {
                                std::swap(helperMoves[0], helperMoves[i]);
                                break;
                            }
                        }
                        workerVotes[static_cast<std::size_t>(workerId)] = {
                            res.move,
                            res.score,
                            iter,
                            extractPvFromState(hState, res.move, rootSnapshot,
                                               table, tableMask)};
                    }
                } else {
                    struct HelperPvCandidate {
                        FastMove move = NoFastMove;
                        int score = -SearchInfinity;
                    };
                    std::array<HelperPvCandidate, 8> hCandidates{};
                    bool iterAborted = false;
                    for (int pvIdx = 0; pvIdx < effectiveMultiPv; ++pvIdx) {
                        if (smpStop.load(std::memory_order_relaxed)) {
                            iterAborted = true;
                            break;
                        }
                        const std::size_t idx = static_cast<std::size_t>(pvIdx);
                        const RootIterationResult res = searchRootWithAspiration(
                            helperBoard, helperMoves + pvIdx, moveCount - pvIdx,
                            iter, quiescenceDepth, hHasPrevMultiPvScore[idx],
                            hPrevMultiPvScores[idx], initDelta, hState);
                        if (res.aborted) {
                            iterAborted = true;
                            break;
                        }
                        if (res.move != NoFastMove) {
                            for (int i = pvIdx; i < moveCount; ++i) {
                                if (helperMoves[i] == res.move) {
                                    std::swap(helperMoves[pvIdx], helperMoves[i]);
                                    break;
                                }
                            }
                        }
                        hCandidates[idx] = {res.move, res.score};
                    }
                    if (iterAborted) {
                        break;
                    }
                    std::stable_sort(
                        hCandidates.begin(),
                        hCandidates.begin() + effectiveMultiPv,
                        [](const HelperPvCandidate &a,
                           const HelperPvCandidate &b) {
                            return a.score > b.score;
                        });
                    for (int pvIdx = 0; pvIdx < effectiveMultiPv; ++pvIdx) {
                        const std::size_t idx = static_cast<std::size_t>(pvIdx);
                        helperMoves[pvIdx] = hCandidates[idx].move;
                        hPrevMultiPvScores[idx] = hCandidates[idx].score;
                        hHasPrevMultiPvScore[idx] = true;
                    }
                }

                const qint64 deltaNodes = hState.nodes - prevReportedNodes;
                if (deltaNodes > 0) {
                    helperNodes.fetch_add(deltaNodes, std::memory_order_relaxed);
                    prevReportedNodes = hState.nodes;
                }
            }
            const qint64 remainingNodes = hState.nodes - prevReportedNodes;
            if (remainingNodes > 0) {
                helperNodes.fetch_add(remainingNodes, std::memory_order_relaxed);
            }
        });
    }
    if (ranInPool) {
        result.nodes += helperNodes.load(std::memory_order_relaxed);
        if (effectiveMultiPv <= 1 && result.depth > 0 &&
            workerVotes[0].move != NoFastMove) {
            const WorkerVote *selected = &workerVotes[0];
            bool foundMateWin = false;
            const WorkerVote *bestMate = nullptr;
            int minCpScore = SearchInfinity;
            int nonMatedCount = 0;

            for (int w = 0; w < workers; ++w) {
                const auto &v = workerVotes[static_cast<std::size_t>(w)];
                if (v.completedDepth <= 0 || v.move == NoFastMove) {
                    continue;
                }
                if (v.score >= MateThreshold &&
                    v.completedDepth >= workerVotes[0].completedDepth - 1) {
                    if (bestMate == nullptr || v.score > bestMate->score ||
                        (v.score == bestMate->score &&
                         v.completedDepth > bestMate->completedDepth)) {
                        bestMate = &v;
                        foundMateWin = true;
                    }
                } else if (v.score > -MateThreshold) {
                    minCpScore = std::min(minCpScore, v.score);
                    ++nonMatedCount;
                }
            }

            if (foundMateWin && bestMate != nullptr) {
                selected = bestMate;
            } else if (nonMatedCount > 0) {
                if (workerVotes[0].score <= -MateThreshold) {
                    // Main thread saw a forced mate loss; only trust a deeper
                    // helper that refutes the mate.
                    const WorkerVote *escape = nullptr;
                    for (int w = 1; w < workers; ++w) {
                        const auto &v = workerVotes[static_cast<std::size_t>(w)];
                        if (v.completedDepth <= workerVotes[0].completedDepth ||
                            v.move == NoFastMove || v.score <= -MateThreshold) {
                            continue;
                        }
                        if (escape == nullptr ||
                            v.completedDepth > escape->completedDepth ||
                            (v.completedDepth == escape->completedDepth &&
                             v.score > escape->score)) {
                            escape = &v;
                        }
                    }
                    if (escape != nullptr) {
                        selected = escape;
                    }
                } else {
                    struct MoveVoteAccum {
                        FastMove move = NoFastMove;
                        double weight = 0.0;
                        const WorkerVote *best = nullptr;
                    };
                    std::array<MoveVoteAccum, MaxSearchThreads> accum{};
                    int accumCount = 0;
                    for (int w = 0; w < workers; ++w) {
                        const auto &v = workerVotes[static_cast<std::size_t>(w)];
                        if (v.completedDepth <= 0 || v.move == NoFastMove ||
                            v.score <= -MateThreshold) {
                            continue;
                        }
                        const double weight =
                            static_cast<double>(std::max(0, v.score - minCpScore) + 14) *
                            static_cast<double>(v.completedDepth);
                        int slot = -1;
                        for (int k = 0; k < accumCount; ++k) {
                            if (accum[static_cast<std::size_t>(k)].move == v.move) {
                                slot = k;
                                break;
                            }
                        }
                        if (slot < 0) {
                            slot = accumCount++;
                            accum[static_cast<std::size_t>(slot)] = {v.move, weight, &v};
                        } else {
                            auto &entry = accum[static_cast<std::size_t>(slot)];
                            entry.weight += weight;
                            if (v.completedDepth > entry.best->completedDepth ||
                                (v.completedDepth == entry.best->completedDepth &&
                                 v.score > entry.best->score)) {
                                entry.best = &v;
                            }
                        }
                    }
                    double bestWeight = -1.0;
                    for (int k = 0; k < accumCount; ++k) {
                        const auto &entry = accum[static_cast<std::size_t>(k)];
                        if (entry.weight > bestWeight ||
                            (entry.weight == bestWeight &&
                             entry.move == workerVotes[0].move)) {
                            bestWeight = entry.weight;
                            selected = entry.best;
                        }
                    }
                }
            }

            if (selected != nullptr && selected != &workerVotes[0]) {
                finalMove = selected->move;
                finalBest = selected->score;
                finalPv = selected->pv;
                result.depth = std::max(result.depth, selected->completedDepth);
            }
        }
    } else {
        const auto [b, m] = runMainSearch(false);
        finalBest = b;
        finalMove = m;
    }

    if (result.depth == 0) {
        return result;
    }

    if (finalBest >= MateThreshold) {
        const int pliesToMate = MateScore - finalBest;
        const int mateMoves = (pliesToMate + 1) / 2;
        result.mateIn = signFor(side) > 0 ? mateMoves : -mateMoves;
        result.centipawns = side == White ? MateScore : -MateScore;
    } else if (finalBest <= -MateThreshold) {
        const int pliesToMate = MateScore + finalBest;
        const int mateMoves = (pliesToMate + 1) / 2;
        result.mateIn = signFor(side) > 0 ? -mateMoves : mateMoves;
        result.centipawns = side == White ? -MateScore : MateScore;
    } else {
        const int whiteScore = signFor(side) * finalBest;
        result.centipawns = std::clamp(whiteScore, -MaxEvalScore, MaxEvalScore);
    }

    if (finalMove != NoFastMove) {
        result.bestMove = toRulesMove(finalMove);
        result.principalVariation =
            !finalPv.empty()
                ? std::move(finalPv)
                : extractPrincipalVariation(rootBoard, finalMove, table,
                                            tableMask, rootTtKeySalt);
    }
    return result;
}

std::vector<HeuristicEval::ScoredRootMove> HeuristicEval::scoreRootMoves(
    const Rules &rules, int depth, int quiescenceDepth) {
    return scoreRootMoves(rules, depth, quiescenceDepth, SearchLimits{});
}

std::vector<HeuristicEval::ScoredRootMove> HeuristicEval::scoreRootMoves(
    const Rules &rules, int depth, int quiescenceDepth,
    const SearchLimits &limits) {
    std::vector<ScoredRootMove> scored;

    const EvalParams paramsSnap = snapshotEvalParams();
    const ScopedEvalParamsSnapshot paramsGuard(paramsSnap);

    FastBoard rootBoard = FastBoard::fromRules(rules);
    const FastColor side = static_cast<FastColor>(rootBoard.sideToMove);
    depth = std::clamp(depth, 1, MaxSearchPly);
    quiescenceDepth = std::clamp(quiescenceDepth, 0, MaxSearchPly);

    const CheckState rootCs = rootBoard.computeCheckState();
    FastMove pseudoMoves[MaxMoves];
    const int pseudoCount = rootCs.checkers != 0
                                ? rootBoard.generateEvasions(pseudoMoves, rootCs)
                                : rootBoard.generatePseudoLegalMoves(pseudoMoves);

    const std::vector<quint64> preRootKeys = collectPreRootRepetitionKeys(rules);
    const std::shared_ptr<const Nnue::Network> activeNnue =
        limits.useNnue ? Nnue::activeNetwork()
                       : std::shared_ptr<const Nnue::Network>{};
    const uint64_t clearEpoch =
        g_cacheClearEpoch.load(std::memory_order_relaxed);

    TtBucket *table = nullptr;
    quint64 tableMask = 0;
    uint8_t ttGen = 0;
    TranspositionTable::ScopedSearch ttGuard;
    ttGuard.acquire(TranspositionTable::instance(), depth, table, tableMask,
                    ttGen);

    std::atomic<bool> limitReached{false};
    SearchControl controlStorage;
    SearchControl *control = nullptr;
    if (limits.maxNodes > 0 || limits.maxMilliseconds > 0 ||
        limits.shouldStop) {
        controlStorage.limits = &limits;
        controlStorage.limitReached = &limitReached;
        if (limits.maxMilliseconds > 0) {
            controlStorage.hasDeadline = true;
            controlStorage.deadline =
                std::chrono::steady_clock::now() +
                std::chrono::milliseconds(limits.maxMilliseconds);
        }
        control = &controlStorage;
    }

    SearchState state;
    initSearchState(state, rootBoard, preRootKeys, depth, table, tableMask,
                    ttGen, control, activeNnue.get(), clearEpoch);

    for (int i = 0; i < pseudoCount; ++i) {
        const FastMove move = pseudoMoves[i];
        if (!rootBoard.isLegalMove(move, rootCs)) {
            continue;
        }
        if (state.stopped) {
            break;
        }
        const int to = moveTo(move);
        const uint8_t movedByte = rootBoard.board[moveFrom(move)];
        FastUndo undo;
        rootBoard.makeMoveUnchecked(move, undo,
                                    /*updatePawnHash=*/true);
        pushLazyNnueMove(move, undo, side, 0, state);
        state.prevMovedByte[0] = movedByte;
        state.prevToSq[0] = static_cast<int8_t>(to);
        const Bitboard childCheckers = rootBoard.computeCheckers();

        const int score =
            -negamax(rootBoard, depth - 1, quiescenceDepth, -SearchInfinity,
                     SearchInfinity, 1, true, false, childCheckers, 0, state);
        rootBoard.unmakeMove(move, undo);

        if (state.stopped) {
            break;
        }
        scored.push_back({toRulesMove(move), score});
    }

    std::sort(scored.begin(), scored.end(),
              [](const ScoredRootMove &a, const ScoredRootMove &b) {
                  return a.centipawns > b.centipawns;
              });
    return scored;
}
