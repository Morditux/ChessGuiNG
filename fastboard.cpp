#include "fastboard.h"

#include <algorithm>
#include <limits>
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_MSC_VER)
#include <cpuid.h>
#endif

namespace HeuristicSearch {

namespace {

constexpr quint64 ZobristPawnBase = 0x9E3779B97F4A7C15ULL;
constexpr std::array<quint64, 2> ZobristNonPawnBase = {
    0x517CC1B727220A95ULL, 0xD2B74407B1CE6E93ULL};

// Matches Rules's ZobristTable PRNG sequence bit-for-bit so FastBoard::hash and
// FastBoard::repetitionHash() align directly with Rules::repetitionHistory().
struct FastZobristTable {
    std::array<std::array<std::array<quint64, 64>, 7>, 2> pieces{};
    quint64 sideToMove = 0;
    std::array<quint64, 16> castling{};
    std::array<quint64, 8> enPassantFile{};

    constexpr FastZobristTable() {
        quint64 state = 0x2545F4914F6CDD1DULL;
        const auto next = [&state]() -> quint64 {
            state += 0x9E3779B97F4A7C15ULL;
            quint64 z = state;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
            return z ^ (z >> 31);
        };
        for (int c = 0; c < 2; ++c) {
            for (int pt = 1; pt <= 6; ++pt) {
                for (int sq = 0; sq < 64; ++sq) {
                    pieces[c][pt][sq] = next();
                }
            }
        }
        sideToMove = next();
        const quint64 wk = next();
        const quint64 wq = next();
        const quint64 bk = next();
        const quint64 bq = next();
        for (int mask = 0; mask < 16; ++mask) {
            quint64 key = 0;
            if ((mask & WhiteKingSide) != 0) {
                key ^= wk;
            }
            if ((mask & WhiteQueenSide) != 0) {
                key ^= wq;
            }
            if ((mask & BlackKingSide) != 0) {
                key ^= bk;
            }
            if ((mask & BlackQueenSide) != 0) {
                key ^= bq;
            }
            castling[mask] = key;
        }
        for (int f = 0; f < 8; ++f) {
            enPassantFile[f] = next();
        }
    }
};

constexpr FastZobristTable FastZobrist{};

constexpr std::array<uint8_t, 64> buildCastlingMask() {
    std::array<uint8_t, 64> mask{};
    mask.fill(0xFF);
    mask[0] = static_cast<uint8_t>(~BlackQueenSide);                  // a8
    mask[4] = static_cast<uint8_t>(~(BlackKingSide | BlackQueenSide)); // e8
    mask[7] = static_cast<uint8_t>(~BlackKingSide);                   // h8
    mask[56] = static_cast<uint8_t>(~WhiteQueenSide);                 // a1
    mask[60] = static_cast<uint8_t>(~(WhiteKingSide | WhiteQueenSide)); // e1
    mask[63] = static_cast<uint8_t>(~WhiteKingSide);                  // h1
    return mask;
}

constexpr std::array<uint8_t, 64> CastlingMask = buildCastlingMask();

constexpr Bitboard slidingRay(int sq, Bitboard occ, bool bishop) {
    constexpr int bDr[4] = {-1, -1, 1, 1};
    constexpr int bDc[4] = {-1, 1, -1, 1};
    constexpr int rDr[4] = {-1, 1, 0, 0};
    constexpr int rDc[4] = {0, 0, -1, 1};
    const int *dr = bishop ? bDr : rDr;
    const int *dc = bishop ? bDc : rDc;
    Bitboard res = 0;
    const int r0 = sq >> 3;
    const int c0 = sq & 7;
    for (int d = 0; d < 4; ++d) {
        int r = r0 + dr[d];
        int c = c0 + dc[d];
        while (r >= 0 && r < 8 && c >= 0 && c < 8) {
            const Bitboard bit = squareBB(r * 8 + c);
            res |= bit;
            if ((occ & bit) != 0) {
                break;
            }
            r += dr[d];
            c += dc[d];
        }
    }
    return res;
}

constexpr Bitboard relevantMask(int sq, bool bishop) {
    const Bitboard edges = ((Rank1 | Rank8) & ~(Rank8 << (sq & 56))) |
                           ((FileA | FileH) & ~(FileA << (sq & 7)));
    return slidingRay(sq, 0, bishop) & ~edges;
}

constexpr std::array<Bitboard, 64> RookMagics = {
    0x1080004008801020ULL, 0x0840092002c03000ULL, 0x1900200010400900ULL, 0x0880100008000480ULL,
    0x4200100420080200ULL, 0x8100020100080400ULL, 0x0200040110886200ULL, 0x0200008040220411ULL,
    0x0404800084400220ULL, 0x0000401000402000ULL, 0x0086001081220440ULL, 0x0408800800100280ULL,
    0x000a001201040820ULL, 0x8848800200840080ULL, 0x4001000100040200ULL, 0x0442000102105084ULL,
    0x9080010020804100ULL, 0x0040404000201009ULL, 0x0000808010002009ULL, 0x2200090021d00100ULL,
    0x0008008008040080ULL, 0x0004004002010040ULL, 0x0011040008015042ULL, 0x00000a0001768104ULL,
    0x0000800080204009ULL, 0x2010004140002001ULL, 0x9800200280100080ULL, 0x1000100080080080ULL,
    0x0442000a00049020ULL, 0x2100040080020080ULL, 0x0800120400900148ULL, 0x0010040a00128541ULL,
    0x2800804000800030ULL, 0x1010002000400041ULL, 0x4000200011004100ULL, 0x0610008410800800ULL,
    0x0400802402800800ULL, 0xc100020080800400ULL, 0x0002000802000401ULL, 0x0182085882000401ULL,
    0x0220204000808000ULL, 0x2860100040024022ULL, 0x0001002004110040ULL, 0x99101042000a0020ULL,
    0x0004080004008080ULL, 0x0010040002008080ULL, 0x2012004881020004ULL, 0x8300842444820011ULL,
    0x0088403882010200ULL, 0x0820400080210100ULL, 0x0110910040a00300ULL, 0x0801100280080480ULL,
    0x0242009008200600ULL, 0x1002000489500200ULL, 0x0040800200010080ULL, 0x0091800041000080ULL,
    0x0000209300488001ULL, 0x04c1002414824001ULL, 0x020020000b001041ULL, 0x7000100004200901ULL,
    0x8002002004100802ULL, 0x30010002084c0007ULL, 0x0888221800813004ULL, 0x4000002840840112ULL,
};

constexpr std::array<Bitboard, 64> BishopMagics = {
    0xa010041108003100ULL, 0x006082020a002900ULL, 0x6810010619200000ULL, 0x08281a0520000408ULL,
    0x0001104001000400ULL, 0x0018901008048400ULL, 0x00040a0210245280ULL, 0x000200210808a402ULL,
    0x9140048410821200ULL, 0x0800091010820041ULL, 0x20504804832202c0ULL, 0x0100091401081000ULL,
    0x8021011140000012ULL, 0x0810020804450400ULL, 0x208b0542109008a2ULL, 0x0080084a08040204ULL,
    0x0040e2a80811244cULL, 0x2505022008008108ULL, 0x0430220100420040ULL, 0x010a040420220040ULL,
    0x1105000290400000ULL, 0x0093001200822120ULL, 0x4000a62048043004ULL, 0x280120048a015004ULL,
    0x006090002a020814ULL, 0x44042000240800d0ULL, 0x01102800040a4400ULL, 0x1004080080220040ULL,
    0x0001001011004024ULL, 0x0010044000805040ULL, 0x0914041200820100ULL, 0x0004821012821480ULL,
    0x0024040500c05021ULL, 0x0088611002080200ULL, 0x0116080a00040020ULL, 0x4000020080080080ULL,
    0x2450450140840040ULL, 0x0000880201484100ULL, 0x0222020404020092ULL, 0x8081110600002e00ULL,
    0x2842101105000801ULL, 0x1100809008001025ULL, 0x00020202221c0400ULL, 0x0422014022009020ULL,
    0x0210046102100c00ULL, 0xc004008082029102ULL, 0x00aa461801101200ULL, 0x0404080080201108ULL,
    0x020542108c205002ULL, 0x0410544804100100ULL, 0x0040910841100000ULL, 0x0400200042021100ULL,
    0x00004204850400c0ULL, 0x0200100410a42102ULL, 0x1040020801210102ULL, 0x0805040410420000ULL,
    0x2884804130100200ULL, 0x800c262201242000ULL, 0x1058000194108800ULL, 0x0014221054420204ULL,
    0x0104000012a02200ULL, 0x0200881003300100ULL, 0x0140400202840100ULL, 0x0402020801010201ULL,
};

void buildAttackTables(AttackTables &t) {
    constexpr int knightDr[8] = {-2, -2, -1, -1, 1, 1, 2, 2};
    constexpr int knightDc[8] = {-1, 1, -2, 2, -2, 2, -1, 1};
    constexpr int kingDr[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
    constexpr int kingDc[8] = {-1, 0, 1, -1, 1, -1, 0, 1};

    for (int sq = 0; sq < 64; ++sq) {
        const int r = sq >> 3;
        const int c = sq & 7;

        for (int i = 0; i < 8; ++i) {
            const int nr = r + knightDr[i];
            const int nc = c + knightDc[i];
            if (nr >= 0 && nr < 8 && nc >= 0 && nc < 8) {
                t.knight[sq] |= squareBB(nr * 8 + nc);
            }
            const int kr = r + kingDr[i];
            const int kc = c + kingDc[i];
            if (kr >= 0 && kr < 8 && kc >= 0 && kc < 8) {
                t.king[sq] |= squareBB(kr * 8 + kc);
            }
        }

        if (r > 0) {
            if (c > 0) {
                t.pawn[White][sq] |= squareBB((r - 1) * 8 + (c - 1));
            }
            if (c < 7) {
                t.pawn[White][sq] |= squareBB((r - 1) * 8 + (c + 1));
            }
        }
        if (r < 7) {
            if (c > 0) {
                t.pawn[Black][sq] |= squareBB((r + 1) * 8 + (c - 1));
            }
            if (c < 7) {
                t.pawn[Black][sq] |= squareBB((r + 1) * 8 + (c + 1));
            }
        }

        t.fileLine[sq] = FileMask[c];

        Bitboard diag = 0;
        Bitboard anti = 0;
        for (int rr = 0; rr < 8; ++rr) {
            for (int cc = 0; cc < 8; ++cc) {
                if (rr - cc == r - c) {
                    diag |= squareBB(rr * 8 + cc);
                }
                if (rr + cc == r + c) {
                    anti |= squareBB(rr * 8 + cc);
                }
            }
        }
        t.diagLine[sq] = diag;
        t.antiDiagLine[sq] = anti;
        t.pseudoBishop[sq] = slidingRay(sq, 0, true);
        t.pseudoRook[sq] = slidingRay(sq, 0, false);
    }

    for (int sq1 = 0; sq1 < 64; ++sq1) {
        const int r1 = sq1 >> 3;
        const int c1 = sq1 & 7;
        for (int sq2 = 0; sq2 < 64; ++sq2) {
            if (sq1 == sq2) {
                continue;
            }
            const int r2 = sq2 >> 3;
            const int c2 = sq2 & 7;
            const int dr = r2 - r1;
            const int dc = c2 - c1;
            const bool ortho = (dr == 0 || dc == 0);
            const bool diag = (std::abs(dr) == std::abs(dc));
            if (!ortho && !diag) {
                continue;
            }
            t.lineBB[sq1][sq2] =
                (slidingRay(sq1, 0, diag) & slidingRay(sq2, 0, diag)) |
                squareBB(sq1) | squareBB(sq2);

            const int stepR = (dr > 0) - (dr < 0);
            const int stepC = (dc > 0) - (dc < 0);
            int rr = r1 + stepR;
            int cc = c1 + stepC;
            Bitboard between = 0;
            while (rr != r2 || cc != c2) {
                between |= squareBB(rr * 8 + cc);
                rr += stepR;
                cc += stepC;
            }
            t.betweenBB[sq1][sq2] = between;
        }
    }

}

void buildMagicTables(MagicTables &mt) {
    std::size_t offset = 0;

    for (int sq = 0; sq < 64; ++sq) {
        const Bitboard mask = relevantMask(sq, false);
        const int bits = std::popcount(mask);
        const int size = 1 << bits;
        const uint32_t shift = static_cast<uint32_t>(64 - bits);
        const Bitboard magic = RookMagics[sq];
        Bitboard *base = mt.table.data() + offset;
        mt.rook[sq] = {base, mask, magic, shift};

        Bitboard sub = 0;
        for (int i = 0; i < size; ++i) {
#if defined(CHESSGUI_FASTBOARD_PEXT)
            const std::size_t idx = static_cast<std::size_t>(_pext_u64(sub, mask));
#else
            const std::size_t idx = static_cast<std::size_t>((sub * magic) >> shift);
#endif
            base[idx] = slidingRay(sq, sub, false);
            sub = (sub - mask) & mask;
        }
        offset += static_cast<std::size_t>(size);
    }

    for (int sq = 0; sq < 64; ++sq) {
        const Bitboard mask = relevantMask(sq, true);
        const int bits = std::popcount(mask);
        const int size = 1 << bits;
        const uint32_t shift = static_cast<uint32_t>(64 - bits);
        const Bitboard magic = BishopMagics[sq];
        Bitboard *base = mt.table.data() + offset;
        mt.bishop[sq] = {base, mask, magic, shift};

        Bitboard sub = 0;
        for (int i = 0; i < size; ++i) {
#if defined(CHESSGUI_FASTBOARD_PEXT)
            const std::size_t idx = static_cast<std::size_t>(_pext_u64(sub, mask));
#else
            const std::size_t idx = static_cast<std::size_t>((sub * magic) >> shift);
#endif
            base[idx] = slidingRay(sq, sub, true);
            sub = (sub - mask) & mask;
        }
        offset += static_cast<std::size_t>(size);
    }

}

inline bool isCountedPiece(FastPiece pt) {
    return pt >= Knight && pt <= Queen;
}

void emitPawnMove(FastMove *&out, int from, int to, bool promotion) {
    if (promotion) {
        *out++ = makeFastMove(from, to, Queen);
        *out++ = makeFastMove(from, to, Rook);
        *out++ = makeFastMove(from, to, Bishop);
        *out++ = makeFastMove(from, to, Knight);
    } else {
        *out++ = makeFastMove(from, to);
    }
}

} // namespace

// Build the tables in place in static storage. Returning these (841 KiB for the
// magic table) by value risks a large stack temporary on static initialisation,
// and the magic entries store pointers into the table they belong to.
namespace {
struct AttackTablesStorage {
    AttackTables tables;
    AttackTablesStorage() { buildAttackTables(tables); }
};

struct MagicTablesStorage {
    MagicTables tables;
    MagicTablesStorage() { buildMagicTables(tables); }
};
} // namespace

const AttackTables &attackTablesInstance() {
    static const AttackTablesStorage storage;
    return storage.tables;
}

const MagicTables &magicTablesInstance() {
    static const MagicTablesStorage storage;
    return storage.tables;
}

const AttackTables &g_attackTables = attackTablesInstance();
const MagicTables &g_magicTables = magicTablesInstance();

bool hasFastBmi2Pext() {
#if defined(__x86_64__) || defined(_M_X64)
    auto cpuidLeaf = [](uint32_t leaf, uint32_t subleaf, uint32_t &eax,
                        uint32_t &ebx, uint32_t &ecx, uint32_t &edx) {
#ifdef _MSC_VER
        int regs[4] = {};
        __cpuidex(regs, static_cast<int>(leaf), static_cast<int>(subleaf));
        eax = static_cast<uint32_t>(regs[0]);
        ebx = static_cast<uint32_t>(regs[1]);
        ecx = static_cast<uint32_t>(regs[2]);
        edx = static_cast<uint32_t>(regs[3]);
#else
        __cpuid_count(leaf, subleaf, eax, ebx, ecx, edx);
#endif
    };
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    cpuidLeaf(0, 0, eax, ebx, ecx, edx);
    const uint32_t maxLeaf = eax;
    const bool isIntel = (ebx == 0x756E6547u && edx == 0x49656E69u &&
                          ecx == 0x6C65746Eu); // "GenuineIntel"
    const bool isAmd = (ebx == 0x68747541u && edx == 0x69746E65u &&
                        ecx == 0x444D4163u); // "AuthenticAMD"
    if (maxLeaf < 7) {
        return false;
    }
    cpuidLeaf(7, 0, eax, ebx, ecx, edx);
    if ((ebx & (1u << 8)) == 0) {
        return false; // No BMI2
    }
    if (isIntel) {
        return true; // Haswell+ all have fast hardware PEXT.
    }
    if (isAmd) {
        cpuidLeaf(1, 0, eax, ebx, ecx, edx);
        const uint32_t baseFamily = (eax >> 8) & 0xFu;
        const uint32_t extFamily = (eax >> 20) & 0xFFu;
        const uint32_t family =
            baseFamily == 0xFu ? (baseFamily + extFamily) : baseFamily;
        return family >= 0x19u; // Zen 3+ (excludes slow microcoded Zen 1/2 0x17).
    }
    return false;
#else
    return false;
#endif
}

FastBoard FastBoard::fromRules(const Rules &rules) {
    FastBoard pos;
    const Rules::Board &src = rules.board();
    for (int row = 0; row < 8; ++row) {
        for (int col = 0; col < 8; ++col) {
            const auto &sqPiece = src[row][col];
            if (!sqPiece.has_value() ||
                sqPiece->type == Rules::PieceType::None) {
                continue;
            }
            const int sq = row * 8 + col;
            const FastColor c =
                sqPiece->color == Rules::Color::White ? White : Black;
            const FastPiece pt = static_cast<FastPiece>(sqPiece->type);
            const Bitboard bit = squareBB(sq);
            pos.byColor[c] |= bit;
            pos.byType[pt] |= bit;
            pos.board[sq] = makePieceByte(c, pt);
            if (pt == King) {
                pos.kingSq[c] = static_cast<uint8_t>(sq);
            } else if (isCountedPiece(pt)) {
                ++pos.nonPawnCount[c];
            }
        }
    }

    pos.sideToMove =
        rules.currentPlayer() == Rules::Color::White ? White : Black;
    pos.halfmoveClock = rules.halfmoveClock();

    const auto hasUnmoved = [&src](int row, int col, Rules::Color color,
                                    Rules::PieceType type) {
        const auto &p = src[row][col];
        return p.has_value() && p->color == color && p->type == type &&
               !p->hasMoved;
    };
    if (hasUnmoved(7, 4, Rules::Color::White, Rules::PieceType::King)) {
        if (hasUnmoved(7, 7, Rules::Color::White, Rules::PieceType::Rook)) {
            pos.castling |= WhiteKingSide;
        }
        if (hasUnmoved(7, 0, Rules::Color::White, Rules::PieceType::Rook)) {
            pos.castling |= WhiteQueenSide;
        }
    }
    if (hasUnmoved(0, 4, Rules::Color::Black, Rules::PieceType::King)) {
        if (hasUnmoved(0, 7, Rules::Color::Black, Rules::PieceType::Rook)) {
            pos.castling |= BlackKingSide;
        }
        if (hasUnmoved(0, 0, Rules::Color::Black, Rules::PieceType::Rook)) {
            pos.castling |= BlackQueenSide;
        }
    }

    if (const auto last = rules.lastMove(); last.has_value()) {
        const auto &p = src[last->to.row][last->to.column];
        if (p.has_value() && p->type == Rules::PieceType::Pawn &&
            std::abs(last->to.row - last->from.row) == 2) {
            const int epRow = (last->from.row + last->to.row) / 2;
            pos.epSquare = static_cast<int8_t>(epRow * 8 + last->to.column);
        }
    }

    pos.recomputeHashes();
    return pos;
}

void FastBoard::recomputeHashes() {
    hash = 0;
    pawnHash = ZobristPawnBase;
    nonPawnHash = ZobristNonPawnBase;
    Bitboard occ = occupancy();
    while (occ != 0) {
        const int sq = popLsb(occ);
        const uint8_t b = board[sq];
        const FastColor c = pieceByteColor(b);
        const FastPiece pt = pieceByteType(b);
        const quint64 key = FastZobrist.pieces[c][pt][sq];
        hash ^= key;
        if (pt == Pawn) {
            pawnHash ^= key;
        } else {
            nonPawnHash[c] ^= key;
        }
    }
    if (sideToMove == Black) {
        hash ^= FastZobrist.sideToMove;
    }
    hash ^= FastZobrist.castling[castling];
    if (epSquare >= 0) {
        hash ^= FastZobrist.enPassantFile[epSquare & 7];
    }
}

bool FastBoard::isEnPassantLegal(int from) const {
    const FastColor us = static_cast<FastColor>(sideToMove);
    const int kSq = kingSq[us];
    if (kSq >= 64) {
        return true;
    }
    const FastColor them = oppositeColor(us);
    const int to = epSquare;
    const int capSq = to + (us == White ? 8 : -8);
    const Bitboard occAfter =
        (occupancy() ^ squareBB(from) ^ squareBB(capSq)) | squareBB(to);
    const Bitboard themBB = byColor[them];
    const Bitboard queens = byType[Queen];
    if ((g_attackTables.pawn[us][kSq] & themBB & byType[Pawn] &
         ~squareBB(capSq)) != 0) {
        return false;
    }
    if ((g_attackTables.knight[kSq] & themBB & byType[Knight]) != 0) {
        return false;
    }
    if ((g_attackTables.king[kSq] & themBB & byType[King]) != 0) {
        return false;
    }
    const Bitboard diagSliders = themBB & (byType[Bishop] | queens);
    if ((g_attackTables.pseudoBishop[kSq] & diagSliders) != 0 &&
        (bishopAttacks(kSq, occAfter) & diagSliders) != 0) {
        return false;
    }
    const Bitboard orthoSliders = themBB & (byType[Rook] | queens);
    if ((g_attackTables.pseudoRook[kSq] & orthoSliders) != 0 &&
        (rookAttacks(kSq, occAfter) & orthoSliders) != 0) {
        return false;
    }
    return true;
}

quint64 FastBoard::repetitionHashWithEp() const {
    const FastColor us = static_cast<FastColor>(sideToMove);
    const FastColor them = oppositeColor(us);
    Bitboard epAttackers =
        g_attackTables.pawn[them][epSquare] & pieces(us, Pawn);
    while (epAttackers != 0) {
        const int from = popLsb(epAttackers);
        if (isEnPassantLegal(from)) {
            return hash;
        }
    }
    return hash ^ FastZobrist.enPassantFile[epSquare & 7];
}

bool FastBoard::isSquareAttackedOcc(int sq, FastColor by, Bitboard occ) const {
    const Bitboard themBB = byColor[by];
    if ((g_attackTables.pawn[oppositeColor(by)][sq] & themBB & byType[Pawn]) != 0) {
        return true;
    }
    if ((g_attackTables.knight[sq] & themBB & byType[Knight]) != 0) {
        return true;
    }
    if ((g_attackTables.king[sq] & themBB & byType[King]) != 0) {
        return true;
    }
    const Bitboard queens = byType[Queen];
    const Bitboard diagSliders = themBB & (byType[Bishop] | queens);
    if ((g_attackTables.pseudoBishop[sq] & diagSliders) != 0 &&
        (bishopAttacks(sq, occ) & diagSliders) != 0) {
        return true;
    }
    const Bitboard orthoSliders = themBB & (byType[Rook] | queens);
    if ((g_attackTables.pseudoRook[sq] & orthoSliders) != 0 &&
        (rookAttacks(sq, occ) & orthoSliders) != 0) {
        return true;
    }
    return false;
}

Bitboard FastBoard::computeCheckers() const {
    const FastColor us = static_cast<FastColor>(sideToMove);
    const int kSq = kingSq[us];
    if (kSq >= 64) {
        return 0;
    }
    const FastColor them = oppositeColor(us);
    const Bitboard themBB = byColor[them];

    Bitboard checkers =
        (g_attackTables.pawn[us][kSq] & themBB & byType[Pawn]) |
        (g_attackTables.knight[kSq] & themBB & byType[Knight]);

    const Bitboard queens = byType[Queen];
    const Bitboard diagSliders = themBB & (byType[Bishop] | queens);
    const Bitboard orthoSliders = themBB & (byType[Rook] | queens);
    const bool maybeDiag = (g_attackTables.pseudoBishop[kSq] & diagSliders) != 0;
    const bool maybeOrtho = (g_attackTables.pseudoRook[kSq] & orthoSliders) != 0;
    if (maybeDiag || maybeOrtho) {
        const Bitboard occ = occupancy();
        if (maybeDiag) {
            checkers |= bishopAttacks(kSq, occ) & diagSliders;
        }
        if (maybeOrtho) {
            checkers |= rookAttacks(kSq, occ) & orthoSliders;
        }
    }
    return checkers;
}

Bitboard FastBoard::computePinned(Bitboard checkers) const {
    const FastColor us = static_cast<FastColor>(sideToMove);
    const int kSq = kingSq[us];
    if (kSq >= 64) {
        return 0;
    }
    const FastColor them = oppositeColor(us);
    const Bitboard themBB = byColor[them];
    const Bitboard queens = byType[Queen];
    Bitboard snipers =
        (((g_attackTables.pseudoBishop[kSq] & (byType[Bishop] | queens)) |
          (g_attackTables.pseudoRook[kSq] & (byType[Rook] | queens))) &
         themBB) &
        ~checkers;
    if (snipers == 0) {
        return 0;
    }

    const Bitboard occ = occupancy();
    const Bitboard ourBB = byColor[us];
    Bitboard pinned = 0;
    while (snipers != 0) {
        const int sniperSq = popLsb(snipers);
        const Bitboard blockers = g_attackTables.betweenBB[kSq][sniperSq] & occ;
        if ((blockers & (blockers - 1)) == 0) {
            pinned |= blockers & ourBB;
        }
    }
    return pinned;
}

CheckState FastBoard::computeCheckState() const {
    CheckState cs;
    const FastColor us = static_cast<FastColor>(sideToMove);
    const int kSq = kingSq[us];
    if (kSq >= 64) {
        return cs;
    }
    const FastColor them = oppositeColor(us);
    const Bitboard themBB = byColor[them];
    const Bitboard occ = occupancy();

    cs.checkers =
        (g_attackTables.pawn[us][kSq] & themBB & byType[Pawn]) |
        (g_attackTables.knight[kSq] & themBB & byType[Knight]);

    const Bitboard queens = byType[Queen];
    Bitboard snipers =
        ((g_attackTables.pseudoBishop[kSq] & (byType[Bishop] | queens)) |
         (g_attackTables.pseudoRook[kSq] & (byType[Rook] | queens))) &
        themBB;

    while (snipers != 0) {
        const int sniperSq = popLsb(snipers);
        const Bitboard blockers = g_attackTables.betweenBB[kSq][sniperSq] & occ;
        if (blockers == 0) {
            cs.checkers |= squareBB(sniperSq);
        } else if ((blockers & (blockers - 1)) == 0) {
            cs.pinned |= blockers & byColor[us];
        }
    }
    return cs;
}

bool FastBoard::isPseudoLegalMove(FastMove move) const {
    if (move == NoFastMove) {
        return false;
    }
    const int from = moveFrom(move);
    const int to = moveTo(move);
    if (from == to) {
        return false;
    }
    const uint8_t moved = board[from];
    const FastColor us = static_cast<FastColor>(sideToMove);
    if (moved == 0 || pieceByteColor(moved) != us) {
        return false;
    }
    const uint8_t target = board[to];
    if (target != 0 &&
        (pieceByteColor(target) == us || pieceByteType(target) == King)) {
        return false;
    }

    const FastPiece pt = pieceByteType(moved);
    const FastPiece promo = movePromo(move);
    if (pt != Pawn) {
        if (promo != NoPiece) {
            return false;
        }
    } else {
        const bool isPromoRank = (us == White) ? ((to >> 3) == 0) : ((to >> 3) == 7);
        if (isPromoRank) {
            if (promo < Knight || promo > Queen) {
                return false;
            }
        } else if (promo != NoPiece) {
            return false;
        }
    }

    const Bitboard toBit = squareBB(to);
    const Bitboard occ = occupancy();

    switch (pt) {
    case Pawn: {
        const int forward = (us == White) ? -8 : 8;
        const int startRank = (us == White) ? 6 : 1;
        if (to == from + forward) {
            return target == 0;
        }
        if (to == from + 2 * forward) {
            return (from >> 3) == startRank && target == 0 &&
                   board[from + forward] == 0;
        }
        if ((g_attackTables.pawn[us][from] & toBit) != 0) {
            return target != 0 || to == epSquare;
        }
        return false;
    }
    case Knight:
        return (g_attackTables.knight[from] & toBit) != 0;
    case Bishop:
        return (g_attackTables.pseudoBishop[from] & toBit) != 0 &&
               (g_attackTables.betweenBB[from][to] & occ) == 0;
    case Rook:
        return (g_attackTables.pseudoRook[from] & toBit) != 0 &&
               (g_attackTables.betweenBB[from][to] & occ) == 0;
    case Queen:
        return ((g_attackTables.pseudoBishop[from] |
                 g_attackTables.pseudoRook[from]) &
                toBit) != 0 &&
               (g_attackTables.betweenBB[from][to] & occ) == 0;
    case King:
        if ((g_attackTables.king[from] & toBit) != 0) {
            return true;
        }
        if (us == White && from == 60) {
            if (to == 62) {
                return (castling & WhiteKingSide) != 0 &&
                       (occ & (squareBB(61) | squareBB(62))) == 0;
            }
            if (to == 58) {
                return (castling & WhiteQueenSide) != 0 &&
                       (occ & (squareBB(57) | squareBB(58) | squareBB(59))) == 0;
            }
        } else if (us == Black && from == 4) {
            if (to == 6) {
                return (castling & BlackKingSide) != 0 &&
                       (occ & (squareBB(5) | squareBB(6))) == 0;
            }
            if (to == 2) {
                return (castling & BlackQueenSide) != 0 &&
                       (occ & (squareBB(1) | squareBB(2) | squareBB(3))) == 0;
            }
        }
        return false;
    case NoPiece:
        return false;
    }
    return false;
}

bool FastBoard::isLegalMove(FastMove move, const CheckState &cs) const {
    const int from = moveFrom(move);
    const int to = moveTo(move);
    const FastColor us = static_cast<FastColor>(sideToMove);
    const FastColor them = oppositeColor(us);
    const int kSq = kingSq[us];
    if (to == epSquare && pieceByteType(board[from]) == Pawn) {
        return isEnPassantLegal(from);
    }

    if (from == kSq) {
        if (std::abs((to & 7) - (from & 7)) == 2) {
            return cs.checkers == 0 &&
                   !isSquareAttacked((from + to) / 2, them) &&
                   !isSquareAttacked(to, them);
        }
        return !isSquareAttackedOcc(to, them, occupancy() ^ squareBB(kSq));
    }

    if (cs.checkers != 0) {
        if ((cs.checkers & (cs.checkers - 1)) != 0) {
            return false; // Double check: only king moves are legal.
        }
        const int checkerSq = std::countr_zero(cs.checkers);
        if (((g_attackTables.betweenBB[kSq][checkerSq] | cs.checkers) &
             squareBB(to)) == 0) {
            return false;
        }
    }

    return (cs.pinned & squareBB(from)) == 0 ||
           (g_attackTables.lineBB[kSq][from] & squareBB(to)) != 0;
}

bool FastBoard::givesCheck(FastMove move) const {
    const CheckInfo ci = computeCheckInfo();
    return givesCheck(move, ci);
}

CheckInfo FastBoard::computeCheckInfo() const {
    CheckInfo ci;
    const FastColor us = static_cast<FastColor>(sideToMove);
    const FastColor them = oppositeColor(us);
    const int enemyKSq = kingSq[them];
    ci.enemyKingSq = enemyKSq;
    if (enemyKSq >= 64) {
        return ci;
    }

    const Bitboard occ = occupancy();
    ci.checkSquares[Pawn] = g_attackTables.pawn[them][enemyKSq];
    ci.checkSquares[Knight] = g_attackTables.knight[enemyKSq];
    ci.checkSquares[Bishop] = bishopAttacks(enemyKSq, occ);
    ci.checkSquares[Rook] = rookAttacks(enemyKSq, occ);
    ci.checkSquares[Queen] = ci.checkSquares[Bishop] | ci.checkSquares[Rook];

    const Bitboard ourBB = byColor[us];
    const Bitboard queens = byType[Queen];
    const Bitboard ourDiag = ourBB & (byType[Bishop] | queens);
    const Bitboard ourOrtho = ourBB & (byType[Rook] | queens);
    Bitboard snipers =
        (g_attackTables.pseudoBishop[enemyKSq] & ourDiag) |
        (g_attackTables.pseudoRook[enemyKSq] & ourOrtho);
    while (snipers != 0) {
        const int sniperSq = popLsb(snipers);
        const Bitboard blockers =
            g_attackTables.betweenBB[enemyKSq][sniperSq] & occ;
        if ((blockers & (blockers - 1)) == 0) {
            ci.blockersForEnemyKing |= blockers & ourBB;
        }
    }
    return ci;
}

bool FastBoard::givesCheck(FastMove move, const CheckInfo &ci) const {
    if (ci.enemyKingSq >= 64) {
        return false;
    }

    const int from = moveFrom(move);
    const int to = moveTo(move);
    const FastPiece movedPt = pieceByteType(board[from]);
    const FastPiece promo = movePromo(move);
    const FastPiece landPt = (promo != NoPiece) ? promo : movedPt;
    const Bitboard fromBit = squareBB(from);
    const Bitboard toBit = squareBB(to);

    // 1. Direct check from the landing square (O(1) bitboard test).
    if (landPt < King && (ci.checkSquares[landPt] & toBit) != 0) {
        return true;
    }

    // 2. Discovered check when moving a piece off a sniper ray to the enemy king.
    if ((ci.blockersForEnemyKing & fromBit) != 0 &&
        (g_attackTables.lineBB[ci.enemyKingSq][from] & toBit) == 0) {
        return true;
    }

    // Fast exit for standard (non-promotion, non-EP, non-castling) moves.
    const bool isEp = (movedPt == Pawn && to == epSquare);
    const bool isCastle =
        (movedPt == King && std::abs((to & 7) - (from & 7)) == 2);
    if (promo == NoPiece && !isEp && !isCastle) {
        return false;
    }

    const FastColor us = static_cast<FastColor>(sideToMove);
    const Bitboard occ = occupancy();

    // Rare promotion check where the promoting pawn itself blocked the ray.
    if (promo == Bishop || promo == Rook || promo == Queen) {
        const Bitboard ray =
            promo == Bishop
                ? g_attackTables.pseudoBishop[ci.enemyKingSq]
                : (promo == Rook
                       ? g_attackTables.pseudoRook[ci.enemyKingSq]
                       : (g_attackTables.pseudoBishop[ci.enemyKingSq] |
                          g_attackTables.pseudoRook[ci.enemyKingSq]));
        if ((ray & toBit) != 0 &&
            (g_attackTables.betweenBB[ci.enemyKingSq][to] & (occ ^ fromBit)) ==
                0) {
            return true;
        }
    }

    // Rare en passant discovered check (vacating two squares simultaneously).
    if (isEp) {
        const int capSq = to + (us == White ? 8 : -8);
        const Bitboard ourBB = byColor[us];
        const Bitboard queens = byType[Queen];
        const Bitboard ourDiag = ourBB & (byType[Bishop] | queens);
        const Bitboard ourOrtho = ourBB & (byType[Rook] | queens);
        const Bitboard occAfter = (occ ^ fromBit ^ squareBB(capSq)) | toBit;
        if (((g_attackTables.pseudoBishop[ci.enemyKingSq] & ourDiag) != 0 &&
             (bishopAttacks(ci.enemyKingSq, occAfter) & ourDiag) != 0) ||
            ((g_attackTables.pseudoRook[ci.enemyKingSq] & ourOrtho) != 0 &&
             (rookAttacks(ci.enemyKingSq, occAfter) & ourOrtho) != 0)) {
            return true;
        }
    }

    // Rare castling rook check.
    if (isCastle) {
        const int rookTo = (from & 56) + ((to & 7) > (from & 7) ? 5 : 3);
        const Bitboard rookToBit = squareBB(rookTo);
        if ((g_attackTables.pseudoRook[ci.enemyKingSq] & rookToBit) != 0 &&
            (g_attackTables.betweenBB[ci.enemyKingSq][rookTo] &
             ((occ ^ fromBit) | toBit)) == 0) {
            return true;
        }
    }

    return false;
}

int FastBoard::generatePseudoLegalMoves(FastMove *moves) const {
    FastMove *out = moves;
    const FastColor us = static_cast<FastColor>(sideToMove);
    const FastColor them = oppositeColor(us);
    const Bitboard occ = occupancy();
    const Bitboard empty = ~occ;
    const Bitboard enemyTargets = byColor[them] & ~byType[King];
    const Bitboard validTargets = empty | enemyTargets;

    // 1. Pawns.
    const Bitboard ourPawns = pieces(us, Pawn);
    if (ourPawns != 0) {
        const Bitboard promoRank = us == White ? Rank8 : Rank1;
        const int forward = us == White ? -8 : 8;

        Bitboard singlePush =
            (us == White ? (ourPawns >> 8) : (ourPawns << 8)) & empty;
        Bitboard doublePush =
            (us == White ? ((singlePush & Rank3) >> 8)
                         : ((singlePush & Rank6) << 8)) &
            empty;

        Bitboard promoPushes = singlePush & promoRank;
        singlePush &= ~promoRank;

        while (singlePush != 0) {
            const int to = popLsb(singlePush);
            *out++ = makeFastMove(to - forward, to);
        }
        while (doublePush != 0) {
            const int to = popLsb(doublePush);
            *out++ = makeFastMove(to - 2 * forward, to);
        }
        while (promoPushes != 0) {
            const int to = popLsb(promoPushes);
            emitPawnMove(out, to - forward, to, true);
        }

        const int leftDelta = us == White ? -9 : 7;
        const int rightDelta = us == White ? -7 : 9;
        Bitboard capLeft =
            (us == White ? ((ourPawns & ~FileA) >> 9)
                         : ((ourPawns & ~FileA) << 7)) &
            enemyTargets;
        Bitboard capRight =
            (us == White ? ((ourPawns & ~FileH) >> 7)
                         : ((ourPawns & ~FileH) << 9)) &
            enemyTargets;

        while (capLeft != 0) {
            const int to = popLsb(capLeft);
            emitPawnMove(out, to - leftDelta, to,
                         (squareBB(to) & promoRank) != 0);
        }
        while (capRight != 0) {
            const int to = popLsb(capRight);
            emitPawnMove(out, to - rightDelta, to,
                         (squareBB(to) & promoRank) != 0);
        }

        if (epSquare >= 0) {
            Bitboard epAttackers =
                g_attackTables.pawn[them][epSquare] & ourPawns;
            while (epAttackers != 0) {
                const int from = popLsb(epAttackers);
                *out++ = makeFastMove(from, epSquare);
            }
        }
    }

    // 2. Knights.
    Bitboard knights = pieces(us, Knight);
    while (knights != 0) {
        const int from = popLsb(knights);
        Bitboard att = g_attackTables.knight[from] & validTargets;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 3. Bishops.
    Bitboard bishops = pieces(us, Bishop);
    while (bishops != 0) {
        const int from = popLsb(bishops);
        Bitboard att = bishopAttacks(from, occ) & validTargets;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 4. Rooks.
    Bitboard rooks = pieces(us, Rook);
    while (rooks != 0) {
        const int from = popLsb(rooks);
        Bitboard att = rookAttacks(from, occ) & validTargets;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 5. Queens.
    Bitboard queens = pieces(us, Queen);
    while (queens != 0) {
        const int from = popLsb(queens);
        Bitboard att = queenAttacks(from, occ) & validTargets;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 6. King & Castling (attack checks deferred to isLegalMove / makeMove).
    const int kSq = kingSq[us];
    if (kSq < 64) {
        Bitboard att = g_attackTables.king[kSq] & validTargets;
        while (att != 0) {
            *out++ = makeFastMove(kSq, popLsb(att));
        }

        if (us == White) {
            if ((castling & WhiteKingSide) != 0 &&
                (occ & (squareBB(61) | squareBB(62))) == 0) {
                *out++ = makeFastMove(60, 62);
            }
            if ((castling & WhiteQueenSide) != 0 &&
                (occ & (squareBB(57) | squareBB(58) | squareBB(59))) == 0) {
                *out++ = makeFastMove(60, 58);
            }
        } else {
            if ((castling & BlackKingSide) != 0 &&
                (occ & (squareBB(5) | squareBB(6))) == 0) {
                *out++ = makeFastMove(4, 6);
            }
            if ((castling & BlackQueenSide) != 0 &&
                (occ & (squareBB(1) | squareBB(2) | squareBB(3))) == 0) {
                *out++ = makeFastMove(4, 2);
            }
        }
    }

    return static_cast<int>(out - moves);
}

int FastBoard::generateTacticalMoves(FastMove *moves) const {
    FastMove *out = moves;
    const FastColor us = static_cast<FastColor>(sideToMove);
    const FastColor them = oppositeColor(us);
    const Bitboard occ = occupancy();
    const Bitboard empty = ~occ;
    const Bitboard enemyTargets = byColor[them] & ~byType[King];

    // 1. Pawns: captures, en passant, and quiet promotions.
    const Bitboard ourPawns = pieces(us, Pawn);
    if (ourPawns != 0) {
        const Bitboard promoRank = us == White ? Rank8 : Rank1;
        const int forward = us == White ? -8 : 8;
        Bitboard promoPushes =
            (us == White ? (ourPawns >> 8) : (ourPawns << 8)) & empty &
            promoRank;
        while (promoPushes != 0) {
            const int to = popLsb(promoPushes);
            emitPawnMove(out, to - forward, to, true);
        }

        const int leftDelta = us == White ? -9 : 7;
        const int rightDelta = us == White ? -7 : 9;
        Bitboard capLeft =
            (us == White ? ((ourPawns & ~FileA) >> 9)
                         : ((ourPawns & ~FileA) << 7)) &
            enemyTargets;
        Bitboard capRight =
            (us == White ? ((ourPawns & ~FileH) >> 7)
                         : ((ourPawns & ~FileH) << 9)) &
            enemyTargets;

        while (capLeft != 0) {
            const int to = popLsb(capLeft);
            emitPawnMove(out, to - leftDelta, to,
                         (squareBB(to) & promoRank) != 0);
        }
        while (capRight != 0) {
            const int to = popLsb(capRight);
            emitPawnMove(out, to - rightDelta, to,
                         (squareBB(to) & promoRank) != 0);
        }

        if (epSquare >= 0) {
            Bitboard epAttackers =
                g_attackTables.pawn[them][epSquare] & ourPawns;
            while (epAttackers != 0) {
                const int from = popLsb(epAttackers);
                *out++ = makeFastMove(from, epSquare);
            }
        }
    }

    // 2. Knights.
    Bitboard knights = pieces(us, Knight);
    while (knights != 0) {
        const int from = popLsb(knights);
        Bitboard att = g_attackTables.knight[from] & enemyTargets;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 3. Bishops.
    Bitboard bishops = pieces(us, Bishop);
    while (bishops != 0) {
        const int from = popLsb(bishops);
        Bitboard att = bishopAttacks(from, occ) & enemyTargets;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 4. Rooks.
    Bitboard rooks = pieces(us, Rook);
    while (rooks != 0) {
        const int from = popLsb(rooks);
        Bitboard att = rookAttacks(from, occ) & enemyTargets;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 5. Queens.
    Bitboard queens = pieces(us, Queen);
    while (queens != 0) {
        const int from = popLsb(queens);
        Bitboard att = queenAttacks(from, occ) & enemyTargets;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 6. King captures.
    const int kSq = kingSq[us];
    if (kSq < 64) {
        Bitboard att = g_attackTables.king[kSq] & enemyTargets;
        while (att != 0) {
            *out++ = makeFastMove(kSq, popLsb(att));
        }
    }

    return static_cast<int>(out - moves);
}

int FastBoard::generateQuietMoves(FastMove *moves) const {
    FastMove *out = moves;
    const FastColor us = static_cast<FastColor>(sideToMove);
    const Bitboard occ = occupancy();
    const Bitboard empty = ~occ;

    // 1. Pawns: non-promotion pushes.
    const Bitboard ourPawns = pieces(us, Pawn);
    if (ourPawns != 0) {
        const Bitboard promoRank = us == White ? Rank8 : Rank1;
        const int forward = us == White ? -8 : 8;

        Bitboard singlePush =
            (us == White ? (ourPawns >> 8) : (ourPawns << 8)) & empty;
        Bitboard doublePush =
            (us == White ? ((singlePush & Rank3) >> 8)
                         : ((singlePush & Rank6) << 8)) &
            empty;
        singlePush &= ~promoRank;

        while (singlePush != 0) {
            const int to = popLsb(singlePush);
            *out++ = makeFastMove(to - forward, to);
        }
        while (doublePush != 0) {
            const int to = popLsb(doublePush);
            *out++ = makeFastMove(to - 2 * forward, to);
        }
    }

    // 2. Knights.
    Bitboard knights = pieces(us, Knight);
    while (knights != 0) {
        const int from = popLsb(knights);
        Bitboard att = g_attackTables.knight[from] & empty;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 3. Bishops.
    Bitboard bishops = pieces(us, Bishop);
    while (bishops != 0) {
        const int from = popLsb(bishops);
        Bitboard att = bishopAttacks(from, occ) & empty;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 4. Rooks.
    Bitboard rooks = pieces(us, Rook);
    while (rooks != 0) {
        const int from = popLsb(rooks);
        Bitboard att = rookAttacks(from, occ) & empty;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 5. Queens.
    Bitboard queens = pieces(us, Queen);
    while (queens != 0) {
        const int from = popLsb(queens);
        Bitboard att = queenAttacks(from, occ) & empty;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 6. King quiet moves & Castling (attack checks deferred to isLegalMove).
    const int kSq = kingSq[us];
    if (kSq < 64) {
        Bitboard att = g_attackTables.king[kSq] & empty;
        while (att != 0) {
            *out++ = makeFastMove(kSq, popLsb(att));
        }

        if (us == White) {
            if ((castling & WhiteKingSide) != 0 &&
                (occ & (squareBB(61) | squareBB(62))) == 0) {
                *out++ = makeFastMove(60, 62);
            }
            if ((castling & WhiteQueenSide) != 0 &&
                (occ & (squareBB(57) | squareBB(58) | squareBB(59))) == 0) {
                *out++ = makeFastMove(60, 58);
            }
        } else {
            if ((castling & BlackKingSide) != 0 &&
                (occ & (squareBB(5) | squareBB(6))) == 0) {
                *out++ = makeFastMove(4, 6);
            }
            if ((castling & BlackQueenSide) != 0 &&
                (occ & (squareBB(1) | squareBB(2) | squareBB(3))) == 0) {
                *out++ = makeFastMove(4, 2);
            }
        }
    }

    return static_cast<int>(out - moves);
}

int FastBoard::generateQuietChecks(FastMove *moves, const CheckInfo &ci) const {
    if (ci.enemyKingSq >= 64) {
        return 0;
    }

    FastMove *out = moves;
    const FastColor us = static_cast<FastColor>(sideToMove);
    const Bitboard occ = occupancy();
    const Bitboard empty = ~occ;
    const Bitboard blockers = ci.blockersForEnemyKing;

    // 1. Pawns: non-promotion pushes giving direct or discovered check.
    const Bitboard ourPawns = pieces(us, Pawn);
    if (ourPawns != 0) {
        const Bitboard promoRank = us == White ? Rank8 : Rank1;
        const int forward = us == White ? -8 : 8;
        const Bitboard pawnChecks = ci.checkSquares[Pawn];

        Bitboard singlePush =
            (us == White ? (ourPawns >> 8) : (ourPawns << 8)) & empty;
        Bitboard doublePush =
            (us == White ? ((singlePush & Rank3) >> 8)
                         : ((singlePush & Rank6) << 8)) &
            empty;
        singlePush &= ~promoRank;

        Bitboard singleChecks = singlePush & pawnChecks;
        Bitboard doubleChecks = doublePush & pawnChecks;

        const Bitboard discPawns =
            ourPawns & blockers & ~g_attackTables.fileLine[ci.enemyKingSq];
        if (discPawns != 0) {
            Bitboard discSingle =
                (us == White ? (discPawns >> 8) : (discPawns << 8)) & empty;
            Bitboard discDouble =
                (us == White ? ((discSingle & Rank3) >> 8)
                             : ((discSingle & Rank6) << 8)) &
                empty;
            discSingle &= ~promoRank;
            singleChecks |= discSingle;
            doubleChecks |= discDouble;
        }

        while (singleChecks != 0) {
            const int to = popLsb(singleChecks);
            *out++ = makeFastMove(to - forward, to);
        }
        while (doubleChecks != 0) {
            const int to = popLsb(doubleChecks);
            *out++ = makeFastMove(to - 2 * forward, to);
        }
    }

    // 2. Knights.
    Bitboard knights = pieces(us, Knight);
    if (knights != 0) {
        const Bitboard knightTargets = empty & ci.checkSquares[Knight];
        if (knightTargets != 0 || (knights & blockers) != 0) {
            while (knights != 0) {
                const int from = popLsb(knights);
                const Bitboard target =
                    (blockers & squareBB(from)) != 0 ? empty : knightTargets;
                if (target == 0) {
                    continue;
                }
                Bitboard att = g_attackTables.knight[from] & target;
                while (att != 0) {
                    *out++ = makeFastMove(from, popLsb(att));
                }
            }
        }
    }

    // 3. Bishops.
    Bitboard bishops = pieces(us, Bishop);
    if (bishops != 0) {
        const Bitboard bishopChecks = ci.checkSquares[Bishop];
        const Bitboard bishopTargets = empty & bishopChecks;
        if (bishopTargets != 0 || (bishops & blockers) != 0) {
            while (bishops != 0) {
                const int from = popLsb(bishops);
                const Bitboard target =
                    (blockers & squareBB(from)) != 0
                        ? (empty &
                           (bishopChecks |
                            ~g_attackTables.lineBB[ci.enemyKingSq][from]))
                        : bishopTargets;
                if ((g_attackTables.pseudoBishop[from] & target) == 0) {
                    continue;
                }
                Bitboard att = bishopAttacks(from, occ) & target;
                while (att != 0) {
                    *out++ = makeFastMove(from, popLsb(att));
                }
            }
        }
    }

    // 4. Rooks.
    Bitboard rooks = pieces(us, Rook);
    if (rooks != 0) {
        const Bitboard rookChecks = ci.checkSquares[Rook];
        const Bitboard rookTargets = empty & rookChecks;
        if (rookTargets != 0 || (rooks & blockers) != 0) {
            while (rooks != 0) {
                const int from = popLsb(rooks);
                const Bitboard target =
                    (blockers & squareBB(from)) != 0
                        ? (empty &
                           (rookChecks |
                            ~g_attackTables.lineBB[ci.enemyKingSq][from]))
                        : rookTargets;
                if ((g_attackTables.pseudoRook[from] & target) == 0) {
                    continue;
                }
                Bitboard att = rookAttacks(from, occ) & target;
                while (att != 0) {
                    *out++ = makeFastMove(from, popLsb(att));
                }
            }
        }
    }

    // 5. Queens.
    Bitboard queens = pieces(us, Queen);
    if (queens != 0) {
        const Bitboard queenChecks = ci.checkSquares[Queen];
        const Bitboard queenTargets = empty & queenChecks;
        if (queenTargets != 0 || (queens & blockers) != 0) {
            while (queens != 0) {
                const int from = popLsb(queens);
                const Bitboard target =
                    (blockers & squareBB(from)) != 0
                        ? (empty &
                           (queenChecks |
                            ~g_attackTables.lineBB[ci.enemyKingSq][from]))
                        : queenTargets;
                if (((g_attackTables.pseudoBishop[from] |
                      g_attackTables.pseudoRook[from]) &
                     target) == 0) {
                    continue;
                }
                Bitboard att = queenAttacks(from, occ) & target;
                while (att != 0) {
                    *out++ = makeFastMove(from, popLsb(att));
                }
            }
        }
    }

    // 6. King discovered checks & Castling rook checks.
    const int kSq = kingSq[us];
    if (kSq < 64) {
        if ((blockers & squareBB(kSq)) != 0) {
            Bitboard att = g_attackTables.king[kSq] & empty &
                           ~g_attackTables.lineBB[ci.enemyKingSq][kSq];
            while (att != 0) {
                *out++ = makeFastMove(kSq, popLsb(att));
            }
        }

        if (castling != NoCastling) {
            const auto maybeCastle = [&](FastMove m) {
                if (givesCheck(m, ci)) {
                    *out++ = m;
                }
            };
            if (us == White) {
                if ((castling & WhiteKingSide) != 0 &&
                    (occ & (squareBB(61) | squareBB(62))) == 0) {
                    maybeCastle(makeFastMove(60, 62));
                }
                if ((castling & WhiteQueenSide) != 0 &&
                    (occ & (squareBB(57) | squareBB(58) | squareBB(59))) == 0) {
                    maybeCastle(makeFastMove(60, 58));
                }
            } else {
                if ((castling & BlackKingSide) != 0 &&
                    (occ & (squareBB(5) | squareBB(6))) == 0) {
                    maybeCastle(makeFastMove(4, 6));
                }
                if ((castling & BlackQueenSide) != 0 &&
                    (occ & (squareBB(1) | squareBB(2) | squareBB(3))) == 0) {
                    maybeCastle(makeFastMove(4, 2));
                }
            }
        }
    }

    return static_cast<int>(out - moves);
}

int FastBoard::generateEvasions(FastMove *moves, const CheckState &cs) const {
    if (cs.checkers == 0) {
        return generatePseudoLegalMoves(moves);
    }

    FastMove *out = moves;
    const FastColor us = static_cast<FastColor>(sideToMove);
    const FastColor them = oppositeColor(us);
    const int kSq = kingSq[us];
    const Bitboard occ = occupancy();

    // 1. King evasions (captures and retreats, no castling while in check).
    if (kSq < 64) {
        Bitboard kingTargets =
            g_attackTables.king[kSq] & ~byColor[us] & ~byType[King];
        while (kingTargets != 0) {
            *out++ = makeFastMove(kSq, popLsb(kingTargets));
        }
    }

    // 2. Double check: only king moves can be legal.
    if ((cs.checkers & (cs.checkers - 1)) != 0 || kSq >= 64) {
        return static_cast<int>(out - moves);
    }

    // 3. Single check: non-pinned pieces can capture the checker or interpose
    // on the ray between king and checker (plus en passant when applicable).
    const int checkerSq = std::countr_zero(cs.checkers);
    const Bitboard between = g_attackTables.betweenBB[kSq][checkerSq];
    const Bitboard targetMask = between | cs.checkers;
    const Bitboard nonPinned = ~cs.pinned;
    const Bitboard empty = ~occ;

    // 3a. Pawns.
    const Bitboard ourPawns = pieces(us, Pawn) & nonPinned;
    if (ourPawns != 0) {
        const Bitboard promoRank = us == White ? Rank8 : Rank1;
        const Bitboard doubleSourceRank = us == White ? Rank2 : Rank7;
        const int forward = us == White ? -8 : 8;

        // Interpositions (only possible when checker is a non-adjacent slider).
        if (between != 0) {
            Bitboard singlePush =
                (us == White ? (ourPawns >> 8) : (ourPawns << 8)) & between;
            Bitboard doublePush =
                (us == White
                     ? (((ourPawns & doubleSourceRank) >> 8) & empty) >> 8
                     : (((ourPawns & doubleSourceRank) << 8) & empty) << 8) &
                between;

            Bitboard promoPushes = singlePush & promoRank;
            singlePush &= ~promoRank;

            while (singlePush != 0) {
                const int to = popLsb(singlePush);
                *out++ = makeFastMove(to - forward, to);
            }
            while (doublePush != 0) {
                const int to = popLsb(doublePush);
                *out++ = makeFastMove(to - 2 * forward, to);
            }
            while (promoPushes != 0) {
                const int to = popLsb(promoPushes);
                emitPawnMove(out, to - forward, to, true);
            }
        }

        // Captures of the checker itself.
        Bitboard pawnCapturers =
            g_attackTables.pawn[them][checkerSq] & ourPawns;
        const bool isPromoCapture = (cs.checkers & promoRank) != 0;
        while (pawnCapturers != 0) {
            const int from = popLsb(pawnCapturers);
            emitPawnMove(out, from, checkerSq, isPromoCapture);
        }

        // En passant: legal evasion if the checker is the captured pawn or if
        // the en passant target square interposes a discovered slider check.
        if (epSquare >= 0) {
            const int capSq = epSquare + (us == White ? 8 : -8);
            if (checkerSq == capSq || (between & squareBB(epSquare)) != 0) {
                Bitboard epAttackers =
                    g_attackTables.pawn[them][epSquare] & ourPawns;
                while (epAttackers != 0) {
                    const int from = popLsb(epAttackers);
                    *out++ = makeFastMove(from, epSquare);
                }
            }
        }
    }

    // 3b. Knights.
    Bitboard knights = pieces(us, Knight) & nonPinned;
    while (knights != 0) {
        const int from = popLsb(knights);
        Bitboard att = g_attackTables.knight[from] & targetMask;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 3c. Bishops.
    Bitboard bishops = pieces(us, Bishop) & nonPinned;
    while (bishops != 0) {
        const int from = popLsb(bishops);
        Bitboard att = bishopAttacks(from, occ) & targetMask;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 3d. Rooks.
    Bitboard rooks = pieces(us, Rook) & nonPinned;
    while (rooks != 0) {
        const int from = popLsb(rooks);
        Bitboard att = rookAttacks(from, occ) & targetMask;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    // 3e. Queens.
    Bitboard queens = pieces(us, Queen) & nonPinned;
    while (queens != 0) {
        const int from = popLsb(queens);
        Bitboard att = queenAttacks(from, occ) & targetMask;
        while (att != 0) {
            *out++ = makeFastMove(from, popLsb(att));
        }
    }

    return static_cast<int>(out - moves);
}

void FastBoard::makeMoveUnchecked(FastMove move, FastUndo &undo,
                                  bool updatePawnHash) {
    const int from = moveFrom(move);
    const int to = moveTo(move);
    const uint8_t moved = board[from];
    const FastColor us = static_cast<FastColor>(sideToMove);
    const FastColor them = oppositeColor(us);
    const FastPiece pt = pieceByteType(moved);

    undo.movedPiece = moved;
    undo.capturedPiece = 0;
    undo.previousCastling = castling;
    undo.previousEpSquare = epSquare;
    undo.previousHalfmoveClock = static_cast<int16_t>(halfmoveClock);
    undo.previousHash = hash;
    undo.previousPawnHash = pawnHash;
    undo.previousNonPawnHash = nonPawnHash;
    undo.previousNonPawnCount = nonPawnCount;

    if (epSquare >= 0) {
        hash ^= FastZobrist.enPassantFile[epSquare & 7];
    }

    const Bitboard fromBit = squareBB(from);
    const Bitboard toBit = squareBB(to);

    // Remove moving piece from `from`.
    byColor[us] ^= fromBit;
    byType[pt] ^= fromBit;
    board[from] = 0;
    const quint64 fromKey = FastZobrist.pieces[us][pt][from];
    hash ^= fromKey;
    if (pt == Pawn) {
        if (updatePawnHash) {
            pawnHash ^= fromKey;
        }
    } else {
        nonPawnHash[us] ^= fromKey;
    }

    const bool isEp = to == epSquare && pt == Pawn;
    const bool isCastle = pt == King && std::abs((to & 7) - (from & 7)) == 2;
    bool hasCapture = false;

    if (isEp) {
        hasCapture = true;
        const int capSq = to + (us == White ? 8 : -8);
        const Bitboard capBit = squareBB(capSq);
        undo.capturedPiece = board[capSq];
        byColor[them] ^= capBit;
        byType[Pawn] ^= capBit;
        board[capSq] = 0;
        const quint64 capKey = FastZobrist.pieces[them][Pawn][capSq];
        hash ^= capKey;
        if (updatePawnHash) {
            pawnHash ^= capKey;
        }
    } else if (board[to] != 0) {
        hasCapture = true;
        const uint8_t cap = board[to];
        const FastPiece capPt = pieceByteType(cap);
        undo.capturedPiece = cap;
        byColor[them] ^= toBit;
        byType[capPt] ^= toBit;
        const quint64 capKey = FastZobrist.pieces[them][capPt][to];
        hash ^= capKey;
        if (capPt == Pawn) {
            if (updatePawnHash) {
                pawnHash ^= capKey;
            }
        } else {
            nonPawnHash[them] ^= capKey;
            if (isCountedPiece(capPt)) {
                --nonPawnCount[them];
            }
        }
    }

    if (isCastle) {
        const int homeRowShift = from & 56;
        const int rookFrom = homeRowShift + ((to & 7) > (from & 7) ? 7 : 0);
        const int rookTo = homeRowShift + ((to & 7) > (from & 7) ? 5 : 3);
        const Bitboard rookMoveBits = squareBB(rookFrom) | squareBB(rookTo);
        byColor[us] ^= rookMoveBits;
        byType[Rook] ^= rookMoveBits;
        board[rookFrom] = 0;
        board[rookTo] = makePieceByte(us, Rook);
        const quint64 rookKey = FastZobrist.pieces[us][Rook][rookFrom] ^
                                FastZobrist.pieces[us][Rook][rookTo];
        hash ^= rookKey;
        nonPawnHash[us] ^= rookKey;
    }

    FastPiece landPt = pt;
    epSquare = -1;
    if (pt == Pawn) {
        if ((to >> 3) == 0 || (to >> 3) == 7) {
            const FastPiece promo = movePromo(move);
            landPt = promo == NoPiece ? Queen : promo;
            if (isCountedPiece(landPt)) {
                ++nonPawnCount[us];
            }
        } else if (std::abs(to - from) == 16) {
            epSquare = static_cast<int8_t>((from + to) / 2);
            hash ^= FastZobrist.enPassantFile[epSquare & 7];
        }
    } else if (pt == King) {
        kingSq[us] = static_cast<uint8_t>(to);
    }

    byColor[us] |= toBit;
    byType[landPt] |= toBit;
    board[to] = makePieceByte(us, landPt);
    const quint64 toKey = FastZobrist.pieces[us][landPt][to];
    hash ^= toKey;
    if (landPt == Pawn) {
        if (updatePawnHash) {
            pawnHash ^= toKey;
        }
    } else {
        nonPawnHash[us] ^= toKey;
    }

    const uint8_t newCastling = castling & CastlingMask[from] & CastlingMask[to];
    if (newCastling != castling) {
        hash ^= FastZobrist.castling[castling] ^ FastZobrist.castling[newCastling];
        castling = newCastling;
    }

    halfmoveClock = (pt == Pawn || hasCapture) ? 0 : (halfmoveClock + 1);
    sideToMove = them;
    hash ^= FastZobrist.sideToMove;
}

bool FastBoard::makeMove(FastMove move, FastUndo &undo) {
    const int from = moveFrom(move);
    const int to = moveTo(move);
    const FastColor us = static_cast<FastColor>(sideToMove);
    const FastColor them = oppositeColor(us);
    const FastPiece pt = pieceByteType(board[from]);

    if (pt == King && std::abs((to & 7) - (from & 7)) == 2) {
        if (isSquareAttacked(from, them) ||
            isSquareAttacked((from + to) / 2, them)) {
            return false;
        }
    }

    makeMoveUnchecked(move, undo, true);

    if (kingSq[us] < 64 && isSquareAttacked(kingSq[us], them)) {
        unmakeMove(move, undo);
        return false;
    }
    return true;
}

void FastBoard::unmakeMove(FastMove move, const FastUndo &undo) {
    const int from = moveFrom(move);
    const int to = moveTo(move);
    const FastPiece movedPt = pieceByteType(undo.movedPiece);
    const FastColor us = pieceByteColor(undo.movedPiece);
    const FastColor them = oppositeColor(us);
    const FastPiece landPt = pieceByteType(board[to]);

    const Bitboard fromBit = squareBB(from);
    const Bitboard toBit = squareBB(to);

    byColor[us] ^= toBit;
    byType[landPt] ^= toBit;
    board[to] = 0;

    byColor[us] |= fromBit;
    byType[movedPt] |= fromBit;
    board[from] = undo.movedPiece;

    if (movedPt == King) {
        kingSq[us] = static_cast<uint8_t>(from);
    }

    if (movedPt == Pawn && to == undo.previousEpSquare) {
        const int capSq = to + (us == White ? 8 : -8);
        const Bitboard capBit = squareBB(capSq);
        byColor[them] |= capBit;
        byType[Pawn] |= capBit;
        board[capSq] = undo.capturedPiece;
    } else if (undo.capturedPiece != 0) {
        const FastPiece capPt = pieceByteType(undo.capturedPiece);
        byColor[them] |= toBit;
        byType[capPt] |= toBit;
        board[to] = undo.capturedPiece;
    }

    if (movedPt == King && std::abs((to & 7) - (from & 7)) == 2) {
        const int homeRowShift = from & 56;
        const int rookFrom = homeRowShift + ((to & 7) > (from & 7) ? 7 : 0);
        const int rookTo = homeRowShift + ((to & 7) > (from & 7) ? 5 : 3);
        const Bitboard rookMoveBits = squareBB(rookFrom) | squareBB(rookTo);
        byColor[us] ^= rookMoveBits;
        byType[Rook] ^= rookMoveBits;
        board[rookTo] = 0;
        board[rookFrom] = makePieceByte(us, Rook);
    }

    sideToMove = us;
    castling = undo.previousCastling;
    epSquare = undo.previousEpSquare;
    halfmoveClock = undo.previousHalfmoveClock;
    hash = undo.previousHash;
    pawnHash = undo.previousPawnHash;
    nonPawnHash = undo.previousNonPawnHash;
    nonPawnCount = undo.previousNonPawnCount;
}

void FastBoard::makeNullMoveUnchecked(FastNullUndo &undo) {
    undo.previousEpSquare = epSquare;
    undo.previousHash = hash;
    if (epSquare >= 0) {
        hash ^= FastZobrist.enPassantFile[epSquare & 7];
        epSquare = -1;
    }
    sideToMove = oppositeColor(static_cast<FastColor>(sideToMove));
    hash ^= FastZobrist.sideToMove;
}

bool FastBoard::makeNullMove(FastNullUndo &undo) {
    if (isInCheck(static_cast<FastColor>(sideToMove))) {
        return false;
    }
    makeNullMoveUnchecked(undo);
    return true;
}

void FastBoard::unmakeNullMove(const FastNullUndo &undo) {
    sideToMove = oppositeColor(static_cast<FastColor>(sideToMove));
    epSquare = undo.previousEpSquare;
    hash = undo.previousHash;
}

bool FastBoard::hasAnyLegalMove() const {
    const CheckState cs = computeCheckState();
    FastMove moves[256];
    const int count = cs.checkers != 0 ? generateEvasions(moves, cs)
                                       : generatePseudoLegalMoves(moves);
    for (int i = 0; i < count; ++i) {
        if (isLegalMove(moves[i], cs)) {
            return true;
        }
    }
    return false;
}

namespace {

constexpr int CuckooSize = 8192;
constexpr int CuckooMask = CuckooSize - 1;

constexpr int cuckooH1(quint64 key) {
    return static_cast<int>(key & CuckooMask);
}

constexpr int cuckooH2(quint64 key) {
    return static_cast<int>((key >> 16) & CuckooMask);
}

struct CuckooTable {
    std::array<quint64, CuckooSize> keys{};
    std::array<FastMove, CuckooSize> moves{};

    CuckooTable() {
        auto pieceAttacks = [](FastPiece pt, int sq) -> Bitboard {
            switch (pt) {
            case Knight: return g_attackTables.knight[sq];
            case Bishop: return bishopAttacks(sq, 0);
            case Rook:   return rookAttacks(sq, 0);
            case Queen:  return queenAttacks(sq, 0);
            case King:   return g_attackTables.king[sq];
            default:     return 0;
            }
        };

        for (int c = 0; c < 2; ++c) {
            for (int ptIdx = static_cast<int>(Knight);
                 ptIdx <= static_cast<int>(King); ++ptIdx) {
                const FastPiece pt = static_cast<FastPiece>(ptIdx);
                for (int s1 = 0; s1 < 64; ++s1) {
                    const Bitboard att = pieceAttacks(pt, s1);
                    for (int s2 = s1 + 1; s2 < 64; ++s2) {
                        if ((att & squareBB(s2)) == 0) {
                            continue;
                        }
                        quint64 key = FastZobrist.pieces[c][ptIdx][s1] ^
                                      FastZobrist.pieces[c][ptIdx][s2] ^
                                      FastZobrist.sideToMove;
                        FastMove move = makeFastMove(s1, s2);
                        int slot = cuckooH1(key);
                        for (int step = 0; step < CuckooSize; ++step) {
                            std::swap(keys[slot], key);
                            std::swap(moves[slot], move);
                            if (move == NoFastMove) {
                                break;
                            }
                            slot = (slot == cuckooH1(key)) ? cuckooH2(key)
                                                           : cuckooH1(key);
                        }
                    }
                }
            }
        }
    }
};

const CuckooTable &cuckooTable() {
    static const CuckooTable table;
    return table;
}

} // namespace

bool FastBoard::hasGameCycle(const quint64 *repKeys, int curIdx,
                             int minIdx) const {
    const int end = std::min(halfmoveClock, curIdx - minIdx);
    if (end < 3) {
        return false;
    }
    const CuckooTable &ct = cuckooTable();
    const quint64 curKey = repetitionHash();
    const Bitboard occ = occupancy();
    const Bitboard ourBB = byColor[sideToMove];
    CheckState cs{};
    bool csReady = false;

    for (int i = 3; i <= end; i += 2) {
        const quint64 diff = curKey ^ repKeys[curIdx - i];
        int j = cuckooH1(diff);
        if (ct.keys[j] != diff) {
            j = cuckooH2(diff);
            if (ct.keys[j] != diff) {
                continue;
            }
        }
        const FastMove m = ct.moves[j];
        const int s1 = moveFrom(m);
        const int s2 = moveTo(m);
        if ((g_attackTables.betweenBB[s1][s2] & occ) != 0) {
            continue;
        }
        FastMove candidate = NoFastMove;
        if ((ourBB & squareBB(s1)) != 0 && board[s2] == 0) {
            candidate = makeFastMove(s1, s2);
        } else if ((ourBB & squareBB(s2)) != 0 && board[s1] == 0) {
            candidate = makeFastMove(s2, s1);
        } else {
            continue;
        }
        if (!csReady) {
            cs = computeCheckState();
            csReady = true;
        }
        if (isLegalMove(candidate, cs)) {
            return true;
        }
    }
    return false;
}

int seeValueFast(const FastBoard &pos, FastMove move) {
    const int from = moveFrom(move);
    const int to = moveTo(move);
    const uint8_t moverByte = pos.board[from];
    if (moverByte == 0) {
        return 0;
    }
    const FastPiece moverPt = pieceByteType(moverByte);
    const FastColor us = pieceByteColor(moverByte);
    const uint8_t victimByte = pos.board[to];
    const bool enPassant = victimByte == 0 && moverPt == Pawn &&
                           (from & 7) != (to & 7);

    const int victimValue =
        victimByte != 0
            ? seePieceValue(pieceByteType(victimByte))
            : (enPassant ? seePieceValue(Pawn) : 0);

    FastPiece landingPt = moverPt;
    int promoGain = 0;
    if (const FastPiece promo = movePromo(move); promo != NoPiece) {
        landingPt = promo;
        promoGain = seePieceValue(promo) - seePieceValue(Pawn);
    } else if (moverPt == Pawn && ((to >> 3) == 0 || (to >> 3) == 7)) {
        landingPt = Queen;
        promoGain = seePieceValue(Queen) - seePieceValue(Pawn);
    }

    Bitboard occ = pos.occupancy() ^ squareBB(from);
    if (enPassant) {
        const int capSq = to + (us == White ? 8 : -8);
        occ ^= squareBB(capSq);
    }

    const Bitboard diagSliders = pos.byType[Bishop] | pos.byType[Queen];
    const Bitboard orthoSliders = pos.byType[Rook] | pos.byType[Queen];

    // Kings are excluded from SEE exchanges to match Rules-based SEE semantics.
    Bitboard attackers =
        (g_attackTables.pawn[Black][to] & pos.pieces(White, Pawn)) |
        (g_attackTables.pawn[White][to] & pos.pieces(Black, Pawn)) |
        (g_attackTables.knight[to] & pos.byType[Knight]);
    if ((g_attackTables.pseudoBishop[to] & diagSliders & occ) != 0) {
        attackers |= bishopAttacks(to, occ) & diagSliders;
    }
    if ((g_attackTables.pseudoRook[to] & orthoSliders & occ) != 0) {
        attackers |= rookAttacks(to, occ) & orthoSliders;
    }
    attackers &= occ;

    constexpr int MaxSeePlies = 32;
    int gain[MaxSeePlies + 1] = {};
    gain[0] = victimValue + promoGain;
    int onSquareValue = seePieceValue(landingPt);
    int depth = 0;
    FastColor side = oppositeColor(us);

    while (depth < MaxSeePlies) {
        const Bitboard sideAttackers = attackers & pos.byColor[side];
        if (sideAttackers == 0) {
            break;
        }

        FastPiece attPt = NoPiece;
        Bitboard subset = 0;
        if ((subset = sideAttackers & pos.byType[Pawn]) != 0) {
            attPt = Pawn;
        } else if ((subset = sideAttackers & pos.byType[Knight]) != 0) {
            attPt = Knight;
        } else if ((subset = sideAttackers & pos.byType[Bishop]) != 0) {
            attPt = Bishop;
        } else if ((subset = sideAttackers & pos.byType[Rook]) != 0) {
            attPt = Rook;
        } else if ((subset = sideAttackers & pos.byType[Queen]) != 0) {
            attPt = Queen;
        } else {
            break;
        }

        ++depth;
        gain[depth] = onSquareValue - gain[depth - 1];
        onSquareValue = seePieceValue(attPt);

        const int attSq = std::countr_zero(subset);
        occ ^= squareBB(attSq);
        if ((attPt == Pawn || attPt == Bishop || attPt == Queen) &&
            (g_attackTables.pseudoBishop[to] & diagSliders & occ) != 0) {
            attackers |= bishopAttacks(to, occ) & diagSliders;
        }
        if ((attPt == Rook || attPt == Queen) &&
            (g_attackTables.pseudoRook[to] & orthoSliders & occ) != 0) {
            attackers |= rookAttacks(to, occ) & orthoSliders;
        }
        attackers &= occ;
        side = oppositeColor(side);
    }

    while (depth > 0) {
        gain[depth - 1] = -std::max(-gain[depth - 1], gain[depth]);
        --depth;
    }
    return gain[0];
}

bool seeGe(const FastBoard &pos, FastMove move, int threshold) {
    const int from = moveFrom(move);
    const int to = moveTo(move);
    const uint8_t moverByte = pos.board[from];
    if (moverByte == 0) {
        return 0 >= threshold;
    }
    const FastPiece moverPt = pieceByteType(moverByte);
    const FastColor us = pieceByteColor(moverByte);
    const uint8_t victimByte = pos.board[to];
    const bool enPassant = victimByte == 0 && moverPt == Pawn &&
                           (from & 7) != (to & 7);

    const int victimValue =
        victimByte != 0
            ? seePieceValue(pieceByteType(victimByte))
            : (enPassant ? seePieceValue(Pawn) : 0);

    FastPiece landingPt = moverPt;
    int promoGain = 0;
    if (const FastPiece promo = movePromo(move); promo != NoPiece) {
        landingPt = promo;
        promoGain = seePieceValue(promo) - seePieceValue(Pawn);
    } else if (moverPt == Pawn && ((to >> 3) == 0 || (to >> 3) == 7)) {
        landingPt = Queen;
        promoGain = seePieceValue(Queen) - seePieceValue(Pawn);
    }

    int swap = victimValue + promoGain - threshold;
    if (swap < 0) {
        return false;
    }
    swap = seePieceValue(landingPt) - swap - 1;
    if (swap < 0) {
        return true;
    }

    Bitboard occ = (pos.occupancy() ^ squareBB(from)) & ~squareBB(to);
    if (enPassant) {
        const int capSq = to + (us == White ? 8 : -8);
        occ &= ~squareBB(capSq);
    }

    const Bitboard diagSliders = pos.byType[Bishop] | pos.byType[Queen];
    const Bitboard orthoSliders = pos.byType[Rook] | pos.byType[Queen];

    Bitboard attackers =
        (g_attackTables.pawn[Black][to] & pos.pieces(White, Pawn)) |
        (g_attackTables.pawn[White][to] & pos.pieces(Black, Pawn)) |
        (g_attackTables.knight[to] & pos.byType[Knight]) |
        (g_attackTables.king[to] & pos.byType[King]);
    if ((g_attackTables.pseudoBishop[to] & diagSliders & occ) != 0) {
        attackers |= bishopAttacks(to, occ) & diagSliders;
    }
    if ((g_attackTables.pseudoRook[to] & orthoSliders & occ) != 0) {
        attackers |= rookAttacks(to, occ) & orthoSliders;
    }

    int res = 1;
    FastColor stm = oppositeColor(us);

    while (true) {
        attackers &= occ;
        const Bitboard stmAttackers = attackers & pos.byColor[stm];
        if (stmAttackers == 0) {
            break;
        }

        res ^= 1;

        Bitboard subset = 0;
        FastPiece attPt = NoPiece;
        if ((subset = stmAttackers & pos.byType[Pawn]) != 0) {
            attPt = Pawn;
        } else if ((subset = stmAttackers & pos.byType[Knight]) != 0) {
            attPt = Knight;
        } else if ((subset = stmAttackers & pos.byType[Bishop]) != 0) {
            attPt = Bishop;
        } else if ((subset = stmAttackers & pos.byType[Rook]) != 0) {
            attPt = Rook;
        } else if ((subset = stmAttackers & pos.byType[Queen]) != 0) {
            attPt = Queen;
        } else {
            // Only King can recapture: legal iff opponent has no attackers
            // remaining after vacating the king's square.
            const int kingAttSq = std::countr_zero(stmAttackers);
            occ ^= squareBB(kingAttSq);
            if ((g_attackTables.pseudoBishop[to] & diagSliders & occ) != 0) {
                attackers |= bishopAttacks(to, occ) & diagSliders;
            }
            if ((g_attackTables.pseudoRook[to] & orthoSliders & occ) != 0) {
                attackers |= rookAttacks(to, occ) & orthoSliders;
            }
            attackers &= occ;
            if ((attackers & pos.byColor[oppositeColor(stm)]) != 0) {
                res ^= 1;
            }
            break;
        }

        swap = seePieceValue(attPt) - swap - 1;
        if (swap < 0) {
            break;
        }

        const int attSq = std::countr_zero(subset);
        occ ^= squareBB(attSq);
        if ((attPt == Pawn || attPt == Bishop || attPt == Queen) &&
            (g_attackTables.pseudoBishop[to] & diagSliders & occ) != 0) {
            attackers |= bishopAttacks(to, occ) & diagSliders;
        }
        if ((attPt == Rook || attPt == Queen) &&
            (g_attackTables.pseudoRook[to] & orthoSliders & occ) != 0) {
            attackers |= rookAttacks(to, occ) & orthoSliders;
        }
        stm = oppositeColor(stm);
    }

    return res != 0;
}

} // namespace HeuristicSearch
