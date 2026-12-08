add_executable(davinci-node main.cpp)
target_link_libraries(davinci-node PRIVATE dv_core dv_warnings)

# The node's renderer: Vulkan (headless) and the Slang compiler. Built when both are found.
set(DV_SLANG_DIR "" CACHE PATH "A Slang release unpacked here (it holds lib64/cmake/slang)")
find_package(Vulkan 1.3)
find_package(slang CONFIG HINTS ${DV_SLANG_DIR}/lib64/cmake/slang)
if(Vulkan_FOUND AND slang_FOUND)
  add_library(dv_render_node STATIC render/vulkan_device.cpp render/slang_compiler.cpp)
  target_include_directories(dv_render_node PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(dv_render_node PUBLIC dv_core Vulkan::Vulkan slang::slang PRIVATE dv_warnings)
  set(DV_HAS_RENDER_NODE ON PARENT_SCOPE)
  message(STATUS "Node renderer: Vulkan ${Vulkan_VERSION}, Slang ${slang_VERSION}")
else()
  message(STATUS "Node renderer not built: Vulkan found=${Vulkan_FOUND}, Slang found=${slang_FOUND} (set DV_SLANG_DIR)")
endif()

# With agent code, the node runs each board's agent process and serves the Clang CLI.
if(DV_BUILD_AGENT)
  add_subdirectory(agent)
  target_link_libraries(davinci-node PRIVATE dv_agent)
  target_compile_definitions(davinci-node PRIVATE DV_AGENT=1 DV_AGENT_PROGRAM="$<TARGET_FILE:davinci-agent>")
  add_dependencies(davinci-node davinci-agent davinci-clang)
endif()
