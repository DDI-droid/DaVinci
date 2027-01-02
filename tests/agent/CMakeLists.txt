# Agent code: the code process and the agent process the tests start, and the tests.
add_executable(dv_agent_test_code_process test_code_process.cpp)
target_link_libraries(dv_agent_test_code_process PRIVATE dv_runs_agent_code dv_warnings)
set_target_properties(dv_agent_test_code_process PROPERTIES ENABLE_EXPORTS ON)

add_executable(dv_test_agent_process test_agent_process.cpp ../compiler/other_threads.cpp)
target_include_directories(dv_test_agent_process PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(dv_test_agent_process PRIVATE dv_agent_process dv_warnings)

add_executable(dv_played_agent_process played_agent_process.cpp played_model.cpp)
target_link_libraries(dv_played_agent_process PRIVATE dv_agent_process dv_warnings)

add_executable(dv_agent_test_async_system test_async_system.cpp)
target_link_libraries(dv_agent_test_async_system PRIVATE dv_code_process dv_warnings)

add_executable(dv_code_process_tests
  main.cpp
  ../compiler/snippets.cpp
  ../quic/support.cpp
  agent_loop_test.cpp
  work_test.cpp
  played_model.cpp
  agent_process_systems_test.cpp
  agent_writes_test.cpp
  answers_test.cpp
  app_test.cpp
  async_code_test.cpp
  async_test.cpp
  boards_test.cpp
  calls_test.cpp
  claude_code_board_test.cpp
  changed_component_test.cpp
  cli_test.cpp
  commands_test.cpp
  compiled_code_test.cpp
  create_test.cpp
  far_reach_test.cpp
  host_test.cpp
  lasso_test.cpp
  library_test.cpp
  many_snippets_test.cpp
  node_process_test.cpp
  node_test.cpp
  observers_test.cpp
  other_node_test.cpp
  pairing_test.cpp
  payloads_test.cpp
  programs_test.cpp
  queries_test.cpp
  real_changes_test.cpp
  session_record_test.cpp
  shared_world_test.cpp
  systems_test.cpp
  tree_systems_test.cpp
  turns_test.cpp
)
target_link_libraries(dv_code_process_tests PRIVATE dv_code_process dv_pairing dv_quic dv_doctest dv_warnings)
target_compile_definitions(dv_code_process_tests PRIVATE DV_CLAUDE_STAND_IN="$<TARGET_FILE:dv_claude_stand_in>")
add_dependencies(dv_code_process_tests dv_claude_stand_in)
target_include_directories(dv_code_process_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_include_directories(dv_code_process_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/mdns)
# With what runs agents' code on an iPad, an iPad of the tests runs it too.
if(TARGET dv_ipad_code)
  target_sources(dv_code_process_tests PRIVATE ipad_code_test.cpp)
  target_link_libraries(dv_code_process_tests PRIVATE dv_ipad_code)
endif()
# A node built with Slang gives its iPads the scene.
if(TARGET dv_shader_compiler)
  target_compile_definitions(dv_code_process_tests PRIVATE DV_NODE_SCENE=1)
endif()
# ... and draws for them what RenderOn puts on it.
if(TARGET dv_stream)
  target_sources(dv_code_process_tests PRIVATE board_start_test.cpp node_draws_test.cpp)
  target_link_libraries(dv_code_process_tests PRIVATE dv_stream)
  target_compile_definitions(dv_code_process_tests PRIVATE DV_SHADERS_DIR="${PROJECT_SOURCE_DIR}/shaders" DV_HARFBUZZ_DIR="${PROJECT_SOURCE_DIR}/third_party/harfbuzz/src")
  # ... and sends them the pictures of programs with a window.
  if(TARGET davinci-compositor)
    target_sources(dv_code_process_tests PRIVATE program_pictures_test.cpp program_touch_test.cpp)
    target_compile_definitions(dv_code_process_tests PRIVATE DV_PROCESS_LAUNCHER="$<TARGET_FILE:davinci-launch>" DV_COMPOSITOR="$<TARGET_FILE:davinci-compositor>"
                                                      DV_TEST_CLIENT="$<TARGET_FILE:dv_test_wayland_client>" DV_VK_PRESENT_PROBE="$<TARGET_FILE:dv_vk_present_probe>"
                                                      DV_VKHOOK_MANIFEST="$<TARGET_FILE_DIR:VkLayer_davinci_hook>/VkLayer_davinci_hook.json")
    add_dependencies(dv_code_process_tests davinci-launch davinci-compositor dv_test_wayland_client dv_vk_present_probe VkLayer_davinci_hook)
  endif()
endif()
target_compile_definitions(dv_code_process_tests PRIVATE DV_TEST_CODE_PROCESS="$<TARGET_FILE:dv_agent_test_code_process>" DV_AGENT_PROCESS_BIN="$<TARGET_FILE:davinci-agent-process>" DV_TEST_ASYNC_SYSTEM="$<TARGET_FILE:dv_agent_test_async_system>"
                                                  DV_CLANG_CLI="$<TARGET_FILE:davinci-clang>" DV_NODE="$<TARGET_FILE:davinci-node>"
                                                  DV_ASSETS_DIR="${PROJECT_SOURCE_DIR}/assets" DV_TESTS_DIR="${PROJECT_SOURCE_DIR}/tests"
                                                  DV_CODE_PROCESS_BIN="$<TARGET_FILE:davinci-code-process>"
                                                  DV_TEST_AGENT_PROCESS="$<TARGET_FILE:dv_test_agent_process>" DV_PLAYED_AGENT_PROCESS="$<TARGET_FILE:dv_played_agent_process>")
add_dependencies(dv_code_process_tests dv_agent_test_code_process dv_agent_test_async_system dv_test_agent_process dv_played_agent_process davinci-agent-process davinci-clang davinci-node davinci-code-process)
# They run with the C++ library carried beside the code process, as it does.
if(DV_CARRY_LIBRARIES)
  set_target_properties(dv_agent_test_code_process dv_agent_test_async_system dv_test_agent_process dv_played_agent_process dv_code_process_tests PROPERTIES BUILD_RPATH $<TARGET_FILE_DIR:davinci-code-process>/lib)
endif()
add_test(NAME dv_code_process_tests COMMAND dv_code_process_tests)

add_executable(dv_cross_run ../main.cpp cross_run.cpp)
target_include_directories(dv_cross_run PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(dv_cross_run PRIVATE dv_code_process dv_pairing dv_quic dv_doctest dv_warnings)
target_compile_definitions(dv_cross_run PRIVATE DV_TEST_CODE_PROCESS="$<TARGET_FILE:dv_agent_test_code_process>" DV_AGENT_PROCESS_BIN="$<TARGET_FILE:davinci-agent-process>"
                                            DV_CODE_PROCESS_BIN="$<TARGET_FILE:davinci-code-process>")
add_dependencies(dv_cross_run dv_agent_test_code_process davinci-agent-process davinci-code-process)
