cmake_minimum_required(VERSION 3.16)
project(ZoneGraph VERSION 0.1.0 LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Global settings
# ---------------------------------------------------------------------------
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(ZONEGRAPH_BUILD_TESTS "Build the test suite" ON)
option(ZONEGRAPH_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
option(ZONEGRAPH_ENABLE_ASAN "Build with AddressSanitizer + UBSan" OFF)
option(ZONEGRAPH_ENABLE_TSAN "Build with ThreadSanitizer" OFF)
option(ZONEGRAPH_ENABLE_GRPC "Build the gRPC API layer if gRPC is available" ON)
option(ZONEGRAPH_ENABLE_POSTGRES
       "Compile the optional PostgreSQL/PostGIS store when libpq is present" ON)

# ---------------------------------------------------------------------------
# Warning / sanitizer interface target
# ---------------------------------------------------------------------------
add_library(zonegraph_flags INTERFACE)
target_compile_options(zonegraph_flags INTERFACE
  -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Wold-style-cast
  -Wcast-align -Wunused -Woverloaded-virtual -Wnull-dereference
  -Wdouble-promotion -Wformat=2)
if(ZONEGRAPH_WARNINGS_AS_ERRORS)
  target_compile_options(zonegraph_flags INTERFACE -Werror)
endif()
target_compile_options(zonegraph_flags INTERFACE
  $<$<CONFIG:Debug>:-fno-omit-frame-pointer>)

if(ZONEGRAPH_ENABLE_ASAN)
  target_compile_options(zonegraph_flags INTERFACE
    -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(zonegraph_flags INTERFACE -fsanitize=address,undefined)
endif()
if(ZONEGRAPH_ENABLE_TSAN)
  target_compile_options(zonegraph_flags INTERFACE
    -fsanitize=thread -fno-omit-frame-pointer)
  target_link_options(zonegraph_flags INTERFACE -fsanitize=thread)
endif()

find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# Core static library (dependency free: no gRPC, no SQLite in the public API)
# ---------------------------------------------------------------------------
add_library(zonegraph_core STATIC
  src/status.cc
  src/geo.cc
  src/zone.cc
)
target_include_directories(zonegraph_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(zonegraph_core PUBLIC Threads::Threads zonegraph_flags)
target_compile_features(zonegraph_core PUBLIC cxx_std_17)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(ZONEGRAPH_BUILD_TESTS)
  include(FetchContent)
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  set(BUILD_GMOCK ON CACHE BOOL "" FORCE)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/releases/download/v1.15.2/googletest-1.15.2.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  include(GoogleTest)

  function(zonegraph_add_test name)
    add_executable(${name} tests/${name}.cc)
    target_link_libraries(${name} PRIVATE zonegraph_core GTest::gtest_main)
    gtest_discover_tests(${name} PROPERTIES LABELS "unit")
  endfunction()

  zonegraph_add_test(geo_test)
  zonegraph_add_test(zone_test)
endif()

# ---------------------------------------------------------------------------
# Optional SQLite backend
# ---------------------------------------------------------------------------
find_package(SQLite3 QUIET)
if(SQLite3_FOUND)
  message(STATUS "SQLite3 found: ${SQLite3_VERSION}")
else()
  message(STATUS "SQLite3 not found via find_package")
endif()

message(STATUS "ZoneGraph configuration: build_type=${CMAKE_BUILD_TYPE} "
               "tests=${ZONEGRAPH_BUILD_TESTS}")
