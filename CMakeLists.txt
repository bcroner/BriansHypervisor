cmake_minimum_required(VERSION 3.20)
project(BriansHypervisor VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(bhv
    src/main.cpp
    src/core/memory.cpp
    src/backends/hvf_arm64.cpp
)

target_include_directories(bhv PRIVATE include)

if(APPLE)
    target_link_libraries(bhv PRIVATE "-framework Hypervisor")
endif()
