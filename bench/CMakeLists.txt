set(DV_BENCH_FLAGS -O3 -march=native -DNDEBUG)

# The core's measured files are compiled into each benchmark at the same flags as the code it is compared with; dv_core brings the rest.
add_executable(bench_store ecs/bench_store.cpp ${PROJECT_SOURCE_DIR}/core/src/arena.cpp ${PROJECT_SOURCE_DIR}/core/src/store.cpp
                           ${PROJECT_SOURCE_DIR}/core/src/kept.cpp ${PROJECT_SOURCE_DIR}/core/src/world.cpp
                           ${PROJECT_SOURCE_DIR}/core/src/payloads.cpp)
target_link_libraries(bench_store PRIVATE dv_core dv_blake3)
target_compile_options(bench_store PRIVATE ${DV_BENCH_FLAGS})

add_executable(store_micro ecs/store_micro.cpp ${PROJECT_SOURCE_DIR}/core/src/arena.cpp ${PROJECT_SOURCE_DIR}/core/src/store.cpp
                           ${PROJECT_SOURCE_DIR}/core/src/kept.cpp ${PROJECT_SOURCE_DIR}/core/src/world.cpp
                           ${PROJECT_SOURCE_DIR}/core/src/payloads.cpp)
target_link_libraries(store_micro PRIVATE dv_core dv_blake3)
target_compile_options(store_micro PRIVATE ${DV_BENCH_FLAGS})

add_executable(bench_prototype ecs/prototype/bench_prototype.cpp)
target_compile_options(bench_prototype PRIVATE ${DV_BENCH_FLAGS})

add_executable(bench_paired ecs/paired.cpp ${PROJECT_SOURCE_DIR}/core/src/arena.cpp ${PROJECT_SOURCE_DIR}/core/src/store.cpp
                            ${PROJECT_SOURCE_DIR}/core/src/kept.cpp ${PROJECT_SOURCE_DIR}/core/src/world.cpp
                           ${PROJECT_SOURCE_DIR}/core/src/payloads.cpp)
target_link_libraries(bench_paired PRIVATE dv_core dv_blake3)
target_compile_options(bench_paired PRIVATE ${DV_BENCH_FLAGS})

# Id lookup and ink encoding experiments; also built on macOS (arm64), so no -march=native there.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
  set(DV_EXPERIMENT_FLAGS -O3 -march=native -DNDEBUG)
else()
  set(DV_EXPERIMENT_FLAGS -O3 -DNDEBUG)
endif()
add_executable(bench_ids ids/id_index.cpp)
target_compile_options(bench_ids PRIVATE ${DV_EXPERIMENT_FLAGS})
add_executable(bench_store_growth ecs/store_growth.cpp)
target_link_libraries(bench_store_growth PRIVATE dv_core)
target_compile_options(bench_store_growth PRIVATE ${DV_EXPERIMENT_FLAGS})
add_executable(bench_create ecs/create.cpp)
target_link_libraries(bench_create PRIVATE dv_core)
target_compile_options(bench_create PRIVATE ${DV_EXPERIMENT_FLAGS})
add_executable(bench_own_systems ecs/own_systems.cpp)
target_link_libraries(bench_own_systems PRIVATE dv_core)
target_compile_options(bench_own_systems PRIVATE ${DV_EXPERIMENT_FLAGS})
target_compile_definitions(bench_own_systems PRIVATE DV_ASSETS_DIR="${PROJECT_SOURCE_DIR}/assets")
add_executable(bench_parallel ecs/parallel.cpp)
target_link_libraries(bench_parallel PRIVATE dv_core)
target_compile_options(bench_parallel PRIVATE ${DV_EXPERIMENT_FLAGS})
add_executable(bench_searches bulk/searches.cpp)
target_link_libraries(bench_searches PRIVATE dv_core)
target_compile_options(bench_searches PRIVATE ${DV_EXPERIMENT_FLAGS})
add_executable(bench_store_ids ids/store_ids.cpp)
target_link_libraries(bench_store_ids PRIVATE dv_core)
target_compile_options(bench_store_ids PRIVATE ${DV_EXPERIMENT_FLAGS})
add_executable(bench_store_peak ids/store_peak.cpp)
target_link_libraries(bench_store_peak PRIVATE dv_core)
target_compile_options(bench_store_peak PRIVATE ${DV_EXPERIMENT_FLAGS})

add_executable(bench_steady ids/steady_tables.cpp)
target_link_libraries(bench_steady PRIVATE dv_core)
target_compile_options(bench_steady PRIVATE ${DV_EXPERIMENT_FLAGS})

add_executable(bench_copies ecs/async_copies.cpp)
target_link_libraries(bench_copies PRIVATE dv_core)
target_compile_options(bench_copies PRIVATE ${DV_EXPERIMENT_FLAGS})

add_executable(bench_handoff handoff/handoff_bench.cpp)
target_link_libraries(bench_handoff PRIVATE dv_core)
target_compile_options(bench_handoff PRIVATE ${DV_BENCH_FLAGS})

