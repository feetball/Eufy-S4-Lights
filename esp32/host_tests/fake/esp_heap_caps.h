// Host build stand-in: plenty of memory.
#pragma once
#include <cstddef>
#define MALLOC_CAP_8BIT 4
inline size_t heap_caps_get_free_size(int) { return 200 * 1024; }
inline size_t heap_caps_get_largest_free_block(int) { return 100 * 1024; }
