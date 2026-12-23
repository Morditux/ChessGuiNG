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
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#define NNUE_X86_64 1
#include <immintrin.h>
#ifdef _MSC_VER
#include <intrin.h>
#define NNUE_TARGET_AVX512_VNNI
#define NNUE_TARGET_AVX512
#define NNUE_TARGET_AVX2
#define NNUE_TARGET_SSE41
#else
#define NNUE_TARGET_AVX512_VNNI \
    __attribute__((target("avx512f,avx512bw,avx512dq,avx512vl,avx512vnni")))
#define NNUE_TARGET_AVX512 \
    __attribute__((target("avx512f,avx512bw,avx512dq,avx512vl")))
#define NNUE_TARGET_AVX2 __attribute__((target("avx2")))
#define NNUE_TARGET_SSE41 __attribute__((target("sse4.1,ssse3")))
#endif
#elif defined(__aarch64__) || defined(_M_ARM64)
#define NNUE_ARM64 1
#include <arm_neon.h>
#endif

namespace Nnue {

namespace {

constexpr int WeightScaleBits = 6;
constexpr int OutputScale = 16;
// Stockfish 16 internal PawnValueEg (~208) maps raw NNUE values to centipawns.
constexpr int PawnValueInternal = 208;

int scaleNnueToCentipawns(const HeuristicSearch::FastBoard &pos,
                          const Accumulator &acc, int stm, int bucket,
                          std::int32_t posVal) {
    // Stockfish 16 NNUE adjustment (delta=24) and material scaling (npm / 64).
    constexpr std::int64_t AdjustedDelta = 24;
    const int opp = stm ^ 1;
    const std::int32_t psqtVal =
        (acc.psqt[stm][bucket] - acc.psqt[opp][bucket]) / 2;
    const std::int64_t nnueInternal =
        ((1024 - AdjustedDelta) * static_cast<std::int64_t>(psqtVal) +
         (1024 + AdjustedDelta) * static_cast<std::int64_t>(posVal)) /
        (1024 * OutputScale);

    const std::int64_t nonPawnMaterial =
        static_cast<std::int64_t>(std::popcount(pos.byType[HeuristicSearch::Knight])) * 781 +
        static_cast<std::int64_t>(std::popcount(pos.byType[HeuristicSearch::Bishop])) * 825 +
        static_cast<std::int64_t>(std::popcount(pos.byType[HeuristicSearch::Rook])) * 1276 +
        static_cast<std::int64_t>(std::popcount(pos.byType[HeuristicSearch::Queen])) * 2538;
    const std::int64_t npm = nonPawnMaterial / 64;
    const std::int64_t scaledInternal = (nnueInternal * (945 + npm)) / 1024;

    // Convert Stockfish internal value to centipawns and orient for White.
    const int cpStm =
        static_cast<int>((scaledInternal * 100) / PawnValueInternal);
    return (stm == HeuristicSearch::White) ? cpStm : -cpStm;
}
constexpr char Leb128Magic[] = "COMPRESSED_LEB128";
constexpr std::size_t Leb128MagicLen = 17;
constexpr int MaxFeaturesPerRefresh = 32;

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
// Matches Stockfish 16 HalfKAv2_hm::KingBuckets:
//   rank 8 (a8..d8, h8..e8) -> 0..3, ..., rank 1 (a1..d1, h1..e1) -> 28..31.
constexpr int kingBucketForSfSquare(int orientedKingSfSq) {
    const int rank = orientedKingSfSq >> 3;
    const int file = orientedKingSfSq & 7;
    const int mirroredFile = file < 4 ? file : (7 - file);
    return (7 - rank) * 4 + mirroredFile;
}

// Branchless 8-bit NNZ lookup table: for each 8-bit non-zero mask, stores the
// packed bit indices (uint16_t[8], 16-byte aligned) and popcount.
struct alignas(16) NnzRow {
    std::array<std::uint16_t, 8> idx{};
};

struct NnzTables {
    std::array<NnzRow, 256> rows{};
    std::array<std::uint8_t, 256> counts{};

    constexpr NnzTables() {
        for (unsigned mask = 0; mask < 256; ++mask) {
            std::uint8_t c = 0;
            for (std::uint16_t bit = 0; bit < 8; ++bit) {
                if ((mask & (1u << bit)) != 0) {
                    rows[mask].idx[c++] = bit;
                }
            }
            counts[mask] = c;
        }
    }
};

alignas(64) constexpr NnzTables kNnzTables{};

// ---------------------------------------------------------------------------
// Scalar reference kernels (used on unsupported CPUs and as fallback).
// ---------------------------------------------------------------------------

void applyDeltaScalar(const std::int16_t *srcVal, const std::int32_t *srcPsqt,
                      std::int16_t *dstVal, std::int32_t *dstPsqt,
                      const std::int16_t *const *subW,
                      const std::int32_t *const *subP, int subCount,
                      const std::int16_t *const *addW,
                      const std::int32_t *const *addP, int addCount,
                      std::int16_t *dst2Val = nullptr,
                      std::int32_t *dst2Psqt = nullptr) {
    for (int j = 0; j < L1; ++j) {
        int v = srcVal[j];
        for (int s = 0; s < subCount; ++s) {
            v -= subW[s][j];
        }
        for (int a = 0; a < addCount; ++a) {
            v += addW[a][j];
        }
        const auto out = static_cast<std::int16_t>(v);
        dstVal[j] = out;
        if (dst2Val != nullptr) {
            dst2Val[j] = out;
        }
    }
    for (int b = 0; b < PsqtBuckets; ++b) {
        std::int32_t p = srcPsqt[b];
        for (int s = 0; s < subCount; ++s) {
            p -= subP[s][b];
        }
        for (int a = 0; a < addCount; ++a) {
            p += addP[a][b];
        }
        dstPsqt[b] = p;
        if (dst2Psqt != nullptr) {
            dst2Psqt[b] = p;
        }
    }
}

void accumulateFeaturesScalar(const std::int16_t *baseVal,
                              std::int16_t *dstVal, std::int32_t *dstPsqt,
                              const std::int16_t *const *addW,
                              const std::int32_t *const *addP, int addCount,
                              std::int16_t *dst2Val = nullptr,
                              std::int32_t *dst2Psqt = nullptr) {
    if (baseVal != dstVal) {
        std::memcpy(dstVal, baseVal, sizeof(std::int16_t) * L1);
    }
    std::memset(dstPsqt, 0, sizeof(std::int32_t) * PsqtBuckets);
    for (int a = 0; a < addCount; ++a) {
        const std::int16_t *w = addW[a];
        const std::int32_t *p = addP[a];
        for (int j = 0; j < L1; ++j) {
            dstVal[j] = static_cast<std::int16_t>(dstVal[j] + w[j]);
        }
        for (int b = 0; b < PsqtBuckets; ++b) {
            dstPsqt[b] += p[b];
        }
    }
    if (dst2Val != nullptr) {
        std::memcpy(dst2Val, dstVal, sizeof(std::int16_t) * L1);
    }
    if (dst2Psqt != nullptr) {
        std::memcpy(dst2Psqt, dstPsqt, sizeof(std::int32_t) * PsqtBuckets);
    }
}

std::int32_t forwardNetworkScalar(const std::int16_t *stmVal,
                                  const std::int16_t *oppVal,
                                  const std::int32_t *fc0Bias,
                                  const std::int8_t *fc0WeightCol,
                                  const std::int32_t *fc1Bias,
                                  const std::int8_t *fc1WeightCol,
                                  std::int32_t fc2Bias,
                                  const std::int8_t *fc2Weight) {
    alignas(64) std::array<std::uint8_t, L1> transformed{};
    const std::int16_t *sources[2] = {stmVal, oppVal};
    for (int p = 0; p < 2; ++p) {
        const std::int16_t *src = sources[p];
        std::uint8_t *dst = transformed.data() + p * L1Half;
        for (int j = 0; j < L1Half; ++j) {
            const int s0 = std::clamp<int>(src[j], 0, 127);
            const int s1 = std::clamp<int>(src[j + L1Half], 0, 127);
            dst[j] = static_cast<std::uint8_t>((s0 * s1) >> 7);
        }
    }

    alignas(64) std::array<std::int32_t, L2Padded> fc0Out{};
    std::memcpy(fc0Out.data(), fc0Bias, sizeof(std::int32_t) * L2Padded);

    constexpr int NumBlocks0 = L1 / 4;
    for (int b = 0; b < NumBlocks0; ++b) {
        const std::uint8_t x0 = transformed[4 * b + 0];
        const std::uint8_t x1 = transformed[4 * b + 1];
        const std::uint8_t x2 = transformed[4 * b + 2];
        const std::uint8_t x3 = transformed[4 * b + 3];
        if ((x0 | x1 | x2 | x3) == 0) {
            continue;
        }
        const std::int8_t *col = fc0WeightCol + b * (L2Padded * 4);
        for (int n = 0; n < L2Padded; ++n) {
            const std::int8_t *wn = col + n * 4;
            fc0Out[n] += static_cast<std::int32_t>(x0) * wn[0] +
                         static_cast<std::int32_t>(x1) * wn[1] +
                         static_cast<std::int32_t>(x2) * wn[2] +
                         static_cast<std::int32_t>(x3) * wn[3];
        }
    }

    const std::int32_t fwdOut =
        static_cast<std::int32_t>((static_cast<std::int64_t>(fc0Out[L2]) *
                                   (600 * OutputScale)) /
                                  (127 * (1 << WeightScaleBits)));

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

    alignas(64) std::array<std::int32_t, L3> fc1Out{};
    std::memcpy(fc1Out.data(), fc1Bias, sizeof(std::int32_t) * L3);
    constexpr int NumBlocks1 = L2Input / 4;
    for (int b = 0; b < NumBlocks1; ++b) {
        const std::uint8_t x0 = ac1[4 * b + 0];
        const std::uint8_t x1 = ac1[4 * b + 1];
        const std::uint8_t x2 = ac1[4 * b + 2];
        const std::uint8_t x3 = ac1[4 * b + 3];
        if ((x0 | x1 | x2 | x3) == 0) {
            continue;
        }
        const std::int8_t *col = fc1WeightCol + b * (L3 * 4);
        for (int n = 0; n < L3; ++n) {
            const std::int8_t *wn = col + n * 4;
            fc1Out[n] += static_cast<std::int32_t>(x0) * wn[0] +
                         static_cast<std::int32_t>(x1) * wn[1] +
                         static_cast<std::int32_t>(x2) * wn[2] +
                         static_cast<std::int32_t>(x3) * wn[3];
        }
    }

    alignas(64) std::array<std::uint8_t, L3> ac2{};
    for (int i = 0; i < L3; ++i) {
        ac2[i] = static_cast<std::uint8_t>(
            std::clamp<std::int32_t>(fc1Out[i] >> WeightScaleBits, 0, 127));
    }

    std::int32_t fc2Out = fc2Bias;
    for (int i = 0; i < L3; ++i) {
        fc2Out += static_cast<std::int32_t>(ac2[i]) * fc2Weight[i];
    }
    return fc2Out + fwdOut;
}

#if defined(NNUE_X86_64)

// ---------------------------------------------------------------------------
// x86_64 AVX-512 / AVX-512 VNNI kernels.
// ---------------------------------------------------------------------------

NNUE_TARGET_AVX512 void applyDeltaAvx512(
    const std::int16_t *srcVal, const std::int32_t *srcPsqt,
    std::int16_t *dstVal, std::int32_t *dstPsqt,
    const std::int16_t *const *subW, const std::int32_t *const *subP, int subCount,
    const std::int16_t *const *addW, const std::int32_t *const *addP, int addCount,
    std::int16_t *dst2Val = nullptr, std::int32_t *dst2Psqt = nullptr) {
    if (dst2Val == nullptr && subCount == 1 && addCount == 1) {
        // Hot path (~70% of calls): quiet move (1 sub, 1 add), 8 ZMM regs/iter.
        const std::int16_t *s0 = subW[0];
        const std::int16_t *a0 = addW[0];
        for (int j = 0; j < L1; j += 256) {
            __m512i v0 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 0));
            __m512i v1 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 32));
            __m512i v2 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 64));
            __m512i v3 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 96));
            __m512i v4 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 128));
            __m512i v5 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 160));
            __m512i v6 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 192));
            __m512i v7 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 224));
            v0 = _mm512_sub_epi16(v0, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 0)));
            v1 = _mm512_sub_epi16(v1, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 32)));
            v2 = _mm512_sub_epi16(v2, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 64)));
            v3 = _mm512_sub_epi16(v3, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 96)));
            v4 = _mm512_sub_epi16(v4, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 128)));
            v5 = _mm512_sub_epi16(v5, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 160)));
            v6 = _mm512_sub_epi16(v6, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 192)));
            v7 = _mm512_sub_epi16(v7, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 224)));
            v0 = _mm512_add_epi16(v0, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 0)));
            v1 = _mm512_add_epi16(v1, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 32)));
            v2 = _mm512_add_epi16(v2, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 64)));
            v3 = _mm512_add_epi16(v3, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 96)));
            v4 = _mm512_add_epi16(v4, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 128)));
            v5 = _mm512_add_epi16(v5, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 160)));
            v6 = _mm512_add_epi16(v6, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 192)));
            v7 = _mm512_add_epi16(v7, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 224)));
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 0), v0);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 32), v1);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 64), v2);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 96), v3);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 128), v4);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 160), v5);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 192), v6);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 224), v7);
        }
        __m256i p = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcPsqt));
        p = _mm256_sub_epi32(p, _mm256_load_si256(reinterpret_cast<const __m256i *>(subP[0])));
        p = _mm256_add_epi32(p, _mm256_load_si256(reinterpret_cast<const __m256i *>(addP[0])));
        _mm256_store_si256(reinterpret_cast<__m256i *>(dstPsqt), p);
        return;
    }
    if (dst2Val == nullptr && subCount == 2 && addCount == 1) {
        // Hot path (~25% of calls): capture (2 subs, 1 add), 8 ZMM regs/iter.
        const std::int16_t *s0 = subW[0];
        const std::int16_t *s1 = subW[1];
        const std::int16_t *a0 = addW[0];
        for (int j = 0; j < L1; j += 256) {
            __m512i v0 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 0));
            __m512i v1 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 32));
            __m512i v2 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 64));
            __m512i v3 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 96));
            __m512i v4 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 128));
            __m512i v5 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 160));
            __m512i v6 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 192));
            __m512i v7 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 224));
            v0 = _mm512_sub_epi16(v0, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 0)));
            v1 = _mm512_sub_epi16(v1, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 32)));
            v2 = _mm512_sub_epi16(v2, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 64)));
            v3 = _mm512_sub_epi16(v3, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 96)));
            v4 = _mm512_sub_epi16(v4, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 128)));
            v5 = _mm512_sub_epi16(v5, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 160)));
            v6 = _mm512_sub_epi16(v6, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 192)));
            v7 = _mm512_sub_epi16(v7, _mm512_load_si512(reinterpret_cast<const __m512i *>(s0 + j + 224)));
            v0 = _mm512_sub_epi16(v0, _mm512_load_si512(reinterpret_cast<const __m512i *>(s1 + j + 0)));
            v1 = _mm512_sub_epi16(v1, _mm512_load_si512(reinterpret_cast<const __m512i *>(s1 + j + 32)));
            v2 = _mm512_sub_epi16(v2, _mm512_load_si512(reinterpret_cast<const __m512i *>(s1 + j + 64)));
            v3 = _mm512_sub_epi16(v3, _mm512_load_si512(reinterpret_cast<const __m512i *>(s1 + j + 96)));
            v4 = _mm512_sub_epi16(v4, _mm512_load_si512(reinterpret_cast<const __m512i *>(s1 + j + 128)));
            v5 = _mm512_sub_epi16(v5, _mm512_load_si512(reinterpret_cast<const __m512i *>(s1 + j + 160)));
            v6 = _mm512_sub_epi16(v6, _mm512_load_si512(reinterpret_cast<const __m512i *>(s1 + j + 192)));
            v7 = _mm512_sub_epi16(v7, _mm512_load_si512(reinterpret_cast<const __m512i *>(s1 + j + 224)));
            v0 = _mm512_add_epi16(v0, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 0)));
            v1 = _mm512_add_epi16(v1, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 32)));
            v2 = _mm512_add_epi16(v2, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 64)));
            v3 = _mm512_add_epi16(v3, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 96)));
            v4 = _mm512_add_epi16(v4, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 128)));
            v5 = _mm512_add_epi16(v5, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 160)));
            v6 = _mm512_add_epi16(v6, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 192)));
            v7 = _mm512_add_epi16(v7, _mm512_load_si512(reinterpret_cast<const __m512i *>(a0 + j + 224)));
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 0), v0);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 32), v1);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 64), v2);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 96), v3);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 128), v4);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 160), v5);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 192), v6);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 224), v7);
        }
        __m256i p = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcPsqt));
        p = _mm256_sub_epi32(p, _mm256_load_si256(reinterpret_cast<const __m256i *>(subP[0])));
        p = _mm256_sub_epi32(p, _mm256_load_si256(reinterpret_cast<const __m256i *>(subP[1])));
        p = _mm256_add_epi32(p, _mm256_load_si256(reinterpret_cast<const __m256i *>(addP[0])));
        _mm256_store_si256(reinterpret_cast<__m256i *>(dstPsqt), p);
        return;
    }
    if (subCount + addCount <= 8) {
        for (int j = 0; j < L1; j += 128) {
            __m512i v0 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j));
            __m512i v1 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 32));
            __m512i v2 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 64));
            __m512i v3 = _mm512_load_si512(reinterpret_cast<const __m512i *>(srcVal + j + 96));
            for (int s = 0; s < subCount; ++s) {
                const std::int16_t *w = subW[s] + j;
                v0 = _mm512_sub_epi16(v0, _mm512_load_si512(reinterpret_cast<const __m512i *>(w)));
                v1 = _mm512_sub_epi16(v1, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 32)));
                v2 = _mm512_sub_epi16(v2, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 64)));
                v3 = _mm512_sub_epi16(v3, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 96)));
            }
            for (int a = 0; a < addCount; ++a) {
                const std::int16_t *w = addW[a] + j;
                v0 = _mm512_add_epi16(v0, _mm512_load_si512(reinterpret_cast<const __m512i *>(w)));
                v1 = _mm512_add_epi16(v1, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 32)));
                v2 = _mm512_add_epi16(v2, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 64)));
                v3 = _mm512_add_epi16(v3, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 96)));
            }
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j), v0);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 32), v1);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 64), v2);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 96), v3);
            if (dst2Val != nullptr) {
                _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j), v0);
                _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j + 32), v1);
                _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j + 64), v2);
                _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j + 96), v3);
            }
        }
    } else {
        const std::int16_t *inVal = srcVal;
        for (int offset = 0; offset < subCount; offset += 4) {
            const int tk = std::min(subCount - offset, 4);
            const bool writeDual =
                dst2Val != nullptr && addCount == 0 && (offset + 4 >= subCount);
            for (int j = 0; j < L1; j += 128) {
                __m512i v0 = _mm512_load_si512(reinterpret_cast<const __m512i *>(inVal + j));
                __m512i v1 = _mm512_load_si512(reinterpret_cast<const __m512i *>(inVal + j + 32));
                __m512i v2 = _mm512_load_si512(reinterpret_cast<const __m512i *>(inVal + j + 64));
                __m512i v3 = _mm512_load_si512(reinterpret_cast<const __m512i *>(inVal + j + 96));
                for (int k = 0; k < tk; ++k) {
                    const std::int16_t *w = subW[offset + k] + j;
                    v0 = _mm512_sub_epi16(v0, _mm512_load_si512(reinterpret_cast<const __m512i *>(w)));
                    v1 = _mm512_sub_epi16(v1, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 32)));
                    v2 = _mm512_sub_epi16(v2, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 64)));
                    v3 = _mm512_sub_epi16(v3, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 96)));
                }
                _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j), v0);
                _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 32), v1);
                _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 64), v2);
                _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 96), v3);
                if (writeDual) {
                    _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j), v0);
                    _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j + 32), v1);
                    _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j + 64), v2);
                    _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j + 96), v3);
                }
            }
            inVal = dstVal;
        }
        for (int offset = 0; offset < addCount; offset += 4) {
            const int tk = std::min(addCount - offset, 4);
            const bool writeDual =
                dst2Val != nullptr && (offset + 4 >= addCount);
            for (int j = 0; j < L1; j += 128) {
                __m512i v0 = _mm512_load_si512(reinterpret_cast<const __m512i *>(inVal + j));
                __m512i v1 = _mm512_load_si512(reinterpret_cast<const __m512i *>(inVal + j + 32));
                __m512i v2 = _mm512_load_si512(reinterpret_cast<const __m512i *>(inVal + j + 64));
                __m512i v3 = _mm512_load_si512(reinterpret_cast<const __m512i *>(inVal + j + 96));
                for (int k = 0; k < tk; ++k) {
                    const std::int16_t *w = addW[offset + k] + j;
                    v0 = _mm512_add_epi16(v0, _mm512_load_si512(reinterpret_cast<const __m512i *>(w)));
                    v1 = _mm512_add_epi16(v1, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 32)));
                    v2 = _mm512_add_epi16(v2, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 64)));
                    v3 = _mm512_add_epi16(v3, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 96)));
                }
                _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j), v0);
                _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 32), v1);
                _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 64), v2);
                _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 96), v3);
                if (writeDual) {
                    _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j), v0);
                    _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j + 32), v1);
                    _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j + 64), v2);
                    _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j + 96), v3);
                }
            }
            inVal = dstVal;
        }
    }

    __m256i p = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcPsqt));
    for (int s = 0; s < subCount; ++s) {
        p = _mm256_sub_epi32(
            p, _mm256_load_si256(reinterpret_cast<const __m256i *>(subP[s])));
    }
    for (int a = 0; a < addCount; ++a) {
        p = _mm256_add_epi32(
            p, _mm256_load_si256(reinterpret_cast<const __m256i *>(addP[a])));
    }
    _mm256_store_si256(reinterpret_cast<__m256i *>(dstPsqt), p);
    if (dst2Psqt != nullptr) {
        _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Psqt), p);
    }
}

