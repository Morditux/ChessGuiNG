# Roadmap d'optimisation du moteur interne (ChessGui)

Ce document recense les pistes d'optimisation du moteur interne (`FastBoard`, `HeuristicSearch`, `HeuristicEval`, `Nnue`, `BuiltinEngine`) organisées en **lots incrémentaux** afin de pouvoir les implémenter, les tester et les valider indépendamment en plusieurs sessions.

> **Base existante (v1.7.1)** : Magic Bitboards (`fastboard.cpp`), NNUE Stockfish 16 `HalfKAv2_hm` avec dispatch runtime AVX2 / SSE4.1 / NEON + `FinnyTable` + accumulateur paresseux (`nnue.cpp`), TT 4-way lockless 64 octets, Lazy SMP, PVS + aspiration windows, NMP + vérification zugzwang, RFP, Razoring, IIR, LMP, Futility, LMR logarithmique, Killers + CounterMove + Main/Capture/2-ply Continuation History, LTO & PGO (`CMakeLists.txt`), backend UCI complet (`BuiltinEngine`).

---

## Méthodologie de validation

Pour chaque lot :
1. **Non-régression fonctionnelle** : `ctest --test-dir build --output-on-failure` (notamment `HeuristicEvalTest`, `NnueTest`, `BuiltinEngineTest`, `RulesTest`).
2. **Performance (NPS / nœuds)** : comparer avant/après sur le mode `bench` déterministe (1 thread et N threads, NNUE et classique).
3. **Force de jeu (Elo)** : pour tout changement modifiant l'arbre de recherche (Lots 4 à 6), valider par match SPRT (`fastchess` ou `cutechess-cli`, ex. `10+0.1` ou `20+0.2`, `elo0=0, elo1=5` ou `10`) avant de passer au lot suivant.

---

## Lot 0 — Outillage de benchmark reproductible (prérequis)

*Objectif : disposer d'une mesure fiable (nœuds, NPS, profondeur moyenne, temps, empreinte TT) avant de toucher à la recherche.*

- [x] **Ajouter une commande `bench` déterministe dans `tools/evalprobe.cpp`** (batterie partagée dans `tools/benchpositions.h`) :
  - Batterie fixe de 36 positions (ouvertures, milieux tactiques, milieux positionnels, finales complexes, finales de pions / KPK).
  - Exécution déterministe (`singleThreaded = true`, TT vidée entre positions, préchauffage TT/`KpkBitbase` avant mesure, locale `C`) avec `--depth N`, `--qdepth N`, `--threads N`, `--hash MB`, `--classical`, `--nnue PATH`, `--verbose`, `--micro`.
  - Affiche : total de nœuds, temps total, NPS global, NPS médian, profondeur moyenne, signature FNV-1a 64 bits sur `(nodes, centipawns, mateIn, bestMove)` et ligne `<total_nodes> nodes <nps> nps`.
- [x] **Exposer un exécutable UCI standalone `chessgui-uci`** (`tools/chessgui_uci.cpp`, compilé quand `CHESSGUI_BUILD_TOOLS=ON`) :
  - Wrapper UCI sur `stdin`/`stdout` sans dépendance Qt Widgets, prêt pour `fastchess` / `cutechess-cli` (options `Threads`, `Hash`, `MultiPV`, `Use NNUE`, `EvalFile`, `Move Overhead`, `Clear Hash`, commandes `uci`, `isready`, `ucinewgame`, `position`, `go depth/nodes/movetime/wtime/btime/winc/binc/movestogo/infinite`, `stop`, `bench`, `quit`).

**Baseline mesurée (v1.7.1, Release + LTO, Classical — `CHESSGUI_DOWNLOAD_NNUE=OFF`)** :
- `./build/evalprobe bench --depth 8 --threads 1` : **823 361 nœuds** · ~1,08 Mnps (médiane ~1,10 Mnps, 756–764 ms) · signature `5d6a853a2b9cfae7` (identique sur `./build/chessgui-uci bench 8`).
- `./build/evalprobe bench --depth 10 --threads 1 --micro` : **2 832 525 nœuds** · ~1,05 Mnps (médiane ~1,04 Mnps, 2 693 ms) · signature `61f7ef6d8ffb688a` · `evaluateCentipawns` : **0,898 µs/appel**.
- `./build/evalprobe bench --depth 10 --threads 4` : **6 345 365 nœuds** · ~4,22 Mnps (médiane ~4,53 Mnps, 1 502 ms).

