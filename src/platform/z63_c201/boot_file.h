#ifndef Z63_BOOT_FILE_H
#define Z63_BOOT_FILE_H

/* One sequential pass. The FNB3 length only bounds allocation. A short
 * read is not EOF, and stage() must still verify the entire container. */
static FxResult read_boot_file(BootDiag *d, StageContext *ctx, int32_t fd, Z63NativeCardRead read) {
    _Alignas(512) union { uint8_t bytes[512]; FxCardPayloadHeader header; } first;
    uint8_t *raw=0, *buf=first.bytes;
    uint32_t limit=sizeof(first), loaded=0u;
    FxResult rc;
    for (;;) {
        rc=FX_INTERRUPTED;
        if (worker_mount_state(d)!=FX_CARD_MOUNT_READY) break;
        uint32_t ask=limit-loaded, got;
        if (ask>65536u) ask=65536u;
        uint32_t error=fx_card_boot_read_chunk(read,fd,buf+loaded,ask,&got);
#ifdef FX_Z63_DIAG
        d->read_rc=error;
        d->step=raw ? 3u : 1u;
#endif
        rc=FX_IO;
        if (error || got>ask) break;
        if (!got) {
            if (raw && loaded+1u==limit) rc=FX_OK;
            break;
        }
        loaded+=got;
        if (worker_mount_state(d)!=FX_CARD_MOUNT_READY) { rc=FX_INTERRUPTED; break; }
        bump_progress(d);
        if (!raw && loaded>=sizeof(first.header)) {
            uint32_t header=first.header.header_bytes, image=first.header.image_bytes;
            if (first.header.magic!=FX_CARD_PAYLOAD_MAGIC || header<sizeof(first.header) ||
                header>FX_CARD_PAYLOAD_HEADER_MAX || (header&3u) || image<4u ||
                image>FX_CARD_READ_MAX-header || loaded>header+image) break;
            /* Reserve one byte past the declared length to detect trailing data. */
            limit=header+image+1u;
            raw=fx_card_boot_allocate(0,((limit+63u)&~63u)+512u);
            if (!raw) { rc=FX_BUDGET; break; }
            buf=(uint8_t *)(((uintptr_t)raw+511u)&~(uintptr_t)511u);
            memcpy(buf,first.bytes,loaded);
        }
        if (loaded==limit) break;
    }
    if (fx_card_boot_close(0,fd)) rc=FX_CLOSE;
    if (rc==FX_OK && worker_mount_state(d)!=FX_CARD_MOUNT_READY) rc=FX_INTERRUPTED;
#ifdef FX_Z63_DIAG
    d->length=raw ? limit-1u : 0u;
    d->loaded=loaded;
    if (rc==FX_OK) d->step=4u;
#endif
    if (rc==FX_OK) rc=stage(ctx,buf,loaded);
    if (raw) fx_card_boot_release(0,raw);
    return rc;
}

#endif
