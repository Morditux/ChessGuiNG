//
// Curated benchmark suite shared by `evalprobe bench` and `chessgui-uci bench`.
// 36 diverse, legal positions spanning openings, tactical and positional
// middlegames, complex endgames, and pawn endings.
//

#ifndef CHESSGUI_TOOLS_BENCHPOSITIONS_H
#define CHESSGUI_TOOLS_BENCHPOSITIONS_H

#include <array>

namespace BenchSuite {

struct Position {
    const char *label;
    const char *category;
    const char *fen;
};

inline constexpr std::array<Position, 36> Positions = {{
    // Openings (6)
    {"startpos", "opening",
     "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1"},
    {"sicilian_najdorf", "opening",
     "rnbqkb1r/1p2pppp/p2p1n2/8/3NP3/2N5/PPP2PPP/R1BQKB1R w KQkq - 0 6"},
    {"ruy_lopez", "opening",
     "r1bqkbnr/1ppp1ppp/p1n5/1B2p3/4P3/5N2/PPPP1PPP/RNBQK2R w KQkq - 0 4"},
    {"qgd_mainline", "opening",
     "r1bq1rk1/pp2bppp/2n1pn2/3p4/2PP4/2N2N2/PP2BPPP/R2QKB1R w KQ - 0 9"},
    {"kings_indian", "opening",
     "rnbq1rk1/ppp1ppbp/3p1np1/8/2PPP3/2N2N2/PP2BPPP/R1BQK2R b KQ - 3 6"},
    {"french_winawer", "opening",
     "rnbqk1nr/ppp2ppp/4p3/3pP3/1b1P4/2N5/PPP2PPP/R1BQKBNR w KQkq - 1 4"},

    // Tactical middlegames (10)
    {"kiwipete", "tactical",
     "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1"},
    {"tactical_pin", "tactical",
     "r2q1rk1/ppp2ppp/2n1bn2/2b1p3/4P3/1BP2N2/PP1P1PPP/RNBQR1K1 b - - 4 8"},
    {"kingside_storm", "tactical",
     "r1bq1rk1/pp3ppp/2n1pn2/2pp4/1bPP4/2NBPN2/PP3PPP/R1BQK2R w KQ - 2 8"},
    {"opposite_castling", "tactical",
     "2kr3r/pppq1ppp/2n1bn2/3pp3/1b2P3/2NPBP2/PPPQ2PP/2KR1BNR w - - 2 10"},
    {"central_tension", "tactical",
     "r1b2rk1/2q1bppp/p2p1n2/np2p3/3PP3/2P2N1P/PPB2PP1/RNBQR1K1 w - - 1 13"},
    {"f7_sacrifice", "tactical",
     "r1bqk2r/pppp1ppp/2n2n2/2b1p3/2B1P3/5N2/PPPP1PPP/RNBQK2R w KQkq - 4 4"},
    {"open_center", "tactical",
     "r2qk2r/ppp2ppp/2npbn2/2b1p3/4P3/2NP1N2/PPP1BPPP/R1BQ1RK1 b kq - 1 7"},
    {"discovered_attack", "tactical",
     "r1bq1rk1/ppp2pbp/2np1np1/4p3/2PPP3/2N1BP2/PP1QN1PP/R3KB1R w KQ - 2 9"},
    {"queen_raid", "tactical",
     "r4rk1/1pp1qppp/p1np1n2/2b1p1B1/2B1P1b1/P1NP1N2/1PP1QPPP/R4RK1 w - - 0 10"},
    {"perft_pos5", "tactical",
     "rnbq1k1r/pp1Pbppp/2p5/8/2B5/8/PPP1NnPP/RNBQK2R w KQ - 1 8"},

    // Positional middlegames (8)
    {"iqp_structure", "positional",
     "r2q1rk1/pp2bppp/2n1pn2/3p4/3P4/2NB1N2/PP3PPP/R1BQ1RK1 w - - 0 11"},
    {"carlsbad", "positional",
     "r2q1rk1/pp1nbppp/2p1pn2/3p4/2PP4/2N2NP1/PP2PPBP/R1BQ1RK1 b - - 2 9"},
    {"maroczy_bind", "positional",
     "r1bq1rk1/pp2bppp/2np1n2/4p3/2P1P3/2N2N2/PP2BPPP/R1BQ1RK1 w - - 2 9"},
    {"closed_spanish", "positional",
     "r1bqr1k1/2p1bppp/p1np1n2/1p2p3/4P3/1BP2N1P/PP1P1PP1/RNBQR1K1 w - - 1 11"},
    {"hedgehog", "positional",
     "r2q1rk1/1p1nbppp/p1np1b2/8/2P1P3/1NN1BP2/PP2Q1PP/2RR2K1 w - - 4 15"},
    {"knight_vs_bishop", "positional",
     "2r2rk1/pp2bppp/1qn1pn2/3p4/3P4/1P2PN2/PB1NBPPP/2R2RK1 w - - 4 14"},
    {"open_c_file", "positional",
     "2r2rk1/1p1qbppp/p2ppn2/8/3NP3/1BN1BP2/PPP3PP/2RQ1RK1 w - - 1 14"},
    {"bishop_pair", "positional",
     "r4rk1/pp1n1ppp/2pbpn2/8/2BP4/2N1BN2/PPP2PPP/R4RK1 w - - 2 12"},

    // Complex endgames (8)
    {"rook_ending", "endgame",
     "8/5pk1/6p1/3R4/1r5P/6P1/5PK1/8 w - - 0 40"},
    {"double_rook", "endgame",
     "2r2rk1/5ppp/p3p3/1p1pP3/3P4/P3P3/1P3PPP/2RR2K1 w - - 0 24"},
    {"opp_bishops", "endgame",
     "8/pp3pk1/2p3p1/4b2p/4P2P/2P2PP1/PP1B2K1/8 w - - 0 32"},
    {"queen_ending", "endgame",
     "6k1/5pp1/p6p/1p6/3Q4/P5PP/5PK1/4q3 w - - 0 36"},
    {"minor_piece", "endgame",
     "8/pp3kpp/2p1b3/3p4/3P1P2/2P1N3/PP4PP/6K1 w - - 0 30"},
    {"rook_minor", "endgame",
     "3r2k1/pp3ppp/2n1p3/2bp4/8/2P1PN2/PP2BPPP/3R2K1 w - - 0 22"},
    {"exchange_up", "endgame",
     "8/pp3pk1/2n1p1p1/3pP2p/3P4/1P3PP1/P3R1KP/8 w - - 0 35"},
    {"heavy_pieces", "endgame",
     "3r2k1/1p3pp1/p2q3p/8/3P4/P2Q3P/1P3PP1/3R2K1 w - - 0 28"},

    // Pawn & promotion endgames (4)
    {"pawn_race", "pawn_endgame",
     "8/1p3k2/p5p1/P6p/1P5P/6P1/5K2/8 w - - 0 42"},
    {"pawn_breakthrough", "pawn_endgame",
     "8/5pk1/4p1p1/3pP1P1/2pP1P2/2P5/4K3/8 w - - 0 45"},
    {"kpk_win", "pawn_endgame",
     "4k3/8/4K3/4P3/8/8/8/8 w - - 0 50"},
    {"kpk_draw", "pawn_endgame",
     "8/4k3/8/4P3/4K3/8/8/8 b - - 0 50"},
}};

} // namespace BenchSuite

#endif // CHESSGUI_TOOLS_BENCHPOSITIONS_H
