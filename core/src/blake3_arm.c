// BLAKE3's NEON code, built only where the target is 64-bit ARM, as BLAKE3 turns NEON on by itself there.
#if defined(__aarch64__) || defined(__arm64__)
#include "blake3_neon.c"
#endif
