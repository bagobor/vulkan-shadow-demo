cmake_minimum_required(VERSION 3.21)
project(vulkan_shadow_demo LANGUAGES CXX)

# The demo program. The renderer it draws with is the library vsd::render,
# fetched from https://github.com/bagobor/vsd-render (cmake/VsdRender.cmake).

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
if(NOT glfw3_FOUND AND NOT TARGET glfw)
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

# Found here rather than inside the library's directory, so the target is
# visible to this one too; the library uses it when it exists.
find_package(nlohmann_json 3.11 QUIET)

# The library, with Dear ImGui fetched at its pin for the demo's panel, and
# the demo's assets folder for scene lookup from any working directory.
set(VSD_FETCH_IMGUI ON)
set(VSD_ASSET_DIR "${CMAKE_CURRENT_SOURCE_DIR}/assets")
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/VsdRender.cmake)
FetchContent_MakeAvailable(vsd_render)
FetchContent_GetProperties(imgui)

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

# Dear ImGui (fetched by vsd-render's cmake/Dependencies.cmake) ships no build
# system of its own, so the sources and the two backends this build needs are
# compiled here.
# Kept as its own target so its warnings do not have to satisfy this project's
# -Wall -Wextra.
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

# --------------------------------------------------------------------- program
add_executable(vulkan_shadow_demo
    src/main.cpp
    src/app.cpp)

target_link_libraries(vulkan_shadow_demo
    PRIVATE vsd::render glfw imgui nlohmann_json::nlohmann_json)
vsd_warnings(vulkan_shadow_demo)

# Validation layers default on for Debug builds only.
target_compile_definitions(vulkan_shadow_demo PRIVATE
    $<$<CONFIG:Debug>:DEMO_DEBUG=1>)
