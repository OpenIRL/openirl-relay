cmake_minimum_required(VERSION 3.20)

if(NOT DEFINED RELAY_VERSION)
  set(RELAY_VERSION "2.1.0")
endif()

project(openirl-relay LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(RELAY_WERROR "Treat warnings as errors (CI)" OFF)
option(RELAY_BUILD_TESTS "Build the test suite" ON)

# Applied to this project's targets only; third-party code keeps its own
# warning policy, so a newer compiler can't fail the build inside a dependency.
set(RELAY_WARNINGS -Wall -Wextra)
if(RELAY_WERROR)
  list(APPEND RELAY_WARNINGS -Werror)
endif()

set(RELAY_SANITIZE "" CACHE STRING
    "Sanitizers for every target, e.g. \"address;undefined\" or \"thread\"")
if(RELAY_SANITIZE)
  list(JOIN RELAY_SANITIZE "," _relay_sanitizers)
  add_compile_options(-fsanitize=${_relay_sanitizers} -fno-omit-frame-pointer
                      -fno-sanitize-recover=all)
  add_link_options(-fsanitize=${_relay_sanitizers})
endif()

option(RELAY_COVERAGE "Instrument for line coverage (gcov/llvm-cov)" OFF)
if(RELAY_COVERAGE)
  add_compile_options(--coverage -O0 -fprofile-update=atomic)
  add_link_options(--coverage)
endif()

# memfd_create & friends: declared behind _GNU_SOURCE on musl (Alpine);
# harmless on glibc.
add_compile_definitions(_GNU_SOURCE)

# ---------------------------------------------------------------------------
# Third-party dependencies
# ---------------------------------------------------------------------------
include(FetchContent)

FetchContent_Declare(spdlog
  URL https://github.com/gabime/spdlog/archive/refs/tags/v1.17.0.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_Declare(nlohmann_json
  URL https://github.com/nlohmann/json/archive/refs/tags/v3.11.3.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_Declare(tomlplusplus
  URL https://github.com/marzer/tomlplusplus/archive/refs/tags/v3.4.0.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_Declare(httplib
  URL https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.18.3.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)

FetchContent_MakeAvailable(spdlog nlohmann_json tomlplusplus httplib)

find_package(OpenSSL REQUIRED)          # TLS for the activation client (cpp-httplib)
find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)

find_package(PkgConfig REQUIRED)
pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium)

# The patched libsrt fork (SRT + in-libsrt SRTLA demux). Installed by the Docker
# builder stage; point CMAKE_PREFIX_PATH / PKG_CONFIG_PATH at its prefix.
pkg_check_modules(SRT REQUIRED IMPORTED_TARGET srt)

# ---------------------------------------------------------------------------
# Generated build info (product name, version, vendor public key)
# ---------------------------------------------------------------------------
# Vendor trust root baked into build_info.hpp: ';'-separated kid:hex entries
# (32-byte Ed25519 pubkeys). The committed default is the production key;
# RELAY_VENDOR_PUBKEYS overrides it, RELAY_OFFICIAL forbids the override.
set(RELAY_OFFICIAL_VENDOR_PUBKEYS
    "v1:8357a5d709924907d34767abee7066058d3d3b06450794666d4e27d259aaa0b7;v1-act:4af74ccbd6ad9e8b8d5c6955e382b725e904609a05b624ee797da4247d039513"
    CACHE INTERNAL "Committed vendor Ed25519 public keys")
set(RELAY_VENDOR_PUBKEYS "" CACHE STRING "Override the vendor trust root (dev/test)")
option(RELAY_OFFICIAL "Bake the committed vendor key; forbid overrides" OFF)

if(RELAY_VENDOR_PUBKEYS STREQUAL "")
  set(_relay_pubkeys "${RELAY_OFFICIAL_VENDOR_PUBKEYS}")
  set(RELAY_OFFICIAL_BUILD "true")
else()
  if(RELAY_OFFICIAL)
    message(FATAL_ERROR
      "RELAY_OFFICIAL=ON but RELAY_VENDOR_PUBKEYS overrides the vendor trust "
      "root. An official build must bake the committed key — refusing to build.")
  endif()
  set(_relay_pubkeys "${RELAY_VENDOR_PUBKEYS}")
  set(RELAY_OFFICIAL_BUILD "false")
  message(WARNING
    "\n=====================================================================\n"
    " NON-OFFICIAL BUILD — overriding the vendor trust root with:\n"
    "   ${RELAY_VENDOR_PUBKEYS}\n"
    " This relay trusts plugins/leases signed by THAT key. Dev/test only —\n"
    " do not distribute this build.\n"
    "=====================================================================")
endif()

function(_relay_hex_to_cxx_bytes hex out_var)
  string(TOLOWER "${hex}" hex)
  string(REGEX MATCH "^[0-9a-f]*$" _ok "${hex}")
  string(LENGTH "${hex}" _len)
  if(NOT _len EQUAL 64 OR NOT _ok STREQUAL hex)
    message(FATAL_ERROR "RELAY_VENDOR_PUBKEYS: each key must be 64 hex chars "
                        "(32 bytes); got '${hex}' (length ${_len}).")
  endif()
  set(_bytes "")
  foreach(_i RANGE 0 62 2)
    string(SUBSTRING "${hex}" ${_i} 2 _b)
    list(APPEND _bytes "0x${_b}")
  endforeach()
  string(JOIN ", " _joined ${_bytes})
  set(${out_var} "${_joined}" PARENT_SCOPE)
