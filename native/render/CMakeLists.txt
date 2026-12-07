# The node's own off-screen renderer. Headless: no X11/Wayland/compositor.

find_package(PkgConfig REQUIRED)
pkg_check_modules(EGL REQUIRED egl)
pkg_check_modules(GLES REQUIRED glesv2)

add_library(davinci_render STATIC
    gpu_device.cpp
    headless_context.cpp
    render_target.cpp
)
target_include_directories(davinci_render PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${EGL_INCLUDE_DIRS}
    ${GLES_INCLUDE_DIRS}
)
target_link_libraries(davinci_render PUBLIC
    ${EGL_LIBRARIES}
    ${GLES_LIBRARIES}
)
target_compile_options(davinci_render PUBLIC ${EGL_CFLAGS_OTHER} ${GLES_CFLAGS_OTHER})

add_executable(headless_probe probe_main.cpp)
target_link_libraries(headless_probe PRIVATE davinci_render)
