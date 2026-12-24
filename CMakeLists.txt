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
  src/memory_zone_store.cc
  src/zone_service.cc
  src/topology.cc
  src/mission.cc
  src/mission_store.cc
  src/synthetic.cc
)
target_include_directories(zonegraph_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(zonegraph_core PUBLIC Threads::Threads zonegraph_flags)
target_compile_features(zonegraph_core PUBLIC cxx_std_17)

# ---------------------------------------------------------------------------
# SQLite persistence backend
# ---------------------------------------------------------------------------
set(ZONEGRAPH_STORE_LIBS zonegraph_core)
find_package(SQLite3 QUIET)
if(SQLite3_FOUND)
  # CMake >= 4 renamed the imported target; stay compatible with 3.16 too.
  if(TARGET SQLite3::SQLite3)
    set(ZONEGRAPH_SQLITE_TARGET SQLite3::SQLite3)
  else()
    set(ZONEGRAPH_SQLITE_TARGET SQLite::SQLite3)
  endif()
  add_library(zonegraph_sqlite STATIC
    src/sqlite_zone_store.cc
    src/sqlite_mission_store.cc)
  target_link_libraries(zonegraph_sqlite PUBLIC
    zonegraph_core ${ZONEGRAPH_SQLITE_TARGET})
  list(APPEND ZONEGRAPH_STORE_LIBS zonegraph_sqlite)
  set(ZONEGRAPH_STORE_LIBS zonegraph_sqlite)
  message(STATUS "SQLite3 backend enabled (${SQLite3_VERSION})")
else()
  message(STATUS "SQLite3 backend disabled (find_package(SQLite3) failed)")
endif()

# ---------------------------------------------------------------------------
# Optional PostgreSQL/PostGIS backend (compiled only when libpq is present)
# ---------------------------------------------------------------------------
set(ZONEGRAPH_HAVE_POSTGRES OFF)
if(ZONEGRAPH_ENABLE_POSTGRES)
  find_package(PostgreSQL QUIET)
  if(PostgreSQL_FOUND)
    add_library(zonegraph_postgres STATIC src/postgres_zone_store.cc)
    target_link_libraries(zonegraph_postgres PUBLIC
      zonegraph_core PostgreSQL::PostgreSQL)
    set(ZONEGRAPH_HAVE_POSTGRES ON)
    message(STATUS "PostgreSQL/PostGIS backend enabled "
                   "(${PostgreSQL_VERSION_STRING})")
  else()
    message(STATUS "PostgreSQL backend disabled (libpq not found)")
  endif()
endif()

# ---------------------------------------------------------------------------
# gRPC / protobuf API layer
# ---------------------------------------------------------------------------
set(ZONEGRAPH_PROTO_LIB "")
if(ZONEGRAPH_ENABLE_GRPC)
  # Homebrew ships OpenSSL keg-only; gRPC's CMake config requires the
  # OpenSSL::SSL target to already exist.
  find_program(ZONEGRAPH_BREW brew)
  if(ZONEGRAPH_BREW)
    execute_process(COMMAND "${ZONEGRAPH_BREW}" --prefix openssl@3
                    OUTPUT_VARIABLE ZONEGRAPH_OPENSSL_PREFIX
                    OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET)
    if(ZONEGRAPH_OPENSSL_PREFIX AND EXISTS "${ZONEGRAPH_OPENSSL_PREFIX}")
      set(OPENSSL_ROOT_DIR "${ZONEGRAPH_OPENSSL_PREFIX}")
      list(APPEND CMAKE_PREFIX_PATH "${ZONEGRAPH_OPENSSL_PREFIX}")
      message(STATUS "Using OpenSSL from ${ZONEGRAPH_OPENSSL_PREFIX}")
    endif()
  endif()
  find_package(OpenSSL QUIET)
  find_package(ZLIB QUIET)
  find_package(absl CONFIG QUIET)
  find_package(Protobuf CONFIG QUIET)
  find_package(gRPC CONFIG QUIET)
  if(Protobuf_FOUND AND gRPC_FOUND)
    set(ZONEGRAPH_PROTO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/proto")
    set(ZONEGRAPH_PROTO_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
    file(MAKE_DIRECTORY "${ZONEGRAPH_PROTO_GEN_DIR}")
    set(ZONEGRAPH_PROTO_INPUTS zonegraph.proto)
    set(ZONEGRAPH_PROTO_SOURCES "")
    foreach(proto_file IN LISTS ZONEGRAPH_PROTO_INPUTS)
      get_filename_component(proto_name "${proto_file}" NAME_WE)
      add_custom_command(
        OUTPUT
          "${ZONEGRAPH_PROTO_GEN_DIR}/${proto_name}.pb.cc"
          "${ZONEGRAPH_PROTO_GEN_DIR}/${proto_name}.pb.h"
          "${ZONEGRAPH_PROTO_GEN_DIR}/${proto_name}.grpc.pb.cc"
          "${ZONEGRAPH_PROTO_GEN_DIR}/${proto_name}.grpc.pb.h"
        COMMAND protobuf::protoc
        ARGS --proto_path=${ZONEGRAPH_PROTO_ROOT}
             --cpp_out=${ZONEGRAPH_PROTO_GEN_DIR}
             --grpc_out=${ZONEGRAPH_PROTO_GEN_DIR}
             --plugin=protoc-gen-grpc=$<TARGET_FILE:gRPC::grpc_cpp_plugin>
             ${proto_file}
        DEPENDS "${ZONEGRAPH_PROTO_ROOT}/${proto_file}"
                protobuf::protoc gRPC::grpc_cpp_plugin
        COMMENT "Generating gRPC/protobuf bindings for ${proto_file}"
        VERBATIM)
      list(APPEND ZONEGRAPH_PROTO_SOURCES
        "${ZONEGRAPH_PROTO_GEN_DIR}/${proto_name}.pb.cc"
        "${ZONEGRAPH_PROTO_GEN_DIR}/${proto_name}.grpc.pb.cc")
    endforeach()

    add_library(zonegraph_proto STATIC ${ZONEGRAPH_PROTO_SOURCES})
    target_link_libraries(zonegraph_proto PUBLIC
      protobuf::libprotobuf gRPC::grpc++)
    target_include_directories(zonegraph_proto SYSTEM PUBLIC
      "${ZONEGRAPH_PROTO_GEN_DIR}")
    set(ZONEGRAPH_PROTO_LIB zonegraph_proto)
    message(STATUS "gRPC API layer enabled "
                   "(gRPC ${gRPC_VERSION}, protobuf ${Protobuf_VERSION})")
  else()
    message(STATUS "gRPC API layer disabled "
                   "(Protobuf_FOUND=${Protobuf_FOUND} gRPC_FOUND=${gRPC_FOUND})")
  endif()
endif()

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

  # zonegraph_add_test(<name> LIBS <...> LABELS <...> DEFS <...>)
  function(zonegraph_add_test name)
    cmake_parse_arguments(ZT "" "" "LIBS;LABELS;DEFS" ${ARGN})
    if(NOT ZT_LIBS)
      set(ZT_LIBS zonegraph_core)
    endif()
    if(NOT ZT_LABELS)
      set(ZT_LABELS unit)
    endif()
    add_executable(${name} tests/${name}.cc)
    target_link_libraries(${name} PRIVATE ${ZT_LIBS} GTest::gtest_main)
    if(ZT_DEFS)
      target_compile_definitions(${name} PRIVATE ${ZT_DEFS})
    endif()
    gtest_discover_tests(${name}
      PROPERTIES LABELS "${ZT_LABELS}"
      DISCOVERY_MODE PRE_TEST)
  endfunction()

  zonegraph_add_test(geo_test)
  zonegraph_add_test(zone_test)
  zonegraph_add_test(topology_test)
  zonegraph_add_test(mission_test)
  zonegraph_add_test(soak_test LABELS soak)
  zonegraph_add_test(path_benchmark
    LABELS bench
    DEFS ZONEGRAPH_ROUTING_DIR="${CMAKE_CURRENT_SOURCE_DIR}/results/routing")
  if(SQLite3_FOUND)
    set(ZONEGRAPH_STORE_TEST_LIBS zonegraph_sqlite)
    set(ZONEGRAPH_STORE_TEST_DEFS "")
    if(ZONEGRAPH_HAVE_POSTGRES)
      list(APPEND ZONEGRAPH_STORE_TEST_LIBS zonegraph_postgres)
      set(ZONEGRAPH_STORE_TEST_DEFS ZONEGRAPH_HAVE_POSTGRES)
    endif()
    foreach(name zone_store_test zone_service_test)
      zonegraph_add_test(${name}
        LIBS ${ZONEGRAPH_STORE_TEST_LIBS}
        DEFS ${ZONEGRAPH_STORE_TEST_DEFS})
    endforeach()
    zonegraph_add_test(mission_store_test LIBS zonegraph_sqlite)
  endif()
  if(ZONEGRAPH_HAVE_POSTGRES)
    zonegraph_add_test(postgres_store_test
      LIBS zonegraph_postgres zonegraph_sqlite
      DEFS ZONEGRAPH_HAVE_POSTGRES)
  endif()
endif()

# ---------------------------------------------------------------------------
# gRPC service library, server binary and tools
# ---------------------------------------------------------------------------
if(ZONEGRAPH_PROTO_LIB)
  add_library(zonegraph_grpc STATIC src/grpc_service.cc)
  target_link_libraries(zonegraph_grpc PUBLIC
    ${ZONEGRAPH_STORE_LIBS} ${ZONEGRAPH_PROTO_LIB})

  add_executable(zonegraph_server src/server_main.cc)
  target_link_libraries(zonegraph_server PRIVATE zonegraph_grpc)
  if(ZONEGRAPH_HAVE_POSTGRES)
    target_link_libraries(zonegraph_server PRIVATE zonegraph_postgres)
    target_compile_definitions(zonegraph_server PRIVATE ZONEGRAPH_HAVE_POSTGRES)
  endif()

  if(ZONEGRAPH_BUILD_TESTS)
    set(ZONEGRAPH_API_TEST_LIBS zonegraph_grpc zonegraph_sqlite)
    if(ZONEGRAPH_HAVE_POSTGRES)
      list(APPEND ZONEGRAPH_API_TEST_LIBS zonegraph_postgres)
    endif()
    zonegraph_add_test(api_test
      LIBS ${ZONEGRAPH_API_TEST_LIBS}
      DEFS ${ZONEGRAPH_STORE_TEST_DEFS})
  endif()

  add_executable(zonegraph_cli tools/zonegraph_cli.cc)
  target_link_libraries(zonegraph_cli PRIVATE ${ZONEGRAPH_PROTO_LIB})

  add_executable(city tools/city.cc)
  target_link_libraries(city PRIVATE zonegraph_core ${ZONEGRAPH_PROTO_LIB})
else()
  message(STATUS "zonegraph_server and zonegraph_cli are disabled "
                 "(gRPC/Protobuf unavailable)")
endif()

if(SQLite3_FOUND)
  add_executable(gen_zones tools/gen_zones.cc)
  target_link_libraries(gen_zones PRIVATE zonegraph_sqlite)

  add_executable(bench_stores tools/bench_stores.cc)
  target_link_libraries(bench_stores PRIVATE zonegraph_sqlite)
  if(ZONEGRAPH_HAVE_POSTGRES)
    target_link_libraries(bench_stores PRIVATE zonegraph_postgres)
    target_compile_definitions(bench_stores PRIVATE ZONEGRAPH_HAVE_POSTGRES)
  endif()
endif()


# ---------------------------------------------------------------------------
# Optional SQLite backend probe (kept last so the log reads top-down)
# ---------------------------------------------------------------------------
if(NOT SQLite3_FOUND)
  message(STATUS "SQLite3 not found via find_package")
endif()

message(STATUS "ZoneGraph configuration: build_type=${CMAKE_BUILD_TYPE} "
               "tests=${ZONEGRAPH_BUILD_TESTS}")