NNUE_TARGET_AVX512 void accumulateFeaturesAvx512(
    const std::int16_t *baseVal, std::int16_t *dstVal, std::int32_t *dstPsqt,
    const std::int16_t *const *addW, const std::int32_t *const *addP, int addCount,
    std::int16_t *dst2Val = nullptr, std::int32_t *dst2Psqt = nullptr) {
    if (addCount == 0) {
        if (baseVal != dstVal) {
            std::memcpy(dstVal, baseVal, sizeof(std::int16_t) * L1);
        }
        if (dst2Val != nullptr) {
            std::memcpy(dst2Val, baseVal, sizeof(std::int16_t) * L1);
        }
        const __m256i z = _mm256_setzero_si256();
        _mm256_store_si256(reinterpret_cast<__m256i *>(dstPsqt), z);
        if (dst2Psqt != nullptr) {
            _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Psqt), z);
        }
        return;
    }

    const std::int16_t *inVal = baseVal;
    for (int offset = 0; offset < addCount; offset += 4) {
        const int tk = std::min(addCount - offset, 4);
        const bool writeDual = dst2Val != nullptr && (offset + 4 >= addCount);
        for (int j = 0; j < L1; j += 128) {
            __m512i v0 = _mm512_load_si512(reinterpret_cast<const __m512i *>(inVal + j));
            __m512i v1 = _mm512_load_si512(reinterpret_cast<const __m512i *>(inVal + j + 32));
            __m512i v2 = _mm512_load_si512(reinterpret_cast<const __m512i *>(inVal + j + 64));
            __m512i v3 = _mm512_load_si512(reinterpret_cast<const __m512i *>(inVal + j + 96));
            for (int k = 0; k < tk; ++k) {
                const std::int16_t *w = addW[offset + k] + j;
                v0 = _mm512_add_epi16(v0, _mm512_load_si512(reinterpret_cast<const __m512i *>(w)));
                v1 = _mm512_add_epi16(v1, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 32)));
                v2 = _mm512_add_epi16(v2, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 64)));
                v3 = _mm512_add_epi16(v3, _mm512_load_si512(reinterpret_cast<const __m512i *>(w + 96)));
            }
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j), v0);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 32), v1);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 64), v2);
            _mm512_store_si512(reinterpret_cast<__m512i *>(dstVal + j + 96), v3);
            if (writeDual) {
                _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j), v0);
                _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j + 32), v1);
                _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j + 64), v2);
                _mm512_store_si512(reinterpret_cast<__m512i *>(dst2Val + j + 96), v3);
            }
        }
        inVal = dstVal;
    }

    __m256i p = _mm256_setzero_si256();
    for (int a = 0; a < addCount; ++a) {
        p = _mm256_add_epi32(
            p, _mm256_load_si256(reinterpret_cast<const __m256i *>(addP[a])));
    }
    _mm256_store_si256(reinterpret_cast<__m256i *>(dstPsqt), p);
    if (dst2Psqt != nullptr) {
        _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Psqt), p);
    }
}

NNUE_TARGET_AVX512_VNNI std::int32_t forwardNetworkAvx512Vnni(
    const std::int16_t *stmVal, const std::int16_t *oppVal,
    const std::int32_t *fc0Bias, const std::int8_t *fc0WeightCol,
    const std::int32_t *fc1Bias, const std::int8_t *fc1WeightCol,
    std::int32_t fc2Bias, const std::int8_t *fc2Weight) {
    alignas(64) std::array<std::uint8_t, L1> transformed{};
    constexpr int NumBlocks0 = L1 / 4;
    std::uint16_t nzBlocks[NumBlocks0 + 16];
    int nzCount = 0;

    const __m512i zero512 = _mm512_setzero_si512();
    const __m512i max127_512 = _mm512_set1_epi16(127);
    const __m512i packPerm = _mm512_setr_epi64(0, 2, 4, 6, 1, 3, 5, 7);
    __m128i base = _mm_setzero_si128();
    const __m128i inc8 = _mm_set1_epi16(8);

    // Fused pairwise activation (1536 -> 768 per perspective) + branchless NNZ LUT.
    const std::int16_t *sources[2] = {stmVal, oppVal};
    for (int p = 0; p < 2; ++p) {
        const std::int16_t *src = sources[p];
        std::uint8_t *dst = transformed.data() + p * L1Half;
        for (int j = 0; j < L1Half; j += 64) {
            const __m512i a0 = _mm512_min_epi16(
                _mm512_max_epi16(_mm512_load_si512(reinterpret_cast<const __m512i *>(src + j)), zero512),
                max127_512);
            const __m512i b0 = _mm512_min_epi16(
                _mm512_max_epi16(_mm512_load_si512(reinterpret_cast<const __m512i *>(src + j + L1Half)), zero512),
                max127_512);
            const __m512i prod0 = _mm512_srli_epi16(_mm512_mullo_epi16(a0, b0), 7);

            const __m512i a1 = _mm512_min_epi16(
                _mm512_max_epi16(_mm512_load_si512(reinterpret_cast<const __m512i *>(src + j + 32)), zero512),
                max127_512);
            const __m512i b1 = _mm512_min_epi16(
                _mm512_max_epi16(_mm512_load_si512(reinterpret_cast<const __m512i *>(src + j + 32 + L1Half)), zero512),
                max127_512);
            const __m512i prod1 = _mm512_srli_epi16(_mm512_mullo_epi16(a1, b1), 7);

            const __m512i packed = _mm512_permutexvar_epi64(
                packPerm, _mm512_packus_epi16(prod0, prod1));
            _mm512_store_si512(reinterpret_cast<__m512i *>(dst + j), packed);

            const unsigned mask16 =
                static_cast<unsigned>(_mm512_cmpneq_epi32_mask(packed, zero512));
            const unsigned maskLo = mask16 & 0xFFu;
            const unsigned maskHi = (mask16 >> 8) & 0xFFu;
            _mm_storeu_si128(
                reinterpret_cast<__m128i *>(nzBlocks + nzCount),
                _mm_add_epi16(base, _mm_load_si128(reinterpret_cast<const __m128i *>(
                                        kNnzTables.rows[maskLo].idx.data()))));
            nzCount += kNnzTables.counts[maskLo];
            base = _mm_add_epi16(base, inc8);
            _mm_storeu_si128(
                reinterpret_cast<__m128i *>(nzBlocks + nzCount),
                _mm_add_epi16(base, _mm_load_si128(reinterpret_cast<const __m128i *>(
                                        kNnzTables.rows[maskHi].idx.data()))));
            nzCount += kNnzTables.counts[maskHi];
            base = _mm_add_epi16(base, inc8);
        }
    }

    // Sparse fc0 (1536 -> 16) in a single __m512i, unrolled x2 with VNNI.
    const auto *inputs32 = reinterpret_cast<const std::uint32_t *>(transformed.data());
    __m512i accA = _mm512_load_si512(reinterpret_cast<const __m512i *>(fc0Bias));
    __m512i accB = zero512;
    int k = 0;
    for (; k + 1 < nzCount; k += 2) {
        const int b0 = nzBlocks[k];
        const int b1 = nzBlocks[k + 1];
        const __m512i in0 = _mm512_set1_epi32(static_cast<std::int32_t>(inputs32[b0]));
        const __m512i in1 = _mm512_set1_epi32(static_cast<std::int32_t>(inputs32[b1]));
        const __m512i w0 = _mm512_load_si512(
            reinterpret_cast<const __m512i *>(fc0WeightCol + b0 * (L2Padded * 4)));
        const __m512i w1 = _mm512_load_si512(
            reinterpret_cast<const __m512i *>(fc0WeightCol + b1 * (L2Padded * 4)));
        accA = _mm512_dpbusd_epi32(accA, in0, w0);
        accB = _mm512_dpbusd_epi32(accB, in1, w1);
    }
    __m512i acc = _mm512_add_epi32(accA, accB);
    if (k < nzCount) {
        const int b = nzBlocks[k];
        const __m512i in = _mm512_set1_epi32(static_cast<std::int32_t>(inputs32[b]));
        const __m512i w = _mm512_load_si512(
            reinterpret_cast<const __m512i *>(fc0WeightCol + b * (L2Padded * 4)));
        acc = _mm512_dpbusd_epi32(acc, in, w);
    }

    const std::int32_t skipVal =
        _mm_extract_epi32(_mm512_extracti32x4_epi32(acc, 3), 3);
    const std::int32_t fwdOut =
        static_cast<std::int32_t>((static_cast<std::int64_t>(skipVal) *
                                   (600 * OutputScale)) /
                                  (127 * (1 << WeightScaleBits)));

    // Vectorized bit-exact dual activation (SqrClippedReLU || ClippedReLU).
    const __m256i zero256 = _mm256_setzero_si256();
    const __m256i max127_256 = _mm256_set1_epi16(127);
    const __m256i fc0_16 = _mm512_cvtsepi32_epi16(acc);
    const __m256i sqr16 = _mm256_min_epi16(
        _mm256_srli_epi16(_mm256_mulhi_epi16(fc0_16, fc0_16), 3), max127_256);
    const __m256i lin16 = _mm256_min_epi16(
        _mm256_max_epi16(_mm256_srai_epi16(fc0_16, WeightScaleBits), zero256),
        max127_256);
    const __m256i dualPacked = _mm256_permute4x64_epi64(
        _mm256_packus_epi16(sqr16, lin16), 0xD8);
    const __m128i sqr8 = _mm256_castsi256_si128(dualPacked);
    const __m128i lin8 = _mm256_extracti128_si256(dualPacked, 1);
    const __m128i ac1Lo = _mm_or_si128(
        _mm_and_si128(sqr8, _mm_setr_epi32(-1, -1, -1, 0x00FFFFFF)),
        _mm_slli_si128(lin8, 15));
    const __m128i ac1Hi = _mm_and_si128(
        _mm_srli_si128(lin8, 1), _mm_setr_epi32(-1, -1, -1, 0x0000FFFF));

    // Layer 1 (32 -> 32) in two __m512i accumulators with VNNI.
    // Extract 32-bit blocks straight from SIMD registers (no stack bounce).
    const std::uint32_t ac1Blocks[8] = {
        static_cast<std::uint32_t>(_mm_cvtsi128_si32(ac1Lo)),
        static_cast<std::uint32_t>(_mm_extract_epi32(ac1Lo, 1)),
        static_cast<std::uint32_t>(_mm_extract_epi32(ac1Lo, 2)),
        static_cast<std::uint32_t>(_mm_extract_epi32(ac1Lo, 3)),
        static_cast<std::uint32_t>(_mm_cvtsi128_si32(ac1Hi)),
        static_cast<std::uint32_t>(_mm_extract_epi32(ac1Hi, 1)),
        static_cast<std::uint32_t>(_mm_extract_epi32(ac1Hi, 2)),
        static_cast<std::uint32_t>(_mm_extract_epi32(ac1Hi, 3)),
    };
    __m512i l1_0 = _mm512_load_si512(reinterpret_cast<const __m512i *>(fc1Bias));
    __m512i l1_1 = _mm512_load_si512(reinterpret_cast<const __m512i *>(fc1Bias + 16));
    constexpr int NumBlocks1 = L2Input / 4;
    for (int b = 0; b < NumBlocks1; ++b) {
        const std::uint32_t x = ac1Blocks[b];
        if (x == 0) {
            continue;
        }
        const __m512i in = _mm512_set1_epi32(static_cast<std::int32_t>(x));
        const std::int8_t *col = fc1WeightCol + b * (L3 * 4);
        l1_0 = _mm512_dpbusd_epi32(
            l1_0, in, _mm512_load_si512(reinterpret_cast<const __m512i *>(col)));
        l1_1 = _mm512_dpbusd_epi32(
            l1_1, in, _mm512_load_si512(reinterpret_cast<const __m512i *>(col + 64)));
    }

    const __m256i p16_0 = _mm256_min_epi16(
        _mm256_max_epi16(_mm512_cvtsepi32_epi16(_mm512_srai_epi32(l1_0, WeightScaleBits)), zero256),
        max127_256);
    const __m256i p16_1 = _mm256_min_epi16(
        _mm256_max_epi16(_mm512_cvtsepi32_epi16(_mm512_srai_epi32(l1_1, WeightScaleBits)), zero256),
        max127_256);
    const __m256i ac2Vec = _mm256_permute4x64_epi64(
        _mm256_packus_epi16(p16_0, p16_1), 0xD8);

    // Layer 2 (32 -> 1) with AVX512VL + VNNI.
    const __m256i w2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fc2Weight));
    const __m256i prod2 = _mm256_dpbusd_epi32(zero256, ac2Vec, w2);
    const __m128i lo = _mm256_castsi256_si128(prod2);
    const __m128i hi = _mm256_extracti128_si256(prod2, 1);
    __m128i s = _mm_add_epi32(lo, hi);
    s = _mm_hadd_epi32(s, s);
    s = _mm_hadd_epi32(s, s);
    const std::int32_t fc2Out = fc2Bias + _mm_cvtsi128_si32(s);

    return fc2Out + fwdOut;
}

