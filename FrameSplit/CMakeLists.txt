cmake_minimum_required(VERSION 3.20)
project(FrameSplit LANGUAGES CXX)

add_executable(FrameSplit
    src/main.cpp
    src/FrameSplit.cpp
)

# DirectX 12 / DXGI libraries provided in the workspace `_libs` folder
# (no CMake package configuration files are available in this workspace).
target_link_libraries(FrameSplit PRIVATE
    "${CMAKE_SOURCE_DIR}/../_libs/d3d12.lib"
    "${CMAKE_SOURCE_DIR}/../_libs/dxgi.lib"
    "${CMAKE_SOURCE_DIR}/../_libs/dxguid.lib"
)
target_compile_features(FrameSplit PRIVATE cxx_std_20)
