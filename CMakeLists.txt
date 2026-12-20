cmake_minimum_required(VERSION 3.20)
project(gr_decode VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

string(COMPARE EQUAL "${CMAKE_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}" GR_IS_TOP_LEVEL)

set(GR_ENABLE_ROOT "AUTO" CACHE STRING "Build CERN ROOT unified .root & eval support (AUTO, ON, OFF)")
set_property(CACHE GR_ENABLE_ROOT PROPERTY STRINGS AUTO ON OFF)

set(GR_ENABLE_ONLINE "AUTO" CACHE STRING "Build ZeroMQ online streaming & HTTP DQM support (AUTO, ON, OFF)")
set_property(CACHE GR_ENABLE_ONLINE PROPERTY STRINGS AUTO ON OFF)

option(GR_ENABLE_ARTEMIS "Build standalone Artemis export tool (tools/artemis)" OFF)
option(GR_BUILD_CLI "Build the gr-decode CLI executable" ON)
option(GR_BUILD_TESTS "Build gr-decode unit and CLI integration tests" ON)

if(GR_BUILD_TESTS)
  enable_testing()
endif()

find_package(Threads REQUIRED)
include(cmake/gr_zstd.cmake)

function(gr_apply_strict_flags target_name)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic -ffp-contract=off)
  elseif(MSVC)
    target_compile_options(${target_name} PRIVATE /W4 /utf-8 /fp:strict)
    target_compile_definitions(${target_name} PRIVATE NOMINMAX)
  endif()
endfunction()

# Resolve GR_ENABLE_ROOT (AUTO / ON / OFF)
string(TOUPPER "${GR_ENABLE_ROOT}" _GR_ROOT_MODE)
set(GR_ROOT_ACTIVE FALSE)
if(_GR_ROOT_MODE STREQUAL "AUTO")
  find_package(ROOT QUIET COMPONENTS Core RIO Tree Hist MathCore Gpad Graf)
  if(ROOT_FOUND)
    set(GR_ROOT_ACTIVE TRUE)
  endif()
elseif(_GR_ROOT_MODE)
  find_package(ROOT REQUIRED COMPONENTS Core RIO Tree Hist MathCore Gpad Graf)
  set(GR_ROOT_ACTIVE TRUE)
endif()

# Resolve GR_ENABLE_ONLINE (AUTO / ON / OFF)
string(TOUPPER "${GR_ENABLE_ONLINE}" _GR_ONLINE_MODE)
set(GR_ONLINE_ACTIVE FALSE)
if(_GR_ONLINE_MODE STREQUAL "AUTO")
  find_path(_GR_ZMQ_PROBE_INCLUDE NAMES zmq.h)
  find_library(_GR_ZMQ_PROBE_LIBRARY NAMES zmq libzmq)
  if(Threads_FOUND AND _GR_ZMQ_PROBE_INCLUDE AND _GR_ZMQ_PROBE_LIBRARY)
    include(cmake/gr_zmq.cmake)
    set(GR_ONLINE_ACTIVE TRUE)
  endif()
elseif(_GR_ONLINE_MODE)
  include(cmake/gr_zmq.cmake)
  set(GR_ONLINE_ACTIVE TRUE)
endif()

message(STATUS "gr-decode ${PROJECT_VERSION}: ROOT=${GR_ROOT_ACTIVE} (requested=${GR_ENABLE_ROOT}), ONLINE=${GR_ONLINE_ACTIVE} (requested=${GR_ENABLE_ONLINE}), ARTEMIS=${GR_ENABLE_ARTEMIS}")