NNUE_TARGET_AVX512 std::int32_t forwardNetworkAvx512(
    const std::int16_t *stmVal, const std::int16_t *oppVal,
    const std::int32_t *fc0Bias, const std::int8_t *fc0WeightCol,
    const std::int32_t *fc1Bias, const std::int8_t *fc1WeightCol,
    std::int32_t fc2Bias, const std::int8_t *fc2Weight) {
    alignas(64) std::array<std::uint8_t, L1> transformed{};
    constexpr int NumBlocks0 = L1 / 4;
    std::uint16_t nzBlocks[NumBlocks0 + 16];
    int nzCount = 0;

    const __m512i zero512 = _mm512_setzero_si512();
    const __m512i max127_512 = _mm512_set1_epi16(127);
    const __m512i ones512 = _mm512_set1_epi16(1);
    const __m512i packPerm = _mm512_setr_epi64(0, 2, 4, 6, 1, 3, 5, 7);
    __m128i base = _mm_setzero_si128();
    const __m128i inc8 = _mm_set1_epi16(8);

    const std::int16_t *sources[2] = {stmVal, oppVal};
    for (int p = 0; p < 2; ++p) {
        const std::int16_t *src = sources[p];
        std::uint8_t *dst = transformed.data() + p * L1Half;
        for (int j = 0; j < L1Half; j += 64) {
            const __m512i a0 = _mm512_min_epi16(
                _mm512_max_epi16(_mm512_load_si512(reinterpret_cast<const __m512i *>(src + j)), zero512),
                max127_512);
            const __m512i b0 = _mm512_min_epi16(
                _mm512_max_epi16(_mm512_load_si512(reinterpret_cast<const __m512i *>(src + j + L1Half)), zero512),
                max127_512);
            const __m512i prod0 = _mm512_srli_epi16(_mm512_mullo_epi16(a0, b0), 7);

            const __m512i a1 = _mm512_min_epi16(
                _mm512_max_epi16(_mm512_load_si512(reinterpret_cast<const __m512i *>(src + j + 32)), zero512),
                max127_512);
            const __m512i b1 = _mm512_min_epi16(
                _mm512_max_epi16(_mm512_load_si512(reinterpret_cast<const __m512i *>(src + j + 32 + L1Half)), zero512),
                max127_512);
            const __m512i prod1 = _mm512_srli_epi16(_mm512_mullo_epi16(a1, b1), 7);

            const __m512i packed = _mm512_permutexvar_epi64(
                packPerm, _mm512_packus_epi16(prod0, prod1));
            _mm512_store_si512(reinterpret_cast<__m512i *>(dst + j), packed);

            const unsigned mask16 =
                static_cast<unsigned>(_mm512_cmpneq_epi32_mask(packed, zero512));
            const unsigned maskLo = mask16 & 0xFFu;
            const unsigned maskHi = (mask16 >> 8) & 0xFFu;
            _mm_storeu_si128(
                reinterpret_cast<__m128i *>(nzBlocks + nzCount),
                _mm_add_epi16(base, _mm_load_si128(reinterpret_cast<const __m128i *>(
                                        kNnzTables.rows[maskLo].idx.data()))));
            nzCount += kNnzTables.counts[maskLo];
            base = _mm_add_epi16(base, inc8);
            _mm_storeu_si128(
                reinterpret_cast<__m128i *>(nzBlocks + nzCount),
                _mm_add_epi16(base, _mm_load_si128(reinterpret_cast<const __m128i *>(
                                        kNnzTables.rows[maskHi].idx.data()))));
            nzCount += kNnzTables.counts[maskHi];
            base = _mm_add_epi16(base, inc8);
        }
    }

    const auto *inputs32 = reinterpret_cast<const std::uint32_t *>(transformed.data());
    __m512i accA = _mm512_load_si512(reinterpret_cast<const __m512i *>(fc0Bias));
    __m512i accB = zero512;
    int k = 0;
    for (; k + 1 < nzCount; k += 2) {
        const int b0 = nzBlocks[k];
        const int b1 = nzBlocks[k + 1];
        const __m512i in0 = _mm512_set1_epi32(static_cast<std::int32_t>(inputs32[b0]));
        const __m512i in1 = _mm512_set1_epi32(static_cast<std::int32_t>(inputs32[b1]));
        const __m512i w0 = _mm512_load_si512(
            reinterpret_cast<const __m512i *>(fc0WeightCol + b0 * (L2Padded * 4)));
        const __m512i w1 = _mm512_load_si512(
            reinterpret_cast<const __m512i *>(fc0WeightCol + b1 * (L2Padded * 4)));
        accA = _mm512_add_epi32(accA, _mm512_madd_epi16(_mm512_maddubs_epi16(in0, w0), ones512));
        accB = _mm512_add_epi32(accB, _mm512_madd_epi16(_mm512_maddubs_epi16(in1, w1), ones512));
    }
    __m512i acc = _mm512_add_epi32(accA, accB);
    if (k < nzCount) {
        const int b = nzBlocks[k];
        const __m512i in = _mm512_set1_epi32(static_cast<std::int32_t>(inputs32[b]));
        const __m512i w = _mm512_load_si512(
            reinterpret_cast<const __m512i *>(fc0WeightCol + b * (L2Padded * 4)));
        acc = _mm512_add_epi32(acc, _mm512_madd_epi16(_mm512_maddubs_epi16(in, w), ones512));
    }

    const std::int32_t skipVal =
        _mm_extract_epi32(_mm512_extracti32x4_epi32(acc, 3), 3);
    const std::int32_t fwdOut =
        static_cast<std::int32_t>((static_cast<std::int64_t>(skipVal) *
                                   (600 * OutputScale)) /
                                  (127 * (1 << WeightScaleBits)));

    const __m256i zero256 = _mm256_setzero_si256();
    const __m256i max127_256 = _mm256_set1_epi16(127);
    const __m256i ones256 = _mm256_set1_epi16(1);
    const __m256i fc0_16 = _mm512_cvtsepi32_epi16(acc);
    const __m256i sqr16 = _mm256_min_epi16(
        _mm256_srli_epi16(_mm256_mulhi_epi16(fc0_16, fc0_16), 3), max127_256);
    const __m256i lin16 = _mm256_min_epi16(
        _mm256_max_epi16(_mm256_srai_epi16(fc0_16, WeightScaleBits), zero256),
        max127_256);
    const __m256i dualPacked = _mm256_permute4x64_epi64(
        _mm256_packus_epi16(sqr16, lin16), 0xD8);
    const __m128i sqr8 = _mm256_castsi256_si128(dualPacked);
    const __m128i lin8 = _mm256_extracti128_si256(dualPacked, 1);
    const __m128i ac1Lo = _mm_or_si128(
        _mm_and_si128(sqr8, _mm_setr_epi32(-1, -1, -1, 0x00FFFFFF)),
        _mm_slli_si128(lin8, 15));
    const __m128i ac1Hi = _mm_and_si128(
        _mm_srli_si128(lin8, 1), _mm_setr_epi32(-1, -1, -1, 0x0000FFFF));

    // Extract 32-bit blocks straight from SIMD registers (no stack bounce).
    const std::uint32_t ac1Blocks[8] = {
        static_cast<std::uint32_t>(_mm_cvtsi128_si32(ac1Lo)),
        static_cast<std::uint32_t>(_mm_extract_epi32(ac1Lo, 1)),
        static_cast<std::uint32_t>(_mm_extract_epi32(ac1Lo, 2)),
        static_cast<std::uint32_t>(_mm_extract_epi32(ac1Lo, 3)),
        static_cast<std::uint32_t>(_mm_cvtsi128_si32(ac1Hi)),
        static_cast<std::uint32_t>(_mm_extract_epi32(ac1Hi, 1)),
        static_cast<std::uint32_t>(_mm_extract_epi32(ac1Hi, 2)),
        static_cast<std::uint32_t>(_mm_extract_epi32(ac1Hi, 3)),
    };
    __m512i l1_0 = _mm512_load_si512(reinterpret_cast<const __m512i *>(fc1Bias));
    __m512i l1_1 = _mm512_load_si512(reinterpret_cast<const __m512i *>(fc1Bias + 16));
    constexpr int NumBlocks1 = L2Input / 4;
    for (int b = 0; b < NumBlocks1; ++b) {
        const std::uint32_t x = ac1Blocks[b];
        if (x == 0) {
            continue;
        }
        const __m512i in = _mm512_set1_epi32(static_cast<std::int32_t>(x));
        const std::int8_t *col = fc1WeightCol + b * (L3 * 4);
        l1_0 = _mm512_add_epi32(
            l1_0, _mm512_madd_epi16(
                      _mm512_maddubs_epi16(in, _mm512_load_si512(reinterpret_cast<const __m512i *>(col))),
                      ones512));
        l1_1 = _mm512_add_epi32(
            l1_1, _mm512_madd_epi16(
                      _mm512_maddubs_epi16(in, _mm512_load_si512(reinterpret_cast<const __m512i *>(col + 64))),
                      ones512));
    }

    const __m256i p16_0 = _mm256_min_epi16(
        _mm256_max_epi16(_mm512_cvtsepi32_epi16(_mm512_srai_epi32(l1_0, WeightScaleBits)), zero256),
        max127_256);
    const __m256i p16_1 = _mm256_min_epi16(
        _mm256_max_epi16(_mm512_cvtsepi32_epi16(_mm512_srai_epi32(l1_1, WeightScaleBits)), zero256),
        max127_256);
    const __m256i ac2Vec = _mm256_permute4x64_epi64(
        _mm256_packus_epi16(p16_0, p16_1), 0xD8);

    const __m256i w2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fc2Weight));
    const __m256i prod2 = _mm256_madd_epi16(_mm256_maddubs_epi16(ac2Vec, w2), ones256);
    const __m128i lo = _mm256_castsi256_si128(prod2);
    const __m128i hi = _mm256_extracti128_si256(prod2, 1);
    __m128i s = _mm_add_epi32(lo, hi);
    s = _mm_hadd_epi32(s, s);
    s = _mm_hadd_epi32(s, s);
    const std::int32_t fc2Out = fc2Bias + _mm_cvtsi128_si32(s);

    return fc2Out + fwdOut;
}

// ---------------------------------------------------------------------------
// x86_64 AVX2 kernels (target("avx2") — must NOT be inline into baseline).
// ---------------------------------------------------------------------------

NNUE_TARGET_AVX2 void applyDeltaAvx2(
    const std::int16_t *srcVal, const std::int32_t *srcPsqt,
    std::int16_t *dstVal, std::int32_t *dstPsqt,
    const std::int16_t *const *subW, const std::int32_t *const *subP, int subCount,
    const std::int16_t *const *addW, const std::int32_t *const *addP, int addCount,
    std::int16_t *dst2Val = nullptr, std::int32_t *dst2Psqt = nullptr) {
    if (dst2Val == nullptr && subCount == 1 && addCount == 1) {
        // Hot path (~70% of calls): quiet move (1 sub, 1 add), 8 YMM regs/iter.
        const std::int16_t *s0 = subW[0];
        const std::int16_t *a0 = addW[0];
        for (int j = 0; j < L1; j += 128) {
            __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 0));
            __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 16));
            __m256i v2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 32));
            __m256i v3 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 48));
            __m256i v4 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 64));
            __m256i v5 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 80));
            __m256i v6 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 96));
            __m256i v7 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 112));
            v0 = _mm256_sub_epi16(v0, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 0)));
            v1 = _mm256_sub_epi16(v1, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 16)));
            v2 = _mm256_sub_epi16(v2, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 32)));
            v3 = _mm256_sub_epi16(v3, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 48)));
            v4 = _mm256_sub_epi16(v4, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 64)));
            v5 = _mm256_sub_epi16(v5, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 80)));
            v6 = _mm256_sub_epi16(v6, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 96)));
            v7 = _mm256_sub_epi16(v7, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 112)));
            v0 = _mm256_add_epi16(v0, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 0)));
            v1 = _mm256_add_epi16(v1, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 16)));
            v2 = _mm256_add_epi16(v2, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 32)));
            v3 = _mm256_add_epi16(v3, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 48)));
            v4 = _mm256_add_epi16(v4, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 64)));
            v5 = _mm256_add_epi16(v5, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 80)));
            v6 = _mm256_add_epi16(v6, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 96)));
            v7 = _mm256_add_epi16(v7, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 112)));
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 0), v0);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 16), v1);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 32), v2);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 48), v3);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 64), v4);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 80), v5);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 96), v6);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 112), v7);
        }
        __m256i p = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcPsqt));
        p = _mm256_sub_epi32(p, _mm256_load_si256(reinterpret_cast<const __m256i *>(subP[0])));
        p = _mm256_add_epi32(p, _mm256_load_si256(reinterpret_cast<const __m256i *>(addP[0])));
        _mm256_store_si256(reinterpret_cast<__m256i *>(dstPsqt), p);
        return;
    }
    if (dst2Val == nullptr && subCount == 2 && addCount == 1) {
        // Hot path (~25% of calls): capture (2 subs, 1 add), 8 YMM regs/iter.
        const std::int16_t *s0 = subW[0];
        const std::int16_t *s1 = subW[1];
        const std::int16_t *a0 = addW[0];
        for (int j = 0; j < L1; j += 128) {
            __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 0));
            __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 16));
            __m256i v2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 32));
            __m256i v3 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 48));
            __m256i v4 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 64));
            __m256i v5 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 80));
            __m256i v6 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 96));
            __m256i v7 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 112));
            v0 = _mm256_sub_epi16(v0, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 0)));
            v1 = _mm256_sub_epi16(v1, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 16)));
            v2 = _mm256_sub_epi16(v2, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 32)));
            v3 = _mm256_sub_epi16(v3, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 48)));
            v4 = _mm256_sub_epi16(v4, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 64)));
            v5 = _mm256_sub_epi16(v5, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 80)));
            v6 = _mm256_sub_epi16(v6, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 96)));
            v7 = _mm256_sub_epi16(v7, _mm256_load_si256(reinterpret_cast<const __m256i *>(s0 + j + 112)));
            v0 = _mm256_sub_epi16(v0, _mm256_load_si256(reinterpret_cast<const __m256i *>(s1 + j + 0)));
            v1 = _mm256_sub_epi16(v1, _mm256_load_si256(reinterpret_cast<const __m256i *>(s1 + j + 16)));
            v2 = _mm256_sub_epi16(v2, _mm256_load_si256(reinterpret_cast<const __m256i *>(s1 + j + 32)));
            v3 = _mm256_sub_epi16(v3, _mm256_load_si256(reinterpret_cast<const __m256i *>(s1 + j + 48)));
            v4 = _mm256_sub_epi16(v4, _mm256_load_si256(reinterpret_cast<const __m256i *>(s1 + j + 64)));
            v5 = _mm256_sub_epi16(v5, _mm256_load_si256(reinterpret_cast<const __m256i *>(s1 + j + 80)));
            v6 = _mm256_sub_epi16(v6, _mm256_load_si256(reinterpret_cast<const __m256i *>(s1 + j + 96)));
            v7 = _mm256_sub_epi16(v7, _mm256_load_si256(reinterpret_cast<const __m256i *>(s1 + j + 112)));
            v0 = _mm256_add_epi16(v0, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 0)));
            v1 = _mm256_add_epi16(v1, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 16)));
            v2 = _mm256_add_epi16(v2, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 32)));
            v3 = _mm256_add_epi16(v3, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 48)));
            v4 = _mm256_add_epi16(v4, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 64)));
            v5 = _mm256_add_epi16(v5, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 80)));
            v6 = _mm256_add_epi16(v6, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 96)));
            v7 = _mm256_add_epi16(v7, _mm256_load_si256(reinterpret_cast<const __m256i *>(a0 + j + 112)));
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 0), v0);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 16), v1);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 32), v2);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 48), v3);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 64), v4);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 80), v5);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 96), v6);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 112), v7);
        }
        __m256i p = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcPsqt));
        p = _mm256_sub_epi32(p, _mm256_load_si256(reinterpret_cast<const __m256i *>(subP[0])));
        p = _mm256_sub_epi32(p, _mm256_load_si256(reinterpret_cast<const __m256i *>(subP[1])));
        p = _mm256_add_epi32(p, _mm256_load_si256(reinterpret_cast<const __m256i *>(addP[0])));
        _mm256_store_si256(reinterpret_cast<__m256i *>(dstPsqt), p);
        return;
    }
    if (subCount + addCount <= 8) {
        for (int j = 0; j < L1; j += 64) {
            __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j));
            __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 16));
            __m256i v2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 32));
            __m256i v3 = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcVal + j + 48));
            for (int s = 0; s < subCount; ++s) {
                const std::int16_t *w = subW[s] + j;
                v0 = _mm256_sub_epi16(v0, _mm256_load_si256(reinterpret_cast<const __m256i *>(w)));
                v1 = _mm256_sub_epi16(v1, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 16)));
                v2 = _mm256_sub_epi16(v2, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 32)));
                v3 = _mm256_sub_epi16(v3, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 48)));
            }
            for (int a = 0; a < addCount; ++a) {
                const std::int16_t *w = addW[a] + j;
                v0 = _mm256_add_epi16(v0, _mm256_load_si256(reinterpret_cast<const __m256i *>(w)));
                v1 = _mm256_add_epi16(v1, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 16)));
                v2 = _mm256_add_epi16(v2, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 32)));
                v3 = _mm256_add_epi16(v3, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 48)));
            }
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j), v0);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 16), v1);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 32), v2);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 48), v3);
            if (dst2Val != nullptr) {
                _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j), v0);
                _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j + 16), v1);
                _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j + 32), v2);
                _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j + 48), v3);
            }
        }
    } else {
        const std::int16_t *inVal = srcVal;
        for (int offset = 0; offset < subCount; offset += 4) {
            const int tk = std::min(subCount - offset, 4);
            const bool writeDual =
                dst2Val != nullptr && addCount == 0 && (offset + 4 >= subCount);
            for (int j = 0; j < L1; j += 64) {
                __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(inVal + j));
                __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(inVal + j + 16));
                __m256i v2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(inVal + j + 32));
                __m256i v3 = _mm256_load_si256(reinterpret_cast<const __m256i *>(inVal + j + 48));
                for (int k = 0; k < tk; ++k) {
                    const std::int16_t *w = subW[offset + k] + j;
                    v0 = _mm256_sub_epi16(v0, _mm256_load_si256(reinterpret_cast<const __m256i *>(w)));
                    v1 = _mm256_sub_epi16(v1, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 16)));
                    v2 = _mm256_sub_epi16(v2, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 32)));
                    v3 = _mm256_sub_epi16(v3, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 48)));
                }
                _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j), v0);
                _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 16), v1);
                _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 32), v2);
                _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 48), v3);
                if (writeDual) {
                    _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j), v0);
                    _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j + 16), v1);
                    _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j + 32), v2);
                    _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j + 48), v3);
                }
            }
            inVal = dstVal;
        }
        for (int offset = 0; offset < addCount; offset += 4) {
            const int tk = std::min(addCount - offset, 4);
            const bool writeDual =
                dst2Val != nullptr && (offset + 4 >= addCount);
            for (int j = 0; j < L1; j += 64) {
                __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(inVal + j));
                __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(inVal + j + 16));
                __m256i v2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(inVal + j + 32));
                __m256i v3 = _mm256_load_si256(reinterpret_cast<const __m256i *>(inVal + j + 48));
                for (int k = 0; k < tk; ++k) {
                    const std::int16_t *w = addW[offset + k] + j;
                    v0 = _mm256_add_epi16(v0, _mm256_load_si256(reinterpret_cast<const __m256i *>(w)));
                    v1 = _mm256_add_epi16(v1, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 16)));
                    v2 = _mm256_add_epi16(v2, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 32)));
                    v3 = _mm256_add_epi16(v3, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 48)));
                }
                _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j), v0);
                _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 16), v1);
                _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 32), v2);
                _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 48), v3);
                if (writeDual) {
                    _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j), v0);
                    _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j + 16), v1);
                    _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j + 32), v2);
                    _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j + 48), v3);
                }
            }
            inVal = dstVal;
        }
    }

    __m256i p = _mm256_load_si256(reinterpret_cast<const __m256i *>(srcPsqt));
    for (int s = 0; s < subCount; ++s) {
        p = _mm256_sub_epi32(
            p, _mm256_load_si256(reinterpret_cast<const __m256i *>(subP[s])));
    }
    for (int a = 0; a < addCount; ++a) {
        p = _mm256_add_epi32(
            p, _mm256_load_si256(reinterpret_cast<const __m256i *>(addP[a])));
    }
    _mm256_store_si256(reinterpret_cast<__m256i *>(dstPsqt), p);
    if (dst2Psqt != nullptr) {
        _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Psqt), p);
    }
}

NNUE_TARGET_AVX2 void accumulateFeaturesAvx2(
    const std::int16_t *baseVal, std::int16_t *dstVal, std::int32_t *dstPsqt,
    const std::int16_t *const *addW, const std::int32_t *const *addP, int addCount,
    std::int16_t *dst2Val = nullptr, std::int32_t *dst2Psqt = nullptr) {
    if (addCount == 0) {
        if (baseVal != dstVal) {
            std::memcpy(dstVal, baseVal, sizeof(std::int16_t) * L1);
        }
        if (dst2Val != nullptr) {
            std::memcpy(dst2Val, baseVal, sizeof(std::int16_t) * L1);
        }
        const __m256i z = _mm256_setzero_si256();
        _mm256_store_si256(reinterpret_cast<__m256i *>(dstPsqt), z);
        if (dst2Psqt != nullptr) {
            _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Psqt), z);
        }
        return;
    }

    const std::int16_t *inVal = baseVal;
    for (int offset = 0; offset < addCount; offset += 4) {
        const int tk = std::min(addCount - offset, 4);
        const bool writeDual = dst2Val != nullptr && (offset + 4 >= addCount);
        for (int j = 0; j < L1; j += 64) {
            __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(inVal + j));
            __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(inVal + j + 16));
            __m256i v2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(inVal + j + 32));
            __m256i v3 = _mm256_load_si256(reinterpret_cast<const __m256i *>(inVal + j + 48));
            for (int k = 0; k < tk; ++k) {
                const std::int16_t *w = addW[offset + k] + j;
                v0 = _mm256_add_epi16(v0, _mm256_load_si256(reinterpret_cast<const __m256i *>(w)));
                v1 = _mm256_add_epi16(v1, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 16)));
                v2 = _mm256_add_epi16(v2, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 32)));
                v3 = _mm256_add_epi16(v3, _mm256_load_si256(reinterpret_cast<const __m256i *>(w + 48)));
            }
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j), v0);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 16), v1);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 32), v2);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dstVal + j + 48), v3);
            if (writeDual) {
                _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j), v0);
                _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j + 16), v1);
                _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j + 32), v2);
                _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Val + j + 48), v3);
            }
        }
        inVal = dstVal;
    }

    __m256i p = _mm256_setzero_si256();
    for (int a = 0; a < addCount; ++a) {
        p = _mm256_add_epi32(
            p, _mm256_load_si256(reinterpret_cast<const __m256i *>(addP[a])));
    }
    _mm256_store_si256(reinterpret_cast<__m256i *>(dstPsqt), p);
    if (dst2Psqt != nullptr) {
        _mm256_store_si256(reinterpret_cast<__m256i *>(dst2Psqt), p);
    }
}

