add_executable(davinci-node main.cpp)
target_link_libraries(davinci-node PRIVATE dv_core dv_warnings)

if(DV_BUILD_AGENT)
  add_subdirectory(agent)
endif()
