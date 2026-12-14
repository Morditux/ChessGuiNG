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

- [ ] **Unifier les buffers de `MovePicker` (6 Ko → 2 Ko par pli)** (`heuristicsearch.cpp`) :
  - *Actuel* : `good_[256]`, `quiets_[256]`, `bad_[256]` = ~6 Ko sur la pile par pli (~180 Ko à 30 plis, dépasse L1D).
  - *Cible* : un seul tableau `ScoredMove moves_[MaxMoves]` partagé, partitionné en place (bonnes tactiques en tête, mauvaises tactiques en fin ou segment dédié, calmes générés après les tactiques).
- [ ] **Remplacer le tri par sélection $O(N^2)$ intégral des coups calmes** (`heuristicsearch.cpp`, `MovePicker::next`) :
  - Utiliser un *partial insertion sort* au-dessus d'un seuil d'historique (les coups à score très négatif n'ont pas besoin d'être triés finement).
  - Éviter le double décodage `isTacticalMove()` + `computeCaptureGain()` dans `generateTacticals()`.
- [ ] **Ajouter un générateur dédié aux évasions d'échec `FastBoard::generateEvasions()`** (`fastboard.cpp`, `heuristicsearch.cpp`) :
  - *Actuel* : en échec (y compris double échec), `MovePicker` génère tous les coups pseudo-légaux de toutes les pièces puis filtre via `isLegalMove()`.
  - *Cible* : en double échec, ne générer que les coups du roi ; en échec simple, ne générer que les coups du roi et les captures/interpositions sur `betweenBB[kSq][checkerSq] | cs.checkers` (+ prise en passant si le pion donnant échec est capturable e.p.).
- [ ] **Optimiser `FastBoard::computeCheckState()`** (`fastboard.cpp`, `heuristicsearch.cpp`) :
  - Précalculer `pseudoBishopAttacks[64]` et `pseudoRookAttacks[64]` (`occ = 0`, 1 Ko au total) dans `AttackTables` au lieu d'appeler `bishopAttacks(kSq, 0)` / `rookAttacks(kSq, 0)` via les tables magic.
  - Éviter le double appel à `computeCheckState()` dans `repetitionHash()` lorsqu'un `epSquare` est présent (passer `cs` ou ne vérifier la légalité e.p. que si nécessaire).
  - Différer `computeCheckState()` du nœud fils après les coupures immédiates (répétition / TT) lorsque c'est rentable, ou séparer le calcul léger de `checkers` de celui de `pinned`.
