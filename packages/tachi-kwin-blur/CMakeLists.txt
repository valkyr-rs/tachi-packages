cmake_minimum_required(VERSION 3.25)
project(tachi-kwin-blur LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(ECM 6.0 REQUIRED NO_MODULE)
list(APPEND CMAKE_MODULE_PATH ${ECM_MODULE_PATH})
include(KDEInstallDirs)
include(KDECMakeSettings)

find_package(Qt6 REQUIRED COMPONENTS Core Gui DBus Quick Widgets)
find_package(KF6 REQUIRED COMPONENTS Config CoreAddons WindowSystem)
find_package(KWin REQUIRED)

kcoreaddons_add_plugin(tachiblur SOURCES effect/main.cpp effect/blur.cpp INSTALL_NAMESPACE "kwin/effects/plugins")
target_link_libraries(tachiblur PRIVATE KWin::kwin KF6::ConfigCore Qt6::Core Qt6::Gui)

kcoreaddons_add_plugin(tachicorners SOURCES effect/corners/main.cpp effect/corners.cpp INSTALL_NAMESPACE "kwin/effects/plugins")
target_link_libraries(tachicorners PRIVATE KWin::kwin KF6::ConfigCore Qt6::Core Qt6::Gui)

kcoreaddons_add_plugin(tachifocusblur SOURCES effect/focusblur/main.cpp effect/focusblur.cpp INSTALL_NAMESPACE "kwin/effects/plugins")
target_link_libraries(tachifocusblur PRIVATE KWin::kwin KF6::ConfigCore Qt6::Core Qt6::Gui)
