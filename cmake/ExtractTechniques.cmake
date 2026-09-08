# Extracts [[technique(...)]] annotations from a .slang file into a manifest
# consumed by src/shader_catalog.cpp.
#
# Run with:  cmake -DSLANG_SOURCE=<in.slang> -DMANIFEST_OUT=<out.techniques>
#                  -P cmake/ExtractTechniques.cmake
#
# Slang has no user-defined attribute mechanism that reaches SPIR-V or its
# reflection JSON, so the annotation has to be read from the source. slangc
# treats [[technique(...)]] as an unknown attribute; the build disables that
# warning, so this script also validates every [[...]] attribute against a
# whitelist - otherwise a typo like [[vk::bindng(0)]] would be silently ignored
# by both slangc and this script.
#
# Output lines: <entryPoint> <technique> [<technique>...]
# Stage and existence come from the compiled module, not from here.

if(NOT SLANG_SOURCE OR NOT MANIFEST_OUT)
    message(FATAL_ERROR "SLANG_SOURCE and MANIFEST_OUT must both be set")
endif()

file(READ "${SLANG_SOURCE}" CONTENT)

# Drop comments first, so annotations discussed in prose are not extracted.
string(REGEX REPLACE "/\\*([^*]|\\*[^/])*\\*/" "" CONTENT "${CONTENT}")
string(REGEX REPLACE "//[^\n]*" "" CONTENT "${CONTENT}")

# CMake treats a token starting with "[[" as bracket-argument syntax, which
# mangles list items, so swap the brackets for markers before matching.
string(REPLACE "[[" "@OPEN@" CONTENT "${CONTENT}")
string(REPLACE "]]" "@CLOSE@" CONTENT "${CONTENT}")

# ---------------------------------------------------------------- validation
set(ALLOWED_ATTRIBUTES "technique" "vk::binding" "vk::location" "vk::push_constant"
                       "vk::offset" "vk::input_attachment_index" "vk::constant_id")
string(REGEX MATCHALL "@OPEN@[ \t]*[A-Za-z_][A-Za-z0-9_:]*" FOUND_ATTRIBUTES "${CONTENT}")
foreach(RAW IN LISTS FOUND_ATTRIBUTES)
    string(REGEX REPLACE "^@OPEN@[ \t]*" "" NAME "${RAW}")
    list(FIND ALLOWED_ATTRIBUTES "${NAME}" INDEX)
    if(INDEX EQUAL -1)
        message(FATAL_ERROR
            "${SLANG_SOURCE}: unknown [[${NAME}]] attribute.\n"
            "slangc silently ignores unknown attributes here, so this is rejected at "
            "build time instead. Allowed: ${ALLOWED_ATTRIBUTES}")
    endif()
endforeach()

# ---------------------------------------------------------------- extraction
# Each match runs from the annotation up to the start of the function body.
string(REGEX MATCHALL "@OPEN@[ \t]*technique[ \t]*\\([^)]*\\)[ \t]*@CLOSE@[^{]*"
       ANNOTATIONS "${CONTENT}")

set(LINES "")
foreach(BLOCK IN LISTS ANNOTATIONS)
    # The quoted technique names.
    string(REGEX MATCH "technique[ \t]*\\(([^)]*)\\)" _ "${BLOCK}")
    set(ARGUMENTS "${CMAKE_MATCH_1}")
    string(REGEX MATCHALL "\"([^\"]+)\"" QUOTED "${ARGUMENTS}")
    set(TECHNIQUES "")
    foreach(ITEM IN LISTS QUOTED)
        string(REGEX REPLACE "\"" "" ITEM "${ITEM}")
        list(APPEND TECHNIQUES "${ITEM}")
    endforeach()
    if(NOT TECHNIQUES)
        message(FATAL_ERROR "${SLANG_SOURCE}: [[technique(...)]] with no technique names")
    endif()

    # The annotated entry point: the first call-shaped token after the
    # annotation that is not another attribute.
    string(REGEX REPLACE "^@OPEN@[ \t]*technique[ \t]*\\([^)]*\\)[ \t]*@CLOSE@" ""
           TAIL "${BLOCK}")
    string(REGEX MATCHALL "[A-Za-z_][A-Za-z0-9_]*[ \t\r\n]*\\(" CALLS "${TAIL}")
    set(ENTRY_POINT "")
    foreach(CALL IN LISTS CALLS)
        string(REGEX REPLACE "[ \t\r\n]*\\($" "" CANDIDATE "${CALL}")
        if(NOT CANDIDATE MATCHES "^(shader|numthreads|technique|binding|location|push_constant)$")
            set(ENTRY_POINT "${CANDIDATE}")
            break()
        endif()
    endforeach()
    if(NOT ENTRY_POINT)
        message(FATAL_ERROR
            "${SLANG_SOURCE}: could not find the entry point following "
            "[[technique(${ARGUMENTS})]]")
    endif()

    string(REPLACE ";" " " TECHNIQUE_TEXT "${TECHNIQUES}")
    list(APPEND LINES "${ENTRY_POINT} ${TECHNIQUE_TEXT}")
endforeach()

if(NOT LINES)
    message(FATAL_ERROR "${SLANG_SOURCE}: no [[technique(...)]] annotations found")
endif()

get_filename_component(SOURCE_NAME "${SLANG_SOURCE}" NAME)
set(TEXT "# generated from ${SOURCE_NAME} - do not edit\n")
foreach(LINE IN LISTS LINES)
    string(APPEND TEXT "${LINE}\n")
endforeach()
file(WRITE "${MANIFEST_OUT}" "${TEXT}")
