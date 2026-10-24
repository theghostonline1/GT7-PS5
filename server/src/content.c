// Content built into the payload, so the console needs nothing but the .elf:
//   content/shop_info.json   the game's own dealership file from 2026-10-21 (used and legend car dealers,
//                            trade-in prices), with every car back in stock. delivery.c falls back to it.
#include "hs.h"

#ifdef __APPLE__
#define SYM(name) "_" #name
#define RODATA    ".const"
#else
#define SYM(name) #name
#define RODATA    ".section .rodata"
#endif

// Paths are relative to server/, where make runs the compiler.
__asm__(RODATA "\n"
               ".globl " SYM(content_shop_info) "\n" SYM(content_shop_info) ":\n"
               ".incbin \"content/shop_info.json\"\n"
               ".byte 0\n"
               ".text\n");
