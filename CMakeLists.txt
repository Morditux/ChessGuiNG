cmake_minimum_required(VERSION 3.16)
project(ChessGui
        VERSION 1.8.1
        LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTORCC ON)

# Interprocedural Optimization (LTO/IPO) for Release builds.
option(CHESSGUI_ENABLE_LTO
        "Enable Interprocedural Optimization (IPO/LTO) in Release builds" ON)
if (CHESSGUI_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _chessgui_ipo_ok OUTPUT _chessgui_ipo_err)
    if (_chessgui_ipo_ok)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_MINSIZEREL ON)
    else()
        message(STATUS "IPO/LTO is not supported by this toolchain: ${_chessgui_ipo_err}")
    endif()
endif()

# Optional Profile-Guided Optimization (PGO) workflow: OFF, GENERATE, or USE.
set(CHESSGUI_PGO "OFF" CACHE STRING
        "Profile-Guided Optimization mode: OFF, GENERATE, or USE")
set_property(CACHE CHESSGUI_PGO PROPERTY STRINGS OFF GENERATE USE)
set(CHESSGUI_PGO_DIR "${CMAKE_BINARY_DIR}/pgo" CACHE PATH
        "Directory for PGO profile data")
string(TOUPPER "${CHESSGUI_PGO}" _chessgui_pgo_mode)
if (_chessgui_pgo_mode STREQUAL "GENERATE")
    file(MAKE_DIRECTORY "${CHESSGUI_PGO_DIR}")
    if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        add_compile_options("-fprofile-generate=${CHESSGUI_PGO_DIR}")
        add_link_options("-fprofile-generate=${CHESSGUI_PGO_DIR}")
    elseif (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options("-fprofile-instr-generate=${CHESSGUI_PGO_DIR}/chessgui-%m.profraw")
        add_link_options("-fprofile-instr-generate=${CHESSGUI_PGO_DIR}/chessgui-%m.profraw")
    elseif (MSVC)
        add_compile_options(/GL)
        add_link_options(/LTCG:PGINSTRUMENT)
    endif()
elseif (_chessgui_pgo_mode STREQUAL "USE")
    if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        add_compile_options("-fprofile-use=${CHESSGUI_PGO_DIR}" -fprofile-correction)
        add_link_options("-fprofile-use=${CHESSGUI_PGO_DIR}" -fprofile-correction)
    elseif (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options("-fprofile-instr-use=${CHESSGUI_PGO_DIR}/chessgui.profdata")
        add_link_options("-fprofile-instr-use=${CHESSGUI_PGO_DIR}/chessgui.profdata")
    elseif (MSVC)
        add_compile_options(/GL)
        add_link_options(/LTCG:PGOPTIMIZE)
    endif()
endif()

find_package(Qt6 6.8 REQUIRED COMPONENTS
        Core
        Gui
        Network
        Svg
        Widgets
)

find_package(Qt6 6.8 COMPONENTS Test QUIET)
find_package(Qt6 6.8 COMPONENTS LinguistTools QUIET)

qt_standard_project_setup(REQUIRES 6.8)

set(ONNXRUNTIME_ROOT "" CACHE PATH
        "Optional ONNX Runtime installation prefix")

find_path(ONNXRUNTIME_INCLUDE_DIR
        NAMES onnxruntime_cxx_api.h
        HINTS
        "${ONNXRUNTIME_ROOT}/include"
        /usr/include
        /usr/local/include
        PATH_SUFFIXES onnxruntime
)
find_library(ONNXRUNTIME_LIBRARY
        NAMES onnxruntime
        HINTS
        "${ONNXRUNTIME_ROOT}/lib"
        "${ONNXRUNTIME_ROOT}/lib64"
        /usr/lib
        /usr/local/lib
)

if (WIN32)
    find_file(ONNXRUNTIME_RUNTIME_LIBRARY
            NAMES onnxruntime.dll
            HINTS
            "${ONNXRUNTIME_ROOT}/lib"
            "${ONNXRUNTIME_ROOT}/bin"
    )
    find_file(ONNXRUNTIME_PROVIDER_RUNTIME_LIBRARY
            NAMES onnxruntime_providers_shared.dll
            HINTS
            "${ONNXRUNTIME_ROOT}/lib"
            "${ONNXRUNTIME_ROOT}/bin"
    )
endif()

if (NOT ONNXRUNTIME_INCLUDE_DIR OR NOT ONNXRUNTIME_LIBRARY
        OR (WIN32 AND (NOT ONNXRUNTIME_RUNTIME_LIBRARY
                       OR NOT ONNXRUNTIME_PROVIDER_RUNTIME_LIBRARY)))
    message(FATAL_ERROR
            "ONNX Runtime development files not found. Install libonnxruntime-dev "
            "or set ONNXRUNTIME_ROOT to its installation prefix.")
endif()

add_library(onnxruntime::onnxruntime SHARED IMPORTED GLOBAL)
if (WIN32)
    set_target_properties(onnxruntime::onnxruntime PROPERTIES
            IMPORTED_IMPLIB "${ONNXRUNTIME_LIBRARY}"
            IMPORTED_LOCATION "${ONNXRUNTIME_RUNTIME_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${ONNXRUNTIME_INCLUDE_DIR}"
    )
else()
    set_target_properties(onnxruntime::onnxruntime PROPERTIES
            IMPORTED_LOCATION "${ONNXRUNTIME_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${ONNXRUNTIME_INCLUDE_DIR}"
    )
endif()

set(CHESSGUI_MODEL "${CMAKE_CURRENT_SOURCE_DIR}/assets/models/chess-tiles-v2.onnx")
set(CHESSGUI_BUILD_MODEL "${CMAKE_CURRENT_BINARY_DIR}/model/chess-tiles-v2.onnx")
configure_file("${CHESSGUI_MODEL}" "${CHESSGUI_BUILD_MODEL}" COPYONLY)

# Optional Stockfish 16 HalfKAv2_hm NNUE network (CC0 1.0 public domain).
option(CHESSGUI_DOWNLOAD_NNUE
        "Download the CC0 Stockfish 16 NNUE network during CMake configure" ON)
set(CHESSGUI_NNUE_FILENAME "nn-5af11540bbfe.nnue")
set(CHESSGUI_NNUE_URL
        "https://tests.stockfishchess.org/api/nn/${CHESSGUI_NNUE_FILENAME}")
set(CHESSGUI_NNUE_SHA256
        "5af11540bbfefcb54e38c5dd000cab4b469dfa7599a1d55be5d2722c20a8929b")
set(CHESSGUI_NNUE_FILE "" CACHE FILEPATH
        "Optional local path to a Stockfish 16 HalfKAv2_hm .nnue file")
set(CHESSGUI_BUILD_NNUE
        "${CMAKE_CURRENT_BINARY_DIR}/model/${CHESSGUI_NNUE_FILENAME}")

if (CHESSGUI_NNUE_FILE AND EXISTS "${CHESSGUI_NNUE_FILE}")
    configure_file("${CHESSGUI_NNUE_FILE}" "${CHESSGUI_BUILD_NNUE}" COPYONLY)
elseif (CHESSGUI_DOWNLOAD_NNUE)
    set(_nnue_needs_download TRUE)
    if (EXISTS "${CHESSGUI_BUILD_NNUE}")
        file(SHA256 "${CHESSGUI_BUILD_NNUE}" _nnue_existing_sha256)
        if (_nnue_existing_sha256 STREQUAL "${CHESSGUI_NNUE_SHA256}")
            set(_nnue_needs_download FALSE)
        endif()
    endif()
    if (_nnue_needs_download)
        message(STATUS "Downloading Stockfish 16 NNUE network (${CHESSGUI_NNUE_FILENAME})...")
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/model")
        file(DOWNLOAD
                "${CHESSGUI_NNUE_URL}"
                "${CHESSGUI_BUILD_NNUE}"
                EXPECTED_HASH "SHA256=${CHESSGUI_NNUE_SHA256}"
                SHOW_PROGRESS
                TLS_VERIFY ON
                STATUS _nnue_download_status
        )
        list(GET _nnue_download_status 0 _nnue_status_code)
        list(GET _nnue_download_status 1 _nnue_status_msg)
        if (NOT _nnue_status_code EQUAL 0)
            file(REMOVE "${CHESSGUI_BUILD_NNUE}")
            message(WARNING
                    "Could not download ${CHESSGUI_NNUE_FILENAME} (${_nnue_status_msg}). "
                    "Building with classical heuristic evaluation fallback.")
        endif()
    endif()
endif()

set(app_icon "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/chessgui.png")
set_source_files_properties("${app_icon}" PROPERTIES
        QT_RESOURCE_ALIAS "icons/chessgui.png"
)

set(opening_book "${CMAKE_CURRENT_SOURCE_DIR}/assets/books/book.bin")
set_source_files_properties("${opening_book}" PROPERTIES
        QT_RESOURCE_ALIAS "books/book.bin"
)

# ---------------------------------------------------------------------------
# Object libraries. Every source file is compiled exactly once and the object
# files are embedded into the application and the test executables. Object
# libraries (rather than static archives) guarantee that Qt resource objects
# (opening book, pieces) are always linked, because all objects are included.
# ---------------------------------------------------------------------------

# Optional BMI2 PEXT sliding-piece attack lookups (fast on Intel Haswell+ and
# AMD Zen 3+; leave OFF for portable releases and AMD Zen 1/2).
option(CHESSGUI_USE_PEXT
        "Use BMI2 PEXT instructions for sliding attack lookups" OFF)

# Optional CPU architecture tuning for chesscore:
#   portable  (default) - safe for distribution across CPUs
#   x86-64-v3           - enables popcnt, bmi, bmi2, avx2, fma (Haswell+ / Zen 3+)
#   native              - optimizes for the build host CPU (-march=native)
set(CHESSGUI_CPU_ARCH "portable" CACHE STRING
        "CPU architecture tuning for chesscore: portable, x86-64-v3, or native")
set_property(CACHE CHESSGUI_CPU_ARCH PROPERTY STRINGS portable x86-64-v3 native)

# chesscore: UI-independent game logic, Qt Core and Network.
add_library(chesscore OBJECT
        appconfig.cpp
        appconfig.h
        book.cpp
        book.h
        builtinengine.cpp
        builtinengine.h
        builtinengineworker.cpp
        builtinengineworker.h
        computergamesettings.cpp
        computergamesettings.h
        craftyhashkeys.h
        curveworker.cpp
        curveworker.h
        auditreports.cpp
        auditreports.h
        enginebackend.cpp
        enginebackend.h
        evalparamfields.h
        fastboard.cpp
        fastboard.h
        gamecontroller.cpp
        gamecontroller.h
        gametree.cpp
        gametree.h
        gatewayclient.cpp
        gatewayclient.h
        heuristiceval.cpp
        heuristiceval.h
        winprobability.h
        heuristicsearch.cpp
        heuristicsearch.h
        kpkbitbase.cpp
        kpkbitbase.h
        nnue.cpp
        nnue.h
        pgnannotations.cpp
        pgnannotations.h
        pgnfile.cpp
        pgnfile.h
        rules.cpp
        rules.h
        uciengine.cpp
        uciengine.h
        uciparser.cpp
        uciparser.h
)
target_include_directories(chesscore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chesscore PUBLIC Qt6::Core Qt6::Gui Qt6::Network)
target_compile_definitions(chesscore PUBLIC
        CHESSGUI_NNUE_FILENAME="${CHESSGUI_NNUE_FILENAME}"
        CHESSGUI_BUILD_NNUE_PATH="${CHESSGUI_BUILD_NNUE}"
)
if (CHESSGUI_USE_PEXT)
    target_compile_definitions(chesscore PUBLIC CHESSGUI_USE_PEXT=1)
    if (MSVC)
        target_compile_options(chesscore PUBLIC /arch:AVX2)
    else()
        target_compile_options(chesscore PUBLIC -mbmi2)
    endif()
endif()
string(TOLOWER "${CHESSGUI_CPU_ARCH}" _chessgui_cpu_arch)
if (_chessgui_cpu_arch STREQUAL "x86-64-v3")
    if (MSVC)
        if (CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64|X64|x86")
            target_compile_options(chesscore PUBLIC /arch:AVX2)
        endif()
    elseif (CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64|X64")
        target_compile_options(chesscore PUBLIC -march=x86-64-v3)
    endif()
elseif (_chessgui_cpu_arch STREQUAL "native")
    if (MSVC)
        if (CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64|X64|x86")
            target_compile_options(chesscore PUBLIC /arch:AVX2)
        endif()
    else()
        target_compile_options(chesscore PUBLIC -march=native)
    endif()
    if (NOT CHESSGUI_USE_PEXT AND NOT CMAKE_CROSSCOMPILING AND
        CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64|X64")
        include(CheckCXXSourceRuns)
        set(_saved_req_flags "${CMAKE_REQUIRED_FLAGS}")
        if (MSVC)
            set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} /arch:AVX2")
        else()
            set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} -march=native")
        endif()
        check_cxx_source_runs("
            #include <cstdint>
            #ifdef _MSC_VER
            #include <intrin.h>
            #else
            #include <cpuid.h>
            #endif
            static void leaf(uint32_t l, uint32_t s, uint32_t &a, uint32_t &b, uint32_t &c, uint32_t &d) {
            #ifdef _MSC_VER
                int r[4] = {}; __cpuidex(r, (int)l, (int)s);
                a = r[0]; b = r[1]; c = r[2]; d = r[3];
            #else
                __cpuid_count(l, s, a, b, c, d);
            #endif
            }
            int main() {
                uint32_t a,b,c,d;
                leaf(0,0,a,b,c,d);
                if (a < 7) return 1;
                bool intel = (b==0x756E6547u && d==0x49656E69u && c==0x6C65746Eu);
                bool amd = (b==0x68747541u && d==0x69746E65u && c==0x444D4163u);
                leaf(7,0,a,b,c,d);
                if ((b & (1u << 8)) == 0) return 1;
                if (intel) return 0;
                if (amd) {
                    leaf(1,0,a,b,c,d);
                    uint32_t baseFam = (a >> 8) & 0xFu;
                    uint32_t extFam = (a >> 20) & 0xFFu;
                    uint32_t fam = baseFam == 0xFu ? (baseFam + extFam) : baseFam;
                    return fam >= 0x19u ? 0 : 1;
                }
                return 1;
            }
        " _chessgui_native_fast_pext)
        set(CMAKE_REQUIRED_FLAGS "${_saved_req_flags}")
        if (_chessgui_native_fast_pext)
            target_compile_definitions(chesscore PUBLIC CHESSGUI_USE_PEXT=1)
            message(STATUS "CHESSGUI_CPU_ARCH=native: fast BMI2 PEXT detected, enabling CHESSGUI_USE_PEXT")
        endif()
    endif()
elseif (NOT _chessgui_cpu_arch STREQUAL "portable")
    message(FATAL_ERROR
            "Unsupported CHESSGUI_CPU_ARCH='${CHESSGUI_CPU_ARCH}'. "
            "Expected one of: portable, x86-64-v3, native.")
endif()

# Portable x86-64 builds add a single POPCNT-specialized translation unit for
# the classical evaluator, dispatched once at runtime when the CPU supports it.
if (_chessgui_cpu_arch STREQUAL "portable" AND NOT MSVC AND
    CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64|X64")
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-mpopcnt" _chessgui_has_mpopcnt)
    if (_chessgui_has_mpopcnt)
        target_sources(chesscore PRIVATE heuristiceval_popcnt.cpp)
        set_source_files_properties(heuristiceval_popcnt.cpp PROPERTIES
                COMPILE_OPTIONS "-mpopcnt")
        target_compile_definitions(chesscore PRIVATE
                CHESSGUI_HAVE_POPCNT_DISPATCH=1)
        message(STATUS "Classical evaluator: runtime POPCNT dispatch enabled")
    endif()
endif()

# The opening book resource is embedded once here and is available to every
# target linking chesscore.
qt_add_resources(chesscore "ChessGui_core_book_resources"
        PREFIX "/ChessGui"
        FILES
        "${opening_book}"
)

# chessvision: screenshot board detection and FEN recognition, ONNX Runtime.
add_library(chessvision OBJECT
        boarddetector.cpp
        boarddetector.h
        fenrecognizer.cpp
        fenrecognizer.h
        visionworker.cpp
        visionworker.h
)
target_include_directories(chessvision PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chessvision PUBLIC Qt6::Gui onnxruntime::onnxruntime)
target_compile_definitions(chessvision PUBLIC
        ORT_API_MANUAL_INIT
        ORT_DLL_IMPORT
)

# chessui: reusable widgets.
# Generate the legacy .qrc explicitly because Visual Studio multi-config
# generators can lose AUTORCC object dependencies for OBJECT libraries.
set(chessui_resources)
qt_add_resources(chessui_resources
        "${CMAKE_CURRENT_SOURCE_DIR}/pieces.qrc"
)

add_library(chessui OBJECT
        chessboard.cpp
        chessboard.h
        chessboard.ui
        engineoutputwidget.cpp
        engineoutputwidget.h
        evaluationbar.cpp
        evaluationbar.h
        evaluationgraph.cpp
        evaluationgraph.h
        movelistwidget.cpp
        movelistwidget.h
        pendulumwidget.cpp
        pendulumwidget.h
        playerstrip.cpp
        playerstrip.h
)
target_sources(chessui PRIVATE ${chessui_resources})
target_include_directories(chessui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chessui PUBLIC Qt6::Widgets Qt6::Svg chesscore)

# chessapp: main window and dialogs.
add_library(chessapp OBJECT
        analysisreportdialog.cpp
        analysisreportdialog.h
        builtinenginedialog.cpp
        builtinenginedialog.h
        computergamedialog.cpp
        computergamedialog.h
        engineconfigurationdialog.cpp
        engineconfigurationdialog.h
        evalparamsdialog.cpp
        evalparamsdialog.h
        mainwindow.cpp
        mainwindow.h
        pgnselectdialog.cpp
        pgnselectdialog.h
        positioneditordialog.cpp
        positioneditordialog.h
        promotiondialog.cpp
        promotiondialog.h
        remoteenginedialog.cpp
        remoteenginedialog.h
        ucioptionsdialog.cpp
        ucioptionsdialog.h
)
target_include_directories(chessapp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chessapp PUBLIC Qt6::Network Qt6::Widgets chesscore chessui chessvision)
target_compile_definitions(chessapp PRIVATE CHESSGUI_SOURCE_MODEL_PATH="${CHESSGUI_MODEL}")

if (APPLE)
    qt_add_executable(ChessGui MACOSX_BUNDLE main.cpp)
    set_target_properties(ChessGui PROPERTIES
            MACOSX_BUNDLE_BUNDLE_NAME "ChessGui"
            MACOSX_BUNDLE_GUI_IDENTIFIER "com.chessgui.ChessGui"
            MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
            MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
            INSTALL_RPATH "@loader_path/../Frameworks"
    )
    if (ONNXRUNTIME_ROOT)
        set_target_properties(ChessGui PROPERTIES
                BUILD_RPATH "${ONNXRUNTIME_ROOT}/lib"
        )
    endif()
else()
    qt_add_executable(ChessGui main.cpp)
endif()
target_link_libraries(ChessGui PRIVATE chessapp chesscore chessui chessvision)

qt_add_resources(ChessGui "ChessGui_app_resources"
        PREFIX "/ChessGui"
        FILES
        "${app_icon}"
)

# Internationalization: source strings are English and every user-visible
# string goes through tr(). Translations are optional: when a translations/
# directory with .ts files exists and Qt Linguist tools are available, the
# .qm files are compiled and embedded into the executable.
# The LinguistTools component provides Qt6::lupdate and Qt6::lrelease; there is
# no Qt6::LinguistTools target, so the tools are tested individually.
if (TARGET Qt6::lupdate AND TARGET Qt6::lrelease AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/translations")
    file(GLOB CHESSGUI_TRANSLATIONS "${CMAKE_CURRENT_SOURCE_DIR}/translations/*.ts")
    if (CHESSGUI_TRANSLATIONS)
        qt_add_translations(ChessGui
                TS_FILES ${CHESSGUI_TRANSLATIONS}
                RESOURCE_PREFIX "/translations"
                SOURCES
                main.cpp
                appconfig.cpp appconfig.h
                auditreports.cpp auditreports.h
                book.cpp book.h
                analysisreportdialog.cpp analysisreportdialog.h
                builtinengine.cpp builtinengine.h
                builtinenginedialog.cpp builtinenginedialog.h
                computergamedialog.cpp computergamedialog.h
                computergamesettings.cpp computergamesettings.h
                engineconfigurationdialog.cpp engineconfigurationdialog.h
                enginebackend.cpp enginebackend.h
                gamecontroller.cpp gamecontroller.h
                gatewayclient.cpp gatewayclient.h
                heuristiceval.cpp heuristiceval.h heuristicsearch.cpp heuristicsearch.h
                kpkbitbase.cpp kpkbitbase.h
                pgnfile.cpp pgnfile.h
                rules.cpp rules.h
                uciengine.cpp uciengine.h
                uciparser.cpp uciparser.h
                chessboard.cpp chessboard.h
                engineoutputwidget.cpp engineoutputwidget.h
                evaluationbar.cpp evaluationbar.h
                movelistwidget.cpp movelistwidget.h
                pendulumwidget.cpp pendulumwidget.h
                boarddetector.cpp boarddetector.h
                fenrecognizer.cpp fenrecognizer.h
                visionworker.cpp visionworker.h
                mainwindow.cpp mainwindow.h
                pgnselectdialog.cpp pgnselectdialog.h
                positioneditordialog.cpp positioneditordialog.h
                promotiondialog.cpp promotiondialog.h
                remoteenginedialog.cpp remoteenginedialog.h
                ucioptionsdialog.cpp ucioptionsdialog.h
        )
    endif()
endif()

if (APPLE)
    install(TARGETS ChessGui
            BUNDLE DESTINATION .
    )
    install(FILES "${CHESSGUI_MODEL}"
            DESTINATION "ChessGui.app/Contents/MacOS/model"
    )
    install(FILES "${CHESSGUI_BUILD_NNUE}"
            DESTINATION "ChessGui.app/Contents/MacOS/model"
            OPTIONAL
    )
    if (ONNXRUNTIME_ROOT)
        install(DIRECTORY "${ONNXRUNTIME_ROOT}/lib/"
                DESTINATION "ChessGui.app/Contents/Frameworks"
                FILES_MATCHING
                PATTERN "libonnxruntime*.dylib"
        )
    endif()
else()
    install(TARGETS ChessGui
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
    install(FILES "${CHESSGUI_MODEL}"
            DESTINATION ${CMAKE_INSTALL_BINDIR}/model
    )
    install(FILES "${CHESSGUI_BUILD_NNUE}"
            DESTINATION ${CMAKE_INSTALL_BINDIR}/model
            OPTIONAL
    )
endif()
if (WIN32)
    install(FILES
            "${ONNXRUNTIME_RUNTIME_LIBRARY}"
            "${ONNXRUNTIME_PROVIDER_RUNTIME_LIBRARY}"
            DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif()
install(FILES LICENSE THIRD_PARTY_NOTICES.md
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/chessgui
)

if (APPLE)
    install(FILES assets/pieces/LICENSE-2.0.txt
            DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/chessgui
            RENAME LICENSE-CHESSNUT.txt
    )
endif()

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    install(FILES packaging/chessgui.desktop
            DESTINATION ${CMAKE_INSTALL_DATADIR}/applications
    )
    install(FILES "${app_icon}"
            DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/512x512/apps
            RENAME chessgui.png
    )
    install(FILES assets/pieces/LICENSE-2.0.txt
            DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/chessgui
            RENAME LICENSE-CHESSNUT.txt
    )

    set(CPACK_GENERATOR "DEB")
    set(CPACK_PACKAGE_NAME "chessgui")
    set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Modern chess GUI with engine analysis")
    set(CPACK_PACKAGE_CONTACT "ChessGui contributors")
    set(CPACK_DEBIAN_PACKAGE_MAINTAINER "ChessGui contributors")
    set(CPACK_DEBIAN_PACKAGE_SECTION "games")
    set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
    set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
    set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
    include(CPack)
endif()

# Developer tools (evaluation probe, benchmark, and standalone UCI CLI), not built by default.
option(CHESSGUI_BUILD_TOOLS "Build the developer tools in tools/" OFF)
if (CHESSGUI_BUILD_TOOLS)
    qt_add_executable(evalprobe tools/evalprobe.cpp)
    target_link_libraries(evalprobe PRIVATE chesscore)
    qt_add_executable(texeltune tools/texeltune.cpp)
    target_link_libraries(texeltune PRIVATE chesscore)
    qt_add_executable(chessgui-uci tools/chessgui_uci.cpp)
    target_link_libraries(chessgui-uci PRIVATE chesscore)
endif()

if (TARGET Qt6::Test AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    enable_testing()

    qt_add_executable(EvaluationBarTest
            tests/evaluationbar_test.cpp
    )
    target_link_libraries(EvaluationBarTest PRIVATE chessui chesscore Qt6::Test)
    add_test(NAME EvaluationBarTest COMMAND EvaluationBarTest)

    qt_add_executable(PendulumWidgetTest
            tests/pendulumwidget_test.cpp
    )
    target_link_libraries(PendulumWidgetTest PRIVATE chessui chesscore Qt6::Test)
    add_test(NAME PendulumWidgetTest COMMAND PendulumWidgetTest)

    qt_add_executable(PlayerStripTest
            tests/playerstrip_test.cpp
    )
    target_link_libraries(PlayerStripTest PRIVATE chessui chesscore Qt6::Test)
    add_test(NAME PlayerStripTest COMMAND PlayerStripTest)

    qt_add_executable(EvaluationGraphTest
            tests/evaluationgraph_test.cpp
    )
    target_link_libraries(EvaluationGraphTest PRIVATE chessui chesscore Qt6::Test)
    add_test(NAME EvaluationGraphTest COMMAND EvaluationGraphTest)

    qt_add_executable(MoveListWidgetTest
            tests/movelistwidget_test.cpp
    )
    target_link_libraries(MoveListWidgetTest PRIVATE chessui chesscore Qt6::Test)
    add_test(NAME MoveListWidgetTest COMMAND MoveListWidgetTest)

    qt_add_executable(HeuristicEvalTest
            tests/heuristiceval_test.cpp
    )
    target_link_libraries(HeuristicEvalTest PRIVATE chesscore Qt6::Test)
    add_test(NAME HeuristicEvalTest COMMAND HeuristicEvalTest)

    qt_add_executable(NnueTest
            tests/nnue_test.cpp
    )
    target_link_libraries(NnueTest PRIVATE chesscore Qt6::Test)
    add_test(NAME NnueTest COMMAND NnueTest)

    qt_add_executable(UciParserTest
            tests/uciparser_test.cpp
    )
    target_link_libraries(UciParserTest PRIVATE chesscore Qt6::Test)
    add_test(NAME UciParserTest COMMAND UciParserTest)

    qt_add_executable(EngineBackendTest
            tests/enginebackend_test.cpp
    )
    target_link_libraries(EngineBackendTest PRIVATE chesscore Qt6::Test)
    add_test(NAME EngineBackendTest COMMAND EngineBackendTest)

    qt_add_executable(BuiltinEngineTest
            tests/builtinengine_test.cpp
    )
    target_link_libraries(BuiltinEngineTest PRIVATE chessapp chesscore chessui chessvision Qt6::Test)
    add_test(NAME BuiltinEngineTest COMMAND BuiltinEngineTest)

    qt_add_executable(UciEngineTest
            tests/uciengine_test.cpp
    )
    target_link_libraries(UciEngineTest PRIVATE chessapp chesscore chessui chessvision Qt6::Test)
    add_test(NAME UciEngineTest COMMAND UciEngineTest)

    qt_add_executable(EngineOutputWidgetTest
            tests/engineoutputwidget_test.cpp
    )
    target_link_libraries(EngineOutputWidgetTest PRIVATE chessapp chesscore chessui chessvision Qt6::Test)
    add_test(NAME EngineOutputWidgetTest COMMAND EngineOutputWidgetTest)

    qt_add_executable(EvalParamsDialogTest
            tests/evalparamsdialog_test.cpp
    )
    target_link_libraries(EvalParamsDialogTest PRIVATE chessapp chesscore chessui chessvision Qt6::Test)
    add_test(NAME EvalParamsDialogTest COMMAND EvalParamsDialogTest)

    qt_add_executable(AppConfigTest
            tests/appconfig_test.cpp
    )
    target_link_libraries(AppConfigTest PRIVATE chessapp chesscore chessui chessvision Qt6::Test)
    add_test(NAME AppConfigTest COMMAND AppConfigTest)

    qt_add_executable(RulesTest
            tests/rules_test.cpp
    )
    target_link_libraries(RulesTest PRIVATE chessapp chesscore chessui chessvision Qt6::Test)
    add_test(NAME RulesTest COMMAND RulesTest)

    qt_add_executable(PgnFileTest
            tests/pgnfile_test.cpp
    )
    target_link_libraries(PgnFileTest PRIVATE chesscore Qt6::Test)
    add_test(NAME PgnFileTest COMMAND PgnFileTest)

    qt_add_executable(GameTreeTest
            tests/gametree_test.cpp
    )
    target_link_libraries(GameTreeTest PRIVATE chesscore Qt6::Test)
    add_test(NAME GameTreeTest COMMAND GameTreeTest)

    qt_add_executable(BookTest
            tests/book_test.cpp
    )
    target_link_libraries(BookTest PRIVATE chesscore Qt6::Test)
    add_test(NAME BookTest COMMAND BookTest)

    qt_add_executable(GameControllerTest
            tests/gamecontroller_test.cpp
    )
    target_link_libraries(GameControllerTest PRIVATE chesscore Qt6::Test)
    add_test(NAME GameControllerTest COMMAND GameControllerTest)

    qt_add_executable(GatewayClientTest
            tests/gatewayclient_test.cpp
    )
    target_link_libraries(GatewayClientTest PRIVATE chesscore Qt6::Test)
    add_test(NAME GatewayClientTest COMMAND GatewayClientTest)

    qt_add_executable(VisionTest
            tests/vision_test.cpp
    )
    target_compile_definitions(VisionTest PRIVATE CHESSGUI_SOURCE_MODEL_PATH="${CHESSGUI_MODEL}")
    target_link_libraries(VisionTest PRIVATE chessvision Qt6::Test)
    add_test(NAME VisionTest COMMAND VisionTest)

    qt_add_executable(RemoteEngineDialogTest
            tests/remoteenginedialog_test.cpp
    )
    target_link_libraries(RemoteEngineDialogTest PRIVATE chessapp chesscore chessui chessvision Qt6::Test)
    add_test(NAME RemoteEngineDialogTest COMMAND RemoteEngineDialogTest)

    qt_add_executable(UciOptionsDialogTest
            tests/ucioptionsdialog_test.cpp
    )
    target_link_libraries(UciOptionsDialogTest PRIVATE chessapp chesscore chessui chessvision Qt6::Test)
    add_test(NAME UciOptionsDialogTest COMMAND UciOptionsDialogTest)

    qt_add_executable(ChessBoardTest
            tests/chessboard_test.cpp
    )
    target_link_libraries(ChessBoardTest PRIVATE chessui chesscore Qt6::Test)
    add_test(NAME ChessBoardTest COMMAND ChessBoardTest)

    qt_add_executable(PromotionDialogTest
            tests/promotiondialog_test.cpp
    )
    target_link_libraries(PromotionDialogTest PRIVATE chessapp chesscore chessui chessvision Qt6::Test)
    add_test(NAME PromotionDialogTest COMMAND PromotionDialogTest)

    qt_add_executable(AnalysisReportDialogTest
            tests/analysisreportdialog_test.cpp
    )
    target_link_libraries(AnalysisReportDialogTest PRIVATE chessapp chesscore chessui chessvision Qt6::Test)
    add_test(NAME AnalysisReportDialogTest COMMAND AnalysisReportDialogTest)

    qt_add_executable(PositionEditorDialogTest
            tests/positioneditordialog_test.cpp
    )
    target_link_libraries(PositionEditorDialogTest PRIVATE chessapp chesscore chessui chessvision Qt6::Test)
    add_test(NAME PositionEditorDialogTest COMMAND PositionEditorDialogTest)
endif()
