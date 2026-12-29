# The compositor launched by the supervisor, with a small Wayland app; run like the process tests.
set(protocol_dir ${CMAKE_CURRENT_BINARY_DIR}/protocols)

# xdg-shell, which every test app needs for its toplevel.
dv_wayland_protocol(xdg_shell_code client ${DV_WAYLAND_PROTOCOLS}/stable/xdg-shell/xdg-shell.xml ${protocol_dir})
add_library(dv_test_xdg_shell STATIC ${xdg_shell_code})
target_include_directories(dv_test_xdg_shell SYSTEM PUBLIC ${protocol_dir})
target_link_libraries(dv_test_xdg_shell PUBLIC dv_wayland_client)

set(client_protocols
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
target_link_libraries(dv_test_wayland_client PRIVATE dv_test_xdg_shell)

# An X11 app, which runs through the compositor's Xwayland.
add_executable(dv_test_x11_client x11_client.cpp)
target_link_libraries(dv_test_x11_client PRIVATE xcb dv_warnings)

add_library(dv_driver_probe SHARED driver_probe.cpp)

add_executable(dv_compositor_tests ../main.cpp compositor_test.cpp programs_test.cpp)
target_link_libraries(dv_compositor_tests PRIVATE dv_process dv_doctest dv_warnings)
target_include_directories(dv_compositor_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_compile_definitions(dv_compositor_tests PRIVATE
  DV_PROCESS_LAUNCHER="$<TARGET_FILE:davinci-launch>"
  DV_PROCESS_PROBE="$<TARGET_FILE:dv_process_probe>"
  DV_PRELOAD_PROBE="$<TARGET_FILE:dv_preload_probe>"
  DV_DRIVER_PROBE="$<TARGET_FILE:dv_driver_probe>"
  DV_COMPOSITOR="$<TARGET_FILE:davinci-compositor>"
  DV_TEST_CLIENT="$<TARGET_FILE:dv_test_wayland_client>"
  DV_TEST_X11_CLIENT="$<TARGET_FILE:dv_test_x11_client>")
add_dependencies(dv_compositor_tests davinci-compositor dv_test_wayland_client dv_test_x11_client davinci-launch dv_process_probe dv_preload_probe dv_driver_probe)

# A Vulkan app presenting through the compositor under the hook layer, where the node built the layer.
if(TARGET VkLayer_davinci_hook)
  find_package(Vulkan REQUIRED) # imported targets are seen only in the directory that found them
  add_executable(dv_vk_wayland_probe vk_wayland_probe.cpp)
  target_link_libraries(dv_vk_wayland_probe PRIVATE dv_test_xdg_shell Vulkan::Vulkan dv_warnings)
  target_compile_definitions(dv_compositor_tests PRIVATE
    DV_VK_WAYLAND_PROBE="$<TARGET_FILE:dv_vk_wayland_probe>"
    DV_VKHOOK_MANIFEST="$<TARGET_FILE_DIR:VkLayer_davinci_hook>/VkLayer_davinci_hook.json")
  add_dependencies(dv_compositor_tests dv_vk_wayland_probe VkLayer_davinci_hook)
endif()
