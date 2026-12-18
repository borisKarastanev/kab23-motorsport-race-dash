cmake_minimum_required(VERSION 3.16)

# Cache compiled objects by content+effective flags, not file timestamps.
# CMake's "Unix Makefiles" generator regenerates shared per-target bookkeeping
# files (depend.make/build.make) on ANY CMakeLists.txt edit, which makes Make
# treat every object file as stale and re-invoke the compiler for it — even
# for files whose actual compile command didn't change (e.g. every version-
# bump release commit, which only affects updatemodel.cpp's DASH_VERSION
# define). ccache intercepts those re-invocations and returns a cached object
# for any file whose real preprocessed source + flags are unchanged, instead
# of recompiling. No-op if ccache isn't installed.
find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
endif()

project(bmw-e46-dash VERSION 4.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# SerialPort: the Arduino analog bridge (fuel level etc.) on USB serial.
find_package(Qt6 REQUIRED COMPONENTS Core Quick SerialBus SerialPort Network Sql)
find_package(Qt6 OPTIONAL_COMPONENTS Bluetooth)

# Cloud uplink (Phase 2). Both are hard requirements, not OPTIONAL_COMPONENTS
# like Bluetooth: there is no useful degraded mode for an uplink that cannot
# connect (libmosquitto) or cannot spool while offline (Qt6::Sql). Half a
# working uplink silently drops a session, which is worse than refusing to
# start.
#
# libmosquitto rather than QtMqtt because QtMqtt is packaged in no Debian suite
# — Pi OS Bookworm has no qt6-mqtt-dev — so it would mean install.sh building a
# Qt module from source on every fresh install. libmosquitto-dev is one apt line
# (bookworm ships 2.0.11); mosquitto-devel on the Fedora dev box.
#
# NB Qt6::Sql headers are not enough at runtime: Pi OS packages the SQLite
# driver plugin separately as libqt6sql6-sqlite, and without it addDatabase
# ("QSQLITE") fails at runtime rather than at build time. install.sh installs
# both.
find_package(PkgConfig REQUIRED)
pkg_check_modules(MOSQUITTO REQUIRED IMPORTED_TARGET libmosquitto)
# mosquitto >= 2.1 (Homebrew on macOS dev machines) includes <cjson/cJSON.h>
# from its public header, but its .pc file doesn't list cJSON's include path.
# Headers only — nothing here calls cJSON. Absent on the Pi (bookworm ships
# mosquitto 2.0.x), so QUIET and optional.
pkg_check_modules(CJSON QUIET libcjson)

qt_add_resources(RESOURCES resources.qrc)

add_executable(bmw-e46-dash
    main.cpp
    src/core/apppaths.h
    src/core/logging.cpp
    src/can/icanprovider.h
    src/can/canframes.h
    src/can/candatamodel.cpp
    src/device/dashconfig.cpp
    src/can/mockcanprovider.cpp
    src/can/realcanprovider.cpp
    src/analog/analogscaling.h
    src/analog/ianalogprovider.h
    src/analog/analogmodel.cpp
    src/analog/mockanalogprovider.cpp
    src/analog/arduinoanalogprovider.cpp
    src/race/gpsdata.h
    src/race/igpsprovider.h
    src/race/raceboxmodel.cpp
    src/race/mockraceboxprovider.cpp
    src/race/raceboxprovider.cpp
    src/race/ubxframer.cpp
    src/race/ubxdecode.cpp
    src/race/dragycommands.h
    src/race/blegpsproviderbase.cpp
    src/race/dragyprovider.cpp
    src/race/gpsintegrationmanager.cpp
    src/race/optimallap.cpp
    src/race/sessionmodel.cpp
    src/race/trackmodel.cpp
    src/device/logbuffermodel.cpp
    src/device/devicestatsmodel.cpp
    src/device/displaymodel.cpp
    src/device/updatemodel.cpp
    src/device/networkmodel.cpp
    src/device/timemodel.cpp
    src/device/sdnotify.cpp
    src/cloud/icloudclient.h
    src/cloud/cloudconfig.cpp
    src/cloud/uplinkspool.cpp
    src/cloud/mosquittocloudclient.cpp
    src/cloud/uplinkmodel.cpp
    ${RESOURCES}
)

target_include_directories(bmw-e46-dash PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
if(CJSON_FOUND)
    target_include_directories(bmw-e46-dash PRIVATE ${CJSON_INCLUDE_DIRS})
endif()

# Scoped to updatemodel.cpp only (the sole consumer of DASH_VERSION), not the
# whole target: target_compile_definitions() would put DASH_VERSION on every
# translation unit's compile command, so every version-bump release commit
# (CMakeLists.txt's PROJECT_VERSION, bumped for every release per the
# versioning process) would force a full rebuild of all 18 .cpp files on
# every in-app update — recompiling files whose source hadn't changed at all.
set_source_files_properties(src/device/updatemodel.cpp PROPERTIES
    COMPILE_DEFINITIONS "DASH_VERSION=\"${PROJECT_VERSION}\""
)

target_link_libraries(bmw-e46-dash
    Qt6::Core
    Qt6::Quick
    Qt6::SerialBus
    Qt6::SerialPort
    Qt6::Network
    Qt6::Sql
    PkgConfig::MOSQUITTO
)

if(Qt6Bluetooth_FOUND)
    target_compile_definitions(bmw-e46-dash PRIVATE HAVE_BLUETOOTH)
    target_link_libraries(bmw-e46-dash Qt6::Bluetooth)
    message(STATUS "Qt6 Bluetooth found — RaceBox and Dragy BLE providers enabled")
else()
    message(STATUS "Qt6 Bluetooth not found — only the mock GPS providers are available")
endif()

# Off by default so install.sh's plain `cmake ..` (no extra flags) never builds
# tests on the Pi. CI opts in explicitly with -DBUILD_TESTING=ON. Deliberately
# NOT include(CTest) — that module forces BUILD_TESTING to ON by default,
# which would invert this.
option(BUILD_TESTING "Build the test suite" OFF)
if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(tests)
endif()
