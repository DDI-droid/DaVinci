// PAD bytes before the code of a file, to see what its place does.
#ifdef PAD
#define PAD_TEXT_(n) #n
#define PAD_TEXT(n) PAD_TEXT_(n)
#ifdef __APPLE__
__asm__(".text\n.space " PAD_TEXT(PAD) "\n");
#else
__asm__(".section .text.startup,\"ax\",@progbits\n.skip " PAD_TEXT(PAD) "\n.text\n.skip " PAD_TEXT(PAD) "\n");
#endif
#endif
