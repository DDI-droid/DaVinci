#pragma once
// The two calls Clang may emit when no C library is linked.
#ifdef __wasm__
extern "C" __attribute__((no_builtin("memset", "memcpy"))) void* memset(void* d, int c, unsigned long n) {
    unsigned char* p = (unsigned char*)d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}
extern "C" __attribute__((no_builtin("memset", "memcpy"))) void* memcpy(void* d, const void* s, unsigned long n) {
    unsigned char* p = (unsigned char*)d;
    const unsigned char* q = (const unsigned char*)s;
    while (n--) *p++ = *q++;
    return d;
}
#endif
