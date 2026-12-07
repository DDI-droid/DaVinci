# The core's dependencies are submodules, so the iPad app can compile the core without CMake.
if(NOT EXISTS ${PROJECT_SOURCE_DIR}/third_party/xxhash/xxhash.h)
  message(FATAL_ERROR "third_party/xxhash is missing: run git submodule update --init")
endif()
add_library(dv_xxhash INTERFACE)
target_include_directories(dv_xxhash SYSTEM INTERFACE ${PROJECT_SOURCE_DIR}/third_party/xxhash)
target_compile_definitions(dv_xxhash INTERFACE XXH_INLINE_ALL)

# Test-only dependencies are fetched at configure time at pinned versions.
if(DV_BUILD_TESTS OR DV_BUILD_BENCH)
  include(FetchContent)
  set(FETCHCONTENT_QUIET ON)
  FetchContent_Declare(doctest
    GIT_REPOSITORY https://github.com/doctest/doctest.git
    GIT_TAG v2.4.11
    GIT_SHALLOW ON
    SOURCE_SUBDIR _none)
  FetchContent_MakeAvailable(doctest)
  add_library(dv_doctest INTERFACE)
  target_include_directories(dv_doctest SYSTEM INTERFACE ${doctest_SOURCE_DIR})
endif()
