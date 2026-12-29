# Agents' C++ compiled in one process and run in another. What both know:
add_library(dv_code STATIC code.cpp)
target_include_directories(dv_code PUBLIC ${PROJECT_SOURCE_DIR}/node)
target_link_libraries(dv_code PUBLIC dv_core PRIVATE dv_warnings)

# The side that runs it, without LLVM.
add_library(dv_loader STATIC loader.cpp)
target_link_libraries(dv_loader PUBLIC dv_code ${CMAKE_DL_LIBS} PRIVATE dv_warnings)

# The side that compiles it.
if(NOT DV_BUILD_CODE_PROCESS)
  return()
endif()
set(DV_COMPILER_NEEDS "Agents' code needs LLVM, Clang and lld 18 (apt: ${DV_COMPILER_PACKAGES}). Set DV_LLVM_CONFIG, or configure with -DDV_BUILD_CODE_PROCESS=OFF.")
if(NOT DV_LLVM_CONFIG)
  message(FATAL_ERROR "${DV_COMPILER_NEEDS}")
endif()
execute_process(COMMAND ${DV_LLVM_CONFIG} --version OUTPUT_VARIABLE DV_LLVM_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${DV_LLVM_CONFIG} --includedir OUTPUT_VARIABLE DV_LLVM_INCLUDE OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${DV_LLVM_CONFIG} --libdir OUTPUT_VARIABLE DV_LLVM_LIBDIR OUTPUT_STRIP_TRAILING_WHITESPACE)
set(DV_LLD ${DV_LLVM_LIBDIR}/liblldELF.a ${DV_LLVM_LIBDIR}/liblldWasm.a ${DV_LLVM_LIBDIR}/liblldCommon.a)
if(NOT DV_LLVM_VERSION MATCHES "^18\\." OR NOT EXISTS ${DV_LLVM_LIBDIR}/liblldELF.a)
  message(FATAL_ERROR "${DV_COMPILER_NEEDS} ${DV_LLVM_CONFIG} is ${DV_LLVM_VERSION}, in ${DV_LLVM_LIBDIR}.")
endif()
if(NOT DV_CLANG_RESOURCE_DIR)
  set(DV_CLANG_RESOURCE_DIR ${DV_LLVM_LIBDIR}/clang/18)
endif()

add_library(dv_compiler STATIC
  child.cpp
  compiler.cpp
  ipad.cpp
  layout.cpp
  library.cpp
  names.cpp
  session.cpp
  shaders.cpp
  text.cpp
  uses.cpp
)
# GCC sees a null `this` in the headers of Clang's AST visitor that can't be one.
set_source_files_properties(ipad.cpp shaders.cpp PROPERTIES COMPILE_OPTIONS -Wno-nonnull)
target_include_directories(dv_compiler SYSTEM PRIVATE ${DV_LLVM_INCLUDE})
# GCC sees a null pointer in Clang's own header for visiting a syntax tree, where there can be none.
set_source_files_properties(uses.cpp PROPERTIES COMPILE_OPTIONS -Wno-nonnull)
target_link_libraries(dv_compiler PUBLIC dv_code PRIVATE dv_warnings)
# Where this build's Clang headers are, for Settings::resource_dir.
target_compile_definitions(dv_compiler INTERFACE DV_CLANG_RESOURCE_DIR="${DV_CLANG_RESOURCE_DIR}")
if(DV_CARRY_LIBRARIES)
  # The linker takes from the archives only what the compiler uses.
  file(GLOB DV_CLANG_ARCHIVES ${DV_LLVM_LIBDIR}/libclang*.a)
  file(GLOB DV_LLVM_ARCHIVES ${DV_LLVM_LIBDIR}/libLLVM*.a)
  target_link_libraries(dv_compiler PRIVATE -Wl,--start-group ${DV_LLD} ${DV_CLANG_ARCHIVES} ${DV_LLVM_ARCHIVES} -Wl,--end-group
                        ${DV_LLVM_LIBDIR}/libz.a ${DV_LLVM_LIBDIR}/libzstd.a pthread dl rt)
  target_link_options(dv_compiler INTERFACE LINKER:--gc-sections)
else()
  target_link_libraries(dv_compiler PRIVATE ${DV_LLD} ${DV_LLVM_LIBDIR}/libclang-cpp.so ${DV_LLVM_LIBDIR}/libLLVM.so z zstd)
endif()
