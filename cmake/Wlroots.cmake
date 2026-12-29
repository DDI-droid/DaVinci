# wlroots 0.20 pinned and built with meson into a prefix here; its fallbacks bring the libraries Ubuntu 24.04 has too old.
include(ExternalProject)
find_program(DV_MESON meson REQUIRED)
find_program(DV_NINJA ninja REQUIRED)
find_program(DV_PATCH patch REQUIRED)

set(DV_WLROOTS_VERSION 0.20.2)
set(DV_WLROOTS_URL
  "https://gitlab.freedesktop.org/-/project/12103/uploads/6a56af9eafb5240d2823772aeb1e2e7d/wlroots-${DV_WLROOTS_VERSION}.tar.gz")
set(DV_WLROOTS_SHA256 80c567d2ed4efb2cfa6b077f22c7a710d9c78ba4e185a75e8694001114af0733)
set(DV_WLROOTS_PREFIX ${CMAKE_BINARY_DIR}/wlroots-prefix)
set(DV_WLROOTS_LIBDIR ${DV_WLROOTS_PREFIX}/lib)

set(DV_WLROOTS_LIBS wlroots-0.20 wayland-server wayland-client xkbcommon pixman-1)
if(DV_CARRY_LIBRARIES)
  # Linked in whole, so the machine's graphics driver never meets a library of ours; EGL, GLES and GBM are the machine's.
  set(DV_WLROOTS_SETUP ${CMAKE_COMMAND} -E env CC=${CMAKE_C_COMPILER} "CFLAGS=${CMAKE_C_FLAGS} -isystem ${DV_BASE}/kernel"
    "PKG_CONFIG_LIBDIR=${DV_BASE}/lib/pkgconfig:${DV_BASE}/share/pkgconfig"
    ${DV_MESON} setup --default-library=static --prefer-static)
  list(APPEND DV_WLROOTS_LIBS drm)
  set(DV_WLROOTS_SUFFIX .a)
  set(DV_WLROOTS_XCB_INCLUDE ${DV_BASE}/include)
  set(DV_WAYLAND_NEEDS ${DV_BASE}/lib/libffi.a pthread rt m)
  foreach(lib xcb-ewmh.a xcb-icccm.a xcb-composite.a xcb-render.a xcb-res.a xcb-xfixes.a xcb.a Xau.a EGL.so GLESv2.so gbm.so)
    list(APPEND DV_WLROOTS_NEEDS ${DV_BASE}/lib/lib${lib})
  endforeach()
  list(APPEND DV_WLROOTS_NEEDS ${DV_WAYLAND_NEEDS})
else()
  set(DV_WLROOTS_SETUP ${DV_MESON} setup)
  set(DV_WLROOTS_SUFFIX .so)
  # An old-style rpath also reaches the libraries wlroots itself loads from the prefix.
  set(DV_WLROOTS_LINKING "-Wl,--disable-new-dtags,-rpath,${DV_WLROOTS_LIBDIR}" "-Wl,-rpath-link,${DV_WLROOTS_LIBDIR}")
endif()
set(DV_WLROOTS_BYPRODUCTS)
foreach(lib ${DV_WLROOTS_LIBS})
  list(APPEND DV_WLROOTS_BYPRODUCTS ${DV_WLROOTS_LIBDIR}/lib${lib}${DV_WLROOTS_SUFFIX})
endforeach()

# Dependencies come from released tarballs pinned by checksum (cmake/wlroots-wraps), never the wraps' latest commits.
set(DV_WLROOTS_WRAPS ${CMAKE_CURRENT_LIST_DIR}/wlroots-wraps)
set(DV_WLROOTS_UNUSED_WRAPS libdisplay-info.wrap libliftoff.wrap seatd.wrap)
# Xwayland asks clients for an Xauthority cookie, as mutter and KWin start it; wlroots has no option for it.
set(DV_WLROOTS_PATCHES ${CMAKE_CURRENT_LIST_DIR}/wlroots-patches/xwayland-auth.patch)

