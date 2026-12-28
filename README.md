# BriansHypervisor (`bhv`)

A clean-room, cross-platform Type-1/Type-2 hypervisor written in C++20 and Assembly, licensed under **GNU AGPL-3.0-or-later**.

## Build & Run (macOS)
```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
codesign --entitlements entitlements.plist --force -s - ./build/bhv
./build/bhv
```
