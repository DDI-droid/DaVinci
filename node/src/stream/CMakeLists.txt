# What a node draws, on its way to the iPad. NVIDIA's encoder is loaded when it runs, by FFmpeg's MIT-licensed headers for it.
include(FetchContent)
FetchContent_Declare(nv_codec_headers
  GIT_REPOSITORY https://github.com/FFmpeg/nv-codec-headers.git
  GIT_TAG n12.1.14.0
  GIT_SHALLOW ON
  SOURCE_SUBDIR _none)
FetchContent_MakeAvailable(nv_codec_headers)

add_library(dv_stream STATIC nvenc.cpp passes.cpp picture.cpp pictures.cpp squares.cpp)
target_include_directories(dv_stream SYSTEM PRIVATE ${nv_codec_headers_SOURCE_DIR}/include)
target_link_libraries(dv_stream PUBLIC dv_render_node PRIVATE dv_warnings ${CMAKE_DL_LIBS})
