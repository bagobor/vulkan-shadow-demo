# Header-only and source dependencies shared by the Vulkan build (the root
# CMakeLists.txt) and the browser build (web/CMakeLists.txt), so both pin the
# same versions. Expects FetchContent to be included already.

include(FetchContent)

# Scene files are JSON; nlohmann/json is a single header.
# A parent project may already have the target (add_subdirectory or
# FetchContent of nlohmann/json); defining it again would be an error.
if(NOT TARGET nlohmann_json::nlohmann_json)
    find_package(nlohmann_json 3.11 QUIET)
endif()
if(NOT TARGET nlohmann_json::nlohmann_json AND NOT nlohmann_json_FOUND)
    message(STATUS "nlohmann_json not found locally - fetching the single header")
    FetchContent_Declare(nlohmann_json_header
        URL "https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp"
        URL_HASH "SHA256=9bea4c8066ef4a1c206b2be5a36302f8926f7fdc6087af5d20b417d0cf103ea6"
        DOWNLOAD_NO_EXTRACT TRUE)
    FetchContent_MakeAvailable(nlohmann_json_header)
    # The release asset is a bare json.hpp, but the canonical include path is
    # <nlohmann/json.hpp>, so stage it under a matching directory.
    set(NLOHMANN_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/_deps/nlohmann-include")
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
set(CGLTF_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/_deps/cgltf-include")
file(MAKE_DIRECTORY "${CGLTF_INCLUDE_DIR}")
file(COPY "${cgltf_header_SOURCE_DIR}/cgltf.h" DESTINATION "${CGLTF_INCLUDE_DIR}")
if(NOT TARGET cgltf)
add_library(cgltf INTERFACE)
target_include_directories(cgltf INTERFACE "${CGLTF_INCLUDE_DIR}")
endif()

# stb_image decodes the PNG and JPEG a glTF file points at. Pinned to a commit
# rather than a tag because stb publishes no release tarballs; v2.30 is the
# version in that tree. Header-only, so one translation unit defines the
# implementation - see src/texture_loader.cpp.
FetchContent_Declare(stb_image_header
    URL "https://raw.githubusercontent.com/nothings/stb/f0569113c93ad095470c54bf34a17b36646bbbb5/stb_image.h"
    URL_HASH "SHA256=594c2fe35d49488b4382dbfaec8f98366defca819d916ac95becf3e75f4200b3"
    DOWNLOAD_NO_EXTRACT TRUE)
FetchContent_MakeAvailable(stb_image_header)
set(STB_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/_deps/stb-include")
file(MAKE_DIRECTORY "${STB_INCLUDE_DIR}")
file(COPY "${stb_image_header_SOURCE_DIR}/stb_image.h" DESTINATION "${STB_INCLUDE_DIR}")
if(NOT TARGET stb_image)
add_library(stb_image INTERFACE)
target_include_directories(stb_image INTERFACE "${STB_INCLUDE_DIR}")
endif()

# cpp-props-nonintrusive describes the library's types - names, ranges, help
# text - so a UI, a console or a settings file can list and edit them without
# code per type (src/vsd/properties.hpp). One header, C++17.
if(NOT TARGET props::props)
FetchContent_Declare(props
    GIT_REPOSITORY https://github.com/bagobor/cpp-props-nonintrusive.git
    GIT_TAG e36e7338137486b97c3477485be4bc2e7aa8c396)
FetchContent_MakeAvailable(props)
endif()

# meshoptimizer reorders every mesh for the GPU's vertex cache and fetch when
# the scene is built (src/vsd/scene.cpp). Pinned to the v1.3 release commit.
if(NOT TARGET meshoptimizer)
set(MESHOPT_BUILD_DEMO OFF CACHE BOOL "" FORCE)
set(MESHOPT_BUILD_GLTFPACK OFF CACHE BOOL "" FORCE)
set(MESHOPT_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(meshoptimizer
    GIT_REPOSITORY https://github.com/zeux/meshoptimizer.git
    GIT_TAG 9e1f07b159d3cb777f1c67ed31fc11fd117986f4)
FetchContent_MakeAvailable(meshoptimizer)
endif()

# Dear ImGui, for the in-window controls. It ships no build system of its own,
# so each build compiles the sources and the backends it needs itself.
# Only the demo's panel uses it. Callers that need it leave VSD_FETCH_IMGUI
# unset (the web build) or set it on.
if(NOT DEFINED VSD_FETCH_IMGUI OR VSD_FETCH_IMGUI)
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.92.9
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(imgui)
endif()