---

## Lot 1 — Quick Wins Mémoire, Cache & Hygiène TT (gain NPS sûr, 0 risque tactique)

*Objectif : éliminer les gaspillages mémoire évidents sans changer le comportement logique de la recherche.*

- [x] **Supprimer la copie de 6 Ko sur Null-Move dans `ensureAccumulatorReady()`** (`heuristicsearch.cpp`) :
  - Indirection par `slot[ply]` / `parentSlot[slot]` dans `NnuePlyStack` : `pushLazyNnueNullMove` alias directement le slot parent sans aucun `memcpy`, et `ensureAccumulatorReady` remonte la chaîne `parentSlot` jusqu'à l'ancêtre valide (couvert en CI/offline par `NnueTest::testSyntheticNetworkLazySearchAndNullMove`).
- [x] **Vieillir l'historique au lieu de zéroter ~800 Ko par worker à chaque recherche** (`heuristicsearch.cpp`, `WorkerMemory::prepareForSearch`) :
  - Remise à zéro complète uniquement sur changement de `seenEpoch` (`clearCaches()` / `ucinewgame`) ; entre deux coups d'une même partie, `mainHistory` et `captureHistory` sont divisés par 2, `counterMoves` est conservé et `contHist` (auto-amortie par gravité) n'est plus réécrite.
- [x] **Corriger la rétention mémoire de `TranspositionTable::retired_`** (`heuristicsearch.cpp`) :
  - Garde RAII `TranspositionTable::ScopedSearch` avec compteur atomique `activeSearches_` + `hasRetired_` utilisée par `HeuristicEval::search()` et `scoreRootMoves()` ; libération immédiate si aucune recherche active ou dès la fin de la dernière recherche (vérifié : RSS redescend 142,4 Mo → 78,4 Mo → 46,4 Mo après redimensionnements successifs de `Hash`).
- [x] **Éviter la pollution TT par `TtEvalOnlyDepth` en quiescence** (`heuristicsearch.cpp`, `quiescence()` et `storeTable()`) :
  - Suppression de l'écriture `TtEvalOnlyDepth` en quiescence et garde dans `storeTable()` interdisant à une entrée `TtEvalOnlyDepth` d'évincer une entrée recherchée existante.
- [x] **Privilégier `ttPv` et `TtExact` dans la politique de remplacement TT** (`heuristicsearch.cpp`, `storeTable()`) :
  - `priority = depth - 4 * age + (ttPv ? 2 : 0) + (slotFlag == TtExact ? 1 : 0)`.
- [x] **Éliminer le *false sharing* dans `SearchControl` / Lazy SMP** (`heuristicsearch.cpp`) :
  - `alignas(64)` sur `SearchControl::sharedNodes`, `smpStop` et `helperNodes`.

**Résultats mesurés (Classical Release + LTO vs baseline Lot 0)** :
- `depth 8, 1T` : **823 361 nœuds** (signature identique `5d6a853a2b9cfae7`) · ~1,08–1,09 Mnps (médiane ~1,12 Mnps).
- `depth 10, 1T` : **2 832 525 nœuds** (signature identique `61f7ef6d8ffb688a`) · **2 634 ms** vs 2 693 ms (**+2,2 % NPS**, 1,075 Mnps vs 1,052 Mnps).
- `depth 10, 4T` : **1 388 ms** vs 1 502 ms (**-7,6 % temps**, **+3,1 % NPS** à 4,35 Mnps vs 4,22 Mnps, et -4,7 % de nœuds redondants SMP).
- 8 coups consécutifs à chaud (`depth 8`, sans `clearCaches`) : **127,2 ms** au total ; RSS mémoire strictement bornée après `Hash` 64 → 128 → 64 → 128 → 32 Mo.

