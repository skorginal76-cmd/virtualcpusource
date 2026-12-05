cmake_minimum_required(VERSION 3.22.1)

project(native_core_virtualizer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

add_library(native-core-virtualizer SHARED native-core-virtualizer.cpp)

target_compile_options(native-core-virtualizer PRIVATE
    -O3
    -flto
    -fexceptions
    -frtti
    -fvisibility=hidden
    -Wall
    -Wextra
    -Wno-unused-parameter
)

target_link_options(native-core-virtualizer PRIVATE
    -flto
    -Wl,--gc-sections
    -Wl,--exclude-libs,ALL
    # 16 KB ELF segment alignment: required for devices with 16 KB pages (Android 15+).
    -Wl,-z,max-page-size=16384
    -Wl,-z,relro
    -Wl,-z,now
)

find_library(log-lib log)

target_link_libraries(native-core-virtualizer PRIVATE
    ${log-lib}
    android
    atomic
)
