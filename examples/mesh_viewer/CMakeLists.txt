# A program that uses vsd::render and nothing else from this repository. In
# another project the same three lines work after
#     add_subdirectory(path/to/vulkan-shadow-demo)   # or FetchContent
add_executable(vsd_mesh_viewer main.cpp)
target_link_libraries(vsd_mesh_viewer PRIVATE vsd::render glfw)
vsd_warnings(vsd_mesh_viewer)