---

## Lot 2 — Bas niveau : `FastBoard`, `MovePicker` & SEE (gain NPS +15 % à +30 %)

*Objectif : réduire l'empreinte cache L1D et le coût CPU par nœud.*

- [x] **Unifier les buffers de `MovePicker` (9 Ko → 2 Ko par pli)** (`heuristicsearch.cpp`) :
  - `ScoredMove` compacté à 8 octets (`static_assert(sizeof(ScoredMove) == 8)`) avec `gain` (12 bits) et flags (`FlagTactical`, `FlagLosing`, `FlagNeedsSee`) dans `uint16_t meta` ; un seul tableau `ScoredMove moves_[MaxMoves]` (2 KiB) partagé en place (bonnes tactiques puis calmes en tête `[0..end_)`, mauvaises tactiques empilées par le haut `[badBegin_..MaxMoves)`).
  - Lecture paresseuse des killers/counterMove (ignorée en quiescence `tacticalOnly_`), filtrage delta-pruning `minGain` avant `isLegalMove`/`seeGe` en quiescence, et SEE paresseux en `StageGoodTacticals`.
- [x] **Remplacer le tri par sélection $O(N^2)$ intégral des coups calmes** (`heuristicsearch.cpp`, `MovePicker::next`) :
  - `partialInsertionSort()` avec seuil `-3500 * max(1, depth)` sur les coups calmes (puis parcours linéaire en `StageQuiets`) et pointeurs `mainHistory`/`contHist` hissés hors de la boucle de génération.
  - Suppression du double décodage `isTacticalMove()` + `computeCaptureGain()` dans `generateTacticals()` et `tryEmitTtMove()`.
- [x] **Ajouter un générateur dédié aux évasions d'échec `FastBoard::generateEvasions()`** (`fastboard.cpp`, `heuristicsearch.cpp`) :
  - En double échec : coups du roi seuls (sans roque) ; en échec simple : coups du roi + pièces non clouées ciblant `betweenBB[kSq][checkerSq] | cs.checkers` + prise en passant (capture du pion donnant échec ou interposition sur échec découvert).
  - Intégré dans `MovePicker` (`StageEvasionTt` → `StageGenEvasions` → `StageEvasions`, sans re-vérifier `isLegalMove` pour les évasions non-roi/non-e.p.), `FastBoard::hasAnyLegalMove()` et la racine (`HeuristicEval::search` / `scoreRootMoves`).
- [x] **Optimiser `FastBoard::computeCheckState()`** (`fastboard.cpp`, `heuristicsearch.cpp`) :
  - Tables `pseudoBishop[64]` et `pseudoRook[64]` (1 Ko total) dans `AttackTables`, utilisées dans `computeCheckState()`, `computeCheckers()`, `computePinned()`, `isSquareAttackedOcc()`, `isPseudoLegalMove()`, `givesCheck()` (qui évite aussi les lookups inutiles sur coups non alignés) et `seeValueFast()`/`seeGe()`.
  - `repetitionHash()` inliné sur le chemin rapide (`epSquare < 0`) et `isEnPassantLegal()` autonome sans appel à `computeCheckState()` ; `isPathDraw()` court-circuité pour `halfmoveClock < 4` et boucle à `curIdx - 4`.
  - Séparation `computeCheckers()` / `computePinned()` avec calcul différé de `pinned` dans `MovePicker` (sauté sur toutes les coupures TT/RFP/Razoring/NMP/stand-pat/double échec et sur ~75 % des coups TT non alignés avec le roi) ; `makeNullMoveUnchecked()` en NMP + propagation de `checkers = 0`.
- [x] **Implémenter `seeGe(pos, move, threshold)` avec constantes `constexpr`** (`fastboard.h`, `fastboard.cpp`, `heuristicsearch.cpp`) :
  - Table interne `constexpr SeePieceValues` (`{0, 100, 320, 330, 500, 900, 20000}`) dans `fastboard.h` (suppression de la dépendance `heuristiceval.h` dans `fastboard.cpp`).
  - `seeGe(pos, move, threshold)` avec *early-exit*, prise en compte exacte des promotions et des recaptures par le roi (utilisé par `MovePicker`, SEE pruning à `depth <= 3` et `quiescence`), tout en conservant `seeValueFast()` pour l'API/les tests existants.
