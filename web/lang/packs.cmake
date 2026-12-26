# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# The web page's language packs, for the firmware (esp_idf/main/CMakeLists.txt) and the host tools
# (hostweb/CMakeLists.txt).
# A language is a catalog, <code>.json, in this folder. Only an image that carries one needs Python.
get_filename_component(i18n_py ${CMAKE_CURRENT_LIST_DIR}/../../tools/i18n.py ABSOLUTE)
set(RDOF_WEB_LANG_DIR ${CMAKE_CURRENT_LIST_DIR} CACHE INTERNAL "") # the functions' callers can be in another folder
set(RDOF_I18N_PY ${i18n_py} CACHE INTERNAL "")

# The catalogs that langs names, into out: "all" (each one in dir), "none" or empty, or codes ("zh es")
function(rdof_web_catalogs out langs dir)
    set(files)
    string(REGEX REPLACE "[ ,;]+" ";" langs "${langs}")
    if("${langs}" STREQUAL "all")
        file(GLOB files CONFIGURE_DEPENDS ${dir}/*.json)
    elseif(NOT "${langs}" STREQUAL "none")
        foreach(code ${langs})
            if(NOT EXISTS ${dir}/${code}.json)
                message(FATAL_ERROR "web page languages: no catalog ${dir}/${code}.json")
            endif()
            list(APPEND files ${dir}/${code}.json)
        endforeach()
        if(files)
            list(REMOVE_DUPLICATES files)
        endif()
    endif()
    set(${out} "${files}" PARENT_SCOPE)
endfunction()

# The page with the language picker (outdir/page.html) and the packs' C table (outdir/web_packs.c, rdof/webpacks.h)
function(rdof_web_packs python page outdir)
    file(MAKE_DIRECTORY ${outdir})
    add_custom_command(
        OUTPUT ${outdir}/page.html ${outdir}/web_packs.c
        COMMAND ${python} ${RDOF_I18N_PY} --build ${page} ${outdir}/page.html ${outdir}/web_packs.c ${ARGN}
        DEPENDS ${page} ${ARGN} ${RDOF_I18N_PY} ${RDOF_WEB_LANG_DIR}/pick.js ${RDOF_WEB_LANG_DIR}/run.js
        VERBATIM)
endfunction()
