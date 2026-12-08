# The compositor launched by the supervisor, with a small Wayland app; run like the process tests.
dv_wayland_protocol(xdg_shell_client client ${DV_WAYLAND_PROTOCOLS}/stable/xdg-shell/xdg-shell.xml
  ${CMAKE_CURRENT_BINARY_DIR}/protocols)
add_executable(dv_test_wayland_client client.cpp ${xdg_shell_client})
target_include_directories(dv_test_wayland_client PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/protocols)
target_link_libraries(dv_test_wayland_client PRIVATE dv_wayland_client)

add_executable(dv_compositor_tests ../main.cpp compositor_test.cpp)
target_link_libraries(dv_compositor_tests PRIVATE dv_process dv_doctest dv_warnings)
target_compile_definitions(dv_compositor_tests PRIVATE
  DV_PROCESS_LAUNCHER="$<TARGET_FILE:davinci-launch>"
  DV_COMPOSITOR="$<TARGET_FILE:davinci-compositor>"
  DV_TEST_CLIENT="$<TARGET_FILE:dv_test_wayland_client>")
add_dependencies(dv_compositor_tests davinci-compositor dv_test_wayland_client davinci-launch)
