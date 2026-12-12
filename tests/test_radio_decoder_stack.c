/* Compile the production minimp3 implementation in its radio-worker mode. */
#define MINIMP3_STATIC_SCRATCH
#define MINIMP3_STATIC_SCRATCH_ATTR __attribute__((section(".ext_ram.bss")))
#define MINIMP3_IMPLEMENTATION
#include "../src/esp32/third_party/minimp3.h"
