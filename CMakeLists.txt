cmake_minimum_required(VERSION 3.20)
project(BriansHypervisor VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)

set(SOURCES
    src/main.cpp
    src/core/memory.cpp
    src/core/loader.cpp
    src/core/smp.cpp
    src/core/fdt.cpp
    src/core/snapshot.cpp
    src/core/gdb_stub.cpp
    src/core/config.cpp
    src/devices/pl011_uart.cpp
    src/devices/virtio_blk.cpp
    src/devices/virtio_gpu.cpp
    src/devices/virtio_net.cpp
    src/devices/virtio_input.cpp
    src/backends/hvf_arm64.cpp
    src/backends/kvm_backend.cpp
)

if(APPLE)
    enable_language(OBJCXX)
    list(APPEND SOURCES src/devices/gui_macos.mm)
    set_source_files_properties(src/devices/gui_macos.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
endif()

add_executable(bhv ${SOURCES})

target_include_directories(bhv PRIVATE include)
target_link_libraries(bhv PRIVATE Threads::Threads)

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
