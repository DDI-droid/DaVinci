# The compositor launched by the supervisor, with a small Wayland app; run like the process tests.
set(protocol_dir ${CMAKE_CURRENT_BINARY_DIR}/protocols)
set(client_protocols
  stable/xdg-shell/xdg-shell.xml
  stable/tablet/tablet-v2.xml
  staging/cursor-shape/cursor-shape-v1.xml
  unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
  unstable/relative-pointer/relative-pointer-unstable-v1.xml
  unstable/text-input/text-input-unstable-v3.xml)
set(client_protocol_code)
foreach(xml ${client_protocols})
  dv_wayland_protocol(generated client ${DV_WAYLAND_PROTOCOLS}/${xml} ${protocol_dir})
  list(APPEND client_protocol_code ${generated})
endforeach()
add_executable(dv_test_wayland_client client.cpp ${client_protocol_code})
target_include_directories(dv_test_wayland_client PRIVATE ${protocol_dir})
target_link_libraries(dv_test_wayland_client PRIVATE dv_wayland_client)

# An X11 app, which runs through the compositor's Xwayland.
add_executable(dv_test_x11_client x11_client.cpp)
target_link_libraries(dv_test_x11_client PRIVATE xcb dv_warnings)

add_executable(dv_compositor_tests ../main.cpp compositor_test.cpp)
target_link_libraries(dv_compositor_tests PRIVATE dv_process dv_doctest dv_warnings)
target_compile_definitions(dv_compositor_tests PRIVATE
  DV_PROCESS_LAUNCHER="$<TARGET_FILE:davinci-launch>"
  DV_COMPOSITOR="$<TARGET_FILE:davinci-compositor>"
  DV_TEST_CLIENT="$<TARGET_FILE:dv_test_wayland_client>"
  DV_TEST_X11_CLIENT="$<TARGET_FILE:dv_test_x11_client>")
add_dependencies(dv_compositor_tests davinci-compositor dv_test_wayland_client dv_test_x11_client davinci-launch)
