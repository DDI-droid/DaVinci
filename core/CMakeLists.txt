# Results match across x86, the GB10 and the iPad: the compiler never fuses a multiply and an add into one rounding.
add_library(dv_exact_float INTERFACE)
target_compile_options(dv_exact_float INTERFACE -ffp-contract=off)

# HarfBuzz, with its GPU encoders for glyph outlines and colour glyphs (hb-gpu), which share harfbuzz.cc's static data.
set(DV_HB_SRC ${PROJECT_SOURCE_DIR}/third_party/harfbuzz/src)
add_library(dv_harfbuzz STATIC ${DV_HB_SRC}/harfbuzz.cc ${DV_HB_SRC}/hb-gpu.cc ${DV_HB_SRC}/hb-gpu-draw.cc ${DV_HB_SRC}/hb-gpu-paint.cc)
target_include_directories(dv_harfbuzz SYSTEM PUBLIC ${PROJECT_SOURCE_DIR}/third_party/harfbuzz/src)
target_compile_options(dv_harfbuzz PRIVATE -w)
target_link_libraries(dv_harfbuzz PRIVATE dv_exact_float)

# Bidi levels and script runs (UAX #9, UAX #24).
add_library(dv_sheenbidi STATIC ${PROJECT_SOURCE_DIR}/third_party/sheenbidi/Source/SheenBidi.c)
target_include_directories(dv_sheenbidi SYSTEM PUBLIC ${PROJECT_SOURCE_DIR}/third_party/sheenbidi/Headers)
target_compile_definitions(dv_sheenbidi PRIVATE SB_CONFIG_UNITY)
target_compile_options(dv_sheenbidi PRIVATE -w)

# Line breaking (UAX #14).
set(DV_UNIBREAK ${PROJECT_SOURCE_DIR}/third_party/libunibreak/src)
add_library(dv_unibreak STATIC
  ${DV_UNIBREAK}/unibreakbase.c
  ${DV_UNIBREAK}/unibreakdef.c
  ${DV_UNIBREAK}/linebreak.c
  ${DV_UNIBREAK}/linebreakdata.c
  ${DV_UNIBREAK}/linebreakdef.c
  ${DV_UNIBREAK}/eastasianwidthdef.c
  ${DV_UNIBREAK}/emojidef.c
)
target_include_directories(dv_unibreak SYSTEM PUBLIC ${DV_UNIBREAK})
target_compile_options(dv_unibreak PRIVATE -w)

add_library(dv_core STATIC
  src/arena.cpp
  src/async_systems.cpp
  src/board_reader.cpp
  src/bulk.cpp
  src/copy.cpp
  src/crc32c.cpp
  src/hid.cpp
  src/input.cpp
  src/kept.cpp
  src/net/loopback.cpp
  src/net/reassembly.cpp
  src/net/scheduler.cpp
  src/agent_types.cpp
  src/packed.cpp
  src/packs.cpp
  src/payloads.cpp
  src/plan.cpp
  src/save.cpp
  src/session.cpp
  src/spatial.cpp
  src/store.cpp
  src/sync.cpp
  src/world.cpp
  src/lib/board.cpp
  src/lib/device.cpp
  src/lib/freehand.cpp
  src/lib/ink.cpp
  src/lib/ink_interact.cpp
  src/lib/input_device.cpp
  src/lib/interact.cpp
  src/lib/lasso.cpp
  src/lib/loader.cpp
  src/lib/machines.cpp
  src/lib/media.cpp
  src/lib/model_mesh.cpp
  src/lib/order.cpp
  src/lib/picking.cpp
  src/lib/process.cpp
  src/lib/routing.cpp
  src/lib/share.cpp
  src/lib/stream_flows.cpp
  src/lib/streams.cpp
  src/lib/surface_stream.cpp
  src/lib/text.cpp
  src/lib/text_fonts.cpp
  src/lib/text_layout.cpp
  src/lib/text_payload.cpp
  src/lib/trackpad.cpp
  src/lib/tree_sync.cpp
  src/lib/tree_systems.cpp
  src/lib/vendor_impl.cpp
  src/lib/video_file.cpp
  src/lib/voice.cpp
  src/lib/wires.cpp
  src/render/description.cpp
  src/render/image_tags.cpp
  src/render/lasso_lines.cpp
  src/render/model_look.cpp
  src/render/shader.cpp
  src/render/atlas.cpp
  src/render/cover.cpp
  src/render/colour.cpp
  src/render/gpu_scene.cpp
  src/render/payload_view.cpp
  src/render/ranges.cpp
  src/render/ready_made.cpp
  src/render/renderer.cpp
  src/render/smoothing.cpp
  src/render/video_player.cpp
  src/render/world_data.cpp
)
target_include_directories(dv_core PUBLIC include)
target_include_directories(dv_core SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb ${PROJECT_SOURCE_DIR}/third_party/cgltf)
target_link_libraries(dv_core PUBLIC dv_xxhash dv_exact_float PRIVATE dv_blake3 dv_harfbuzz dv_sheenbidi dv_unibreak dv_warnings)
# Clang's way already: a file's functions may be inlined into each other, though the code can stand anywhere.
target_compile_options(dv_core PRIVATE $<$<CXX_COMPILER_ID:GNU>:-fno-semantic-interposition>)
set_source_files_properties(src/lib/vendor_impl.cpp PROPERTIES COMPILE_OPTIONS -w)
# g++ 12.3's vectoriser drops the low half of split(), which puts far-away things slightly off.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION MATCHES "^12\\.")
  set_source_files_properties(src/render/world_data.cpp PROPERTIES COMPILE_OPTIONS -fno-tree-slp-vectorize)
