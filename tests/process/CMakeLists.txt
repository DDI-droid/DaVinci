# Real trees in real cgroups: run under systemd-run --user --scope -p Delegate=yes.
add_executable(dv_process_probe probe.cpp)
target_link_libraries(dv_process_probe PRIVATE dv_warnings)

add_library(dv_preload_probe SHARED preload_probe.cpp)

add_executable(dv_process_tests
  ../main.cpp
  display_test.cpp
  launch_test.cpp
  supervisor_test.cpp
)
target_link_libraries(dv_process_tests PRIVATE dv_process dv_doctest dv_warnings)
target_compile_definitions(dv_process_tests PRIVATE
  DV_PROCESS_PROBE="$<TARGET_FILE:dv_process_probe>"
  DV_PRELOAD_PROBE="$<TARGET_FILE:dv_preload_probe>"
  DV_PROCESS_LAUNCHER="$<TARGET_FILE:davinci-launch>")
add_dependencies(dv_process_tests dv_process_probe dv_preload_probe davinci-launch)
