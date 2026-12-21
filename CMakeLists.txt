cmake_minimum_required(VERSION 3.16)
project(sectorscrub LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(SECTORSCRUB_SOURCES
  src/util.cpp
  src/interrupt.cpp
  src/mapfile.cpp
  src/device.cpp
  src/smart.cpp
  src/safety.cpp
  src/status.cpp
  src/patterns.cpp
  src/sha256.cpp
  src/lz4.cpp
  src/json.cpp
  src/space.cpp
  src/container.cpp
  src/hardware.cpp
  src/membudget.cpp
  src/ringbuf.cpp
  src/backup.cpp
  src/list_op.cpp
  src/image_op.cpp
  src/scrub_op.cpp
  src/restore_op.cpp
  src/cli.cpp
)

add_library(sectorscrub_core STATIC ${SECTORSCRUB_SOURCES})
target_include_directories(sectorscrub_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

if(MSVC)
  target_compile_options(sectorscrub_core PRIVATE /W4 /permissive- /utf-8)
  target_compile_definitions(sectorscrub_core PUBLIC _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
else()
  target_compile_options(sectorscrub_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(WIN32)
  target_compile_definitions(sectorscrub_core PUBLIC _WIN32_WINNT=0x0601 WINVER=0x0601)
endif()

add_executable(sectorscrub src/main.cpp)
target_link_libraries(sectorscrub PRIVATE sectorscrub_core)

if(MINGW)
  target_link_options(sectorscrub PRIVATE -static -static-libgcc -static-libstdc++)
  target_link_options(sectorscrub_core PRIVATE -static -static-libgcc -static-libstdc++)
endif()

find_package(Threads REQUIRED)
target_link_libraries(sectorscrub_core PUBLIC Threads::Threads)

if(MSVC)
  target_compile_options(sectorscrub PRIVATE /W4 /permissive- /utf-8)
  set_property(TARGET sectorscrub PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

option(SECTORSCRUB_BUILD_TESTS "Build the native test suite" ON)
if(SECTORSCRUB_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING AND NOT WIN32)
  enable_testing()
  add_executable(sectorscrub_tests
    tests/test_runner.cpp
    tests/sim_device.cpp
  )
  target_link_libraries(sectorscrub_tests PRIVATE sectorscrub_core)
  target_include_directories(sectorscrub_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
  target_compile_definitions(sectorscrub_tests PRIVATE SECTORSCRUB_TEST_BINARY="$<TARGET_FILE:sectorscrub>")
  add_dependencies(sectorscrub_tests sectorscrub)
  add_test(NAME sectorscrub_tests COMMAND sectorscrub_tests)
endif()

install(TARGETS sectorscrub RUNTIME DESTINATION bin)
