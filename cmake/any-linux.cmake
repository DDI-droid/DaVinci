# The toolchain for programs that run on any glibc Linux: the base .github/any-linux/base.sh unpacks, at DV_BASE and DV_BASE_OPENSSL.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES DV_BASE DV_BASE_OPENSSL)
set(DV_BASE_TRIPLE ${CMAKE_HOST_SYSTEM_PROCESSOR}-conda-linux-gnu)
set(CMAKE_C_COMPILER ${DV_BASE}/bin/${DV_BASE_TRIPLE}-gcc)
set(CMAKE_CXX_COMPILER ${DV_BASE}/bin/${DV_BASE_TRIPLE}-g++)

# What the code uses and the base's headers are too old to name: system calls by number, and what any-linux/ adds to the C library's.
set(DV_BASE_FLAGS "-DSYS_pidfd_open=434 -DSYS_epoll_pwait2=441 -isystem ${CMAKE_CURRENT_LIST_DIR}/any-linux")
string(APPEND DV_BASE_FLAGS " -DSYS_pidfd_send_signal=424 -DSYS_open_tree=428 -DSYS_move_mount=429 -DSYS_clone3=435 -DSYS_close_range=436")
# The hardening Ubuntu's compiler does unasked.
string(APPEND DV_BASE_FLAGS " -fstack-protector-strong -fstack-clash-protection")
if(CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "x86_64")
  string(APPEND DV_BASE_FLAGS " -fcf-protection")
endif()
set(CMAKE_C_FLAGS_INIT ${DV_BASE_FLAGS})
set(CMAKE_CXX_FLAGS_INIT ${DV_BASE_FLAGS})
set(CMAKE_C_FLAGS_RELWITHDEBINFO_INIT -D_FORTIFY_SOURCE=2)
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO_INIT -D_FORTIFY_SOURCE=2)
# Slang's library asks for a C++ library; at link time the linker finds the base's.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-pie -Wl,-z,relro,-z,now -Wl,-rpath-link,${DV_BASE}/lib")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-Wl,-z,relro,-z,now")

set(DV_CARRY_LIBRARIES ON CACHE BOOL "")
set(DV_LLVM_CONFIG ${DV_BASE}/bin/llvm-config CACHE FILEPATH "")
set(DV_CLANG_RESOURCE_DIR ${DV_BASE}/headers/clang CACHE PATH "")
set(OPENSSL_ROOT_DIR ${DV_BASE_OPENSSL} CACHE PATH "")
set(OPENSSL_USE_STATIC_LIBS ON CACHE BOOL "")
