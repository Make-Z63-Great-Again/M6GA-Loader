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
    /* A payload that polls is alive: its idle time runs between calls. */
    if (atomic_load_explicit(PHASE_R,memory_order_acquire)==HANDED_OFF) d->last=now;
    /* The worker already owns the verified writable alias. */
    uint32_t latch=atomic_load_explicit(CTRL_W(d->alias,48u),memory_order_acquire);
    return latch==FX_BOOT_MOUNT_READY ? FX_CARD_MOUNT_READY :
           latch==FX_BOOT_MOUNT_PENDING ? FX_CARD_MOUNT_PENDING : FX_CARD_MOUNT_FAILED;
}

/* Wait for power, the stock UI and a mounted card, timed by the system counter
 * because the delay service counts timer interrupts. Event 25 with drive A
 * already reported ready needs only a short settle time. Any other evidence
 * keeps the full one, so a slower card A is still preferred over card B. */
static FxResult await_card(FxCardBootDrive *card) {
    uintptr_t a=card->alias;
    uint64_t since=card->began, a_since=since;
    for (;;) {
        FxCardMountState state=worker_mount_state(card);
        if (state==FX_CARD_MOUNT_FAILED) return FX_INTERRUPTED;
        uint64_t now=fx_card_boot_clock_ms(0);
        uint32_t events=atomic_load(CTRL_W(a,52u));
        int usable=powered() && stock_ui_present(), a_ready=0;
        if (usable && (events & ((1u<<FX_BOOT_APP_READY)|(1u<<FX_BOOT_CARD_MOUNT)))) {
            /* Both queries only read the mount table and never block. */
            a_ready=drive_ready('A');
            if (state!=FX_CARD_MOUNT_READY && (a_ready || drive_ready('B'))) {
                atomic_store(CTRL_W(a,48u),FX_BOOT_MOUNT_READY);
                state=FX_CARD_MOUNT_READY;
                since=now;
            }
        }
        if (state!=FX_CARD_MOUNT_READY) since=now;
        if (!a_ready || !(events & (1u<<FX_BOOT_CARD_MOUNT))) a_since=now;
        if (usable && state==FX_CARD_MOUNT_READY &&
            (now-since>=MOUNT_CONFIRM_MS || now-a_since>=MOUNT_SETTLE_MS)) break;
        if (now-card->began>=MOUNT_MS)
            return state==FX_CARD_MOUNT_READY ? FX_TIMEOUT : FX_EMPTY;
        if (fx_card_boot_wait_ms(0,MOUNT_POLL_MS)) return FX_IO;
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
    /* An idle Loader has nothing to cancel. A leftover ABORT would block the next start. */
    if (!phase || phase==READY || phase==SKIPPED) return;
    uintptr_t alias=fx_card_boot_active_alias();
    /* Preserve COMMITTING/COMMITTED. Port owns rollback and observes ABORT
     * before and after unmap. Closing the worker window prevents new claims. */
    if (fx_card_boot_alias_matches(alias))
        atomic_fetch_or_explicit(CTRL_W(alias,4u),FX_BOOT_GATE_ABORT|FX_BOOT_GATE_START_CLOSED,memory_order_release);
}
#endif
