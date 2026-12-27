cmake_minimum_required(VERSION 3.20)
project(StorageLens CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(VCPKG_TARGET_TRIPLET STREQUAL "x64-windows-static")
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

find_package(imgui CONFIG REQUIRED)

add_executable(StorageLens WIN32
    src/main.cpp
    src/app.rc
)

target_link_libraries(StorageLens PRIVATE
    imgui::imgui
    d3d11
    d3dcompiler
    dxgi
    dwmapi
    shell32
    ole32
    advapi32
)
