# Agents' C++ compiled in one process and run in another (measurement only): board starts compile_code and run_code.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/compiled_code)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/compiled_code)
set(DV_BENCH_DIR ${PROJECT_SOURCE_DIR}/bench)
execute_process(COMMAND ${DV_LLVM_CONFIG} --includedir OUTPUT_VARIABLE DV_LLVM_INCLUDE OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${DV_LLVM_CONFIG} --libdir OUTPUT_VARIABLE DV_LLVM_LIBDIR OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT DV_CLANG_RESOURCE_DIR)
  set(DV_CLANG_RESOURCE_DIR "${DV_LLVM_LIBDIR}/clang/18")
endif()

# What a shared or static LLVM needs besides itself.
if(DV_CARRY_LIBRARIES)
  file(GLOB DV_ALL_CLANG ${DV_LLVM_LIBDIR}/libclang*.a)
  file(GLOB DV_ALL_LLVM ${DV_LLVM_LIBDIR}/libLLVM*.a)
  set(DV_COMPRESSION ${DV_LLVM_LIBDIR}/libz.a ${DV_LLVM_LIBDIR}/libzstd.a)
  set(DV_COMPILER_LIBS -Wl,--start-group ${DV_LLVM_LIBDIR}/liblldELF.a ${DV_LLVM_LIBDIR}/liblldCommon.a ${DV_ALL_CLANG} ${DV_ALL_LLVM} -Wl,--end-group ${DV_COMPRESSION})
else()
  file(GLOB DV_ALL_LLVM ${DV_LLVM_LIBDIR}/libLLVM*.a)
  set(DV_COMPRESSION z zstd tinfo)
  set(DV_COMPILER_LIBS ${DV_LLVM_LIBDIR}/liblldELF.a ${DV_LLVM_LIBDIR}/liblldCommon.a ${DV_LLVM_LIBDIR}/libclang-cpp.so ${DV_LLVM_LIBDIR}/libLLVM.so ${DV_COMPRESSION})
endif()

add_executable(compile_code compile_code.cpp)
target_include_directories(compile_code SYSTEM PRIVATE ${DV_LLVM_INCLUDE})
target_link_libraries(compile_code PRIVATE dv_board_process ${DV_COMPILER_LIBS} dl rt pthread)
target_link_options(compile_code PRIVATE LINKER:--gc-sections)
target_compile_definitions(compile_code PRIVATE
  DV_CLANG_RESOURCE_DIR="${DV_CLANG_RESOURCE_DIR}"
  DV_CORE_INCLUDE_DIR="${PROJECT_SOURCE_DIR}/core/include"
  DV_NODE_INCLUDE_DIR="${PROJECT_SOURCE_DIR}/node"
  DV_BENCH_INCLUDE_DIR="${DV_BENCH_DIR}")

# The ORC loader takes only what it uses from LLVM's archives and shows none of it.
add_library(dv_load_object MODULE load_object.cpp)
target_include_directories(dv_load_object SYSTEM PRIVATE ${DV_LLVM_INCLUDE})
target_link_libraries(dv_load_object PRIVATE dv_core -Wl,--start-group ${DV_ALL_LLVM} -Wl,--end-group ${DV_COMPRESSION} dl rt pthread)
target_include_directories(dv_load_object PRIVATE ${PROJECT_SOURCE_DIR}/node)
target_link_options(dv_load_object PRIVATE LINKER:--exclude-libs,ALL LINKER:--gc-sections)

# The loops of the program itself, once by its own compiler and once by the Clang that compiles snippets.
add_library(dv_loop_program OBJECT loop_in_program.cpp)
target_compile_definitions(dv_loop_program PRIVATE DV_COMPILER=program)
target_link_libraries(dv_loop_program PRIVATE dv_core)
find_program(DV_CLANG_18 clang++-18)
set(DV_LOOP_BY_CLANG "")
if(DV_CLANG_18 AND NOT DV_CARRY_LIBRARIES)
  set(DV_LOOP_BY_CLANG ${CMAKE_CURRENT_BINARY_DIR}/loop_by_clang.o)
  add_custom_command(OUTPUT ${DV_LOOP_BY_CLANG}
    COMMAND ${DV_CLANG_18} -std=c++20 -O2 -fPIC -DDV_COMPILER=clang -I${PROJECT_SOURCE_DIR}/core/include -c ${CMAKE_CURRENT_SOURCE_DIR}/loop_in_program.cpp -o ${DV_LOOP_BY_CLANG}
    DEPENDS loop_in_program.cpp loop.hpp VERBATIM)
endif()

add_executable(run_code run_code.cpp load_library.cpp load_today.cpp $<TARGET_OBJECTS:dv_loop_program> ${DV_LOOP_BY_CLANG})
target_link_libraries(run_code PRIVATE dv_board_process)
target_link_options(run_code PRIVATE "LINKER:--whole-archive" "$<TARGET_FILE:dv_core>" "LINKER:--no-whole-archive")
target_compile_definitions(run_code PRIVATE DV_BENCH_INCLUDE_DIR="${DV_BENCH_DIR}")
set_target_properties(run_code PROPERTIES ENABLE_EXPORTS ON)

add_executable(board board.cpp snippets.cpp)
target_link_libraries(board PRIVATE dv_board_process)
target_compile_definitions(board PRIVATE DV_CLANG_ENGINE="$<TARGET_FILE:dv_clang>")
add_dependencies(board compile_code run_code dv_load_object dv_clang)

# Today's engine interface over two processes: put in place of libdv_clang.so, main's own agent tests run on code compiled elsewhere.
foreach(way object library)
  add_library(dv_split_${way} MODULE engine_split.cpp load_library.cpp)
  target_link_libraries(dv_split_${way} PRIVATE dv_board_process dl)
  target_compile_definitions(dv_split_${way} PRIVATE DV_COMPILE_CODE="$<TARGET_FILE:compile_code>" DV_OBJECT_LOADER="$<TARGET_FILE:dv_load_object>")
  add_dependencies(dv_split_${way} compile_code dv_load_object)
endforeach()
target_compile_definitions(dv_split_object PRIVATE DV_SPLIT_OBJECT=1)
add_custom_target(split_engines DEPENDS dv_split_object dv_split_library)

if(DV_CARRY_LIBRARIES)
  foreach(program compile_code run_code board dv_load_object)
    target_link_libraries(${program} PRIVATE pthread dl rt util m)
    target_link_options(${program} PRIVATE LINKER:--disable-new-dtags)
    set_target_properties(${program} PROPERTIES BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN/lib")
  endforeach()
endif()
