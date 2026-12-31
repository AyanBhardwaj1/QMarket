cmake_minimum_required(VERSION 3.20)
project(QMarket VERSION 0.1.0 LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(QM_BUILD_TESTS "Build the unit test suite" ON)
option(QM_BUILD_APPS "Build research/demo applications" ON)
option(QM_BUILD_BENCH "Build micro-benchmarks" ON)
option(QM_NATIVE "Tune for the host CPU (-march=native)" OFF)
option(QM_SANITIZE "Build with Address+UB sanitizers" OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(qm_options INTERFACE)
target_compile_options(qm_options INTERFACE
  $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor>
)
if(QM_NATIVE)
  target_compile_options(qm_options INTERFACE -march=native)
endif()
if(QM_SANITIZE)
  target_compile_options(qm_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(qm_options INTERFACE -fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# Core library: every translation unit under src/ is part of libqmarket.
# ---------------------------------------------------------------------------
file(GLOB_RECURSE QM_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp)
add_library(qmarket STATIC ${QM_SOURCES})
add_library(qm::qmarket ALIAS qmarket)
target_include_directories(qmarket PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(qmarket PUBLIC qm_options Threads::Threads)

# ---------------------------------------------------------------------------
# Embedded web UI: every file under web/ is compiled into qm_web_assets,
# which defines qm::net::embedded_web_assets(). Only qmarket_desk links it;
# the library and the tests never depend on a built UI.
# ---------------------------------------------------------------------------
include(cmake/embed_assets.cmake)
qm_add_web_assets(qm_web_assets
  SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/web
  OUTPUT ${CMAKE_BINARY_DIR}/generated/qm_web_assets.cpp
  LINK qmarket)

# ---------------------------------------------------------------------------
# Tests: a single self-registering runner built from tests/*.cpp
# ---------------------------------------------------------------------------
if(QM_BUILD_TESTS)
  enable_testing()
  file(GLOB QM_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp)
  add_executable(qm_tests ${QM_TEST_SOURCES})
  target_link_libraries(qm_tests PRIVATE qmarket)
  add_test(NAME qm_tests COMMAND qm_tests)
endif()

# ---------------------------------------------------------------------------
# Applications and benchmarks: one executable per source file
# ---------------------------------------------------------------------------
function(qm_add_executables dir)
  file(GLOB _srcs CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${dir}/*.cpp)
  foreach(_src ${_srcs})
    get_filename_component(_name ${_src} NAME_WE)
    add_executable(${_name} ${_src})
    target_link_libraries(${_name} PRIVATE qmarket)
    if(_name STREQUAL "qmarket_desk")
      target_link_libraries(${_name} PRIVATE qm_web_assets)
    endif()
  endforeach()
endfunction()

if(QM_BUILD_APPS)
  qm_add_executables(apps)
endif()
if(QM_BUILD_BENCH)
  qm_add_executables(bench)
endif()

include(GNUInstallDirs)
install(TARGETS qmarket EXPORT QMarketTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# QMarket Desk as a desktop program: the executable (with the interface
# embedded), a desktop entry that starts it in a terminal and opens the
# browser, an icon, and the documentation.
if(TARGET qmarket_desk)
  install(TARGETS qmarket_desk RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
  install(FILES packaging/qmarket-desk.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
  install(FILES packaging/qmarket-desk.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
endif()
install(FILES README.md docs/DESK_API.md docs/DESK_PRD.md docs/MICROSTRUCTURE.md docs/PRICING.md
              docs/STATARB_RISK.md
        DESTINATION ${CMAKE_INSTALL_DOCDIR})

# Packages: cpack -G TGZ or cpack -G DEB from the build directory.
set(CPACK_PACKAGE_NAME "qmarket")
set(CPACK_PACKAGE_VENDOR "QMarket")
set(CPACK_PACKAGE_CONTACT "QMarket developers")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "Quantitative research library and QMarket Desk, a local portfolio analytics application")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/AyanBhardwaj1/QMarket")
set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
set(CPACK_GENERATOR "TGZ")
set(CPACK_STRIP_FILES ON)
set(CPACK_DEBIAN_PACKAGE_SECTION "misc")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
find_program(QM_DPKG_SHLIBDEPS dpkg-shlibdeps)
if(QM_DPKG_SHLIBDEPS)
  set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
else()
  set(CPACK_DEBIAN_PACKAGE_DEPENDS "libc6, libstdc++6")
endif()
include(CPack)
