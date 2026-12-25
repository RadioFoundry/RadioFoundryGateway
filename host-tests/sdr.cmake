# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# Host build of sdr with its golden-vector tests (included from CMakeLists.txt).
add_subdirectory(../sdr sdr)

# The golden vectors (sdr_vectors.h, sdr-data/) are fixtures: an unpublished reference receiver's output for the
# same inputs, committed under fixtures/ (see fixtures/README.md).
set(RDOF_SDR_GEN ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/sdr-vectors)
add_custom_target(rdof_sdr_vectors)

# netclock's settle tracker (the warm-up test) built in, not its sanitized library: the _min build has no sanitizer.
set(RDOF_NC_TEMPCAL ${CMAKE_CURRENT_SOURCE_DIR}/../components/netclock/src/netclock_tempcal.c)
set(RDOF_NC_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/../components/netclock/include)
add_executable(rdof_sdr_tests test_sdr.c ${RDOF_NC_TEMPCAL})
add_dependencies(rdof_sdr_tests rdof_sdr_vectors)
target_include_directories(rdof_sdr_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${RDOF_SDR_GEN} ${RDOF_NC_INCLUDE})
target_compile_definitions(rdof_sdr_tests PRIVATE RDOF_SDR_DATA="${RDOF_SDR_GEN}/sdr-data/")
target_link_libraries(rdof_sdr_tests PRIVATE rdof_sdr)
set_target_properties(rdof_sdr_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_sdr_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_sdr PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_compile_options(rdof_sdr_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_sdr_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_sdr_tests COMMAND rdof_sdr_tests)

# The FPGA channelizer's model (chzfx.c) against its golden vectors (fixtures/chzfx/, made by the test itself with
# --write), an ideal DDC and the float channelizer.
add_executable(rdof_chzfx_tests test_chzfx.c)
target_compile_definitions(rdof_chzfx_tests PRIVATE RDOF_CHZFX_DATA="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/chzfx/")
target_link_libraries(rdof_chzfx_tests PRIVATE rdof_sdr m)
set_target_properties(rdof_chzfx_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_chzfx_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_chzfx_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_chzfx_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_chzfx_tests COMMAND rdof_chzfx_tests)

# The FPGA channelizer's driver (chzhw.c): its registers against a fake, its frame parser against the model's frames
add_executable(rdof_chzhw_tests test_chzhw.c)
target_link_libraries(rdof_chzhw_tests PRIVATE rdof_sdr m)
set_target_properties(rdof_chzhw_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_chzhw_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_chzhw_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_chzhw_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_chzhw_tests COMMAND rdof_chzhw_tests)

# A PlutoSDR board's bitstream (plutofpga.c): the board from its facts, the check of a bitstream
add_executable(rdof_plutofpga_tests test_plutofpga.c)
target_link_libraries(rdof_plutofpga_tests PRIVATE rdof_sdr m)
set_target_properties(rdof_plutofpga_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_plutofpga_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_plutofpga_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_plutofpga_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_plutofpga_tests COMMAND rdof_plutofpga_tests)

# The receiver on the FPGA channelizer's channel samples (rdof_sdr_rx_channels_in): the model in the float
# channelizer's place on the e2e recording, its frames through the driver's parser, the AFC back to its NCOs.
add_executable(rdof_chzrx_tests test_chzrx.c)
add_dependencies(rdof_chzrx_tests rdof_sdr_vectors)
target_include_directories(rdof_chzrx_tests PRIVATE ${RDOF_SDR_GEN})
target_compile_definitions(rdof_chzrx_tests PRIVATE RDOF_SDR_DATA="${RDOF_SDR_GEN}/sdr-data/")
target_link_libraries(rdof_chzrx_tests PRIVATE rdof_sdr m)
set_target_properties(rdof_chzrx_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_chzrx_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_chzrx_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_chzrx_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_chzrx_tests COMMAND rdof_chzrx_tests)

# The DMR modulator (mod.c) against the golden vectors, and round trips through the C receiver.
set(RDOF_MOD_GEN ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/mod-vectors)
add_custom_target(rdof_mod_vectors)
add_executable(rdof_mod_tests test_mod.c)
add_dependencies(rdof_mod_tests rdof_mod_vectors)
target_include_directories(rdof_mod_tests PRIVATE ${RDOF_MOD_GEN})
target_compile_definitions(rdof_mod_tests PRIVATE RDOF_MOD_DATA="${RDOF_MOD_GEN}/mod-data/")
target_link_libraries(rdof_mod_tests PRIVATE rdof_sdr m)
set_target_properties(rdof_mod_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_mod_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_mod_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_mod_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_mod_tests COMMAND rdof_mod_tests)

# The corners of sdr: bad arguments, an allocator that runs out at every step, the idle gate and the demod's skip,
# the two-core split, the clocks, the CPU bench, and the extra cases of the reference tables.
# (built on the receive path alone: the SDR modem has its own tests)
file(GLOB RDOF_SDR_CORE_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/../sdr/src/*.c)
list(FILTER RDOF_SDR_CORE_SRCS EXCLUDE REGEX "/(sdrmodem|sdrsplit|radiosplit|loopback)\\.c$")
add_library(rdof_sdr_core STATIC ${RDOF_SDR_CORE_SRCS})
target_include_directories(rdof_sdr_core PUBLIC ../sdr/include)
target_link_libraries(rdof_sdr_core PUBLIC rdof_common)
set_target_properties(rdof_sdr_core PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_sdr_core PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_sdr_core PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
endif()
add_executable(rdof_sdr_edge_tests test_sdr_edges.c)
add_dependencies(rdof_sdr_edge_tests rdof_sdr_vectors)
target_include_directories(rdof_sdr_edge_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${RDOF_SDR_GEN})
target_compile_definitions(rdof_sdr_edge_tests PRIVATE RDOF_SDR_DATA="${RDOF_SDR_GEN}/sdr-data/")
target_link_libraries(rdof_sdr_edge_tests PRIVATE rdof_sdr_core m)
set_target_properties(rdof_sdr_edge_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_sdr_edge_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_sdr_edge_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_sdr_edge_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_sdr_edge_tests COMMAND rdof_sdr_edge_tests)

# The loopback check's set-up running out of memory (with the SDR modem, so it builds with the full library).
add_executable(rdof_loopback_edge_tests test_loopback_edges.c)
target_link_libraries(rdof_loopback_edge_tests PRIVATE rdof_sdr m)
set_target_properties(rdof_loopback_edge_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_loopback_edge_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_loopback_edge_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_loopback_edge_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_loopback_edge_tests COMMAND rdof_loopback_edge_tests)

# Every switch off: common's (so no tracker, so no receiver), the SDR AGC, and the built-in FFT,
# which the test then supplies itself (a plain DFT) through the rdof_fft_* hook.
file(GLOB RDOF_SDR_MIN_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/../sdr/src/*.c)
add_library(rdof_sdr_min STATIC ${RDOF_SDR_MIN_SRCS})
target_include_directories(rdof_sdr_min PUBLIC ../sdr/include)
target_link_libraries(rdof_sdr_min PUBLIC rdof_common_min)
target_compile_definitions(rdof_sdr_min PUBLIC RDOF_FEATURE_SDR_AGC=0 RDOF_FEATURE_SDR_BUILTIN_FFT=0)
set_target_properties(rdof_sdr_min PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_sdr_min PRIVATE -Wall -Wno-unused-parameter)
add_executable(rdof_sdr_tests_min test_sdr.c ${RDOF_NC_TEMPCAL})
add_dependencies(rdof_sdr_tests_min rdof_sdr_vectors)
target_include_directories(rdof_sdr_tests_min PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${RDOF_SDR_GEN} ${RDOF_NC_INCLUDE})
target_compile_definitions(rdof_sdr_tests_min PRIVATE RDOF_SDR_DATA="${RDOF_SDR_GEN}/sdr-data/")
target_link_libraries(rdof_sdr_tests_min PRIVATE rdof_sdr_min m)
target_compile_options(rdof_sdr_tests_min PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function)
add_test(NAME rdof_sdr_tests_min COMMAND rdof_sdr_tests_min)

# RDOF_FEATURE_SDR=0 must still build (to nothing).
add_library(rdof_sdr_off STATIC ${RDOF_SDR_MIN_SRCS})
target_include_directories(rdof_sdr_off PUBLIC ../sdr/include ../common/include)
target_compile_definitions(rdof_sdr_off PUBLIC RDOF_FEATURE_SDR=0)
set_target_properties(rdof_sdr_off PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)

# pffft as the FFT backend (sdr/pffft/) against the built-in FFT.
if(TARGET rdof_pffft)
    add_executable(rdof_pffft_tests test_pffft.c)
    target_link_libraries(rdof_pffft_tests PRIVATE rdof_pffft rdof_sdr)
    set_target_properties(rdof_pffft_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_pffft_tests PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(rdof_pffft PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_compile_options(rdof_pffft_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rdof_pffft_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME rdof_pffft_tests COMMAND rdof_pffft_tests)
endif()
# The end-to-end tool (rdofsdr) and rdofradio: sdr/cli/tools.cmake.
include(../sdr/cli/tools.cmake)
# The host tests' rdofradio: a split TX half simulated on the port "sim-split" (fake_radio.c; e2e_t3_split.sh)
if(TARGET rdofradio)
    target_sources(rdofradio PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/fake_radio.c)
    target_include_directories(rdofradio PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(rdofradio PRIVATE RDOF_SIM_SPLIT)
    if(RDOF_TIER3 AND NOT RDOF_T3_LIB STREQUAL "NOTFOUND")
        # no RF: a two-carrier site, both carriers on simulated split TX halves, the SDR receiving only
        add_test(NAME rdofradio_e2e_t3_split COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/e2e_t3_split.sh
                 $<TARGET_FILE_DIR:rdofradio>)
        set_tests_properties(rdofradio_e2e_t3_split PROPERTIES TIMEOUT 90)
        # no RF, no SDR: a carrier on a simulated split TX half and split RX half, with RX_META and without
        add_test(NAME rdofradio_e2e_t3_radios COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/e2e_t3_radios.sh
                 $<TARGET_FILE_DIR:rdofradio>)
        set_tests_properties(rdofradio_e2e_t3_radios PROPERTIES TIMEOUT 90)
    endif()
endif()
# The synthetic data call in the fixtures (fixtures/README.md, "The data call"): not a test, run by hand.
add_executable(rdof_gen_data_call fixtures/gen_data_call.c)
target_link_libraries(rdof_gen_data_call PRIVATE rdof_sdr m)
set_target_properties(rdof_gen_data_call PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_gen_data_call PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_link_options(rdof_gen_data_call PRIVATE -fsanitize=address,undefined)
endif()

# rtlsdr: the RTL2832U + R820T / R828D driver's register logic against a fake dongle.
add_subdirectory(../rtlsdr rtlsdr)
add_executable(rtlsdr_tests test_rtl.c)
target_link_libraries(rtlsdr_tests PRIVATE rtlsdr m)
set_target_properties(rtlsdr_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rtlsdr_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rtlsdr PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_compile_options(rtlsdr_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rtlsdr_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rtlsdr_tests COMMAND rtlsdr_tests)
add_executable(rtlsdr_gaps_tests test_rtlsdr_gaps.c)
target_link_libraries(rtlsdr_gaps_tests PRIVATE rtlsdr)
set_target_properties(rtlsdr_gaps_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rtlsdr_gaps_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rtlsdr_gaps_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rtlsdr_gaps_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rtlsdr_gaps_tests COMMAND rtlsdr_gaps_tests)

# The SDR firmware's self-test check, on the host: the embedded clip must give the reference output.
add_executable(sdr_selftest_tests test_selftest.c ../esp_idf/main/selftest_core.c)
target_include_directories(sdr_selftest_tests PRIVATE ../esp_idf/main)
target_compile_definitions(sdr_selftest_tests PRIVATE RDOF_CLIP_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../esp_idf/main/selftest/clip.cu8")
target_link_libraries(sdr_selftest_tests PRIVATE rdof_sdr)
set_target_properties(sdr_selftest_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(sdr_selftest_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(sdr_selftest_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME sdr_selftest_tests COMMAND sdr_selftest_tests)

# The SDR as an MMDVM modem (sdrmodem.c): half and full duplex loopbacks through the modulator and the receiver.
add_executable(sdrmodem_tests test_sdrmodem.c fake_radio.c)
target_link_libraries(sdrmodem_tests PRIVATE rdof_sdr m)
set_target_properties(sdrmodem_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(sdrmodem_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(sdrmodem_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(sdrmodem_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME sdrmodem_tests COMMAND sdrmodem_tests)

# A two-carrier trunked site, carrier B on a split TX half (rdof/sdr/t3split.h; Rust, so only with cargo).
if(NOT COMMAND rdof_t3_lib)
    include(../rust/rust.cmake)
endif()
rdof_t3_lib(RDOF_T3_LIB rdof_common)
if(NOT RDOF_T3_LIB STREQUAL "NOTFOUND")
    add_executable(rdof_t3split_tests test_t3split.c fake_radio.c)
    target_include_directories(rdof_t3split_tests PRIVATE ../common/include)
    target_link_libraries(rdof_t3split_tests PRIVATE rdof_sdr ${RDOF_T3_LIB} m)
    set_target_properties(rdof_t3split_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_t3split_tests PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(rdof_t3split_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rdof_t3split_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME rdof_t3split_tests COMMAND rdof_t3split_tests)
    # both carriers on split TX halves, the TSCC's taking the CACH with each burst
    add_executable(rdof_t3split2_tests test_t3split2.c fake_radio.c)
    target_include_directories(rdof_t3split2_tests PRIVATE ../common/include)
    target_link_libraries(rdof_t3split2_tests PRIVATE rdof_sdr ${RDOF_T3_LIB} m)
    set_target_properties(rdof_t3split2_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_t3split2_tests PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(rdof_t3split2_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rdof_t3split2_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME rdof_t3split2_tests COMMAND rdof_t3split2_tests)
    add_executable(rdof_t3split3_tests test_t3split3.c fake_radio.c)
    target_include_directories(rdof_t3split3_tests PRIVATE ../common/include)
    target_link_libraries(rdof_t3split3_tests PRIVATE rdof_sdr ${RDOF_T3_LIB} m)
    set_target_properties(rdof_t3split3_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_t3split3_tests PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(rdof_t3split3_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rdof_t3split3_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME rdof_t3split3_tests COMMAND rdof_t3split3_tests)
endif()

# The IP gateway on an sdr_transceiver (half and full duplex), end to end through the SDR modem and the receiver.
add_executable(ipgw_sdr_tests test_ipgw_sdr.c)
target_link_libraries(ipgw_sdr_tests PRIVATE rdof_sdr m)
set_target_properties(ipgw_sdr_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(ipgw_sdr_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(ipgw_sdr_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(ipgw_sdr_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME ipgw_sdr_tests COMMAND ipgw_sdr_tests)

# The settings, version 3: ID sets, the parse, the paths and policies (rdof/site.h).
add_executable(rdof_site_tests test_site.c)
target_link_libraries(rdof_site_tests PRIVATE rdof_sdr)
set_target_properties(rdof_site_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_site_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_site_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_site_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_site_tests COMMAND rdof_site_tests ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/config)

# The plan and the parsers on it, on every version 3 fixture (rdof/siteplan.h).
add_executable(rdof_plan_tests test_plan.c)
target_link_libraries(rdof_plan_tests PRIVATE rdof_sdr)
set_target_properties(rdof_plan_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_plan_tests PRIVATE -Wall -Wno-unused-parameter)
file(GLOB RDOF_PLAN_FIXTURES ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/config/v3/*.json)
add_test(NAME rdof_plan_tests COMMAND rdof_plan_tests ${RDOF_PLAN_FIXTURES})
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_plan_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_plan_tests PRIVATE -fsanitize=address,undefined)
endif()

# rdofradio on a device whose rate isn't a multiple of 48 kS/s, in virtual time (rust's devrate.rs; Rust only).
if(RDOF_RUST)
    add_executable(rdof_devrate_tests test_devrate.c ../sdr/cli/rdofradio_resamp.c)
    target_include_directories(rdof_devrate_tests PRIVATE ../sdr/cli)
    target_compile_definitions(rdof_devrate_tests PRIVATE RDOF_SIM) # with it the resampler is built (rdofradio_dev.h)
    target_link_libraries(rdof_devrate_tests PRIVATE rdof_sdr m)
    set_target_properties(rdof_devrate_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_devrate_tests PRIVATE -Wall -Wno-unused-parameter)
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(rdof_devrate_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(rdof_devrate_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME devrate COMMAND rdof_devrate_tests)
    if(TARGET rdofradio AND RDOF_SIM AND UNIX)
        # no RF: a simulated SDR with an SX1255's rates, a call to the parrot in and its echo out
        add_test(NAME rdofradio_e2e_devrate COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/e2e_devrate.sh
                 $<TARGET_FILE_DIR:rdofradio>)
        set_tests_properties(rdofradio_e2e_devrate PROPERTIES TIMEOUT 180)
    endif()
endif()

# rdofradio's SoapySDR device against a fake SoapySDR: --setting reaches the driver.
add_executable(rdof_soapy_tests test_soapy.c ../sdr/cli/rdofradio_soapy.c)
target_include_directories(rdof_soapy_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/shim ../sdr/cli)
target_link_libraries(rdof_soapy_tests PRIVATE rdof_sdr m)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC") # rdof_sdr is built with them
    target_compile_options(rdof_soapy_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_soapy_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_soapy_tests COMMAND rdof_soapy_tests)

# rdofradio's libiio device against a fake libiio: a raw capture's receive port (the second port's gain, its samples).
add_executable(rdof_iio_tests test_iio.c ../sdr/cli/rdofradio_iio.c)
target_include_directories(rdof_iio_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/shim ../sdr/cli ../sdr/include ../common/include)
target_link_libraries(rdof_iio_tests PRIVATE rdof_sdr m)
set_target_properties(rdof_iio_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_iio_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_iio_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_iio_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_iio_tests COMMAND rdof_iio_tests)

# rdofradio --mmdvm --sim-sdr --bench against fakemodem: the MMDVM + SDR bench end to end, no RF.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(TARGET rdofradio AND TARGET fakemodem AND Python3_Interpreter_FOUND)
    add_test(NAME mmdvm_bench_tests COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_mmdvm_bench.py
             $<TARGET_FILE:rdofradio> $<TARGET_FILE:fakemodem>)
    set_tests_properties(mmdvm_bench_tests PROPERTIES TIMEOUT 180)
    # receive port 2 beside port 1 (--sim-iq2): two clients at once, one on each port
    add_test(NAME rx2_bench_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_rx2_bench.py
             $<TARGET_FILE:rdofradio>)
    set_tests_properties(rx2_bench_e2e PROPERTIES TIMEOUT 120)
    # receive port 2 with the FPGA channelizer (--fpga-chz): a tune's "ports" switches to both and back
    add_test(NAME rx2_dual_bench_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_rx2_dual_bench.py
             $<TARGET_FILE:rdofradio>)
    set_tests_properties(rx2_dual_bench_e2e PROPERTIES TIMEOUT 120)
    # receive port 2 on a two-input block (--sim-chz-ports): port 2's taps on the block's channels, no switch. Not on
    # macOS: it allows no lost samples, and a GitHub macOS runner fell behind the sim's real time (2.3 ms lost)
    if(NOT APPLE)
        add_test(NAME rx2_fx_bench_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_rx2_fx_bench.py
                 $<TARGET_FILE:rdofradio>)
        set_tests_properties(rx2_fx_bench_e2e PROPERTIES TIMEOUT 120)
    endif()
    # a second request's tap added to the first's tune: the first hears on through it
    add_test(NAME tap_share_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_tap_share.py
             $<TARGET_FILE:rdofradio>)
    set_tests_properties(tap_share_e2e PROPERTIES TIMEOUT 120)
    # the site op: a Tier III site the bench asks for runs in place of the settings, then the settings again
    if(RDOF_SIM AND RDOF_TIER3 AND RDOF_MEAS STREQUAL "full")
        add_test(NAME bench_site_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_bench_site.py
                 $<TARGET_FILE:rdofradio>)
        set_tests_properties(bench_site_e2e PROPERTIES TIMEOUT 150)
    endif()
    # a tap ending mid-call: none of the call reaches the site's tracker on the borrowed channel
    add_test(NAME tap_end_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_tap_end.py
             $<TARGET_FILE:rdofradio>)
    set_tests_properties(tap_end_e2e PROPERTIES TIMEOUT 120)
    # transmit port 2 on the DUC's TX2 lane (--sim-tx2): a job's tx_port, zeros on the other port, one-port refusal
    add_test(NAME tx2_bench_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_tx2_bench.py
             $<TARGET_FILE:rdofradio>)
    set_tests_properties(tx2_bench_e2e PROPERTIES TIMEOUT 120)
    # a bench job under the SDR's least gain: the samples take the rest, up to 30 dB, and the note says so
    add_test(NAME tx_low_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_tx_low.py
             $<TARGET_FILE:rdofradio>)
    set_tests_properties(tx_low_e2e PROPERTIES TIMEOUT 120)
    # the measure op on the simulated Pluto's raw captures: a plan's records, keep_iq, the refusals
    add_test(NAME measure_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_measure.py
             $<TARGET_FILE:rdofradio>)
    set_tests_properties(measure_e2e PROPERTIES TIMEOUT 120)
    # its channel steps (two ports, two TX ports): port 1 against a raw capture, an FM tone on a port-2 tap, a plan
    # during a port-2 key, the refusals
    add_test(NAME measure_ch_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_measure_ch.py
             $<TARGET_FILE:rdofradio>)
    set_tests_properties(measure_ch_e2e PROPERTIES TIMEOUT 120)
    # the transmit ring after a writer stall, half duplex (--sim-tx-stall): the excess taken out once unkeyed
    add_test(NAME tx_ring_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_tx_ring.py
             $<TARGET_FILE:rdofradio>)
    set_tests_properties(tx_ring_e2e PROPERTIES TIMEOUT 60)
    # the Pluto's FPGA channelizer (--sim-sdr's block) with a USB radio transmitting: --split-tx, two split
    # repeaters from a --config, --mmdvm; e2e_288k.cu8 heard through the block
    add_test(NAME fpga_usb_tx_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_fpga_usb_tx.py
             $<TARGET_FILE:rdofradio> $<TARGET_FILE:fakemodem> ${RDOF_SDR_GEN}/sdr-data/e2e_288k.cu8)
    set_tests_properties(fpga_usb_tx_e2e PROPERTIES TIMEOUT 180)
    # no RF: a composite TSCC on the simulated Pluto (--sim-sdr --fpga-chz --fpga-duc): the lend, and in what it
    # sent (rdofsdr) both slots on the grid, the short LC's P_SYS_Parms for the lend; the lend count from the MQTT
    # status through a broker on this host when there is one
    if(RDOF_TIER3 AND TARGET rdofsdr)
        set(T3COMP_BROKER "")
        if(MOSQUITTO_BROKER AND MOSQUITTO_INCLUDE_DIR AND MOSQUITTO_LIBRARY)
            set(T3COMP_BROKER ${MOSQUITTO_BROKER})
        endif()
        add_test(NAME rdofradio_e2e_t3_composite_sim COMMAND ${Python3_EXECUTABLE}
                 ${CMAKE_CURRENT_SOURCE_DIR}/e2e_t3_composite_sim.py $<TARGET_FILE_DIR:rdofradio> "${T3COMP_BROKER}")
        set_tests_properties(rdofradio_e2e_t3_composite_sim PROPERTIES TIMEOUT 240)
    endif()
endif()

# the Pluto bundle's run.sh: a USB radio's IDs to the generic usb-serial driver on a kernel without cdc_acm
if(UNIX)
    add_test(NAME pluto_usb_serial_tests COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/test_pluto_usb_serial.sh
             ${CMAKE_CURRENT_SOURCE_DIR}/../tools/pluto/bundle/run.sh)
    set_tests_properties(pluto_usb_serial_tests PROPERTIES TIMEOUT 30)
endif()

# rdofradio's UTC slot timing (sdr/cli/rdofradio_utc.c): an SDR clock 20 ppm fast for three hours, the gate.
add_executable(rdof_radio_utc_tests test_rdofradio_utc.c ../sdr/cli/rdofradio_utc.c)
target_include_directories(rdof_radio_utc_tests PRIVATE ../sdr/cli)
target_link_libraries(rdof_radio_utc_tests PRIVATE rdof_sdr m)
set_target_properties(rdof_radio_utc_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdof_radio_utc_tests PRIVATE -Wall -Wno-unused-parameter)
if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(rdof_radio_utc_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(rdof_radio_utc_tests PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME rdof_radio_utc_tests COMMAND rdof_radio_utc_tests)