endif()

option(DV_BUILD_IPAD_CODE "Build what runs agents' code on an iPad (needs Rust)" OFF)
if(DV_BUILD_IPAD_CODE)
  add_subdirectory(src/ipad_code)
endif()

# The iPad's renderer backend, Metal; on a Mac it runs the Metal tests.
if(APPLE)
  add_library(dv_render_metal STATIC apple/metal_device.mm apple/surface_gpu.mm apple/surface_textures.mm apple/video_decoder.mm apple/video_pictures.mm)
  target_include_directories(dv_render_metal PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_options(dv_render_metal PRIVATE -fobjc-arc)
  target_link_libraries(dv_render_metal PUBLIC dv_core "-framework Metal" "-framework Foundation" "-framework CoreMedia" "-framework CoreVideo" "-framework VideoToolbox"
    PRIVATE dv_warnings)
endif()

# The QUIC transport (picoquic over picotls and OpenSSL), built from the submodules; the iPad builds the same sources.
option(DV_BUILD_QUIC "Build the QUIC transport (needs OpenSSL)" OFF)
if(DV_BUILD_QUIC)
  find_package(OpenSSL REQUIRED)
  set(DV_PICOQUIC_DIR ${PROJECT_SOURCE_DIR}/third_party/picoquic)
  set(DV_PICOTLS_DIR ${PROJECT_SOURCE_DIR}/third_party/picotls)
  if(NOT EXISTS ${DV_PICOQUIC_DIR}/CMakeLists.txt OR NOT EXISTS ${DV_PICOTLS_DIR}/CMakeLists.txt)
    message(FATAL_ERROR "third_party/picoquic or third_party/picotls is missing: run git submodule update --init --recursive")
  endif()
  set(PICOQUIC_FETCH_PTLS ON CACHE BOOL "" FORCE)
  set(FETCHCONTENT_SOURCE_DIR_PICOTLS ${DV_PICOTLS_DIR} CACHE PATH "" FORCE)
  set(DISABLE_DEBUG_PRINTF ON CACHE BOOL "" FORCE)
  set(BUILD_DEMO OFF CACHE BOOL "" FORCE)
  set(BUILD_HTTP OFF CACHE BOOL "" FORCE)
  set(BUILD_PQBENCH OFF CACHE BOOL "" FORCE)
  set(BUILD_LOGLIB OFF CACHE BOOL "" FORCE)
  set(BUILD_LOGREADER OFF CACHE BOOL "" FORCE)
  set(BUILD_PICO_SIM OFF CACHE BOOL "" FORCE)
  set(picoquic_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  add_subdirectory(${DV_PICOQUIC_DIR} picoquic EXCLUDE_FROM_ALL)
  # picotls sets up its logging without a lock, so two stacks race; nothing here uses it.
  target_compile_definitions(picotls-core PUBLIC PTLS_HAVE_LOG=0)

  # Port mapping: UPnP IGD through miniupnpc, PCP and NAT-PMP through libpcpnatpmp.
  set(DV_MINIUPNPC_DIR ${PROJECT_SOURCE_DIR}/third_party/miniupnp/miniupnpc)
  set(DV_PCPNATPMP_DIR ${PROJECT_SOURCE_DIR}/third_party/libpcpnatpmp)
  if(NOT EXISTS ${DV_MINIUPNPC_DIR}/CMakeLists.txt OR NOT EXISTS ${DV_PCPNATPMP_DIR}/CMakeLists.txt)
    message(FATAL_ERROR "third_party/miniupnp or third_party/libpcpnatpmp is missing: run git submodule update --init --recursive")
  endif()
  set(UPNPC_BUILD_STATIC ON CACHE BOOL "" FORCE)
  set(UPNPC_BUILD_SHARED OFF CACHE BOOL "" FORCE)
  set(UPNPC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(UPNPC_BUILD_SAMPLE OFF CACHE BOOL "" FORCE)
  set(UPNPC_NO_INSTALL ON CACHE BOOL "" FORCE)
  add_subdirectory(${DV_MINIUPNPC_DIR} miniupnpc EXCLUDE_FROM_ALL)
  set(BUILD_CLI_CLIENT OFF CACHE BOOL "" FORCE)
  set(BUILD_SERVER OFF CACHE BOOL "" FORCE)
  set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
  add_subdirectory(${DV_PCPNATPMP_DIR} pcpnatpmp EXCLUDE_FROM_ALL)
  # The iOS SDK leaves out net/route.h, which libpcpnatpmp's gateway lookup includes; the macOS SDK's copy describes the same kernel's routing messages.
  if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    execute_process(COMMAND xcrun --sdk macosx --show-sdk-path OUTPUT_VARIABLE DV_MACOS_SDK OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    file(COPY ${DV_MACOS_SDK}/usr/include/net/route.h DESTINATION ${CMAKE_CURRENT_BINARY_DIR}/ios-route/net)
    target_include_directories(pcpnatpmp SYSTEM PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/ios-route)
  endif()

  # One stack on every machine; only the platform layer under it differs: epoll, netlink and recvmmsg/GSO/GRO on Linux, kqueue, the path monitor and recvmsg/sendmsg on Apple (macOS and iOS alike).
  if(APPLE)
    set(DV_QUIC_PLATFORM src/net/quic/platform_apple.cpp src/net/quic/udp_apple.cpp)
  else()
    set(DV_QUIC_PLATFORM src/net/quic/platform_linux.cpp src/net/quic/udp_linux.cpp)
  endif()
  add_library(dv_quic STATIC
    src/net/quic/carry.cpp
    src/net/quic/credit.c
    src/net/quic/link.cpp
    src/net/quic/loop.cpp
    src/net/quic/port_mapping.cpp
    src/net/quic/probe.c
    src/net/quic/quic_stack.cpp
    src/net/quic/receive.cpp
    src/net/quic/resolver.cpp
    src/net/quic/tls.cpp
    src/net/quic/transmit.cpp
    src/net/quic/udp.cpp
    src/net/quic/wire.cpp
    src/net/cluster.cpp
    src/net/network.cpp
    ${DV_QUIC_PLATFORM}
  )
  target_include_directories(dv_quic PUBLIC include)
  target_include_directories(dv_quic SYSTEM PRIVATE ${DV_PICOTLS_DIR}/include ${DV_PICOQUIC_DIR}/picoquic ${DV_MINIUPNPC_DIR}/include ${DV_PCPNATPMP_DIR}/lib/include)
  target_link_libraries(dv_quic PUBLIC dv_core picoquic-core OpenSSL::SSL OpenSSL::Crypto PRIVATE libminiupnpc-static pcpnatpmp dv_warnings)
  # The commit a machine names in its first message to the main node, and to a peer it turns away for its network version.
  execute_process(COMMAND git rev-parse HEAD WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} OUTPUT_VARIABLE DV_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  set_property(SOURCE src/net/quic/quic_stack.cpp APPEND PROPERTY COMPILE_DEFINITIONS "DV_COMMIT=\"${DV_COMMIT}\"")
  if(APPLE)
    target_link_libraries(dv_quic PUBLIC "-framework Network")
  endif()
endif()
