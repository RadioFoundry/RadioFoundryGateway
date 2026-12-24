# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# The portable core: plain C11, no ESP-IDF or POSIX calls (libc and libm only).
# As an ESP-IDF component when ESP_PLATFORM is set (add this directory to
# EXTRA_COMPONENT_DIRS), else a static library for a host build.
set(RDOF_COMMON_SRCS
    src/bits.c
    src/fec.c
    src/ambe.c
    src/layer2.c
    src/pdu.c
    src/mmdvm.c
    src/txpower.c
    src/hblink.c
    src/hbpeer.c
    src/sha256.c
    src/json.c
    src/tracker.c
    src/modem.c
    src/netcalls.c
    src/rawburst.c
    src/jitter.c
    src/txvr.c
    src/duplex.c
    src/repeater.c
    src/split.c
    src/splitops.c
    src/slotgrid.c
    src/jsonp.c
    src/config.c
    src/idset.c
    src/site.c
    src/siteplan.c
    src/router.c
    src/siteroute.c
    src/txpool.c
    src/status.c
    src/oled.c
    src/oled_sdr.c
    src/usbmatch.c
    src/benchguard.c
    src/benchcfg.c
    src/benchtx.c
    src/benchroute.c
    src/benchjob.c
    src/benchline.c
    src/benchenv.c
    src/benchramp.c
    src/benchnet.c
    src/ipgw.c
    src/ipgwcfg.c
    src/ipgwtx.c
    src/mqttnet.c
    src/mnctl.c
    src/lastheard.c
    src/parrot.c
    src/memplan.c
    src/webapi.c
    src/sigmode.c
    src/radiofoundry/dmrFec.c src/radiofoundry/dmrCach.c src/radiofoundry/dmr_lc.c src/radiofoundry/dmrTrellis.c src/radiofoundry/dmrDataCrc.c
)
# split.c's clock arithmetic matches the golden scenarios to the bit: no fused multiply-add.
if(NOT CMAKE_SCRIPT_MODE_FILE)  # ESP-IDF reads this file as a script first, to find the requirements
    set_source_files_properties(src/split.c PROPERTIES COMPILE_OPTIONS -ffp-contract=off)
endif()

list(APPEND RDOF_COMMON_SRCS src/mssim.c) # the bench's confirmed-data responder (its users check RDOF_FEATURE_DATA_BLOCKS)

if(ESP_PLATFORM)
    # CONFIG_RDOF_RUST (the default): rust's modules (Espressif's Rust toolchain, `espup`) in place of their C files.
    if(CONFIG_RDOF_RUST)
        include(${CMAKE_CURRENT_LIST_DIR}/../rust/rust.cmake)
        if(NOT CMAKE_BUILD_EARLY_EXPANSION)
            idf_build_get_property(rdof_idf_target IDF_TARGET)
            rdof_rust_check(rdof_rust_missing TARGET xtensa-${rdof_idf_target}-none-elf TOOLCHAIN esp BUILD_STD)
            if(rdof_rust_missing)
                message(FATAL_ERROR "The Rust modules (the default) can't be built here. Missing:\n${rdof_rust_missing}"
                    "Install it, or build the C modules instead: add sdkconfig.defaults.c to SDKCONFIG_DEFAULTS "
                    "(as -D SDKCONFIG_DEFAULTS=\"...;sdkconfig.defaults.c\") in a new build dir.")
            endif()
        endif()
        foreach(m ${RDOF_RUST_MODULES})
            list(REMOVE_ITEM RDOF_COMMON_SRCS src/${m}.c)
        endforeach()
        list(APPEND RDOF_COMMON_SRCS ${RDOF_RUST_C_SRCS})
    endif()
    idf_component_register(SRCS ${RDOF_COMMON_SRCS} INCLUDE_DIRS include)
    # The bench engine filters a W12's 384 kS/s history for a trigger: at -Os it fell behind the history (a third of
    # an 11 s capture lost), at -O2 with the loop's other fixes it keeps up
    set_source_files_properties(src/benchline.c src/benchenv.c src/benchramp.c PROPERTIES COMPILE_OPTIONS -O2)
    if(CONFIG_RDOF_RUST)
        idf_build_get_property(idf_target IDF_TARGET)
        rdof_rust_add(rdof_rust TARGET xtensa-${idf_target}-none-elf TOOLCHAIN esp BUILD_STD)
        # The Rust calls back into this library (the FEC, RadioFoundry's codes): the two link as a cycle.
        target_link_libraries(${COMPONENT_LIB} PUBLIC rdof_rust)
        set_property(TARGET rdof_rust APPEND PROPERTY INTERFACE_LINK_LIBRARIES ${COMPONENT_LIB})
    endif()
    # Kconfig (CONFIG_RDOF_FEATURE_*) -> the plain RDOF_FEATURE_* switches in rdof/features.h.
    foreach(feature TX DATA_BLOCKS TRACKER REPEATER)
        if(CONFIG_RDOF_FEATURE_${feature})
            target_compile_definitions(${COMPONENT_LIB} PUBLIC RDOF_FEATURE_${feature}=1)
        else()
            target_compile_definitions(${COMPONENT_LIB} PUBLIC RDOF_FEATURE_${feature}=0)
        endif()
    endforeach()
