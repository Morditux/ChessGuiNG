
<p align="center">
  <img src="assets/icons/chessgui-logo.png" alt="ChessGui Logo" width="140" />
</p>

<h1 align="center">ChessGui</h1>

<p align="center">
  A modern, fast, and lightweight desktop Chess GUI built with <strong>C++20</strong> and <strong>Qt 6</strong>.
</p>

<p align="center">
  <a href="https://github.com/Morditux/ChessGuiNG/actions/workflows/release.yml">
    <img src="https://github.com/Morditux/ChessGuiNG/actions/workflows/release.yml/badge.svg" alt="Release CI" />
  </a>
  <a href="https://github.com/Morditux/ChessGuiNG/releases/latest">
    <img src="https://img.shields.io/github/v/release/Morditux/ChessGuiNG?label=release" alt="Latest Release" />
  </a>
  <img src="https://img.shields.io/badge/platforms-Linux%20%7C%20macOS%20%7C%20Windows-blue" alt="Platforms: Linux, macOS, Windows" />
  <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white" alt="C++20" />
  <img src="https://img.shields.io/badge/Qt-6.8%2B-41CD52?logo=qt&logoColor=white" alt="Qt 6.8+" />
  <img src="https://img.shields.io/badge/NNUE-Stockfish%2016%20HalfKAv2__hm-orange" alt="Stockfish 16 NNUE" />
  <img src="https://img.shields.io/badge/CTest-26%20suites-brightgreen" alt="26 CTest suites" />
  <a href="LICENSE">
    <img src="https://img.shields.io/badge/license-GPL--2.0--only-lightgrey" alt="License: GPL-2.0-only" />
  </a>
</p>

Its headline feature is **automatic screenshot-to-FEN recognition**: give it a picture of a chessboard — a screenshot, a diagram, a web image — and the pieces are recognised and the exact position is loaded onto the board, with no FEN to type. On top of that, ChessGui offers a zero-config **built-in opponent** powered by a **clean-room C++20 Stockfish 16 NNUE evaluator** and bitboard alpha-beta search, an interactive chessboard interface with position editor and variations, complete chess rule validation, UCI chess engine integration (local processes or remote engines behind a chessgateway server), a dynamic evaluation bar and game curve, live PGN move history, and automatic OS-standard configuration management.

<img width="1062" height="1039" alt="image" src="https://github.com/user-attachments/assets/3f6f24f6-ee97-471f-92de-f7e4688d5849" />

---

## Automatic Screenshot-to-FEN Recognition

**Paste a chessboard picture, get the position.** ChessGui finds the board inside the image, reads all 64 squares with a bundled neural network, and puts the recognised position straight onto the chessboard — ready to play, analyse or export as FEN/PGN. No manual position setup, no external service, no FEN typing.

### How to use it

| Input | Action |
| --- | --- |
| Clipboard image | `Ctrl+V`, or `Edit -> Paste FEN or screenshot` |
| Image file | `File -> Load screenshot...` (`Ctrl+Shift+I`) |
| Drag & drop | Drop an image file, a web image, or an image URL anywhere on the window |
| Remote image | Pasting or dropping an image URL downloads it and recognises it |

All routes feed the same pipeline, so the behaviour is identical. When the screenshot carries no game-state metadata, the visible `White to play` checkbox decides the side to move.

### How it works

1. **Board detection** (`BoardDetector`) — locates an axis-aligned 8x8 board anywhere inside a larger image: grayscale conversion, horizontal/vertical gradients, 1-D peak responses, a regularly-spaced line sequence search, checkerboard correlation, parity repair, and an optional grid-snap refinement.
2. **Square classification** (`FenRecognizer`) — classifies the 64 tiles with the bundled `chess-tiles-v2.onnx` model through ONNX Runtime and assembles the resulting FEN placement.
3. **Orientation** — a pawn-rank heuristic detects a board displayed from Black's side and rotates it 180° automatically, so a flipped diagram still lands the right way up.
4. **Non-blocking** (`VisionWorker`) — detection and classification run on a dedicated `QThread`; pasting a screenshot never freezes the interface, and a request counter discards stale results when several images are processed in a row.

