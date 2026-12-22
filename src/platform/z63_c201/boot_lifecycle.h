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
 * because the delay service counts timer interrupts. Event 25 allows fast start
 * with A ready, or B ready and the CFB detect bit clear. Keep the full
 * fallback window for a detected CFB that has not yet mounted. */
static FxResult await_card(FxCardBootDrive *card) {
    uintptr_t a=card->alias;
    uint64_t since=card->began, fast_since=UINT64_MAX;
    for (;;) {
        FxCardMountState state=worker_mount_state(card);
        if (state==FX_CARD_MOUNT_FAILED) return FX_INTERRUPTED;
        uint64_t now=fx_card_boot_clock_ms(0);
        uint32_t events=atomic_load(CTRL_W(a,52u));
        int usable=powered() && stock_ui_present(), fast=0;
        /* APP_READY alone needs a single positive mount check. Event 25
         * still needs continuous evidence throughout the short settle. */
        int mounted=(events & (1u<<FX_BOOT_CARD_MOUNT))!=0;
        if (usable && (mounted || (state!=FX_CARD_MOUNT_READY && (events & (1u<<FX_BOOT_APP_READY))))) {
            int a_ready=drive_ready('A');
            int ready=a_ready || drive_ready('B');
            fast=mounted && ready && (a_ready || slot_absent('A'));
            if (state!=FX_CARD_MOUNT_READY && ready) {
                atomic_store(CTRL_W(a,48u),FX_BOOT_MOUNT_READY);
                state=FX_CARD_MOUNT_READY;
                since=now;
            }
        }
        if (state!=FX_CARD_MOUNT_READY) since=now;
        if (!fast) fast_since=UINT64_MAX;
        else if (fast_since==UINT64_MAX) fast_since=now;
        if (usable && state==FX_CARD_MOUNT_READY &&
            (now-since>=MOUNT_CONFIRM_MS || (fast_since!=UINT64_MAX && now-fast_since>=MOUNT_SETTLE_MS))) break;
        if (now-card->began>=MOUNT_MS)
            return state==FX_CARD_MOUNT_READY ? FX_TIMEOUT : FX_EMPTY;
        if (fx_card_boot_wait_ms(0,MOUNT_POLL_MS)) return FX_IO;
    }
    if (worker_mount_state(card)!=FX_CARD_MOUNT_READY) return FX_INTERRUPTED;
    return FX_OK;
}

/* Only a missing file on a ready drive is definitive. An unknown or
 * detected slot may still mount. Recheck both drives on every pass. */
static int32_t open_boot(FxCardBootDrive *card) {
    char path[]=FX_BOOT_PAYLOAD_PATH;
    atomic_store(CTRL_W(card->alias,56u),0u);
    for (unsigned pass=6;pass;--pass) {
        int retry=0;
        for (char drive='A';drive<='B';drive++) {
            if (worker_mount_state(card)!=FX_CARD_MOUNT_READY) return -1;
            if (!drive_ready(drive)) {
                if (!slot_absent(drive)) retry=1;
                continue;
            }
            path[0]=card->drive=drive;
            int32_t fd=fx_card_boot_open(card,path,FX_TEXT_READ);
            if (fd>=0) {
                atomic_store(CTRL_W(card->alias,20u),FX_BOOT_STAGE_LOADER_READ);
                return fd;
            }
            if ((uint32_t)fd!=FX_BOOT_MISSING_ERROR) retry=1;
        }
        if (!retry || pass==1 || fx_card_boot_wait_ms(card,200u)!=FX_OK) break;
    }
    return -1;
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
