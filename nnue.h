//
// Clean-room C++20 reader and incremental evaluator for Stockfish 16
// HalfKAv2_hm NNUE networks (e.g. nn-5af11540bbfe.nnue, Version 0x7AF32F20).
//

#ifndef CHESSGUI_NNUE_H
#define CHESSGUI_NNUE_H

#include "fastboard.h"
#include "rules.h"

#include <QString>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <utility>
#if defined(__linux__)
#include <sys/mman.h>
#endif

namespace Nnue {

// Architecture constants matching Stockfish 16 HalfKAv2_hm (nn-5af11540bbfe).
inline constexpr std::uint32_t ExpectedVersion = 0x7AF32F20u;
inline constexpr std::uint32_t ExpectedFeatureHash = 0x7F2340B8u;
inline constexpr std::uint32_t ExpectedStackHash = 0x63336BCAu;

inline constexpr int KingBucketCount = 32;
inline constexpr int PiecePlanes = 11; // 5 own + 5 enemy + 1 shared king plane
inline constexpr int InputDimensions = KingBucketCount * PiecePlanes * 64; // 22528
inline constexpr int L1 = 1536;
inline constexpr int L1Half = L1 / 2; // 768 (after pairwise multiplication)
inline constexpr int L2 = 15;
inline constexpr int L2Padded = 16; // 15 neurons + 1 skip output
inline constexpr int L2Input = 32;  // 2 * 15 (sqr + linear) padded to 32
inline constexpr int L3 = 32;
inline constexpr int PsqtBuckets = 8;
inline constexpr int LayerStacks = 8;

// Cache-line aligned contiguous buffer for SIMD-friendly weight storage.
template <typename T, std::size_t Alignment = 64>
class AlignedBuffer {
public:
    AlignedBuffer() = default;
    ~AlignedBuffer() { clear(); }

    AlignedBuffer(const AlignedBuffer &) = delete;
    AlignedBuffer &operator=(const AlignedBuffer &) = delete;

    AlignedBuffer(AlignedBuffer &&other) noexcept
        : data_(std::exchange(other.data_, nullptr)),
          size_(std::exchange(other.size_, 0)),
          usedPosixMemalign_(std::exchange(other.usedPosixMemalign_, false)) {}

    AlignedBuffer &operator=(AlignedBuffer &&other) noexcept {
        if (this != &other) {
            clear();
            data_ = std::exchange(other.data_, nullptr);
            size_ = std::exchange(other.size_, 0);
            usedPosixMemalign_ = std::exchange(other.usedPosixMemalign_, false);
        }
        return *this;
    }

    void resize(std::size_t count) {
        clear();
        if (count == 0) {
            return;
        }
        const std::size_t bytes = count * sizeof(T);
#if defined(__linux__)
        constexpr std::size_t HugePageThreshold = 2u * 1024u * 1024u;
        if (bytes >= HugePageThreshold) {
            void *raw = nullptr;
            if (::posix_memalign(&raw, HugePageThreshold, bytes) == 0 &&
                raw != nullptr) {
#ifdef MADV_HUGEPAGE
                ::madvise(raw, bytes, MADV_HUGEPAGE);
#endif
                data_ = static_cast<T *>(raw);
                size_ = count;
                usedPosixMemalign_ = true;
                return;
            }
        }
#endif
        void *mem = ::operator new(bytes, std::align_val_t{Alignment});
        data_ = static_cast<T *>(mem);
        size_ = count;
        usedPosixMemalign_ = false;
    }

    void clear() noexcept {
        if (data_ != nullptr) {
#if defined(__linux__)
            if (usedPosixMemalign_) {
                std::free(data_);
                data_ = nullptr;
                size_ = 0;
                usedPosixMemalign_ = false;
                return;
            }
#endif
            ::operator delete(data_, std::align_val_t{Alignment});
            data_ = nullptr;
            size_ = 0;
            usedPosixMemalign_ = false;
        }
    }

