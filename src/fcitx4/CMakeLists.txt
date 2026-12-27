set(VINPUT_FCITX4_ADDON_DIR
    "${CMAKE_INSTALL_LIBDIR}/fcitx"
    CACHE PATH "Install directory for the Fcitx4 addon shared library"
)
set(VINPUT_FCITX4_ADDON_CONF_DIR
    "${CMAKE_INSTALL_DATAROOTDIR}/fcitx/addon"
    CACHE PATH "Install directory for the Fcitx4 addon descriptor"
)

add_library(
  fcitx4-vinput MODULE config/fcitx4_config.cpp core/vinput_module.cpp dbus/dbus_client.cpp
                       input/key_filter.cpp menu/menu_view.cpp
)

set_target_properties(fcitx4-vinput PROPERTIES PREFIX "" OUTPUT_NAME "fcitx-vinput")

target_include_directories(fcitx4-vinput PRIVATE "${CMAKE_SOURCE_DIR}/src")

target_link_libraries(fcitx4-vinput PRIVATE config frontend PkgConfig::FCITX4 PkgConfig::SDBUS)

install(
  TARGETS fcitx4-vinput
  DESTINATION "${VINPUT_FCITX4_ADDON_DIR}"
  COMPONENT fcitx4
)
install(
  FILES ${CMAKE_CURRENT_SOURCE_DIR}/fcitx-vinput.conf
  DESTINATION "${VINPUT_FCITX4_ADDON_CONF_DIR}"
  COMPONENT fcitx4
)
