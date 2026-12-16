set(DV_BENCH_FLAGS -O3 -march=native -DNDEBUG)

# The core is compiled into each benchmark at the same flags as the code it is compared with.
add_executable(bench_store ecs/bench_store.cpp ${PROJECT_SOURCE_DIR}/core/src/arena.cpp ${PROJECT_SOURCE_DIR}/core/src/store.cpp
                           ${PROJECT_SOURCE_DIR}/core/src/world.cpp
                           ${PROJECT_SOURCE_DIR}/core/src/payloads.cpp)
target_include_directories(bench_store PRIVATE ${PROJECT_SOURCE_DIR}/core/include)
target_link_libraries(bench_store PRIVATE dv_xxhash)
target_compile_options(bench_store PRIVATE ${DV_BENCH_FLAGS})

add_executable(store_micro ecs/store_micro.cpp ${PROJECT_SOURCE_DIR}/core/src/arena.cpp ${PROJECT_SOURCE_DIR}/core/src/store.cpp
                           ${PROJECT_SOURCE_DIR}/core/src/world.cpp
                           ${PROJECT_SOURCE_DIR}/core/src/payloads.cpp)
target_include_directories(store_micro PRIVATE ${PROJECT_SOURCE_DIR}/core/include)
target_link_libraries(store_micro PRIVATE dv_xxhash)
target_compile_options(store_micro PRIVATE ${DV_BENCH_FLAGS})

add_executable(bench_prototype ecs/prototype/bench_prototype.cpp)
target_compile_options(bench_prototype PRIVATE ${DV_BENCH_FLAGS})

add_executable(bench_paired ecs/paired.cpp ${PROJECT_SOURCE_DIR}/core/src/arena.cpp ${PROJECT_SOURCE_DIR}/core/src/store.cpp
                            ${PROJECT_SOURCE_DIR}/core/src/world.cpp
                           ${PROJECT_SOURCE_DIR}/core/src/payloads.cpp)
target_include_directories(bench_paired PRIVATE ${PROJECT_SOURCE_DIR}/core/include)
target_link_libraries(bench_paired PRIVATE dv_xxhash)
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
add_executable(bench_store_ids ids/store_ids.cpp)
target_link_libraries(bench_store_ids PRIVATE dv_core)
target_compile_options(bench_store_ids PRIVATE ${DV_EXPERIMENT_FLAGS})
add_executable(bench_store_peak ids/store_peak.cpp)
target_link_libraries(bench_store_peak PRIVATE dv_core)
target_compile_options(bench_store_peak PRIVATE ${DV_EXPERIMENT_FLAGS})

add_executable(bench_steady ids/steady_tables.cpp)
target_link_libraries(bench_steady PRIVATE dv_core)
target_compile_options(bench_steady PRIVATE ${DV_EXPERIMENT_FLAGS})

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

add_executable(bench_net net/network_stack.cpp)
target_link_libraries(bench_net PRIVATE dv_core)
target_compile_options(bench_net PRIVATE ${DV_EXPERIMENT_FLAGS})

# The step handoff through the board process; the bench starts its own process too, so it exports the core.
if(TARGET dv_board_process)
  add_executable(bench_board_process_handoff agent/handoff.cpp)
  target_link_libraries(bench_board_process_handoff PRIVATE dv_board_process)
  target_link_options(bench_board_process_handoff PRIVATE "LINKER:--whole-archive" "$<TARGET_FILE:dv_core>" "LINKER:--no-whole-archive")
  set_target_properties(bench_board_process_handoff PROPERTIES ENABLE_EXPORTS ON)
  target_compile_options(bench_board_process_handoff PRIVATE ${DV_EXPERIMENT_FLAGS})
  add_dependencies(bench_board_process_handoff dv_clang)
endif()

# The QUIC benchmark between two network namespaces on CI, built when the transport is.
if(TARGET dv_quic)
  add_executable(quic_bench quic/quic_bench.cpp)
  target_link_libraries(quic_bench PRIVATE dv_quic)
  target_compile_options(quic_bench PRIVATE -O2)
  # Raw picoquic on its own loop built for select, R11c's CPU yardstick, run on the same path in the same job.
  find_package(OpenSSL REQUIRED)
  add_executable(rt_picoquic_select quic/reference/rt_picoquic.c quic/reference/no_qlog.c ${PROJECT_SOURCE_DIR}/third_party/picoquic/picoquic/sockloop.c)
  target_compile_definitions(rt_picoquic_select PRIVATE $<TARGET_PROPERTY:picoquic-core,COMPILE_DEFINITIONS> PICOQUIC_USES_SELECT)
  target_compile_options(rt_picoquic_select PRIVATE $<TARGET_PROPERTY:picoquic-core,COMPILE_OPTIONS>)
  target_include_directories(rt_picoquic_select PRIVATE $<TARGET_PROPERTY:picoquic-core,INCLUDE_DIRECTORIES>)
  target_link_libraries(rt_picoquic_select PRIVATE picoquic-core OpenSSL::SSL OpenSSL::Crypto)
  # Settings audit only: each connection's sends and arrivals where the loop calls picoquic, counted the same way in both binaries.
  add_library(dv_sendwatch OBJECT quic/reference/sendwatch.c)
  target_compile_definitions(dv_sendwatch PRIVATE $<TARGET_PROPERTY:picoquic-core,COMPILE_DEFINITIONS>)
  target_include_directories(dv_sendwatch PRIVATE $<TARGET_PROPERTY:picoquic-core,INCLUDE_DIRECTORIES>)
  foreach(watched quic_bench rt_picoquic_select)
    target_sources(${watched} PRIVATE $<TARGET_OBJECTS:dv_sendwatch>)
    target_link_options(${watched} PRIVATE "LINKER:--wrap=picoquic_prepare_next_packet_ex" "LINKER:--wrap=picoquic_incoming_packet_ex")
  endforeach()
  # The D1 check: plain picoquic records on one shared stream or a stream each, on the same loop and flags as the yardstick.
  add_executable(d1_streams quic/reference/d1_streams.c ${PROJECT_SOURCE_DIR}/third_party/picoquic/picoquic/sockloop.c)
  target_compile_definitions(d1_streams PRIVATE $<TARGET_PROPERTY:picoquic-core,COMPILE_DEFINITIONS> PICOQUIC_USES_SELECT)
  target_compile_options(d1_streams PRIVATE $<TARGET_PROPERTY:picoquic-core,COMPILE_OPTIONS>)
  target_include_directories(d1_streams PRIVATE $<TARGET_PROPERTY:picoquic-core,INCLUDE_DIRECTORIES>)
  target_link_libraries(d1_streams PRIVATE picoquic-core OpenSSL::SSL OpenSSL::Crypto)
endif()
