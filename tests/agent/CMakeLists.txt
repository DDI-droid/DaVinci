# Agent code: the board process the tests start, and the tests.
add_executable(dv_test_board_process test_board_process.cpp)
target_link_libraries(dv_test_board_process PRIVATE dv_board_process dv_warnings)
target_link_options(dv_test_board_process PRIVATE "LINKER:--whole-archive" "$<TARGET_FILE:dv_core>" "LINKER:--no-whole-archive")
set_target_properties(dv_test_board_process PROPERTIES ENABLE_EXPORTS ON)

add_executable(dv_board_process_tests
  main.cpp
  ../quic/support.cpp
  agent_writes_test.cpp
  app_test.cpp
  cli_test.cpp
  commands_test.cpp
  engine_test.cpp
  host_test.cpp
  node_test.cpp
  observers_test.cpp
  pairing_test.cpp
  real_changes_test.cpp
  session_record_test.cpp
  shared_world_test.cpp
  systems_test.cpp
  turns_test.cpp
)
target_link_libraries(dv_board_process_tests PRIVATE dv_board_process dv_pairing dv_quic dv_doctest dv_warnings)
target_include_directories(dv_board_process_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_include_directories(dv_board_process_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/mdns)
# A node built with Slang gives its iPads the scene.
if(TARGET dv_shader_compiler)
  target_compile_definitions(dv_board_process_tests PRIVATE DV_NODE_SCENE=1)
endif()
target_compile_definitions(dv_board_process_tests PRIVATE DV_TEST_BOARD_PROCESS="$<TARGET_FILE:dv_test_board_process>" DV_CLANG_ENGINE="$<TARGET_FILE:dv_clang>"
                                                  DV_CLANG_CLI="$<TARGET_FILE:davinci-clang>" DV_NODE="$<TARGET_FILE:davinci-node>"
                                                  DV_ASSETS_DIR="${PROJECT_SOURCE_DIR}/assets" DV_TESTS_DIR="${PROJECT_SOURCE_DIR}/tests"
                                                  DV_BOARD_PROCESS_BIN="$<TARGET_FILE:davinci-board-process>")
add_dependencies(dv_board_process_tests dv_test_board_process dv_clang davinci-clang davinci-node davinci-board-process)
# Both load Clang and agent code, so they run with the C++ library carried beside the board process, as it does.
if(DV_CARRY_LIBRARIES)
  set_target_properties(dv_test_board_process dv_board_process_tests PROPERTIES BUILD_RPATH $<TARGET_FILE_DIR:davinci-board-process>/lib)
endif()
add_test(NAME dv_board_process_tests COMMAND dv_board_process_tests)
