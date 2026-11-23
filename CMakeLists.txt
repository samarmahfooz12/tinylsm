cmake_minimum_required(VERSION 3.20)
project(tinylsm CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
if(MSVC)
  add_compile_options(/W4)
else()
  add_compile_options(-Wall -Wextra)
endif()

find_package(Threads REQUIRED)

add_library(tinylsm src/db.cc src/sstable.cc)
target_include_directories(tinylsm PUBLIC include PRIVATE src)
target_link_libraries(tinylsm PUBLIC Threads::Threads)

# ---- tests
find_package(GTest)
if(GTest_FOUND)
  enable_testing()
  add_executable(tinylsm_tests tests/unit_test.cc tests/db_test.cc)
  target_include_directories(tinylsm_tests PRIVATE src)
  target_link_libraries(tinylsm_tests tinylsm GTest::gtest_main)
  include(GoogleTest)
  gtest_discover_tests(tinylsm_tests DISCOVERY_TIMEOUT 60)
endif()

# ---- crash-recovery harness
add_executable(crashtest tools/crashtest.cc)
target_link_libraries(crashtest tinylsm)

# ---- benchmark (optionally against LevelDB)
add_executable(bench bench/bench.cc)
target_link_libraries(bench tinylsm)
find_package(leveldb CONFIG QUIET)
if(leveldb_FOUND)
  target_compile_definitions(bench PRIVATE HAVE_LEVELDB=1)
  target_link_libraries(bench leveldb::leveldb)
  message(STATUS "Benchmark will compare against LevelDB")
endif()
