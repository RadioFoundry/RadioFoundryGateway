# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# The host tools: rdofsdr (always) and rdofradio (with a device library). Included by the top-level CMakeLists.txt
# and host-tests/sdr.cmake once rdof_sdr (and rdof_pffft) exist; rdof_hostweb is added by whoever includes this.
#   SoapySDR (Debian / Ubuntu libsoapysdr-dev, Homebrew soapysdr): rdofsdr --soapy, rdofradio --soapy
#   libiio 0.x (libiio-dev, or a PlutoSDR's own), with libad9361 if found: rdofradio --iio, an AD9361 straight
#   libmosquitto 2.x (libmosquitto-dev, Homebrew mosquitto; the PlutoSDR build makes its own): rdofradio's MQTT
#   RDOF_HOST_WEB: rdofradio --web
#   RDOF_VERSION: the version rdofradio reports (default: git describe at configure time)
#   RDOF_TIER3 (ON) with cargo: rdofradio runs a trunked site and --sim-air (the controller is rust's t3 feature, in
#   rdof_common's Rust library, or alone with the C modules); RDOF_RUST_TARGET is cargo's target for a cross build (thumbv7neon-unknown-linux-gnueabihf on a PlutoSDR)
set(RDOF_CLI ${CMAKE_CURRENT_LIST_DIR})
find_package(Threads REQUIRED)

