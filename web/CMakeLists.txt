# The browser build: the same demo over WebGPU, compiled with Emscripten.
#
#   emcmake cmake -S web -B build-web -G Ninja
#   cmake --build build-web
#   scripts/serve-web.py            (add --https --lan for other devices)
#
# The output in build-web/site is a static page: index.html, demo.js,
# demo.wasm and demo.data (scene files, the committed model and the WGSL).
# The Khronos sample models are not packed in; the page downloads the ones a
# scene places, from the same pinned upstream commit the native build uses.
cmake_minimum_required(VERSION 3.20)
project(vulkan_shadow_demo_web LANGUAGES CXX)

if(NOT EMSCRIPTEN)
    message(FATAL_ERROR "web/ is the Emscripten build: configure it with emcmake cmake")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(VSD_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
include(FetchContent)

# The renderer's sources, at the commit the native build pins. Only the CPU
# side (scene, glTF, picking, properties) and the shader are compiled here; the
# SOURCE_SUBDIR names a folder with no CMakeLists.txt, so fetching it adds no
# project - the library's own build needs find_package(Vulkan), which the web
# has no loader for.
set(VSD_RENDER_FETCH_OPTIONS SOURCE_SUBDIR source-only)
include(${VSD_ROOT}/cmake/VsdRender.cmake)
FetchContent_MakeAvailable(vsd_render)
set(VSD_LIB "${vsd_render_SOURCE_DIR}")
include(${VSD_LIB}/cmake/Dependencies.cmake)
include(${VSD_LIB}/cmake/Slang.cmake)

# The shared headers are written against Vulkan's types (VkExtent2D, VkFormat,
# the vertex attribute table), never its functions, so the headers alone do.
FetchContent_Declare(vulkan_headers
    GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
    GIT_TAG v1.4.369
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(vulkan_headers)

# Both ports provide headers, so they are compile flags as well as link flags.
set(VSD_PORTS --use-port=emdawnwebgpu --use-port=contrib.glfw3)

add_library(imgui_web STATIC
    "${imgui_SOURCE_DIR}/imgui.cpp"
    "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_wgpu.cpp")
target_include_directories(imgui_web PUBLIC "${imgui_SOURCE_DIR}" "${imgui_SOURCE_DIR}/backends")
target_compile_options(imgui_web PUBLIC ${VSD_PORTS} -fwasm-exceptions)

# ------------------------------------------------------------ shaders -> WGSL
# One WGSL file per entry point: WGSL has no multi-entry modules with
# per-entry resource sets the way SPIR-V does, and slangc's WGSL for one entry
# declares only what that entry reaches. VSD_WEB flips clip-space y (WebGPU's
# framebuffer is y-down where Vulkan's is y-up after its viewport) and drops
# the extended gather the Vulkan build asks for.
set(VSD_WGSL_ENTRIES
    shadowVertexMain shadowFragmentMain
    shadowXmitVertexMain shadowXmitFragmentMain
    shadowXmitFrostVertexMain shadowXmitFrostFragmentMain
    sceneVertexMain sceneFragmentMain
    sceneRefractVertexMain sceneRefractFragmentMain
    tonemapVertexMain tonemapFragmentMain
    tonemapDofSingleMain tonemapDofMsMain
    dofPrefilterSingleMain dofPrefilterMsMain
    dofTileRowsMain dofTileMaxMain dofGatherMain dofFillMain)

set(VSD_SITE_DIR "${CMAKE_CURRENT_BINARY_DIR}/site")
set(VSD_WGSL_DIR "${CMAKE_CURRENT_BINARY_DIR}/wgsl")
file(MAKE_DIRECTORY "${VSD_WGSL_DIR}" "${VSD_SITE_DIR}")
set(VSD_SHADER_SOURCE "${VSD_LIB}/shaders/vsd.slang")
set(VSD_WGSL_FILES "")
foreach(entry IN LISTS VSD_WGSL_ENTRIES)
    set(out "${VSD_WGSL_DIR}/${entry}.wgsl")
    add_custom_command(
        OUTPUT "${out}"
        COMMAND ${SLANGC_EXE} "${VSD_SHADER_SOURCE}" -target wgsl -entry ${entry}
                -DVSD_WEB -DVSD_NO_MULTIVIEW -matrix-layout-column-major
                -warnings-disable 31000,39001 -O2 -o "${out}"
        DEPENDS "${VSD_SHADER_SOURCE}"
        COMMENT "slangc ${entry} -> ${entry}.wgsl"
        VERBATIM)
    list(APPEND VSD_WGSL_FILES "${out}")
endforeach()
add_custom_target(wgsl DEPENDS ${VSD_WGSL_FILES})

# --------------------------------------------------------------------- program
add_executable(demo
    "${VSD_ROOT}/src/main.cpp"
    "${VSD_ROOT}/src/app.cpp"
    "${VSD_LIB}/src/vsd/camera.cpp"
    "${VSD_LIB}/src/vsd/picking.cpp"
    "${VSD_LIB}/src/vsd/scene.cpp"
    "${VSD_LIB}/src/vsd/scene_file.cpp"
    "${VSD_LIB}/src/vsd/gltf_loader.cpp"
    "${VSD_LIB}/src/vsd/gltf_animation.cpp"
    "${VSD_LIB}/src/vsd/texture_loader.cpp"
    "${VSD_LIB}/src/vsd/properties.cpp"
    "${VSD_ROOT}/src/web/web_gpu.cpp"
    "${VSD_ROOT}/src/web/web_renderer.cpp")
add_dependencies(demo wgsl)
target_include_directories(demo PRIVATE "${VSD_ROOT}/src" "${VSD_LIB}/src")
target_link_libraries(demo PRIVATE
    imgui_web Vulkan::Headers glm::glm props::props nlohmann_json::nlohmann_json cgltf stb_image
    meshoptimizer)
# The page mounts the assets at /assets (see the --preload-file lines below).
target_compile_definitions(demo PRIVATE ASSET_SOURCE_DIR="/assets")
target_compile_options(demo PRIVATE ${VSD_PORTS} -fwasm-exceptions
    -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
    # glm 1.0.1's half-float code, not ours.
    -Wno-unsequenced-volatile)

# Everything under assets/ except the downloaded Khronos models, which the
# page fetches per scene into the same place in the virtual file system.
# SHELL: keeps each pair together; CMake would otherwise de-duplicate the
# repeated --preload-file.
set(VSD_PRELOAD
    "SHELL:--preload-file ${VSD_ROOT}/assets/scenes@/assets/scenes"
    "SHELL:--preload-file ${VSD_ROOT}/assets/models/monument.gltf@/assets/models/monument.gltf"
    "SHELL:--preload-file ${VSD_WGSL_DIR}@/shaders")
target_link_options(demo PRIVATE
    ${VSD_PORTS}
    -fwasm-exceptions
    -sALLOW_MEMORY_GROWTH=1
    -sMAXIMUM_MEMORY=4GB
    -sSTACK_SIZE=1MB
    -sENVIRONMENT=web
    -sEXPORTED_RUNTIME_METHODS=FS,addRunDependency,removeRunDependency
    ${VSD_PRELOAD})
set_target_properties(demo PROPERTIES
    SUFFIX ".js"
    RUNTIME_OUTPUT_DIRECTORY "${VSD_SITE_DIR}"
    # Preloaded files are packed at link time: relink when any of them change.
    LINK_DEPENDS "${VSD_WGSL_FILES}")

# The scene picker's list, and the scene files themselves, which the page
# reads to find the sample models a scene places before the demo starts.
# Profiling scenes go last.
file(GLOB VSD_SCENE_FILES "${VSD_ROOT}/assets/scenes/*.json")
list(SORT VSD_SCENE_FILES)
set(VSD_SCENE_ENTRIES "")
set(VSD_PERF_ENTRIES "")
foreach(path IN LISTS VSD_SCENE_FILES)
    get_filename_component(file "${path}" NAME_WE)
    file(READ "${path}" contents)
    string(JSON name ERROR_VARIABLE no_name GET "${contents}" name)
    if(no_name)
        set(name "${file}")
    endif()
    string(REPLACE "\"" "\\\"" name "${name}")
    set(entry "{\"file\": \"${file}\", \"name\": \"${name}\"}")
    if(file MATCHES "^perf-")
        list(APPEND VSD_PERF_ENTRIES "${entry}")
    else()
        list(APPEND VSD_SCENE_ENTRIES "${entry}")
    endif()
endforeach()
list(APPEND VSD_SCENE_ENTRIES ${VSD_PERF_ENTRIES})
list(JOIN VSD_SCENE_ENTRIES ",\n  " VSD_SCENE_JSON)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/scene-index.json" "[\n  ${VSD_SCENE_JSON}\n]\n")

# The page around the canvas. A target of its own, so an edit to the page
# reaches the site without a relink.
add_custom_target(site ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${VSD_ROOT}/assets/scenes" "${VSD_SITE_DIR}/scenes"
    COMMAND ${CMAKE_COMMAND} -E copy
            "${CMAKE_CURRENT_BINARY_DIR}/scene-index.json" "${VSD_SITE_DIR}/scenes/index.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/index.html" "${VSD_SITE_DIR}/index.html"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/demo-page.js" "${VSD_SITE_DIR}/demo-page.js"
    VERBATIM)
add_dependencies(site demo)