- [x] **Support optionnel BMI2 `PEXT`** (`CMakeLists.txt`, `fastboard.h`, `fastboard.cpp`) :
  - Option CMake `CHESSGUI_USE_PEXT` (`OFF` par défaut pour les binaires portables et AMD Zen 1/2), propageant `-mbmi2` / `CHESSGUI_USE_PEXT=1` en `PUBLIC` sur `chesscore` pour `_pext_u64` inline dans `bishopAttacks()`/`rookAttacks()`.
  - Sonde runtime `hasFastBmi2Pext()` via CPUID (vrai sur Intel BMI2 Haswell+ et AMD famille ≥ `0x19` Zen 3+, faux sur AMD Zen 1/2 famille `0x17`).

**Résultats mesurés (Classical Release + LTO, AMD Ryzen 5 3600 Zen 2 — `CHESSGUI_USE_PEXT=OFF`, vs Lot 1)** :
- `depth 8, 1T` : **729 796 nœuds** (-11,4 %) · **582,3 ms** vs 758,2 ms (**-23,2 % temps**) · **1,253 Mnps** vs 1,086 Mnps (**+15,4 % NPS**, médiane 1,259 Mnps) · sig `792025797e7eb8ef` (identique sur `chessgui-uci bench 8`).
- `depth 10, 1T` : **2 331 567 nœuds** (-17,7 %) · **1 847,9 ms** vs 2 638,0 ms (**-30,0 % temps**) · **1,262 Mnps** vs 1,074 Mnps (**+17,5 % NPS**, médiane **1,254 Mnps**, +19,5 %) · sig `7736455b9ebc68b9`.
- `depth 10, 4T` : **5 714 776 nœuds** · **1 184,7 ms** vs 1 490,6 ms (**-20,5 % temps**) · **4,824 Mnps** vs 4,231 Mnps (**+14,0 % NPS**, médiane **5,018 Mnps**, +15,3 %).
- Validation complète : **27/27 CTest** (dont `HeuristicEvalTest` 90/90 avec perft évasions, split checkState, `seeGe` roi/promotions, détection BMI2) + build `CHESSGUI_USE_PEXT=ON` compilé et validé sur `HeuristicEvalTest`.

---

## Lot 3 — NNUE, Finales & Micro-optimisations SIMD (vitesse + précision en finale)

*Objectif : accélérer l'inférence NNUE et corriger les angles morts de fin de partie en mode NNUE.*

