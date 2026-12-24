# The toolchain for programs that run on any glibc Linux: the base .github/any-linux/base.sh unpacks, at DV_BASE and DV_BASE_OPENSSL.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES DV_BASE DV_BASE_OPENSSL)
set(DV_BASE_TRIPLE ${CMAKE_HOST_SYSTEM_PROCESSOR}-conda-linux-gnu)
set(CMAKE_C_COMPILER ${DV_BASE}/bin/${DV_BASE_TRIPLE}-gcc)
set(CMAKE_CXX_COMPILER ${DV_BASE}/bin/${DV_BASE_TRIPLE}-g++)

# System calls newer than the base's headers; the code asks the kernel for them and copes where it says no.
set(DV_BASE_FLAGS "-DSYS_pidfd_open=434 -DSYS_epoll_pwait2=441 -fstack-protector-strong -fstack-clash-protection")
if(CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "x86_64")
  string(APPEND DV_BASE_FLAGS " -fcf-protection")
endif()
set(CMAKE_C_FLAGS_INIT ${DV_BASE_FLAGS})
set(CMAKE_CXX_FLAGS_INIT ${DV_BASE_FLAGS})
set(CMAKE_C_FLAGS_RELWITHDEBINFO_INIT -D_FORTIFY_SOURCE=2)
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO_INIT -D_FORTIFY_SOURCE=2)
set(CMAKE_EXE_LINKER_FLAGS_INIT "-pie -Wl,-z,relro,-z,now")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-Wl,-z,relro,-z,now")

set(DV_CARRY_LIBRARIES ON CACHE BOOL "")
set(DV_LLVM_CONFIG ${DV_BASE}/bin/llvm-config CACHE FILEPATH "")
set(DV_CLANG_RESOURCE_DIR ${DV_BASE}/headers/clang CACHE PATH "")
set(OPENSSL_ROOT_DIR ${DV_BASE_OPENSSL} CACHE PATH "")
set(OPENSSL_USE_STATIC_LIBS ON CACHE BOOL "")
