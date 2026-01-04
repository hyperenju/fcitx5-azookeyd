cmake_minimum_required(VERSION 3.16)
project(fcitx5-azookey VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Fcitx5Core REQUIRED)
find_package(Fcitx5Utils REQUIRED)
find_package(nlohmann_json REQUIRED)
add_fcitx5_addon(azookey src/azookey.cpp)
target_link_libraries(azookey Fcitx5::Core Fcitx5::Utils nlohmann_json::nlohmann_json)

target_compile_definitions(azookey PRIVATE FCITX_GETTEXT_DOMAIN="fcitx5-azookey")

install(TARGETS azookey
    LIBRARY DESTINATION ${FCITX_INSTALL_ADDONDIR}
    ARCHIVE DESTINATION ${FCITX_INSTALL_ADDONDIR}
    RUNTIME DESTINATION ${FCITX_INSTALL_ADDONDIR}
)

install(FILES data/azookey.conf DESTINATION ${FCITX_INSTALL_PKGDATADIR}/addon)
