// Android/OHOS port: malloc zones are the one bionic heap (an own zone only kept Unreal's allocations apart for accounting); malloc_size = malloc_usable_size.
// The zone calls guarantee 16-byte alignment, as macOS/iOS malloc zones do (hle_uemalloc.c's Unreal allocator hands the pointers to engines that check it:
// BD2's physx BroadcastingAllocator rejects a misaligned block by turning it into NULL, which crashed the game at startup).
#pragma once
#include <malloc.h>
#include <stdlib.h>
typedef struct dm_malloc_zone {
    size_t (*size)(struct dm_malloc_zone *zone, const void *ptr);
} malloc_zone_t;
static inline size_t malloc_size(const void *p) { return p ? malloc_usable_size((void *)p) : 0; }
static inline size_t dm_malloc_zone_size_(malloc_zone_t *z, const void *p) { (void)z; return malloc_size(p); }
static inline malloc_zone_t *malloc_create_zone(size_t start, unsigned flags) { (void)start; (void)flags; static malloc_zone_t z = { dm_malloc_zone_size_ }; return &z; }
static inline malloc_zone_t *malloc_default_zone(void) { static malloc_zone_t z = { dm_malloc_zone_size_ }; return &z; }
static inline void malloc_set_zone_name(malloc_zone_t *z, const char *n) { (void)z; (void)n; }
static inline void *malloc_zone_malloc(malloc_zone_t *z, size_t n) { (void)z; return memalign(16, n); }
static inline void *malloc_zone_calloc(malloc_zone_t *z, size_t c, size_t n) { (void)z; size_t t = c * n; void *p = memalign(16, t ? t : 1); return p ? memset(p, 0, t) : p; }
static inline void *malloc_zone_memalign(malloc_zone_t *z, size_t a, size_t n) { (void)z; return memalign(a, n); }
static inline void *malloc_zone_realloc(malloc_zone_t *z, void *p, size_t n) { (void)z; return realloc(p, n); }
static inline void malloc_zone_free(malloc_zone_t *z, void *p) { (void)z; free(p); }
