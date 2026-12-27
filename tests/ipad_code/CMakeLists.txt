# Agents' code as the iPad runs it; modules.sh compiles the modules the programs here load.
function(dv_ipad_code_program name)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE dv_ipad_code dv_doctest dv_warnings)
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/code)
  set_target_properties(${name} PROPERTIES MACOSX_BUNDLE OFF)
endfunction()

dv_ipad_code_program(dv_ipad_code_tests ../main.cpp ipad_code_test.cpp)