NNUE_TARGET_AVX2 std::int32_t forwardNetworkAvx2(
    const std::int16_t *stmVal, const std::int16_t *oppVal,
    const std::int32_t *fc0Bias, const std::int8_t *fc0WeightCol,
    const std::int32_t *fc1Bias, const std::int8_t *fc1WeightCol,
    std::int32_t fc2Bias, const std::int8_t *fc2Weight) {
    // Every byte of `transformed` is overwritten by the activation loop below;
    // omit zero-initialization to avoid a dead 1536-byte memset per eval.
    alignas(64) std::array<std::uint8_t, L1> transformed;
    constexpr int NumBlocks0 = L1 / 4;
    std::uint16_t nzBlocks[NumBlocks0 + 8];
    int nzCount = 0;

    const __m256i zero = _mm256_setzero_si256();
    const __m256i max127 = _mm256_set1_epi16(127);
    __m128i base = _mm_setzero_si128();
    const __m128i inc8 = _mm_set1_epi16(8);

    // Fused pairwise clipped activation (1536 -> 768 per perspective) +
    // branchless 8-bit LUT NNZ collection in one pass over `transformed`.
    const std::int16_t *sources[2] = {stmVal, oppVal};
    for (int p = 0; p < 2; ++p) {
        const std::int16_t *src = sources[p];
        std::uint8_t *dst = transformed.data() + p * L1Half;
        for (int j = 0; j < L1Half; j += 32) {
            const __m256i a0 = _mm256_min_epi16(
                _mm256_max_epi16(_mm256_load_si256(reinterpret_cast<const __m256i *>(src + j)), zero),
                max127);
            const __m256i b0 = _mm256_min_epi16(
                _mm256_max_epi16(_mm256_load_si256(reinterpret_cast<const __m256i *>(src + j + L1Half)), zero),
                max127);
            const __m256i prod0 = _mm256_srli_epi16(_mm256_mullo_epi16(a0, b0), 7);

            const __m256i a1 = _mm256_min_epi16(
                _mm256_max_epi16(_mm256_load_si256(reinterpret_cast<const __m256i *>(src + j + 16)), zero),
                max127);
            const __m256i b1 = _mm256_min_epi16(
                _mm256_max_epi16(_mm256_load_si256(reinterpret_cast<const __m256i *>(src + j + 16 + L1Half)), zero),
                max127);
            const __m256i prod1 = _mm256_srli_epi16(_mm256_mullo_epi16(a1, b1), 7);

            const __m256i packed = _mm256_permute4x64_epi64(
                _mm256_packus_epi16(prod0, prod1), 0xD8);
            _mm256_store_si256(reinterpret_cast<__m256i *>(dst + j), packed);

            const __m256i isZero = _mm256_cmpeq_epi32(packed, zero);
            const unsigned mask =
                static_cast<unsigned>(~_mm256_movemask_ps(_mm256_castsi256_ps(isZero))) &
                0xFFu;
            _mm_storeu_si128(
                reinterpret_cast<__m128i *>(nzBlocks + nzCount),
                _mm_add_epi16(base, _mm_load_si128(reinterpret_cast<const __m128i *>(
                                        kNnzTables.rows[mask].idx.data()))));
            nzCount += kNnzTables.counts[mask];
            base = _mm_add_epi16(base, inc8);
        }
    }

    // Sparse fc0: 1536 -> 16 neurons, unrolled x4 with four accumulator chains.
    const auto *inputs32 = reinterpret_cast<const std::uint32_t *>(transformed.data());
    __m256i acc0a = _mm256_load_si256(reinterpret_cast<const __m256i *>(fc0Bias));
    __m256i acc1a = _mm256_load_si256(reinterpret_cast<const __m256i *>(fc0Bias + 8));
    __m256i acc0b = zero;
    __m256i acc1b = zero;
    __m256i acc0c = zero;
    __m256i acc1c = zero;
    __m256i acc0d = zero;
    __m256i acc1d = zero;
    const __m256i ones = _mm256_set1_epi16(1);

    int k = 0;
    for (; k + 3 < nzCount; k += 4) {
        const std::size_t b0 = nzBlocks[k];
        const std::size_t b1 = nzBlocks[k + 1];
        const std::size_t b2 = nzBlocks[k + 2];
        const std::size_t b3 = nzBlocks[k + 3];
        const __m256i in0 = _mm256_set1_epi32(static_cast<std::int32_t>(inputs32[b0]));
        const __m256i in1 = _mm256_set1_epi32(static_cast<std::int32_t>(inputs32[b1]));
        const __m256i in2 = _mm256_set1_epi32(static_cast<std::int32_t>(inputs32[b2]));
        const __m256i in3 = _mm256_set1_epi32(static_cast<std::int32_t>(inputs32[b3]));
        const std::int8_t *col0 = fc0WeightCol + b0 * (L2Padded * 4);
        const std::int8_t *col1 = fc0WeightCol + b1 * (L2Padded * 4);
        const std::int8_t *col2 = fc0WeightCol + b2 * (L2Padded * 4);
        const std::int8_t *col3 = fc0WeightCol + b3 * (L2Padded * 4);
        acc0a = _mm256_add_epi32(acc0a, _mm256_madd_epi16(_mm256_maddubs_epi16(in0, _mm256_load_si256(reinterpret_cast<const __m256i *>(col0))), ones));
        acc1a = _mm256_add_epi32(acc1a, _mm256_madd_epi16(_mm256_maddubs_epi16(in0, _mm256_load_si256(reinterpret_cast<const __m256i *>(col0 + 32))), ones));
        acc0b = _mm256_add_epi32(acc0b, _mm256_madd_epi16(_mm256_maddubs_epi16(in1, _mm256_load_si256(reinterpret_cast<const __m256i *>(col1))), ones));
        acc1b = _mm256_add_epi32(acc1b, _mm256_madd_epi16(_mm256_maddubs_epi16(in1, _mm256_load_si256(reinterpret_cast<const __m256i *>(col1 + 32))), ones));
        acc0c = _mm256_add_epi32(acc0c, _mm256_madd_epi16(_mm256_maddubs_epi16(in2, _mm256_load_si256(reinterpret_cast<const __m256i *>(col2))), ones));
        acc1c = _mm256_add_epi32(acc1c, _mm256_madd_epi16(_mm256_maddubs_epi16(in2, _mm256_load_si256(reinterpret_cast<const __m256i *>(col2 + 32))), ones));
        acc0d = _mm256_add_epi32(acc0d, _mm256_madd_epi16(_mm256_maddubs_epi16(in3, _mm256_load_si256(reinterpret_cast<const __m256i *>(col3))), ones));
        acc1d = _mm256_add_epi32(acc1d, _mm256_madd_epi16(_mm256_maddubs_epi16(in3, _mm256_load_si256(reinterpret_cast<const __m256i *>(col3 + 32))), ones));
    }
    __m256i acc0 = _mm256_add_epi32(_mm256_add_epi32(acc0a, acc0b), _mm256_add_epi32(acc0c, acc0d));
    __m256i acc1 = _mm256_add_epi32(_mm256_add_epi32(acc1a, acc1b), _mm256_add_epi32(acc1c, acc1d));
    for (; k < nzCount; ++k) {
        const std::size_t b = nzBlocks[k];
        const __m256i in = _mm256_set1_epi32(static_cast<std::int32_t>(inputs32[b]));
        const std::int8_t *col = fc0WeightCol + b * (L2Padded * 4);
        acc0 = _mm256_add_epi32(
            acc0, _mm256_madd_epi16(
                      _mm256_maddubs_epi16(in, _mm256_load_si256(reinterpret_cast<const __m256i *>(col))),
                      ones));
        acc1 = _mm256_add_epi32(
            acc1, _mm256_madd_epi16(
                      _mm256_maddubs_epi16(in, _mm256_load_si256(reinterpret_cast<const __m256i *>(col + 32))),
                      ones));
    }

    const std::int32_t skipVal =
        _mm_extract_epi32(_mm256_extracti128_si256(acc1, 1), 3);
    const std::int32_t fwdOut =
        static_cast<std::int32_t>((static_cast<std::int64_t>(skipVal) *
                                   (600 * OutputScale)) /
                                  (127 * (1 << WeightScaleBits)));

    // Vectorized bit-exact dual activation (SqrClippedReLU || ClippedReLU).
    const __m256i fc0_16 =
        _mm256_permute4x64_epi64(_mm256_packs_epi32(acc0, acc1), 0xD8);
    const __m256i sqr16 = _mm256_min_epi16(
        _mm256_srli_epi16(_mm256_mulhi_epi16(fc0_16, fc0_16), 3), max127);
    const __m256i lin16 = _mm256_min_epi16(
        _mm256_max_epi16(_mm256_srai_epi16(fc0_16, WeightScaleBits), zero),
        max127);
    const __m256i dualPacked =
        _mm256_permute4x64_epi64(_mm256_packus_epi16(sqr16, lin16), 0xD8);
    const __m128i sqr8 = _mm256_castsi256_si128(dualPacked);
    const __m128i lin8 = _mm256_extracti128_si256(dualPacked, 1);
    const __m128i ac1Lo = _mm_or_si128(
        _mm_and_si128(sqr8, _mm_setr_epi32(-1, -1, -1, 0x00FFFFFF)),
        _mm_slli_si128(lin8, 15));
    const __m128i ac1Hi = _mm_and_si128(
        _mm_srli_si128(lin8, 1), _mm_setr_epi32(-1, -1, -1, 0x0000FFFF));

    // Layer 1 (32 -> 32) using column-packed weights (4x __m256i = 32 neurons).
    // Broadcast each 32-bit block directly from SIMD registers (no stack bounce)
    // and keep all 8 dense blocks branchless to avoid misprediction stalls.
    __m256i l1_0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fc1Bias));
    __m256i l1_1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fc1Bias + 8));
    __m256i l1_2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fc1Bias + 16));
    __m256i l1_3 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fc1Bias + 24));

    const __m256i inBlocks[8] = {
        _mm256_broadcastd_epi32(ac1Lo),
        _mm256_broadcastd_epi32(_mm_shuffle_epi32(ac1Lo, _MM_SHUFFLE(1, 1, 1, 1))),
        _mm256_broadcastd_epi32(_mm_shuffle_epi32(ac1Lo, _MM_SHUFFLE(2, 2, 2, 2))),
        _mm256_broadcastd_epi32(_mm_shuffle_epi32(ac1Lo, _MM_SHUFFLE(3, 3, 3, 3))),
        _mm256_broadcastd_epi32(ac1Hi),
        _mm256_broadcastd_epi32(_mm_shuffle_epi32(ac1Hi, _MM_SHUFFLE(1, 1, 1, 1))),
        _mm256_broadcastd_epi32(_mm_shuffle_epi32(ac1Hi, _MM_SHUFFLE(2, 2, 2, 2))),
        _mm256_broadcastd_epi32(_mm_shuffle_epi32(ac1Hi, _MM_SHUFFLE(3, 3, 3, 3))),
    };
    constexpr int NumBlocks1 = L2Input / 4;
    for (int b = 0; b < NumBlocks1; ++b) {
        const __m256i in = inBlocks[b];
        const std::int8_t *col = fc1WeightCol + b * (L3 * 4);
        l1_0 = _mm256_add_epi32(l1_0, _mm256_madd_epi16(_mm256_maddubs_epi16(in, _mm256_load_si256(reinterpret_cast<const __m256i *>(col + 0))), ones));
        l1_1 = _mm256_add_epi32(l1_1, _mm256_madd_epi16(_mm256_maddubs_epi16(in, _mm256_load_si256(reinterpret_cast<const __m256i *>(col + 32))), ones));
        l1_2 = _mm256_add_epi32(l1_2, _mm256_madd_epi16(_mm256_maddubs_epi16(in, _mm256_load_si256(reinterpret_cast<const __m256i *>(col + 64))), ones));
        l1_3 = _mm256_add_epi32(l1_3, _mm256_madd_epi16(_mm256_maddubs_epi16(in, _mm256_load_si256(reinterpret_cast<const __m256i *>(col + 96))), ones));
    }

    // Shift >> 6, clamp [0, 127], and pack 32 int32s -> 32 uint8s in one __m256i.
    l1_0 = _mm256_srai_epi32(l1_0, WeightScaleBits);
    l1_1 = _mm256_srai_epi32(l1_1, WeightScaleBits);
    l1_2 = _mm256_srai_epi32(l1_2, WeightScaleBits);
    l1_3 = _mm256_srai_epi32(l1_3, WeightScaleBits);
    const __m256i p16_0 = _mm256_min_epi16(_mm256_max_epi16(_mm256_packs_epi32(l1_0, l1_1), zero), max127);
    const __m256i p16_1 = _mm256_min_epi16(_mm256_max_epi16(_mm256_packs_epi32(l1_2, l1_3), zero), max127);
    const __m256i packed16 = _mm256_packus_epi16(p16_0, p16_1);
    const __m256i ac2Vec = _mm256_permutevar8x32_epi32(
        packed16, _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7));

    // Layer 2 (32 -> 1).
    const __m256i w2 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fc2Weight));
    const __m256i prod2 = _mm256_madd_epi16(_mm256_maddubs_epi16(ac2Vec, w2), ones);
    const __m128i lo = _mm256_castsi256_si128(prod2);
    const __m128i hi = _mm256_extracti128_si256(prod2, 1);
    __m128i s = _mm_add_epi32(lo, hi);
    s = _mm_hadd_epi32(s, s);
    s = _mm_hadd_epi32(s, s);
    const std::int32_t fc2Out = fc2Bias + _mm_cvtsi128_si32(s);

    return fc2Out + fwdOut;
}

// ---------------------------------------------------------------------------
// x86_64 SSE4.1 + SSSE3 kernels (target("sse4.1,ssse3")), 4-register unrolled.
// ---------------------------------------------------------------------------

NNUE_TARGET_SSE41 void applyDeltaSse41(
    const std::int16_t *srcVal, const std::int32_t *srcPsqt,
    std::int16_t *dstVal, std::int32_t *dstPsqt,
    const std::int16_t *const *subW, const std::int32_t *const *subP, int subCount,
    const std::int16_t *const *addW, const std::int32_t *const *addP, int addCount,
    std::int16_t *dst2Val = nullptr, std::int32_t *dst2Psqt = nullptr) {
    if (dst2Val == nullptr && subCount == 1 && addCount == 1) {
        // Hot path (~70% of calls): quiet move (1 sub, 1 add), 8 XMM regs/iter.
        const std::int16_t *s0 = subW[0];
        const std::int16_t *a0 = addW[0];
        for (int j = 0; j < L1; j += 64) {
            __m128i v0 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 0));
            __m128i v1 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 8));
            __m128i v2 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 16));
            __m128i v3 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 24));
            __m128i v4 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 32));
            __m128i v5 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 40));
            __m128i v6 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 48));
            __m128i v7 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 56));
            v0 = _mm_sub_epi16(v0, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 0)));
            v1 = _mm_sub_epi16(v1, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 8)));
            v2 = _mm_sub_epi16(v2, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 16)));
            v3 = _mm_sub_epi16(v3, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 24)));
            v4 = _mm_sub_epi16(v4, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 32)));
            v5 = _mm_sub_epi16(v5, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 40)));
            v6 = _mm_sub_epi16(v6, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 48)));
            v7 = _mm_sub_epi16(v7, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 56)));
            v0 = _mm_add_epi16(v0, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 0)));
            v1 = _mm_add_epi16(v1, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 8)));
            v2 = _mm_add_epi16(v2, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 16)));
            v3 = _mm_add_epi16(v3, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 24)));
            v4 = _mm_add_epi16(v4, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 32)));
            v5 = _mm_add_epi16(v5, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 40)));
            v6 = _mm_add_epi16(v6, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 48)));
            v7 = _mm_add_epi16(v7, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 56)));
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 0), v0);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 8), v1);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 16), v2);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 24), v3);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 32), v4);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 40), v5);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 48), v6);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 56), v7);
        }
        for (int b = 0; b < PsqtBuckets; b += 4) {
            __m128i p = _mm_load_si128(reinterpret_cast<const __m128i *>(srcPsqt + b));
            p = _mm_sub_epi32(p, _mm_load_si128(reinterpret_cast<const __m128i *>(subP[0] + b)));
            p = _mm_add_epi32(p, _mm_load_si128(reinterpret_cast<const __m128i *>(addP[0] + b)));
            _mm_store_si128(reinterpret_cast<__m128i *>(dstPsqt + b), p);
        }
        return;
    }
    if (dst2Val == nullptr && subCount == 2 && addCount == 1) {
        // Hot path (~25% of calls): capture (2 subs, 1 add), 8 XMM regs/iter.
        const std::int16_t *s0 = subW[0];
        const std::int16_t *s1 = subW[1];
        const std::int16_t *a0 = addW[0];
        for (int j = 0; j < L1; j += 64) {
            __m128i v0 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 0));
            __m128i v1 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 8));
            __m128i v2 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 16));
            __m128i v3 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 24));
            __m128i v4 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 32));
            __m128i v5 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 40));
            __m128i v6 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 48));
            __m128i v7 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 56));
            v0 = _mm_sub_epi16(v0, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 0)));
            v1 = _mm_sub_epi16(v1, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 8)));
            v2 = _mm_sub_epi16(v2, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 16)));
            v3 = _mm_sub_epi16(v3, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 24)));
            v4 = _mm_sub_epi16(v4, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 32)));
            v5 = _mm_sub_epi16(v5, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 40)));
            v6 = _mm_sub_epi16(v6, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 48)));
            v7 = _mm_sub_epi16(v7, _mm_load_si128(reinterpret_cast<const __m128i *>(s0 + j + 56)));
            v0 = _mm_sub_epi16(v0, _mm_load_si128(reinterpret_cast<const __m128i *>(s1 + j + 0)));
            v1 = _mm_sub_epi16(v1, _mm_load_si128(reinterpret_cast<const __m128i *>(s1 + j + 8)));
            v2 = _mm_sub_epi16(v2, _mm_load_si128(reinterpret_cast<const __m128i *>(s1 + j + 16)));
            v3 = _mm_sub_epi16(v3, _mm_load_si128(reinterpret_cast<const __m128i *>(s1 + j + 24)));
            v4 = _mm_sub_epi16(v4, _mm_load_si128(reinterpret_cast<const __m128i *>(s1 + j + 32)));
            v5 = _mm_sub_epi16(v5, _mm_load_si128(reinterpret_cast<const __m128i *>(s1 + j + 40)));
            v6 = _mm_sub_epi16(v6, _mm_load_si128(reinterpret_cast<const __m128i *>(s1 + j + 48)));
            v7 = _mm_sub_epi16(v7, _mm_load_si128(reinterpret_cast<const __m128i *>(s1 + j + 56)));
            v0 = _mm_add_epi16(v0, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 0)));
            v1 = _mm_add_epi16(v1, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 8)));
            v2 = _mm_add_epi16(v2, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 16)));
            v3 = _mm_add_epi16(v3, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 24)));
            v4 = _mm_add_epi16(v4, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 32)));
            v5 = _mm_add_epi16(v5, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 40)));
            v6 = _mm_add_epi16(v6, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 48)));
            v7 = _mm_add_epi16(v7, _mm_load_si128(reinterpret_cast<const __m128i *>(a0 + j + 56)));
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 0), v0);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 8), v1);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 16), v2);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 24), v3);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 32), v4);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 40), v5);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 48), v6);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 56), v7);
        }
        for (int b = 0; b < PsqtBuckets; b += 4) {
            __m128i p = _mm_load_si128(reinterpret_cast<const __m128i *>(srcPsqt + b));
            p = _mm_sub_epi32(p, _mm_load_si128(reinterpret_cast<const __m128i *>(subP[0] + b)));
            p = _mm_sub_epi32(p, _mm_load_si128(reinterpret_cast<const __m128i *>(subP[1] + b)));
            p = _mm_add_epi32(p, _mm_load_si128(reinterpret_cast<const __m128i *>(addP[0] + b)));
            _mm_store_si128(reinterpret_cast<__m128i *>(dstPsqt + b), p);
        }
        return;
    }
    if (subCount + addCount <= 8) {
        for (int j = 0; j < L1; j += 32) {
            __m128i v0 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j));
            __m128i v1 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 8));
            __m128i v2 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 16));
            __m128i v3 = _mm_load_si128(reinterpret_cast<const __m128i *>(srcVal + j + 24));
            for (int s = 0; s < subCount; ++s) {
                const std::int16_t *w = subW[s] + j;
                v0 = _mm_sub_epi16(v0, _mm_load_si128(reinterpret_cast<const __m128i *>(w)));
                v1 = _mm_sub_epi16(v1, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 8)));
                v2 = _mm_sub_epi16(v2, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 16)));
                v3 = _mm_sub_epi16(v3, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 24)));
            }
            for (int a = 0; a < addCount; ++a) {
                const std::int16_t *w = addW[a] + j;
                v0 = _mm_add_epi16(v0, _mm_load_si128(reinterpret_cast<const __m128i *>(w)));
                v1 = _mm_add_epi16(v1, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 8)));
                v2 = _mm_add_epi16(v2, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 16)));
                v3 = _mm_add_epi16(v3, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 24)));
            }
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j), v0);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 8), v1);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 16), v2);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 24), v3);
            if (dst2Val != nullptr) {
                _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j), v0);
                _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j + 8), v1);
                _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j + 16), v2);
                _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j + 24), v3);
            }
        }
    } else {
        const std::int16_t *inVal = srcVal;
        for (int offset = 0; offset < subCount; offset += 4) {
            const int tk = std::min(subCount - offset, 4);
            const bool writeDual =
                dst2Val != nullptr && addCount == 0 && (offset + 4 >= subCount);
            for (int j = 0; j < L1; j += 32) {
                __m128i v0 = _mm_load_si128(reinterpret_cast<const __m128i *>(inVal + j));
                __m128i v1 = _mm_load_si128(reinterpret_cast<const __m128i *>(inVal + j + 8));
                __m128i v2 = _mm_load_si128(reinterpret_cast<const __m128i *>(inVal + j + 16));
                __m128i v3 = _mm_load_si128(reinterpret_cast<const __m128i *>(inVal + j + 24));
                for (int k = 0; k < tk; ++k) {
                    const std::int16_t *w = subW[offset + k] + j;
                    v0 = _mm_sub_epi16(v0, _mm_load_si128(reinterpret_cast<const __m128i *>(w)));
                    v1 = _mm_sub_epi16(v1, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 8)));
                    v2 = _mm_sub_epi16(v2, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 16)));
                    v3 = _mm_sub_epi16(v3, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 24)));
                }
                _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j), v0);
                _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 8), v1);
                _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 16), v2);
                _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 24), v3);
                if (writeDual) {
                    _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j), v0);
                    _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j + 8), v1);
                    _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j + 16), v2);
                    _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j + 24), v3);
                }
            }
            inVal = dstVal;
        }
        for (int offset = 0; offset < addCount; offset += 4) {
            const int tk = std::min(addCount - offset, 4);
            const bool writeDual = dst2Val != nullptr && (offset + 4 >= addCount);
            for (int j = 0; j < L1; j += 32) {
                __m128i v0 = _mm_load_si128(reinterpret_cast<const __m128i *>(inVal + j));
                __m128i v1 = _mm_load_si128(reinterpret_cast<const __m128i *>(inVal + j + 8));
                __m128i v2 = _mm_load_si128(reinterpret_cast<const __m128i *>(inVal + j + 16));
                __m128i v3 = _mm_load_si128(reinterpret_cast<const __m128i *>(inVal + j + 24));
                for (int k = 0; k < tk; ++k) {
                    const std::int16_t *w = addW[offset + k] + j;
                    v0 = _mm_add_epi16(v0, _mm_load_si128(reinterpret_cast<const __m128i *>(w)));
                    v1 = _mm_add_epi16(v1, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 8)));
                    v2 = _mm_add_epi16(v2, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 16)));
                    v3 = _mm_add_epi16(v3, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 24)));
                }
                _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j), v0);
                _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 8), v1);
                _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 16), v2);
                _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 24), v3);
                if (writeDual) {
                    _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j), v0);
                    _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j + 8), v1);
                    _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j + 16), v2);
                    _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j + 24), v3);
                }
            }
            inVal = dstVal;
        }
    }

    for (int b = 0; b < PsqtBuckets; b += 4) {
        __m128i p = _mm_load_si128(reinterpret_cast<const __m128i *>(srcPsqt + b));
        for (int s = 0; s < subCount; ++s) {
            p = _mm_sub_epi32(
                p, _mm_load_si128(reinterpret_cast<const __m128i *>(subP[s] + b)));
        }
        for (int a = 0; a < addCount; ++a) {
            p = _mm_add_epi32(
                p, _mm_load_si128(reinterpret_cast<const __m128i *>(addP[a] + b)));
        }
        _mm_store_si128(reinterpret_cast<__m128i *>(dstPsqt + b), p);
        if (dst2Psqt != nullptr) {
            _mm_store_si128(reinterpret_cast<__m128i *>(dst2Psqt + b), p);
        }
    }
}

