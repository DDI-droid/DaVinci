# Wasmi, the interpreter for agent code on the iPad, built and measured the way the app would build it. wasm3 is the comparison.
cmake_minimum_required(VERSION 3.24...3.31)
project(ipad_wasm LANGUAGES C CXX)

set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MACOSX_BUNDLE OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

include(FetchContent)
FetchContent_Declare(wasmi GIT_REPOSITORY https://github.com/wasmi-labs/wasmi GIT_TAG v2.0.6 GIT_SHALLOW TRUE GIT_SUBMODULES "" SOURCE_SUBDIR none)
FetchContent_Declare(wasm3 GIT_REPOSITORY https://github.com/wasm3/wasm3 GIT_TAG v0.9.0 GIT_SHALLOW TRUE GIT_SUBMODULES "" SOURCE_SUBDIR none)
FetchContent_MakeAvailable(wasmi wasm3)

if(CMAKE_SYSTEM_NAME STREQUAL "iOS" AND CMAKE_OSX_SYSROOT MATCHES "[Ss]imulator")
  set(RUST_TARGET aarch64-apple-ios-sim)
elseif(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(RUST_TARGET aarch64-apple-ios)
elseif(APPLE)
  set(RUST_TARGET aarch64-apple-darwin)
else()
  set(RUST_TARGET aarch64-unknown-linux-gnu)
endif()

set(DV_CARGO_LOCKED --locked CACHE STRING "Empty only to write a new Cargo.lock")
# Xcode points SDKROOT at the iPad, which breaks the build scripts cargo runs on the Mac itself.
set(cargo_env --unset=SDKROOT --unset=MAKEFLAGS --unset=MFLAGS CARGO_TARGET_DIR=${CMAKE_BINARY_DIR}/rust)
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  list(APPEND cargo_env IPHONEOS_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET})
endif()

function(add_rust_library name crate)
  set(archive ${CMAKE_BINARY_DIR}/rust/${RUST_TARGET}/release/lib${name}.a)
  add_custom_command(
    OUTPUT ${archive}
    COMMAND ${CMAKE_COMMAND} -E env ${cargo_env} cargo build --release ${DV_CARGO_LOCKED} --package ${name} --target ${RUST_TARGET}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/rust
    DEPENDS rust/${crate}/src/lib.rs rust/${crate}/Cargo.toml rust/Cargo.toml rust/rust-toolchain.toml
    VERBATIM)
  add_custom_target(${name}_build DEPENDS ${archive})
  add_library(${name} STATIC IMPORTED GLOBAL)
  set_target_properties(${name} PROPERTIES IMPORTED_LOCATION ${archive})
  add_dependencies(${name} ${name}_build)
  if(NOT APPLE)
    target_link_libraries(${name} INTERFACE pthread dl m)
  endif()
endfunction()
add_rust_library(wasmi_bridge bridge)
add_rust_library(wasmi_capi capi)
target_include_directories(wasmi_capi INTERFACE ${wasmi_SOURCE_DIR}/crates/c_api/include)

file(GLOB wasm3_sources ${wasm3_SOURCE_DIR}/source/m3_*.c)
list(FILTER wasm3_sources EXCLUDE REGEX "/m3_api_")
add_library(wasm3 STATIC ${wasm3_sources})
target_include_directories(wasm3 PUBLIC ${wasm3_SOURCE_DIR}/source)
target_compile_options(wasm3 PRIVATE -O3 -fomit-frame-pointer -fno-stack-check -fno-stack-protector -w)
# An iPad app's main thread has a 1 MB stack; wasm3 counts on 8 MB.
target_compile_definitions(wasm3 PRIVATE d_m3MaxNativeStack=524288)

add_library(app OBJECT src/bulk_host.cpp src/world_host.cpp)
target_include_directories(app PRIVATE programs)
target_compile_options(app PRIVATE -ffp-contract=off -ffunction-sections -fdata-sections)

function(add_app name)
  add_executable(${name} ${ARGN} $<TARGET_OBJECTS:app>)
  target_compile_options(${name} PRIVATE -Wall -ffp-contract=off -ffunction-sections -fdata-sections)
  target_link_options(${name} PRIVATE $<IF:$<PLATFORM_ID:Linux>,-Wl$<COMMA>--gc-sections,-Wl$<COMMA>-dead_strip>)
endfunction()

add_app(bench_native src/bench.cpp src/executable_memory.cpp src/engine_native.cpp programs/grid.cpp programs/bulk.cpp)
add_app(bench_wasm3 src/bench.cpp src/executable_memory.cpp src/engine_wasm3.cpp)
add_app(bench_wasmi src/bench.cpp src/executable_memory.cpp)
add_app(bench_wasmi_capi src/bench.cpp src/executable_memory.cpp src/engine_wasmi_capi.cpp)
target_link_libraries(bench_wasm3 PRIVATE wasm3)
target_link_libraries(bench_wasmi PRIVATE wasmi_bridge)
target_link_libraries(bench_wasmi_capi PRIVATE wasmi_capi)

add_app(size_none src/size_probe.cpp src/engine_none.cpp)
add_app(size_wasm3 src/size_probe.cpp src/engine_wasm3.cpp)
add_app(size_wasmi src/size_probe.cpp)
add_app(size_wasmi_capi src/size_probe.cpp src/engine_wasmi_capi.cpp)
target_link_libraries(size_wasm3 PRIVATE wasm3)
target_link_libraries(size_wasmi PRIVATE wasmi_bridge)
target_link_libraries(size_wasmi_capi PRIVATE wasmi_capi)
