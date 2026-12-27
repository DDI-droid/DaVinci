# Runs agents' code on an iPad: Wasmi, a Rust crate, behind the C++ here. A library of its own, so the main node builds without Rust.
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  if(CMAKE_OSX_SYSROOT MATCHES "[Ss]imulator")
    set(target aarch64-apple-ios-sim)
  else()
    set(target aarch64-apple-ios)
  endif()
elseif(APPLE)
  set(target aarch64-apple-darwin)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
  set(target aarch64-unknown-linux-gnu)
else()
  set(target x86_64-unknown-linux-gnu)
endif()

set(built ${CMAKE_CURRENT_BINARY_DIR}/wasmi)
# Xcode points SDKROOT at the iPad, which breaks what cargo builds to run on the Mac itself.
set(environment --unset=SDKROOT --unset=MAKEFLAGS --unset=MFLAGS CARGO_TARGET_DIR=${built})
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  list(APPEND environment IPHONEOS_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET})
endif()
set(archive ${built}/${target}/release/libdavinci_wasmi.a)
add_custom_command(
  OUTPUT ${archive}
  COMMAND ${CMAKE_COMMAND} -E env ${environment} cargo build --release --locked --target ${target}
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/wasmi
  DEPENDS wasmi/src/lib.rs wasmi/Cargo.toml wasmi/Cargo.lock wasmi/rust-toolchain.toml
  VERBATIM)
add_custom_target(dv_wasmi_build DEPENDS ${archive})
add_library(dv_wasmi STATIC IMPORTED GLOBAL)
set_target_properties(dv_wasmi PROPERTIES IMPORTED_LOCATION ${archive})
add_dependencies(dv_wasmi dv_wasmi_build)
if(NOT APPLE)
  target_link_libraries(dv_wasmi INTERFACE pthread dl m)
endif()

add_library(dv_ipad_code STATIC calls.cpp copies.cpp ipad_code.cpp loops.cpp types.cpp)
target_link_libraries(dv_ipad_code PUBLIC dv_core dv_wasmi PRIVATE dv_warnings)
