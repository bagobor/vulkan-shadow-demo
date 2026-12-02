# vsd::render with no window at all: draws into a VkImage the program owns and
# reads it back. Needs no GLFW. ctest runs it (see the top-level CMakeLists);
# with no Vulkan device it exits 77 and is reported as skipped.
add_executable(vsd_offscreen main.cpp)
target_link_libraries(vsd_offscreen PRIVATE vsd::render)
vsd_warnings(vsd_offscreen)