else()
    cmake_minimum_required(VERSION 3.16)
    project(rdof_common C)
    # The modules ported to Rust (rust/) in place of their C files: the default, what the tools and the tests run.
    # It needs cargo, and a cross build the Rust target's name (RDOF_RUST_TARGET, as armv7-unknown-linux-gnueabihf).
    # -DRDOF_RUST=OFF keeps the C.
    option(RDOF_RUST "The modules ported to Rust in place of their C" ON)
    set(RDOF_RUST_TARGET "" CACHE STRING "The Rust target of a cross build")
    set(RDOF_COMMON_RUST OFF)
    if(RDOF_RUST)
        set(RDOF_COMMON_RUST ON)
        include(${CMAKE_CURRENT_LIST_DIR}/../rust/rust.cmake)
        if(RDOF_RUST_TARGET)
            rdof_rust_check(rdof_rust_missing TARGET ${RDOF_RUST_TARGET})
        else()
            rdof_rust_check(rdof_rust_missing)
        endif()
        if(CMAKE_CROSSCOMPILING AND NOT RDOF_RUST_TARGET)
            string(APPEND rdof_rust_missing "  - the cross build's Rust target: -DRDOF_RUST_TARGET=<triple>, as armv7-unknown-linux-gnueabihf\n")
        endif()
        if(rdof_rust_missing)
            message(FATAL_ERROR "The Rust modules (the default) can't be built here. Missing:\n${rdof_rust_missing}"
                "Install it, or build the C modules instead: pass -DRDOF_RUST=OFF to cmake.")
        endif()
        foreach(m ${RDOF_RUST_MODULES})
            list(REMOVE_ITEM RDOF_COMMON_SRCS src/${m}.c)
        endforeach()
        list(APPEND RDOF_COMMON_SRCS ${RDOF_RUST_C_SRCS})
    else()
        message(STATUS "rdof_common: the C modules (RDOF_RUST off)")
    endif()
    add_library(rdof_common STATIC ${RDOF_COMMON_SRCS})
    if(RDOF_COMMON_RUST)
        # RDOF_TIER3: the Tier III site (rust's tier3 feature: the controller and everything around it, Rust only)
        # goes in the same library; a second Rust static library in one program would bring a second core and panic
        # handler. With the C modules (RDOF_RUST off) there is no Tier III site.
        option(RDOF_TIER3 "The Tier III site (rust's tier3 feature) in the Rust library" ON)
        # RDOF_MEAS: the bench's measure op (rust's meas features): full, basic (power, fm, cal) or off. Full also has
        # the bench's specialized ops (the p25 mode; the site op, with RDOF_TIER3)
        set(RDOF_MEAS "full" CACHE STRING "The bench's measure op: full, basic or off")
        set_property(CACHE RDOF_MEAS PROPERTY STRINGS full basic off)
        set(rdof_rust_feats)
        if(RDOF_TIER3)
            list(APPEND rdof_rust_feats tier3)
            # RDOF_T3_ALONE: a site on a duplex MMDVM modem with no receiver (tier3-hat.md 3.7). Off (a Pluto's flash
            # build), such a site is refused; one with an SDR hearing its carrier stays
            option(RDOF_T3_ALONE "The Tier III site on an MMDVM modem with no SDR" ON)
            if(NOT RDOF_T3_ALONE)
                list(APPEND rdof_rust_feats t3_no_alone)
            endif()
        endif()
        if(RDOF_MEAS STREQUAL "full")
            list(APPEND rdof_rust_feats meas_full)
        elseif(RDOF_MEAS STREQUAL "basic")
            list(APPEND rdof_rust_feats meas)
        endif()
        set(rdof_rust_features)
        if(rdof_rust_feats)
            set(rdof_rust_features FEATURES ${rdof_rust_feats})
        endif()
        if(RDOF_RUST_TARGET)
            rdof_rust_add(rdof_rust TARGET ${RDOF_RUST_TARGET} ${rdof_rust_features})
        else()
            rdof_rust_add(rdof_rust ${rdof_rust_features})
        endif()
        if(RDOF_TIER3)
            target_compile_definitions(rdof_common PUBLIC RDOF_RUST_T3=1)
        endif()
        if(RDOF_MEAS STREQUAL "full" OR RDOF_MEAS STREQUAL "basic")
            target_compile_definitions(rdof_common PUBLIC RDOF_MEAS=1)
        endif()
        if(RDOF_MEAS STREQUAL "full") # the bench's specialized ops too: the p25 mode, the site op
            target_compile_definitions(rdof_common PUBLIC RDOF_MEAS_FULL=1)
        endif()
        # The Rust calls back into this library (the FEC, RadioFoundry's codes): the two link as a cycle.
        target_link_libraries(rdof_common PUBLIC rdof_rust)
        set_property(TARGET rdof_rust APPEND PROPERTY INTERFACE_LINK_LIBRARIES rdof_common)
        target_compile_definitions(rdof_common PUBLIC RDOF_RUST=1)
    endif()
    target_include_directories(rdof_common PUBLIC include)
    set_target_properties(rdof_common PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdof_common PRIVATE -Wall -Wextra -Wno-unused-parameter)
    # libm by name: find_library misses a cross compiler's own (the PlutoSDR build), and the link then fails.
    # macOS has it in libSystem.
    if(NOT WIN32 AND NOT APPLE)
        target_link_libraries(rdof_common PUBLIC m)
    endif()
    # The bench's line protocol (benchline.c, benchnet.c): a lock and a server thread.
    find_package(Threads REQUIRED)
    target_link_libraries(rdof_common PUBLIC Threads::Threads)
endif()