NNUE_TARGET_SSE41 void accumulateFeaturesSse41(
    const std::int16_t *baseVal, std::int16_t *dstVal, std::int32_t *dstPsqt,
    const std::int16_t *const *addW, const std::int32_t *const *addP, int addCount,
    std::int16_t *dst2Val = nullptr, std::int32_t *dst2Psqt = nullptr) {
    if (addCount == 0) {
        if (baseVal != dstVal) {
            std::memcpy(dstVal, baseVal, sizeof(std::int16_t) * L1);
        }
        if (dst2Val != nullptr) {
            std::memcpy(dst2Val, baseVal, sizeof(std::int16_t) * L1);
        }
        const __m128i z = _mm_setzero_si128();
        _mm_store_si128(reinterpret_cast<__m128i *>(dstPsqt), z);
        _mm_store_si128(reinterpret_cast<__m128i *>(dstPsqt + 4), z);
        if (dst2Psqt != nullptr) {
            _mm_store_si128(reinterpret_cast<__m128i *>(dst2Psqt), z);
            _mm_store_si128(reinterpret_cast<__m128i *>(dst2Psqt + 4), z);
        }
        return;
    }

    const std::int16_t *inVal = baseVal;
    for (int offset = 0; offset < addCount; offset += 4) {
        const int tk = std::min(addCount - offset, 4);
        const bool writeDual = dst2Val != nullptr && (offset + 4 >= addCount);
        for (int j = 0; j < L1; j += 32) {
            __m128i v0 = _mm_load_si128(reinterpret_cast<const __m128i *>(inVal + j));
            __m128i v1 = _mm_load_si128(reinterpret_cast<const __m128i *>(inVal + j + 8));
            __m128i v2 = _mm_load_si128(reinterpret_cast<const __m128i *>(inVal + j + 16));
            __m128i v3 = _mm_load_si128(reinterpret_cast<const __m128i *>(inVal + j + 24));
            for (int k = 0; k < tk; ++k) {
                const std::int16_t *w = addW[offset + k] + j;
                v0 = _mm_add_epi16(v0, _mm_load_si128(reinterpret_cast<const __m128i *>(w)));
                v1 = _mm_add_epi16(v1, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 8)));
                v2 = _mm_add_epi16(v2, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 16)));
                v3 = _mm_add_epi16(v3, _mm_load_si128(reinterpret_cast<const __m128i *>(w + 24)));
            }
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j), v0);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 8), v1);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 16), v2);
            _mm_store_si128(reinterpret_cast<__m128i *>(dstVal + j + 24), v3);
            if (writeDual) {
                _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j), v0);
                _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j + 8), v1);
                _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j + 16), v2);
                _mm_store_si128(reinterpret_cast<__m128i *>(dst2Val + j + 24), v3);
            }
        }
        inVal = dstVal;
    }

    for (int b = 0; b < PsqtBuckets; b += 4) {
        __m128i p = _mm_setzero_si128();
        for (int a = 0; a < addCount; ++a) {
            p = _mm_add_epi32(
                p, _mm_load_si128(reinterpret_cast<const __m128i *>(addP[a] + b)));
        }
        _mm_store_si128(reinterpret_cast<__m128i *>(dstPsqt + b), p);
        if (dst2Psqt != nullptr) {
            _mm_store_si128(reinterpret_cast<__m128i *>(dst2Psqt + b), p);
        }
    }
}

NNUE_TARGET_SSE41 std::int32_t forwardNetworkSse41(
    const std::int16_t *stmVal, const std::int16_t *oppVal,
    const std::int32_t *fc0Bias, const std::int8_t *fc0WeightCol,
    const std::int32_t *fc1Bias, const std::int8_t *fc1WeightCol,
    std::int32_t fc2Bias, const std::int8_t *fc2Weight) {
    alignas(64) std::array<std::uint8_t, L1> transformed{};
    constexpr int NumBlocks0 = L1 / 4;
    std::uint16_t nzBlocks[NumBlocks0 + 8];
    int nzCount = 0;

    const __m128i zero = _mm_setzero_si128();
    const __m128i max127 = _mm_set1_epi16(127);
    __m128i base = _mm_setzero_si128();
    const __m128i inc8 = _mm_set1_epi16(8);

    const std::int16_t *sources[2] = {stmVal, oppVal};
    for (int p = 0; p < 2; ++p) {
        const std::int16_t *src = sources[p];
        std::uint8_t *dst = transformed.data() + p * L1Half;
        for (int j = 0; j < L1Half; j += 32) {
            const __m128i a0 = _mm_min_epi16(
                _mm_max_epi16(_mm_load_si128(reinterpret_cast<const __m128i *>(src + j)), zero),
                max127);
            const __m128i b0 = _mm_min_epi16(
                _mm_max_epi16(_mm_load_si128(reinterpret_cast<const __m128i *>(src + j + L1Half)), zero),
                max127);
            const __m128i prod0 = _mm_srli_epi16(_mm_mullo_epi16(a0, b0), 7);

            const __m128i a1 = _mm_min_epi16(
                _mm_max_epi16(_mm_load_si128(reinterpret_cast<const __m128i *>(src + j + 8)), zero),
                max127);
            const __m128i b1 = _mm_min_epi16(
                _mm_max_epi16(_mm_load_si128(reinterpret_cast<const __m128i *>(src + j + 8 + L1Half)), zero),
                max127);
            const __m128i prod1 = _mm_srli_epi16(_mm_mullo_epi16(a1, b1), 7);

            const __m128i packed0 = _mm_packus_epi16(prod0, prod1);
            _mm_store_si128(reinterpret_cast<__m128i *>(dst + j), packed0);

            const __m128i a2 = _mm_min_epi16(
                _mm_max_epi16(_mm_load_si128(reinterpret_cast<const __m128i *>(src + j + 16)), zero),
                max127);
            const __m128i b2 = _mm_min_epi16(
                _mm_max_epi16(_mm_load_si128(reinterpret_cast<const __m128i *>(src + j + 16 + L1Half)), zero),
                max127);
            const __m128i prod2 = _mm_srli_epi16(_mm_mullo_epi16(a2, b2), 7);

            const __m128i a3 = _mm_min_epi16(
                _mm_max_epi16(_mm_load_si128(reinterpret_cast<const __m128i *>(src + j + 24)), zero),
                max127);
            const __m128i b3 = _mm_min_epi16(
                _mm_max_epi16(_mm_load_si128(reinterpret_cast<const __m128i *>(src + j + 24 + L1Half)), zero),
                max127);
            const __m128i prod3 = _mm_srli_epi16(_mm_mullo_epi16(a3, b3), 7);

            const __m128i packed1 = _mm_packus_epi16(prod2, prod3);
            _mm_store_si128(reinterpret_cast<__m128i *>(dst + j + 16), packed1);

            const unsigned m0 = static_cast<unsigned>(
                ~_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(packed0, zero)))) & 0xFu;
            const unsigned m1 = static_cast<unsigned>(
                ~_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(packed1, zero)))) & 0xFu;
            const unsigned mask = m0 | (m1 << 4);
            _mm_storeu_si128(
                reinterpret_cast<__m128i *>(nzBlocks + nzCount),
                _mm_add_epi16(base, _mm_load_si128(reinterpret_cast<const __m128i *>(
                                        kNnzTables.rows[mask].idx.data()))));
            nzCount += kNnzTables.counts[mask];
            base = _mm_add_epi16(base, inc8);
        }
    }

    __m128i acc0 = _mm_load_si128(reinterpret_cast<const __m128i *>(fc0Bias));
    __m128i acc1 = _mm_load_si128(reinterpret_cast<const __m128i *>(fc0Bias + 4));
    __m128i acc2 = _mm_load_si128(reinterpret_cast<const __m128i *>(fc0Bias + 8));
    __m128i acc3 = _mm_load_si128(reinterpret_cast<const __m128i *>(fc0Bias + 12));
    const __m128i ones = _mm_set1_epi16(1);

    const auto *inputs32 = reinterpret_cast<const std::uint32_t *>(transformed.data());
    for (int k = 0; k < nzCount; ++k) {
        const int b = nzBlocks[k];
        const __m128i in = _mm_set1_epi32(static_cast<std::int32_t>(inputs32[b]));
        const std::int8_t *col = fc0WeightCol + b * (L2Padded * 4);
        acc0 = _mm_add_epi32(acc0, _mm_madd_epi16(_mm_maddubs_epi16(in, _mm_load_si128(reinterpret_cast<const __m128i *>(col + 0))), ones));
        acc1 = _mm_add_epi32(acc1, _mm_madd_epi16(_mm_maddubs_epi16(in, _mm_load_si128(reinterpret_cast<const __m128i *>(col + 16))), ones));
        acc2 = _mm_add_epi32(acc2, _mm_madd_epi16(_mm_maddubs_epi16(in, _mm_load_si128(reinterpret_cast<const __m128i *>(col + 32))), ones));
        acc3 = _mm_add_epi32(acc3, _mm_madd_epi16(_mm_maddubs_epi16(in, _mm_load_si128(reinterpret_cast<const __m128i *>(col + 48))), ones));
    }

    const std::int32_t skipVal = _mm_extract_epi32(acc3, 3);
    const std::int32_t fwdOut =
        static_cast<std::int32_t>((static_cast<std::int64_t>(skipVal) *
                                   (600 * OutputScale)) /
                                  (127 * (1 << WeightScaleBits)));

    // Vectorized bit-exact dual activation (SqrClippedReLU || ClippedReLU).
    const __m128i fc0_lo = _mm_packs_epi32(acc0, acc1);
    const __m128i fc0_hi = _mm_packs_epi32(acc2, acc3);
    const __m128i sqr_lo = _mm_min_epi16(
        _mm_srli_epi16(_mm_mulhi_epi16(fc0_lo, fc0_lo), 3), max127);
    const __m128i sqr_hi = _mm_min_epi16(
        _mm_srli_epi16(_mm_mulhi_epi16(fc0_hi, fc0_hi), 3), max127);
    const __m128i lin_lo = _mm_min_epi16(
        _mm_max_epi16(_mm_srai_epi16(fc0_lo, WeightScaleBits), zero), max127);
    const __m128i lin_hi = _mm_min_epi16(
        _mm_max_epi16(_mm_srai_epi16(fc0_hi, WeightScaleBits), zero), max127);
    const __m128i sqr8 = _mm_packus_epi16(sqr_lo, sqr_hi);
    const __m128i lin8 = _mm_packus_epi16(lin_lo, lin_hi);
    const __m128i ac1Lo = _mm_or_si128(
        _mm_and_si128(sqr8, _mm_setr_epi32(-1, -1, -1, 0x00FFFFFF)),
        _mm_slli_si128(lin8, 15));
    const __m128i ac1Hi = _mm_and_si128(
        _mm_srli_si128(lin8, 1), _mm_setr_epi32(-1, -1, -1, 0x0000FFFF));
    alignas(64) std::array<std::uint8_t, L2Input> ac1{};
    _mm_store_si128(reinterpret_cast<__m128i *>(ac1.data()), ac1Lo);
    _mm_store_si128(reinterpret_cast<__m128i *>(ac1.data() + 16), ac1Hi);

    __m128i l1[8];
    for (int i = 0; i < 8; ++i) {
        l1[i] = _mm_load_si128(reinterpret_cast<const __m128i *>(fc1Bias + i * 4));
    }
    const auto *ac1_32 = reinterpret_cast<const std::uint32_t *>(ac1.data());
    constexpr int NumBlocks1 = L2Input / 4;
    for (int b = 0; b < NumBlocks1; ++b) {
        const std::uint32_t x = ac1_32[b];
        if (x == 0) {
            continue;
        }
        const __m128i in = _mm_set1_epi32(static_cast<std::int32_t>(x));
        const std::int8_t *col = fc1WeightCol + b * (L3 * 4);
        for (int i = 0; i < 8; ++i) {
            l1[i] = _mm_add_epi32(
                l1[i], _mm_madd_epi16(
                           _mm_maddubs_epi16(in, _mm_load_si128(reinterpret_cast<const __m128i *>(col + i * 16))),
                           ones));
        }
    }

    alignas(64) std::array<std::uint8_t, L3> ac2{};
    for (int i = 0; i < 2; ++i) {
        const __m128i a = _mm_srai_epi32(l1[i * 4 + 0], WeightScaleBits);
        const __m128i b = _mm_srai_epi32(l1[i * 4 + 1], WeightScaleBits);
        const __m128i c = _mm_srai_epi32(l1[i * 4 + 2], WeightScaleBits);
        const __m128i d = _mm_srai_epi32(l1[i * 4 + 3], WeightScaleBits);
        const __m128i ab = _mm_min_epi16(_mm_max_epi16(_mm_packs_epi32(a, b), zero), max127);
        const __m128i cd = _mm_min_epi16(_mm_max_epi16(_mm_packs_epi32(c, d), zero), max127);
        _mm_store_si128(reinterpret_cast<__m128i *>(ac2.data() + i * 16),
                        _mm_packus_epi16(ab, cd));
    }

    const __m128i p0 = _mm_madd_epi16(
        _mm_maddubs_epi16(_mm_load_si128(reinterpret_cast<const __m128i *>(ac2.data())),
                          _mm_load_si128(reinterpret_cast<const __m128i *>(fc2Weight))),
        ones);
    const __m128i p1 = _mm_madd_epi16(
        _mm_maddubs_epi16(_mm_load_si128(reinterpret_cast<const __m128i *>(ac2.data() + 16)),
                          _mm_load_si128(reinterpret_cast<const __m128i *>(fc2Weight + 16))),
        ones);
    __m128i s = _mm_add_epi32(p0, p1);
    s = _mm_hadd_epi32(s, s);
    s = _mm_hadd_epi32(s, s);
    const std::int32_t fc2Out = fc2Bias + _mm_cvtsi128_si32(s);

    return fc2Out + fwdOut;
}

enum class SimdArch {
    Scalar,
    Sse41,
    Avx2,
    Avx512,
    Avx512Vnni
};

