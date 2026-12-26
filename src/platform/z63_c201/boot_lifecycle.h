#ifndef Z63_BOOT_LIFECYCLE_H
#define Z63_BOOT_LIFECYCLE_H

/* Internal to card_boot_entry.c. Host tests supply the same control-page
 * interface and simulate monotonic time, card events and power changes. */
/* A mount may precede APP_READY. Latch it without allocating a worker stack. */
static int record_boot_event(uintptr_t alias, uint32_t event, int power_ok) {
    uint32_t bit=1u<<event;
    uint32_t events=atomic_fetch_or(CTRL_W(alias,52u),bit)|bit;
    if (event==FX_BOOT_CARD_MOUNT)
        atomic_store(CTRL_W(alias,48u),FX_BOOT_MOUNT_READY);
    return (events & (1u<<FX_BOOT_APP_READY)) && (power_ok || event==FX_BOOT_CARD_MOUNT);
}

/* Wait until handoff to keep the empty-card gate restartable. */
static void publish_app_ready(uintptr_t alias) {
    if (atomic_load(CTRL_W(alias,52u)) & (1u<<FX_BOOT_APP_READY))
        atomic_fetch_or(CTRL_W(alias,4u),FX_BOOT_GATE_APP_READY);
}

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
 * because the delay service counts timer interrupts. Use the 150 ms confirm
 * window after an explicit CARD_MOUNT (event 25); keep the conservative 500 ms
 * window when only APP_READY + drive status latched readiness. */
static FxResult await_card(FxCardBootDrive *card) {
    uintptr_t a=card->alias;
    uint64_t slow_deadline=UINT64_MAX;
    for (;;) {
        FxCardMountState state=worker_mount_state(card);
        if (state==FX_CARD_MOUNT_FAILED) return FX_INTERRUPTED;
        uint64_t now=fx_card_boot_clock_ms(0);
        /* Keep a mount that arrived too late for this worker to confirm. */
        if (now-card->began<=MOUNT_MS-MOUNT_CONFIRM_FAST_MS)
            atomic_store(CTRL_W(a,56u),0u);
        uint32_t events=atomic_load(CTRL_W(a,52u));
        if ((events & (1u<<FX_BOOT_APP_READY)) && powered() && stock_ui_present()) {
            if (state!=FX_CARD_MOUNT_READY &&
                (drive_ready('A') || drive_ready('B'))) {
                atomic_store(CTRL_W(a,48u),FX_BOOT_MOUNT_READY);
                state=FX_CARD_MOUNT_READY;
            }
            if (state==FX_CARD_MOUNT_READY) {
                uint32_t confirm_ms=(events & (1u<<FX_BOOT_CARD_MOUNT))
                    ? MOUNT_CONFIRM_FAST_MS : MOUNT_CONFIRM_MS;
                if (now+confirm_ms<slow_deadline) slow_deadline=now+confirm_ms;
                if (now>=slow_deadline) break;
            } else {
                slow_deadline=UINT64_MAX;
            }
        } else {
            slow_deadline=UINT64_MAX;
        }
        /* No payload has been touched. A subsequent mount can start afresh. */
        if (now-card->began>=MOUNT_MS) return FX_EMPTY;
        if (fx_card_boot_wait_ms(0,MOUNT_POLL_MS)) return FX_IO;
    }
    return FX_OK; /* open_boot rechecks cancellation and mount before each open. */
}

/* Poll A then B with stepped backoff (50/50/100/100/250 ms...) until MOUNT_MS
 * elapses from worker start. A real mount authorizes A/B filesystem probes even
 * if drive status lags; APP_READY alone still requires a ready volume. */
static int32_t open_boot(FxCardBootDrive *card, int32_t open_rc[2], uint32_t *rounds_out) {
    char path[]=FX_BOOT_PAYLOAD_PATH;
    uint32_t round=0u;
    for (;;) {
        atomic_store(CTRL_W(card->alias,56u),0u);
        ++round;
        if (rounds_out) *rounds_out=round;
        int mounted=(atomic_load(CTRL_W(card->alias,52u)) & (1u<<FX_BOOT_CARD_MOUNT))!=0;
        for (char drive='A';drive<='B';++drive) {
            if (worker_mount_state(card)!=FX_CARD_MOUNT_READY || !powered()) return -1;
            if (!mounted && !drive_ready(drive)) continue;
            path[0]=card->drive=drive;
            int32_t fd=fx_card_boot_open(card,path,FX_TEXT_READ);
            if (open_rc) open_rc[drive-'A']=fd;
            if (fd>=0) {
                atomic_store(CTRL_W(card->alias,20u),FX_BOOT_STAGE_LOADER_READ);
                return fd;
            }
        }
        if (fx_card_boot_clock_ms(0)-card->began>=MOUNT_MS) break;
        uint32_t wait_ms=round<=2u ? 50u : (round<=4u ? 100u : 250u);
        if (fx_card_boot_wait_ms(card,wait_ms)!=FX_OK) break;
    }
    return -1;
}

/* Do not sleep, repair translations, or allocate during power-down.
 * Once the Port owns dispatch it also handles shutdown for its workers. */
static void cancel_pending_load(void) {
    if (!fx_card_boot_control_ready()) return;
    uint32_t phase=atomic_load_explicit(PHASE_R,memory_order_acquire);
    uintptr_t alias=fx_card_boot_active_alias();
    if (!fx_card_boot_alias_matches(alias)) return;
    if (!phase) {
        atomic_store(CTRL_W(alias,52u),0u);
        atomic_store(CTRL_W(alias,48u),0u);
        return;
    }
    atomic_store_explicit(CTRL_W(alias,64u),1u,memory_order_release);
    if (phase==READY || phase==SKIPPED) return;
    /* Preserve COMMITTING/COMMITTED. Port owns rollback and observes ABORT
     * before and after unmap. Closing the worker window prevents new claims. */
    atomic_fetch_or_explicit(CTRL_W(alias,4u),FX_BOOT_GATE_ABORT|FX_BOOT_GATE_START_CLOSED,memory_order_release);
}
#endif
