//
// POPCNT-specialized compilation unit for the classical heuristic evaluator.
// Compiled with -mpopcnt on portable x86-64 GCC/Clang builds only; selected
// once at runtime when the CPU supports POPCNT.
//

#if defined(CHESSGUI_HAVE_POPCNT_DISPATCH)
#define CHESSGUI_EVAL_POPCNT_VARIANT 1
#include "heuristiceval.cpp"
#endif
