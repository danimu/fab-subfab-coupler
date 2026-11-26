cmake_minimum_required(VERSION 3.28)

project(Coupler
        VERSION 1.0.0
        DESCRIPTION "A simplified subfab gateway prototype for presentation purposes only"
        LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20 CACHE STRING "the C++ standard to use for this project (conservative)")
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)  # for clang-tidy (naming check, scripts/check_naming.sh)

find_package(asio REQUIRED)
find_package(fmt REQUIRED)
find_package(gRPC REQUIRED)
find_package(Protobuf REQUIRED)
find_package(yaml-cpp REQUIRED)
find_package(GTest REQUIRED)

enable_testing()

add_library(main INTERFACE)
target_compile_options(main INTERFACE
        -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Woverloaded-virtual)

add_subdirectory(proto)
add_subdirectory(src)
add_subdirectory(tests)
