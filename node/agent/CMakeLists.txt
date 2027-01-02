# Agents' code: the board process's side of it and the code process that runs it, without Clang and LLVM.
add_library(dv_code_process STATIC
  agent_components.cpp
  agents.cpp
  agent_process.cpp
  async_process.cpp
  behaviors.cpp
  child_process.cpp
  cli_server.cpp
  code_process.cpp
  code_process_controller.cpp
  code_process_runtime.cpp
  commands.cpp
  compiled_types.cpp
  drawing_failures.cpp
  host.cpp
  load_service.cpp
  loop.cpp
  machine_systems.cpp
  observer_turns.cpp
  once.cpp
  program.cpp
  protocol.cpp
  session_record.cpp
  shaders.cpp
  shared_world.cpp
  system_turns.cpp
  telling.cpp
  turn_commands.cpp
  turns.cpp
  wire.cpp
)
target_include_directories(dv_code_process PUBLIC ${PROJECT_SOURCE_DIR}/node)
find_package(Threads REQUIRED)
target_link_libraries(dv_code_process PUBLIC dv_core dv_loader ${CMAKE_DL_LIBS} Threads::Threads PRIVATE dv_warnings)

# What links in here runs agents' code: it uses the library inside, so all of it is kept and exported, and code counts for one build only.
add_library(dv_runs_agent_code INTERFACE)
target_link_libraries(dv_runs_agent_code INTERFACE dv_code_process)
target_link_options(dv_runs_agent_code INTERFACE "LINKER:--whole-archive" "$<TARGET_FILE:dv_core>" "LINKER:--no-whole-archive" LINKER:--build-id=sha1)

add_executable(davinci-code-process code_process_main.cpp)
target_link_libraries(davinci-code-process PRIVATE dv_runs_agent_code dv_warnings)
set_target_properties(davinci-code-process PROPERTIES ENABLE_EXPORTS ON)
# Agents' code links against the C++ library here, so it is carried whole; an old C library keeps threads, timers and dlopen in files of their own.
if(DV_CARRY_LIBRARIES)
  target_link_options(davinci-code-process PRIVATE LINKER:--disable-new-dtags)
  target_link_libraries(davinci-code-process PRIVATE pthread dl rt util m)
  set_target_properties(davinci-code-process PROPERTIES BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN/lib")
endif()

# The Clang CLI for sending agent-written code to the code process.
add_executable(davinci-clang clang_cli.cpp)
target_link_libraries(davinci-clang PRIVATE dv_code_process dv_warnings)
add_executable(davinci view_main.cpp)
target_link_libraries(davinci PRIVATE dv_code_process dv_warnings ftxui::ftxui dv_view_opening)
if(DV_CARRY_LIBRARIES)
  target_link_options(davinci-clang PRIVATE -static-libstdc++ -static-libgcc)
  target_link_options(davinci PRIVATE -static-libstdc++ -static-libgcc)
endif()
