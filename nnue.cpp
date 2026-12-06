//
// Clean-room C++20 reader and incremental evaluator for Stockfish 16
// HalfKAv2_hm NNUE networks (Version 0x7AF32F20).
//

#include "nnue.h"

#include "heuristicsearch.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <mutex>

#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace Nnue {

namespace {

constexpr int WeightScaleBits = 6;
constexpr int OutputScale = 16;
// Stockfish 16 internal PawnValueEg (~208) maps raw NNUE values to centipawns.
constexpr int PawnValueInternal = 208;
constexpr char Leb128Magic[] = "COMPRESSED_LEB128";
constexpr std::size_t Leb128MagicLen = 17;

struct ByteReader {
    const std::uint8_t *data = nullptr;
    std::size_t size = 0;
    std::size_t pos = 0;

    [[nodiscard]] bool has(std::size_t n) const {
        return pos <= size && n <= size - pos;
    }

    bool readU32(std::uint32_t &out) {
        if (!has(4)) {
            return false;
        }
        out = static_cast<std::uint32_t>(data[pos]) |
              (static_cast<std::uint32_t>(data[pos + 1]) << 8) |
              (static_cast<std::uint32_t>(data[pos + 2]) << 16) |
              (static_cast<std::uint32_t>(data[pos + 3]) << 24);
        pos += 4;
        return true;
    }

    bool readI32(std::int32_t &out) {
        std::uint32_t u = 0;
        if (!readU32(u)) {
            return false;
        }
        out = static_cast<std::int32_t>(u);
        return true;
    }

    bool readBytes(void *dst, std::size_t n) {
        if (!has(n)) {
            return false;
        }
        std::memcpy(dst, data + pos, n);
        pos += n;
        return true;
    }

    template <typename T>
    bool readLeb128Array(T *dst, std::size_t count) {
        if (!has(Leb128MagicLen + 4)) {
            return false;
        }
        if (std::memcmp(data + pos, Leb128Magic, Leb128MagicLen) != 0) {
            return false;
        }
        pos += Leb128MagicLen;
        std::uint32_t byteCount = 0;
        if (!readU32(byteCount) || !has(byteCount)) {
            return false;
        }
        const std::size_t end = pos + byteCount;
        for (std::size_t i = 0; i < count; ++i) {
            std::int32_t value = 0;
            int shift = 0;
            while (true) {
                if (pos >= end || shift >= 32) {
                    return false;
                }
                const std::uint8_t byte = data[pos++];
                value |= static_cast<std::int32_t>(byte & 0x7Fu) << shift;
                shift += 7;
                if ((byte & 0x80u) == 0) {
                    if (shift < 32 && (byte & 0x40u) != 0) {
                        value |= (~0 << shift);
                    }
                    break;
                }
            }
            dst[i] = static_cast<T>(value);
        }
        return pos == end;
    }
};

// King bucket lookup for a vertically oriented Stockfish square (a1=0..h8=63).
// Files a..d mirror h..e so each of the 8 ranks has 4 buckets (32 total).
constexpr int kingBucketForSfSquare(int orientedKingSfSq) {
    const int rank = orientedKingSfSq >> 3;
    const int file = orientedKingSfSq & 7;
    const int mirroredFile = file < 4 ? (3 - file) : (file - 4);
    return rank * 4 + mirroredFile;
}

inline void addFeature(std::int16_t *acc, std::int32_t *psqt,
                       const std::int16_t *weights,
                       const std::int32_t *psqtWeights) {
#if defined(__AVX2__)
    for (int j = 0; j < L1; j += 16) {
        const __m256i a = _mm256_load_si256(
            reinterpret_cast<const __m256i *>(acc + j));
        const __m256i w = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(weights + j));
        _mm256_store_si256(reinterpret_cast<__m256i *>(acc + j),
                           _mm256_add_epi16(a, w));
    }
    const __m256i p = _mm256_load_si256(reinterpret_cast<const __m256i *>(psqt));
    const __m256i pw = _mm256_loadu_si256(
        reinterpret_cast<const __m256i *>(psqtWeights));
    _mm256_store_si256(reinterpret_cast<__m256i *>(psqt),
                       _mm256_add_epi32(p, pw));
#elif defined(__ARM_NEON) || defined(__aarch64__)
    for (int j = 0; j < L1; j += 8) {
        int16x8_t a = vld1q_s16(acc + j);
        int16x8_t w = vld1q_s16(weights + j);
        vst1q_s16(acc + j, vaddq_s16(a, w));
    }
    for (int b = 0; b < PsqtBuckets; b += 4) {
        int32x4_t p = vld1q_s32(psqt + b);
        int32x4_t pw = vld1q_s32(psqtWeights + b);
        vst1q_s32(psqt + b, vaddq_s32(p, pw));
    }
#else
    for (int j = 0; j < L1; ++j) {
        acc[j] = static_cast<std::int16_t>(acc[j] + weights[j]);
    }
    for (int b = 0; b < PsqtBuckets; ++b) {
        psqt[b] += psqtWeights[b];
    }
#endif
}