    [[nodiscard]] T *data() noexcept { return data_; }
    [[nodiscard]] const T *data() const noexcept { return data_; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

private:
    T *data_ = nullptr;
    std::size_t size_ = 0;
    bool usedPosixMemalign_ = false;
};

struct alignas(64) Accumulator {
    std::array<std::array<std::int16_t, L1>, 2> values{};
    std::array<std::array<std::int32_t, PsqtBuckets>, 2> psqt{};
    std::array<bool, 2> valid{false, false};
};

// Per-(perspective, kingBucket, mirror) accumulator cache ("Finny table") so
// king moves only apply the board piece diff since the last visit to that bucket.
struct alignas(64) FinnyEntry {
    alignas(64) std::array<std::int16_t, L1> values{};
    alignas(64) std::array<std::int32_t, PsqtBuckets> psqt{};
    std::array<HeuristicSearch::Bitboard, 2> byColor{};
    std::array<HeuristicSearch::Bitboard, 7> byType{};
    bool valid = false;
};

struct FinnyTable {
    const class Network *owner = nullptr;
    // Indexed by [perspective 0..1][mirror * 32 + kingBucket] (64 entries/persp).
    std::array<std::array<FinnyEntry, 64>, 2> entries{};

    void clear() {
        owner = nullptr;
        for (auto &perspEntries : entries) {
            for (auto &entry : perspEntries) {
                entry.valid = false;
            }
        }
    }
};

// Describes a single piece-delta change produced by a move on FastBoard so the
// accumulator can be updated incrementally instead of recomputed from scratch.
struct DirtyUpdate {
    struct Change {
        int sq = -1; // FastBoard square (0..63), -1 if unused
        HeuristicSearch::FastColor color = HeuristicSearch::White;
        HeuristicSearch::FastPiece piece = HeuristicSearch::NoPiece;
    };

    int removedCount = 0;
    int addedCount = 0;
    std::array<Change, 3> removed{};
    std::array<Change, 3> added{};
    bool kingMoved[2] = {false, false};
};

// Builds a DirtyUpdate describing the piece changes of `move` just applied via
// `FastBoard::makeMove(move, undo)` by `movingColor`.
[[nodiscard]] DirtyUpdate buildDirtyUpdate(
    HeuristicSearch::FastMove move,
    const HeuristicSearch::FastUndo &undo,
    HeuristicSearch::FastColor movingColor);

// Selectable SIMD backend for diagnostics and cross-backend unit tests.
enum class SimdBackend {
    Auto,
    Scalar,
    Sse41,
    Avx2,
    Avx512,
    Avx512Vnni,
    Neon
};

// Returns true when `backend` is compiled in and supported by the host CPU.
[[nodiscard]] bool isSimdBackendSupported(SimdBackend backend);

// Returns the name of the runtime-selected SIMD backend
// ("AVX-512-VNNI", "AVX-512", "AVX2", "SSE4.1", "NEON-DotProd", "NEON", or "Scalar").
[[nodiscard]] const char *activeSimdBackend();

class Network {
public:
    Network() = default;

    // Loads a Stockfish 16 HalfKAv2_hm .nnue file from disk. Returns true on
    // success; on failure leaves the network unloaded and fills `errorOut`.
    bool loadFromFile(const QString &filePath, QString *errorOut = nullptr);
    void clear();

    [[nodiscard]] bool isLoaded() const { return loaded_; }
    [[nodiscard]] QString loadedPath() const { return loadedPath_; }
    [[nodiscard]] QString description() const { return description_; }

    // Full accumulator refresh for one perspective (0 = White, 1 = Black) or both.
    void refreshPerspective(const HeuristicSearch::FastBoard &pos,
                            int perspective, Accumulator &acc) const;
    void refreshAccumulator(const HeuristicSearch::FastBoard &pos,
                            Accumulator &acc) const;

