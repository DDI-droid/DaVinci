# Pinned third-party sources, fetched at configure time. Every one builds for Linux and iOS unless noted.
include(FetchContent)
set(FETCHCONTENT_QUIET ON)

FetchContent_Declare(xxhash
  GIT_REPOSITORY https://github.com/Cyan4973/xxHash.git
  GIT_TAG v0.8.3
  GIT_SHALLOW ON
  SOURCE_SUBDIR _none)
FetchContent_MakeAvailable(xxhash)
add_library(dv_xxhash INTERFACE)
target_include_directories(dv_xxhash SYSTEM INTERFACE ${xxhash_SOURCE_DIR})
target_compile_definitions(dv_xxhash INTERFACE XXH_INLINE_ALL)

if(DV_BUILD_TESTS OR DV_BUILD_BENCH)
  FetchContent_Declare(doctest
    GIT_REPOSITORY https://github.com/doctest/doctest.git
    GIT_TAG v2.4.11
    GIT_SHALLOW ON
    SOURCE_SUBDIR _none)
  FetchContent_MakeAvailable(doctest)
  add_library(dv_doctest INTERFACE)
  target_include_directories(dv_doctest SYSTEM INTERFACE ${doctest_SOURCE_DIR})
endif()