inline void subFeature(std::int16_t *acc, std::int32_t *psqt,
                       const std::int16_t *weights,
                       const std::int32_t *psqtWeights) {
#if defined(__AVX2__)
    for (int j = 0; j < L1; j += 16) {
        const __m256i a = _mm256_load_si256(
            reinterpret_cast<const __m256i *>(acc + j));
        const __m256i w = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(weights + j));
        _mm256_store_si256(reinterpret_cast<__m256i *>(acc + j),
                           _mm256_sub_epi16(a, w));
    }
    const __m256i p = _mm256_load_si256(reinterpret_cast<const __m256i *>(psqt));
    const __m256i pw = _mm256_loadu_si256(
        reinterpret_cast<const __m256i *>(psqtWeights));
    _mm256_store_si256(reinterpret_cast<__m256i *>(psqt),
                       _mm256_sub_epi32(p, pw));
#elif defined(__ARM_NEON) || defined(__aarch64__)
    for (int j = 0; j < L1; j += 8) {
        int16x8_t a = vld1q_s16(acc + j);
        int16x8_t w = vld1q_s16(weights + j);
        vst1q_s16(acc + j, vsubq_s16(a, w));
    }
    for (int b = 0; b < PsqtBuckets; b += 4) {
        int32x4_t p = vld1q_s32(psqt + b);
        int32x4_t pw = vld1q_s32(psqtWeights + b);
        vst1q_s32(psqt + b, vsubq_s32(p, pw));
    }
#else
    for (int j = 0; j < L1; ++j) {
        acc[j] = static_cast<std::int16_t>(acc[j] - weights[j]);
    }
    for (int b = 0; b < PsqtBuckets; ++b) {
        psqt[b] -= psqtWeights[b];
    }
#endif
}

inline std::int32_t dotProductU8I8(const std::uint8_t *a, const std::int8_t *b,
                                   int length) {
#if defined(__AVX2__)
    __m256i sum = _mm256_setzero_si256();
    const __m256i ones = _mm256_set1_epi16(1);
    for (int i = 0; i < length; i += 32) {
        const __m256i va = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(a + i));
        const __m256i vb = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(b + i));
        const __m256i prod = _mm256_maddubs_epi16(va, vb);
        sum = _mm256_add_epi32(sum, _mm256_madd_epi16(prod, ones));
    }
    const __m128i lo = _mm256_castsi256_si128(sum);
    const __m128i hi = _mm256_extracti128_si256(sum, 1);
    __m128i s = _mm_add_epi32(lo, hi);
    s = _mm_hadd_epi32(s, s);
    s = _mm_hadd_epi32(s, s);
    return _mm_cvtsi128_si32(s);
#else
    std::int32_t sum = 0;
    for (int i = 0; i < length; ++i) {
        sum += static_cast<std::int32_t>(a[i]) * static_cast<std::int32_t>(b[i]);
    }
    return sum;
#endif
}

std::mutex g_activeNetworkMutex;
std::shared_ptr<const Network> g_activeNetwork;

} // namespace

