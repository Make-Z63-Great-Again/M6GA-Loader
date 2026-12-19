#include "z63_boot_read.h"

enum { BOOT_READ_BYTES = 65536u };
#define Z63_READ_INVALID UINT32_C(0x80000001)

uint32_t z63_boot_read(void *context, int32_t fd, void *buffer, uint32_t bytes, uint32_t *done)
{
    if (!done)
        return Z63_READ_INVALID;
    *done = 0u;
    if (!context || fd < 0 || !buffer || !bytes || bytes > BOOT_READ_BYTES)
        return Z63_READ_INVALID;
    Z63NativeCardRead read = *(const Z63NativeCardRead *)context;
    if (!read)
        return Z63_READ_INVALID;

    /* Return to the caller's deadline and mount checks after each native read. */
    uint32_t actual = UINT32_MAX;
    uint32_t status = read(fd, buffer, bytes, &actual);
    if (status != 0u)
        return status;
    if (actual > bytes)
        return Z63_READ_INVALID;
    *done = actual;
    return 0u;
}