bool cpuSupportsBackend(SimdArch arch) {
#if defined(_MSC_VER)
    int info[4]{};
    __cpuid(info, 0);
    const int maxLeaf = info[0];
    if (maxLeaf < 1) {
        return arch == SimdArch::Scalar;
    }
    __cpuid(info, 1);
    const bool hasSsse3 = (info[2] & (1 << 9)) != 0;
    const bool hasSse41 = (info[2] & (1 << 19)) != 0;
    const bool hasOsxsave = (info[2] & (1 << 27)) != 0;
    const bool hasAvx = (info[2] & (1 << 28)) != 0;
    bool hasAvx2 = false;
    bool hasAvx512 = false;
    bool hasAvx512Vnni = false;
    if (hasOsxsave && hasAvx && maxLeaf >= 7) {
        const unsigned long long xcr0 = _xgetbv(0);
        int info7[4]{};
        __cpuidex(info7, 7, 0);
        if ((xcr0 & 0x6u) == 0x6u) {
            hasAvx2 = (info7[1] & (1 << 5)) != 0;
        }
        if ((xcr0 & 0xE6u) == 0xE6u) {
            const bool f = (info7[1] & (1 << 16)) != 0;
            const bool dq = (info7[1] & (1 << 17)) != 0;
            const bool bw = (info7[1] & (1 << 30)) != 0;
            const bool vl = (info7[1] & (1 << 31)) != 0;
            hasAvx512 = f && dq && bw && vl;
            hasAvx512Vnni = hasAvx512 && ((info7[2] & (1 << 11)) != 0);
        }
    }
    switch (arch) {
    case SimdArch::Avx512Vnni: return hasAvx512Vnni;
    case SimdArch::Avx512:     return hasAvx512;
    case SimdArch::Avx2:       return hasAvx2;
    case SimdArch::Sse41:      return hasSse41 && hasSsse3;
    case SimdArch::Scalar:     return true;
    }
    return false;
#else
    switch (arch) {
    case SimdArch::Avx512Vnni:
        return __builtin_cpu_supports("avx512f") &&
               __builtin_cpu_supports("avx512bw") &&
               __builtin_cpu_supports("avx512dq") &&
               __builtin_cpu_supports("avx512vl") &&
               __builtin_cpu_supports("avx512vnni");
    case SimdArch::Avx512:
        return __builtin_cpu_supports("avx512f") &&
               __builtin_cpu_supports("avx512bw") &&
               __builtin_cpu_supports("avx512dq") &&
               __builtin_cpu_supports("avx512vl");
    case SimdArch::Avx2:
        return __builtin_cpu_supports("avx2");
    case SimdArch::Sse41:
        return __builtin_cpu_supports("sse4.1") &&
               __builtin_cpu_supports("ssse3");
    case SimdArch::Scalar:
        return true;
    }
    return false;
#endif
}

SimdArch detectSimdArch() {
    if (cpuSupportsBackend(SimdArch::Avx512Vnni)) {
        return SimdArch::Avx512Vnni;
    }
    if (cpuSupportsBackend(SimdArch::Avx512)) {
        return SimdArch::Avx512;
    }
    if (cpuSupportsBackend(SimdArch::Avx2)) {
        return SimdArch::Avx2;
    }
    if (cpuSupportsBackend(SimdArch::Sse41)) {
        return SimdArch::Sse41;
    }
    return SimdArch::Scalar;
}

const SimdArch g_simdArch = detectSimdArch();

#elif defined(NNUE_ARM64)

// ---------------------------------------------------------------------------
// ARM64 NEON kernels (4-register unrolled + vectorized NNZ collection).
// ---------------------------------------------------------------------------

void applyDeltaNeon(
    const std::int16_t *srcVal, const std::int32_t *srcPsqt,
    std::int16_t *dstVal, std::int32_t *dstPsqt,
    const std::int16_t *const *subW, const std::int32_t *const *subP, int subCount,
    const std::int16_t *const *addW, const std::int32_t *const *addP, int addCount,
    std::int16_t *dst2Val = nullptr, std::int32_t *dst2Psqt = nullptr) {
    if (dst2Val == nullptr && subCount == 1 && addCount == 1) {
        // Hot path (~70% of calls): quiet move (1 sub, 1 add), 8 NEON regs/iter.
        const std::int16_t *s0 = subW[0];
        const std::int16_t *a0 = addW[0];
        for (int j = 0; j < L1; j += 64) {
            int16x8_t v0 = vld1q_s16(srcVal + j + 0);
            int16x8_t v1 = vld1q_s16(srcVal + j + 8);
            int16x8_t v2 = vld1q_s16(srcVal + j + 16);
            int16x8_t v3 = vld1q_s16(srcVal + j + 24);
            int16x8_t v4 = vld1q_s16(srcVal + j + 32);
            int16x8_t v5 = vld1q_s16(srcVal + j + 40);
            int16x8_t v6 = vld1q_s16(srcVal + j + 48);
            int16x8_t v7 = vld1q_s16(srcVal + j + 56);
            v0 = vsubq_s16(v0, vld1q_s16(s0 + j + 0));
            v1 = vsubq_s16(v1, vld1q_s16(s0 + j + 8));
            v2 = vsubq_s16(v2, vld1q_s16(s0 + j + 16));
            v3 = vsubq_s16(v3, vld1q_s16(s0 + j + 24));
            v4 = vsubq_s16(v4, vld1q_s16(s0 + j + 32));
            v5 = vsubq_s16(v5, vld1q_s16(s0 + j + 40));
            v6 = vsubq_s16(v6, vld1q_s16(s0 + j + 48));
            v7 = vsubq_s16(v7, vld1q_s16(s0 + j + 56));
            v0 = vaddq_s16(v0, vld1q_s16(a0 + j + 0));
            v1 = vaddq_s16(v1, vld1q_s16(a0 + j + 8));
            v2 = vaddq_s16(v2, vld1q_s16(a0 + j + 16));
            v3 = vaddq_s16(v3, vld1q_s16(a0 + j + 24));
            v4 = vaddq_s16(v4, vld1q_s16(a0 + j + 32));
            v5 = vaddq_s16(v5, vld1q_s16(a0 + j + 40));
            v6 = vaddq_s16(v6, vld1q_s16(a0 + j + 48));
            v7 = vaddq_s16(v7, vld1q_s16(a0 + j + 56));
            vst1q_s16(dstVal + j + 0, v0);
            vst1q_s16(dstVal + j + 8, v1);
            vst1q_s16(dstVal + j + 16, v2);
            vst1q_s16(dstVal + j + 24, v3);
            vst1q_s16(dstVal + j + 32, v4);
            vst1q_s16(dstVal + j + 40, v5);
            vst1q_s16(dstVal + j + 48, v6);
            vst1q_s16(dstVal + j + 56, v7);
        }
        for (int b = 0; b < PsqtBuckets; b += 4) {
            int32x4_t p = vld1q_s32(srcPsqt + b);
            p = vsubq_s32(p, vld1q_s32(subP[0] + b));
            p = vaddq_s32(p, vld1q_s32(addP[0] + b));
            vst1q_s32(dstPsqt + b, p);
        }
        return;
    }
    if (dst2Val == nullptr && subCount == 2 && addCount == 1) {
        // Hot path (~25% of calls): capture (2 subs, 1 add), 8 NEON regs/iter.
        const std::int16_t *s0 = subW[0];
        const std::int16_t *s1 = subW[1];
        const std::int16_t *a0 = addW[0];
        for (int j = 0; j < L1; j += 64) {
            int16x8_t v0 = vld1q_s16(srcVal + j + 0);
            int16x8_t v1 = vld1q_s16(srcVal + j + 8);
            int16x8_t v2 = vld1q_s16(srcVal + j + 16);
            int16x8_t v3 = vld1q_s16(srcVal + j + 24);
            int16x8_t v4 = vld1q_s16(srcVal + j + 32);
            int16x8_t v5 = vld1q_s16(srcVal + j + 40);
            int16x8_t v6 = vld1q_s16(srcVal + j + 48);
            int16x8_t v7 = vld1q_s16(srcVal + j + 56);
            v0 = vsubq_s16(v0, vld1q_s16(s0 + j + 0));
            v1 = vsubq_s16(v1, vld1q_s16(s0 + j + 8));
            v2 = vsubq_s16(v2, vld1q_s16(s0 + j + 16));
            v3 = vsubq_s16(v3, vld1q_s16(s0 + j + 24));
            v4 = vsubq_s16(v4, vld1q_s16(s0 + j + 32));
            v5 = vsubq_s16(v5, vld1q_s16(s0 + j + 40));
            v6 = vsubq_s16(v6, vld1q_s16(s0 + j + 48));
            v7 = vsubq_s16(v7, vld1q_s16(s0 + j + 56));
            v0 = vsubq_s16(v0, vld1q_s16(s1 + j + 0));
            v1 = vsubq_s16(v1, vld1q_s16(s1 + j + 8));
            v2 = vsubq_s16(v2, vld1q_s16(s1 + j + 16));
            v3 = vsubq_s16(v3, vld1q_s16(s1 + j + 24));
            v4 = vsubq_s16(v4, vld1q_s16(s1 + j + 32));
            v5 = vsubq_s16(v5, vld1q_s16(s1 + j + 40));
            v6 = vsubq_s16(v6, vld1q_s16(s1 + j + 48));
            v7 = vsubq_s16(v7, vld1q_s16(s1 + j + 56));
            v0 = vaddq_s16(v0, vld1q_s16(a0 + j + 0));
            v1 = vaddq_s16(v1, vld1q_s16(a0 + j + 8));
            v2 = vaddq_s16(v2, vld1q_s16(a0 + j + 16));
            v3 = vaddq_s16(v3, vld1q_s16(a0 + j + 24));
            v4 = vaddq_s16(v4, vld1q_s16(a0 + j + 32));
            v5 = vaddq_s16(v5, vld1q_s16(a0 + j + 40));
            v6 = vaddq_s16(v6, vld1q_s16(a0 + j + 48));
            v7 = vaddq_s16(v7, vld1q_s16(a0 + j + 56));
            vst1q_s16(dstVal + j + 0, v0);
            vst1q_s16(dstVal + j + 8, v1);
            vst1q_s16(dstVal + j + 16, v2);
            vst1q_s16(dstVal + j + 24, v3);
            vst1q_s16(dstVal + j + 32, v4);
            vst1q_s16(dstVal + j + 40, v5);
            vst1q_s16(dstVal + j + 48, v6);
            vst1q_s16(dstVal + j + 56, v7);
        }
        for (int b = 0; b < PsqtBuckets; b += 4) {
            int32x4_t p = vld1q_s32(srcPsqt + b);
            p = vsubq_s32(p, vld1q_s32(subP[0] + b));
            p = vsubq_s32(p, vld1q_s32(subP[1] + b));
            p = vaddq_s32(p, vld1q_s32(addP[0] + b));
            vst1q_s32(dstPsqt + b, p);
        }
        return;
    }
    if (subCount + addCount <= 8) {
        for (int j = 0; j < L1; j += 32) {
            int16x8_t v0 = vld1q_s16(srcVal + j);
            int16x8_t v1 = vld1q_s16(srcVal + j + 8);
            int16x8_t v2 = vld1q_s16(srcVal + j + 16);
            int16x8_t v3 = vld1q_s16(srcVal + j + 24);
            for (int s = 0; s < subCount; ++s) {
                const std::int16_t *w = subW[s] + j;
                v0 = vsubq_s16(v0, vld1q_s16(w));
                v1 = vsubq_s16(v1, vld1q_s16(w + 8));
                v2 = vsubq_s16(v2, vld1q_s16(w + 16));
                v3 = vsubq_s16(v3, vld1q_s16(w + 24));
            }
            for (int a = 0; a < addCount; ++a) {
                const std::int16_t *w = addW[a] + j;
                v0 = vaddq_s16(v0, vld1q_s16(w));
                v1 = vaddq_s16(v1, vld1q_s16(w + 8));
                v2 = vaddq_s16(v2, vld1q_s16(w + 16));
                v3 = vaddq_s16(v3, vld1q_s16(w + 24));
            }
            vst1q_s16(dstVal + j, v0);
            vst1q_s16(dstVal + j + 8, v1);
            vst1q_s16(dstVal + j + 16, v2);
            vst1q_s16(dstVal + j + 24, v3);
            if (dst2Val != nullptr) {
                vst1q_s16(dst2Val + j, v0);
                vst1q_s16(dst2Val + j + 8, v1);
                vst1q_s16(dst2Val + j + 16, v2);
                vst1q_s16(dst2Val + j + 24, v3);
            }
        }
    } else {
        const std::int16_t *inVal = srcVal;
        for (int offset = 0; offset < subCount; offset += 4) {
            const int tk = std::min(subCount - offset, 4);
            const bool writeDual =
                dst2Val != nullptr && addCount == 0 && (offset + 4 >= subCount);
            for (int j = 0; j < L1; j += 32) {
                int16x8_t v0 = vld1q_s16(inVal + j);
                int16x8_t v1 = vld1q_s16(inVal + j + 8);
                int16x8_t v2 = vld1q_s16(inVal + j + 16);
                int16x8_t v3 = vld1q_s16(inVal + j + 24);
                for (int k = 0; k < tk; ++k) {
                    const std::int16_t *w = subW[offset + k] + j;
                    v0 = vsubq_s16(v0, vld1q_s16(w));
                    v1 = vsubq_s16(v1, vld1q_s16(w + 8));
                    v2 = vsubq_s16(v2, vld1q_s16(w + 16));
                    v3 = vsubq_s16(v3, vld1q_s16(w + 24));
                }
                vst1q_s16(dstVal + j, v0);
                vst1q_s16(dstVal + j + 8, v1);
                vst1q_s16(dstVal + j + 16, v2);
                vst1q_s16(dstVal + j + 24, v3);
                if (writeDual) {
                    vst1q_s16(dst2Val + j, v0);
                    vst1q_s16(dst2Val + j + 8, v1);
                    vst1q_s16(dst2Val + j + 16, v2);
                    vst1q_s16(dst2Val + j + 24, v3);
                }
            }
            inVal = dstVal;
        }
        for (int offset = 0; offset < addCount; offset += 4) {
            const int tk = std::min(addCount - offset, 4);
            const bool writeDual = dst2Val != nullptr && (offset + 4 >= addCount);
            for (int j = 0; j < L1; j += 32) {
                int16x8_t v0 = vld1q_s16(inVal + j);
                int16x8_t v1 = vld1q_s16(inVal + j + 8);
                int16x8_t v2 = vld1q_s16(inVal + j + 16);
                int16x8_t v3 = vld1q_s16(inVal + j + 24);
                for (int k = 0; k < tk; ++k) {
                    const std::int16_t *w = addW[offset + k] + j;
                    v0 = vaddq_s16(v0, vld1q_s16(w));
                    v1 = vaddq_s16(v1, vld1q_s16(w + 8));
                    v2 = vaddq_s16(v2, vld1q_s16(w + 16));
                    v3 = vaddq_s16(v3, vld1q_s16(w + 24));
                }
                vst1q_s16(dstVal + j, v0);
                vst1q_s16(dstVal + j + 8, v1);
                vst1q_s16(dstVal + j + 16, v2);
                vst1q_s16(dstVal + j + 24, v3);
                if (writeDual) {
                    vst1q_s16(dst2Val + j, v0);
                    vst1q_s16(dst2Val + j + 8, v1);
                    vst1q_s16(dst2Val + j + 16, v2);
                    vst1q_s16(dst2Val + j + 24, v3);
                }
            }
            inVal = dstVal;
        }
    }
    for (int b = 0; b < PsqtBuckets; b += 4) {
        int32x4_t p = vld1q_s32(srcPsqt + b);
        for (int s = 0; s < subCount; ++s) {
            p = vsubq_s32(p, vld1q_s32(subP[s] + b));
        }
        for (int a = 0; a < addCount; ++a) {
            p = vaddq_s32(p, vld1q_s32(addP[a] + b));
        }
        vst1q_s32(dstPsqt + b, p);
        if (dst2Psqt != nullptr) {
            vst1q_s32(dst2Psqt + b, p);
        }
    }
}

void accumulateFeaturesNeon(
    const std::int16_t *baseVal, std::int16_t *dstVal, std::int32_t *dstPsqt,
    const std::int16_t *const *addW, const std::int32_t *const *addP, int addCount,
    std::int16_t *dst2Val = nullptr, std::int32_t *dst2Psqt = nullptr) {
    if (addCount == 0) {
        if (baseVal != dstVal) {
            std::memcpy(dstVal, baseVal, sizeof(std::int16_t) * L1);
        }
        if (dst2Val != nullptr) {
            std::memcpy(dst2Val, baseVal, sizeof(std::int16_t) * L1);
        }
        const int32x4_t z = vdupq_n_s32(0);
        vst1q_s32(dstPsqt, z);
        vst1q_s32(dstPsqt + 4, z);
        if (dst2Psqt != nullptr) {
            vst1q_s32(dst2Psqt, z);
            vst1q_s32(dst2Psqt + 4, z);
        }
        return;
    }

    const std::int16_t *inVal = baseVal;
    for (int offset = 0; offset < addCount; offset += 4) {
        const int tk = std::min(addCount - offset, 4);
        const bool writeDual = dst2Val != nullptr && (offset + 4 >= addCount);
        for (int j = 0; j < L1; j += 32) {
            int16x8_t v0 = vld1q_s16(inVal + j);
            int16x8_t v1 = vld1q_s16(inVal + j + 8);
            int16x8_t v2 = vld1q_s16(inVal + j + 16);
            int16x8_t v3 = vld1q_s16(inVal + j + 24);
            for (int k = 0; k < tk; ++k) {
                const std::int16_t *w = addW[offset + k] + j;
                v0 = vaddq_s16(v0, vld1q_s16(w));
                v1 = vaddq_s16(v1, vld1q_s16(w + 8));
                v2 = vaddq_s16(v2, vld1q_s16(w + 16));
                v3 = vaddq_s16(v3, vld1q_s16(w + 24));
            }
            vst1q_s16(dstVal + j, v0);
            vst1q_s16(dstVal + j + 8, v1);
            vst1q_s16(dstVal + j + 16, v2);
            vst1q_s16(dstVal + j + 24, v3);
            if (writeDual) {
                vst1q_s16(dst2Val + j, v0);
                vst1q_s16(dst2Val + j + 8, v1);
                vst1q_s16(dst2Val + j + 16, v2);
                vst1q_s16(dst2Val + j + 24, v3);
            }
        }
        inVal = dstVal;
    }
    for (int b = 0; b < PsqtBuckets; b += 4) {
        int32x4_t p = vdupq_n_s32(0);
        for (int a = 0; a < addCount; ++a) {
            p = vaddq_s32(p, vld1q_s32(addP[a] + b));
        }
        vst1q_s32(dstPsqt + b, p);
        if (dst2Psqt != nullptr) {
            vst1q_s32(dst2Psqt + b, p);
        }
    }
}

inline void neonAdd4Neurons(int32x4_t &acc, std::uint32_t x, const std::int8_t *w) {
#if defined(__ARM_FEATURE_DOTPROD)
    const int8x16_t in = vreinterpretq_s8_u32(vdupq_n_u32(x));
    acc = vdotq_s32(acc, in, vld1q_s8(w));
#else
    // `x` bytes are in [0, 127], so signed and unsigned representations match.
    const int8x8_t in = vreinterpret_s8_u32(vdup_n_u32(x));
    const int8x16_t w16 = vld1q_s8(w);
    const int16x8_t m0 = vmull_s8(in, vget_low_s8(w16));
    const int16x8_t m1 = vmull_s8(in, vget_high_s8(w16));
    const int16x8_t pair = vpaddq_s16(m0, m1);
    acc = vpadalq_s16(acc, pair);
#endif
}