int Network::featureIndex(int perspective, int kingFastSq, int pieceFastSq,
                          HeuristicSearch::FastColor pieceColor,
                          HeuristicSearch::FastPiece pieceType) {
    // Convert FastBoard squares (a8=0..h1=63) to Stockfish squares (a1=0..h8=63).
    const int ksqSf = kingFastSq ^ 56;
    const int psqSf = pieceFastSq ^ 56;

    const int verticalFlip = (perspective == HeuristicSearch::White) ? 0 : 56;
    const int horizontalFlip = ((ksqSf & 7) < 4) ? 7 : 0;
    const int orient = verticalFlip ^ horizontalFlip;

    const int kingBucket = kingBucketForSfSquare(ksqSf ^ verticalFlip);

    int plane = 0;
    if (pieceType == HeuristicSearch::King) {
        plane = 10;
    } else {
        const int ownOffset = (pieceColor == perspective) ? 0 : 1;
        plane = (static_cast<int>(pieceType) - 1) * 2 + ownOffset;
    }

    return (psqSf ^ orient) + plane * 64 + kingBucket * (PiecePlanes * 64);
}

bool Network::loadFromFile(const QString &filePath, QString *errorOut) {
    clear();

    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        if (errorOut != nullptr) {
            *errorOut = QStringLiteral("Could not open NNUE file: %1").arg(filePath);
        }
        return false;
    }

    const QByteArray raw = file.readAll();
    ByteReader reader{
        reinterpret_cast<const std::uint8_t *>(raw.constData()),
        static_cast<std::size_t>(raw.size()),
        0
    };

    std::uint32_t version = 0;
    std::uint32_t netHash = 0;
    std::uint32_t descLen = 0;
    if (!reader.readU32(version) || !reader.readU32(netHash) ||
        !reader.readU32(descLen)) {
        if (errorOut != nullptr) {
            *errorOut = QStringLiteral("Truncated NNUE header.");
        }
        return false;
    }
    if (version != ExpectedVersion) {
        if (errorOut != nullptr) {
            *errorOut = QStringLiteral("Unsupported NNUE version 0x%1 (expected 0x%2).")
                            .arg(version, 8, 16, QChar('0'))
                            .arg(ExpectedVersion, 8, 16, QChar('0'));
        }
        return false;
    }
    if (!reader.has(descLen)) {
        if (errorOut != nullptr) {
            *errorOut = QStringLiteral("Truncated NNUE description.");
        }
        return false;
    }
    QString desc = QString::fromUtf8(
        reinterpret_cast<const char *>(reader.data + reader.pos),
        static_cast<qsizetype>(descLen));
    reader.pos += descLen;

    std::uint32_t ftHash = 0;
    if (!reader.readU32(ftHash) || ftHash != ExpectedFeatureHash) {
        if (errorOut != nullptr) {
            *errorOut = QStringLiteral("Unsupported NNUE feature transformer hash 0x%1.")
                            .arg(ftHash, 8, 16, QChar('0'));
        }
        return false;
    }

    ftWeights_.resize(static_cast<std::size_t>(InputDimensions) * L1);
    psqtWeights_.resize(static_cast<std::size_t>(InputDimensions) * PsqtBuckets);

    if (!reader.readLeb128Array(ftBiases_.data(), L1) ||
        !reader.readLeb128Array(ftWeights_.data(), ftWeights_.size()) ||
        !reader.readLeb128Array(psqtWeights_.data(), psqtWeights_.size())) {
        clear();
        if (errorOut != nullptr) {
            *errorOut = QStringLiteral("Failed to decode LEB128 feature transformer weights.");
        }
        return false;
    }

    for (int s = 0; s < LayerStacks; ++s) {
        std::uint32_t stackHash = 0;
        if (!reader.readU32(stackHash) || stackHash != ExpectedStackHash) {
            clear();
            if (errorOut != nullptr) {
                *errorOut = QStringLiteral("Unsupported NNUE layer stack hash 0x%1.")
                                .arg(stackHash, 8, 16, QChar('0'));
            }
            return false;
        }
        LayerStack &stack = stacks_[s];
        for (int i = 0; i < L2Padded; ++i) {
            if (!reader.readI32(stack.fc0Bias[i])) {
                clear();
                return false;
            }
        }
        if (!reader.readBytes(stack.fc0Weight.data(), stack.fc0Weight.size())) {
            clear();
            return false;
        }
        for (int i = 0; i < L3; ++i) {
            if (!reader.readI32(stack.fc1Bias[i])) {
                clear();
                return false;
            }
        }
        if (!reader.readBytes(stack.fc1Weight.data(), stack.fc1Weight.size())) {
            clear();
            return false;
        }
        if (!reader.readI32(stack.fc2Bias) ||
            !reader.readBytes(stack.fc2Weight.data(), stack.fc2Weight.size())) {
            clear();
            return false;
        }
    }

    if (reader.pos != reader.size) {
        clear();
        if (errorOut != nullptr) {
            *errorOut = QStringLiteral("Unexpected trailing bytes in NNUE file.");
        }
        return false;
    }

    description_ = std::move(desc);
    loadedPath_ = filePath;
    loaded_ = true;
    return true;
}

