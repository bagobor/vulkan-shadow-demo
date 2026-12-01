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

# cgltf parses glTF 2.0 (and .glb) and nothing else - no glTF 1.0, no
# dependencies. It resolves image URIs and buffer views but decodes no pixels;
# stb_image below does that half.
FetchContent_Declare(cgltf_header
    URL "https://raw.githubusercontent.com/jkuhlmann/cgltf/v1.15/cgltf.h"
    URL_HASH "SHA256=e378a21c084bf1f288bb799de827bb26906efb024255f1ecf1705ea13f11c6ec"
    DOWNLOAD_NO_EXTRACT TRUE)
FetchContent_MakeAvailable(cgltf_header)
set(CGLTF_INCLUDE_DIR "${CMAKE_BINARY_DIR}/_deps/cgltf-include")
file(MAKE_DIRECTORY "${CGLTF_INCLUDE_DIR}")
file(COPY "${cgltf_header_SOURCE_DIR}/cgltf.h" DESTINATION "${CGLTF_INCLUDE_DIR}")
add_library(cgltf INTERFACE)
target_include_directories(cgltf INTERFACE "${CGLTF_INCLUDE_DIR}")

# stb_image decodes the PNG and JPEG a glTF file points at. Pinned to a commit
# rather than a tag because stb publishes no release tarballs; v2.30 is the
# version in that tree. Header-only, so one translation unit defines the
# implementation - see src/texture_loader.cpp.
FetchContent_Declare(stb_image_header
    URL "https://raw.githubusercontent.com/nothings/stb/f0569113c93ad095470c54bf34a17b36646bbbb5/stb_image.h"
    URL_HASH "SHA256=594c2fe35d49488b4382dbfaec8f98366defca819d916ac95becf3e75f4200b3"
    DOWNLOAD_NO_EXTRACT TRUE)
FetchContent_MakeAvailable(stb_image_header)
set(STB_INCLUDE_DIR "${CMAKE_BINARY_DIR}/_deps/stb-include")
file(MAKE_DIRECTORY "${STB_INCLUDE_DIR}")
file(COPY "${stb_image_header_SOURCE_DIR}/stb_image.h" DESTINATION "${STB_INCLUDE_DIR}")
add_library(stb_image INTERFACE)
target_include_directories(stb_image INTERFACE "${STB_INCLUDE_DIR}")

# The Khronos sample models the texture and variant paths are written against.
# Off by default, because they are 11 MB of third-party CC-BY assets; turned on,
# they land beside the committed model, which is where assets/scenes/textured.json
# and assets/scenes/variants.json look for them. Those two scenes are the only
# ones that need this - every other scene committed here runs without it - and
# both exit with a "no such file" on the placement if it is off.
option(VSD_SAMPLE_MODELS
       "Download the Khronos sample models the 'textured' and 'variants' scenes place"
       OFF)
if(VSD_SAMPLE_MODELS)
    # Pinned to a commit rather than to main. An asset repository publishes no
    # releases, and a hash pinned to a moving branch verifies nothing: it would
    # start failing the day upstream re-exports a model, which is precisely the
    # day the bytes should be looked at rather than trusted.
    set(VSD_SAMPLE_MODEL_COMMIT 90d7ede14c7e280af263824604b427a1ca02cb66)
    set(VSD_SAMPLE_MODEL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/assets/models/gltf")

    function(vsd_fetch_sample_model name sha256)
        # file(DOWNLOAD) with EXPECTED_HASH hashes what is already there and
        # skips the transfer when it matches, so this is a no-op on rebuilds.
        file(DOWNLOAD
            "https://raw.githubusercontent.com/KhronosGroup/glTF-Sample-Assets/${VSD_SAMPLE_MODEL_COMMIT}/Models/${name}/glTF-Binary/${name}.glb"
            "${VSD_SAMPLE_MODEL_DIR}/${name}.glb"
            EXPECTED_HASH "SHA256=${sha256}"
            TLS_VERIFY ON
            SHOW_PROGRESS)
    endfunction()

    vsd_fetch_sample_model(DamagedHelmet
        a1e3b04de97b11de564ce6e53b95f02954a297f0008183ac63a4f5974f6b32d8)
    vsd_fetch_sample_model(ChronographWatch
        8e875fcd83efb433afed9ef1c18b2c2b2e075e2bf48371cadfd2a3cf529f1aef)
endif()

# Dear ImGui, for the in-window controls. It ships no build system of its own,
# so the sources and the two backends it needs are compiled here. Kept as its
# own target so its warnings do not have to satisfy this project's -Wall -Wextra.
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.92.9
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(imgui)

add_library(imgui STATIC
    "${imgui_SOURCE_DIR}/imgui.cpp"
    "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp")
target_include_directories(imgui PUBLIC
    "${imgui_SOURCE_DIR}" "${imgui_SOURCE_DIR}/backends")
# Deliberately NO IMGUI_IMPL_VULKAN_NO_PROTOTYPES here. The backend tests it
# with #if defined(), so even defining it to 0 switches it to a function-pointer
# table that then has to be filled by ImGui_ImplVulkan_LoadFunctions - and if it
# is not, every Vulkan call in the backend is a null pointer. This project links
# the loader and calls the prototypes directly, like the rest of the code.
target_link_libraries(imgui PUBLIC Vulkan::Vulkan glfw)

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
    src/gltf_loader.cpp
    src/gltf_animation.cpp
    src/texture_loader.cpp
    src/shader_catalog.cpp
    src/camera.cpp
    src/picking.cpp
    src/renderer.cpp
    src/app.cpp)