std::int32_t forwardNetworkNeon(
    const std::int16_t *stmVal, const std::int16_t *oppVal,
    const std::int32_t *fc0Bias, const std::int8_t *fc0WeightCol,
    const std::int32_t *fc1Bias, const std::int8_t *fc1WeightCol,
    std::int32_t fc2Bias, const std::int8_t *fc2Weight) {
    alignas(64) std::array<std::uint8_t, L1> transformed{};
    constexpr int NumBlocks0 = L1 / 4;
    std::uint16_t nzBlocks[NumBlocks0 + 8];
    int nzCount = 0;

    const int16x8_t zero = vdupq_n_s16(0);
    const int16x8_t max127 = vdupq_n_s16(127);
    const uint32x4_t bitWeights = {1u, 2u, 4u, 8u};
    uint16x8_t base = vdupq_n_u16(0);
    const uint16x8_t inc8 = vdupq_n_u16(8);

    const std::int16_t *sources[2] = {stmVal, oppVal};
    for (int p = 0; p < 2; ++p) {
        const std::int16_t *src = sources[p];
        std::uint8_t *dst = transformed.data() + p * L1Half;
        for (int j = 0; j < L1Half; j += 32) {
            const int16x8_t a0 = vminq_s16(vmaxq_s16(vld1q_s16(src + j), zero), max127);
            const int16x8_t b0 = vminq_s16(vmaxq_s16(vld1q_s16(src + j + L1Half), zero), max127);
            const uint8x8_t u0 = vqshrun_n_s16(vmulq_s16(a0, b0), 7);

            const int16x8_t a1 = vminq_s16(vmaxq_s16(vld1q_s16(src + j + 8), zero), max127);
            const int16x8_t b1 = vminq_s16(vmaxq_s16(vld1q_s16(src + j + 8 + L1Half), zero), max127);
            const uint8x8_t u1 = vqshrun_n_s16(vmulq_s16(a1, b1), 7);

            const uint8x16_t packed0 = vcombine_u8(u0, u1);
            vst1q_u8(dst + j, packed0);

            const int16x8_t a2 = vminq_s16(vmaxq_s16(vld1q_s16(src + j + 16), zero), max127);
            const int16x8_t b2 = vminq_s16(vmaxq_s16(vld1q_s16(src + j + 16 + L1Half), zero), max127);
            const uint8x8_t u2 = vqshrun_n_s16(vmulq_s16(a2, b2), 7);

            const int16x8_t a3 = vminq_s16(vmaxq_s16(vld1q_s16(src + j + 24), zero), max127);
            const int16x8_t b3 = vminq_s16(vmaxq_s16(vld1q_s16(src + j + 24 + L1Half), zero), max127);
            const uint8x8_t u3 = vqshrun_n_s16(vmulq_s16(a3, b3), 7);

            const uint8x16_t packed1 = vcombine_u8(u2, u3);
            vst1q_u8(dst + j + 16, packed1);

            const uint32x4_t nz0 = vmvnq_u32(vceqzq_u32(vreinterpretq_u32_u8(packed0)));
            const uint32x4_t nz1 = vmvnq_u32(vceqzq_u32(vreinterpretq_u32_u8(packed1)));
            const unsigned m0 = vaddvq_u32(vandq_u32(nz0, bitWeights));
            const unsigned m1 = vaddvq_u32(vandq_u32(nz1, bitWeights));
            const unsigned mask = m0 | (m1 << 4);
            vst1q_u16(nzBlocks + nzCount,
                      vaddq_u16(base, vld1q_u16(kNnzTables.rows[mask].idx.data())));
            nzCount += kNnzTables.counts[mask];
            base = vaddq_u16(base, inc8);
        }
    }

    int32x4_t acc0a = vld1q_s32(fc0Bias + 0);
    int32x4_t acc1a = vld1q_s32(fc0Bias + 4);
    int32x4_t acc2a = vld1q_s32(fc0Bias + 8);
    int32x4_t acc3a = vld1q_s32(fc0Bias + 12);
    int32x4_t acc0b = vdupq_n_s32(0);
    int32x4_t acc1b = vdupq_n_s32(0);
    int32x4_t acc2b = vdupq_n_s32(0);
    int32x4_t acc3b = vdupq_n_s32(0);

    const auto *inputs32 = reinterpret_cast<const std::uint32_t *>(transformed.data());
    int k = 0;
    for (; k + 1 < nzCount; k += 2) {
        const int b0 = nzBlocks[k];
        const int b1 = nzBlocks[k + 1];
        const std::uint32_t x0 = inputs32[b0];
        const std::uint32_t x1 = inputs32[b1];
        const std::int8_t *col0 = fc0WeightCol + b0 * (L2Padded * 4);
        const std::int8_t *col1 = fc0WeightCol + b1 * (L2Padded * 4);
        neonAdd4Neurons(acc0a, x0, col0 + 0);
        neonAdd4Neurons(acc1a, x0, col0 + 16);
        neonAdd4Neurons(acc2a, x0, col0 + 32);
        neonAdd4Neurons(acc3a, x0, col0 + 48);
        neonAdd4Neurons(acc0b, x1, col1 + 0);
        neonAdd4Neurons(acc1b, x1, col1 + 16);
        neonAdd4Neurons(acc2b, x1, col1 + 32);
        neonAdd4Neurons(acc3b, x1, col1 + 48);
    }
    int32x4_t acc0 = vaddq_s32(acc0a, acc0b);
    int32x4_t acc1 = vaddq_s32(acc1a, acc1b);
    int32x4_t acc2 = vaddq_s32(acc2a, acc2b);
    int32x4_t acc3 = vaddq_s32(acc3a, acc3b);
    if (k < nzCount) {
        const int b = nzBlocks[k];
        const std::uint32_t x = inputs32[b];
        const std::int8_t *col = fc0WeightCol + b * (L2Padded * 4);
        neonAdd4Neurons(acc0, x, col + 0);
        neonAdd4Neurons(acc1, x, col + 16);
        neonAdd4Neurons(acc2, x, col + 32);
        neonAdd4Neurons(acc3, x, col + 48);
    }

    const std::int32_t skipVal = vgetq_lane_s32(acc3, 3);
    const std::int32_t fwdOut =
        static_cast<std::int32_t>((static_cast<std::int64_t>(skipVal) *
                                   (600 * OutputScale)) /
                                  (127 * (1 << WeightScaleBits)));

    // Vectorized bit-exact dual activation (SqrClippedReLU || ClippedReLU).
    const int16x4_t zero4 = vdup_n_s16(0);
    const int16x4_t max127_4 = vdup_n_s16(127);
    const uint16x4_t max127_u4 = vdup_n_u16(127);
    const int16x4_t x0 = vqmovn_s32(acc0);
    const int16x4_t x1 = vqmovn_s32(acc1);
    const int16x4_t x2 = vqmovn_s32(acc2);
    const int16x4_t x3 = vqmovn_s32(acc3);
    const uint16x4_t s0 = vmin_u16(
        vqmovn_u32(vshrq_n_u32(vreinterpretq_u32_s32(vmull_s16(x0, x0)), 2 * WeightScaleBits + 7)),
        max127_u4);
    const uint16x4_t s1 = vmin_u16(
        vqmovn_u32(vshrq_n_u32(vreinterpretq_u32_s32(vmull_s16(x1, x1)), 2 * WeightScaleBits + 7)),
        max127_u4);
    const uint16x4_t s2 = vmin_u16(
        vqmovn_u32(vshrq_n_u32(vreinterpretq_u32_s32(vmull_s16(x2, x2)), 2 * WeightScaleBits + 7)),
        max127_u4);
    const uint16x4_t s3 = vmin_u16(
        vqmovn_u32(vshrq_n_u32(vreinterpretq_u32_s32(vmull_s16(x3, x3)), 2 * WeightScaleBits + 7)),
        max127_u4);
    const int16x4_t l0 = vmin_s16(vmax_s16(vqmovn_s32(vshrq_n_s32(acc0, WeightScaleBits)), zero4), max127_4);
    const int16x4_t l1v = vmin_s16(vmax_s16(vqmovn_s32(vshrq_n_s32(acc1, WeightScaleBits)), zero4), max127_4);
    const int16x4_t l2v = vmin_s16(vmax_s16(vqmovn_s32(vshrq_n_s32(acc2, WeightScaleBits)), zero4), max127_4);
    const int16x4_t l3v = vmin_s16(vmax_s16(vqmovn_s32(vshrq_n_s32(acc3, WeightScaleBits)), zero4), max127_4);
    const uint8x16_t sqr8 = vcombine_u8(
        vqmovn_u16(vcombine_u16(s0, s1)),
        vqmovn_u16(vcombine_u16(s2, s3)));
    const uint8x16_t lin8 = vcombine_u8(
        vqmovun_s16(vcombine_s16(l0, l1v)),
        vqmovun_s16(vcombine_s16(l2v, l3v)));
    const uint8x16_t zeroU8 = vdupq_n_u8(0);
    const uint8x16_t ac1Lo = vsetq_lane_u8(vgetq_lane_u8(lin8, 0), sqr8, 15);
    const uint8x16_t ac1Hi = vsetq_lane_u8(0, vextq_u8(lin8, zeroU8, 1), 14);
    const uint32x4_t ac1Lo32 = vreinterpretq_u32_u8(ac1Lo);
    const uint32x4_t ac1Hi32 = vreinterpretq_u32_u8(ac1Hi);

    // Layer 1 (32 -> 32): branchless across all 8 dense blocks, straight from
    // SIMD registers (no stack bounce or branch mispredictions).
    int32x4_t l1[8];
    for (int i = 0; i < 8; ++i) {
        l1[i] = vld1q_s32(fc1Bias + i * 4);
    }
    const std::uint32_t ac1Blocks[8] = {
        vgetq_lane_u32(ac1Lo32, 0),
        vgetq_lane_u32(ac1Lo32, 1),
        vgetq_lane_u32(ac1Lo32, 2),
        vgetq_lane_u32(ac1Lo32, 3),
        vgetq_lane_u32(ac1Hi32, 0),
        vgetq_lane_u32(ac1Hi32, 1),
        vgetq_lane_u32(ac1Hi32, 2),
        vgetq_lane_u32(ac1Hi32, 3),
    };
    constexpr int NumBlocks1 = L2Input / 4;
    for (int b = 0; b < NumBlocks1; ++b) {
        const std::uint32_t x = ac1Blocks[b];
        const std::int8_t *col = fc1WeightCol + b * (L3 * 4);
        for (int i = 0; i < 8; ++i) {
            neonAdd4Neurons(l1[i], x, col + i * 16);
        }
    }

    alignas(64) std::array<std::uint8_t, L3> ac2{};
    for (int i = 0; i < 2; ++i) {
        const int16x4_t a = vqmovn_s32(vshrq_n_s32(l1[i * 4 + 0], WeightScaleBits));
        const int16x4_t b = vqmovn_s32(vshrq_n_s32(l1[i * 4 + 1], WeightScaleBits));
        const int16x4_t c = vqmovn_s32(vshrq_n_s32(l1[i * 4 + 2], WeightScaleBits));
        const int16x4_t d = vqmovn_s32(vshrq_n_s32(l1[i * 4 + 3], WeightScaleBits));
        const int16x8_t ab = vminq_s16(vmaxq_s16(vcombine_s16(a, b), zero), max127);
        const int16x8_t cd = vminq_s16(vmaxq_s16(vcombine_s16(c, d), zero), max127);
        vst1q_u8(ac2.data() + i * 16,
                 vcombine_u8(vqmovun_s16(ab), vqmovun_s16(cd)));
    }

    int32x4_t sum2 = vdupq_n_s32(0);
    for (int i = 0; i < L3; i += 16) {
        const int8x16_t a = vreinterpretq_s8_u8(vld1q_u8(ac2.data() + i));
        const int8x16_t w = vld1q_s8(fc2Weight + i);
#if defined(__ARM_FEATURE_DOTPROD)
        sum2 = vdotq_s32(sum2, a, w);
#else
        const int16x8_t m0 = vmull_s8(vget_low_s8(a), vget_low_s8(w));
        const int16x8_t m1 = vmull_s8(vget_high_s8(a), vget_high_s8(w));
        sum2 = vpadalq_s16(sum2, vpaddq_s16(m0, m1));
#endif
    }
    const std::int32_t fc2Out = fc2Bias + vaddvq_s32(sum2);
    return fc2Out + fwdOut;
}

#endif

void dispatchApplyDelta(const std::int16_t *srcVal, const std::int32_t *srcPsqt,
                        std::int16_t *dstVal, std::int32_t *dstPsqt,
                        const std::int16_t *const *subW,
                        const std::int32_t *const *subP, int subCount,
                        const std::int16_t *const *addW,
                        const std::int32_t *const *addP, int addCount,
                        std::int16_t *dst2Val = nullptr,
                        std::int32_t *dst2Psqt = nullptr) {
#if defined(NNUE_X86_64)
    if (g_simdArch == SimdArch::Avx512Vnni || g_simdArch == SimdArch::Avx512) {
        applyDeltaAvx512(srcVal, srcPsqt, dstVal, dstPsqt, subW, subP, subCount,
                         addW, addP, addCount, dst2Val, dst2Psqt);
        return;
    }
    if (g_simdArch == SimdArch::Avx2) {
        applyDeltaAvx2(srcVal, srcPsqt, dstVal, dstPsqt, subW, subP, subCount,
                       addW, addP, addCount, dst2Val, dst2Psqt);
        return;
    }
    if (g_simdArch == SimdArch::Sse41) {
        applyDeltaSse41(srcVal, srcPsqt, dstVal, dstPsqt, subW, subP, subCount,
                        addW, addP, addCount, dst2Val, dst2Psqt);
        return;
    }
#elif defined(NNUE_ARM64)
    applyDeltaNeon(srcVal, srcPsqt, dstVal, dstPsqt, subW, subP, subCount,
                   addW, addP, addCount, dst2Val, dst2Psqt);
    return;
#endif
    applyDeltaScalar(srcVal, srcPsqt, dstVal, dstPsqt, subW, subP, subCount,
                     addW, addP, addCount, dst2Val, dst2Psqt);
}

void dispatchAccumulateFeatures(const std::int16_t *baseVal,
                                std::int16_t *dstVal, std::int32_t *dstPsqt,
                                const std::int16_t *const *addW,
                                const std::int32_t *const *addP, int addCount,
                                std::int16_t *dst2Val = nullptr,
                                std::int32_t *dst2Psqt = nullptr) {
#if defined(NNUE_X86_64)
    if (g_simdArch == SimdArch::Avx512Vnni || g_simdArch == SimdArch::Avx512) {
        accumulateFeaturesAvx512(baseVal, dstVal, dstPsqt, addW, addP, addCount,
                                 dst2Val, dst2Psqt);
        return;
    }
    if (g_simdArch == SimdArch::Avx2) {
        accumulateFeaturesAvx2(baseVal, dstVal, dstPsqt, addW, addP, addCount,
                               dst2Val, dst2Psqt);
        return;
    }
    if (g_simdArch == SimdArch::Sse41) {
        accumulateFeaturesSse41(baseVal, dstVal, dstPsqt, addW, addP, addCount,
                                dst2Val, dst2Psqt);
        return;
    }
#elif defined(NNUE_ARM64)
    accumulateFeaturesNeon(baseVal, dstVal, dstPsqt, addW, addP, addCount,
                           dst2Val, dst2Psqt);
    return;
#endif
    accumulateFeaturesScalar(baseVal, dstVal, dstPsqt, addW, addP, addCount,
                             dst2Val, dst2Psqt);
}

std::int32_t dispatchForwardNetwork(const std::int16_t *stmVal,
                                    const std::int16_t *oppVal,
                                    const std::int32_t *fc0Bias,
                                    const std::int8_t *fc0WeightCol,
                                    const std::int32_t *fc1Bias,
                                    const std::int8_t *fc1WeightCol,
                                    std::int32_t fc2Bias,
                                    const std::int8_t *fc2Weight) {
#if defined(NNUE_X86_64)
    if (g_simdArch == SimdArch::Avx512Vnni) {
        return forwardNetworkAvx512Vnni(stmVal, oppVal, fc0Bias, fc0WeightCol,
                                        fc1Bias, fc1WeightCol, fc2Bias, fc2Weight);
    }
    if (g_simdArch == SimdArch::Avx512) {
        return forwardNetworkAvx512(stmVal, oppVal, fc0Bias, fc0WeightCol,
                                    fc1Bias, fc1WeightCol, fc2Bias, fc2Weight);
    }
    if (g_simdArch == SimdArch::Avx2) {
        return forwardNetworkAvx2(stmVal, oppVal, fc0Bias, fc0WeightCol,
                                  fc1Bias, fc1WeightCol, fc2Bias, fc2Weight);
    }
    if (g_simdArch == SimdArch::Sse41) {
        return forwardNetworkSse41(stmVal, oppVal, fc0Bias, fc0WeightCol,
                                   fc1Bias, fc1WeightCol, fc2Bias, fc2Weight);
    }
#elif defined(NNUE_ARM64)
    return forwardNetworkNeon(stmVal, oppVal, fc0Bias, fc0WeightCol,
                              fc1Bias, fc1WeightCol, fc2Bias, fc2Weight);
#endif
    return forwardNetworkScalar(stmVal, oppVal, fc0Bias, fc0WeightCol,
                                fc1Bias, fc1WeightCol, fc2Bias, fc2Weight);
}

std::mutex g_activeNetworkMutex;
std::shared_ptr<const Network> g_activeNetwork;

} // namespace

bool isSimdBackendSupported(SimdBackend backend) {
    if (backend == SimdBackend::Auto || backend == SimdBackend::Scalar) {
        return true;
    }
#if defined(NNUE_X86_64)
    switch (backend) {
    case SimdBackend::Avx512Vnni: return cpuSupportsBackend(SimdArch::Avx512Vnni);
    case SimdBackend::Avx512:     return cpuSupportsBackend(SimdArch::Avx512);
    case SimdBackend::Avx2:       return cpuSupportsBackend(SimdArch::Avx2);
    case SimdBackend::Sse41:      return cpuSupportsBackend(SimdArch::Sse41);
    default:                      return false;
    }
#elif defined(NNUE_ARM64)
    return backend == SimdBackend::Neon;
#else
    return false;
#endif
}

const char *activeSimdBackend() {
#if defined(NNUE_X86_64)
    switch (g_simdArch) {
    case SimdArch::Avx512Vnni: return "AVX-512-VNNI";
    case SimdArch::Avx512:     return "AVX-512";
    case SimdArch::Avx2:       return "AVX2";
    case SimdArch::Sse41:      return "SSE4.1";
    case SimdArch::Scalar:     return "Scalar";
    }
    return "Scalar";
#elif defined(NNUE_ARM64)
#if defined(__ARM_FEATURE_DOTPROD)
    return "NEON-DotProd";
#else
    return "NEON";
#endif
#else
    return "Scalar";
#endif
}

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

    // Reusable scratch buffers for row-major weights discarded after transposing.
    std::vector<std::int8_t> fc0Raw(static_cast<std::size_t>(L2Padded) * L1);
    std::vector<std::int8_t> fc1Raw(static_cast<std::size_t>(L3) * L2Input);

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
        if (!reader.readBytes(fc0Raw.data(), fc0Raw.size())) {
            clear();
            return false;
        }
        for (int i = 0; i < L3; ++i) {
            if (!reader.readI32(stack.fc1Bias[i])) {
                clear();
                return false;
            }
        }
        if (!reader.readBytes(fc1Raw.data(), fc1Raw.size())) {
            clear();
            return false;
        }
        if (!reader.readI32(stack.fc2Bias) ||
            !reader.readBytes(stack.fc2Weight.data(), stack.fc2Weight.size())) {
            clear();
            return false;
        }

        // Pre-transpose fc0 and fc1 into 4-byte column-packed blocks.
        for (int b = 0; b < L1 / 4; ++b) {
            for (int n = 0; n < L2Padded; ++n) {
                for (int r = 0; r < 4; ++r) {
                    stack.fc0WeightCol[(b * L2Padded + n) * 4 + r] =
                        fc0Raw[static_cast<std::size_t>(n) * L1 + 4 * b + r];
                }
            }
        }
        for (int b = 0; b < L2Input / 4; ++b) {
            for (int n = 0; n < L3; ++n) {
                for (int r = 0; r < 4; ++r) {
                    stack.fc1WeightCol[(b * L3 + n) * 4 + r] =
                        fc1Raw[static_cast<std::size_t>(n) * L2Input + 4 * b + r];
                }
            }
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
    psqtWeights_.clear();
}

