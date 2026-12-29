# What a node draws, on its way to the iPad. NVIDIA's encoder is loaded when it runs, by FFmpeg's MIT-licensed headers for it.
include(FetchContent)
FetchContent_Declare(nv_codec_headers
  GIT_REPOSITORY https://github.com/FFmpeg/nv-codec-headers.git
  GIT_TAG 1889e62e2d35ff7aa9baca2bceb14f053785e6f1 # n12.1.14.0
  SOURCE_SUBDIR _none)
FetchContent_MakeAvailable(nv_codec_headers)

add_library(dv_stream STATIC gpu.cpp gpu_file.cpp node_render.cpp nvenc.cpp passes.cpp picture.cpp pictures.cpp program_pictures.cpp squares.cpp)
target_include_directories(dv_stream SYSTEM PRIVATE ${nv_codec_headers_SOURCE_DIR}/include)
target_link_libraries(dv_stream PUBLIC dv_process dv_render_node PRIVATE dv_warnings ${CMAKE_DL_LIBS})
