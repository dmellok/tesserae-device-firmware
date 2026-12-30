#pragma once
#include <stddef.h>
void *heap_caps_malloc(size_t size, int caps);
void *heap_caps_realloc(void *ptr, size_t size, int caps);
