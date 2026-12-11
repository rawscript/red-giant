cmake_minimum_required(VERSION 3.20)
project(red-giant VERSION 1.0.0 LANGUAGES C)

set(PROJECT_DESCRIPTION "Red Giant Exposure-based Transport Protocol")

# Compilation settings
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Build options
set(RGTP_CRYPTO_BACKEND "libsodium" CACHE STRING "Cryptography backend (libsodium or openssl)")
set_property(CACHE RGTP_CRYPTO_BACKEND PROPERTY STRINGS libsodium openssl)

set(RGTP_MEMORY_PROFILE "desktop" CACHE STRING "Memory profile (desktop or embedded)")
set_property(CACHE RGTP_MEMORY_PROFILE PROPERTY STRINGS desktop embedded)

option(RGTP_BUILD_TESTS "Build test suite" ON)
option(RGTP_BUILD_EXAMPLES "Build example programs" ON)
option(RGTP_BUILD_BINDINGS "Build language bindings (Node.js, Python, Go)" OFF)
option(RGTP_ENABLE_FEC "Build Reed-Solomon primitives" OFF)
option(RGTP_ENABLE_SIMD "Enable SIMD optimizations" ON)
option(RGTP_NATIVE_ARCH "Optimize for the build host CPU" OFF)
option(RGTP_ENABLE_SATELLITE "Build satellite communications module" OFF)
option(RGTP_ENABLE_RAW_ETHERNET "Enable raw Ethernet AF_PACKET transport (Linux)" OFF)
option(RGTP_ENABLE_IOURING "Enable io_uring I/O backend (Linux 5.1+)" OFF)
option(RGTP_TRANSPORT_CCSDS "Build with CCSDS Space Packet transport" OFF)

if(RGTP_BUILD_BINDINGS)
    message(FATAL_ERROR "RGTP_BUILD_BINDINGS is unavailable: bindings are not integrated into this CMake build")
endif()

# Fuzz-specific flags (applied only to fuzz targets, not compiler checks)
set(RGTP_FUZZ_FLAGS "" CACHE STRING "Compiler flags for fuzz targets only")

# Compiler flags
if(MSVC)
    add_compile_options(/W4 /experimental:c11atomics)
else()
    set(CMAKE_C_FLAGS_DEBUG "-g -O0 -DDEBUG")
    set(CMAKE_C_FLAGS_RELEASE "-O3 -DNDEBUG")
    set(CMAKE_C_FLAGS_RELWITHDEBINFO "-g -O2 -DNDEBUG")
    add_compile_options(-Wall -Wextra -Wpedantic -Wformat=2 -Wstrict-prototypes)
endif()

# SIMD support
if(RGTP_ENABLE_SIMD AND RGTP_NATIVE_ARCH AND NOT MSVC)
    include(CheckCCompilerFlag)
    check_c_compiler_flag(-march=native COMPILER_SUPPORTS_MARCH_NATIVE)
    if(COMPILER_SUPPORTS_MARCH_NATIVE AND NOT APPLE AND NOT CMAKE_CROSSCOMPILING)
        add_compile_options(-march=native)
    endif()
endif()

# Feature definitions
if(RGTP_ENABLE_FEC)
    add_compile_definitions(RGTP_ENABLE_FEC=1)
endif()

if(RGTP_ENABLE_SIMD)
    add_compile_definitions(RGTP_ENABLE_SIMD=1)
endif()

if(RGTP_ENABLE_SATELLITE)
    add_compile_definitions(RGTP_ENABLE_SATELLITE=1)
endif()

if(RGTP_ENABLE_RAW_ETHERNET)
    if(WIN32 OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "RGTP raw Ethernet is supported only on Linux (AF_PACKET). Windows/Npcap support is not part of this build.")
    endif()
    # AF_PACKET's ifreq, IFNAMSIZ and SO_PRIORITY are GNU/Linux interfaces
    # hidden by _POSIX_C_SOURCE alone on glibc.
    add_compile_definitions(RGTP_ENABLE_RAW_ETHERNET=1 _DEFAULT_SOURCE=1)
endif()

if(RGTP_ENABLE_IOURING)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "RGTP_ENABLE_IOURING is supported only on Linux")
    endif()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBURING REQUIRED IMPORTED_TARGET liburing)
    add_compile_definitions(RGTP_ENABLE_IOURING=1)