# Header-only target (Layers 1-3 + ROOT-independent bld1 exporter)
add_library(gr_header_only INTERFACE)
add_library(gr::header_only ALIAS gr_header_only)
set_target_properties(gr_header_only PROPERTIES EXPORT_NAME header_only)
target_compile_features(gr_header_only INTERFACE cxx_std_17)
target_include_directories(gr_header_only INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_link_libraries(gr_header_only INTERFACE gr_zstd::zstd)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(gr_header_only INTERFACE -ffp-contract=off)
elseif(MSVC)
  target_compile_options(gr_header_only INTERFACE /fp:strict)
  target_compile_definitions(gr_header_only INTERFACE NOMINMAX)
endif()

# Compiled core static library (GR_COMPILED_LIB=1 prevents header-only ODR clashes)
add_library(gr_core STATIC src/core_inst.cpp)
add_library(gr::core ALIAS gr_core)
set_target_properties(gr_core PROPERTIES EXPORT_NAME core)
target_include_directories(gr_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_compile_definitions(gr_core
  PUBLIC
    GR_COMPILED_LIB=1
    GR_DECODE_VERSION="${PROJECT_VERSION}"
  PRIVATE
    GR_ENABLE_THREADS=1
)
target_link_libraries(gr_core PUBLIC gr_zstd::zstd Threads::Threads)
gr_apply_strict_flags(gr_core)

set(GR_INSTALL_TARGETS gr_header_only gr_core)
set(GR_CLI_EXTRA_LIBS "")
set(GR_CLI_COMPILE_DEFS "")

if(GR_ROOT_ACTIVE)
  add_library(gr_root_sink STATIC
    adapters/root/root_sink.cpp
    adapters/root/eval_res.cpp
  )
  add_library(gr::root_sink ALIAS gr_root_sink)
  set_target_properties(gr_root_sink PROPERTIES EXPORT_NAME root_sink)
  target_include_directories(gr_root_sink
    PUBLIC
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
      $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  )
  target_link_libraries(gr_root_sink PUBLIC
    gr_core
    ROOT::Core ROOT::RIO ROOT::Tree ROOT::Hist ROOT::MathCore ROOT::Gpad ROOT::Graf
  )
  target_compile_definitions(gr_root_sink PUBLIC GR_HAS_ROOT_SINK=1)
  gr_apply_strict_flags(gr_root_sink)
  list(APPEND GR_INSTALL_TARGETS gr_root_sink)
  list(APPEND GR_CLI_EXTRA_LIBS gr_root_sink)
  list(APPEND GR_CLI_COMPILE_DEFS GR_HAS_ROOT_SINK=1)
endif()

if(GR_ONLINE_ACTIVE)
  add_library(gr_online STATIC adapters/online/online_dqm.cpp)
  add_library(gr::online ALIAS gr_online)
  set_target_properties(gr_online PROPERTIES EXPORT_NAME online)
  target_include_directories(gr_online
    PUBLIC
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
      $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  )
  target_link_libraries(gr_online PUBLIC gr_core gr_zmq::zmq Threads::Threads)
  target_compile_definitions(gr_online PUBLIC GR_HAS_ONLINE=1)
  gr_apply_strict_flags(gr_online)
  list(APPEND GR_INSTALL_TARGETS gr_online)
  list(APPEND GR_CLI_EXTRA_LIBS gr_online)
  list(APPEND GR_CLI_COMPILE_DEFS GR_HAS_ONLINE=1)
endif()

if(GR_BUILD_CLI)
  add_executable(gr-decode cli/main.cpp)
  target_link_libraries(gr-decode PRIVATE gr_core ${GR_CLI_EXTRA_LIBS})
  target_compile_definitions(gr-decode PRIVATE ${GR_CLI_COMPILE_DEFS})
  gr_apply_strict_flags(gr-decode)
  list(APPEND GR_INSTALL_TARGETS gr-decode)
endif()

if(GR_ENABLE_ARTEMIS)
  if(NOT GR_ROOT_ACTIVE)
    message(FATAL_ERROR "GR_ENABLE_ARTEMIS requires ROOT (set GR_ENABLE_ROOT=ON or AUTO)")
  endif()
  add_subdirectory(tools/artemis)
endif()

# Store only relative paths so --install --prefix and moved installations work.
file(RELATIVE_PATH GR_PREFIX_FROM_BIN "${CMAKE_INSTALL_FULL_BINDIR}" "${CMAKE_INSTALL_PREFIX}")
file(RELATIVE_PATH GR_LIB_FROM_PREFIX "${CMAKE_INSTALL_PREFIX}" "${CMAKE_INSTALL_FULL_LIBDIR}")
file(RELATIVE_PATH GR_DATA_FROM_PREFIX "${CMAKE_INSTALL_PREFIX}" "${CMAKE_INSTALL_FULL_DATADIR}/gr-decode")
if(TARGET gr-decode-artemis)
  set(GR_ARTEMIS_ACTIVE TRUE)
else()
  set(GR_ARTEMIS_ACTIVE FALSE)
endif()
configure_file(scripts/thisgrdecode.sh.in thisgrdecode.sh @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/thisgrdecode.sh" DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(FILES examples/sample.conf examples/sample.map DESTINATION "${CMAKE_INSTALL_DATADIR}/gr-decode")
install(DIRECTORY calib/e616 DESTINATION "${CMAKE_INSTALL_DATADIR}/gr-decode/calib")
install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/gr-decode")
install(DIRECTORY docs/ DESTINATION "${CMAKE_INSTALL_DOCDIR}" FILES_MATCHING
        PATTERN "*.html" PATTERN "*.css")

# Install targets and CMake package config
install(TARGETS ${GR_INSTALL_TARGETS}
  EXPORT gr_decodeTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/gr"
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

configure_package_config_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/gr_decodeConfig.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/gr_decodeConfig.cmake"
  INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/gr_decode"
)
write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/gr_decodeConfigVersion.cmake"
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion
)
install(FILES
  "${CMAKE_CURRENT_BINARY_DIR}/gr_decodeConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/gr_decodeConfigVersion.cmake"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/gr_zstd.cmake"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/gr_zmq.cmake"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/gr_decode"
)
install(EXPORT gr_decodeTargets
  NAMESPACE gr::
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/gr_decode"
)

if(GR_BUILD_TESTS)
  add_library(gr_synth_test STATIC tests/synth_nestdaq.cpp)
  target_include_directories(gr_synth_test PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  target_link_libraries(gr_synth_test PUBLIC gr_core)
  gr_apply_strict_flags(gr_synth_test)

  set(GR_UNIT_TESTS
    test_calib
    test_event_builder
    test_storage
    test_pipeline
    test_bld1
    test_xt_calib
  )
  if(GR_ROOT_ACTIVE)
    list(APPEND GR_UNIT_TESTS test_root_eval)
  endif()
  if(GR_ONLINE_ACTIVE)
    list(APPEND GR_UNIT_TESTS test_online)
  endif()

  foreach(test_name ${GR_UNIT_TESTS})
    add_executable(${test_name} tests/${test_name}.cpp)
    target_include_directories(${test_name} PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_link_libraries(${test_name} PRIVATE gr_core gr_synth_test ${GR_CLI_EXTRA_LIBS})
    target_compile_definitions(${test_name} PRIVATE
      ${GR_CLI_COMPILE_DEFS}
      GR_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    gr_apply_strict_flags(${test_name})
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()

  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_api_odr.cpp")
    set(_GR_API_ODR_SOURCES tests/test_api_odr.cpp)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/api_second_tu.cpp")
      list(APPEND _GR_API_ODR_SOURCES tests/api_second_tu.cpp)
    endif()
    add_executable(test_api_odr ${_GR_API_ODR_SOURCES})
    target_link_libraries(test_api_odr PRIVATE gr::header_only)
    target_compile_definitions(test_api_odr PRIVATE GR_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    gr_apply_strict_flags(test_api_odr)
    add_test(NAME test_api_odr COMMAND test_api_odr)
  endif()

  if(GR_BUILD_CLI AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cli.sh")
    find_program(BASH_EXECUTABLE bash)
    if(BASH_EXECUTABLE)
      add_test(
        NAME test_cli
        COMMAND "${BASH_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cli.sh"
                "$<TARGET_FILE:gr-decode>"
                "${CMAKE_CURRENT_SOURCE_DIR}"
      )
      if(GR_IS_TOP_LEVEL AND UNIX AND NOT IS_ABSOLUTE "${CMAKE_INSTALL_BINDIR}"
         AND NOT IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}" AND NOT IS_ABSOLUTE "${CMAKE_INSTALL_DATADIR}"
         AND NOT IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}" AND NOT IS_ABSOLUTE "${CMAKE_INSTALL_DOCDIR}")
        add_test(NAME test_install
          COMMAND "${BASH_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_install.sh"
                  "${CMAKE_COMMAND}" "${CMAKE_CURRENT_BINARY_DIR}" "$<CONFIG>"
                  "${CMAKE_INSTALL_BINDIR}" "${GR_DATA_FROM_PREFIX}" "${GR_LIB_FROM_PREFIX}")
      endif()
    endif()
  endif()

  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_real_data.cmake")
    add_test(
      NAME test_real_data
      COMMAND "${CMAKE_COMMAND}"
              "-DGR_CLI=$<IF:$<BOOL:${GR_BUILD_CLI}>,$<TARGET_FILE:gr-decode>,>"
              "-DGR_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
              "-DGR_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}"
              -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_real_data.cmake"
    )
    set_tests_properties(test_real_data PROPERTIES
      SKIP_RETURN_CODE 77
      SKIP_REGULAR_EXPRESSION "SKIPPED: GR_REAL_DATA_DIR"
    )
  endif()
endif()
