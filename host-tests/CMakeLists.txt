# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# Host build of common with its golden-vector tests, and of the portable
# parts of the components in components with theirs.
#   cmake -S host-tests -B build/host && cmake --build build/host && ctest --test-dir build/host
cmake_minimum_required(VERSION 3.16)
project(rdof_host_tests C)

add_subdirectory(../common common)

add_executable(rdof_tests test_main.c test_txvr.c test_repeater.c test_split.c test_jitter.c test_guard.c test_benchtx.c test_core.c test_ipgw.c test_ipgw_modes.c fake_radio.c)
target_include_directories(rdof_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rdof_tests PRIVATE rdof_common)
set_target_properties(rdof_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_tests PRIVATE -Wall -Wno-unused-parameter)

option(RDOF_SANITIZE "Build with address and undefined behavior sanitizers" ON)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_common PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_compile_options(rdof_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_tests PRIVATE -fsanitize=address,undefined)
endif()

enable_testing()
add_test(NAME rdof_tests COMMAND rdof_tests)

# Last heard: the ring, and the golden tracker scenarios through it.
add_executable(rdof_lastheard_tests test_lastheard.c)
target_include_directories(rdof_lastheard_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rdof_lastheard_tests PRIVATE rdof_common)
set_target_properties(rdof_lastheard_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_lastheard_tests PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function -Wno-unused-variable)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_lastheard_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_lastheard_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_lastheard_tests COMMAND rdof_lastheard_tests)

# The parrot (rdof/parrot.h).
add_executable(rdof_parrot_tests test_parrot.c)
target_include_directories(rdof_parrot_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rdof_parrot_tests PRIVATE rdof_common)
set_target_properties(rdof_parrot_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_parrot_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_parrot_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_parrot_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_parrot_tests COMMAND rdof_parrot_tests)

# The BrandMeister login (rdof/hbpeer.h with a login), against a fake master in process.
add_executable(rdof_bm_tests test_bm.c)
target_link_libraries(rdof_bm_tests PRIVATE rdof_common)
set_target_properties(rdof_bm_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_bm_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_bm_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_bm_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_bm_tests COMMAND rdof_bm_tests)

# The web API's shared part (rdof/webapi.h), with fake platforms.
add_executable(rdof_webapi_tests test_webapi.c)
target_link_libraries(rdof_webapi_tests PRIVATE rdof_common)
set_target_properties(rdof_webapi_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_webapi_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_webapi_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_webapi_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_webapi_tests COMMAND rdof_webapi_tests)

# The bench's line protocol (rdof/benchline.h, rdof/benchnet.h), with a fake receiver.
add_executable(rdof_benchsig_tests test_benchsig.c)
target_link_libraries(rdof_benchsig_tests PRIVATE rdof_common rdof_sdr m)
set_target_properties(rdof_benchsig_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_benchsig_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_benchsig_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_benchsig_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME benchsig COMMAND rdof_benchsig_tests)

# The carrier envelope (rdof/benchenv.h): synthetic keyings with known edges, ramps and steps.
add_executable(rdof_benchenv_tests test_benchenv.c)
target_link_libraries(rdof_benchenv_tests PRIVATE rdof_common m)
set_target_properties(rdof_benchenv_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_benchenv_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_benchenv_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_benchenv_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME benchenv COMMAND rdof_benchenv_tests)