add_executable(rdofsdr ${RDOF_CLI}/rdofsdr.c)
target_link_libraries(rdofsdr PRIVATE rdof_sdr)
set_target_properties(rdofsdr PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(rdofsdr PRIVATE -Wall -Wno-unused-parameter)
if(TARGET rdof_pffft)
    target_link_libraries(rdofsdr PRIVATE rdof_pffft)
endif()

# fakebm: a simulated BrandMeister master for tests (never the real network).
add_executable(fakebm ${RDOF_CLI}/fakebm.c)
target_link_libraries(fakebm PRIVATE rdof_common)
set_target_properties(fakebm PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(fakebm PRIVATE -Wall -Wno-unused-parameter)
target_compile_definitions(fakebm PRIVATE _DEFAULT_SOURCE)

# fakemodem: a simulated MMDVM hotspot on a pty, for rdofradio --mmdvm (the host tests' fake radio answers for it).
if(UNIX)
    add_executable(fakemodem ${RDOF_CLI}/fakemodem.c ${RDOF_CLI}/../../host-tests/fake_radio.c)
    target_include_directories(fakemodem PRIVATE ${RDOF_CLI}/../../host-tests)
    target_link_libraries(fakemodem PRIVATE rdof_common)
    set_target_properties(fakemodem PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(fakemodem PRIVATE -Wall -Wno-unused-parameter)
endif()

find_path(SOAPYSDR_INCLUDE_DIR SoapySDR/Device.h)
find_library(SOAPYSDR_LIBRARY SoapySDR)
find_path(IIO_INCLUDE_DIR iio.h)
find_library(IIO_LIBRARY iio)
find_path(MOSQUITTO_INCLUDE_DIR mosquitto.h)
find_library(MOSQUITTO_LIBRARY NAMES mosquitto_static mosquitto) # the static one first (the PlutoSDR build)
find_path(AD9361_INCLUDE_DIR ad9361.h)
find_library(AD9361_LIBRARY ad9361)
set(RDOF_RADIO_SRCS ${RDOF_CLI}/rdofradio.c ${RDOF_CLI}/rdofradio_cfg.c ${RDOF_CLI}/rdofradio_serial.c
    ${RDOF_CLI}/rdofradio_net.c ${RDOF_CLI}/rdofradio_fpga.c ${RDOF_CLI}/rdofradio_dnssd.c
    ${RDOF_CLI}/rdofradio_file.c ${RDOF_CLI}/rdofradio_ipgw.c ${RDOF_CLI}/rdofradio_tun.c ${RDOF_CLI}/rdofradio_utc.c)
set(RDOF_RADIO_DEFS)
# RDOF_SIM: the simulators for tests with no RF, --sim-sdr (rdofradio_sim.c) and the trunked site's --sim-ext
# (rdofradio_simext.c). Off (a Pluto's flash build): their options are refused. --sim-air and --air-ms stay.
option(RDOF_SIM "rdofradio's simulators for no-RF tests (--sim-sdr, --sim-ext, sim-hat)" ON)
if(RDOF_SIM)
    list(APPEND RDOF_RADIO_SRCS ${RDOF_CLI}/rdofradio_sim.c)
    list(APPEND RDOF_RADIO_DEFS RDOF_SIM)
endif()
set(RDOF_RADIO_INCS)
set(RDOF_RADIO_LIBS)
# RDOF_SOAPY_DLOPEN (the packages): SoapySDR 0.8's headers only, the library loaded at run time, any of 0.6-0.8 or none
option(RDOF_SOAPY_DLOPEN "Load SoapySDR at run time (rdofradio_soapydl.c) instead of linking it" OFF)
if(RDOF_SOAPY_DLOPEN AND SOAPYSDR_INCLUDE_DIR)
    message(STATUS "SoapySDR headers found: rdofsdr --soapy, rdofradio --soapy, the library loaded at run time")
    target_compile_definitions(rdofsdr PRIVATE RDOF_SOAPY)
    target_include_directories(rdofsdr PRIVATE ${SOAPYSDR_INCLUDE_DIR})
    target_sources(rdofsdr PRIVATE ${RDOF_CLI}/rdofradio_soapydl.c)
    target_link_libraries(rdofsdr PRIVATE ${CMAKE_DL_LIBS} pthread)
    list(APPEND RDOF_RADIO_SRCS ${RDOF_CLI}/rdofradio_soapy.c ${RDOF_CLI}/rdofradio_soapydl.c)
    list(APPEND RDOF_RADIO_DEFS RDOF_SOAPY)
    list(APPEND RDOF_RADIO_INCS ${SOAPYSDR_INCLUDE_DIR})
    list(APPEND RDOF_RADIO_LIBS ${CMAKE_DL_LIBS} pthread)
elseif(SOAPYSDR_INCLUDE_DIR AND SOAPYSDR_LIBRARY)
    message(STATUS "SoapySDR found: rdofsdr --soapy, rdofradio --soapy")
    target_compile_definitions(rdofsdr PRIVATE RDOF_SOAPY)
    target_include_directories(rdofsdr PRIVATE ${SOAPYSDR_INCLUDE_DIR})
    target_link_libraries(rdofsdr PRIVATE ${SOAPYSDR_LIBRARY})
    list(APPEND RDOF_RADIO_SRCS ${RDOF_CLI}/rdofradio_soapy.c)
    list(APPEND RDOF_RADIO_DEFS RDOF_SOAPY)
    list(APPEND RDOF_RADIO_INCS ${SOAPYSDR_INCLUDE_DIR})
    list(APPEND RDOF_RADIO_LIBS ${SOAPYSDR_LIBRARY})
else()
    message(STATUS "SoapySDR not found: rdofsdr reads files only")
endif()
if(IIO_INCLUDE_DIR AND IIO_LIBRARY)
    message(STATUS "libiio found: rdofradio --iio")
    list(APPEND RDOF_RADIO_SRCS ${RDOF_CLI}/rdofradio_iio.c)
    list(APPEND RDOF_RADIO_DEFS RDOF_IIO)
    list(APPEND RDOF_RADIO_INCS ${IIO_INCLUDE_DIR})
    list(APPEND RDOF_RADIO_LIBS ${IIO_LIBRARY})
    if(AD9361_INCLUDE_DIR AND AD9361_LIBRARY)
        message(STATUS "libad9361 found: rdofradio --iio below 2.083 MS/s")
        list(APPEND RDOF_RADIO_DEFS RDOF_AD9361)
        list(APPEND RDOF_RADIO_INCS ${AD9361_INCLUDE_DIR})
        list(APPEND RDOF_RADIO_LIBS ${AD9361_LIBRARY})
    endif()
endif()

# rdofchz: bring-up of the FPGA channelizer on a PlutoSDR (/dev/mem, and libiio for its frames)
if(UNIX)
    add_executable(rdofchz ${RDOF_CLI}/rdofchz.c)
    target_link_libraries(rdofchz PRIVATE rdof_sdr m)
    set_target_properties(rdofchz PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdofchz PRIVATE -Wall -Wno-unused-parameter)
    if(IIO_INCLUDE_DIR AND IIO_LIBRARY)
        target_compile_definitions(rdofchz PRIVATE RDOF_IIO)
        target_include_directories(rdofchz PRIVATE ${IIO_INCLUDE_DIR})
        target_link_libraries(rdofchz PRIVATE ${IIO_LIBRARY})
    endif()
endif()

if(RDOF_RADIO_DEFS AND NOT WIN32)
    # rdofradio: a device that transmits, run as the repeater or the transceiver (rdofradio.c)
    add_executable(rdofradio ${RDOF_RADIO_SRCS})
    target_compile_definitions(rdofradio PRIVATE ${RDOF_RADIO_DEFS})
    target_include_directories(rdofradio PRIVATE ${RDOF_RADIO_INCS})
    target_link_libraries(rdofradio PRIVATE rdof_sdr ${RDOF_RADIO_LIBS} Threads::Threads)
    set_target_properties(rdofradio PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(rdofradio PRIVATE -Wall -Wno-unused-parameter)
    if(TARGET rdof_pffft)
        target_link_libraries(rdofradio PRIVATE rdof_pffft)
    endif()
    # MQTT, as the board publishes: libmosquitto (EPL-2.0 / EDL-1.0, linked)
    if(MOSQUITTO_INCLUDE_DIR AND MOSQUITTO_LIBRARY)
        message(STATUS "libmosquitto found: rdofradio publishes to MQTT")
        target_sources(rdofradio PRIVATE ${RDOF_CLI}/rdofradio_mqtt.c)
        target_compile_definitions(rdofradio PRIVATE RDOF_MQTT)
        target_include_directories(rdofradio PRIVATE ${MOSQUITTO_INCLUDE_DIR})
        target_link_libraries(rdofradio PRIVATE ${MOSQUITTO_LIBRARY})
    else()
        message(STATUS "libmosquitto not found: rdofradio without MQTT")
    endif()
    # the clock: netclock's POSIX glue (components/netclock), the board's NTP disciplined clock or the OS's
    if(UNIX AND NOT TARGET netclock_posix)
        add_subdirectory(${RDOF_CLI}/../../components/netclock ${CMAKE_BINARY_DIR}/netclock-posix)
    endif()
    if(TARGET netclock_posix)
        target_link_libraries(rdofradio PRIVATE netclock_posix)
        target_compile_definitions(rdofradio PRIVATE RDOF_NETCLOCK)
    endif()
    # the version /api/status shows: RDOF_VERSION, else git describe, else "dev"
    if(NOT RDOF_VERSION)
        execute_process(COMMAND git -C ${RDOF_CLI} describe --always --tags --dirty OUTPUT_VARIABLE RDOF_GIT
                        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        set(RDOF_VERSION "${RDOF_GIT}")
        if(NOT RDOF_VERSION)
            set(RDOF_VERSION dev)
        endif()
    endif()
    target_compile_definitions(rdofradio PRIVATE RDOF_VERSION="${RDOF_VERSION}")
    # the trunked site (rdofradio_t3.c): the controller in rust (rdof_common's Rust with the t3 feature, or t3
    # built alone beside the C modules), the Tier III unit and the simulator
    option(RDOF_TIER3 "rdofradio runs a trunked site (needs cargo)" ON)
    set(RDOF_RUST_TARGET "" CACHE STRING "cargo's --target for the trunk controller (empty: the host)")
    set(RDOF_T3_LIB NOTFOUND)
    if(RDOF_TIER3)
        if(NOT COMMAND rdof_t3_lib)
            include(${RDOF_CLI}/../../rust/rust.cmake)
        endif()
        rdof_t3_lib(RDOF_T3_LIB rdof_common)
    endif()
    if(RDOF_TIER3 AND NOT RDOF_T3_LIB STREQUAL "NOTFOUND")
        message(STATUS "rdofradio runs a trunked site")
        target_sources(rdofradio PRIVATE ${RDOF_CLI}/rdofradio_t3.c)
        if(RDOF_SIM)
            target_sources(rdofradio PRIVATE ${RDOF_CLI}/rdofradio_simext.c)
        endif()
        target_compile_definitions(rdofradio PRIVATE RDOF_TIER3)
        if(RDOF_T3_ALONE)
            target_compile_definitions(rdofradio PRIVATE RDOF_T3_ALONE)
        endif()
        if(RDOF_T3_LIB)
            target_link_libraries(rdofradio PRIVATE ${RDOF_T3_LIB})
        endif()
    else()
        message(STATUS "rdofradio without the trunked site (RDOF_TIER3 off or no cargo)")
    endif()
    # RDOF_BENCH: --bench, the bench's line protocol (docs/spec/bench-api.md 14). Off in a Pluto's SPI flash build,
    # for room
    option(RDOF_BENCH "rdofradio --bench: the bench's line protocol" ON)
    target_compile_definitions(rdofradio PRIVATE RDOF_BENCH=$<BOOL:${RDOF_BENCH}>)
    option(RDOF_HOST_WEB "Link the web page server into the host tools (rdofradio --web [ADDR:]PORT)" OFF)
    if(RDOF_HOST_WEB)
        target_link_libraries(rdofradio PRIVATE rdof_hostweb)
        target_compile_definitions(rdofradio PRIVATE RDOF_HOST_WEB)
    endif()
endif()

# rdofradio's refusals, checked before a device is opened (192.0.2.1 is never reached): --listen never transmits, and
# without it a run needs --allow-tx
if(TARGET rdofradio AND IIO_INCLUDE_DIR AND IIO_LIBRARY)
    add_test(NAME rdofradio_listen_refuses_tx COMMAND rdofradio --iio ip:192.0.2.1 --listen --allow-tx --rx 446)
    set_tests_properties(rdofradio_listen_refuses_tx PROPERTIES PASS_REGULAR_EXPRESSION "--listen receives only")
    add_test(NAME rdofradio_listen_refuses_tx_flags COMMAND rdofradio --iio ip:192.0.2.1 --listen --rx 446 --tx-gain 10)
    set_tests_properties(rdofradio_listen_refuses_tx_flags PROPERTIES PASS_REGULAR_EXPRESSION "--listen receives only")
    # a Pluto's run.sh passes --last-exit and --ota, and its flags may hold --web: taken with or without the web page
    add_test(NAME rdofradio_web_flags_taken COMMAND rdofradio --iio ip:192.0.2.1 --web 0.0.0.0:8080 --last-exit
             /nonexistent/last_exit --ota /nonexistent/rdofradio.ota --listen --allow-tx --rx 446)
    set_tests_properties(rdofradio_web_flags_taken PROPERTIES PASS_REGULAR_EXPRESSION "--listen receives only")
    add_test(NAME rdofradio_needs_allow_tx COMMAND rdofradio --iio ip:192.0.2.1 --rx 446)
    set_tests_properties(rdofradio_needs_allow_tx PROPERTIES PASS_REGULAR_EXPRESSION "pass --allow-tx \\(or --listen")
endif()

if(TARGET rdofradio AND TARGET fakemodem AND UNIX)
    # no RF: fakemodem, rdofradio and fakebm on this host, a login of each type, a call up and its echo on air
    foreach(net brandmeister homebrew)
        add_test(NAME rdofradio_e2e_${net} COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_login.sh
                 $<TARGET_FILE_DIR:rdofradio> ${net} $<IF:$<STREQUAL:${net},homebrew>,62078,62077>)
        set_tests_properties(rdofradio_e2e_${net} PROPERTIES TIMEOUT 60)
    endforeach()
    # no RF, no network: config/examples' standalone MMDVM settings, the IP gateway to a listener on this host
    find_program(RDOF_PYTHON3 python3)
    if(RDOF_PYTHON3)
        add_test(NAME rdofradio_e2e_ipgw COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_ipgw.sh
                 $<TARGET_FILE_DIR:rdofradio> 47011 ${RDOF_CLI}/../../config/examples)
        set_tests_properties(rdofradio_e2e_ipgw PROPERTIES TIMEOUT 90)
        # no RF, no network: each of config/examples as written, on simulated hardware, its clock, bench and network
        if(RDOF_SIM AND RDOF_BENCH)
            add_test(NAME rdofradio_e2e_examples COMMAND ${RDOF_PYTHON3} ${RDOF_CLI}/../../host-tests/test_examples.py
                     $<TARGET_FILE:rdofradio> $<TARGET_FILE:fakemodem> $<TARGET_FILE:fakebm>
                     ${RDOF_CLI}/../../config/examples)
            set_tests_properties(rdofradio_e2e_examples PROPERTIES TIMEOUT 300)
        endif()
    endif()
    # the Tier III tests' MSs are simulated (--air-ms, --sim-air, sim-hat): none without RDOF_SIM
    if(RDOF_TIER3 AND RDOF_SIM AND NOT RDOF_T3_LIB STREQUAL "NOTFOUND")
        # no RF: a Tier III site on a file device with simulated MSs beside the air (--air-ms)
        add_test(NAME rdofradio_e2e_t3_airms COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_airms.sh
                 $<TARGET_FILE_DIR:rdofradio>)
        set_tests_properties(rdofradio_e2e_t3_airms PROPERTIES TIMEOUT 90)
        # no RF: a hibernating TSCC: carrier 1 unkeys while it sleeps, an air MS wakes it with BS_Dwn_Act for a call;
        # on the UTC grid and off it
        add_test(NAME rdofradio_e2e_t3_hibernate COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_hibernate.sh
                 $<TARGET_FILE_DIR:rdofradio>)
        set_tests_properties(rdofradio_e2e_t3_hibernate PROPERTIES TIMEOUT 60)
        # no RF: emergency pre-emption on a one-carrier site: the RC cease, the talker stops, the emergency call on TS2
        add_test(NAME rdofradio_e2e_t3_preempt COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_preempt.sh
                 $<TARGET_FILE_DIR:rdofradio>)
        set_tests_properties(rdofradio_e2e_t3_preempt PROPERTIES TIMEOUT 60)
        # no RF: late entry on a lent composite TSCC slot: an MS that missed a call joins it from the slot's hang time
        add_test(NAME rdofradio_e2e_t3_late COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_late.sh
                 $<TARGET_FILE_DIR:rdofradio>)
        set_tests_properties(rdofradio_e2e_t3_late PROPERTIES TIMEOUT 90)
        # no RF: a Tier III site's IP gateway: an MS's data to IPI goes out to a host and the reply comes back down
        add_test(NAME rdofradio_e2e_t3_ipgw COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_ipgw.sh
                 $<TARGET_FILE_DIR:rdofradio> 47013)
        set_tests_properties(rdofradio_e2e_t3_ipgw PROPERTIES TIMEOUT 120)
        # no RF: phone calls through PSTNI to a SIP server, a far phone and a network vocoder on this host
        find_program(RDOF_PYTHON3 python3)
        if(RDOF_PYTHON3)
            add_test(NAME rdofradio_e2e_t3_phone COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_phone.sh
                     $<TARGET_FILE_DIR:rdofradio> 47031)
            set_tests_properties(rdofradio_e2e_t3_phone PROPERTIES TIMEOUT 90)
            # the same with a third of the vocoder's answers lost
            add_test(NAME rdofradio_e2e_t3_phone_lossy COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_phone.sh
                     $<TARGET_FILE_DIR:rdofradio> 47231 3)
            set_tests_properties(rdofradio_e2e_t3_phone_lossy PROPERTIES TIMEOUT 90)
            # two calls at once on a two-carrier site
            add_test(NAME rdofradio_e2e_t3_phone2 COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_phone2.sh
                     $<TARGET_FILE_DIR:rdofradio> 47131)
            set_tests_properties(rdofradio_e2e_t3_phone2 PROPERTIES TIMEOUT 90)
            # the peer's --control line, as a HIL test drives it: a call in, echo, BYE, a cancel, the MS's dialed number
            add_test(NAME rdofradio_e2e_t3_phone_ctl COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_phone_ctl.sh
                     $<TARGET_FILE_DIR:rdofradio> 47331)
            set_tests_properties(rdofradio_e2e_t3_phone_ctl PROPERTIES TIMEOUT 90)
        endif()
        # no RF: a two-carrier site, both out of the SDR; rdofsdr decodes the transmit file at both outs
        add_test(NAME rdofradio_e2e_t3_car2 COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_car2.sh
                 $<TARGET_FILE_DIR:rdofradio>)
        set_tests_properties(rdofradio_e2e_t3_car2 PROPERTIES TIMEOUT 90)
        # no RF: a four-carrier site, all out of the SDR; rdofsdr decodes the transmit file at every out
        add_test(NAME rdofradio_e2e_t3_car4 COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_car4.sh
                 $<TARGET_FILE_DIR:rdofradio>)
        set_tests_properties(rdofradio_e2e_t3_car4 PROPERTIES TIMEOUT 120)
        # no RF: a site on a stock duplex MMDVM modem, simulated (--mmdvm sim-hat), its bursts each on their slot.
        # The sim keeps its slot clock on the wall clock and the test allows no late burst: it runs alone (RUN_SERIAL),
        # as other tests' load makes bursts late. Not on macOS: a GitHub macOS runner falls behind the slot writes
        # (32 of 326 skipped as too late, Null short LCs), where a Linux host skips none
        if(NOT APPLE)
            add_test(NAME rdofradio_e2e_t3_hat COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_hat.sh
                     $<TARGET_FILE_DIR:rdofradio>)
            set_tests_properties(rdofradio_e2e_t3_hat PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
            if(RDOF_T3_ALONE)
                # the same with no SDR: the slots from the modem's status, the inbound from what it hears
                add_test(NAME rdofradio_e2e_t3_hat_alone COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_hat_alone.sh
                         $<TARGET_FILE_DIR:rdofradio>)
                set_tests_properties(rdofradio_e2e_t3_hat_alone PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
                # a hibernating TSCC on the modem: it unkeys asleep, an air MS wakes it, placed anew; the CW ID held
                add_test(NAME rdofradio_e2e_t3_hat_hibernate COMMAND sh
                         ${RDOF_CLI}/../../host-tests/e2e_t3_hat_hibernate.sh $<TARGET_FILE_DIR:rdofradio>)
                set_tests_properties(rdofradio_e2e_t3_hat_hibernate PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
                # the CW ID: the site paused for each, the modem's CW from idle, the site back on the air
                add_test(NAME rdofradio_e2e_t3_hat_cwid COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_hat_cwid.sh
                         $<TARGET_FILE_DIR:rdofradio>)
                set_tests_properties(rdofradio_e2e_t3_hat_cwid PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
                # and the modem failing in the middle of a call: started over, silent, its port gone
                add_test(NAME rdofradio_e2e_t3_hat_faults COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_hat_faults.sh
                         $<TARGET_FILE_DIR:rdofradio>)
                set_tests_properties(rdofradio_e2e_t3_hat_faults PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
            endif()
        endif()
        if(RDOF_T3_ALONE)
            # no RF: a site's modem is tuned with --config's offsets, and those in the --tier3 file draw a warning
            add_test(NAME rdofradio_e2e_t3_hat_offset COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_hat_offset.sh
                     $<TARGET_FILE_DIR:rdofradio>)
            set_tests_properties(rdofradio_e2e_t3_hat_offset PROPERTIES TIMEOUT 30)
            # no RF: Local_Time from time_zone on the SDR's UTC grid and on the modem; none with the clock not synced
            add_test(NAME rdofradio_e2e_t3_local_time COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_local_time.sh
                     $<TARGET_FILE_DIR:rdofradio>)
            set_tests_properties(rdofradio_e2e_t3_local_time PROPERTIES TIMEOUT 60)
        endif()
        # no RF: two sites, each its own login to fakebm (tier3.md 5.11): calls across, talkgroups keyed and dropped
        add_test(NAME rdofradio_e2e_t3_bm COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_bm.sh
                 $<TARGET_FILE_DIR:rdofradio> 47015)
        set_tests_properties(rdofradio_e2e_t3_bm PROPERTIES TIMEOUT 90)
        # no RF: a key-up's source once the radio it came from left (the login's owner)
        add_test(NAME rdofradio_e2e_t3_bm_left COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_bm_left.sh
                 $<TARGET_FILE_DIR:rdofradio> 47025)
        set_tests_properties(rdofradio_e2e_t3_bm_left PROPERTIES TIMEOUT 60)
        # no RF: the login's statics read from the master's API (a file:// stand-in), never keyed
        add_test(NAME rdofradio_e2e_t3_bm_statics COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_bm_statics.sh
                 $<TARGET_FILE_DIR:rdofradio> 47019)
        set_tests_properties(rdofradio_e2e_t3_bm_statics PROPERTIES TIMEOUT 60)
        # no RF: packet data from the site's MSs up to the master (262993's checks in fakebm, and 5057)
        add_test(NAME rdofradio_e2e_t3_bm_data COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_bm_data.sh
                 $<TARGET_FILE_DIR:rdofradio> 47021)
        set_tests_properties(rdofradio_e2e_t3_bm_data PROPERTIES TIMEOUT 60)
        # no RF: the site's own parrot (a parrot app beside it), never the master's
        add_test(NAME rdofradio_e2e_t3_parrot COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_parrot.sh
                 $<TARGET_FILE_DIR:rdofradio> 47023)
        set_tests_properties(rdofradio_e2e_t3_parrot PROPERTIES TIMEOUT 60)
        if(RDOF_T3_ALONE)
            # no RF: config/examples' Tier III duplex hotspot on BrandMeister, the hat simulated, against fakebm (alone,
            # as e2e_t3_hat)
            add_test(NAME rdofradio_e2e_t3_hat_bm COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_hat_bm.sh
                     $<TARGET_FILE_DIR:rdofradio> ${RDOF_CLI}/../../config/examples 47017)
            set_tests_properties(rdofradio_e2e_t3_hat_bm PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
        endif()
    endif()
    if(RDOF_TIER3 AND NOT RDOF_T3_LIB STREQUAL "NOTFOUND")
        # no RF: what the Pluto's build leaves out (the site on a modem alone, the simulated modem) is refused, with why
        if(NOT RDOF_SIM)
            set(rdof_t3_hat_off sim)
        elseif(NOT RDOF_T3_ALONE)
            set(rdof_t3_hat_off alone)
        endif()
        if(rdof_t3_hat_off)
            add_test(NAME rdofradio_e2e_t3_hat_off COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_hat_off.sh
                     $<TARGET_FILE_DIR:rdofradio> ${rdof_t3_hat_off})
            set_tests_properties(rdofradio_e2e_t3_hat_off PROPERTIES TIMEOUT 30)
        endif()
    endif()
    if(RDOF_TIER3 AND RDOF_SIM AND NOT RDOF_T3_LIB STREQUAL "NOTFOUND")
        # no RF: a site with --state-dir keeps its registrations through a restart
        add_test(NAME rdofradio_e2e_t3_records COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_records.sh
                 $<TARGET_FILE_DIR:rdofradio>)
        set_tests_properties(rdofradio_e2e_t3_records PROPERTIES TIMEOUT 60)
    endif()
    if(RDOF_TIER3 AND RDOF_SIM AND RDOF_T3_ALONE AND MOSQUITTO_INCLUDE_DIR AND MOSQUITTO_LIBRARY)
        # no RF: a site whose broker's name takes 5 s to look up is on the air before that
        add_test(NAME rdofradio_e2e_t3_lookup COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_lookup.sh
                 $<TARGET_FILE_DIR:rdofradio>)
        set_tests_properties(rdofradio_e2e_t3_lookup PROPERTIES TIMEOUT 60)
    endif()
    # no RF: two boxes, each on a fakemodem, joined by the MQTT network (format v3) through a broker on this host
    find_program(MOSQUITTO_BROKER mosquitto HINTS /usr/sbin /usr/local/sbin /opt/homebrew/sbin)
    if(MOSQUITTO_BROKER AND MOSQUITTO_INCLUDE_DIR AND MOSQUITTO_LIBRARY)
        add_test(NAME rdofradio_e2e_mqttnet COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_mqttnet.sh
                 $<TARGET_FILE_DIR:rdofradio> ${MOSQUITTO_BROKER} 18873)
        set_tests_properties(rdofradio_e2e_mqttnet PROPERTIES TIMEOUT 60)
        if(RDOF_TIER3 AND RDOF_SIM)
            # no RF: a standby pair of Tier III boxes through a crash and a hung broker (tier3.md 6.2)
            add_test(NAME rdofradio_e2e_t3_standby COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_standby.sh
                     $<TARGET_FILE_DIR:rdofradio> ${MOSQUITTO_BROKER} 18874)
            set_tests_properties(rdofradio_e2e_t3_standby PROPERTIES TIMEOUT 120)
            # no RF: two sites on the MQTT network and each logged in to fakebm: a call plays once, setups go first
            # to the MQTT network
            add_test(NAME rdofradio_e2e_t3_bm_mqtt COMMAND sh ${RDOF_CLI}/../../host-tests/e2e_t3_bm_mqtt.sh
                     $<TARGET_FILE_DIR:rdofradio> ${MOSQUITTO_BROKER} 18875 47016)
            set_tests_properties(rdofradio_e2e_t3_bm_mqtt PROPERTIES TIMEOUT 90)
        endif()
    else()
        message(STATUS "no mosquitto broker (or rdofradio without MQTT): the MQTT network's end-to-end test is off")
    endif()
endif()

if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    target_link_options(rdofsdr PRIVATE -fsanitize=address,undefined)
    target_link_options(fakebm PRIVATE -fsanitize=address,undefined)
    if(TARGET fakemodem)
        target_link_options(fakemodem PRIVATE -fsanitize=address,undefined)
    endif()
    if(TARGET rdofchz)
        target_link_options(rdofchz PRIVATE -fsanitize=address,undefined)
    endif()
    if(TARGET rdofradio)
        target_link_options(rdofradio PRIVATE -fsanitize=address,undefined)
    endif()
endif()
