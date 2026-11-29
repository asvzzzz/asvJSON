cmake_minimum_required(VERSION 3.14)
project(asvjsonpp VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
  add_compile_options(/Zc:__cplusplus /utf-8 /W4)
else()
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

add_executable(examples examples.cpp)
target_include_directories(examples PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(test test.cpp)
target_include_directories(test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# Minimal build: a representative set of ASVJSON_DISABLE_<FORMAT> flags. Guards
# the core dispatchers (fromAny / readFromFileAny / writeToFileAny) against
# referencing a format whose body was compiled out (link error).
add_executable(test_minimal test_minimal.cpp)
target_include_directories(test_minimal PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# The disable-everything build COMBINED with the sorted map (the probe sw146
# matrix showed all 27 single-macro builds + the combined ones healthy; this
# cross of the two configuration axes stays a permanent target).
add_executable(test_minimal_ordered test_minimal.cpp)
target_compile_definitions(test_minimal_ordered PRIVATE ASVJSON_USE_ORDERED_MAP)
target_include_directories(test_minimal_ordered PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# Opt-in sorted std::map build (ASVJSON_USE_ORDERED_MAP): documented in
# core.hpp, historically compiled by NOTHING - the configuration did not even
# build (std::map::insert_or_assign returns a pair, the parse loop wanted the
# custom map's bool; fixed via mapInsertOrAssign in detail/common.hpp). This
# target keeps the configuration compiling and pins its sorted-order contract.
add_executable(test_ordered test_ordered.cpp)
target_compile_definitions(test_ordered PRIVATE ASVJSON_USE_ORDERED_MAP)
target_include_directories(test_ordered PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# --- CLI converter ---
add_executable(convert web/convert.cpp)
target_include_directories(convert PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# --- HTTP server (frontend in web/public/) ---
add_executable(asvjserver web/server.cpp)
target_include_directories(asvjserver PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
if(WIN32)
  target_link_libraries(asvjserver PRIVATE ws2_32)
endif()

# Copy the frontend next to the server binary on every build so the running
# server serves the up-to-date web/public/ assets.
add_custom_command(TARGET asvjserver POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          ${CMAKE_CURRENT_SOURCE_DIR}/web/public
          $<TARGET_FILE_DIR:asvjserver>/public)

if(MSVC)
  foreach(tgt examples test test_minimal test_minimal_ordered test_ordered convert asvjserver)
    target_compile_options(${tgt} PRIVATE /MT$<$<CONFIG:Debug>:d>)
  endforeach()
  # test.cpp is a ~38k-line TU; it exceeds the COFF 65k-section object limit
  # without /bigobj (C1128).
  target_compile_options(test PRIVATE /bigobj)
endif()
