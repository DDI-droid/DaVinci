include(FetchContent)

block()
  set(BUILD_CURL_EXE OFF)
  set(BUILD_SHARED_LIBS OFF)
  set(BUILD_STATIC_LIBS ON)
  set(BUILD_TESTING OFF)
  set(CURL_USE_OPENSSL ON)
  set(CURL_USE_LIBPSL OFF)
  set(CURL_ZLIB OFF)
  set(CURL_BROTLI OFF)
  set(CURL_ZSTD OFF)
  set(CURL_DISABLE_LDAP ON)
  set(ENABLE_THREADED_RESOLVER ON)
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
