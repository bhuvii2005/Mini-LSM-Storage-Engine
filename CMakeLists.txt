cmake_minimum_required(VERSION 3.20)
project(minilsm VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export compile commands for language servers
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Sanitizer options
set(SANITIZE "none" CACHE STRING "Sanitizer to use: none, address, or thread")

# Common compilation flags target for minilsm targets only (not third-party libraries like GoogleTest)
add_library(minilsm_flags INTERFACE)
target_compile_features(minilsm_flags INTERFACE cxx_std_17)
target_compile_options(minilsm_flags INTERFACE
  -Wall
  -Wextra
  -Werror
  -pedantic
)

if(SANITIZE STREQUAL "address")
  message(STATUS "Configuring AddressSanitizer and UndefinedBehaviorSanitizer")
  target_compile_options(minilsm_flags INTERFACE
    -fsanitize=address,undefined
    -fno-omit-frame-pointer
    -g
  )
  target_link_options(minilsm_flags INTERFACE
    -fsanitize=address,undefined
  )
elseif(SANITIZE STREQUAL "thread")
  message(STATUS "Configuring ThreadSanitizer")
  target_compile_options(minilsm_flags INTERFACE
    -fsanitize=thread
    -fno-omit-frame-pointer
    -g
  )
  target_link_options(minilsm_flags INTERFACE
    -fsanitize=thread
  )
elseif(NOT SANITIZE STREQUAL "none")
  message(FATAL_ERROR "Unknown SANITIZE mode '${SANITIZE}'. Valid options: none, address, thread")
endif()

# GoogleTest via FetchContent
include(FetchContent)
FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG        v1.14.0
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

find_package(Threads REQUIRED)

include_directories(
  ${PROJECT_SOURCE_DIR}
  ${PROJECT_SOURCE_DIR}/include
)

# Core utility library
add_library(minilsm_util STATIC
  src/util/status.cc
  src/util/coding.cc
  src/util/crc32c.cc
  src/util/hash.cc
  src/util/arena.cc
  src/util/posix_file.cc
)
target_link_libraries(minilsm_util PUBLIC minilsm_flags)
target_include_directories(minilsm_util
  PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
)

# Core minilsm library
add_library(minilsm STATIC
  src/memtable/memtable.cc
  src/wal/wal.cc
  src/sstable/bloom.cc
  src/sstable/sstable.cc
  src/db/version.cc
  src/db/manifest.cc
  src/db/merging_iterator.cc
  src/db/db_impl.cc
)
target_link_libraries(minilsm PUBLIC minilsm_util minilsm_flags Threads::Threads)

# Tools
add_executable(dump_sst tools/dump_sst.cc)
target_link_libraries(dump_sst PRIVATE minilsm minilsm_util minilsm_flags)

add_executable(db_bench tools/db_bench.cc)
target_link_libraries(db_bench PRIVATE minilsm minilsm_util minilsm_flags)

# Tests
enable_testing()

function(minilsm_add_test TEST_NAME SOURCE_FILE)
  add_executable(${TEST_NAME} ${SOURCE_FILE})
  target_link_libraries(${TEST_NAME} PRIVATE
    minilsm
    minilsm_util
    minilsm_flags
    GTest::gtest_main
    Threads::Threads
  )
  target_include_directories(${TEST_NAME} PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}
  )
  add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME})
endfunction()

minilsm_add_test(status_test tests/status_test.cc)
minilsm_add_test(coding_test tests/coding_test.cc)
minilsm_add_test(crc32c_test tests/crc32c_test.cc)
minilsm_add_test(hash_test tests/hash_test.cc)
minilsm_add_test(arena_test tests/arena_test.cc)
minilsm_add_test(skiplist_test tests/skiplist_test.cc)
minilsm_add_test(memtable_test tests/memtable_test.cc)
minilsm_add_test(wal_test tests/wal_test.cc)
minilsm_add_test(bloom_test tests/bloom_test.cc)
minilsm_add_test(sstable_test tests/sstable_test.cc)
minilsm_add_test(manifest_test tests/manifest_test.cc)
minilsm_add_test(db_test tests/db_test.cc)
minilsm_add_test(crash_test tests/crash_test.cc)
minilsm_add_test(model_test tests/model_test.cc)
minilsm_add_test(concurrency_test tests/concurrency_test.cc)
