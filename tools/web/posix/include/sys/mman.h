#pragma GCC system_header
#include_next <sys/mman.h>
// (WASI's mmap refuses what it doesn't know; here it only means "no swap")
#undef MAP_NORESERVE
#define MAP_NORESERVE 0
