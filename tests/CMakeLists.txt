add_executable(dv_tests
  main.cpp
  arena_test.cpp
  bulk_test.cpp
  review_test.cpp
  save_test.cpp
  sync_test.cpp
  store_test.cpp
  world_test.cpp
)
target_link_libraries(dv_tests PRIVATE dv_core dv_doctest dv_warnings)
add_test(NAME dv_tests COMMAND dv_tests)