### Confidence feedback and fallback

The status line reports how the board was found (`raw` or grid-`aligned`), the detected orientation, and the tile-classification confidence (mean and minimum), and it asks you to verify the position when the weakest tile falls below 70%. A manual FEN paste (`Ctrl+V`) stays available as the fallback whenever an image is ambiguous.

---

## Features

- **Screenshot-to-FEN Recognition**
  - Detects an axis-aligned 8x8 chessboard inside a larger screenshot.
  - Classifies the 64 squares with the bundled `chess-tiles-v2.onnx` model via ONNX Runtime.
  - Accepts a clipboard image, an image file, a dragged image, or an image URL; reports confidence and orientation feedback while retaining a manual FEN fallback.
  - Runs detection and classification in a dedicated worker thread (`VisionWorker`), so pasting or dropping a screenshot never freezes the UI; a request counter discards stale results when several images are processed in a row.

- **Interactive Chessboard UI & Study Tools**
  - Crisp vector rendering using third-party SVG pieces (Chessnut set), selectable board themes, and optional move animations.
  - Smooth piece interaction with both click-to-move and drag-and-drop support, plus right-click coloured arrows and square highlights saved as standard PGN `[%cal]` / `[%csl]` annotations.
  - Interactive **Position Editor** (`Board -> Edit position...`, `Ctrl+E`) with piece palette, castling/en-passant controls, and live FEN validation.
  - Visual hints for selected squares, hovered squares, legal move destinations, and MultiPV engine line arrows.
  - The checked king is highlighted in red (`Board -> Highlight king in check`, `Ctrl+Shift+K`), so a position in check never depends on the `+` of the notation alone.
  - Full variation tree (`GameTree`): exploring alternative moves keeps branches in the move tree and round-trips them cleanly through PGN.
  - Automatic board resizing with responsive aspect ratio preservation.
  - The board is a read-only view of the position: it reports move intent and is refreshed by the game controller, which owns the authoritative state.

- **Complete Chess Rules Engine**
  - Clean, UI-independent C++20 rules implementation (`Rules`).
  - Full FIDE rule support: legal move generation, check detection, checkmate, stalemate, and draws by insufficient material.
  - Draw detection for threefold repetition and the fifty-move rule, claimable from the `Games -> Declare draw` menu in free play and adjudicated automatically in computer games.
  - Special moves: kingside & queenside castling, *en passant* captures, and pawn promotions (including interactive underpromotions to Queen, Rook, Bishop, or Knight with visual icons and keyboard shortcuts).

- **Built-in Opponent & Stockfish 16 NNUE Evaluation**
  - Play against the computer immediately with **no external UCI engine required** (`Games -> Play against computer`, `Ctrl+Shift+N`): choose between any connected UCI engine and the built-in **ChessGui** opponent (`BuiltinEngineWorker`) with four difficulty presets (*Beginner*, *Intermediate*, *Club*, and *Strong*), clock-aware time management, and Crafty opening-book support.
  - Clean-room C++20 **Stockfish 16 `HalfKAv2_hm` NNUE** reader and incremental evaluator (`Nnue::Network`), supporting LEB128-compressed networks (`nn-5af11540bbfe.nnue`, CC0 1.0), AVX2 / NEON SIMD acceleration, and a per-ply incremental accumulator stack in `HeuristicSearch`.
  - Automatically downloaded and SHA-256 verified at CMake configure time (`-DCHESSGUI_DOWNLOAD_NNUE=ON`), with seamless fallback to the self-contained classical evaluator (`HeuristicEval`) when offline or disabled.
  - Fast C++20 bitboard board state (`FastBoard`) with Hyperbola Quintessence sliding attacks, bitboard SEE, KPK bitbase, and alpha-beta search (iterative deepening, aspiration windows, lockless transposition table, null-move pruning, LMR, futility pruning, delta-pruned quiescence, and root-level multi-threading).
  - Classical evaluator (`HeuristicEval`) combines tapered MG/EG piece-square tables, shaped mobility, pawn structure, non-linear king danger, space, outposts, bad bishops, connected rooks, and endgame scaling — with live weight tuning via `EvalParamsDialog` and an explainable breakdown tooltip on the evaluation bar.
  - Automatically updates on each legal move and computes the whole-game evaluation curve in the background (`CurveWorker`).

