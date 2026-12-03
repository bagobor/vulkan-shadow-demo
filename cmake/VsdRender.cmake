# vsd::render, the renderer this demo draws with, from its own repository
# (https://github.com/bagobor/vsd-render). Shared by the Vulkan build (the root
# CMakeLists.txt) and the browser build (web/CMakeLists.txt), so both use the
# same commit.
#
# To work on the library and the demo together, point the build at a local
# checkout instead:
#     cmake -S . -B build -DFETCHCONTENT_SOURCE_DIR_VSD_RENDER=../vsd-render
include(FetchContent)
FetchContent_Declare(vsd_render
    GIT_REPOSITORY https://github.com/bagobor/vsd-render.git
    GIT_TAG        7bbd69c9f21748fc1997aa58e41c73880e908a81
    ${VSD_RENDER_FETCH_OPTIONS})