add_executable(bench_ink ink/ink_bench.cpp)
target_include_directories(bench_ink SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
target_link_libraries(bench_ink PRIVATE dv_core)
target_compile_options(bench_ink PRIVATE ${DV_EXPERIMENT_FLAGS})

add_executable(bench_packs save/payload_packs.cpp)
target_link_libraries(bench_packs PRIVATE dv_core)
target_compile_options(bench_packs PRIVATE ${DV_EXPERIMENT_FLAGS})

add_executable(bench_open save/open_board.cpp)
target_link_libraries(bench_open PRIVATE dv_core)
target_compile_options(bench_open PRIVATE ${DV_EXPERIMENT_FLAGS})

add_executable(bench_net net/network_stack.cpp)
target_link_libraries(bench_net PRIVATE dv_core)
target_compile_options(bench_net PRIVATE ${DV_EXPERIMENT_FLAGS})

# The step handoff through the code process; the bench starts its own process too, so it exports the core.
if(TARGET dv_code_process)
  add_executable(bench_code_process_handoff agent/handoff.cpp)
  target_link_libraries(bench_code_process_handoff PRIVATE dv_runs_agent_code)
  set_target_properties(bench_code_process_handoff PROPERTIES ENABLE_EXPORTS ON)
  target_compile_options(bench_code_process_handoff PRIVATE ${DV_EXPERIMENT_FLAGS})
  add_dependencies(bench_code_process_handoff davinci-agent-process)
endif()

# The QUIC benchmark between two network namespaces on CI, built when the transport is.
if(TARGET dv_quic)
  add_executable(quic_bench quic/quic_bench.cpp)
  target_link_libraries(quic_bench PRIVATE dv_quic)
  target_compile_options(quic_bench PRIVATE -O2)
  # An iPad's world and the main node's over loopback: several iPads on one board, streams, and taps over a wire. Each is a program of its own, as what quic_bench links moves its numbers.
  foreach(name share streams wires)
    add_executable(bench_${name} quic/${name}_bench.cpp)
    target_link_libraries(bench_${name} PRIVATE dv_quic)
    target_compile_options(bench_${name} PRIVATE -O2)
  endforeach()
  # Boards of up to a million things: a main node and an iPad, drawn with Metal where there is Metal.
  add_executable(bench_big big/big_bench.cpp big/board.cpp big/measure.cpp big/show.cpp)
  target_link_libraries(bench_big PRIVATE dv_quic)
  target_include_directories(bench_big SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/stb)
  target_compile_definitions(bench_big PRIVATE DV_ASSETS_DIR="${PROJECT_SOURCE_DIR}/assets")
  target_compile_options(bench_big PRIVATE -O2)
  if(TARGET dv_render_metal)
    target_sources(bench_big PRIVATE big/gpu_metal.mm)
    set_source_files_properties(big/gpu_metal.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
    target_link_libraries(bench_big PRIVATE dv_render_metal)
  else()
    target_sources(bench_big PRIVATE big/gpu_none.cpp)
  endif()
  # Raw picoquic on its own loop built for select, R11c's CPU yardstick, run on the same path in the same job.
  find_package(OpenSSL REQUIRED)
  add_executable(rt_picoquic_select quic/reference/rt_picoquic.c quic/reference/no_qlog.c ${PROJECT_SOURCE_DIR}/third_party/picoquic/picoquic/sockloop.c)
  target_compile_definitions(rt_picoquic_select PRIVATE $<TARGET_PROPERTY:picoquic-core,COMPILE_DEFINITIONS> PICOQUIC_USES_SELECT)
  target_compile_options(rt_picoquic_select PRIVATE $<TARGET_PROPERTY:picoquic-core,COMPILE_OPTIONS>)
  target_include_directories(rt_picoquic_select PRIVATE $<TARGET_PROPERTY:picoquic-core,INCLUDE_DIRECTORIES>)
  target_link_libraries(rt_picoquic_select PRIVATE picoquic-core OpenSSL::SSL OpenSSL::Crypto)
  # The D1 check: plain picoquic records on one shared stream or a stream each, on the same loop and flags as the yardstick.
  add_executable(d1_streams quic/reference/d1_streams.c ${PROJECT_SOURCE_DIR}/third_party/picoquic/picoquic/sockloop.c)
  target_compile_definitions(d1_streams PRIVATE $<TARGET_PROPERTY:picoquic-core,COMPILE_DEFINITIONS> PICOQUIC_USES_SELECT)
  target_compile_options(d1_streams PRIVATE $<TARGET_PROPERTY:picoquic-core,COMPILE_OPTIONS>)
  target_include_directories(d1_streams PRIVATE $<TARGET_PROPERTY:picoquic-core,INCLUDE_DIRECTORIES>)
  target_link_libraries(d1_streams PRIVATE picoquic-core OpenSSL::SSL OpenSSL::Crypto)
endif()
