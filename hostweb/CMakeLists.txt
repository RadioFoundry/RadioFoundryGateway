# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# rdof_hostweb: the firmware's web page and status API for a host tool (POSIX sockets and pthreads). A static
# library for the host build only; the firmware has its own server. The page and the scripts it loads are the
# firmware's files, embedded at build time (embed.cmake), not copies. RDOF_WEB_LANGS: the page's language packs.
find_package(Threads REQUIRED)
set(RDOF_HOSTWEB_ROOT ${CMAKE_CURRENT_LIST_DIR}/..)
set(RDOF_HOSTWEB_DIR ${CMAKE_CURRENT_LIST_DIR} CACHE INTERNAL "") # for a call from another folder
set(RDOF_WEB_LANGS "all" CACHE STRING
    "The web page's languages besides English: all, none, or codes (\"zh es\"; docs/translating.md)")
include(${RDOF_HOSTWEB_ROOT}/esp_idf/main/web/lang/packs.cmake)

# The library as target, its page with the packs of langs, from the catalogs in lang_dir. Its files go in
# <binary dir>/<target>. (host-tests/web.cmake makes two more, for the tests.)
function(rdof_hostweb_library target langs lang_dir)
    set(root ${RDOF_HOSTWEB_DIR}/..)
    set(out ${CMAKE_CURRENT_BINARY_DIR}/${target})
    file(MAKE_DIRECTORY ${out})
    set(page ${root}/esp_idf/main/web/index.html)
    set(srcs ${RDOF_HOSTWEB_DIR}/src/hostweb.c ${out}/hostweb_assets.c)
    rdof_web_catalogs(catalogs "${langs}" ${lang_dir})
    if(catalogs)
        find_program(RDOF_PYTHON3 python3)
        if(NOT RDOF_PYTHON3)
            message(FATAL_ERROR "the web page's language packs need python3 (-DRDOF_WEB_LANGS=none: English only)")
        endif()
        rdof_web_packs(${RDOF_PYTHON3} ${page} ${out} ${catalogs})
        set(page ${out}/page.html)
        list(APPEND srcs ${out}/web_packs.c)
    endif()
    set(js netclock wifilist)
    set(files "/=${page}")
    set(deps ${page})
    foreach(c ${js})
        list(APPEND files "/${c}.js=${root}/components/${c}/web/${c}.js")
        list(APPEND deps ${root}/components/${c}/web/${c}.js)
    endforeach()
    add_custom_command(
        OUTPUT ${out}/hostweb_assets.c
        COMMAND ${CMAKE_COMMAND} "-DOUT=${out}/hostweb_assets.c" "-DFILES=${files}" -P ${RDOF_HOSTWEB_DIR}/embed.cmake
        DEPENDS ${deps} ${RDOF_HOSTWEB_DIR}/embed.cmake
        VERBATIM)
    add_library(${target} STATIC ${srcs})
    target_include_directories(${target} PUBLIC ${RDOF_HOSTWEB_DIR}/include PRIVATE ${RDOF_HOSTWEB_DIR}/src)
    target_link_libraries(${target} PUBLIC rdof_common Threads::Threads)
    set_target_properties(${target} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(${target} PRIVATE -Wall -Wno-unused-parameter)
    target_compile_definitions(${target} PRIVATE _POSIX_C_SOURCE=200809L _DARWIN_C_SOURCE _DEFAULT_SOURCE)
    if(catalogs)
        target_compile_definitions(${target} PUBLIC RDOF_WEB_PACKS=1)
    endif()
    if(RDOF_SANITIZE AND NOT CMAKE_C_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    endif()
endfunction()

rdof_hostweb_library(rdof_hostweb "${RDOF_WEB_LANGS}" ${RDOF_WEB_LANG_DIR})
