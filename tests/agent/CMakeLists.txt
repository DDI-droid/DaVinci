# Agent code: the agent process the tests start, and the tests.
add_executable(dv_test_agent test_agent.cpp)
target_link_libraries(dv_test_agent PRIVATE dv_agent dv_warnings)
target_link_options(dv_test_agent PRIVATE "LINKER:--whole-archive" "$<TARGET_FILE:dv_core>" "LINKER:--no-whole-archive")
set_target_properties(dv_test_agent PROPERTIES ENABLE_EXPORTS ON)

add_executable(dv_agent_tests
  main.cpp
  agent_writes_test.cpp
  cli_test.cpp
  commands_test.cpp
  engine_test.cpp
  host_test.cpp
  node_test.cpp
  observers_test.cpp
  session_record_test.cpp
  shared_world_test.cpp
  systems_test.cpp
  turns_test.cpp
)
target_link_libraries(dv_agent_tests PRIVATE dv_agent dv_doctest dv_warnings)
target_include_directories(dv_agent_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_compile_definitions(dv_agent_tests PRIVATE DV_TEST_AGENT="$<TARGET_FILE:dv_test_agent>" DV_CLANG_ENGINE="$<TARGET_FILE:dv_clang>"
                                                  DV_CLANG_CLI="$<TARGET_FILE:davinci-clang>" DV_NODE="$<TARGET_FILE:davinci-node>"
                                                  DV_AGENT_BIN="$<TARGET_FILE:davinci-agent>")
add_dependencies(dv_agent_tests dv_test_agent dv_clang davinci-clang davinci-node davinci-agent)
add_test(NAME dv_agent_tests COMMAND dv_agent_tests)
