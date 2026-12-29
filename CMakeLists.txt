cmake_minimum_required(VERSION 3.20)
project(lob_engine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(LOB_NATIVE "Tune for the build machine (-march=native)" ON)
find_package(Threads REQUIRED)

add_library(lob INTERFACE)
target_include_directories(lob INTERFACE ${PROJECT_SOURCE_DIR}/include)
target_compile_features(lob INTERFACE cxx_std_20)
target_link_libraries(lob INTERFACE Threads::Threads)
target_compile_options(lob INTERFACE
  -Wall -Wextra -Wpedantic
  $<$<CONFIG:Release>:-O3 -DNDEBUG>
  $<$<BOOL:${LOB_NATIVE}>:-march=native>)

if(MINGW)
  # Self-contained .exe: no libstdc++/winpthread DLL lookup at run time.
  target_link_options(lob INTERFACE -static)
  # GCC on Win64 can emit aligned AVX spills to a misaligned stack (GCC bug 54412).
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag("-Wa,-muse-unaligned-vector-move" LOB_HAS_UNALIGNED_MOVE)
  if(LOB_HAS_UNALIGNED_MOVE)
    target_compile_options(lob INTERFACE -Wa,-muse-unaligned-vector-move)
  endif()
endif()

# Part 2 targets are enabled once their sources exist.
if(EXISTS ${PROJECT_SOURCE_DIR}/benchmarks/lob_bench.cpp)
  add_executable(lob_bench benchmarks/lob_bench.cpp)
  target_link_libraries(lob_bench PRIVATE lob)
endif()

if(EXISTS ${PROJECT_SOURCE_DIR}/viewer/feed_main.cpp)
  add_executable(lob_feed viewer/feed_main.cpp)
  target_link_libraries(lob_feed PRIVATE lob)
endif()

include(CTest)
if(BUILD_TESTING AND EXISTS ${PROJECT_SOURCE_DIR}/tests/test_order_book.cpp)
  include(FetchContent)
  FetchContent_Declare(Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.7.1
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(Catch2)
  add_executable(lob_tests tests/test_order_book.cpp)
  target_link_libraries(lob_tests PRIVATE lob Catch2::Catch2WithMain)
  list(APPEND CMAKE_MODULE_PATH ${catch2_SOURCE_DIR}/extras)
  include(Catch)
  catch_discover_tests(lob_tests)
endif()
