# Agents' code as the iPad runs it; modules.sh compiles the modules that the tests and the measurements load.
function(dv_ipad_code_program name)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE dv_ipad_code dv_doctest dv_warnings)
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/code)
  set_target_properties(${name} PROPERTIES MACOSX_BUNDLE OFF)
endfunction()

dv_ipad_code_program(dv_ipad_code_tests ../main.cpp ipad_code_test.cpp)
dv_ipad_code_program(dv_ipad_code_measure measure.cpp)

# What running agents' code adds to an app, once the linker has left out what neither uses.
add_library(dv_dead_strip INTERFACE)
target_link_options(dv_dead_strip INTERFACE $<IF:$<BOOL:${APPLE}>,-Wl$<COMMA>-dead_strip,-Wl$<COMMA>--gc-sections>)
dv_ipad_code_program(dv_size_with size.cpp)
target_compile_definitions(dv_size_with PRIVATE DV_WITH_IPAD_CODE)
dv_ipad_code_program(dv_size_without size.cpp)
target_link_libraries(dv_size_with PRIVATE dv_dead_strip)
target_link_libraries(dv_size_without PRIVATE dv_dead_strip)
