cmake_minimum_required(VERSION 3.25)
project(tachi-focus LANGUAGES C CXX)

set(CMAKE_C_STANDARD 17)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(ECM 6.0 REQUIRED NO_MODULE)
list(APPEND CMAKE_MODULE_PATH ${ECM_MODULE_PATH})
include(KDEInstallDirs)
include(KDECMakeSettings)

find_package(Qt6 REQUIRED COMPONENTS Core Gui DBus Quick Widgets)
find_package(KF6 REQUIRED COMPONENTS Config CoreAddons WindowSystem)
find_package(KWin REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)

# The window side, in KWin.
kcoreaddons_add_plugin(tachifocus SOURCES effect/main.cpp effect/focus.cpp INSTALL_NAMESPACE "kwin/effects/plugins")
target_link_libraries(tachifocus PRIVATE KWin::kwin Qt6::Core Qt6::DBus)

# The helper that sets the priorities, in C.
add_executable(tachi-focusd daemon/tachi-focusd.c daemon/focus-core.c)
target_compile_options(tachi-focusd PRIVATE -Wall -Wextra -Werror)
target_link_libraries(tachi-focusd PRIVATE PkgConfig::SYSTEMD)
set_target_properties(tachi-focusd PROPERTIES AUTOMOC OFF LINKER_LANGUAGE C)
install(TARGETS tachi-focusd DESTINATION lib/tachi)
install(FILES daemon/tachi-focusd.service DESTINATION lib/systemd/user)
# On for every user, like the desktop's own services.
install(CODE "file(MAKE_DIRECTORY \"\$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/lib/systemd/user/graphical-session.target.wants\")
  file(CREATE_LINK ../tachi-focusd.service
       \"\$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/lib/systemd/user/graphical-session.target.wants/tachi-focusd.service\" SYMBOLIC)")
install(FILES system/tachi-focus-user-slice.conf DESTINATION lib/systemd/system/user.slice.d RENAME 50-tachi-focus.conf)