- **External UCI Chess Engine Integration**
  - Connect to any UCI-compatible chess engine (Stockfish, Komodo, etc.) via asynchronous process communication (`UciEngine`).
  - MultiPV principal variations table, depth, selective depth, node counts, NPS, search time, and best move reporting (`EngineOutputWidget`).
  - Analysis limits in the engine panel: a depth limit (`Unlimited` by default) and a MultiPV count (1-8), persisted in the configuration and applied immediately to a running analysis.
  - Whole-game analysis (`Analyze Game`): the main line is replayed at a configurable depth (18 by default) and the inaccuracies, mistakes and blunders are marked in the move list, on the evaluation curve and in the PGN, each comment carrying the best alternative. The board follows the position being analysed and returns to the reviewed move when the run ends; the engine panel controls the run, so `Stop` cancels it.
  - Enriched analysis report (`Engine -> Analysis Report...`): per-player accuracy, average centipawn loss and mistake counts, plus the list of flagged moves; clicking a move jumps the board to it.
  - Real-time UCI log console and engine start/pause/stop controls.

- **Remote Engines via <a href="https://github.com/Morditux/chessgateway">chessgateway</a>**
  - `Engine -> Remote Engine...` opens a dialog to enter the gateway server address and port and query its available engines (`List available engines`).
  - The dialog talks to the server with the `chessgateway/1` JSON Lines protocol over TCP (`ChessGatewayClient`); the engine executable path never leaves the server.
  - The dialog also offers an optional access key: when the server requires client authentication (hello feature `access_keys`), the client authenticates with this key before listing engines or selecting one. An empty key on an authentication-requiring server is reported as a clear error.
  - The selected engine (host, port, engine id, name, version, and optional access key) is saved in the configuration file, replacing any local engine selection (and vice versa).
  - The remote engine is loaded as soon as it is selected (the gateway session starts immediately, so its UCI options are active without starting an analysis), and the same `GameController` flows (analysis, timed search, game state machine) drive it as they do a local engine.
  

- **Opening Book**
  - Uses the bundled `assets/books/book.bin` Crafty opening book through the `Book` class.
  - Applies book moves at the start of games against the computer and sends the resulting move list to the UCI engine when engine search begins.

- **Dynamic Evaluation Bar**
  - Compact vertical widget (`EvaluationBar`) indicating winning probability in real-time.
  - Smooth proportions, 50% equilibrium center marker, and dynamic evaluation tooltip.

