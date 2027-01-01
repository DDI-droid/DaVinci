# Agents' C++ compiled in the process of the tests and run in another.
if(NOT TARGET dv_compiler)
  return()
endif()

# The process that runs it. Agents' code links against the library inside it, so all of it is kept and exported.
add_executable(dv_test_code_process code_process.cpp)
target_include_directories(dv_test_code_process PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(dv_test_code_process PRIVATE dv_loader dv_warnings)
target_link_options(dv_test_code_process PRIVATE "LINKER:--whole-archive" "$<TARGET_FILE:dv_core>" "LINKER:--no-whole-archive")
set_target_properties(dv_test_code_process PROPERTIES ENABLE_EXPORTS ON)

add_executable(dv_compiler_tests
  ../main.cpp
  child_test.cpp
  compile_test.cpp
  error_test.cpp
  ipad_test.cpp
  other_threads.cpp
  restart_test.cpp
  sessions_test.cpp
  shaders_test.cpp
  snippets.cpp
  speed_test.cpp
  start_test.cpp
  two_processes.cpp
  uses_test.cpp
  variables_test.cpp
)
target_include_directories(dv_compiler_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(dv_compiler_tests PRIVATE dv_compiler dv_doctest dv_warnings)
target_compile_definitions(dv_compiler_tests PRIVATE DV_CODE_PROCESS="$<TARGET_FILE:dv_test_code_process>"
                           DV_CORE_INCLUDE_DIR="${PROJECT_SOURCE_DIR}/core/include" DV_TESTS_DIR="${PROJECT_SOURCE_DIR}/tests")
add_dependencies(dv_compiler_tests dv_test_code_process)
# The C++ library is carried beside the programs, and an old C library keeps threads, timers and dlopen in files of their own.
if(DV_CARRY_LIBRARIES)
  foreach(program dv_test_code_process dv_compiler_tests)
    target_link_libraries(${program} PRIVATE pthread dl rt util m)
    target_link_options(${program} PRIVATE LINKER:--disable-new-dtags)
    set_target_properties(${program} PROPERTIES BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN/lib")
  endforeach()
endif()
add_test(NAME dv_compiler_tests COMMAND dv_compiler_tests)

add_executable(dv_cross_layout ../agent/cross_layout.cpp)
target_include_directories(dv_cross_layout PRIVATE ${PROJECT_SOURCE_DIR}/core/include)
target_link_libraries(dv_cross_layout PRIVATE dv_warnings)

if(TARGET davinci-agent-process)
  add_executable(dv_cross_compile cross_compile.cpp)
  target_include_directories(dv_cross_compile PRIVATE ${PROJECT_SOURCE_DIR}/tests)
  target_link_libraries(dv_cross_compile PRIVATE dv_code_process dv_warnings)
  target_compile_definitions(dv_cross_compile PRIVATE DV_AGENT_PROCESS_BIN="$<TARGET_FILE:davinci-agent-process>")
  add_dependencies(dv_cross_compile davinci-agent-process)
endif()
