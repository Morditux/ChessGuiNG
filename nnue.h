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
#include <cstdint>
#include <memory>
#include <vector>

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

struct alignas(64) Accumulator {
    std::array<std::array<std::int16_t, L1>, 2> values{};
    std::array<std::array<std::int32_t, PsqtBuckets>, 2> psqt{};
    std::array<bool, 2> valid{false, false};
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

    // Feature index for HalfKAv2_hm (exposed for unit tests).
    [[nodiscard]] static int featureIndex(int perspective, int kingFastSq,
                                          int pieceFastSq,
                                          HeuristicSearch::FastColor pieceColor,
                                          HeuristicSearch::FastPiece pieceType);

private:
    struct LayerStack {
        alignas(64) std::array<std::int32_t, L2Padded> fc0Bias{};
        alignas(64) std::array<std::int8_t, L2Padded * L1> fc0Weight{};
        alignas(64) std::array<std::int32_t, L3> fc1Bias{};
        alignas(64) std::array<std::int8_t, L3 * L2Input> fc1Weight{};
        std::int32_t fc2Bias = 0;
        alignas(64) std::array<std::int8_t, L3> fc2Weight{};
    };

    bool loaded_ = false;
    QString loadedPath_;
    QString description_;

    alignas(64) std::array<std::int16_t, L1> ftBiases_{};
    // Flat buffers: [InputDimensions * L1] and [InputDimensions * PsqtBuckets].
    std::vector<std::int16_t> ftWeights_;
    std::vector<std::int32_t> psqtWeights_;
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