endif()

if(RGTP_MEMORY_PROFILE STREQUAL "embedded")
    add_compile_definitions(RGTP_MEMORY_PROFILE_EMBEDDED=1)
endif()

# Crypto backend detection
if(RGTP_CRYPTO_BACKEND STREQUAL "libsodium")
    find_package(PkgConfig QUIET)
    if(PKG_CONFIG_FOUND)
        pkg_check_modules(SODIUM QUIET IMPORTED_TARGET libsodium)
    endif()
    if(SODIUM_FOUND)
        set(CRYPTO_LIBRARIES PkgConfig::SODIUM)
        set(CRYPTO_INCLUDE_DIRS ${SODIUM_INCLUDE_DIRS})
        set(CRYPTO_LIBRARY_DIRS ${SODIUM_LIBRARY_DIRS})
    else()
        find_package(unofficial-sodium CONFIG QUIET)
        if(unofficial-sodium_FOUND)
            set(CRYPTO_LIBRARIES unofficial-sodium::sodium)
            set(CRYPTO_INCLUDE_DIRS "")
        else()
            find_path(SODIUM_INCLUDE_DIRS sodium.h)
            find_library(SODIUM_LIBRARIES NAMES sodium libsodium)
            if(NOT SODIUM_INCLUDE_DIRS OR NOT SODIUM_LIBRARIES)
                message(FATAL_ERROR "libsodium not found. Install libsodium or pass -DRGTP_CRYPTO_BACKEND=openssl")
            endif()
            set(CRYPTO_LIBRARIES ${SODIUM_LIBRARIES})
            set(CRYPTO_INCLUDE_DIRS ${SODIUM_INCLUDE_DIRS})
        endif()
    endif()
    add_compile_definitions(RGTP_USE_LIBSODIUM=1 RGTP_CRYPTO_BACKEND_LIBSODIUM=1)
    message(STATUS "Using libsodium for cryptography")
elseif(RGTP_CRYPTO_BACKEND STREQUAL "openssl")
    find_package(OpenSSL REQUIRED)
    set(CRYPTO_LIBRARIES OpenSSL::Crypto)
    set(CRYPTO_INCLUDE_DIRS ${OPENSSL_INCLUDE_DIR})
    add_compile_definitions(RGTP_USE_OPENSSL=1 RGTP_CRYPTO_BACKEND_OPENSSL=1)
    message(STATUS "Using OpenSSL for cryptography")
else()
    message(FATAL_ERROR "Unknown crypto backend: ${RGTP_CRYPTO_BACKEND}")
endif()

# Source files - explicitly listed
set(RGTP_SOURCES
    src/core/rgtp_alloc.c
    src/core/rgtp_core.c
    src/core/rgtp_error.c
    src/core/rgtp_init.c
    src/crypto/rgtp_crypto.c
    src/crypto/rgtp_csprng.c
    src/crypto/rgtp_zeroize.c
    src/fec/rgtp_gf256.c
    src/fec/rgtp_rs_encode.c
    src/fec/rgtp_rs_decode.c
    src/fec/rgtp_rs_simd.c
    src/merkle/rgtp_merkle.c
    src/merkle/rgtp_merkle_hash.c
    src/io/rgtp_socket.c
    src/io/rgtp_adapter.c
    src/io/rgtp_sendmmsg.c
    src/io/rgtp_raweth.c
    src/io/rgtp_iocp.c
    src/io/rgtp_iouring.c
    src/observability/rgtp_log.c
    src/observability/rgtp_metrics.c
    src/observability/rgtp_otel.c
    src/transport/rgtp_surface.c
    src/transport/rgtp_exposer.c
    src/transport/rgtp_puller.c
    src/transport/rgtp_flow.c
    src/transport/rgtp_replay.c
    src/transport/rgtp_ratelimit.c
    src/transport/rgtp_priority.c
    src/transport/rgtp_nat.c
    src/transport/rgtp_rendezvous.c
    src/transport/rgtp_streaming.c
    src/transport/rgtp_embedded.c
    src/wire/rgtp_packet.c
    src/wire/rgtp_parser.c
)

if(RGTP_ENABLE_SATELLITE)
    list(APPEND RGTP_SOURCES
        src/satellite/rgtp_satellite.c
        src/satellite/rgtp_satellite_api.c
        src/io/ccsds_aos.c
        src/io/ccsds_cfdp.c
        src/io/ccsds_tm_tc.c
    )
