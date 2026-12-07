# Explicit Vulkan layer: per-app hook capture (docs/node-framework-design.md §2/§2a item 2).
# Enabled only by setting VK_LAYER_PATH to this build output dir and VK_INSTANCE_LAYERS=VK_LAYER_DAVINCI_capture
# when launching a target app — no system-wide install, no injection.

find_package(PkgConfig REQUIRED)
pkg_check_modules(VULKAN REQUIRED vulkan)

add_library(VkLayer_davinci_capture SHARED vk_hook_layer.cpp)
target_include_directories(VkLayer_davinci_capture PRIVATE ${VULKAN_INCLUDE_DIRS})
target_compile_options(VkLayer_davinci_capture PRIVATE ${VULKAN_CFLAGS_OTHER})
set_target_properties(VkLayer_davinci_capture PROPERTIES PREFIX "lib")

add_custom_command(TARGET VkLayer_davinci_capture POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy
        ${CMAKE_CURRENT_SOURCE_DIR}/VkLayer_davinci_capture.json
        $<TARGET_FILE_DIR:VkLayer_davinci_capture>/VkLayer_davinci_capture.json
)

# Compositor-level capture (§2a item 3): PipeWire client mechanics only — the full
# screencast-via-xdg-desktop-portal path needs a real desktop compositor session.
pkg_check_modules(PIPEWIRE REQUIRED libpipewire-0.3)

add_library(davinci_capture STATIC pipewire_client.cpp)
target_include_directories(davinci_capture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${PIPEWIRE_INCLUDE_DIRS})
target_link_libraries(davinci_capture PUBLIC ${PIPEWIRE_LIBRARIES})
target_compile_options(davinci_capture PUBLIC ${PIPEWIRE_CFLAGS_OTHER})

add_executable(pipewire_probe pipewire_probe.cpp)
target_link_libraries(pipewire_probe PRIVATE davinci_capture)
