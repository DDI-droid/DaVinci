add_executable(dv_tests
  main.cpp
  arena_test.cpp
  bulk_test.cpp
  ink_test.cpp
  input_test.cpp
  interact_test.cpp
  lib_test.cpp
  memory_test.cpp
  render_description_test.cpp
  render_shader_test.cpp
  packs_test.cpp
  review_test.cpp
  save_test.cpp
  sync_test.cpp
  sync_requests_test.cpp
  session_test.cpp
  session_faults_test.cpp
  simulation_test.cpp
  steady_test.cpp
  store_test.cpp
  text_test.cpp
  world_test.cpp
)
target_link_libraries(dv_tests PRIVATE dv_core dv_doctest dv_warnings)
target_include_directories(dv_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
target_compile_definitions(dv_tests PRIVATE DV_ASSETS_DIR="${PROJECT_SOURCE_DIR}/assets")
add_test(NAME dv_tests COMMAND dv_tests)

if(DV_BUILD_NODE AND DV_BUILD_AGENT)
  add_subdirectory(agent)
endif()