void Network::refreshPerspective(const HeuristicSearch::FastBoard &pos,
                                 int perspective, Accumulator &acc) const {
    const int kingSq = pos.kingSq[perspective];
    if (kingSq >= 64) {
        acc.valid[perspective] = false;
        return;
    }

    const std::int16_t *addW[MaxFeaturesPerRefresh];
    const std::int32_t *addP[MaxFeaturesPerRefresh];
    int addCount = 0;

    for (int colorIdx = 0; colorIdx < 2; ++colorIdx) {
        const auto color = static_cast<HeuristicSearch::FastColor>(colorIdx);
        for (int pt = HeuristicSearch::Pawn; pt <= HeuristicSearch::King; ++pt) {
            const auto piece = static_cast<HeuristicSearch::FastPiece>(pt);
            HeuristicSearch::Bitboard bb = pos.pieces(color, piece);
            while (bb != 0 && addCount < MaxFeaturesPerRefresh) {
                const int sq = HeuristicSearch::popLsb(bb);
                const int idx = featureIndex(perspective, kingSq, sq, color, piece);
                addW[addCount] = ftWeights_.data() + static_cast<std::size_t>(idx) * L1;
                addP[addCount] = psqtWeights_.data() + static_cast<std::size_t>(idx) * PsqtBuckets;
                ++addCount;
            }
        }
    }

    dispatchAccumulateFeatures(ftBiases_.data(),
                               acc.values[perspective].data(),
                               acc.psqt[perspective].data(),
                               addW, addP, addCount);
    acc.valid[perspective] = true;
}

void Network::refreshAccumulator(const HeuristicSearch::FastBoard &pos,
                                 Accumulator &acc) const {
    refreshPerspective(pos, HeuristicSearch::White, acc);
    refreshPerspective(pos, HeuristicSearch::Black, acc);
}

void Network::refreshPerspectiveWithCache(const HeuristicSearch::FastBoard &pos,
                                          int perspective, Accumulator &acc,
                                          FinnyTable &cache) const {
    if (cache.owner != this) {
        cache.clear();
        cache.owner = this;
    }
    const int kingSq = pos.kingSq[perspective];
    if (kingSq >= 64) {
        acc.valid[perspective] = false;
        return;
    }

    const int ksqSf = kingSq ^ 56;
    const int verticalFlip = (perspective == HeuristicSearch::White) ? 0 : 56;
    const int mirror = ((ksqSf & 7) < 4) ? 1 : 0;
    const int bucket = kingBucketForSfSquare(ksqSf ^ verticalFlip);
    FinnyEntry &entry = cache.entries[perspective][mirror * 32 + bucket];

    if (entry.valid) {
        const std::int16_t *subW[MaxFeaturesPerRefresh];
        const std::int32_t *subP[MaxFeaturesPerRefresh];
        const std::int16_t *addW[MaxFeaturesPerRefresh];
        const std::int32_t *addP[MaxFeaturesPerRefresh];
        int subCount = 0;
        int addCount = 0;
        bool overflow = false;

        for (int colorIdx = 0; colorIdx < 2 && !overflow; ++colorIdx) {
            const auto color = static_cast<HeuristicSearch::FastColor>(colorIdx);
            for (int pt = HeuristicSearch::Pawn; pt <= HeuristicSearch::King; ++pt) {
                const auto piece = static_cast<HeuristicSearch::FastPiece>(pt);
                const HeuristicSearch::Bitboard prevBB =
                    entry.byColor[colorIdx] & entry.byType[pt];
                const HeuristicSearch::Bitboard currBB = pos.pieces(color, piece);
                HeuristicSearch::Bitboard removed = prevBB & ~currBB;
                HeuristicSearch::Bitboard added = currBB & ~prevBB;

                while (removed != 0) {
                    if (subCount >= MaxFeaturesPerRefresh) {
                        overflow = true;
                        break;
                    }
                    const int sq = HeuristicSearch::popLsb(removed);
                    const int idx = featureIndex(perspective, kingSq, sq, color, piece);
                    subW[subCount] = ftWeights_.data() + static_cast<std::size_t>(idx) * L1;
                    subP[subCount] = psqtWeights_.data() + static_cast<std::size_t>(idx) * PsqtBuckets;
                    ++subCount;
                }
                while (added != 0 && !overflow) {
                    if (addCount >= MaxFeaturesPerRefresh) {
                        overflow = true;
                        break;
                    }
                    const int sq = HeuristicSearch::popLsb(added);
                    const int idx = featureIndex(perspective, kingSq, sq, color, piece);
                    addW[addCount] = ftWeights_.data() + static_cast<std::size_t>(idx) * L1;
                    addP[addCount] = psqtWeights_.data() + static_cast<std::size_t>(idx) * PsqtBuckets;
                    ++addCount;
                }
            }
        }

        const int totalPieces = std::popcount(pos.occupancy());
        if (!overflow && subCount + addCount < totalPieces) {
            if (subCount > 0 || addCount > 0) {
                // Fused single-pass dual-store updates both FinnyEntry and acc
                // without an extra 3 KiB read+copy pass.
                dispatchApplyDelta(entry.values.data(), entry.psqt.data(),
                                   entry.values.data(), entry.psqt.data(),
                                   subW, subP, subCount, addW, addP, addCount,
                                   acc.values[perspective].data(),
                                   acc.psqt[perspective].data());
            } else {
                std::memcpy(acc.values[perspective].data(), entry.values.data(),
                            sizeof(std::int16_t) * L1);
                acc.psqt[perspective] = entry.psqt;
            }
            entry.byColor = pos.byColor;
            entry.byType = pos.byType;
            acc.valid[perspective] = true;
            return;
        }
    }

    // Full rebuild into both Finny entry and accumulator in one SIMD pass.
    const std::int16_t *addW[MaxFeaturesPerRefresh];
    const std::int32_t *addP[MaxFeaturesPerRefresh];
    int addCount = 0;
    for (int colorIdx = 0; colorIdx < 2; ++colorIdx) {
        const auto color = static_cast<HeuristicSearch::FastColor>(colorIdx);
        for (int pt = HeuristicSearch::Pawn; pt <= HeuristicSearch::King; ++pt) {
            const auto piece = static_cast<HeuristicSearch::FastPiece>(pt);
            HeuristicSearch::Bitboard bb = pos.pieces(color, piece);
            while (bb != 0 && addCount < MaxFeaturesPerRefresh) {
                const int sq = HeuristicSearch::popLsb(bb);
                const int idx = featureIndex(perspective, kingSq, sq, color, piece);
                addW[addCount] = ftWeights_.data() + static_cast<std::size_t>(idx) * L1;
                addP[addCount] = psqtWeights_.data() + static_cast<std::size_t>(idx) * PsqtBuckets;
                ++addCount;
            }
        }
    }

    dispatchAccumulateFeatures(ftBiases_.data(),
                               entry.values.data(), entry.psqt.data(),
                               addW, addP, addCount,
                               acc.values[perspective].data(),
                               acc.psqt[perspective].data());
    entry.byColor = pos.byColor;
    entry.byType = pos.byType;
    entry.valid = true;
    acc.valid[perspective] = true;
}

void Network::updatePerspective(int kingSq, int perspective,
                                const Accumulator &src,
                                const DirtyUpdate &update,
                                Accumulator &dst) const {
    const std::int16_t *subW[3];
    const std::int32_t *subP[3];
    const std::int16_t *addW[3];
    const std::int32_t *addP[3];

    for (int i = 0; i < update.removedCount; ++i) {
        const auto &c = update.removed[i];
        const int idx = featureIndex(perspective, kingSq, c.sq, c.color, c.piece);
        subW[i] = ftWeights_.data() + static_cast<std::size_t>(idx) * L1;
        subP[i] = psqtWeights_.data() + static_cast<std::size_t>(idx) * PsqtBuckets;
    }
    for (int i = 0; i < update.addedCount; ++i) {
        const auto &c = update.added[i];
        const int idx = featureIndex(perspective, kingSq, c.sq, c.color, c.piece);
        addW[i] = ftWeights_.data() + static_cast<std::size_t>(idx) * L1;
        addP[i] = psqtWeights_.data() + static_cast<std::size_t>(idx) * PsqtBuckets;
    }

    dispatchApplyDelta(src.values[perspective].data(),
                       src.psqt[perspective].data(),
                       dst.values[perspective].data(),
                       dst.psqt[perspective].data(),
                       subW, subP, update.removedCount,
                       addW, addP, update.addedCount);
    dst.valid[perspective] = true;
}

void Network::updatePerspectiveMerged(int kingSq, int perspective,
                                      const Accumulator &src,
                                      const DirtyUpdate *const *updates,
                                      int updateCount,
                                      Accumulator &dst) const {
    if (updateCount <= 0) {
        if (&src != &dst) {
            std::memcpy(dst.values[perspective].data(),
                        src.values[perspective].data(),
                        sizeof(std::int16_t) * L1);
            dst.psqt[perspective] = src.psqt[perspective];
        }
        dst.valid[perspective] = true;
        return;
    }
    if (updateCount == 1) {
        updatePerspective(kingSq, perspective, src, *updates[0], dst);
        return;
    }

    constexpr int MaxMerged = 32;
    int subIdx[MaxMerged];
    int addIdx[MaxMerged];
    int subCount = 0;
    int addCount = 0;
    bool overflow = false;

    for (int u = 0; u < updateCount && !overflow; ++u) {
        const DirtyUpdate &upd = *updates[u];
        for (int i = 0; i < upd.removedCount; ++i) {
            const auto &c = upd.removed[i];
            const int idx = featureIndex(perspective, kingSq, c.sq, c.color, c.piece);
            // Cancel if this feature was added by an earlier ply in the chain.
            bool cancelled = false;
            for (int a = 0; a < addCount; ++a) {
                if (addIdx[a] == idx) {
                    addIdx[a] = addIdx[--addCount];
                    cancelled = true;
                    break;
                }
            }
            if (!cancelled) {
                if (subCount >= MaxMerged) {
                    overflow = true;
                    break;
                }
                subIdx[subCount++] = idx;
            }
        }
        for (int i = 0; i < upd.addedCount && !overflow; ++i) {
            const auto &c = upd.added[i];
            const int idx = featureIndex(perspective, kingSq, c.sq, c.color, c.piece);
            // Cancel if this feature was removed by an earlier ply in the chain.
            bool cancelled = false;
            for (int s = 0; s < subCount; ++s) {
                if (subIdx[s] == idx) {
                    subIdx[s] = subIdx[--subCount];
                    cancelled = true;
                    break;
                }
            }
            if (!cancelled) {
                if (addCount >= MaxMerged) {
                    overflow = true;
                    break;
                }
                addIdx[addCount++] = idx;
            }
        }
    }

    if (overflow) {
        // Rare very long chain fallback: apply sequentially in-place into `dst`.
        updatePerspective(kingSq, perspective, src, *updates[0], dst);
        for (int u = 1; u < updateCount; ++u) {
            updatePerspective(kingSq, perspective, dst, *updates[u], dst);
        }
        return;
    }

    if (subCount == 0 && addCount == 0) {
        if (&src != &dst) {
            std::memcpy(dst.values[perspective].data(),
                        src.values[perspective].data(),
                        sizeof(std::int16_t) * L1);
            dst.psqt[perspective] = src.psqt[perspective];
        }
        dst.valid[perspective] = true;
        return;
    }

    const std::int16_t *subW[MaxMerged];
    const std::int32_t *subP[MaxMerged];
    const std::int16_t *addW[MaxMerged];
    const std::int32_t *addP[MaxMerged];
    for (int i = 0; i < subCount; ++i) {
        subW[i] = ftWeights_.data() + static_cast<std::size_t>(subIdx[i]) * L1;
        subP[i] = psqtWeights_.data() + static_cast<std::size_t>(subIdx[i]) * PsqtBuckets;
    }
    for (int i = 0; i < addCount; ++i) {
        addW[i] = ftWeights_.data() + static_cast<std::size_t>(addIdx[i]) * L1;
        addP[i] = psqtWeights_.data() + static_cast<std::size_t>(addIdx[i]) * PsqtBuckets;
    }

    dispatchApplyDelta(src.values[perspective].data(),
                       src.psqt[perspective].data(),
                       dst.values[perspective].data(),
                       dst.psqt[perspective].data(),
                       subW, subP, subCount,
                       addW, addP, addCount);
    dst.valid[perspective] = true;
}

void Network::updateAccumulator(const HeuristicSearch::FastBoard &pos,
                                const Accumulator &src,
                                const DirtyUpdate &update,
                                Accumulator &dst) const {
    for (int persp = 0; persp < 2; ++persp) {
        if (!src.valid[persp] || update.kingMoved[persp] ||
            pos.kingSq[persp] >= 64) {
            refreshPerspective(pos, persp, dst);
            continue;
        }
        updatePerspective(pos.kingSq[persp], persp, src, update, dst);
    }
}

int Network::evaluateFromAccumulator(const HeuristicSearch::FastBoard &pos,
                                     const Accumulator &acc) const {
    const int stm = static_cast<int>(pos.sideToMove);
    const int opp = stm ^ 1;
    const int pieceCount = std::popcount(pos.occupancy());
    const int bucket = std::clamp((pieceCount - 1) / 4, 0, LayerStacks - 1);
    const LayerStack &stack = stacks_[bucket];

    const std::int32_t posVal = dispatchForwardNetwork(
        acc.values[stm].data(), acc.values[opp].data(),
        stack.fc0Bias.data(), stack.fc0WeightCol.data(),
        stack.fc1Bias.data(), stack.fc1WeightCol.data(),
        stack.fc2Bias, stack.fc2Weight.data());

    return scaleNnueToCentipawns(pos, acc, stm, bucket, posVal);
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

int Network::evaluateBoardWithBackend(const HeuristicSearch::FastBoard &pos,
                                      SimdBackend backend) const {
    if (backend == SimdBackend::Auto || !isSimdBackendSupported(backend)) {
        return evaluateBoard(pos);
    }

    Accumulator acc;
    for (int persp = 0; persp < 2; ++persp) {
        const int kingSq = pos.kingSq[persp];
        if (kingSq >= 64) {
            return 0;
        }
        const std::int16_t *addW[MaxFeaturesPerRefresh];
        const std::int32_t *addP[MaxFeaturesPerRefresh];
        int addCount = 0;
        for (int colorIdx = 0; colorIdx < 2; ++colorIdx) {
            const auto color = static_cast<HeuristicSearch::FastColor>(colorIdx);
            for (int pt = HeuristicSearch::Pawn; pt <= HeuristicSearch::King; ++pt) {
                const auto piece = static_cast<HeuristicSearch::FastPiece>(pt);
                HeuristicSearch::Bitboard bb = pos.pieces(color, piece);
                while (bb != 0 && addCount < MaxFeaturesPerRefresh) {
                    const int sq = HeuristicSearch::popLsb(bb);
                    const int idx = featureIndex(persp, kingSq, sq, color, piece);
                    addW[addCount] = ftWeights_.data() + static_cast<std::size_t>(idx) * L1;
                    addP[addCount] = psqtWeights_.data() + static_cast<std::size_t>(idx) * PsqtBuckets;
                    ++addCount;
                }
            }
        }
        switch (backend) {
#if defined(NNUE_X86_64)
        case SimdBackend::Avx512Vnni:
        case SimdBackend::Avx512:
            accumulateFeaturesAvx512(ftBiases_.data(), acc.values[persp].data(),
                                     acc.psqt[persp].data(), addW, addP, addCount);
            break;
        case SimdBackend::Avx2:
            accumulateFeaturesAvx2(ftBiases_.data(), acc.values[persp].data(),
                                   acc.psqt[persp].data(), addW, addP, addCount);
            break;
        case SimdBackend::Sse41:
            accumulateFeaturesSse41(ftBiases_.data(), acc.values[persp].data(),
                                    acc.psqt[persp].data(), addW, addP, addCount);
            break;
#elif defined(NNUE_ARM64)
        case SimdBackend::Neon:
            accumulateFeaturesNeon(ftBiases_.data(), acc.values[persp].data(),
                                   acc.psqt[persp].data(), addW, addP, addCount);
            break;
#endif
        default:
            accumulateFeaturesScalar(ftBiases_.data(), acc.values[persp].data(),
                                     acc.psqt[persp].data(), addW, addP, addCount);
            break;
        }
        acc.valid[persp] = true;
    }

    const int stm = static_cast<int>(pos.sideToMove);
    const int opp = stm ^ 1;
    const int pieceCount = std::popcount(pos.occupancy());
    const int bucket = std::clamp((pieceCount - 1) / 4, 0, LayerStacks - 1);
    const LayerStack &stack = stacks_[bucket];

    std::int32_t posVal = 0;
    switch (backend) {
#if defined(NNUE_X86_64)
    case SimdBackend::Avx512Vnni:
        posVal = forwardNetworkAvx512Vnni(
            acc.values[stm].data(), acc.values[opp].data(),
            stack.fc0Bias.data(), stack.fc0WeightCol.data(),
            stack.fc1Bias.data(), stack.fc1WeightCol.data(),
            stack.fc2Bias, stack.fc2Weight.data());
        break;
    case SimdBackend::Avx512:
        posVal = forwardNetworkAvx512(
            acc.values[stm].data(), acc.values[opp].data(),
            stack.fc0Bias.data(), stack.fc0WeightCol.data(),
            stack.fc1Bias.data(), stack.fc1WeightCol.data(),
            stack.fc2Bias, stack.fc2Weight.data());
        break;
    case SimdBackend::Avx2:
        posVal = forwardNetworkAvx2(
            acc.values[stm].data(), acc.values[opp].data(),
            stack.fc0Bias.data(), stack.fc0WeightCol.data(),
            stack.fc1Bias.data(), stack.fc1WeightCol.data(),
            stack.fc2Bias, stack.fc2Weight.data());
        break;
    case SimdBackend::Sse41:
        posVal = forwardNetworkSse41(
            acc.values[stm].data(), acc.values[opp].data(),
            stack.fc0Bias.data(), stack.fc0WeightCol.data(),
            stack.fc1Bias.data(), stack.fc1WeightCol.data(),
            stack.fc2Bias, stack.fc2Weight.data());
        break;
#elif defined(NNUE_ARM64)
    case SimdBackend::Neon:
        posVal = forwardNetworkNeon(
            acc.values[stm].data(), acc.values[opp].data(),
            stack.fc0Bias.data(), stack.fc0WeightCol.data(),
            stack.fc1Bias.data(), stack.fc1WeightCol.data(),
            stack.fc2Bias, stack.fc2Weight.data());
        break;
#endif
    default:
        posVal = forwardNetworkScalar(
            acc.values[stm].data(), acc.values[opp].data(),
            stack.fc0Bias.data(), stack.fc0WeightCol.data(),
            stack.fc1Bias.data(), stack.fc1WeightCol.data(),
            stack.fc2Bias, stack.fc2Weight.data());
        break;
    }

    return scaleNnueToCentipawns(pos, acc, stm, bucket, posVal);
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