- [x] **Appliquer les gardes-fous de finales et le *rule50 damping* en mode NNUE** (`heuristicsearch.h`, `heuristiceval.cpp`, `heuristicsearch.cpp`) :
  - Garde rapide partagée `HeuristicSearch::tryEvaluateExactEndgame(pos, white)` appelée avant `ensureAccumulatorReady()` dans `leafScore()` : retourne `0` sur matériel insuffisant / finale fou + pion tour mauvaise couleur, et interroge `KpkBitbase` sur 3 pièces avec 1 pion (court-circuitant l'inférence NNUE).
  - Amortissement règle des 50 coups appliqué dans `leafScore()` en mode NNUE : `white = (white * (200 - min(pos.halfmoveClock, 100))) / 200` (calibré comme Stockfish).
  - *Note* : le scaling matériel / optimisme NNUE est laissé à l'étude pour le Lot 4 (où il pourra être calibré par SPRT en cohérence avec les marges RFP/Razoring/Futility).
- [x] **Optimiser la chaîne paresseuse et `FinnyTable`** (`nnue.h`, `nnue.cpp`, `heuristicsearch.cpp`) :
  - Double-store SIMD fusionné (`dst2Val`/`dst2Psqt`) dans `applyDelta*` et `accumulateFeatures*` : `refreshPerspectiveWithCache()` met à jour `FinnyEntry` et `Accumulator` dans la même passe registres, éliminant la copie 3 Ko supplémentaire (sur cache-hit delta et sur rebuild complet).
  - Fusion multi-plis `Network::updatePerspectiveMerged()` utilisée par `ensureAccumulatorReady()` dès que `chainLen >= 2`, avec annulation des features ajoutées puis retirées entre plis intermédiaires.
- [x] **Vectoriser et dérouler les noyaux SIMD** (`nnue.h`, `nnue.cpp`) :
  - Activation duale `SqrClippedReLU || ClippedReLU` vectorisée bit-à-bit en **AVX2**, **SSE4.1**, **AVX-512** et **AVX-512 VNNI** (`packs_epi32` / `cvtsepi32_epi16` + `mulhi_epi16` + `srli_epi16(..., 3)`, zéro boucle scalaire `int64_t`, zéro pénalité store-forwarding).
  - Collecte NNZ sans branchement par *lookup table* 8 bits (`kNnzTables`) fusionnée directement dans la passe d'activation pairwise, déroulage ×2 du matmul `fc0` à double chaîne d'accumulateurs, `fc1` sans branchement et spécialisation 8 registres YMM (`j += 128`) de `applyDeltaAvx2` pour `(1,1)` et `(2,1)`.
  - Backends **AVX-512** et **AVX-512 VNNI** (`_mm512_dpbusd_epi32` / `_mm256_dpbusd_epi32`) ajoutés avec dispatch runtime `detectSimdArch()` et helper `isSimdBackendSupported()` / `evaluateBoardWithBackend()`.
  - Déroulage par 4 registres (`j += 32`) de `applyDelta` / `accumulateFeatures` et collecte NNZ vectorisée en **SSE4.1** et **NEON**.
- [ ] *(Optionnel / long terme)* **Architecture Dual-NNUE (Big + Small, Stockfish 16.1+)** :
  - Intégrer un petit réseau (`L1 = 128`) déclenché lorsque `|psqt|` dépasse un seuil, réservant le réseau `L1 = 1536` aux positions équilibrées (~1,5× à 2× NPS).

**Résultats mesurés (Stockfish 16 `nn-5af11540bbfe.nnue`, AVX2 Release + LTO, Ryzen 5 3600, vs baseline post-Lot 2)** :
- Micro-benchmark `nnue evaluateFromAccumulator` : **0,481 µs/appel** vs 0,694 µs/appel (**-30,7 % latence · +44,3 % débit**, checksum identique `10400000`).
- Micro-benchmark `nnue evaluateBoard` : **2,485–2,523 µs/appel** vs 2,738 µs/appel (**-8,5 %**).
- `depth 8, 1T NNUE` : **903 644 nœuds** · **932,9 ms** vs 1 321,2 ms (**-29,4 % temps**) · **968,6 knps** vs 803,5 knps (**+20,6 % NPS**, médiane 971,1 knps) · sig `ec8e0c0b76cfe05e`.
- `depth 10, 1T NNUE` : **3 690 181 nœuds** · **3 875–4 140 ms** vs 4 699,7 ms (**-12 % à -17,5 % temps**) · **891–952 knps** vs 781,5 knps (**+14 % à +21,8 % NPS**) · sig `678246f15f3ed7c6`.
- `depth 10, 4T NNUE` : **7 233 708 nœuds** · **1 999,0 ms** vs 2 864,9 ms (**-30,2 % temps**) · **3,619 Mnps** vs 2,881 Mnps (**+25,6 % NPS**, médiane **3,714 Mnps**).
- Classical `depth 10, 1T` : **1 821,4 ms · 1,280 Mnps** (signature identique `7736455b9ebc68b9`, 0 régression).
- Validation complète : **27/27 CTest** (`NnueTest` 12/12 avec identité bit-à-bit Scalar / SSE4.1 / AVX2 sur réseau synthétique extrême et SF16 réel, fusion lazy + FinnyTable dual-store, finales KPK / fou mauvaise couleur / matériel insuffisant / rule50 ; correction au passage d'une race dans `UciEngineTest::testMainWindowControlButtons` révélée en mode NNUE).

---

## Lot 4 — Recherche (Palier Elo 1) : Correction History, CutNode & Pruning moderne

*Objectif : premier gros palier de force (+60 à +120 Elo) à complexité maîtrisée.*

- [x] **Correction History (`corrHist`)** (`heuristicsearch.cpp`) :
  - Table `pawnCorrHist[2][16384]` (EMA sur `pawnHash`, ±128 cp max, `updatePawnHash=true` dans tous les appels `makeMoveUnchecked`).
  - Mise à jour quand `!inCheck`, meilleur coup non tactique, et borne contredisant `correctedStaticEval` ; appliquée pour RFP, Razoring, NMP, Futility, stand-pat qsearch et `improving`.
- [x] **Propager `cutNode` dans `negamax`** (`heuristicsearch.cpp`) :
  - `bool cutNode` propagé dans tous les appels récursifs (`false` en PV/vérification NMP, `!cutNode` en fenêtre nulle, `true` sur coups tardifs).
  - Ajustement LMR `+1` sur `cutNode && !ttPv` (le cumul `ttMoveTactical` a été écarté après le premier match de test).
- [x] **History Pruning & SEE Pruning sur coups calmes** (`heuristicsearch.cpp`) :
  - Lecture paresseuse `ensureQuietHistory()`, History Pruning (`< -4000 * depth` à `depth <= 3`, `movesSearched >= 2`), SEE Pruning calme (`-50 * depth²` à `depth <= 5`), LMP et Futility étendus à `depth <= 4`.
- [x] **4-ply Continuation History** (`heuristicsearch.cpp`) :
  - Extension à 3 slots `ply - 1, -2, -4` (saut de `ply - 3` pour le compromis signal/mémoire, ~1,2 Mo par worker).
- [x] **Affiner la Quiescence Search** (`heuristicsearch.cpp`) :
  - [x] Corriger le cas `depth <= 0 && inCheck` (vérification `hasAnyLegalMove()` / mat) — fait dans `ecc56af`.
  - [x] SEE pruning sur le coup TT en qsearch quand `!inCheck`.
  - [ ] *(À tester plus tard avec SPRT)* : génération des échecs calmes à `qPly == 0` (quand `!inCheck`).

**Critères d'acceptation** :
- Chaque sous-fonctionnalité validée individuellement par SPRT positif (ne pas tout empiler sans mesure).

---

## Lot 5 — Recherche (Palier Elo 2) : Singular Extensions, ProbCut & PV triangulaire

*Objectif : renforcer nettement la profondeur tactique (+60 à +110 Elo supplémentaires).*

- [x] **Singular Extensions (SE) + Multi-Cut + Negative Extensions** (`heuristicsearch.cpp`) :
  - `FastMove excludedMove[MaxSearchPly + 2]` et `uint8_t doubleExtensions[MaxSearchPly + 2]` dans `SearchState`.
  - À `ply > 0`, `depth >= 7`, `hitDepth >= depth - 3`, `hitFlag != TtEmpty && hitFlag != TtUpper`, `|hitValue| < MateThreshold - 128` et `excludedMove == NoFastMove` :
    - Recherche singulière à `(depth - 1) / 2` autour de `singularBeta = hitValue - 2 * depth`.
    - Extension `+1` (ou `+2` hors PV si `singularScore < singularBeta - 20` et `doubleExtensions < 5`), *Multi-Cut* (`return singularBeta` si `singularBeta >= beta`), extension négative `-1` si `hitValue >= beta || cutNode`.
- [x] **ProbCut** (`heuristicsearch.cpp`) :
  - Sur nœuds non-PV hors échec/nœud exclu à `depth >= 5` (`|beta| < MateThreshold`), teste les captures passant `seeGe(pos, move, probCutBeta - eval)` (`probCutBeta = beta + 200`) en quiescence puis à `depth - 4`.
  - Stockage TT `TtLower` à `depth - 3` et coupure immédiate si `pcScore >= probCutBeta`.
- [x] **Deeper / Shallower LMR re-search** (`heuristicsearch.cpp`) :
  - Sur dépassement d’`alpha` après réduction LMR : `newDepth + 1` si `score > best + 35 + 2 * newDepth`, `newDepth - 1` si `score < best + newDepth` (et strictement supérieur à `newDepth - reduction`).
- [x] **Table PV triangulaire par worker** (`heuristicsearch.cpp`) :
  - Table `pvTable[MaxSearchPly + 2][MaxSearchPly + 2]` / `pvLength[]` dans `SearchState`, mise à jour sur amélioration de `alpha` en nœud PV (sans restriction `score < beta` dans `negamax`/`quiescence` afin de conserver les derniers coups de mat malgré le *Mate Distance Pruning*), avec repli sur `extractPrincipalVariation()`.

**Critères d'acceptation** :
- Validation SPRT pour SE, ProbCut et Deeper/Shallower LMR.
- PV longues (> 16 plis possibles) stables même en Lazy SMP multi-threads.

---

## Lot 6 — Lazy SMP, TT compacte, MultiPV, Gestion du temps & Build

*Objectif : meilleur scaling multi-threads, analyses MultiPV plus rapides, meilleure utilisation de la pendule et génération machine optimale.*

- [ ] **Lazy SMP : Thread Voting & diversification** (`heuristicsearch.cpp`) :
  - Collecter `(bestMove, bestScore, completedDepth)` de chaque worker (main + helpers) et appliquer un **vote pondéré** par `(score - minScore + offset) * depth` au lieu de ne retenir que `workerId == 0`.
  - Implémenter le **skip-depth** (un helper saute une profondeur si suffisamment d'autres threads la cherchent déjà) et diversifier les fenêtres d'aspiration / l'ordre racine.
- [ ] **MultiPV avec fenêtres d'aspiration** (`heuristicsearch.cpp`, `runMainSearch`) :
  - *Actuel* : chaque variante `pvIdx` est cherchée sur `(-SearchInfinity, +SearchInfinity)`.
  - *Cible* : conserver le score de l'itération précédente pour chaque ligne `pvIdx` et utiliser des fenêtres d'aspiration (avec ré-élargissement sur fail-low / fail-high).
  - Aligner les helpers sur la recherche MultiPV quand `effectiveMultiPv > 1`.
- [ ] **Table de Transposition avancée** (`heuristicsearch.cpp`, `builtinengine.h/.cpp`) :
  - Relever le plafond `Hash` au-delà de 256 Mo (ex. 1024–4096 Mo) et utiliser `madvise(..., MADV_HUGEPAGE)` sous Linux pour réduire les TLB misses.
  - Étudier le passage à des **entrées de 10 octets** (clé tronquée 16 bits, 3 entrées par cluster de 32 octets = 6 entrées par ligne de cache → **+50 % de capacité** à RAM égale), en vérifiant la sûreté multi-thread (`isPseudoLegalMove` déjà en place).
- [ ] **Gestion du temps (`Node-TM`) & commandes UCI manquantes** (`builtinengineworker.cpp`, `builtinengine.cpp`, `heuristicsearch.cpp`) :
  - Suivre les nœuds dépensés par coup racine (`rootMoveNodes[move]`) et moduler `softMilliseconds` selon la fraction de nœuds consacrés au meilleur coup (*Node Time Management*).
  - Lever les plafonds fixes `2500 ms` / `5000 ms` en mode `Strong` lorsque la cadence est longue (adapter dynamiquement à `remaining` et `increment`).
  - Supporter `go nodes <N>` et `go ponder` dans `BuiltinEngine::handleGoCommand()`.
- [ ] **Options de compilation CPU modernes** (`CMakeLists.txt`) :
  - Ajouter une option CMake (ex. `CHESSGUI_CPU_ARCH` : `portable` / `x86-64-v3` / `native`) permettant d'activer `-mpopcnt -mbmi -mbmi2 -mavx2` sur tout `chesscore` (en particulier `std::popcount` et `std::countr_zero` dans `fastboard.cpp` et `heuristicsearch.cpp`) tout en gardant un binaire portable pour les releases CI.

**Critères d'acceptation** :
- Gain de scaling mesuré à 4 et 8 threads sur `bench` et matchs multi-threads.
- Temps divisé sensiblement en analyse MultiPV 4–8 lignes.
- Tous les tests CTest (27/27+) passent sur build portable et natif.

---

## Journal d'avancement

| Lot | Statut | Gain mesuré (NPS / Elo) | Commit / Notes |
| --- | --- | --- | --- |
| Lot 0 — Bench & Métrologie | Fait | Baseline : 823 361 nœuds @ d8 1T (~1,08 Mnps, sig `5d6a853a2b9cfae7`) ; 2 832 525 @ d10 1T (~1,05 Mnps) ; 4,22 Mnps @ d10 4T | `tools/benchpositions.h`, `tools/evalprobe.cpp`, `tools/chessgui_uci.cpp` |
| Lot 1 — Quick Wins Mémoire & TT | Fait | d10 1T : +2,2 % NPS (1,075 Mnps) ; d10 4T : -7,6 % temps (4,35 Mnps) ; fuite `retired_` éliminée ; 0 copie NNUE sur null-move | `heuristicsearch.cpp`, `tests/nnue_test.cpp` |
| Lot 2 — FastBoard, MovePicker & SEE | Fait | d10 1T : **+17,5 % NPS** (1,262 Mnps, -30,0 % temps, -17,7 % nœuds) ; d10 4T : **+14,0 % NPS** (4,824 Mnps, médiane 5,018 Mnps, -20,5 % temps) | `fastboard.h/.cpp`, `heuristicsearch.cpp`, `CMakeLists.txt`, `tests/heuristiceval_test.cpp` |
| Lot 3 — NNUE, Finales & SIMD | Fait | `evaluateFromAccumulator` : **-30,7 % latence** (0,481 µs) ; NNUE d8 1T : **+20,6 % NPS** (969 knps) ; NNUE d10 4T : **+25,6 % NPS** (3,619 Mnps, -30,2 % temps) ; finales KPK/fou/rule50 + AVX-512/VNNI | `nnue.h/.cpp`, `heuristicsearch.h/.cpp`, `heuristiceval.cpp`, `tests/nnue_test.cpp`, `tests/uciengine_test.cpp` |
| Priorité 1 — Gardes, Mémoire, HugePages & Arch | Fait | Intel i5-9300H : Classique d10 1T `1 297–1 401 knps` (`portable`) / `1 528 knps` (`x86-64-v3 + PEXT`) ; NNUE d10 1T `773 knps` ; NNUE d10 4T `2 638 knps` | `ecc56af` (`givesCheck` différé + `childCheckers=0`, `TtNoEval`, mat en échec qsearch, `qint64 nodes`, `MADV_HUGEPAGE`, retrait `fc0Weight`/`fc1Weight`, `CHESSGUI_CPU_ARCH`) |
| Lot 4 — Recherche Palier Elo 1 | Fait (à affiner par SPRT) | Match 40 parties (`60 ms/coup`, NNUE 1T) : **+14 =17 -9** (**56,2 % · ~+44 Elo**) vs `ecc56af` ; NNUE d10 1T : **832 knps** (**+7,6 % NPS**, -7,2 % temps) ; Classique d10 1T : -1,3 % nœuds | `heuristicsearch.cpp`, `tests/heuristiceval_test.cpp` (`pawnCorrHist`, `cutNode`, History/SEE pruning calme, `contHist` `-1/-2/-4`, TT SEE qsearch) |
| Lot 5 — Recherche Palier Elo 2 | Fait (à affiner par SPRT) | Match 40 parties (`80 ms/coup`, NNUE 1T) : **+18 =11 -11** (**58,8 % · ~+61 Elo**) vs Lot 4 (`8814a6f`) ; ~+105 Elo cumulés estimés depuis `ecc56af` | `heuristicsearch.cpp`, `tests/heuristiceval_test.cpp` (SE + Multi-Cut + Double/Neg Ext, ProbCut, Deeper/Shallower LMR, PV triangulaire) |
| Lot 6 — SMP, TT, MultiPV, Temps & Build | À faire | — | — |