endfunction()

set(RELAY_VENDOR_KEYS_INIT "")
set(RELAY_VENDOR_KEY_COUNT 0)
foreach(_entry IN LISTS _relay_pubkeys)
  string(FIND "${_entry}" ":" _colon)
  if(_colon EQUAL -1)
    message(FATAL_ERROR "RELAY_VENDOR_PUBKEYS entry must be kid:hex, got '${_entry}'.")
  endif()
  string(SUBSTRING "${_entry}" 0 ${_colon} _kid)
  math(EXPR _hexstart "${_colon} + 1")
  string(SUBSTRING "${_entry}" ${_hexstart} -1 _hex)
  _relay_hex_to_cxx_bytes("${_hex}" _bytes)
  string(APPEND RELAY_VENDOR_KEYS_INIT "    {\"${_kid}\",\n     {${_bytes}}},\n")
  math(EXPR RELAY_VENDOR_KEY_COUNT "${RELAY_VENDOR_KEY_COUNT} + 1")
endforeach()

# Vendor activation endpoint baked into build_info.hpp: one
# vendor-hosted endpoint for every relay, so it is NOT carried per-credential.
# RELAY_ACTIVATION_URL overrides the committed default for dev/test; an
# official build forbids the override (same discipline as the trust root).
set(RELAY_OFFICIAL_ACTIVATION_URL "https://activation.openirl.net/v1/lease"
    CACHE INTERNAL "Committed vendor activation endpoint")
set(RELAY_ACTIVATION_URL "" CACHE STRING "Override the activation endpoint (dev/test)")
if(RELAY_ACTIVATION_URL STREQUAL "")
  set(RELAY_ACTIVATION_URL "${RELAY_OFFICIAL_ACTIVATION_URL}")
elseif(RELAY_OFFICIAL)
  message(FATAL_ERROR
    "RELAY_OFFICIAL=ON but RELAY_ACTIVATION_URL overrides the activation "
    "endpoint — an official build must bake the committed endpoint.")
else()
  message(WARNING
    "\n=====================================================================\n"
    " NON-OFFICIAL BUILD — activation endpoint overridden with:\n"
    "   ${RELAY_ACTIVATION_URL}\n"
    " Dev/test only — do not distribute this build.\n"
    "=====================================================================")
endif()

configure_file(src/build_info.hpp.in ${CMAKE_BINARY_DIR}/generated/build_info.hpp @ONLY)

# ---------------------------------------------------------------------------
# relay_plugin_abi — the only artifact plugin repos depend on
# ---------------------------------------------------------------------------
add_library(relay_plugin_abi INTERFACE)
target_include_directories(relay_plugin_abi INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/plugin>)

# ---------------------------------------------------------------------------
# relay_core — the engine as a library (tests link it)
# ---------------------------------------------------------------------------
add_library(relay_core STATIC
  src/util/log.cpp
  src/config/config.cpp
  src/media/mpegts.cpp
  src/media/ring_buffer.cpp
  src/core/streamid.cpp
  src/core/stats.cpp
  src/core/stream.cpp
  src/core/stream_registry.cpp
  src/ids/sqlite_storage.cpp
  src/ids/id_registry.cpp
  src/ids/api_key_store.cpp
  src/license/verifier.cpp
  src/license/license_context.cpp
  src/license/activation.cpp
  src/plugin/plugin_host.cpp
  src/plugin/host_api.cpp
  src/plugin/settings_store.cpp
  src/protocols/srt/srt_common.cpp
  src/protocols/srt/srt_ingest.cpp
  src/protocols/srt/srt_trace.cpp
  src/protocols/srt/srt_egress.cpp
  src/protocols/srtla/srtla_ingest.cpp
  src/api/http_server.cpp
  src/api/admin_controller.cpp
  src/api/plugin_routes.cpp
  src/api/stats_controller.cpp
  src/engine/engine.cpp
)
target_compile_options(relay_core PRIVATE ${RELAY_WARNINGS})
target_include_directories(relay_core PUBLIC src ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(relay_core PUBLIC
  relay_plugin_abi
  spdlog::spdlog
  nlohmann_json::nlohmann_json
  tomlplusplus::tomlplusplus
  httplib::httplib
  OpenSSL::SSL OpenSSL::Crypto
  SQLite::SQLite3
  PkgConfig::SODIUM
  PkgConfig::SRT
  Threads::Threads
  ${CMAKE_DL_LIBS}
)
target_compile_definitions(relay_core PUBLIC CPPHTTPLIB_OPENSSL_SUPPORT)

# ---------------------------------------------------------------------------
# relay — the server binary
# ---------------------------------------------------------------------------
add_executable(relay src/main.cpp)
target_compile_options(relay PRIVATE ${RELAY_WARNINGS})
target_link_libraries(relay PRIVATE relay_core)

install(TARGETS relay RUNTIME DESTINATION bin)

# ---------------------------------------------------------------------------
# tests
# ---------------------------------------------------------------------------
if(RELAY_BUILD_TESTS)
  enable_testing()
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(googletest)
  add_subdirectory(tests)
endif()
