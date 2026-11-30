cmake_minimum_required(VERSION 3.25)
project(AsyncWasmtimeHost LANGUAGES CXX)

set(WASMTIME_ROOT "" CACHE PATH "Unpacked Wasmtime 40.0.4 C API")
find_package(Threads REQUIRED)
find_library(WASMTIME_LIBRARY NAMES wasmtime PATHS "${WASMTIME_ROOT}/lib" NO_DEFAULT_PATH REQUIRED)

add_executable(async-extension-host-wasmtime async_host.cpp)
target_compile_features(async-extension-host-wasmtime PRIVATE cxx_std_20)
target_include_directories(async-extension-host-wasmtime SYSTEM PRIVATE "${WASMTIME_ROOT}/include")
target_link_libraries(async-extension-host-wasmtime PRIVATE "${WASMTIME_LIBRARY}" Threads::Threads)
target_compile_options(async-extension-host-wasmtime PRIVATE -Wall -Wextra -Wpedantic)
