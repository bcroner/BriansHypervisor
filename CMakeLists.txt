cmake_minimum_required(VERSION 3.20)
project(BriansHypervisor VERSION 1.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Coverage-guided fuzzing of the device models and file parsers (clang only).
option(BHV_FUZZ "Build the libFuzzer targets in tests/fuzz" OFF)
if(BHV_FUZZ)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "BHV_FUZZ needs clang: pass -DCMAKE_CXX_COMPILER=clang++")
    endif()
    add_compile_options(-g -O1 -fno-omit-frame-pointer
        -fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=undefined)
    add_link_options(-fsanitize=address,undefined)
endif()

# Everything except main() and the hypervisor backends, so the tests can link it
# on machines without virtualization support.
add_library(bhv_core STATIC
    src/core/boot_x86.cpp
    src/core/config.cpp
    src/core/fdt.cpp
    src/core/gdb_stub.cpp
    src/core/loader.cpp
    src/core/memory.cpp
    src/core/mmu.cpp
    src/core/smp.cpp
    src/core/snapshot.cpp
    src/devices/console.cpp
    src/devices/pl011_uart.cpp
    src/devices/uart16550.cpp
    src/devices/virtio_blk.cpp
    src/devices/virtio_gpu.cpp
    src/devices/virtio_input.cpp
    src/devices/virtio_mmio.cpp
    src/devices/virtio_net.cpp
)
target_include_directories(bhv_core PUBLIC include)
target_link_libraries(bhv_core PUBLIC Threads::Threads)
target_compile_options(bhv_core PUBLIC -Wall -Wextra)

set(SOURCES
    src/main.cpp
    src/core/vm.cpp
    src/backends/hvf_arm64.cpp
    src/backends/kvm_common.cpp
    src/backends/kvm_arm64.cpp
    src/backends/kvm_x86.cpp
)

if(APPLE)
    enable_language(OBJCXX)
    list(APPEND SOURCES src/devices/gui_macos.mm)
    set_source_files_properties(src/devices/gui_macos.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
endif()

add_executable(bhv ${SOURCES})
install(TARGETS bhv RUNTIME DESTINATION bin)

target_link_libraries(bhv PRIVATE bhv_core)
target_compile_definitions(bhv PRIVATE BHV_VERSION="${PROJECT_VERSION}")

if(APPLE)
    target_link_libraries(bhv PRIVATE
        "-framework Hypervisor"
        "-framework Cocoa"
        "-framework QuartzCore"
        "-Wl,-sectcreate,__TEXT,__info_plist,${CMAKE_SOURCE_DIR}/Info.plist"
    )

    set(APP_BUNDLE "${CMAKE_BINARY_DIR}/BriansHypervisor.app")
    add_custom_command(TARGET bhv POST_BUILD
        COMMAND codesign --entitlements "${CMAKE_SOURCE_DIR}/entitlements.plist" --force -s - "$<TARGET_FILE:bhv>"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${APP_BUNDLE}/Contents/MacOS"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:bhv>" "${APP_BUNDLE}/Contents/MacOS/bhv"
        COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_SOURCE_DIR}/Info.plist" "${APP_BUNDLE}/Contents/Info.plist"
        COMMAND codesign --entitlements "${CMAKE_SOURCE_DIR}/entitlements.plist" --force -s - "${APP_BUNDLE}"
        COMMENT "Packaging and codesigning BriansHypervisor.app with Hypervisor.framework entitlements"
    )
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(bhv_tests tests/unit_tests.cpp)
    target_link_libraries(bhv_tests PRIVATE bhv_core)
    add_test(NAME unit COMMAND bhv_tests)
endif()

if(BHV_FUZZ)
    foreach(target fuzz_guest fuzz_files)
        add_executable(${target} tests/fuzz/${target}.cpp)
        target_link_libraries(${target} PRIVATE bhv_core)
        target_link_options(${target} PRIVATE -fsanitize=fuzzer)
    endforeach()
endif()
