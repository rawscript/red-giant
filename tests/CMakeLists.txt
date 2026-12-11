# CTest configuration for RGTP

set(RGTP_TEST_INCLUDE_DIRS
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
)

function(rgtp_add_test_exec name src)
    add_executable(${name} ${src})
    target_include_directories(${name} PRIVATE ${RGTP_TEST_INCLUDE_DIRS} ${CRYPTO_INCLUDE_DIRS})
    target_link_libraries(${name} PRIVATE rgtp_static ${CRYPTO_LIBRARIES})
    if(WIN32)
        target_link_libraries(${name} PRIVATE ws2_32 iphlpapi)
    else()
        target_compile_definitions(${name} PRIVATE _POSIX_C_SOURCE=200809L)
        target_link_libraries(${name} PRIVATE m pthread)
    endif()
    add_test(NAME ${name} COMMAND ${name})
endfunction()

# Unit tests
rgtp_add_test_exec(test_crypto     unit/test_crypto.c)
rgtp_add_test_exec(test_fec        unit/test_fec.c)
rgtp_add_test_exec(test_flow       unit/test_flow.c)
rgtp_add_test_exec(test_merkle     unit/test_merkle.c)
rgtp_add_test_exec(test_replay     unit/test_replay.c)
rgtp_add_test_exec(test_surface    unit/test_surface.c)
rgtp_add_test_exec(test_wire       unit/test_wire.c)
rgtp_add_test_exec(test_adapters   unit/test_adapters.c)
rgtp_add_test_exec(test_puller_fec_recovery unit/test_puller_fec_recovery.c)

if(RGTP_ENABLE_RAW_ETHERNET AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    rgtp_add_test_exec(test_raweth unit/test_raweth.c)
endif()

# Integration & regression tests
rgtp_add_test_exec(test_transfer    integration/test_transfer.c)
rgtp_add_test_exec(test_regressions regression/test_regressions.c)

if(RGTP_ENABLE_SATELLITE)
    rgtp_add_test_exec(test_satellite test_satellite.c)
endif()

# Property-based tests
rgtp_add_test_exec(prop_crypto    property/prop_crypto.c)
rgtp_add_test_exec(prop_fec       property/prop_fec.c)
rgtp_add_test_exec(prop_flow      property/prop_flow.c)
rgtp_add_test_exec(prop_merkle    property/prop_merkle.c)
rgtp_add_test_exec(prop_replay    property/prop_replay.c)
rgtp_add_test_exec(prop_streaming property/prop_streaming.c)
rgtp_add_test_exec(prop_wire      property/prop_wire.c)

# Benchmark executable (not registered as a unit test)
add_executable(bench_main bench/bench_main.c)
target_include_directories(bench_main PRIVATE ${RGTP_TEST_INCLUDE_DIRS} ${CRYPTO_INCLUDE_DIRS})
target_link_libraries(bench_main PRIVATE rgtp_static ${CRYPTO_LIBRARIES})
if(WIN32)
    target_link_libraries(bench_main PRIVATE ws2_32 iphlpapi)
else()
    target_compile_definitions(bench_main PRIVATE _POSIX_C_SOURCE=200809L)
    target_link_libraries(bench_main PRIVATE m pthread)
endif()

option(RGTP_BUILD_FUZZ "Build libFuzzer targets" OFF)

if(RGTP_BUILD_FUZZ)
    if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "RGTP_BUILD_FUZZ requires a Clang compiler")
    endif()

    function(rgtp_add_fuzz_target name src)
        add_executable(${name} ${src})
        target_include_directories(${name} PRIVATE ${RGTP_TEST_INCLUDE_DIRS} ${CRYPTO_INCLUDE_DIRS})
        target_link_libraries(${name} PRIVATE rgtp_static ${CRYPTO_LIBRARIES})
        target_compile_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
        target_link_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined)
        if(NOT WIN32)
            target_link_libraries(${name} PRIVATE m pthread)
        endif()
    endfunction()

    rgtp_add_fuzz_target(fuzz_parser fuzz/fuzz_parser.c)
    rgtp_add_fuzz_target(fuzz_merkle_verifier fuzz/fuzz_merkle_verifier.c)
    rgtp_add_fuzz_target(fuzz_fec_decoder fuzz/fuzz_fec_decoder.c)
    rgtp_add_fuzz_target(fuzz_pull_handler fuzz/fuzz_pull_handler.c)
endif()
