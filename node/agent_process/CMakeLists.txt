# The agent process: agents' C++ is compiled here, and none of it runs here.
add_library(dv_agent_process STATIC agent_process.cpp shaders.cpp)
target_link_libraries(dv_agent_process PUBLIC dv_code_process dv_compiler PRIVATE dv_warnings)
target_compile_definitions(dv_agent_process PRIVATE DV_CORE_INCLUDE_DIR="${PROJECT_SOURCE_DIR}/core/include" DV_NODE_INCLUDE_DIR="${PROJECT_SOURCE_DIR}/node"
                           DV_SHADERS_DIR="${PROJECT_SOURCE_DIR}/shaders" DV_HARFBUZZ_DIR="${PROJECT_SOURCE_DIR}/third_party/harfbuzz/src")

# The connections to the models, with the keys: only here, never where agents' code runs.
add_library(dv_models STATIC ../agent/claude_code.cpp ../agent/model_claude.cpp ../agent/model_openai.cpp ../agent/model_transport.cpp)
target_link_libraries(dv_models PUBLIC dv_code_process CURL::libcurl PRIVATE dv_warnings)

add_executable(davinci-agent-process main.cpp)
target_link_libraries(davinci-agent-process PRIVATE dv_agent_process dv_models dv_warnings)
# The C++ library and Slang's are carried beside it, and an old C library keeps threads, timers and dlopen in files of their own.
if(DV_CARRY_LIBRARIES)
  target_link_libraries(davinci-agent-process PRIVATE pthread dl rt util m)
  target_link_options(davinci-agent-process PRIVATE LINKER:--disable-new-dtags)
  set_target_properties(davinci-agent-process PROPERTIES BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "$ORIGIN;$ORIGIN/lib")
endif()
