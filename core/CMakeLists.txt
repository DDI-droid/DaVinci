add_library(dv_core STATIC
  src/arena.cpp
  src/bulk.cpp
  src/payloads.cpp
  src/save.cpp
  src/store.cpp
  src/sync.cpp
  src/sync_client.cpp
  src/sync_server.cpp
  src/tcp.cpp
  src/world.cpp
)
target_include_directories(dv_core PUBLIC include)
target_link_libraries(dv_core PUBLIC dv_xxhash PRIVATE dv_warnings)