void Network::clear() {
    loaded_ = false;
    loadedPath_.clear();
    description_.clear();
    ftWeights_.clear();
    ftWeights_.shrink_to_fit();
    psqtWeights_.clear();
    psqtWeights_.shrink_to_fit();
}

void Network::refreshPerspective(const HeuristicSearch::FastBoard &pos,
                                 int perspective, Accumulator &acc) const {
    const int kingSq = pos.kingSq[perspective];
    if (kingSq >= 64) {
        acc.valid[perspective] = false;
        return;
    }
    std::memcpy(acc.values[perspective].data(), ftBiases_.data(),
                sizeof(std::int16_t) * L1);
    acc.psqt[perspective].fill(0);

    for (int colorIdx = 0; colorIdx < 2; ++colorIdx) {
        const auto color = static_cast<HeuristicSearch::FastColor>(colorIdx);
        for (int pt = HeuristicSearch::Pawn; pt <= HeuristicSearch::King; ++pt) {
            const auto piece = static_cast<HeuristicSearch::FastPiece>(pt);
            HeuristicSearch::Bitboard bb = pos.pieces(color, piece);
            while (bb != 0) {
                const int sq = HeuristicSearch::popLsb(bb);
                const int idx = featureIndex(perspective, kingSq, sq, color, piece);
                addFeature(acc.values[perspective].data(),
                           acc.psqt[perspective].data(),
                           ftWeights_.data() + static_cast<std::size_t>(idx) * L1,
                           psqtWeights_.data() +
                               static_cast<std::size_t>(idx) * PsqtBuckets);
            }
        }
    }
    acc.valid[perspective] = true;
}

void Network::refreshAccumulator(const HeuristicSearch::FastBoard &pos,
                                 Accumulator &acc) const {
    refreshPerspective(pos, HeuristicSearch::White, acc);
    refreshPerspective(pos, HeuristicSearch::Black, acc);
}

void Network::updateAccumulator(const HeuristicSearch::FastBoard &pos,
                                const Accumulator &src,
                                const DirtyUpdate &update,
                                Accumulator &dst) const {
    for (int persp = 0; persp < 2; ++persp) {
        if (!src.valid[persp] || update.kingMoved[persp]) {
            refreshPerspective(pos, persp, dst);
            continue;
        }
        dst.values[persp] = src.values[persp];
        dst.psqt[persp] = src.psqt[persp];
        const int kingSq = pos.kingSq[persp];

        for (int i = 0; i < update.removedCount; ++i) {
            const auto &c = update.removed[i];
            const int idx = featureIndex(persp, kingSq, c.sq, c.color, c.piece);
            subFeature(dst.values[persp].data(), dst.psqt[persp].data(),
                       ftWeights_.data() + static_cast<std::size_t>(idx) * L1,
                       psqtWeights_.data() +
                           static_cast<std::size_t>(idx) * PsqtBuckets);
        }
        for (int i = 0; i < update.addedCount; ++i) {
            const auto &c = update.added[i];
            const int idx = featureIndex(persp, kingSq, c.sq, c.color, c.piece);
            addFeature(dst.values[persp].data(), dst.psqt[persp].data(),
                       ftWeights_.data() + static_cast<std::size_t>(idx) * L1,
                       psqtWeights_.data() +
                           static_cast<std::size_t>(idx) * PsqtBuckets);
        }
        dst.valid[persp] = true;
    }
}

