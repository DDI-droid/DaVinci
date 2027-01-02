add_executable(dv_tests
  main.cpp
  arena_test.cpp
  bulk_test.cpp
  create_test.cpp
  copy_test.cpp
  deferred_test.cpp
  device_components_test.cpp
  device_pairing_test.cpp
  drawing_payloads_test.cpp
  drawing_size_test.cpp
  float_test.cpp
  hid_test.cpp
  ink_test.cpp
  input_test.cpp
  input_review_test.cpp
  interact_test.cpp
  lasso_test.cpp
  lib_test.cpp
  loading_test.cpp
  machines_test.cpp
  memory_test.cpp
  model_test.cpp
  near_view_test.cpp
  net_contract_test.cpp
  net_reassembly_test.cpp
  net_test.cpp
  order_test.cpp
  render_atlas_test.cpp
  render_cover_test.cpp
  render_description_test.cpp
  render_node_picture_test.cpp
  render_scene_test.cpp
  ranges_test.cpp
  render_shader_test.cpp
  render_video_test.cpp
  render_view_test.cpp
  render_colour_test.cpp
  render_hbgpu_test.cpp
  packs_test.cpp
  payloads_test.cpp
  pencil_test.cpp
  plan_test.cpp
  review_test.cpp
  save_test.cpp
  smoothing_test.cpp
  steady_test.cpp
  store_test.cpp
  stream/follower_test.cpp
  stream/format_test.cpp
  sync_units_test.cpp
  text_test.cpp
  tree_systems_test.cpp
  video_test.cpp
  world_test.cpp
)
target_link_libraries(dv_tests PRIVATE dv_core dv_harfbuzz dv_doctest dv_warnings)
if(TARGET CURL::libcurl)
  find_package(OpenSSL REQUIRED)
  target_sources(dv_tests PRIVATE
    agent_loop_portable_test.cpp
    agent/model_http_test.cpp
    agent/model_stream_test.cpp
    agent/played_model.cpp
    ../node/agent/claude_code.cpp
    ../node/agent/model_claude.cpp
    ../node/agent/model_openai.cpp
    ../node/agent/model_transport.cpp
    ../node/agent/model_settings.cpp
  )
  target_link_libraries(dv_tests PRIVATE CURL::libcurl OpenSSL::SSL OpenSSL::Crypto nlohmann_json::nlohmann_json)
  # Agents run Claude Code on the main node only, which is a Linux machine.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Threads REQUIRED)
    add_executable(dv_claude_stand_in agent/claude_stand_in.cpp)
    target_link_libraries(dv_claude_stand_in PRIVATE nlohmann_json::nlohmann_json dv_warnings Threads::Threads)
    target_sources(dv_tests PRIVATE agent/claude_code_test.cpp)
    target_compile_definitions(dv_tests PRIVATE DV_CLAUDE_STAND_IN="$<TARGET_FILE:dv_claude_stand_in>")
    add_dependencies(dv_tests dv_claude_stand_in)
  endif()
endif()
target_include_directories(dv_tests PRIVATE ${PROJECT_SOURCE_DIR}/node ${PROJECT_SOURCE_DIR}/tests)
target_include_directories(dv_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
target_compile_definitions(dv_tests PRIVATE DV_ASSETS_DIR="${PROJECT_SOURCE_DIR}/assets" DV_TESTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME dv_tests COMMAND dv_tests)

# Each test directory is added when the targets it uses were built.

# Device and scene tests on every backend; gpu/exchange.cpp hands lavapipe's shaders and images to the Metal run.
set(DV_GPU_SHARED gpu/main.cpp gpu/device_test.cpp gpu/scenes_test.cpp gpu/models_test.cpp gpu/one_pass_test.cpp gpu/node_picture_test.cpp gpu/video_test.cpp gpu/exchange.cpp)

# HarfBuzz's CPU rasteriser (hb-raster), the reference the GPU scene's glyph coverage is checked against.
add_library(dv_hb_raster STATIC ${PROJECT_SOURCE_DIR}/third_party/harfbuzz/src/hb-raster-draw.cc ${PROJECT_SOURCE_DIR}/third_party/harfbuzz/src/hb-raster-image.cc)
target_compile_options(dv_hb_raster PRIVATE -w)
target_link_libraries(dv_hb_raster PUBLIC dv_harfbuzz PRIVATE dv_exact_float)

# GPU tests need the node's renderer (Vulkan and Slang); on CI they run on lavapipe.
if(TARGET dv_render_node)
  add_executable(dv_gpu_tests ${DV_GPU_SHARED} gpu/shader_compiler_test.cpp gpu/vulkan_hook.cpp gpu/vulkan_sync_test.cpp
    gpu/vulkan_timing_test.cpp)
  target_link_libraries(dv_gpu_tests PRIVATE dv_render_node dv_hb_raster dv_doctest dv_warnings)
  target_include_directories(dv_gpu_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_include_directories(dv_gpu_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
  target_compile_definitions(dv_gpu_tests PRIVATE DV_SHADERS_DIR="${PROJECT_SOURCE_DIR}/shaders"
    DV_HARFBUZZ_DIR="${PROJECT_SOURCE_DIR}/third_party/harfbuzz/src" DV_ASSETS_DIR="${PROJECT_SOURCE_DIR}/assets"
    DV_TESTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  add_test(NAME dv_gpu_tests COMMAND dv_gpu_tests)
endif()

if(TARGET dv_stream)
  add_subdirectory(stream)
endif()

if(TARGET dv_quic)
  add_subdirectory(quic)
endif()

if(TARGET dv_process AND TARGET davinci-launch)
  add_subdirectory(process)
endif()

if(TARGET dv_code_process)
  add_subdirectory(python)
endif()

if(TARGET dv_devices)
  add_subdirectory(devices)
endif()

if(TARGET dv_process AND TARGET davinci-compositor)
  add_subdirectory(compositor)
endif()

# The iPad's Metal backend on the Mac's GPU; on CI on the macOS runner.
if(TARGET dv_render_metal)
  add_executable(dv_metal_tests ${DV_GPU_SHARED} gpu/metal_device_test.cpp gpu/metal_adopt_test.mm gpu/metal_frames_test.mm gpu/metal_video_test.mm gpu/metal_hook.cpp)
  set_source_files_properties(gpu/metal_adopt_test.mm gpu/metal_frames_test.mm gpu/metal_video_test.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
  target_link_libraries(dv_metal_tests PRIVATE dv_render_metal dv_hb_raster dv_doctest dv_warnings)
  target_include_directories(dv_metal_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_include_directories(dv_metal_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
  target_compile_definitions(dv_metal_tests PRIVATE DV_ASSETS_DIR="${PROJECT_SOURCE_DIR}/assets" DV_TESTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  add_test(NAME dv_metal_tests COMMAND dv_metal_tests)
endif()

# Agent code's tests start davinci-node, which needs the QUIC transport.
if(DV_BUILD_NODE AND DV_BUILD_CODE_PROCESS AND TARGET davinci-node)
  add_subdirectory(agent)
elseif(DV_BUILD_NODE AND DV_BUILD_CODE_PROCESS)
  message(WARNING "agent code's tests need davinci-node: configure with -DDV_BUILD_QUIC=ON")
endif()
# Agents' code as an iPad runs it.
if(TARGET dv_ipad_code)
  add_subdirectory(ipad_code)
endif()
add_subdirectory(compiler)
if(TARGET dv_agent_process AND TARGET dv_shader_compiler)
  add_subdirectory(agent_shaders)
endif()
