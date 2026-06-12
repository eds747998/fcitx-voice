cmake_minimum_required(VERSION 3.16)
project(fcitx5-voice-asr VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)
pkg_check_modules(FCITX5 REQUIRED IMPORTED_TARGET Fcitx5Core Fcitx5Utils)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
pkg_check_modules(JSONCPP REQUIRED IMPORTED_TARGET jsoncpp)

add_library(voice-asr MODULE src/voice-asr.cpp)
set_target_properties(voice-asr PROPERTIES
    PREFIX "lib"
    OUTPUT_NAME "voice-asr"
)

target_link_libraries(voice-asr PRIVATE
    PkgConfig::FCITX5
    PkgConfig::CURL
    PkgConfig::JSONCPP
)

include(GNUInstallDirs)

if(NOT FCITX5_ADDON_INSTALL_DIR)
    if(FCITX5_Fcitx5Core_LIBDIR)
        set(FCITX5_ADDON_INSTALL_DIR "${FCITX5_Fcitx5Core_LIBDIR}/fcitx5")
    else()
        set(FCITX5_ADDON_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/fcitx5")
    endif()
endif()

if(NOT FCITX5_ADDON_CONFIG_INSTALL_DIR)
    if(FCITX5_Fcitx5Core_PREFIX)
        set(FCITX5_ADDON_CONFIG_INSTALL_DIR "${FCITX5_Fcitx5Core_PREFIX}/share/fcitx5/addon")
    else()
        set(FCITX5_ADDON_CONFIG_INSTALL_DIR "${CMAKE_INSTALL_DATADIR}/fcitx5/addon")
    endif()
endif()

install(TARGETS voice-asr LIBRARY DESTINATION "${FCITX5_ADDON_INSTALL_DIR}")
install(FILES addon/voice-asr.conf DESTINATION "${FCITX5_ADDON_CONFIG_INSTALL_DIR}")