# A burst's PA ramp (rdof/benchramp.h): synthetic bursts with known overshoot, sag and late key-ups.
add_executable(rdof_benchramp_tests test_benchramp.c)
target_link_libraries(rdof_benchramp_tests PRIVATE rdof_common rdof_sdr m)
target_include_directories(rdof_benchramp_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(rdof_benchramp_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_benchramp_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_benchramp_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_benchramp_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME benchramp COMMAND rdof_benchramp_tests)

add_executable(rdof_benchline_tests test_benchline.c)
target_link_libraries(rdof_benchline_tests PRIVATE rdof_common)
set_target_properties(rdof_benchline_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_benchline_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_benchline_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_benchline_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_benchline_tests COMMAND rdof_benchline_tests)

# The analog FM generator and receiver (rdof/sdr/fmgen.h, rdof/sdr/fmrx.h), one through the other, and the signal
# modes (rdof/sigmode.h, rdof/sdr/modes.h).
add_executable(rdof_fm_tests test_fm.c)
target_link_libraries(rdof_fm_tests PRIVATE rdof_sdr m)
set_target_properties(rdof_fm_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_fm_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_fm_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_fm_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_fm_tests COMMAND rdof_fm_tests)

# Analog AM as a signal mode (sdr/src/mode_am.c, rdof/sdr/amrx.h): its transmitter through a channel into its
# receiver.
add_executable(rdof_am_tests test_am.c)
target_link_libraries(rdof_am_tests PRIVATE rdof_sdr m)
set_target_properties(rdof_am_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_am_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_am_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_am_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_am_tests COMMAND rdof_am_tests)

# 4-level FSK as raw dibits (sdr/src/mode_fsk4.c): each pulse shape's levels behind its receive filter.
add_executable(rdof_fsk4_tests test_fsk4.c)
target_link_libraries(rdof_fsk4_tests PRIVATE rdof_sdr m)
set_target_properties(rdof_fsk4_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_fsk4_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_fsk4_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_fsk4_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_fsk4_tests COMMAND rdof_fsk4_tests)

# The memory plan (rdof/memplan.h).
add_executable(rdof_memplan_tests test_memplan.c)
target_link_libraries(rdof_memplan_tests PRIVATE rdof_common)
set_target_properties(rdof_memplan_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_memplan_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_memplan_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_memplan_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_memplan_tests COMMAND rdof_memplan_tests)

# The firmware's power key and battery numbers (esp_idf/main/power_core.c).
add_executable(rdof_power_tests test_power.c ../esp_idf/main/power_core.c)
target_include_directories(rdof_power_tests PRIVATE ../esp_idf/main)
set_target_properties(rdof_power_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_power_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_power_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_power_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_power_tests COMMAND rdof_power_tests)

# Where a long key-up's seams fall on the LR2021 (esp_idf/main/tx_seam_core.c).
add_executable(rdof_txseam_tests test_txseam.c ../esp_idf/main/tx_seam_core.c)
target_include_directories(rdof_txseam_tests PRIVATE ../esp_idf/main)
set_target_properties(rdof_txseam_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_txseam_tests PRIVATE -Wall -Wno-unused-parameter)
if(NOT MSVC)
    target_link_libraries(rdof_txseam_tests PRIVATE m)
endif()
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_txseam_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_txseam_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_txseam_tests COMMAND rdof_txseam_tests)

# The shared components' own tests.
add_subdirectory(../components/tinysctp/test tinysctp)

