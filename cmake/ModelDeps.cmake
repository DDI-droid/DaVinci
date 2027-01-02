include(FetchContent)

block()
  set(CARES_STATIC ON CACHE BOOL "" FORCE)
  set(CARES_SHARED OFF CACHE BOOL "" FORCE)
  set(CARES_STATIC_PIC ON CACHE BOOL "" FORCE)
  set(CARES_INSTALL OFF CACHE BOOL "" FORCE)
  set(CARES_THREADS OFF CACHE BOOL "" FORCE)
  set(CARES_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(dv_cares
    URL https://github.com/c-ares/c-ares/releases/download/v1.34.9/c-ares-1.34.9.tar.gz
    URL_HASH SHA256=9364b70a12eb59a06830fb488d9357f90100dff0d98b23ea3593a183d43e6f2f
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(dv_cares)
  set(CARES_INCLUDE_DIR "${dv_cares_SOURCE_DIR}/include")
  set(CARES_LIBRARY c-ares::cares_static)
  set(CARES_USE_STATIC_LIBS ON)
  set(ENABLE_ARES ON)
  set(ENABLE_THREADED_RESOLVER OFF)
  set(BUILD_CURL_EXE OFF)
  set(BUILD_SHARED_LIBS OFF)
  set(BUILD_STATIC_LIBS ON)
  set(BUILD_TESTING OFF)
  set(CURL_USE_OPENSSL ON)
  set(CURL_USE_LIBPSL OFF)
  set(CURL_ZLIB OFF CACHE STRING "" FORCE)
  set(CURL_BROTLI OFF CACHE STRING "" FORCE)
  set(CURL_ZSTD OFF CACHE STRING "" FORCE)
  set(CURL_USE_LIBSSH2 OFF)
  set(USE_NGHTTP2 OFF)
  set(USE_LIBIDN2 OFF)
  foreach(protocol DICT FILE FTP GOPHER IMAP LDAP LDAPS MQTT POP3 RTSP SMB SMTP TELNET TFTP)
    set(CURL_DISABLE_${protocol} ON)
  endforeach()
  FetchContent_Declare(dv_curl
    URL https://github.com/curl/curl/releases/download/curl-8_24_0/curl-8.24.0.tar.xz
    URL_HASH SHA256=fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(dv_curl)
endblock()

block()
  set(JSON_BuildTests OFF)
  set(JSON_Install OFF)
  FetchContent_Declare(dv_json
    URL https://github.com/nlohmann/json/archive/55f93686c01528224f448c19128836e7df245f72.tar.gz
    URL_HASH SHA256=67f4cdd9ca930c9c1e130af4a437c7fc98fab77a2846fc2d2a14b4943831f8ef
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(dv_json)
endblock()
