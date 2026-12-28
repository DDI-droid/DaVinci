# A node's pictures, from an entity to what a reader of its stream shows: on lavapipe on CI, and with NVENC where there is one.
add_executable(dv_stream_tests ../gpu/main.cpp nvenc_test.cpp pictures_test.cpp reader_test.cpp squares_test.cpp stage.cpp)
target_link_libraries(dv_stream_tests PRIVATE dv_stream dv_doctest dv_warnings)
target_include_directories(dv_stream_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_include_directories(dv_stream_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
target_compile_definitions(dv_stream_tests PRIVATE DV_SHADERS_DIR="${PROJECT_SOURCE_DIR}/shaders" DV_STREAM_TESTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
  DV_HARFBUZZ_DIR="${PROJECT_SOURCE_DIR}/third_party/harfbuzz/src")
add_test(NAME dv_stream_tests COMMAND dv_stream_tests)
