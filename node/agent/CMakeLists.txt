# Agent code: the board's agent process, its Clang-REPL engine and the main process's side of it.
# LLVM and Clang 18 are found through llvm-config, so a system install and an unpacked prefix both work.
find_program(DV_LLVM_CONFIG NAMES llvm-config-18 llvm-config PATHS /usr/lib/llvm-18/bin NO_CACHE)
set(DV_LLVM_CONFIG "${DV_LLVM_CONFIG}" CACHE FILEPATH "llvm-config of the LLVM 18 that provides Clang-REPL")
if(NOT DV_LLVM_CONFIG)
  message(FATAL_ERROR "Agent code needs LLVM and Clang 18 (apt: llvm-18-dev libclang-18-dev libclang-cpp18-dev libclang-common-18-dev). "
                      "Set DV_LLVM_CONFIG, or configure with -DDV_BUILD_AGENT=OFF.")
endif()
execute_process(COMMAND ${DV_LLVM_CONFIG} --version OUTPUT_VARIABLE DV_LLVM_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${DV_LLVM_CONFIG} --includedir OUTPUT_VARIABLE DV_LLVM_INCLUDE OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${DV_LLVM_CONFIG} --libdir OUTPUT_VARIABLE DV_LLVM_LIBDIR OUTPUT_STRIP_TRAILING_WHITESPACE)
string(REGEX MATCH "^[0-9]+" DV_LLVM_MAJOR "${DV_LLVM_VERSION}")
if(NOT DV_LLVM_MAJOR STREQUAL "18")
  message(FATAL_ERROR "Agent code is built and measured against Clang 18; ${DV_LLVM_CONFIG} is ${DV_LLVM_VERSION}")
endif()
set(DV_CLANG_RESOURCE_DIR "${DV_LLVM_LIBDIR}/clang/${DV_LLVM_MAJOR}")

# Everything but Clang itself, shared by the node, the agent process and the tests.
add_library(dv_agent STATIC
  agent_process.cpp
  agent_runtime.cpp
  cli_server.cpp
  commands.cpp
  compile_service.cpp
  engine.cpp
  host.cpp
  protocol.cpp
  session_record.cpp
  shared_world.cpp
  turns.cpp
  wire.cpp
)
target_include_directories(dv_agent PUBLIC ${PROJECT_SOURCE_DIR}/node)
target_link_libraries(dv_agent PUBLIC dv_core ${CMAKE_DL_LIBS} PRIVATE dv_warnings)
target_compile_definitions(dv_agent PRIVATE
  DV_CLANG_RESOURCE_DIR="${DV_CLANG_RESOURCE_DIR}"
  DV_CORE_INCLUDE_DIR="${PROJECT_SOURCE_DIR}/core/include")

# Clang-REPL, loaded by the agent process only after it has mapped the world.
add_library(dv_clang MODULE engine_clang.cpp)
target_include_directories(dv_clang SYSTEM PRIVATE ${DV_LLVM_INCLUDE})
target_include_directories(dv_clang PRIVATE ${PROJECT_SOURCE_DIR}/node ${PROJECT_SOURCE_DIR}/core/include)
target_link_libraries(dv_clang PRIVATE ${DV_LLVM_LIBDIR}/libclang-cpp.so ${DV_LLVM_LIBDIR}/libLLVM.so dv_warnings)
target_link_libraries(dv_clang PRIVATE dv_xxhash)
set_target_properties(dv_clang PROPERTIES BUILD_RPATH ${DV_LLVM_LIBDIR} INSTALL_RPATH ${DV_LLVM_LIBDIR})

# The board's agent process. Agent code links against the library inside it, so all of it is kept and exported.
add_executable(davinci-agent agent_main.cpp)
target_link_libraries(davinci-agent PRIVATE dv_agent dv_warnings)
target_link_options(davinci-agent PRIVATE "LINKER:--whole-archive" "$<TARGET_FILE:dv_core>" "LINKER:--no-whole-archive")
set_target_properties(davinci-agent PROPERTIES ENABLE_EXPORTS ON)
add_dependencies(davinci-agent dv_clang)

# The Clang CLI, the harness's one tool.
add_executable(davinci-clang clang_cli.cpp)
target_link_libraries(davinci-clang PRIVATE dv_agent dv_warnings)
