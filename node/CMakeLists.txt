# A program's C++ library is linked in and hidden: a graphics driver loaded into it must find the machine's own, as Slang does.
function(dv_hide_carried_libraries program)
  if(DV_CARRY_LIBRARIES)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/exports-nothing.map "{ local: *; };\n")
    target_link_options(${program} PRIVATE -static-libstdc++ -static-libgcc LINKER:--version-script,${CMAKE_CURRENT_BINARY_DIR}/exports-nothing.map)
    set_target_properties(${program} PROPERTIES BUILD_WITH_INSTALL_RPATH ON)
  endif()
endfunction()

# The node keeps machines in sync over QUIC, so it is built with the QUIC transport (DV_BUILD_QUIC).
if(TARGET dv_quic)
  # What an iPad pairs with: the link, its QR code (qrcodegen) and Bonjour (mdns.h), both as submodules.
  set(DV_QR_DIR ${PROJECT_SOURCE_DIR}/third_party/qr-code-generator/cpp)
  set(DV_MDNS_DIR ${PROJECT_SOURCE_DIR}/third_party/mdns)
  if(NOT EXISTS ${DV_QR_DIR}/qrcodegen.cpp OR NOT EXISTS ${DV_MDNS_DIR}/mdns.h)
    message(FATAL_ERROR "third_party/qr-code-generator or third_party/mdns is missing: run git submodule update --init --recursive")
  endif()
  add_library(dv_pairing STATIC cluster.cpp kept_file.cpp pairing.cpp ${DV_QR_DIR}/qrcodegen.cpp)
  set_source_files_properties(${DV_QR_DIR}/qrcodegen.cpp PROPERTIES COMPILE_OPTIONS -w)
  target_include_directories(dv_pairing PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_include_directories(dv_pairing SYSTEM PRIVATE ${DV_QR_DIR} ${DV_MDNS_DIR})
  target_link_libraries(dv_pairing PUBLIC dv_quic PRIVATE dv_warnings)

  add_executable(davinci-node main.cpp board_list.cpp board_processes.cpp joined_node.cpp node_process.cpp)
  target_link_libraries(davinci-node PRIVATE dv_devices dv_pairing dv_process dv_quic dv_core dv_warnings)
  dv_hide_carried_libraries(davinci-node)
  set_target_properties(davinci-node PROPERTIES INSTALL_RPATH "$ORIGIN")
endif()

# Each part is built when what it needs is there; nothing here stops the parts after it.

# DaVinciProcess: programs as entities, launch specs, cgroup and pidfd supervision, the freezer (needs Linux 5.14).
find_package(Threads REQUIRED)
add_library(dv_process STATIC
  src/process/cgroup.cpp
  src/process/display.cpp
  src/process/hook.cpp
  src/process/keeper.cpp
  src/process/launch.cpp
  src/process/processes.cpp
  src/process/start.cpp
  src/process/supervisor.cpp
  src/process/uhid_device.cpp
  src/process/window_input.cpp
  python/program_run.cpp
)
target_include_directories(dv_process PUBLIC include PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(dv_process PUBLIC dv_core Threads::Threads PRIVATE dv_devices dv_warnings)
add_dependencies(dv_process davinci-launch)

# Controllers, keyboards and mice plugged into this machine, read through evdev.
add_library(dv_devices STATIC src/devices/devices.cpp src/devices/evdev.cpp src/devices/reader.cpp src/devices/usages.cpp)
target_include_directories(dv_devices PUBLIC src include)
target_link_libraries(dv_devices PUBLIC dv_core Threads::Threads PRIVATE dv_warnings)

add_executable(davinci-launch src/process/launcher_main.cpp)
target_include_directories(davinci-launch PRIVATE include)
target_link_libraries(davinci-launch PRIVATE dv_warnings)
if(DV_CARRY_LIBRARIES)
  target_link_options(davinci-launch PRIVATE -static-libstdc++ -static-libgcc)
endif()

# The machine's own Vulkan is loaded by volk (MIT) when the node first draws, so the node also starts where there is none.
include(FetchContent)
set(DV_VULKAN_TAG "vulkan-sdk-1.4.363.0")
FetchContent_Declare(vulkan_headers GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git GIT_TAG ${DV_VULKAN_TAG} GIT_SHALLOW ON SOURCE_SUBDIR _none)
FetchContent_Declare(volk GIT_REPOSITORY https://github.com/zeux/volk.git GIT_TAG ${DV_VULKAN_TAG} GIT_SHALLOW ON SOURCE_SUBDIR _none)
FetchContent_MakeAvailable(vulkan_headers volk)
add_library(dv_volk STATIC ${volk_SOURCE_DIR}/volk.c)
target_include_directories(dv_volk SYSTEM PUBLIC ${vulkan_headers_SOURCE_DIR}/include ${volk_SOURCE_DIR})
target_compile_definitions(dv_volk PUBLIC VK_NO_PROTOTYPES)
target_link_libraries(dv_volk PRIVATE ${CMAKE_DL_LIBS})

# The Vulkan hook layer (davinci/process/hook.hpp): needs only the Vulkan headers; its manifest sits beside it.
add_library(VkLayer_davinci_hook MODULE vkhook/capture.cpp vkhook/connection.cpp vkhook/dispatch.cpp vkhook/layer.cpp)
target_include_directories(VkLayer_davinci_hook PRIVATE include ${PROJECT_SOURCE_DIR}/core/include)
target_include_directories(VkLayer_davinci_hook SYSTEM PRIVATE ${vulkan_headers_SOURCE_DIR}/include)
target_link_libraries(VkLayer_davinci_hook PRIVATE Threads::Threads dv_warnings)
set_target_properties(VkLayer_davinci_hook PROPERTIES PREFIX lib CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
# It is loaded into programs with a C++ library of their own, so only the Vulkan loader's way in is seen from outside.
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/hook-exports.map "{ global: vkNegotiateLoaderLayerInterfaceVersion; local: *; };\n")
target_link_options(VkLayer_davinci_hook PRIVATE LINKER:--version-script,${CMAKE_CURRENT_BINARY_DIR}/hook-exports.map)
if(DV_CARRY_LIBRARIES)
  target_link_options(VkLayer_davinci_hook PRIVATE -static-libstdc++ -static-libgcc)
endif()
file(GENERATE OUTPUT $<TARGET_FILE_DIR:VkLayer_davinci_hook>/VkLayer_davinci_hook.json
     INPUT ${CMAKE_CURRENT_SOURCE_DIR}/vkhook/VkLayer_davinci_hook.json.in)

# One headless compositor per app, on wlroots 0.20 built here with meson.
option(DV_BUILD_COMPOSITOR "Build davinci-compositor (needs meson; builds wlroots 0.20)" OFF)
if(DV_BUILD_COMPOSITOR)
  include(${PROJECT_SOURCE_DIR}/cmake/Wlroots.cmake)
  add_executable(davinci-compositor
    compositor/main.cpp
    compositor/channel.cpp
    compositor/compositor.cpp
    compositor/cursor.cpp
    compositor/keyboard.cpp
    compositor/pen.cpp
    compositor/pointer.cpp
    compositor/server.cpp
    compositor/text_input.cpp
    compositor/touch.cpp
    compositor/xwayland.cpp
    src/process/display.cpp
  )
  target_include_directories(davinci-compositor PRIVATE include)
  target_link_libraries(davinci-compositor PRIVATE dv_wlroots ${CMAKE_DL_LIBS} dv_warnings)
  dv_hide_carried_libraries(davinci-compositor)
endif()

# With agents' code, the node runs a code process and an agent process per board and serves the Clang CLI.
add_subdirectory(compiler)
if(DV_BUILD_CODE_PROCESS)
  add_subdirectory(agent)
  add_subdirectory(agent_process)
  add_subdirectory(python)
  if(TARGET davinci-node)
    target_link_libraries(davinci-node PRIVATE dv_code_process)
    target_compile_definitions(davinci-node PRIVATE DV_CODE_PROCESS=1 DV_CODE_PROCESS_PROGRAM="$<TARGET_FILE:davinci-code-process>"
                               DV_AGENT_PROCESS_PROGRAM="$<TARGET_FILE:davinci-agent-process>")
    add_dependencies(davinci-node davinci-code-process davinci-agent-process davinci-clang davinci dv_python_package)
  endif()
endif()

# The shader compiler: Slang, then SPIRV-Cross for Metal source. Both versions are pinned; every shader record names them.
set(DV_SLANG_DIR "" CACHE PATH "A Slang release unpacked here (it holds lib64/cmake/slang)")
set(DV_SLANG_VERSION "2026.23.1")
set(DV_SPIRV_CROSS_TAG "vulkan-sdk-1.4.363.0")
find_package(slang CONFIG HINTS ${DV_SLANG_DIR}/lib64/cmake/slang)
if(slang_FOUND AND NOT slang_VERSION VERSION_EQUAL DV_SLANG_VERSION)
  message(FATAL_ERROR "Slang ${slang_VERSION} found; shader records are pinned to Slang ${DV_SLANG_VERSION}")
endif()
if(slang_FOUND)
  FetchContent_Declare(spirv_cross
    GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Cross.git
    GIT_TAG ${DV_SPIRV_CROSS_TAG}
    GIT_SHALLOW ON
    SYSTEM)
  foreach(option SPIRV_CROSS_CLI SPIRV_CROSS_ENABLE_TESTS SPIRV_CROSS_ENABLE_HLSL SPIRV_CROSS_ENABLE_CPP SPIRV_CROSS_ENABLE_REFLECT
                 SPIRV_CROSS_ENABLE_C_API SPIRV_CROSS_ENABLE_UTIL SPIRV_CROSS_SHARED)
    set(${option} OFF CACHE BOOL "" FORCE)
  endforeach()
  set(SPIRV_CROSS_SKIP_INSTALL ON CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(spirv_cross)
  # The commit the SPIRV-Cross source really is, so a record never names a tag its compiler was not built from.
  execute_process(COMMAND git -C ${spirv_cross_SOURCE_DIR} rev-parse --short=12 HEAD OUTPUT_VARIABLE DV_SPIRV_CROSS_COMMIT
                  OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE spirv_cross_git)
  if(NOT spirv_cross_git EQUAL 0)
    message(FATAL_ERROR "SPIRV-Cross at ${spirv_cross_SOURCE_DIR} is not a git checkout, so shader records could not name its commit")
  endif()

  add_library(dv_shader_compiler STATIC render/slang_compiler.cpp)
  target_include_directories(dv_shader_compiler PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(dv_shader_compiler PUBLIC dv_core slang::slang PRIVATE spirv-cross-msl dv_warnings)
  target_compile_definitions(dv_shader_compiler PRIVATE DV_SPIRV_CROSS_VERSION="${DV_SPIRV_CROSS_TAG} ${DV_SPIRV_CROSS_COMMIT}")
  add_executable(dv-shaderc tools/shaderc.cpp)
  target_link_libraries(dv-shaderc PRIVATE dv_shader_compiler Threads::Threads dv_warnings)

  # The agent process compiles agents' shaders.
  if(TARGET dv_agent_process)
    target_link_libraries(dv_agent_process PRIVATE dv_shader_compiler)
    target_compile_definitions(dv_agent_process PRIVATE DV_SHADER_COMPILER=1)
  endif()

  # The scene for the iPads is compiled here, once, and lies beside the node with the sources that agents' shaders import.
  if(TARGET davinci-node)
    target_link_libraries(davinci-node PRIVATE dv_shader_compiler dv_stream)
    target_compile_definitions(davinci-node PRIVATE DV_SHADER_COMPILER=1)
    # The programs CI hands out carry Slang's libraries beside them.
    set_target_properties(davinci-node PROPERTIES BUILD_RPATH "$ORIGIN")
    file(GLOB DV_HB_GPU_SHADERS ${PROJECT_SOURCE_DIR}/third_party/harfbuzz/src/hb-gpu*.hlsl)
    file(GLOB DV_SHADERS CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/shaders/*.slang)
    foreach(shader scene_cull scene video model surface)
      set(record ${CMAKE_CURRENT_BINARY_DIR}/shaders/${shader}.record)
      add_custom_command(OUTPUT ${record}
        COMMAND dv-shaderc ${PROJECT_SOURCE_DIR}/shaders/${shader}.slang ${CMAKE_CURRENT_BINARY_DIR}/shaders -I ${PROJECT_SOURCE_DIR}/third_party/harfbuzz/src
        DEPENDS dv-shaderc ${DV_SHADERS} ${DV_HB_GPU_SHADERS}
        VERBATIM)
      list(APPEND DV_SCENE_RECORDS ${record})
    endforeach()
    add_custom_target(dv_node_shaders
      COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:davinci-node>/shaders
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PROJECT_SOURCE_DIR}/shaders/davinci.slang ${PROJECT_SOURCE_DIR}/shaders/scene.slang
              ${PROJECT_SOURCE_DIR}/shaders/scene_cull.slang ${PROJECT_SOURCE_DIR}/shaders/scene_data.slang ${PROJECT_SOURCE_DIR}/shaders/surface.slang
              ${PROJECT_SOURCE_DIR}/shaders/video.slang ${PROJECT_SOURCE_DIR}/shaders/model.slang ${DV_HB_GPU_SHADERS}
              $<TARGET_FILE_DIR:davinci-node>/shaders
      DEPENDS ${DV_SCENE_RECORDS}
      VERBATIM)
    add_dependencies(davinci-node dv_node_shaders)
  endif()

  # The node's renderer: Vulkan, headless.
  add_library(dv_render_node STATIC render/vulkan_device.cpp render/vulkan_sync.cpp)
  target_include_directories(dv_render_node PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(dv_render_node PUBLIC dv_shader_compiler dv_volk PRIVATE dv_warnings)
  add_subdirectory(src/stream)
  message(STATUS "Node renderer: Vulkan ${DV_VULKAN_TAG}, Slang ${slang_VERSION}, SPIRV-Cross ${DV_SPIRV_CROSS_TAG}")
else()
  message(STATUS "Shader compiler and node renderer not built: Slang not found (set DV_SLANG_DIR)")
endif()