- **PGN & FEN Management (Games Menu)**
  - Start a new game against the currently loaded UCI engine with PGN tags, side selection, and standard time controls (2h, 1h, 30m, 15m, or 5m blitz per player), each with an optional Fischer increment (0, 1, 2, 3, 5, 10, 15, 30, or 60 seconds per move) added to the mover's clock after every move and advertised to the engine in the `go winc/binc` command. A custom base time and increment can be entered for any other cadence.
  - Concede a game against the engine: `Games -> Resign` gives the win to the engine, and `Games -> Offer draw` is accepted while the position stays balanced (in free play the same action records an agreed draw).
  - Load full PGN game files (`Load PGN...`) or drop a `.pgn` file onto the window, with automatic move replay, check/mate validation, and live move history update.
  - Copy current FEN (`Ctrl+Shift+F`) or full PGN (`Ctrl+Shift+C`) directly to the clipboard.
  - Paste any FEN position directly from the clipboard using `Ctrl+V` or the `Edit -> Paste FEN or screenshot` menu action.
  - Import a chessboard screenshot from the clipboard, a browser drag, or a file-manager drag; see [Automatic Screenshot-to-FEN Recognition](#automatic-screenshot-to-fen-recognition) above.
  - Complete round-trip FEN export and SAN (Standard Algebraic Notation) disambiguation.

- **PGN Move History & Navigation**
  - Automatic algebraic notation generator supporting piece markers, capture markers (`x`), checks (`+`), checkmates (`#`), castling (`O-O` / `O-O-O`), and promotions (`=Q`).
  - Split-view layout allowing seamless game recording and review.
  - Full game navigation: Step backward/forward (`Left` / `Right`) and jump to start/end (`Home` / `End`, toolbar buttons, and menu actions).
  - Take back the last move (`Ctrl+Z`, toolbar button, and `Games -> Take back move`): one ply in free play, and the human's move together with the engine's reply in a computer game, so the player is back on turn.

- **UI-Independent Game Controller**
  - `GameController` owns the authoritative position, PGN history, UCI engine, opening book, heuristic evaluator, and the computer-game state machine.
  - It also owns the `ChessGatewayClient` used for remote engines and exposes a normalized engine state (`isEngineConnected`, `isEngineAnalyzing`, `engineState`) so the UI does not care whether the engine is local or remote.
  - `MainWindow` only wires widgets to controller signals, keeping the game logic fully testable without a GUI.

- **OS-Standard Configuration Management**
  - QSettings-backed INI configuration (`AppConfig`), auto-created at startup if missing.
  - Stored in the OS-standard configuration directory (`~/.config/ChessGui/` on Linux, `AppData/Local/ChessGui/` on Windows, `Library/Application Support/ChessGui/` on macOS).
  - Automatically persists the chosen UCI engine path, the selected remote engine (gateway host, port, engine id, optional access key), the analysis depth, the MultiPV limit and the game-analysis depth, the board-highlight preferences (last move and checked king), MainWindow position and size, and all splitter layout sizes.

- **Localization**
  - Every user-visible string goes through `tr()` with English as the source language.
  - A French translation is bundled in `translations/chessgui_fr.ts`; when Qt Linguist tools are available the catalog is compiled to `chessgui_fr.qm` and embedded in the executable, and it is installed automatically when the system locale asks for French.

---

## Project Structure

```
ChessGui/
├── CMakeLists.txt                 # CMake build configuration and test targets
├── LICENSE                        # GNU GPL version 2 license for ChessGui
├── main.cpp                       # Application entry point
├── mainwindow.h / .cpp            # Main application window & split layout (UI wiring only)
├── gamecontroller.h / .cpp        # UI-independent game controller (position, PGN, engine, computer game)
├── auditreports.h / .cpp          # Enriched game-analysis report data and the accuracy formula
├── analysisreportdialog.h / .cpp  # Game-analysis report dialog (accuracy, mistakes, flagged moves)
├── computergamedialog.h / .cpp    # New-game PGN and time-control dialog
├── computergamesettings.h / .cpp  # ComputerGameSettings struct and built-in difficulty presets
├── builtinengineworker.h / .cpp   # Dedicated QThread worker for the built-in opponent
├── chessboard.h / .cpp            # Chessboard widget (SVG rendering & input handling)
├── chessboard.ui                  # Qt Designer UI form for ChessBoard
├── positioneditordialog.h / .cpp  # Interactive position editor dialog (board setup & FEN)
├── promotiondialog.h / .cpp       # Pawn promotion piece selection dialog (Queen, Rook, Bishop, Knight)
├── rules.h / .cpp                 # Standalone chess rules & move validation engine
├── gametree.h / .cpp              # Move tree supporting game variations and PGN round-trip
├── pgnfile.h / .cpp                # PGN game splitting, tag pairs and game replacement
├── pgnannotations.h / .cpp         # [%csl] / [%cal] visual annotation encoding and decoding
├── pgnselectdialog.h / .cpp        # Game selection dialog for multi-game PGN files
├── fastboard.h / .cpp             # C++20 bitboard representation for evaluation and search
├── heuristiceval.h / .cpp         # Self-contained classical position evaluator
├── heuristicsearch.h / .cpp       # Alpha-beta search, TT, quiescence, and NNUE accumulator stack
├── kpkbitbase.h / .cpp            # Exact KPK endgame bitbase
├── nnue.h / .cpp                  # Clean-room Stockfish 16 HalfKAv2_hm NNUE reader & evaluator
├── evalparamsdialog.h / .cpp      # Classical evaluator weight tuning dialog
├── curveworker.h / .cpp           # Background worker for whole-game evaluation curve
├── evaluationbar.h / .cpp         # Vertical evaluation bar widget
├── evaluationgraph.h / .cpp       # Whole-game evaluation curve above the move list
├── movelistwidget.h / .cpp        # Move list table (move number, White, Black)
├── playerstrip.h / .cpp           # Player strip: turn, name, material balance and clock
├── pendulumwidget.h / .cpp        # Chess clock widgets
├── boarddetector.h / .cpp          # Screenshot chessboard detection
├── fenrecognizer.h / .cpp          # ONNX Runtime tile classification to FEN
├── visionworker.h / .cpp           # Detection/recognition worker on a dedicated thread
├── appconfig.h / .cpp             # OS-standard configuration manager (chessGui.conf)
├── enginebackend.h / .cpp         # Common UCI backend interface shared by local and remote engines
├── uciengine.h / .cpp             # UCI engine communication and process control
├── engineconfigurationdialog.h / .cpp # Local engine path and UCI option configuration
├── ucioptionsdialog.h / .cpp      # UCI option editor for the active engine
├── gatewayclient.h / .cpp         # chessgateway/1 JSON Lines client for remote engines
├── remoteenginedialog.h / .cpp    # Remote engine configuration dialog (server query & selection)
├── uciparser.h / .cpp             # UCI protocol parser and data structures
├── book.h / .cpp                  # Crafty opening-book reader and move selection
├── craftyhashkeys.h               # Crafty-compatible opening-book hash keys
├── engineoutputwidget.h / .cpp    # UCI engine analysis output, limits and control widget
├── pieces.qrc                     # Qt Resource file embedding SVGs
├── assets/
│   ├── icons/chessgui-logo.png    # Application logo
│   ├── icons/chessgui.png         # Desktop launcher icon
│   ├── icons/toolbar-*.svg        # First-party toolbar and board icons
│   ├── models/chess-tiles-v2.onnx  # Screenshot tile-classification model
│   ├── books/book.bin              # Crafty opening book
│   └── pieces/                    # Chessnut SVG piece set & Apache 2.0 license
├── translations/
│   └── chessgui_fr.ts             # French translation catalog (compiled when Linguist tools exist)
├── THIRD_PARTY_NOTICES.md          # Fenshot and tensorflow_chessbot notices
├── packaging/
│   └── chessgui.desktop           # Linux desktop launcher metadata
├── tests/
│   ├── rules_test.cpp             # Unit tests for Rules, FEN, SAN, PGN, and the new-game dialog
│   ├── heuristiceval_test.cpp     # Unit tests for heuristic evaluation
│   ├── nnue_test.cpp              # Unit tests for Stockfish 16 NNUE reader & incremental evaluator
│   ├── evalparamsdialog_test.cpp  # Unit tests for evaluator weight dialog
│   ├── gametree_test.cpp          # Unit tests for variation tree and PGN round-trip
│   ├── positioneditordialog_test.cpp # Unit tests for the position editor dialog
│   ├── evaluationbar_test.cpp     # Unit tests for EvaluationBar widget
│   ├── evaluationgraph_test.cpp   # Unit tests for the evaluation curve widget
│   ├── movelistwidget_test.cpp    # Unit tests for the move list table
│   ├── playerstrip_test.cpp       # Unit tests for the player strips
│   ├── pendulumwidget_test.cpp    # Unit tests for PendulumWidget clocks
│   ├── uciparser_test.cpp         # Unit tests for UCI parser
│   ├── enginebackend_test.cpp     # Unit tests for the shared engine backend protocol
│   ├── book_test.cpp              # Unit tests for opening-book lookup
│   ├── uciengine_test.cpp         # Unit tests for UCI engine integration
│   ├── gatewayclient_test.cpp     # Unit tests for the chessgateway/1 client
│   ├── remoteenginedialog_test.cpp# Unit tests for the remote engine dialog
│   ├── ucioptionsdialog_test.cpp  # Unit tests for the UCI option editor
│   ├── engineoutputwidget_test.cpp# Unit tests for EngineOutputWidget and its analysis limits
│   ├── appconfig_test.cpp         # Unit tests for application configuration management
│   ├── gamecontroller_test.cpp    # Unit tests for the game controller
│   ├── pgnfile_test.cpp           # Unit tests for PGN file splitting and tag parsing
│   ├── chessboard_test.cpp        # Unit tests for chessboard widget and user interactions
│   ├── promotiondialog_test.cpp   # Unit tests for promotion selection dialog
│   ├── analysisreportdialog_test.cpp # Unit tests for the analysis report dialog
│   └── vision_test.cpp            # Unit tests for board detection and FEN recognition
├── AGENTS.md                      # Guidelines and conventions for development agents
└── README.md                      # Project documentation
```

---

## Prerequisites

- **CMake** 3.16 or higher
- **C++20 Compiler** (GCC 10+, Clang 11+, or MSVC 2019+)
- **Qt 6.8+** modules:
  - `Qt6Core`
  - `Qt6Gui`
  - `Qt6Network`
  - `Qt6Widgets`
  - `Qt6Svg`
  - `Qt6Test` (optional, for running test suites)
- **ONNX Runtime** 1.23+ development package (`libonnxruntime-dev` on Ubuntu/Debian)
- **Qt Linguist tools** (`qt6-tools-dev-tools` on Ubuntu/Debian, optional): needed to compile the bundled `translations/chessgui_fr.ts` catalog into the executable; without them the UI stays in English

### Installing Dependencies (Ubuntu / Debian)

```bash
sudo apt update
sudo apt install -y build-essential cmake qt6-base-dev qt6-svg-dev libonnxruntime-dev libgl1-mesa-dev
```

### Installing Dependencies (Arch Linux)

```bash
sudo pacman -S base-devel cmake qt6-base qt6-svg
```

---

## Building and Running

### 1. Build the Application

Configure and build out-of-source with CMake:

```bash
cmake -S . -B build
cmake --build build --parallel
```

During configure, CMake automatically downloads the CC0 1.0 Stockfish 16 NNUE network (`nn-5af11540bbfe.nnue`, ~39 MB, SHA-256 verified) into `build/model/`. For offline builds, pass `-DCHESSGUI_DOWNLOAD_NNUE=OFF` (classical heuristic fallback) or point to a local file with `-DCHESSGUI_NNUE_FILE=/path/to/nn-5af11540bbfe.nnue`.

### 2. Run the Application

Launch the desktop interface:

```bash
./build/ChessGui
```

For headless environments (e.g. CI/CD or virtual frames), specify the offscreen platform:

```bash
QT_QPA_PLATFORM=offscreen ./build/ChessGui
```

### Creating an installable Debian package

The CMake configuration enables CPack's DEB generator on Linux. After configuring and building:

```bash
cpack --config build/CPackConfig.cmake
```

This creates `chessgui_1.0.7_amd64.deb` in the project root. Install it with:

```bash
sudo apt install ./chessgui_1.0.7_amd64.deb
```

The package installs the `ChessGui` executable, its desktop launcher, the generated application
icon, the GPL-2.0 license, and the runtime Qt dependencies detected by CPack.

---

## Downloads

Pre-built packages for **Windows x64**, **macOS ARM64**, and **Linux x64** (portable archive & AppImage) are published automatically by the multi-OS release workflow:

- [Latest Releases on GitHub](https://github.com/Morditux/ChessGuiNG/releases/latest)
- [Download ChessGui for Windows x64](https://github.com/Morditux/ChessGuiNG/releases/download/windows-latest/ChessGui-windows-x64.zip)

## Running Tests

ChessGui includes automated unit tests built with QtTest and integrated with CTest.

To run all unit tests:

```bash
ctest --test-dir build --output-on-failure
```

Or run individual test suites directly:

```bash
./build/RulesTest
./build/PgnFileTest
./build/HeuristicEvalTest
./build/NnueTest
./build/EvalParamsDialogTest
./build/GameTreeTest
./build/PositionEditorDialogTest
./build/EvaluationBarTest
./build/EvaluationGraphTest
./build/MoveListWidgetTest
./build/PlayerStripTest
./build/PendulumWidgetTest
./build/UciParserTest
./build/EngineBackendTest
./build/BookTest
./build/UciEngineTest
./build/GatewayClientTest
./build/RemoteEngineDialogTest
./build/UciOptionsDialogTest
./build/EngineOutputWidgetTest
./build/AppConfigTest
./build/GameControllerTest
./build/ChessBoardTest
./build/PromotionDialogTest
./build/AnalysisReportDialogTest
./build/VisionTest
```

### Test Coverage

- **`RulesTest`**: Validates starting/midgame/endgame FEN parsing, invalid FEN detection, FEN round-trip generation, SAN move parsing with disambiguation/promotions/castling, PGN file/string parsing, the computer-game dialog (time control, Fischer increment and custom cadence selection, `TimeControl` PGN tag formatting), MainWindow FEN paste / PGN loading, dragging a `.pgn` file onto the window, and perft node counts that pin the search's move generator and make/unmake pair (castling, en passant, promotions, checks).
- **`HeuristicEvalTest`**: Validates balanced opening evaluation, colour symmetry, reference positions, insufficient material (including two knights), centipawn-to-display-percentage formulas, passed, blocked and supported pawns, pawns on the seventh rank, piece advantage, hanging pieces, outposts, bad bishops, connected rooks, castling rights, opposite-coloured bishop scaling, Fool's Mate, Scholar's Mate, pawn-shelter rewards for castled kings, check penalty for the side to move, drawn single-minor endgames, and the short search (mate in one, free captures and dead drawn positions).
- **`NnueTest`**: Validates rejection of invalid `.nnue` files, LEB128 loading and reference position evaluation on `nn-5af11540bbfe.nnue`, exact colour symmetry, bit-for-bit equivalence between incremental accumulator updates and full refreshes (including captures, en passant, castling, promotions, and king mirror crossings), and search integration with an active NNUE network.
- **`GameTreeTest` / `PositionEditorDialogTest` / `EvalParamsDialogTest`**: Validate variation tree editing and PGN round-trip, interactive board setup and FEN validation, and classical evaluator weight tuning.
- **`EvaluationBarTest`**: Validates evaluation bar property clamping, color customisation, signal emission, size constraints, and offscreen widget rendering.
- **`EvaluationGraphTest`**: Validates the whole-game curve (point mapping, audit markers, cursor handling, and click-to-navigate).
- **`MoveListWidgetTest`**: Validates move-pair rendering, current-move highlighting, audit annotations, and keyboard navigation.
- **`PlayerStripTest`**: Validates the turn indicator, the player name, the material balance and the associated clock.
- **`PgnFileTest`**: Validates PGN document splitting, tag-pair extraction, move counting and single-game replacement.
- **`UciParserTest`**: Validates parsing of UCI `info` lines (depth, seldepth, score cp/mate, nodes, NPS, time, MultiPV, PV), move conversion, and win percentage mappings.
- **`EngineBackendTest`**: Validates the shared backend protocol (option handling, analysis and timed searches, restart on position change, and state transitions).
- **`UciEngineTest`**: Validates process lifecycle, mock UCI engine protocol exchange, MainWindow engine integration, the timed search `go` command (including Fischer increments), and the eager remote-engine load (MainWindow configured with a gateway host connects and loads the engine at startup, so its UCI options are active immediately).
- **`GatewayClientTest`**: Validates the `chessgateway/1` client against a fake gateway server (hello handshake, engine listing, engine selection, UCI command forwarding, UCI output events, protocol errors, and disconnection), including client authentication: a valid access key authenticates and allows listing engines, a missing or invalid key is reported and the connection is closed.
- **`RemoteEngineDialogTest`**: Validates the remote engine dialog (initial state, access key field, Ok-button enablement, engine listing against a fake gateway — including an authentication-requiring gateway — and empty engine lists).
- **`UciOptionsDialogTest`**: Validates UCI option rendering, value persistence, and the protocol values sent back for boolean options.
- **`EngineOutputWidgetTest`**: Validates analysis summary formatting, MultiPV table updating, UCI log console, engine controls, and the depth / MultiPV limit controls (including their clamping and change signal).
- **`AppConfigTest`**: Validates OS-standard configuration file path discovery, auto-creation of `chessGui.conf` at startup, persistence of window geometry/size/position, splitter sizes, remote engine settings, analysis limits, game-analysis depth, and chosen UCI engine loading.
- **`GameControllerTest`**: Validates FEN/PGN loading, SAN/UCI move recording and move numbering, illegal-move rejection, side-to-move toggling, opening-book moves, taking a move back in free play and in a computer game, resigning and offering a draw (engine decision and agreed draws), the analysis limits sent to the engine, the game-analysis depth and the enriched report it produces (per-player accuracy, average centipawn loss, mistake counts and flagged moves), a full computer game against a mock UCI engine (move previews, timed search reply, Fischer clock increment granted to the mover after each ply), engine disconnection ending the game, and the eager remote-engine connection (loaded as soon as it is selected) for analyses and computer games.
- **`ChessBoardTest`**: Validates piece rendering, move intent reporting, board flipping, and the painted-board geometry used by the panels.
- **`PromotionDialogTest`**: Validates the promotion choices, their keyboard accelerators, and the returned piece.
- **`AnalysisReportDialogTest`**: Validates the report dialog (empty state, summary and flagged-move rendering, running state and progress, depth signal, ply activation) and its integration with `MainWindow`, including the persisted analysis depth.
- **`VisionTest`**: Validates invalid-image handling and ONNX model initialization. Set `CHESSGUI_SAMPLE_IMAGE` to an image path to run an optional end-to-end detector/classifier check.

---

## License

ChessGui's project-specific source code is licensed under the GNU General Public
License, version 2 only (GPL-2.0-only). See [LICENSE](LICENSE).

The bundled third-party assets and adapted components retain their own licenses;
see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and the Chessnut
[Apache License 2.0](assets/pieces/LICENSE-2.0.txt).

## Third-Party Assets & Credits

- **Chess Pieces**: The SVG piece icons are from the [Chessnut](https://github.com/lichess-org/lila/tree/master/public/piece/chessnut) set by Alexis Luengas, licensed under the [Apache License 2.0](assets/pieces/LICENSE-2.0.txt).
- **Screenshot recognition**: The board detector and `chess-tiles-v2.onnx` model are adapted from [Fenshot](https://github.com/scoriiu/fenshot) and the MIT-licensed [tensorflow_chessbot](https://github.com/Elucidation/tensorflow_chessbot). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- **NNUE network**: The optional `nn-5af11540bbfe.nnue` Stockfish 16 network downloaded via CMake is released under the [CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/) public domain dedication. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