endif()

if(RGTP_TRANSPORT_CCSDS)
    list(APPEND RGTP_SOURCES src/io/transport_ccsds.c)
    add_compile_definitions(RGTP_HAVE_CCSDS=1)
endif()

# Library targets
add_library(rgtp_shared SHARED ${RGTP_SOURCES})
add_library(rgtp_static STATIC ${RGTP_SOURCES})
add_library(rgtp::rgtp ALIAS rgtp_static)

set_target_properties(rgtp_shared PROPERTIES
    OUTPUT_NAME rgtp
    VERSION ${PROJECT_VERSION}
    SOVERSION 1
    WINDOWS_EXPORT_ALL_SYMBOLS ON
)
set_target_properties(rgtp_static PROPERTIES OUTPUT_NAME rgtp_static)

foreach(tgt rgtp_shared rgtp_static)
    target_include_directories(${tgt}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CRYPTO_INCLUDE_DIRS}
    )
    if(DEFINED CRYPTO_LIBRARY_DIRS)
        target_link_directories(${tgt} PRIVATE ${CRYPTO_LIBRARY_DIRS})
    endif()
    target_link_libraries(${tgt} PRIVATE ${CRYPTO_LIBRARIES})
    if(RGTP_ENABLE_IOURING)
        target_link_libraries(${tgt} PRIVATE PkgConfig::LIBURING)
    endif()
    if(WIN32)
        target_link_libraries(${tgt} PRIVATE ws2_32 iphlpapi)
    else()
        target_compile_definitions(${tgt} PRIVATE _POSIX_C_SOURCE=200809L)
        target_link_libraries(${tgt} PRIVATE m pthread)
    endif()
endforeach()

# Tests
if(RGTP_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# Examples
if(RGTP_BUILD_EXAMPLES)
    file(GLOB EXAMPLE_SOURCES "examples/c/*.c")
    foreach(example_file ${EXAMPLE_SOURCES})
        get_filename_component(example_name ${example_file} NAME_WE)
        add_executable(${example_name} ${example_file})
        target_include_directories(${example_name}
            PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
            PRIVATE ${CRYPTO_INCLUDE_DIRS}
        )
        target_link_libraries(${example_name} PRIVATE rgtp_static ${CRYPTO_LIBRARIES})
        if(WIN32)
            target_link_libraries(${example_name} PRIVATE ws2_32 iphlpapi)
        else()
            target_link_libraries(${example_name} PRIVATE m pthread)
        endif()
    endforeach()
endif()

# Static analysis target
add_custom_target(analyze
    # Ubuntu 22.04 ships cppcheck 2.7, whose newest accepted C dialect is C11.
    # The project uses no post-C11 language features.
    COMMAND cppcheck --enable=all --std=c11 ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/include
    COMMENT "Running static analysis tools..."
)

# Installation
include(GNUInstallDirs)
install(TARGETS rgtp_shared rgtp_static
    EXPORT rgtpTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h"
)
install(EXPORT rgtpTargets
    FILE rgtp-config.cmake
    NAMESPACE rgtp::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/rgtp
)

# Print configuration summary
message(STATUS "")
message(STATUS "=== RGTP Build Configuration ===")
message(STATUS "  Version:           ${PROJECT_VERSION}")
message(STATUS "  Build Type:        ${CMAKE_BUILD_TYPE}")
message(STATUS "  Compiler:          ${CMAKE_C_COMPILER}")
message(STATUS "  Crypto Backend:    ${RGTP_CRYPTO_BACKEND}")
message(STATUS "  Memory Profile:    ${RGTP_MEMORY_PROFILE}")
message(STATUS "  Enable FEC:        ${RGTP_ENABLE_FEC}")
message(STATUS "  Enable SIMD:       ${RGTP_ENABLE_SIMD}")
message(STATUS "  Enable Satellite:  ${RGTP_ENABLE_SATELLITE}")
message(STATUS "  CCSDS Transport:   ${RGTP_TRANSPORT_CCSDS}")
message(STATUS "  Build Tests:       ${RGTP_BUILD_TESTS}")
message(STATUS "  Build Examples:    ${RGTP_BUILD_EXAMPLES}")
message(STATUS "===================================")
message(STATUS "")
