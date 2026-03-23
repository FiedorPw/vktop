cmake_minimum_required(VERSION 3.16)
project(vktop C)

set(CMAKE_C_STANDARD 11)

find_package(Vulkan REQUIRED)

add_executable(vktop vktop.c)
target_link_libraries(vktop PRIVATE Vulkan::Vulkan)

install(TARGETS vktop RUNTIME DESTINATION bin)