add_dependencies(vulkan_shadow_demo shaders)

target_link_libraries(vulkan_shadow_demo
    PRIVATE Vulkan::Vulkan glfw glm::glm nlohmann_json::nlohmann_json imgui cgltf
            stb_image)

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

# ----------------------------------------------------------------------- tests
# CPU checks of the depth-of-field lens model against the real camera. Needs
# the Vulkan headers only, for vk_common.hpp.
enable_testing()
add_executable(dof_lens_check tests/dof_lens_check.cpp src/camera.cpp)
target_include_directories(dof_lens_check PRIVATE src)
target_link_libraries(dof_lens_check PRIVATE Vulkan::Vulkan glm::glm)
if(NOT MSVC)
    target_compile_options(dof_lens_check PRIVATE
        -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
endif()
add_test(NAME dof_lens COMMAND dof_lens_check)

# CPU checks of the --camera / --look-at start views: a fixed start stays put
# under a --frames run's empty input, faces its target, and is where R returns.
add_executable(camera_check tests/camera_check.cpp src/camera.cpp)
target_include_directories(camera_check PRIVATE src)
target_link_libraries(camera_check PRIVATE Vulkan::Vulkan glm::glm)
if(NOT MSVC)
    target_compile_options(camera_check PRIVATE
        -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
endif()
add_test(NAME camera COMMAND camera_check)

# CPU checks of animation sampling on keyframes a file controls: the loader
# refusing times the evaluator's binary search cannot survive, and the evaluator
# staying inside its arrays whatever it is handed. Writes its own glTF files, so
# unlike the two below it needs no download and always runs.
add_executable(animation_check tests/animation_check.cpp src/gltf_loader.cpp
               src/gltf_animation.cpp src/texture_loader.cpp)
target_include_directories(animation_check PRIVATE src)
target_link_libraries(animation_check PRIVATE Vulkan::Vulkan glm::glm cgltf stb_image)
if(NOT MSVC)
    target_compile_options(animation_check PRIVATE
        -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
endif()
add_test(NAME animation COMMAND animation_check)

# CPU checks of the material-variant switch. Needs the scene and loader layers,
# which between them want cgltf and stb_image, but no device: buildScene() and
# applySceneVariant() are pure CPU, which is what makes them testable at all.
add_executable(variant_check tests/variant_check.cpp src/scene.cpp src/gltf_loader.cpp
               src/gltf_animation.cpp src/texture_loader.cpp)
target_include_directories(variant_check PRIVATE src)
target_link_libraries(variant_check PRIVATE Vulkan::Vulkan glm::glm cgltf stb_image)
if(NOT MSVC)
    target_compile_options(variant_check PRIVATE
        -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
endif()
# The model half of the test needs the optional sample download. Without it the
# binary exits 77 and ctest reports the test SKIPPED rather than Passed - which
# matters more than it looks: buildScene() is reached only through that half, so
# on a default clone a plain green tick here would claim coverage of the variant
# tables and the batch scope that nothing actually ran.
add_test(NAME variants COMMAND variant_check
         "${CMAKE_CURRENT_SOURCE_DIR}/assets/models/gltf/ChronographWatch.glb")
set_tests_properties(variants PROPERTIES SKIP_RETURN_CODE 77)

# CPU checks of the shadow self-transmittance invariant across a frame. The
# scene layer keeps a transparent instance and its shadow-pass twin in step;
# what can still skew them is the order one frame reads the two arrays back in,
# and publishFrameInstances() is that order with no device attached - it takes
# raw InstanceData* destinations, which are the renderer's mapped buffers in the
# demo and plain vectors here. Same sources as variant_check, same optional
# model half.
add_executable(shadow_twin_check tests/shadow_twin_check.cpp src/scene.cpp
               src/gltf_loader.cpp src/gltf_animation.cpp src/texture_loader.cpp)
target_include_directories(shadow_twin_check PRIVATE src)
target_link_libraries(shadow_twin_check PRIVATE Vulkan::Vulkan glm::glm cgltf stb_image)
if(NOT MSVC)
    target_compile_options(shadow_twin_check PRIVATE
        -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
endif()
# Same optional half, same 77. The hand-built vehicle carries the invariant on
# every machine, so this one still checks something real without the download -
# but it never reaches buildScene either, so the run is reported as skipped.
add_test(NAME shadow_twins COMMAND shadow_twin_check
         "${CMAKE_CURRENT_SOURCE_DIR}/assets/models/gltf/ChronographWatch.glb")
set_tests_properties(shadow_twins PROPERTIES SKIP_RETURN_CODE 77)
