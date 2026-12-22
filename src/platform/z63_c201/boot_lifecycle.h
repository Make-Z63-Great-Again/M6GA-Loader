#ifndef Z63_BOOT_LIFECYCLE_H
#define Z63_BOOT_LIFECYCLE_H

/* Internal to card_boot_entry.c. Host tests supply the same control-page
 * interface and simulate monotonic time, card events and power changes. */
/* Deadlines are cooperative: never free or unmap an executing payload. */
static FxCardMountState worker_mount_state(void *context) {
    FxCardBootDrive *d=context;
    if (atomic_load_explicit(GATE_R,memory_order_acquire)&FX_BOOT_GATE_ABORT)
        return FX_CARD_MOUNT_FAILED;
    uint64_t now=fx_card_boot_clock_ms(0);
    if (now-d->began >= BARRIER_HARD_MS || now-d->last >= BARRIER_IDLE_MS) {
        atomic_fetch_or(CTRL_W(d->alias,4u),FX_BOOT_GATE_ABORT|FX_BOOT_GATE_BARRIER_EXPIRED);
        return FX_CARD_MOUNT_FAILED;
    }
    /* The worker already owns the verified writable alias. */
    uint32_t latch=atomic_load_explicit(CTRL_W(d->alias,48u),memory_order_acquire);
    return latch==FX_BOOT_MOUNT_READY ? FX_CARD_MOUNT_READY :
           latch==FX_BOOT_MOUNT_PENDING ? FX_CARD_MOUNT_PENDING : FX_CARD_MOUNT_FAILED;
}

static FxResult await_card(FxCardBootDrive *card) {
    uintptr_t a=card->alias;
    int checked=0;
    unsigned stable=0;
    for (unsigned elapsed=0;;elapsed+=100u) {
        FxCardMountState state=worker_mount_state(card);
        if (state==FX_CARD_MOUNT_FAILED) return FX_INTERRUPTED;
        if (elapsed>=MOUNT_MS)
            return atomic_load(CTRL_W(a,48u)) ? FX_TIMEOUT : FX_EMPTY;
        if (state==FX_CARD_MOUNT_READY) stable+=100u;
        else stable=0;
        if (fx_card_boot_wait_ms(0,100u)) return FX_IO;
        if (!powered() || !stock_ui_present()) continue;
        if (stable>=MOUNT_CONFIRM_MS) break;
        if (state==FX_CARD_MOUNT_READY || (atomic_load(GATE_R)&FX_BOOT_GATE_ABORT)) continue;
        if (!checked && (atomic_load(CTRL_W(a,52u)) & (1u<<FX_BOOT_APP_READY))) {
            checked=1;
            if (drive_ready('A') || drive_ready('B'))
                atomic_store(CTRL_W(a,48u),FX_BOOT_MOUNT_READY);
        }
    }
    if (worker_mount_state(card)!=FX_CARD_MOUNT_READY) return FX_INTERRUPTED;
    atomic_store(CTRL_W(a,20u),FX_BOOT_STAGE_LOADER_READ);
    return FX_OK;
}

/* Do not sleep, repair translations, or allocate during power-down.
 * Once the Port owns dispatch it also handles shutdown for its workers. */
static void cancel_pending_load(void) {
    if (!fx_card_boot_control_ready()) return;
    uint32_t phase=atomic_load_explicit(PHASE_R,memory_order_acquire);
    if (phase==READY || phase==SKIPPED || (!phase && !atomic_load(GATE_R))) return;
    uintptr_t alias=fx_card_boot_active_alias();
    /* Preserve COMMITTING/COMMITTED. Port owns rollback and observes ABORT
     * before and after unmap. Closing the worker window prevents new claims. */
    if (fx_card_boot_alias_matches(alias))
        atomic_fetch_or_explicit(CTRL_W(alias,4u),FX_BOOT_GATE_ABORT|FX_BOOT_GATE_START_CLOSED,memory_order_release);
}
#endif
