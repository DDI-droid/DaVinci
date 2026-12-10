# Real trees in real cgroups: run under systemd-run --user --scope -p Delegate=yes.
add_executable(dv_process_probe probe.cpp)
target_link_libraries(dv_process_probe PRIVATE dv_warnings)

add_library(dv_preload_probe SHARED preload_probe.cpp)

add_executable(dv_process_tests
  ../main.cpp
  display_test.cpp
  hook_test.cpp
  launch_test.cpp
  supervisor_test.cpp
)
target_link_libraries(dv_process_tests PRIVATE dv_process dv_doctest dv_warnings)
target_compile_definitions(dv_process_tests PRIVATE
  DV_PROCESS_PROBE="$<TARGET_FILE:dv_process_probe>"
  DV_PRELOAD_PROBE="$<TARGET_FILE:dv_preload_probe>"
  DV_PROCESS_LAUNCHER="$<TARGET_FILE:davinci-launch>")
add_dependencies(dv_process_tests dv_process_probe dv_preload_probe davinci-launch)

# The Vulkan hook layer with a real Vulkan app, where the node built the layer.
if(TARGET VkLayer_davinci_hook)
  find_package(Vulkan REQUIRED) # imported targets are seen only in the directory that found them
  add_executable(dv_vk_present_probe vk_present_probe.cpp)
  target_link_libraries(dv_vk_present_probe PRIVATE Vulkan::Vulkan dv_warnings)
  target_compile_definitions(dv_process_tests PRIVATE
    DV_VK_PRESENT_PROBE="$<TARGET_FILE:dv_vk_present_probe>"
    DV_VKHOOK_MANIFEST="$<TARGET_FILE_DIR:VkLayer_davinci_hook>/VkLayer_davinci_hook.json")
  add_dependencies(dv_process_tests dv_vk_present_probe VkLayer_davinci_hook)
endif()

# Pads seen as games see them, through libudev and SDL; built where both are installed (the process CI job).
find_package(PkgConfig)
if(PkgConfig_FOUND)
  pkg_check_modules(DV_SDL2 IMPORTED_TARGET sdl2)
  pkg_check_modules(DV_LIBUDEV IMPORTED_TARGET libudev)
endif()
if(DV_SDL2_FOUND AND DV_LIBUDEV_FOUND)
  add_executable(dv_pad_probe pad_probe.cpp)
  target_link_libraries(dv_pad_probe PRIVATE PkgConfig::DV_SDL2 PkgConfig::DV_LIBUDEV dv_warnings)
  target_compile_definitions(dv_process_tests PRIVATE DV_PAD_PROBE="$<TARGET_FILE:dv_pad_probe>")
  add_dependencies(dv_process_tests dv_pad_probe)
endif()
