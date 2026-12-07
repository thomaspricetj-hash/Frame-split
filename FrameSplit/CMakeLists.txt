cmake_minimum_required(VERSION 3.20)
project(FrameSplit LANGUAGES CXX)

add_executable(FrameSplit
    src/main.cpp
    src/FrameSplit.cpp
)

find_package(dxgi REQUIRED)
find_package(d3d12 REQUIRED)

target_link_libraries(FrameSplit PRIVATE dxgi.lib d3d12.lib)
target_compile_features(FrameSplit PRIVATE cxx_std_20)
