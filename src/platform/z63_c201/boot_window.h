#ifndef Z63_BOOT_WINDOW_H
#define Z63_BOOT_WINDOW_H

#include <stdint.h>

/* One read-only directory walk. The caller owns the aligned scratch space,
 * serializes access and discards this state on error, cancellation or removal. */
typedef struct {
    uint64_t next, end;
    uint32_t spc, left, available, index, probes;
} FxBootWindow;

static inline int fx_boot_window_begin(FxBootWindow *w, uint64_t heap, uint64_t end,
                                       uint32_t root, uint32_t spc) {
    *w = (FxBootWindow){0};
    if (!spc || (spc & (spc - 1u)) || spc > 65536u || heap >= end ||
        root < 2u || root >= 0xfffffff7u || root - 2u >= (end - heap) / spc) return 0;
    w->next = heap + (uint64_t)(root - 2u) * spc;
    w->end = end;
    w->spc = spc;
    return 1;
}

/* The stock sector cache may already hold the first sector. Never predict the
 * next FAT link. Zero disables prefetch. With a nonzero index, serve a
 * cache hit. Otherwise read the returned count (one goes directly to dst). */
static inline uint32_t fx_boot_window_plan(FxBootWindow *w, uint64_t sector, uint32_t capacity) {
    if (!w->spc || !capacity || sector >= w->end ||
        (w->available && capacity <= w->available + w->index) ||
        (sector != w->next && (w->probes || sector != w->next + 1u || w->spc == 1u))) {
        w->spc = 0u;
        return 0u;
    }
    if (!w->probes) w->left = w->spc - (uint32_t)(sector - w->next);
    if (!w->left) w->left = w->spc;
    w->next = sector + 1u;
    uint32_t n = w->left--;
    if (w->available) {
        --w->available;
        ++w->index;
        return 1u;
    }
    w->index = 0u;
    if (n > w->end - sector) n = (uint32_t)(w->end - sector);
    if (n > capacity) n = capacity;
    if (n > 256u) n = 256u;
    if (!w->probes) n = 1u;
    else if (w->probes == 1u && n > 3u) n = 3u;
    else if (w->probes == 2u && n > 32u) n = 32u;
    if (w->probes < 3u) ++w->probes;
    w->available = n - 1u;
    return n;
}

/* Serve only sectors made entirely of deleted entries. The stock reader owns
 * all active entries, the end marker and unaligned destinations. */
static inline int fx_boot_window_copy(FxBootWindow *w, uint8_t *dst, const uint8_t *buffer) {
    if (!w->spc || !dst || !buffer || (((uintptr_t)dst | (uintptr_t)buffer) & 7u)) {
        w->spc = 0u;
        return 0;
    }
    const uint8_t *sector = buffer + w->index * 512u;
    for (unsigned i = 0; i < 512u; i += 32u) {
        if (!sector[i] || (sector[i] & 128u)) {
            w->spc = 0u;
            return 0;
        }
    }
    typedef uint64_t Word __attribute__((__may_alias__));
    const Word *s = (const Word *)sector;
    Word *d = (Word *)dst;
    for (unsigned i = 0; i < 64u; i += 4u) {
        d[i] = s[i]; d[i+1] = s[i+1]; d[i+2] = s[i+2]; d[i+3] = s[i+3];
    }
    return 1;
}
#endif
