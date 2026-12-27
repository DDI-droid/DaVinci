# Devices plugged into this machine, which the tests make through uhid.
add_executable(dv_devices_tests ../agent/main.cpp devices_test.cpp evdev_test.cpp)
target_link_libraries(dv_devices_tests PRIVATE dv_devices dv_doctest dv_warnings)
target_include_directories(dv_devices_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)

if(TARGET dv_quic)
  target_sources(dv_devices_tests PRIVATE wires_test.cpp ../quic/support.cpp)
  target_link_libraries(dv_devices_tests PRIVATE dv_quic)
endif()

# A program that reads controllers as games do, built where SDL is installed.
if(TARGET dv_pad_probe)
  target_sources(dv_devices_tests PRIVATE programs_test.cpp)
  target_link_libraries(dv_devices_tests PRIVATE dv_process)
  target_compile_definitions(dv_devices_tests PRIVATE DV_PAD_PROBE="$<TARGET_FILE:dv_pad_probe>"
                                                      DV_PROCESS_PROBE="$<TARGET_FILE:dv_process_probe>" DV_PROCESS_LAUNCHER="$<TARGET_FILE:davinci-launch>")
  add_dependencies(dv_devices_tests dv_pad_probe dv_process_probe davinci-launch)
endif()

# Agents' code on the node as the user runs it.
if(DV_BUILD_CODE_PROCESS AND TARGET davinci-node)
  target_sources(dv_devices_tests PRIVATE agent_code_test.cpp)
  target_link_libraries(dv_devices_tests PRIVATE dv_code_process)
  target_compile_definitions(dv_devices_tests PRIVATE
    DV_NODE="$<TARGET_FILE:davinci-node>" DV_CODE_PROCESS_BIN="$<TARGET_FILE:davinci-code-process>" DV_CLANG_CLI="$<TARGET_FILE:davinci-clang>"
    DV_TEST_CODE_PROCESS="$<TARGET_FILE:davinci-code-process>" DV_AGENT_PROCESS_BIN="$<TARGET_FILE:davinci-agent-process>")
  add_dependencies(dv_devices_tests davinci-node davinci-code-process davinci-clang davinci-agent-process)
endif()
