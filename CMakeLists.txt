cmake_minimum_required(VERSION 3.21)
project(qllama VERSION 0.0.2 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON) # ui/*.ui -> ui_*.h for Qt Designer / Qt Creator
set(CMAKE_AUTOUIC_SEARCH_PATHS "${CMAKE_CURRENT_SOURCE_DIR}/ui")
set(CMAKE_AUTORCC ON) # resources.qrc -> qrc_resources.cpp

# ---------- Dependency checks ----------
# llama.cpp source directory. It must already be built with CMake so that
# the dynamic libraries exist under build/bin. The API in this project matches
# llama.cpp 0.9.0.
# When -DLLAMA_CPP_DIR is not given, probe the common developer location
# (~/Documents/agents/llama_cpp).
if (APPLE AND DEFINED ENV{HOME} AND EXISTS "$ENV{HOME}/Documents/agents/llama_cpp")
    set(LLAMA_CPP_DEFAULT "$ENV{HOME}/Documents/agents/llama_cpp")
else()
    set(LLAMA_CPP_DEFAULT "")
endif()
set(LLAMA_CPP_DIR "${LLAMA_CPP_DEFAULT}" CACHE PATH "llama.cpp source directory (with built build/bin/*.dylib)")

set(LLAMA_INCLUDE_DIR      "${LLAMA_CPP_DIR}/include")
set(LLAMA_GGML_INCLUDE_DIR "${LLAMA_CPP_DIR}/ggml/include")
set(LLAMA_COMMON_DIR       "${LLAMA_CPP_DIR}/common")
set(LLAMA_MTMD_DIR         "${LLAMA_CPP_DIR}/tools/mtmd")
set(LLAMA_BIN_DIR          "${LLAMA_CPP_DIR}/build/bin")

foreach(p ${LLAMA_INCLUDE_DIR}/llama.h
          ${LLAMA_GGML_INCLUDE_DIR}/ggml.h
          ${LLAMA_COMMON_DIR}/chat.h
          ${LLAMA_MTMD_DIR}/mtmd.h
          ${LLAMA_BIN_DIR}/libllama.dylib
          ${LLAMA_BIN_DIR}/libllama-common.dylib
          ${LLAMA_BIN_DIR}/libmtmd.dylib)
    if (NOT EXISTS "${p}")
        message(FATAL_ERROR "Missing dependency: ${p}\n"
            "Build llama.cpp first (cmake -B build && cmake --build build), "
            "or point -DLLAMA_CPP_DIR=<path> to the correct source directory")
    endif()
endforeach()

find_package(Qt6 REQUIRED COMPONENTS Widgets Network)

# ---------- llama.cpp interface target ----------
add_library(llamacpp_deps INTERFACE)
target_include_directories(llamacpp_deps INTERFACE
    ${LLAMA_INCLUDE_DIR}
    ${LLAMA_GGML_INCLUDE_DIR}
    ${LLAMA_COMMON_DIR}
    ${LLAMA_MTMD_DIR})
target_link_libraries(llamacpp_deps INTERFACE
    ${LLAMA_BIN_DIR}/libllama.dylib
    ${LLAMA_BIN_DIR}/libllama-common.dylib
    ${LLAMA_BIN_DIR}/libmtmd.dylib)
# Locate libllama / libggml-* / libllama-common at runtime through @rpath
target_link_options(llamacpp_deps INTERFACE "-Wl,-rpath,${LLAMA_BIN_DIR}")

set(LLAMA_SRCS src/chat/LlamaChat.cpp)

# ---------- GUI client ----------
add_executable(qllama MACOSX_BUNDLE
    src/app/main.cpp
    src/ui/MainWindow.cpp
    src/ui/MainWindow.h
    src/ui/ConfigDialog.cpp
    src/ui/ConfigDialog.h
    src/chat/ChatWorker.cpp
    src/chat/ChatWorker.h
    src/chat/ImageHistory.cpp
    src/chat/ImageHistory.h
    src/chat/ImageScaling.cpp
    src/chat/ImageScaling.h
    src/common/I18n.cpp
    src/common/I18n.h
    src/common/ModelFiles.cpp
    src/common/ModelFiles.h
    src/chat/LlamaChat.h
    src/common/Logging.cpp
    src/common/Logging.h
    src/chat/Markdown.cpp
    src/chat/Markdown.h
    src/ui/ModelManageDialog.cpp
    src/ui/ModelManageDialog.h
    src/ui/ModelListModel.cpp
    src/ui/ModelListModel.h
    src/system/SysMonitor.cpp
    src/system/SysMonitor.h
    src/session/Session.h
    src/session/SessionStore.cpp
    src/session/SessionStore.h
    src/common/Theme.cpp
    src/common/Theme.h
    ui/mainwindow.ui
    ui/configdialog.ui
    ui/modelmanagedialog.ui
    resources.qrc
    assets/qllama.icns
    ${LLAMA_SRCS}
    README.md
    pack.sh)
target_include_directories(qllama PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(qllama PROPERTIES
    MACOSX_BUNDLE_BUNDLE_NAME "qllama"
    MACOSX_BUNDLE_GUI_IDENTIFIER "local.qllama"
    MACOSX_BUNDLE_ICON_FILE "qllama.icns")
set_source_files_properties(assets/qllama.icns PROPERTIES
    MACOSX_PACKAGE_LOCATION "Resources")
target_link_libraries(qllama PRIVATE Qt6::Widgets Qt6::Network llamacpp_deps)
# Homebrew Qt framework directory (needed when Qt uses @rpath install names)
if (APPLE AND EXISTS "/opt/homebrew/opt/qt/lib")
    target_link_options(qllama PRIVATE "-Wl,-rpath,/opt/homebrew/opt/qt/lib")
endif()

# ---------- Smoke test (no GUI, verifies the llama.cpp integration) ----------
add_executable(qllama_smoke src/app/smoke.cpp ${LLAMA_SRCS})
target_include_directories(qllama_smoke PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(qllama_smoke PRIVATE llamacpp_deps)

# ---------- Model-free core tests (Markdown / session storage) ----------
enable_testing()
add_executable(qllama_tests
    tests/core_tests.cpp
    src/chat/ImageHistory.cpp
    src/chat/ImageScaling.cpp
    src/chat/Markdown.cpp
    src/common/I18n.cpp
    src/common/ModelFiles.cpp
    src/common/Theme.cpp
    src/session/SessionStore.cpp)
target_include_directories(qllama_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(qllama_tests PRIVATE Qt6::Widgets llamacpp_deps)
add_test(NAME qllama_core_tests COMMAND qllama_tests)
# If the Markdown regression test ever loops again, fail through the ctest timeout
# instead of hanging forever.
set_tests_properties(qllama_core_tests PROPERTIES TIMEOUT 30)

# ---------- Model-backed KV branch tests (regenerate / edit / follow-up) ----------
# Requires a GGUF model: run with
#   QLLAMA_TEST_MODEL=<model.gguf> ctest --test-dir build --output-on-failure
# Without the variable the test reports skipped (exit code 77) instead of failing.
add_executable(qllama_kv_tests tests/chat_branch_tests.cpp ${LLAMA_SRCS})
target_include_directories(qllama_kv_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(qllama_kv_tests PRIVATE llamacpp_deps)
add_test(NAME qllama_kv_branch_tests COMMAND qllama_kv_tests)
set_tests_properties(qllama_kv_branch_tests PROPERTIES
    SKIP_RETURN_CODE 77
    TIMEOUT 300)
