cmake_minimum_required(VERSION 3.20)
project(davinci_native CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

add_subdirectory(render)
add_subdirectory(encode)
add_subdirectory(capture)
add_subdirectory(scene)
