#ifndef Z63_FENESTRA_BOOT_READ_H
#define Z63_FENESTRA_BOOT_READ_H

#include "fenestra_text.h"

typedef uint32_t (*Z63NativeCardRead)(int32_t, void *, uint32_t, uint32_t *);

/* FxTextFiles::read adapter. Its context points to a Z63NativeCardRead. */
uint32_t z63_boot_read(void *context, int32_t fd, void *buffer, uint32_t bytes, uint32_t *done);

#endif
