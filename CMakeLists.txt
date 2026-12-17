cmake_minimum_required(VERSION 3.16)

if (NOT DEFINED VINPUT_PROJECT_VERSION)
  file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" VINPUT_PROJECT_VERSION LIMIT_COUNT 1)
endif ()
set(VINPUT_PROJECT_VERSION
    "${VINPUT_PROJECT_VERSION}"
    CACHE STRING "Project version for builds and release artifacts"
)
project(
  vinput
  VERSION ${VINPUT_PROJECT_VERSION}
  LANGUAGES CXX
)

if (CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
  # Fcitx5 discovers addons from its system prefix. Keep the source-build default aligned so `cmake
  # --install` produces a visible addon.
  set(CMAKE_INSTALL_PREFIX
      "/usr"
      CACHE PATH "Install path prefix, prepended onto install directories." FORCE
  )
endif ()

include(GNUInstallDirs)

option(VINPUT_BUILD_CORE "Build vinput core (daemon, CLI, GUI, data, translations)" ON)
option(VINPUT_ENABLE_LOCAL_ASR "Build with sherpa-onnx local ASR support" ON)
option(VINPUT_ENABLE_WHISPERCPP "Build with whisper.cpp local ASR support" OFF)
option(VINPUT_BUILD_FCITX5_ADDON "Build the Fcitx5 input method addon" ON)
option(VINPUT_BUILD_FCITX4_ADDON "Build the Fcitx4 input method addon" OFF)
option(VINPUT_BUILD_IBUS_FRONTEND "Build the IBus input method frontend" OFF)
option(VINPUT_BUILD_GUI "Build the Qt5/Qt6 configuration GUI" ON)
set(VINPUT_QT_MAJOR
    "auto"
    CACHE STRING "Qt major version for GUI and Qt tests: auto, 6, or 5"
)
set_property(CACHE VINPUT_QT_MAJOR PROPERTY STRINGS auto 6 5)
if (NOT VINPUT_QT_MAJOR STREQUAL "auto"
    AND NOT VINPUT_QT_MAJOR STREQUAL "6"
    AND NOT VINPUT_QT_MAJOR STREQUAL "5"
)
  message(FATAL_ERROR "VINPUT_QT_MAJOR must be one of 'auto', '6', or '5'")
endif ()
option(VINPUT_ENABLE_WERROR "Treat compiler warnings as errors" OFF)

if (VINPUT_BUILD_FCITX5_ADDON)
  find_package(Fcitx5Core REQUIRED)
  find_package(Fcitx5Config REQUIRED)
endif ()

# Compiler behavior, C++20 enforcement, diagnostics, and LTO
include(cmake/CompilerSettings.cmake)

# Define BUILD_TESTING before dependency discovery so optional Qt test deps can check it
include(CTest)

# System dependencies (PkgConfig, Threads, Gettext, LibArchive, CURL, SDBUS, PULSEAUDIO, Qt)
include(cmake/Dependencies.cmake)

# 3rdparty vendored header-only libraries (SYSTEM INTERFACE)
include(cmake/ThirdParty.cmake)

# Helper functions and test macros
include(cmake/VinputHelpers.cmake)

set(VINPUT_SYSTEMD_USER_DIR
    "${CMAKE_INSTALL_DATAROOTDIR}/systemd/user"
    CACHE PATH "Install directory for the vinput systemd --user unit"
)
set(VINPUT_DBUS_SERVICE_DIR
    "${CMAKE_INSTALL_DATAROOTDIR}/dbus-1/services"
    CACHE PATH "Install directory for the vinput D-Bus activation file"
)
set(VINPUT_RUNTIME_LIBDIR
    "${CMAKE_INSTALL_LIBDIR}/vinput"
    CACHE PATH "Install directory for bundled sherpa-onnx runtime libraries"
)
set(VINPUT_ASR_PROVIDER_DIR
    "${CMAKE_INSTALL_DATAROOTDIR}/vinput/asr-providers"
    CACHE PATH "Install directory for built-in ASR provider scripts"
)
set(VINPUT_LLM_ADAPTOR_DIR
    "${CMAKE_INSTALL_DATAROOTDIR}/vinput/llm-adapters"
    CACHE PATH "Install directory for built-in LLM adapter scripts"
)
set(VINPUT_RUNTIME_MODE
    "bundled"
    CACHE STRING "Runtime library mode for vinput-daemon: system or bundled"
)
set_property(CACHE VINPUT_RUNTIME_MODE PROPERTY STRINGS system bundled)
if (NOT VINPUT_RUNTIME_MODE STREQUAL "system" AND NOT VINPUT_RUNTIME_MODE STREQUAL "bundled")
  message(FATAL_ERROR "VINPUT_RUNTIME_MODE must be either 'system' or 'bundled'")
endif ()
set(VINPUT_DAEMON_EXECUTABLE "${CMAKE_INSTALL_FULL_BINDIR}/vinput-daemon")

configure_file(${CMAKE_SOURCE_DIR}/src/common/config.h.in ${CMAKE_BINARY_DIR}/config.h @ONLY)

add_subdirectory(src/common)
if (VINPUT_BUILD_CORE)
  add_subdirectory(data)
  add_subdirectory(src/daemon)
  add_subdirectory(src/cli)
  if (VINPUT_BUILD_GUI)
    add_subdirectory(src/gui)
  endif ()
  add_subdirectory(po)
endif ()
if (VINPUT_BUILD_FCITX5_ADDON)
  add_subdirectory(src/fcitx5)
endif ()
if (VINPUT_BUILD_FCITX4_ADDON)
  add_subdirectory(src/fcitx4)
endif ()
if (VINPUT_BUILD_IBUS_FRONTEND)
  add_subdirectory(src/ibus)
endif ()

if (VINPUT_BUILD_CORE
    AND BUILD_TESTING
    AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt"
)
  add_subdirectory(tests)
endif ()

# Umbrella target that builds every translation artefact (gettext .mo + Qt .qm)
if (VINPUT_BUILD_CORE)
  set(VINPUT_TRANSLATIONS_DEPS gettext-translations)
  if (TARGET qt-translations)
    list(APPEND VINPUT_TRANSLATIONS_DEPS qt-translations)
  endif ()
  add_custom_target(translations ALL DEPENDS ${VINPUT_TRANSLATIONS_DEPS})
endif ()

include(cmake/Packaging.cmake)
