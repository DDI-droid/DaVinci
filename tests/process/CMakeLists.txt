# DaVinciProcess tests launch real processes into real cgroups, so they run in a cgroup delegated by systemd:
#   systemd-run --user --scope -p Delegate=yes ./dv_process_tests   (or with sudo and no --user on CI)
add_executable(dv_process_probe probe.cpp)
target_link_libraries(dv_process_probe PRIVATE dv_warnings)

add_library(dv_preload_probe SHARED preload_probe.cpp)

add_executable(dv_process_tests
  ../main.cpp
  launch_test.cpp
  supervisor_test.cpp
)
target_link_libraries(dv_process_tests PRIVATE dv_process dv_doctest dv_warnings)
target_compile_definitions(dv_process_tests PRIVATE
  DV_PROCESS_PROBE="$<TARGET_FILE:dv_process_probe>"
  DV_PRELOAD_PROBE="$<TARGET_FILE:dv_preload_probe>")
add_dependencies(dv_process_tests dv_process_probe dv_preload_probe)