ExternalProject_Add(wlroots_ext
  URL ${DV_WLROOTS_URL}
  URL_HASH SHA256=${DV_WLROOTS_SHA256}
  DOWNLOAD_EXTRACT_TIMESTAMP ON
  PATCH_COMMAND ${CMAKE_COMMAND} -E copy_directory ${DV_WLROOTS_WRAPS} <SOURCE_DIR>/subprojects
    COMMAND ${CMAKE_COMMAND} -E chdir <SOURCE_DIR>/subprojects ${CMAKE_COMMAND} -E rm -f ${DV_WLROOTS_UNUSED_WRAPS}
    COMMAND ${DV_PATCH} -p1 -d <SOURCE_DIR> -i ${DV_WLROOTS_PATCHES}
  CONFIGURE_COMMAND ${DV_WLROOTS_SETUP} <BINARY_DIR> <SOURCE_DIR>
    --prefix=${DV_WLROOTS_PREFIX} --libdir=lib --buildtype=release --wrap-mode=default -Dwerror=false
    -Dexamples=false -Dbackends= -Drenderers=gles2 -Dallocators=gbm,udmabuf
    -Dxwayland=enabled -Dsession=disabled -Dcolor-management=disabled
    -Dwayland:dtd_validation=false -Dpixman:tests=disabled -Dpixman:demos=disabled
    -Dlibxkbcommon:xkb-config-root=/usr/share/X11/xkb -Dlibxkbcommon:x-locale-root=/usr/share/X11/locale
  BUILD_COMMAND ${DV_NINJA} -C <BINARY_DIR>
  INSTALL_COMMAND ${DV_NINJA} -C <BINARY_DIR> install
  BUILD_BYPRODUCTS ${DV_WLROOTS_BYPRODUCTS}
)

# The prefix's directories must exist at configure time for the imported target.
file(MAKE_DIRECTORY ${DV_WLROOTS_PREFIX}/include/wlroots-0.20 ${DV_WLROOTS_PREFIX}/include/pixman-1)

add_library(dv_wlroots INTERFACE)
add_dependencies(dv_wlroots wlroots_ext)
target_include_directories(dv_wlroots SYSTEM INTERFACE
  ${DV_WLROOTS_PREFIX}/include/wlroots-0.20 ${DV_WLROOTS_PREFIX}/include ${DV_WLROOTS_PREFIX}/include/pixman-1 ${DV_WLROOTS_XCB_INCLUDE})
target_compile_definitions(dv_wlroots INTERFACE WLR_USE_UNSTABLE)
target_link_libraries(dv_wlroots INTERFACE ${DV_WLROOTS_BYPRODUCTS} ${DV_WLROOTS_NEEDS})
target_link_options(dv_wlroots INTERFACE ${DV_WLROOTS_LINKING})

# Wayland clients, such as the test apps, take libwayland-client and libxkbcommon from the same prefix.
add_library(dv_wayland_client INTERFACE)
add_dependencies(dv_wayland_client wlroots_ext)
target_include_directories(dv_wayland_client SYSTEM INTERFACE ${DV_WLROOTS_PREFIX}/include)
target_link_libraries(dv_wayland_client INTERFACE ${DV_WLROOTS_LIBDIR}/libwayland-client${DV_WLROOTS_SUFFIX}
  ${DV_WLROOTS_LIBDIR}/libxkbcommon${DV_WLROOTS_SUFFIX} ${DV_WAYLAND_NEEDS})
target_link_options(dv_wayland_client INTERFACE ${DV_WLROOTS_LINKING})

# Cached so the tests' directory sees them too.
set(DV_WAYLAND_SCANNER ${DV_WLROOTS_PREFIX}/bin/wayland-scanner CACHE INTERNAL "")
set(DV_WAYLAND_PROTOCOLS ${DV_WLROOTS_PREFIX}/share/wayland-protocols CACHE INTERNAL "")

# Generates the server or client code for one protocol XML into OUT_DIR: <name>-protocol.h/.c.
function(dv_wayland_protocol out_var side xml out_dir)
  get_filename_component(name ${xml} NAME_WE)
  set(header ${out_dir}/${name}-protocol.h)
  set(code ${out_dir}/${name}-protocol.c)
  add_custom_command(
    OUTPUT ${header} ${code}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${out_dir}
    COMMAND ${DV_WAYLAND_SCANNER} ${side}-header ${xml} ${header}
    COMMAND ${DV_WAYLAND_SCANNER} private-code ${xml} ${code}
    DEPENDS wlroots_ext
    VERBATIM)
  set(${out_var} ${header} ${code} PARENT_SCOPE)
endfunction()
