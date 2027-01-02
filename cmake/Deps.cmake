# The core's dependencies are submodules, so the iPad app can compile the core without CMake.
if(NOT EXISTS ${PROJECT_SOURCE_DIR}/third_party/xxhash/xxhash.h)
  message(FATAL_ERROR "third_party/xxhash is missing: run git submodule update --init")
endif()
add_library(dv_xxhash INTERFACE)
target_include_directories(dv_xxhash SYSTEM INTERFACE ${PROJECT_SOURCE_DIR}/third_party/xxhash)
target_compile_definitions(dv_xxhash INTERFACE XXH_INLINE_ALL)

# BLAKE3 for payload and sync hashes: NEON on 64-bit ARM, SSE2 to AVX-512 on x86-64 Linux picked at run time, else portable C.
set(DV_BLAKE3_DIR ${PROJECT_SOURCE_DIR}/third_party/BLAKE3/c)
if(NOT EXISTS ${DV_BLAKE3_DIR}/blake3.h)
  message(FATAL_ERROR "third_party/BLAKE3 is missing: run git submodule update --init")
endif()
add_library(dv_blake3 STATIC ${DV_BLAKE3_DIR}/blake3.c ${DV_BLAKE3_DIR}/blake3_dispatch.c ${DV_BLAKE3_DIR}/blake3_portable.c
  ${PROJECT_SOURCE_DIR}/core/src/blake3_arm.c)
target_include_directories(dv_blake3 SYSTEM PUBLIC ${DV_BLAKE3_DIR})
target_compile_options(dv_blake3 PRIVATE -w)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND NOT APPLE)
  target_sources(dv_blake3 PRIVATE ${DV_BLAKE3_DIR}/blake3_sse2.c ${DV_BLAKE3_DIR}/blake3_sse41.c ${DV_BLAKE3_DIR}/blake3_avx2.c
    ${DV_BLAKE3_DIR}/blake3_avx512.c)
  set_source_files_properties(${DV_BLAKE3_DIR}/blake3_sse2.c PROPERTIES COMPILE_OPTIONS -msse2)
  set_source_files_properties(${DV_BLAKE3_DIR}/blake3_sse41.c PROPERTIES COMPILE_OPTIONS -msse4.1)
  set_source_files_properties(${DV_BLAKE3_DIR}/blake3_avx2.c PROPERTIES COMPILE_OPTIONS -mavx2)
  set_source_files_properties(${DV_BLAKE3_DIR}/blake3_avx512.c PROPERTIES COMPILE_OPTIONS "-mavx512f;-mavx512vl")
else()
  target_compile_definitions(dv_blake3 PRIVATE BLAKE3_NO_SSE2 BLAKE3_NO_SSE41 BLAKE3_NO_AVX2 BLAKE3_NO_AVX512)
endif()

# FTXUI 7.0.3 (MIT) supplies the terminal and its screen buffer.
if(DV_BUILD_TESTS OR (DV_BUILD_NODE AND DV_BUILD_CODE_PROCESS))
  include(FetchContent)
  include(${PROJECT_SOURCE_DIR}/cmake/Opening.cmake)
  add_library(dv_view_opening INTERFACE)
  target_include_directories(dv_view_opening INTERFACE ${PROJECT_BINARY_DIR}/generated)
  set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(ftxui
    GIT_REPOSITORY https://github.com/ArthurSonzogni/FTXUI.git
    GIT_TAG v7.0.3
    GIT_SHALLOW ON)
  set(DV_SAVED_BUILD_SHARED_LIBS "${BUILD_SHARED_LIBS}")
  set(BUILD_SHARED_LIBS OFF)
  FetchContent_MakeAvailable(ftxui)
  set(BUILD_SHARED_LIBS "${DV_SAVED_BUILD_SHARED_LIBS}")
endif()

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
