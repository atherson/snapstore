cmake_minimum_required(VERSION 3.16)
project(snapstore
        VERSION 1.0.0
        DESCRIPTION "Deduplicating snapshot backups using FastCDC and a content-addressable store"
        LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
if(NOT MSVC)
  set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
endif()

option(SNAPSTORE_WERROR "Treat compiler warnings as errors" OFF)
set(SNAPSTORE_SANITIZER "" CACHE STRING "Sanitizer to enable: address | thread | (empty)")

find_package(Threads REQUIRED)

# Shared warning / sanitizer flags, applied to every target through linking.
add_library(snapstore_options INTERFACE)
if(MSVC)
  target_compile_options(snapstore_options INTERFACE /W4 /permissive-)
  if(SNAPSTORE_WERROR)
    target_compile_options(snapstore_options INTERFACE /WX)
  endif()
else()
  target_compile_options(snapstore_options INTERFACE -Wall -Wextra -Wpedantic)
  if(SNAPSTORE_WERROR)
    target_compile_options(snapstore_options INTERFACE -Werror)
  endif()
  if(SNAPSTORE_SANITIZER STREQUAL "address")
    target_compile_options(snapstore_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
    target_link_options(snapstore_options INTERFACE -fsanitize=address,undefined)
  elseif(SNAPSTORE_SANITIZER STREQUAL "thread")
    target_compile_options(snapstore_options INTERFACE -fsanitize=thread -fno-omit-frame-pointer -g)
    target_link_options(snapstore_options INTERFACE -fsanitize=thread)
  elseif(NOT SNAPSTORE_SANITIZER STREQUAL "")
    message(FATAL_ERROR "SNAPSTORE_SANITIZER must be 'address', 'thread' or empty")
  endif()
endif()

add_library(snapstore_core STATIC
  src/util.cpp
  src/sha256.cpp
  src/fastcdc.cpp
  src/manifest.cpp
  src/repository.cpp
  src/engine.cpp)
target_include_directories(snapstore_core PUBLIC include)
target_link_libraries(snapstore_core PUBLIC Threads::Threads snapstore_options)

add_executable(snapstore src/main.cpp)
target_link_libraries(snapstore PRIVATE snapstore_core)
install(TARGETS snapstore RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING)
  add_executable(snapstore_unit_tests tests/unit_tests.cpp)
  add_executable(snapstore_integration_tests tests/integration_tests.cpp)
  foreach(t snapstore_unit_tests snapstore_integration_tests)
    target_link_libraries(${t} PRIVATE snapstore_core)
    target_include_directories(${t} PRIVATE tests)
  endforeach()
  add_dependencies(snapstore_integration_tests snapstore)

  add_test(NAME unit COMMAND snapstore_unit_tests)
  add_test(NAME integration COMMAND snapstore_integration_tests $<TARGET_FILE:snapstore>)
  set_tests_properties(unit integration PROPERTIES TIMEOUT 300)
endif()
