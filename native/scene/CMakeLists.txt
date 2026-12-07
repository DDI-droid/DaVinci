# The core scene graph: Element (board-facing, hierarchical) and
# DaVinciElement (the universal GPU-leaf every rendered Element owns one of).
# No GL/CUDA dependency -- pure data + tree structure.

add_library(davinci_scene STATIC
    element.cpp
    davinci_element.cpp
)
target_include_directories(davinci_scene PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

add_executable(scene_probe probe_main.cpp)
target_link_libraries(scene_probe PRIVATE davinci_scene)
