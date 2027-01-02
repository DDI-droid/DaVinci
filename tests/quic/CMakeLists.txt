add_executable(dv_quic_tests
  main.cpp
  support.cpp
  address_test.cpp
  after_cut_test.cpp
  app_test.cpp
  basic_test.cpp
  board_door_test.cpp
  board_id_test.cpp
  cluster_list_test.cpp
  create_test.cpp
  drawing_size_test.cpp
  drop_test.cpp
  fit_test.cpp
  held_test.cpp
  interop_test.cpp
  join_test.cpp
  lasso_test.cpp
  live_sync_test.cpp
  loading_test.cpp
  model_test.cpp
  near_view_test.cpp
  network_test.cpp
  other_nodes_wires_test.cpp
  pairing_test.cpp
  pause_test.cpp
  pencil_test.cpp
  reach_test.cpp
  share_test.cpp
  smoothing_test.cpp
  step_rate_test.cpp
  streams_test.cpp
  sync_board_test.cpp
  sync_crash_test.cpp
  sync_sim_test.cpp
  sync_test.cpp
  trackpad_test.cpp
  tree_systems_test.cpp
  udp_test.cpp
  wire_test.cpp
  wires_bytes_test.cpp
  wires_test.cpp
)
target_link_libraries(dv_quic_tests PRIVATE dv_quic dv_doctest dv_warnings)
target_include_directories(dv_quic_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_definitions(dv_quic_tests PRIVATE DV_ASSETS_DIR="${PROJECT_SOURCE_DIR}/assets" DV_TESTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/..")
add_test(NAME dv_quic_tests COMMAND dv_quic_tests)