- [ ] **Implémenter `seeGe(pos, move, threshold)` avec constantes `constexpr`** (`fastboard.cpp`, `heuristicsearch.cpp`) :
  - Remplacer les appels à `HeuristicEval::pieceValue()` dans `seeValueFast()` par une table `constexpr` interne (sans appel inter-TU et indépendant des réglages classiques quand NNUE est actif).
  - Ajouter `seeGe()` avec sortie anticipée (*early-exit*) pour `MovePicker`, SEE pruning et `quiescence` (garder `seeValueFast()` pour l'API/les tests existants).
- [ ] **Envisager le support optionnel BMI2 `PEXT`** (`fastboard.h` / `fastboard.cpp`) :
  - Dispatch runtime ou option CMake pour `_pext_u64` sur CPU x86-64 à `PEXT` rapide (Intel Haswell+, AMD Zen 3+ ; exclure Zen 1/2).

**Critères d'acceptation** :
- Gain NPS mesuré sur `bench` (attendu : +15 % à +30 %).
- Exactitude stricte des coups générés vérifiée par tests perft / `RulesTest` / `HeuristicEvalTest`.

---

## Lot 3 — NNUE, Finales & Micro-optimisations SIMD (vitesse + précision en finale)

*Objectif : accélérer l'inférence NNUE et corriger les angles morts de fin de partie en mode NNUE.*

- [ ] **Appliquer les gardes-fous de finales et le *rule50 damping* en mode NNUE** (`heuristicsearch.cpp`, `leafScore()`) :
  - *Actuel* : quand `state.nnue != nullptr`, `leafScore()` ignore `isInsufficientMaterial`, `isWrongColouredRookPawnEnding`, `KpkBitbase` et `halfmoveClock`.
  - *Cible* :
    - Retourner `0` sur matériel insuffisant / finale fou + pion tour mauvaise couleur, et interroger `KpkBitbase` sur 3 pièces avec 1 pion.
    - Appliquer l'amortissement règle des 50 coups : `eval = eval * (200 - pos.halfmoveClock) / 200` (calibré comme Stockfish).
    - Étudier le scaling matériel / optimisme sur la sortie NNUE.
- [ ] **Optimiser la chaîne paresseuse et `FinnyTable`** (`nnue.cpp`, `heuristicsearch.cpp`) :
  - Éviter la double copie `FinnyEntry -> Accumulator` (3 Ko) dans `refreshPerspectiveWithCache()` (appliquer le delta vers `entry` et `acc` dans la même passe SIMD ou fusionner).
  - Dans `ensureAccumulatorReady()`, lorsque `ply - p >= 2`, fusionner les deltas sur les plis intermédiaires au lieu de lire/écrire 3 Ko à chaque pli intermédiaire.
- [ ] **Vectoriser et dérouler les noyaux SIMD** (`nnue.cpp`) :
  - Vectoriser en AVX2 l'activation duale `SqrClippedReLU || ClippedReLU` sur `fc0Out` (actuellement boucle scalaire `int64_t`).
  - Remplacer la boucle `while (mask != 0)` de collecte NNZ en AVX2 par une *lookup table* 8 bits + déroulage ×2 des blocs non nuls dans le matmul `fc0`.
  - Ajouter un backend **AVX-512 / AVX-512 VNNI** (`_mm512_dpbusd_epi32`) et/ou **AVX2-VNNI** avec dispatch runtime dans `detectSimdArch()`.
  - Dérouler par 4 registres les boucles `applyDelta` / `accumulateFeatures` en **SSE4.1** et **NEON** (+ collecte NNZ vectorisée).
- [ ] *(Optionnel / long terme)* **Architecture Dual-NNUE (Big + Small, Stockfish 16.1+)** :
  - Intégrer un petit réseau (`L1 = 128`) déclenché lorsque `|psqt|` dépasse un seuil, réservant le réseau `L1 = 1536` aux positions équilibrées (~1,5× à 2× NPS).

**Critères d'acceptation** :
- `NnueTest` passe avec identité bit-à-bit entre Scalar / SSE4.1 / AVX2 / AVX-512 / NEON.
- Tests dédiés sur finales KPK / fou de mauvaise couleur / règle des 50 coups en mode NNUE.

---

## Lot 4 — Recherche (Palier Elo 1) : Correction History, CutNode & Pruning moderne

*Objectif : premier gros palier de force (+60 à +120 Elo) à complexité maîtrisée.*

- [ ] **Correction History (`corrHist`)** (`heuristicsearch.cpp`) :
  - Maintenir une table de correction de `rawStaticEval` par `pawnHash` (ex. `[2][16384]`) — puis éventuellement par matériel / pièces non-pions et coups précédents.
  - Mettre à jour après recherche quand le nœud n'est pas en échec, que le meilleur coup n'est pas tactique, et que le score recherché contredit la borne par rapport à l'eval statique.
  - Utiliser `correctedEval` pour RFP, Razoring, NMP, Futility et `improving`.
- [ ] **Propager `cutNode` dans `negamax`** (`heuristicsearch.cpp`) :
  - Passer `bool cutNode` (faux sur nœuds PV, inversé sur les recherches à fenêtre nulle, vrai sur les coups tardifs).
  - Ajuster LMR : `+1` ou `+2` de réduction sur `cutNode && !ttPv`, réduction supplémentaire si le coup TT est tactique.
- [ ] **History Pruning & SEE Pruning sur coups calmes** (`heuristicsearch.cpp`) :
  - Élaguer les coups calmes à faible profondeur (`depth <= 4..5`) dont `mainHistory + contHist < -threshold * depth`.
  - Élaguer les coups calmes à `depth <= 6` qui échouent à `seeGe(pos, move, -margin * depth)`.
  - Étendre LMP et Futility Pruning progressivement au-delà de `depth <= 3` (ex. `depth <= 6..7`), calibré par SPRT.
- [ ] **4-ply Continuation History** (`heuristicsearch.cpp`) :
  - Étendre `contHist` de `ply - 1, ply - 2` à `ply - 4` (en vérifiant le compromis mémoire / cache).
- [ ] **Affiner la Quiescence Search** (`heuristicsearch.cpp`) :
  - Corriger le cas `depth <= 0 && inCheck` (ne pas retourner `leafScore` sans vérifier l'absence de coup légal / mat).
  - Tester la génération des échecs calmes à `qPly == 0` (quand `!inCheck`) et le SEE pruning sur le coup TT en qsearch.

**Critères d'acceptation** :
- Chaque sous-fonctionnalité validée individuellement par SPRT positif (ne pas tout empiler sans mesure).

---

## Lot 5 — Recherche (Palier Elo 2) : Singular Extensions, ProbCut & PV triangulaire

*Objectif : renforcer nettement la profondeur tactique (+60 à +110 Elo supplémentaires).*

- [ ] **Singular Extensions (SE) + Multi-Cut + Negative Extensions** (`heuristicsearch.cpp`) :
  - Ajouter `FastMove excludedMove = NoFastMove` dans le contexte de pli (`SearchState` par pli).
  - À `depth >= 7`, si un coup TT existe avec `ttDepth >= depth - 3`, `flag != TtUpper`, score non-mat et `excludedMove == NoFastMove` :
    - Calculer `singularBeta = ttValue - k * depth` et chercher à `depth / 2` en excluant `ttMove`.
    - Si `singularScore < singularBeta` : extension `+1` (voire `+2` si marge très forte et budget d'extensions doubles).
    - Si `singularBeta >= beta` : *Multi-Cut* (retour immédiat `singularBeta`).
    - Si `ttValue >= beta` ou `cutNode` : *Negative Extension* (`-1`).
- [ ] **ProbCut** (`heuristicsearch.cpp`) :
  - Sur nœuds non-PV à `depth >= 5` hors échec (`|beta| < MateThreshold`), tester les captures passant `seeGe(pos, move, probCutBeta - eval)` à `depth - 4` sur la fenêtre `(probCutBeta - 1, probCutBeta)`.
  - Si un coup dépasse `probCutBeta`, stocker en TT et couper.
- [ ] **Deeper / Shallower LMR re-search** (`heuristicsearch.cpp`) :
  - Lorsqu'une recherche réduite LMR dépasse `alpha`, moduler la profondeur de re-search (`newDepth + 1` si le score dépasse largement `best`, `newDepth - 1` s'il reste bas).
- [ ] **Table PV triangulaire par worker** (`heuristicsearch.cpp`) :
  - Remplacer la dépendance exclusive à la TT (`extractPrincipalVariation`, plafonnée à 16 plis) par une table PV triangulaire `[MaxSearchPly][MaxSearchPly]` mise à jour sur amélioration de `alpha` en nœud PV.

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
| Lot 2 — FastBoard, MovePicker & SEE | À faire | — | — |
| Lot 3 — NNUE, Finales & SIMD | À faire | — | — |
| Lot 4 — Recherche Palier Elo 1 | À faire | — | — |
| Lot 5 — Recherche Palier Elo 2 | À faire | — | — |
| Lot 6 — SMP, TT, MultiPV, Temps & Build | À faire | — | — |
