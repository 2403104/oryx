# Builds Oryx.
#
#   cmake -B build             prepares the build, needed only the first time
#   cmake --build build -j8    compiles what changed
#
# DPDK 25.11.4 must be installed in ~/dpdk first, see section 14.2 of plan.md.
# If yours is in another folder: cmake -B build -DCMAKE_PREFIX_PATH=/path/to/dpdk

cmake_minimum_required(VERSION 3.24)
project(oryx LANGUAGES CXX)

# Standard C++20, without the extras of one compiler.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Fast code (-O3) unless we ask for something else.
# To use a debugger: cmake -B build-debug -DCMAKE_BUILD_TYPE=Debug
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Warnings find mistakes early. A function with a forgotten return stops the build.
add_compile_options(-Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror=return-type)

# Writes build/compile_commands.json, which tells editors where the DPDK headers are.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Find DPDK: first in ~/dpdk, then in the system folders. Older versions are refused,
# because before 25.11.3 DPDK can crash when it starts our network card (RTL8168h).
list(APPEND CMAKE_PREFIX_PATH "$ENV{HOME}/dpdk")
find_package(PkgConfig REQUIRED)
pkg_check_modules(DPDK IMPORTED_TARGET libdpdk>=25.11.4)
if(NOT DPDK_FOUND)
  message(FATAL_ERROR "DPDK 25.11.4 or newer was not found. "
                      "Section 14.2 of plan.md shows how to install it in ~/dpdk.")
endif()
message(STATUS "Using DPDK ${DPDK_VERSION} from ${DPDK_PREFIX}")
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")

# DPDK's own flags ask for code that runs on older CPUs too. The last -march counts, so
# we add ours after it. The programs get faster, but they run only on CPUs like this one.
target_compile_options(PkgConfig::DPDK INTERFACE -march=native)

# The DPDK backend. A program that links to oryx_dpdk gets everything above with it.
add_library(oryx_dpdk STATIC src/net/dpdk_backend.cpp)
target_include_directories(oryx_dpdk PUBLIC src)
target_link_libraries(oryx_dpdk PUBLIC PkgConfig::DPDK)

# When a program starts, DPDK loads its drivers from ~/dpdk. The drivers need more DPDK
# libraries, and this flag lets the program find those in ~/dpdk too.
target_link_options(oryx_dpdk PUBLIC -Wl,--disable-new-dtags)

# To add a program:
#   add_executable(publisher path/to/publisher.cpp)
#   target_link_libraries(publisher PRIVATE oryx_dpdk)
# Its code can then use: #include "net/dpdk_backend.hpp"
