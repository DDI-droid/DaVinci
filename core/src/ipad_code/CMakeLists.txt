# Runs agents' code on an iPad, in its own library so that the main node builds without Rust.
add_library(dv_ipad_code STATIC ipad_code.cpp)
target_link_libraries(dv_ipad_code PUBLIC dv_core PRIVATE dv_warnings)
