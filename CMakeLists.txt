cmake_minimum_required(VERSION 3.20)
project(hft_engine VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(HFT_NATIVE "Optimise for the build machine's CPU (-march=native)" ON)
option(HFT_FUZZ "Build libFuzzer targets (Clang only; see fuzz/)" OFF)
set(HFT_SANITIZE "" CACHE STRING
    "Sanitizer build (Linux/macOS): 'address' (ASan+UBSan) or 'thread' (TSan)")

find_package(Threads REQUIRED)

# Header-only core library: everything on the hot path is visible to the
# optimiser, so it can inline across component boundaries.
add_library(hft INTERFACE)
target_include_directories(hft INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(hft INTERFACE Threads::Threads)

if(MSVC)
  target_compile_options(hft INTERFACE /W4 /permissive- $<$<CONFIG:Release>:/O2 /Oi /GL>)
else()
  target_compile_options(hft INTERFACE -Wall -Wextra -Wpedantic -Wshadow
                                       $<$<CONFIG:Release>:-O3>)
  if(HFT_NATIVE)
    target_compile_options(hft INTERFACE -march=native)
  endif()
  if(HFT_SANITIZE STREQUAL "address")
    target_compile_options(hft INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(hft INTERFACE -fsanitize=address,undefined)
  elseif(HFT_SANITIZE STREQUAL "thread")
    # Validates the acquire/release protocol of the lock-free SPSC queue.
    target_compile_options(hft INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(hft INTERFACE -fsanitize=thread)
  endif()
endif()

if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  # Self-contained .exe files: no libstdc++/winpthread DLL hunting.
  # (clang's MinGW driver mis-orders -lpthread under -static, so GCC only.)
  target_link_options(hft INTERFACE -static)
endif()

foreach(app gen_data backtest bench live_pipeline)
  add_executable(${app} apps/${app}.cpp)
  target_link_libraries(${app} PRIVATE hft)
endforeach()

enable_testing()
add_executable(unit_tests
  tests/test_main.cpp
  tests/test_order_book.cpp
  tests/test_containers.cpp
  tests/test_protocol.cpp
  tests/test_strategy.cpp)
target_link_libraries(unit_tests PRIVATE hft)
add_test(NAME unit_tests COMMAND unit_tests)

# libFuzzer targets: clang++ with -DHFT_FUZZ=ON -DHFT_NATIVE=OFF. Built with ASan and UBSan.
if(HFT_FUZZ)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "HFT_FUZZ needs clang++ (libFuzzer)")
  endif()
  foreach(target fuzz_protocol fuzz_order_book)
    add_executable(${target} fuzz/${target}.cpp)
    target_link_libraries(${target} PRIVATE hft)
    target_compile_options(${target} PRIVATE -g -O1 -fsanitize=fuzzer,address,undefined
                           -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
    target_link_options(${target} PRIVATE -fsanitize=fuzzer,address,undefined)
  endforeach()
endif()
