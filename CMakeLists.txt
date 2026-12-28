cmake_minimum_required(VERSION 3.20)
project(BriansHypervisor VERSION 0.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)

add_executable(bhv
    src/main.cpp
    src/core/memory.cpp
    src/core/loader.cpp
    src/core/smp.cpp
    src/devices/pl011_uart.cpp
    src/devices/virtio_blk.cpp
    src/backends/hvf_arm64.cpp
    src/backends/kvm_backend.cpp
)

target_include_directories(bhv PRIVATE include)
target_link_libraries(bhv PRIVATE Threads::Threads)

if(APPLE)
    target_link_libraries(bhv PRIVATE "-framework Hypervisor")
endif()
