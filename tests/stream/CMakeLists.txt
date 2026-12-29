# A node's pictures, from an entity to what a reader of its stream shows: on lavapipe on CI, and with NVENC where there is one.
add_executable(dv_stream_tests ../gpu/main.cpp nvenc_test.cpp pictures_test.cpp reader_test.cpp squares_test.cpp stage.cpp)
target_link_libraries(dv_stream_tests PRIVATE dv_stream dv_doctest dv_warnings)
target_include_directories(dv_stream_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_include_directories(dv_stream_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
target_compile_definitions(dv_stream_tests PRIVATE DV_SHADERS_DIR="${PROJECT_SOURCE_DIR}/shaders" DV_STREAM_TESTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
  DV_HARFBUZZ_DIR="${PROJECT_SOURCE_DIR}/third_party/harfbuzz/src")
# A real Vulkan program under the hook, where the node built its layer; run in a delegated cgroup.
if(TARGET VkLayer_davinci_hook)
  target_sources(dv_stream_tests PRIVATE program_pictures_test.cpp)
  target_compile_definitions(dv_stream_tests PRIVATE DV_PROCESS_LAUNCHER="$<TARGET_FILE:davinci-launch>" DV_PROCESS_PROBE="$<TARGET_FILE:dv_process_probe>" DV_VK_PRESENT_PROBE="$<TARGET_FILE:dv_vk_present_probe>"
    DV_VKHOOK_MANIFEST="$<TARGET_FILE_DIR:VkLayer_davinci_hook>/VkLayer_davinci_hook.json")
  add_dependencies(dv_stream_tests davinci-launch dv_process_probe dv_vk_present_probe VkLayer_davinci_hook)
endif()
add_test(NAME dv_stream_tests COMMAND dv_stream_tests)
