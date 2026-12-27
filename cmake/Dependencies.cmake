# cmake/Dependencies.cmake Discovers system shared libraries (Tier 1 dependencies) and sets up
# imported targets.

find_package(PkgConfig REQUIRED)
find_package(Gettext REQUIRED)

set(THREADS_PREFER_PTHREAD_FLAG TRUE)
find_package(Threads REQUIRED)

if (VINPUT_BUILD_CORE)
  find_package(LibArchive REQUIRED)
  find_package(CURL REQUIRED)
  # Import PulseAudio client library via pkg-config
  pkg_check_modules(PULSEAUDIO REQUIRED IMPORTED_TARGET libpulse)
endif ()

if (VINPUT_BUILD_CORE OR VINPUT_BUILD_FCITX5_ADDON OR VINPUT_BUILD_FCITX4_ADDON)
  # Import systemd / sd-bus via pkg-config
  pkg_check_modules(SDBUS REQUIRED IMPORTED_TARGET libsystemd)
endif ()

if (VINPUT_BUILD_FCITX4_ADDON)
  pkg_check_modules(FCITX4 REQUIRED IMPORTED_TARGET fcitx fcitx-utils fcitx-config)
endif ()

if (VINPUT_BUILD_IBUS_FRONTEND)
  pkg_check_modules(IBUS REQUIRED IMPORTED_TARGET ibus-1.0 gio-2.0)
endif ()

if (VINPUT_BUILD_FCITX5_ADDON
    OR VINPUT_BUILD_FCITX4_ADDON
    OR VINPUT_BUILD_IBUS_FRONTEND
    OR (VINPUT_BUILD_CORE AND VINPUT_BUILD_GUI)
    OR BUILD_TESTING
)
  pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon)
endif ()

# Resolve Qt6 or Qt5 (>= 5.12) in root directory scope (never inside a function) so subdirectories
# (src/gui, tests) inherit Qt*Core_VERSION_* and QT_DEFAULT_MAJOR_VERSION natively for AUTOMOC and
# Qt CMake macros.
set(VINPUT_QT_VERSION_MAJOR "")
if (VINPUT_BUILD_CORE AND VINPUT_BUILD_GUI)
  set(_vinput_qt_components Core Gui Widgets Network)
  set(_vinput_qt_required TRUE)
elseif (VINPUT_BUILD_CORE AND BUILD_TESTING)
  set(_vinput_qt_components Core)
  set(_vinput_qt_required FALSE)
endif ()

if (DEFINED _vinput_qt_components)
  if (VINPUT_QT_MAJOR STREQUAL "6" OR VINPUT_QT_MAJOR STREQUAL "auto")
    find_package(
      Qt6
      COMPONENTS ${_vinput_qt_components}
      QUIET
    )
    if (Qt6_FOUND)
      set(VINPUT_QT_VERSION_MAJOR 6)
    elseif (VINPUT_QT_MAJOR STREQUAL "6" AND _vinput_qt_required)
      find_package(
        Qt6
        COMPONENTS ${_vinput_qt_components}
        REQUIRED
      )
    endif ()
  endif ()

  if (NOT VINPUT_QT_VERSION_MAJOR
      AND (VINPUT_QT_MAJOR STREQUAL "5" OR VINPUT_QT_MAJOR STREQUAL "auto")
  )
    find_package(
      Qt5 5.12
      COMPONENTS ${_vinput_qt_components}
      QUIET
    )
    if (Qt5_FOUND)
      set(VINPUT_QT_VERSION_MAJOR 5)
    elseif (VINPUT_QT_MAJOR STREQUAL "5" AND _vinput_qt_required)
      find_package(
        Qt5 5.12
        COMPONENTS ${_vinput_qt_components}
        REQUIRED
      )
    endif ()
  endif ()

  if (NOT VINPUT_QT_VERSION_MAJOR AND _vinput_qt_required)
    message(
      FATAL_ERROR
        "Could not find a suitable Qt installation (VINPUT_QT_MAJOR=${VINPUT_QT_MAJOR}; requires Qt 6 or Qt 5 >= 5.12)."
    )
  endif ()

  if (VINPUT_QT_VERSION_MAJOR)
    set(QT_DEFAULT_MAJOR_VERSION "${VINPUT_QT_VERSION_MAJOR}")
  endif ()

  unset(_vinput_qt_components)
  unset(_vinput_qt_required)
endif ()
