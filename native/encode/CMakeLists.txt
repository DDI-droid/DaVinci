# NVENC via the direct Video Codec SDK, not FFmpeg.
# libnvidia-encode.so.1 is dlopen()'d at runtime (nvenc_session.cpp), not linked here.
# Headers come from nv-codec-headers (Ubuntu: libffmpeg-nvenc-dev).

find_package(CUDAToolkit REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(GLES REQUIRED glesv2)

find_path(NVENC_INCLUDE_DIR
    NAMES ffnvcodec/nvEncodeAPI.h
    PATHS /usr/include /usr/local/include
)
if(NOT NVENC_INCLUDE_DIR)
    message(FATAL_ERROR "ffnvcodec/nvEncodeAPI.h not found — install libffmpeg-nvenc-dev")
endif()

add_library(davinci_encode STATIC
    nvenc_session.cpp
    gl_interop.cpp
)
target_include_directories(davinci_encode PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${NVENC_INCLUDE_DIR}
    ${GLES_INCLUDE_DIRS}
)
target_link_libraries(davinci_encode PUBLIC
    CUDA::cuda_driver
    ${GLES_LIBRARIES}
    ${CMAKE_DL_LIBS}
)

add_executable(nvenc_probe probe_main.cpp)
target_link_libraries(nvenc_probe PRIVATE davinci_encode)

add_executable(e2e_probe e2e_probe.cpp)
target_link_libraries(e2e_probe PRIVATE davinci_encode davinci_render)
