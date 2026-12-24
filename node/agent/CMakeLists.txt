# Agent code: its board process, Clang-REPL engine and main-process side; LLVM 18 found through DV_LLVM_CONFIG.
if(NOT DV_LLVM_CONFIG)
  message(FATAL_ERROR "Agent code needs LLVM and Clang 18 (apt: llvm-18-dev libclang-18-dev libclang-cpp18-dev libclang-common-18-dev). "
                      "Set DV_LLVM_CONFIG, or configure with -DDV_BUILD_BOARD_PROCESS=OFF.")
endif()
execute_process(COMMAND ${DV_LLVM_CONFIG} --version OUTPUT_VARIABLE DV_LLVM_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${DV_LLVM_CONFIG} --includedir OUTPUT_VARIABLE DV_LLVM_INCLUDE OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${DV_LLVM_CONFIG} --libdir OUTPUT_VARIABLE DV_LLVM_LIBDIR OUTPUT_STRIP_TRAILING_WHITESPACE)
string(REGEX MATCH "^[0-9]+" DV_LLVM_MAJOR "${DV_LLVM_VERSION}")
if(NOT DV_LLVM_MAJOR STREQUAL "18")
  message(FATAL_ERROR "Agent code is built and measured against Clang 18; ${DV_LLVM_CONFIG} is ${DV_LLVM_VERSION}")
endif()
if(NOT DV_CLANG_RESOURCE_DIR)
  set(DV_CLANG_RESOURCE_DIR "${DV_LLVM_LIBDIR}/clang/${DV_LLVM_MAJOR}")
endif()

# Everything but Clang itself, shared by the node, the board process and the tests.
add_library(dv_board_process STATIC
  board_process.cpp
  board_process_runtime.cpp
  behaviors.cpp
  board_process_controller.cpp
  cli_server.cpp
  commands.cpp
  compile_service.cpp
  compiled_types.cpp
  engine.cpp
  host.cpp
  observer_turns.cpp
  once.cpp
  protocol.cpp
  session_record.cpp
  shared_world.cpp
  system_turns.cpp
  turn_commands.cpp
  turns.cpp
  wire.cpp
)
target_include_directories(dv_board_process PUBLIC ${PROJECT_SOURCE_DIR}/node)
find_package(Threads REQUIRED)
target_link_libraries(dv_board_process PUBLIC dv_core ${CMAKE_DL_LIBS} Threads::Threads PRIVATE dv_warnings)
target_compile_definitions(dv_board_process PRIVATE
  DV_CLANG_RESOURCE_DIR="${DV_CLANG_RESOURCE_DIR}"
  DV_CORE_INCLUDE_DIR="${PROJECT_SOURCE_DIR}/core/include"
  DV_NODE_INCLUDE_DIR="${PROJECT_SOURCE_DIR}/node")

# Clang-REPL, loaded by the board process only after it has mapped the world.
add_library(dv_clang MODULE engine_clang.cpp)
target_include_directories(dv_clang SYSTEM PRIVATE ${DV_LLVM_INCLUDE})
target_include_directories(dv_clang PRIVATE ${PROJECT_SOURCE_DIR}/node ${PROJECT_SOURCE_DIR}/core/include)
target_link_libraries(dv_clang PRIVATE dv_xxhash dv_warnings)
if(DV_CARRY_LIBRARIES)
  # The linker takes from Clang's and LLVM's archives only what Clang-REPL uses.
  file(GLOB DV_CLANG_ARCHIVES ${DV_LLVM_LIBDIR}/libclang*.a)
  file(GLOB DV_LLVM_ARCHIVES ${DV_LLVM_LIBDIR}/libLLVM*.a)
  target_link_libraries(dv_clang PRIVATE -Wl,--start-group ${DV_CLANG_ARCHIVES} ${DV_LLVM_ARCHIVES} -Wl,--end-group
                        ${DV_LLVM_LIBDIR}/libz.a ${DV_LLVM_LIBDIR}/libzstd.a pthread dl rt)
  target_link_options(dv_clang PRIVATE LINKER:--exclude-libs,ALL LINKER:--gc-sections)
  set_target_properties(dv_clang PROPERTIES BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN/lib")
else()
  target_link_libraries(dv_clang PRIVATE ${DV_LLVM_LIBDIR}/libclang-cpp.so ${DV_LLVM_LIBDIR}/libLLVM.so)
  set_target_properties(dv_clang PROPERTIES BUILD_RPATH ${DV_LLVM_LIBDIR} INSTALL_RPATH ${DV_LLVM_LIBDIR})
endif()

# The board process. Agent code links against the library inside it, so all of it is kept and exported.
add_executable(davinci-board-process board_process_main.cpp)
target_link_libraries(davinci-board-process PRIVATE dv_board_process dv_warnings)
target_link_options(davinci-board-process PRIVATE "LINKER:--whole-archive" "$<TARGET_FILE:dv_core>" "LINKER:--no-whole-archive")
set_target_properties(davinci-board-process PROPERTIES ENABLE_EXPORTS ON)
add_dependencies(davinci-board-process dv_clang)
# Agent code links against the C++ library here, so it is carried whole; an old C library keeps threads, timers and dlopen in files of their own.
if(DV_CARRY_LIBRARIES)
  target_link_options(davinci-board-process PRIVATE LINKER:--disable-new-dtags)
  target_link_libraries(davinci-board-process PRIVATE pthread dl rt util m)
  set_target_properties(davinci-board-process PROPERTIES BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN/lib")
endif()

# The Clang CLI for sending agent-written code to the board process.
add_executable(davinci-clang clang_cli.cpp)
target_link_libraries(davinci-clang PRIVATE dv_board_process dv_warnings)
if(DV_CARRY_LIBRARIES)
  target_link_options(davinci-clang PRIVATE -static-libstdc++ -static-libgcc)
endif()
