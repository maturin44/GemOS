#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>

#define MALLOC_CAP_DMA      (1u << 3)
#define MALLOC_CAP_INTERNAL (1u << 11)
#define MALLOC_CAP_SPIRAM   (1u << 10)
#define MALLOC_CAP_DEFAULT  (1u << 12)
#define MALLOC_CAP_8BIT     (1u << 2)

static inline void* heap_caps_malloc(size_t size, uint32_t /*caps*/) {
    return std::malloc(size);
}

static inline void* heap_caps_calloc(size_t n, size_t size, uint32_t /*caps*/) {
    return std::calloc(n, size);
}

static inline void* heap_caps_realloc(void* ptr, size_t size, uint32_t /*caps*/) {
    return std::realloc(ptr, size);
}

static inline void heap_caps_free(void* ptr) {
    std::free(ptr);
}

static inline size_t heap_caps_get_free_size(uint32_t /*caps*/) {
    return 184u * 1024u;
}

static inline size_t heap_caps_get_minimum_free_size(uint32_t /*caps*/) {
    return 128u * 1024u;
}

static inline size_t heap_caps_get_total_size(uint32_t /*caps*/) {
    return 320u * 1024u;
}

static inline size_t heap_caps_get_largest_free_block(uint32_t /*caps*/) {
    return 112u * 1024u;
}
