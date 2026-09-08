cmake_minimum_required(VERSION 3.20)
project(vulkan_shadow_demo LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ---------------------------------------------------------------- dependencies
find_package(Vulkan REQUIRED)

include(FetchContent)

find_package(glfw3 3.3 QUIET)
if(NOT glfw3_FOUND)
    message(STATUS "glfw3 not found locally - fetching it")
    set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(glfw
        GIT_REPOSITORY https://github.com/glfw/glfw.git
        GIT_TAG 3.4
        GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(glfw)
endif()

# Scene files are JSON; nlohmann/json is a single header.
find_package(nlohmann_json 3.11 QUIET)
if(NOT nlohmann_json_FOUND)
    message(STATUS "nlohmann_json not found locally - fetching the single header")
    FetchContent_Declare(nlohmann_json_header
        URL "https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp"
        URL_HASH "SHA256=9bea4c8066ef4a1c206b2be5a36302f8926f7fdc6087af5d20b417d0cf103ea6"
        DOWNLOAD_NO_EXTRACT TRUE)
    FetchContent_MakeAvailable(nlohmann_json_header)
    # The release asset is a bare json.hpp, but the canonical include path is
    # <nlohmann/json.hpp>, so stage it under a matching directory.
    set(NLOHMANN_INCLUDE_DIR "${CMAKE_BINARY_DIR}/_deps/nlohmann-include")
    file(MAKE_DIRECTORY "${NLOHMANN_INCLUDE_DIR}/nlohmann")
    file(COPY "${nlohmann_json_header_SOURCE_DIR}/json.hpp"
         DESTINATION "${NLOHMANN_INCLUDE_DIR}/nlohmann")
    add_library(nlohmann_json INTERFACE)
    add_library(nlohmann_json::nlohmann_json ALIAS nlohmann_json)
    target_include_directories(nlohmann_json INTERFACE "${NLOHMANN_INCLUDE_DIR}")
endif()

find_package(glm CONFIG QUIET)
if(NOT glm_FOUND)
    message(STATUS "glm not found locally - fetching it")
    FetchContent_Declare(glm
        GIT_REPOSITORY https://github.com/g-truc/glm.git
        GIT_TAG 1.0.1
        GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(glm)
endif()

# ------------------------------------------------------------ shader compiling
# Shaders are written in Slang (https://github.com/shader-slang/slang) and
# compiled to SPIR-V. Each .slang file holds both its vertex and fragment entry
# point and emits a single SPIR-V module containing both.
set(SLANG_VERSION "2026.17" CACHE STRING "Slang release to fetch when slangc is not installed")

find_program(SLANGC_EXE
    NAMES slangc
    HINTS "$ENV{SLANG_ROOT}/bin" "$ENV{VULKAN_SDK}/bin"
    DOC "Path to the Slang compiler")

if(NOT SLANGC_EXE)
    # Work out which prebuilt archive matches this host.
    set(SLANG_ARCHIVE_EXT "tar.gz")
    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        set(SLANG_PLATFORM "macos")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(SLANG_PLATFORM "linux")
    elseif(WIN32)
        set(SLANG_PLATFORM "windows")
        set(SLANG_ARCHIVE_EXT "zip")
    endif()

    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
        set(SLANG_ARCH "aarch64")
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
        set(SLANG_ARCH "x86_64")
    endif()

    if(NOT SLANG_PLATFORM OR NOT SLANG_ARCH)
        message(FATAL_ERROR
            "slangc not found and there is no prebuilt Slang release for "
            "${CMAKE_SYSTEM_NAME}/${CMAKE_SYSTEM_PROCESSOR}.\n"
            "Install Slang from https://github.com/shader-slang/slang/releases and either "
            "put slangc on PATH or set SLANG_ROOT.")
    endif()

    set(SLANG_ASSET "slang-${SLANG_VERSION}-${SLANG_PLATFORM}-${SLANG_ARCH}.${SLANG_ARCHIVE_EXT}")
    # Known-good digests for the pinned release; other hosts download unverified.
    set(SLANG_SHA256_macos_aarch64 "9c374eccbf268768d68c1374e3519771c4d4a0992a2680e901bee72d5f000dd5")
    set(SLANG_EXPECTED_SHA "${SLANG_SHA256_${SLANG_PLATFORM}_${SLANG_ARCH}}")

    message(STATUS "slangc not found - fetching ${SLANG_ASSET}")
    if(SLANG_EXPECTED_SHA)
        FetchContent_Declare(slang_binaries
            URL "https://github.com/shader-slang/slang/releases/download/v${SLANG_VERSION}/${SLANG_ASSET}"
            URL_HASH "SHA256=${SLANG_EXPECTED_SHA}")
    else()
        message(WARNING "No pinned SHA256 for ${SLANG_PLATFORM}-${SLANG_ARCH}; downloading unverified.")
        FetchContent_Declare(slang_binaries
            URL "https://github.com/shader-slang/slang/releases/download/v${SLANG_VERSION}/${SLANG_ASSET}")
    endif()
    FetchContent_MakeAvailable(slang_binaries)

    find_program(SLANGC_EXE
        NAMES slangc
        PATHS "${slang_binaries_SOURCE_DIR}/bin"
        NO_DEFAULT_PATH
        REQUIRED)
endif()

message(STATUS "Using Slang compiler: ${SLANGC_EXE}")

set(SHADER_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
file(MAKE_DIRECTORY "${SHADER_OUT_DIR}")

set(SLANGC_FLAGS
    -target spirv
    -profile spirv_1_3
    -matrix-layout-column-major
    -fvk-use-entrypoint-name
    # [[technique(...)]] is not a Slang attribute; cmake/ExtractTechniques.cmake
    # reads it and validates every [[...]] attribute in its place.
    -warnings-disable 31000
    -O2)

# Compiles one .slang file to <out_name>.spv, plus the <out_name>.techniques
# manifest extracted from its [[technique(...)]] annotations. Extra arguments
# are passed to slangc, which is how the no-multiview variant is produced.
macro(add_slang_shader OUT_NAME SRC_NAME)
    set(_spv "${SHADER_OUT_DIR}/${OUT_NAME}.spv")
    set(_manifest "${SHADER_OUT_DIR}/${OUT_NAME}.techniques")
    set(_src "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${SRC_NAME}")
    set(_extractor "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ExtractTechniques.cmake")
    add_custom_command(
        OUTPUT ${_spv}
        COMMAND ${SLANGC_EXE} ${_src} ${SLANGC_FLAGS} ${ARGN} -o ${_spv}
        DEPENDS ${_src}
        COMMENT "slangc ${SRC_NAME} -> ${OUT_NAME}.spv"
        VERBATIM)
    add_custom_command(
        OUTPUT ${_manifest}
        COMMAND ${CMAKE_COMMAND} -DSLANG_SOURCE=${_src} -DMANIFEST_OUT=${_manifest}
                -P ${_extractor}
        DEPENDS ${_src} ${_extractor}
        COMMENT "techniques ${SRC_NAME} -> ${OUT_NAME}.techniques"
        VERBATIM)
    list(APPEND SPV_FILES ${_spv} ${_manifest})
endmacro()

# Both rendering techniques live in one .slang file with five entry points.
set(SPV_FILES "")
add_slang_shader(demo demo.slang)
# Same source without the SV_ViewID entry point, for devices lacking multiview.
add_slang_shader(demo_single demo.slang -DVSD_NO_MULTIVIEW)

add_custom_target(shaders DEPENDS ${SPV_FILES})

# --------------------------------------------------------------------- program
add_executable(vulkan_shadow_demo
    src/main.cpp
    src/device.cpp
    src/swapchain.cpp
    src/scene.cpp
    src/scene_file.cpp
    src/shader_catalog.cpp
    src/camera.cpp
    src/renderer.cpp
    src/app.cpp)

add_dependencies(vulkan_shadow_demo shaders)

target_link_libraries(vulkan_shadow_demo
    PRIVATE Vulkan::Vulkan glfw glm::glm nlohmann_json::nlohmann_json)

target_compile_definitions(vulkan_shadow_demo PRIVATE
    SHADER_BUILD_DIR="${SHADER_OUT_DIR}"
    ASSET_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets")

if(MSVC)
    target_compile_options(vulkan_shadow_demo PRIVATE /W4)
else()
    # Vulkan structs are brace-initialised with just sType; the rest is zeroed.
    target_compile_options(vulkan_shadow_demo PRIVATE
        -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
endif()

# Validation layers default on for Debug builds only.
target_compile_definitions(vulkan_shadow_demo PRIVATE
    $<$<CONFIG:Debug>:DEMO_DEBUG=1>)