    // Cached king-bucket refresh using a worker's FinnyTable.
    void refreshPerspectiveWithCache(const HeuristicSearch::FastBoard &pos,
                                     int perspective, Accumulator &acc,
                                     FinnyTable &cache) const;

    // Incrementally updates a single perspective using a fused copy+sub+add pass.
    // `kingSq` must be `pos.kingSq[perspective]` and `!update.kingMoved[perspective]`.
    void updatePerspective(int kingSq, int perspective,
                           const Accumulator &src,
                           const DirtyUpdate &update,
                           Accumulator &dst) const;

    // Applies a chain of consecutive non-king-moving DirtyUpdates in one merged
    // pass (cancelling features added and subsequently removed across plies),
    // avoiding intermediate 3 KiB accumulator reads/writes.
    void updatePerspectiveMerged(int kingSq, int perspective,
                                 const Accumulator &src,
                                 const DirtyUpdate *const *updates,
                                 int updateCount,
                                 Accumulator &dst) const;

    // Incrementally updates `dst` from `src` given `update` and the resulting
    // board `pos` (needed for king squares if a perspective requires refresh).
    void updateAccumulator(const HeuristicSearch::FastBoard &pos,
                           const Accumulator &src,
                           const DirtyUpdate &update,
                           Accumulator &dst) const;

    // Evaluates `pos` from White's perspective in centipawns using a ready
    // accumulator (which must match `pos`).
    [[nodiscard]] int evaluateFromAccumulator(
        const HeuristicSearch::FastBoard &pos,
        const Accumulator &acc) const;

    // Convenience full evaluation from White's perspective in centipawns.
    [[nodiscard]] int evaluateBoard(const HeuristicSearch::FastBoard &pos) const;
    [[nodiscard]] int evaluateRules(const Rules &rules) const;

    // Evaluates `pos` using a specific SIMD backend (for bit-exactness tests).
    [[nodiscard]] int evaluateBoardWithBackend(
        const HeuristicSearch::FastBoard &pos, SimdBackend backend) const;

    // Feature index for HalfKAv2_hm (exposed for unit tests).
    [[nodiscard]] static int featureIndex(int perspective, int kingFastSq,
                                          int pieceFastSq,
                                          HeuristicSearch::FastColor pieceColor,
                                          HeuristicSearch::FastPiece pieceType);

private:
    struct LayerStack {
        alignas(64) std::array<std::int32_t, L2Padded> fc0Bias{};
        // Column-packed [L1/4][L2Padded][4] for sparse 4-byte block matmul.
        alignas(64) std::array<std::int8_t, (L1 / 4) * L2Padded * 4> fc0WeightCol{};
        alignas(64) std::array<std::int32_t, L3> fc1Bias{};
        // Column-packed [L2Input/4][L3][4] for SIMD matmul.
        alignas(64) std::array<std::int8_t, (L2Input / 4) * L3 * 4> fc1WeightCol{};
        std::int32_t fc2Bias = 0;
        alignas(64) std::array<std::int8_t, L3> fc2Weight{};
    };

    bool loaded_ = false;
    QString loadedPath_;
    QString description_;

    alignas(64) std::array<std::int16_t, L1> ftBiases_{};
    // Flat 64-byte aligned buffers: [InputDimensions * L1] and [InputDimensions * PsqtBuckets].
    AlignedBuffer<std::int16_t, 64> ftWeights_;
    AlignedBuffer<std::int32_t, 64> psqtWeights_;
    std::array<LayerStack, LayerStacks> stacks_{};
};

// Process-wide active NNUE network used by HeuristicSearch when loaded.
[[nodiscard]] std::shared_ptr<const Network> activeNetwork();
bool loadActiveNetwork(const QString &filePath, QString *errorOut = nullptr);
void unloadActiveNetwork();

// Locates the default bundled/downloaded nn-5af11540bbfe.nnue file next to the
// executable or in the build directory, returning an empty string if absent.
[[nodiscard]] QString findDefaultNetworkPath();

} // namespace Nnue

#endif // CHESSGUI_NNUE_H