int Network::evaluateFromAccumulator(const HeuristicSearch::FastBoard &pos,
                                     const Accumulator &acc) const {
    const int stm = static_cast<int>(pos.sideToMove);
    const int opp = stm ^ 1;
    const int pieceCount = std::popcount(pos.occupancy());
    const int bucket = std::clamp((pieceCount - 1) / 4, 0, LayerStacks - 1);

    // Pairwise clipped activation: 1536 -> 768 per perspective = 1536 total.
    alignas(64) std::array<std::uint8_t, L1> transformed{};
    const int perspectives[2] = {stm, opp};
    for (int p = 0; p < 2; ++p) {
        const std::int16_t *src = acc.values[perspectives[p]].data();
        std::uint8_t *dst = transformed.data() + p * L1Half;
        for (int j = 0; j < L1Half; ++j) {
            const int s0 = std::clamp<int>(src[j], 0, 127);
            const int s1 = std::clamp<int>(src[j + L1Half], 0, 127);
            dst[j] = static_cast<std::uint8_t>((s0 * s1) >> 7);
        }
    }

    const LayerStack &stack = stacks_[bucket];

    // Layer 0 (1536 -> 15 + 1 skip output).
    alignas(64) std::array<std::int32_t, L2Padded> fc0Out{};
    for (int i = 0; i < L2Padded; ++i) {
        fc0Out[i] = stack.fc0Bias[i] +
                    dotProductU8I8(transformed.data(),
                                   stack.fc0Weight.data() + i * L1, L1);
    }

    const std::int32_t fwdOut =
        static_cast<std::int32_t>((static_cast<std::int64_t>(fc0Out[L2]) *
                                   (600 * OutputScale)) /
                                  (127 * (1 << WeightScaleBits)));

    // Dual activation (SqrClippedReLU || ClippedReLU) into 32 padded inputs.
    alignas(64) std::array<std::uint8_t, L2Input> ac1{};
    for (int i = 0; i < L2; ++i) {
        const std::int64_t x = fc0Out[i];
        const std::int64_t sqr = (x * x) >> (2 * WeightScaleBits + 7);
        ac1[i] = static_cast<std::uint8_t>(std::clamp<std::int64_t>(sqr, 0, 127));
        ac1[L2 + i] = static_cast<std::uint8_t>(
            std::clamp<std::int32_t>(fc0Out[i] >> WeightScaleBits, 0, 127));
    }
    ac1[30] = 0;
    ac1[31] = 0;

    // Layer 1 (32 -> 32) + ClippedReLU.
    alignas(64) std::array<std::uint8_t, L3> ac2{};
    for (int i = 0; i < L3; ++i) {
        const std::int32_t v =
            stack.fc1Bias[i] +
            dotProductU8I8(ac1.data(), stack.fc1Weight.data() + i * L2Input,
                           L2Input);
        ac2[i] = static_cast<std::uint8_t>(
            std::clamp<std::int32_t>(v >> WeightScaleBits, 0, 127));
    }

    // Layer 2 (32 -> 1).
    const std::int32_t fc2Out =
        stack.fc2Bias + dotProductU8I8(ac2.data(), stack.fc2Weight.data(), L3);

    const std::int32_t psqtVal = (acc.psqt[stm][bucket] - acc.psqt[opp][bucket]) / 2;
    const std::int32_t posVal = (fc2Out + fwdOut) / OutputScale;
    const std::int32_t internalStm = (psqtVal + posVal) / OutputScale;

    // Convert Stockfish internal value to centipawns and orient for White.
    const int cpStm = (internalStm * 100) / PawnValueInternal;
    return (stm == HeuristicSearch::White) ? cpStm : -cpStm;
}