# The same tests with every RDOF_FEATURE_* off: what's gated must build without it.
file(GLOB RDOF_COMMON_MIN_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/../common/src/*.c ${CMAKE_CURRENT_SOURCE_DIR}/../common/src/radiofoundry/*.c)
list(REMOVE_ITEM RDOF_COMMON_MIN_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/../common/src/mssim.c) # a bench tool on data blocks
add_library(rdof_common_min STATIC ${RDOF_COMMON_MIN_SRCS})
target_include_directories(rdof_common_min PUBLIC ../common/include)
target_compile_definitions(rdof_common_min PUBLIC RDOF_FEATURE_TX=0 RDOF_FEATURE_DATA_BLOCKS=0 RDOF_FEATURE_TRACKER=0 RDOF_FEATURE_REPEATER=0)
set_target_properties(rdof_common_min PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_common_min PRIVATE -Wall -Wno-unused-parameter)
add_executable(rdof_tests_min test_main.c test_txvr.c test_repeater.c test_split.c test_jitter.c test_guard.c test_benchtx.c test_core.c test_ipgw.c test_ipgw_modes.c fake_radio.c)
target_include_directories(rdof_tests_min PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rdof_tests_min PRIVATE rdof_common_min m)
target_compile_options(rdof_tests_min PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function)
add_test(NAME rdof_tests_min COMMAND rdof_tests_min)

# rdof_common is the Rust build by default (common/CMakeLists.txt), so every test above ran the Rust.
# The same core tests on the C those modules replace, while the C is kept.
get_target_property(RDOF_COMMON_IS_RUST rdof_common INTERFACE_COMPILE_DEFINITIONS)
if(RDOF_COMMON_IS_RUST MATCHES "RDOF_RUST=1")
    set(RDOF_COMMON_C_SRCS ${RDOF_COMMON_MIN_SRCS})
    add_library(rdof_common_c STATIC ${RDOF_COMMON_C_SRCS})
    target_include_directories(rdof_common_c PUBLIC ../common/include)
    set_target_properties(rdof_common_c PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_common_c PRIVATE -Wall -Wno-unused-parameter)
    add_executable(rdof_tests_c test_main.c test_txvr.c test_repeater.c test_split.c test_jitter.c test_guard.c test_benchtx.c test_core.c test_ipgw.c test_ipgw_modes.c fake_radio.c)
    target_include_directories(rdof_tests_c PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(rdof_tests_c PRIVATE rdof_common_c m)
    set_target_properties(rdof_tests_c PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_tests_c PRIVATE -Wall -Wno-unused-parameter)
    add_test(NAME rdof_tests_c COMMAND rdof_tests_c)

    # Noise on a bench transmit job (rust's signoise.rs, rdof/signoise.h; Rust only): the fields, the attenuation,
    # what the SDR modem sends (C/N, band, offset, the noise mode) and the generator's cost.
    add_executable(rdof_signoise_tests test_signoise.c)
    target_link_libraries(rdof_signoise_tests PRIVATE rdof_common rdof_sdr m)
    set_target_properties(rdof_signoise_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_signoise_tests PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(rdof_signoise_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rdof_signoise_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME signoise COMMAND rdof_signoise_tests)

    # The p25 signal mode (rust's sigp25.rs, rdof/sigp25.h; Rust, with RDOF_MEAS full): C4FM back to its frame
    # syncs, the TDMA superframe records, an FDMA call's key, the refusals, a five-carrier site; and the framers' cargo
    # tests.
    if(RDOF_MEAS STREQUAL "full")
        add_executable(rdof_sigp25_tests test_sigp25.c)
        target_link_libraries(rdof_sigp25_tests PRIVATE rdof_common rdof_sdr m)
        set_target_properties(rdof_sigp25_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
        target_compile_options(rdof_sigp25_tests PRIVATE -Wall -Wno-unused-parameter)
        if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
            target_compile_options(rdof_sigp25_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(rdof_sigp25_tests PRIVATE -fsanitize=address,undefined)
        endif()
        add_test(NAME sigp25 COMMAND rdof_sigp25_tests)
    endif()
    add_test(NAME rdof_p25_cargo_tests
        COMMAND ${RDOF_CARGO} test --no-default-features --features p25
                --manifest-path ${CMAKE_CURRENT_SOURCE_DIR}/../rust/Cargo.toml
                --target-dir ${CMAKE_CURRENT_BINARY_DIR}/rdof_rust_p25-cargo-test)

    # A voice key-up's lead (rust's keylead.rs, rdof/keylead.h; Rust only): on the SDR modem's output, the key-up to
    # the first header's sync against the model, the idle bursts heard back, a carrier lead unmodulated and unbroken.
    add_executable(rdof_keylead_tests test_keylead.c)
    target_link_libraries(rdof_keylead_tests PRIVATE rdof_common rdof_sdr m)
    set_target_properties(rdof_keylead_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_keylead_tests PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(rdof_keylead_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rdof_keylead_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME keylead COMMAND rdof_keylead_tests)

    # Two receive ports on the FPGA channelizer's design (rust's dualport.rs, rdof/sdr/dualport.h; Rust only): the
    # block's NCO steps as the float channelizer's, a tone through it at the block's scale, the two-port ring.
    add_executable(rdof_dualport_tests test_dualport.c)
    target_link_libraries(rdof_dualport_tests PRIVATE rdof_common rdof_sdr m)
    set_target_properties(rdof_dualport_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_dualport_tests PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(rdof_dualport_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rdof_dualport_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME dualport COMMAND rdof_dualport_tests)
endif()

# The trunked site controller (rust's t3 feature, rdof/t3.h): its own tests (cargo test: the PDU codec and the
# scenarios), and the C API from C. rdof_common's Rust has it (RDOF_TIER3, the default), else t3 is built alone.
include(../rust/rust.cmake)
rdof_t3_lib(RDOF_T3_LIB rdof_common)
if(NOT RDOF_T3_LIB STREQUAL "NOTFOUND")
    # A trunked site's radio layer (rdof/t3rf.h; Rust only).
    add_executable(rdof_t3rf_tests test_t3rf.c)
    target_include_directories(rdof_t3rf_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(rdof_t3rf_tests PRIVATE rdof_common)
    set_target_properties(rdof_t3rf_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_t3rf_tests PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(rdof_t3rf_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rdof_t3rf_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME rdof_t3rf_tests COMMAND rdof_t3rf_tests)
    if(RDOF_T3_ALONE)
        # A request a modem misheard, repaired (rdof/t3hat.h's rdof_t3hat_repair; Rust only).
        add_executable(rdof_t3soft_tests test_t3soft.c)
        target_include_directories(rdof_t3soft_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_link_libraries(rdof_t3soft_tests PRIVATE rdof_common)
        set_target_properties(rdof_t3soft_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
        target_compile_options(rdof_t3soft_tests PRIVATE -Wall)
        if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
            target_compile_options(rdof_t3soft_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(rdof_t3soft_tests PRIVATE -fsanitize=address,undefined)
        endif()
        add_test(NAME rdof_t3soft_tests COMMAND rdof_t3soft_tests)
    endif()
    # Spec conformance of the radio layer's coding (361-1 annex B; a reference encoder written from the standard).
    add_executable(rdof_t3spec_rf_tests test_t3spec_rf.c)
    target_include_directories(rdof_t3spec_rf_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(rdof_t3spec_rf_tests PRIVATE rdof_common)
    set_target_properties(rdof_t3spec_rf_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_t3spec_rf_tests PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(rdof_t3spec_rf_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rdof_t3spec_rf_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME rdof_t3spec_rf_tests COMMAND rdof_t3spec_rf_tests)

    add_executable(rdof_t3_tests test_t3.c)
    target_include_directories(rdof_t3_tests PRIVATE ../common/include)
    target_link_libraries(rdof_t3_tests PRIVATE ${RDOF_T3_LIB} rdof_common)
    set_target_properties(rdof_t3_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_t3_tests PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")  # rdof_common is built with them
        target_compile_options(rdof_t3_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rdof_t3_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME rdof_t3_tests COMMAND rdof_t3_tests)
    # The site joined up (rdof/t3unit.h, rdof/t3sim.h; Rust, in rdof_common): two sites, simulated MSs over the burst
    # path, an in-process broker.
    add_executable(rdof_t3unit_tests test_t3unit.c)
    target_include_directories(rdof_t3unit_tests PRIVATE ../common/include)
    target_link_libraries(rdof_t3unit_tests PRIVATE ${RDOF_T3_LIB} rdof_common)
    set_target_properties(rdof_t3unit_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_t3unit_tests PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(rdof_t3unit_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rdof_t3unit_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME rdof_t3unit_tests COMMAND rdof_t3unit_tests)
    add_test(NAME rdof_t3_cargo_tests
        COMMAND ${RDOF_CARGO} test --no-default-features --features t3 --manifest-path ${RDOF_RUST_DIR}/Cargo.toml
                --target-dir ${CMAKE_CURRENT_BINARY_DIR}/rdof_rust_t3-cargo-test)
    # The bench's test site (rust's benchsite.rs, rdof/benchsite.h; Rust only): a site op's request made into settings;
    # and the unit's own (t3unit, the phone line), built only with the tier3 feature.
    add_test(NAME rdof_benchsite_cargo_tests
        COMMAND ${RDOF_CARGO} test --features tier3,meas_full --manifest-path ${RDOF_RUST_DIR}/Cargo.toml
                --target-dir ${CMAKE_CURRENT_BINARY_DIR}/rdof_rust_benchsite-cargo-test -- benchsite t3unit::)
endif()

# The pages' scripts parse (a syntax error leaves a page section empty, and nothing else says so).
find_program(NODE node)
if(NODE)
    file(GLOB RDOF_WEB_JS ${CMAKE_CURRENT_SOURCE_DIR}/../components/*/web/*.js ${CMAKE_CURRENT_SOURCE_DIR}/../esp_idf/web/*.js)
    foreach(js ${RDOF_WEB_JS})
        get_filename_component(name ${js} NAME_WE)
        add_test(NAME js_${name} COMMAND ${NODE} --check ${js})
    endforeach()
    # The settings schema and the C parser agree (fixtures and key lists).
    add_test(NAME rdof_schema_tests COMMAND ${NODE} ${CMAKE_CURRENT_SOURCE_DIR}/test_schema.js)
endif()

# The Pluto bundle's run.sh and install.sh (which program starts, where an update goes, the SD card's partition).
find_program(RDOF_XZ xz)
if(RDOF_XZ)
    add_test(NAME pluto_bundle COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/pluto_bundle.sh ${CMAKE_CURRENT_SOURCE_DIR}/..)
    set_tests_properties(pluto_bundle PROPERTIES TIMEOUT 60)
endif()

# The components' portable parts (no ESP-IDF): netclock and wifilist.
add_subdirectory(../components/netclock netclock)

# sdr: the SDR receive path.
include(sdr.cmake)

# hostweb: the firmware's web page for host tools.
include(web.cmake)

add_subdirectory(../components/wifilist wifilist)
add_subdirectory(../components/gnss gnss)
# lr2021 adds its own tests (LR2021_TESTS), with the sanitizers through LR2021_FLAGS
set(LR2021_TESTS ON)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    set(LR2021_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer)
endif()
add_subdirectory(../components/lr2021 lr2021)
add_executable(test_netclock ../components/netclock/test/test_netclock.c)
target_link_libraries(test_netclock PRIVATE netclock_portable)
if(TARGET netclock_posix)
    add_executable(test_netclock_posix ../components/netclock/test/test_netclock_posix.c)
    target_link_libraries(test_netclock_posix PRIVATE netclock_posix)
endif()
add_executable(test_wifilist ../components/wifilist/test/test_wifilist.c)
target_link_libraries(test_wifilist PRIVATE wifilist_portable)
add_executable(test_gnss ../components/gnss/test/test_gnss.c)
target_link_libraries(test_gnss PRIVATE gnss_portable)
set(component_tests netclock wifilist gnss)
if(TARGET netclock_posix)
    list(APPEND component_tests netclock_posix)
endif()
foreach(t ${component_tests})
    set_target_properties(test_${t} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(test_${t} PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        if(TARGET ${t}_portable)
            target_compile_options(${t}_portable PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        elseif(TARGET ${t})
            target_compile_options(${t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        endif()
        target_compile_options(test_${t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(test_${t} PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME ${t} COMMAND test_${t})
endforeach()
if(TARGET netclock_posix)
    set_tests_properties(netclock_posix PROPERTIES TIMEOUT 30)
endif()

# The MQTT network (rdof/mqttnet.h): section 13's vectors and fixtures/mqtt-net/vectors.json, which
# rdof_gen_mqttnet_vectors prints.
foreach(t rdof_mqttnet_tests rdof_gen_mqttnet_vectors)
    if(t STREQUAL rdof_mqttnet_tests)
        add_executable(${t} test_mqttnet.c)
    else()
        add_executable(${t} fixtures/mqtt-net/gen_vectors.c)
    endif()
    target_include_directories(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(${t} PRIVATE rdof_common)
    target_compile_definitions(${t} PRIVATE RDOF_MQTTNET_VECTORS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/mqtt-net/vectors.json")
    set_target_properties(${t} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(${t} PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(${t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${t} PRIVATE -fsanitize=address,undefined)
    endif()
endforeach()
add_test(NAME rdof_mqttnet_tests COMMAND rdof_mqttnet_tests)

# The timed confirmed-data responder (rdof/mssim.h).
add_executable(rdof_mssim_tests test_mssim.c)
target_link_libraries(rdof_mssim_tests PRIVATE rdof_common)
set_target_properties(rdof_mssim_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_mssim_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_mssim_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_mssim_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_mssim_tests COMMAND rdof_mssim_tests)

# Offline: a BrandMeister login's statics are never read from the real API (a test that wants them sets its own)
get_property(rdof_all_tests DIRECTORY PROPERTY TESTS)
foreach(t IN LISTS rdof_all_tests)
    set_property(TEST ${t} APPEND PROPERTY ENVIRONMENT "RDOF_BM_API=file:///nonexistent/rdof-bm-api")
endforeach()
