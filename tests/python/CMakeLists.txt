# Python programs that dv.processes started, on a real board: run under systemd-run --user --scope -p Delegate=yes, with DV_PYTHON naming a Python.
add_executable(dv_python_tests ../main.cpp python_test.cpp timing_test.cpp)
target_link_libraries(dv_python_tests PRIVATE dv_process dv_code_process dv_doctest dv_warnings)
target_include_directories(dv_python_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests ${PROJECT_SOURCE_DIR}/tests/process)
target_compile_definitions(dv_python_tests PRIVATE
  DV_PROCESS_LAUNCHER="$<TARGET_FILE:davinci-launch>"
  DV_PROCESS_PROBE="none"
  DV_PYTHON_PACKAGE="${PROJECT_BINARY_DIR}/node/python"
  DV_PYTHON_PROGRAMS="${CMAKE_CURRENT_SOURCE_DIR}/programs")
add_dependencies(dv_python_tests davinci-launch dv_python_package)