int Network::evaluateBoard(const HeuristicSearch::FastBoard &pos) const {
    Accumulator acc;
    refreshAccumulator(pos, acc);
    return evaluateFromAccumulator(pos, acc);
}

int Network::evaluateRules(const Rules &rules) const {
    const HeuristicSearch::FastBoard pos =
        HeuristicSearch::FastBoard::fromRules(rules);
    return evaluateBoard(pos);
}

DirtyUpdate buildDirtyUpdate(HeuristicSearch::FastMove move,
                             const HeuristicSearch::FastUndo &undo,
                             HeuristicSearch::FastColor movingColor) {
    DirtyUpdate update;
    const int from = HeuristicSearch::moveFrom(move);
    const int to = HeuristicSearch::moveTo(move);
    const HeuristicSearch::FastPiece promo = HeuristicSearch::movePromo(move);
    const HeuristicSearch::FastPiece movedType =
        HeuristicSearch::pieceByteType(undo.movedPiece);
    const HeuristicSearch::FastPiece placedType =
        (promo != HeuristicSearch::NoPiece) ? promo : movedType;
    const HeuristicSearch::FastColor opp =
        HeuristicSearch::oppositeColor(movingColor);

    if (movedType == HeuristicSearch::King) {
        update.kingMoved[static_cast<int>(movingColor)] = true;
    }

    update.removed[update.removedCount++] = {from, movingColor, movedType};
    update.added[update.addedCount++] = {to, movingColor, placedType};

    // En passant capture removes the opponent pawn behind `to`.
    if (movedType == HeuristicSearch::Pawn && undo.previousEpSquare >= 0 &&
        to == undo.previousEpSquare) {
        const int capSq =
            movingColor == HeuristicSearch::White ? (to + 8) : (to - 8);
        update.removed[update.removedCount++] = {capSq, opp,
                                                 HeuristicSearch::Pawn};
    } else if (undo.capturedPiece != 0) {
        const HeuristicSearch::FastPiece capType =
            HeuristicSearch::pieceByteType(undo.capturedPiece);
        update.removed[update.removedCount++] = {to, opp, capType};
    }

    // Castling also relocates the rook.
    if (movedType == HeuristicSearch::King && std::abs(from - to) == 2) {
        const int rookFrom = (to > from) ? (from + 3) : (from - 4);
        const int rookTo = (to > from) ? (from + 1) : (from - 1);
        update.removed[update.removedCount++] = {rookFrom, movingColor,
                                                 HeuristicSearch::Rook};
        update.added[update.addedCount++] = {rookTo, movingColor,
                                             HeuristicSearch::Rook};
    }

    return update;
}

std::shared_ptr<const Network> activeNetwork() {
    std::lock_guard<std::mutex> lock(g_activeNetworkMutex);
    return g_activeNetwork;
}

bool loadActiveNetwork(const QString &filePath, QString *errorOut) {
    auto net = std::make_shared<Network>();
    if (!net->loadFromFile(filePath, errorOut)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_activeNetworkMutex);
        g_activeNetwork = std::move(net);
    }
    HeuristicSearch::clearCaches();
    return true;
}

void unloadActiveNetwork() {
    {
        std::lock_guard<std::mutex> lock(g_activeNetworkMutex);
        g_activeNetwork.reset();
    }
    HeuristicSearch::clearCaches();
}

QString findDefaultNetworkPath() {
    const QString fileName = QStringLiteral(CHESSGUI_NNUE_FILENAME);
    const QStringList candidates = {
        QDir(QCoreApplication::applicationDirPath())
            .filePath(QStringLiteral("model/") + fileName),
        QDir(QCoreApplication::applicationDirPath()).filePath(fileName),
        QStringLiteral(CHESSGUI_BUILD_NNUE_PATH)
    };
    for (const QString &path : candidates) {
        if (!path.isEmpty() && QFileInfo::exists(path)) {
            return path;
        }
    }
    return {};
}

} // namespace Nnue
