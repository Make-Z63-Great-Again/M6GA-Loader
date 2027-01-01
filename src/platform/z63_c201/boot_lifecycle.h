#ifndef Z63_BOOT_LIFECYCLE_H
#define Z63_BOOT_LIFECYCLE_H

/* Internal to card_boot_entry.c. Host tests supply the same control-page
 * interface and simulate monotonic time, card events and power changes. */

enum { POWER_DOWN_CANCEL = 16u, POWER_OK = 1u<<25 };

static void latch_mount(uintptr_t alias) {
    atomic_fetch_or(CTRL_W(alias,52u),1u<<FX_BOOT_CARD_MOUNT);
    atomic_store(CTRL_W(alias,48u),FX_BOOT_MOUNT_READY);
}

#ifdef FX_BOOT_P1
static void pending_a_mount(uintptr_t a) {
    /* A replacement card cannot inherit a completion or retry from its predecessor. */
    atomic_fetch_or(CTRL_W(a,52u),1u<<P1_A_PENDING);
    atomic_store(CTRL_W(a,56u),0u);
    atomic_fetch_and(CTRL_W(a,52u),~(1u<<FX_BOOT_CARD_MOUNT));
    atomic_store(CTRL_W(a,48u),FX_BOOT_MOUNT_PENDING);
}

static int other_slot_event(uint32_t event, uint32_t slot) {
    if (!slot) return 0;
    if (event==P1_A_PENDING) return 1;
    return event==FX_BOOT_CARD_MOUNT && fx_card_boot_control_ready() &&
           (atomic_load(PHASE_R+13u) & (1u<<P1_A_PENDING));
}
#endif

/* Only A insertion invalidates readiness before stock dispatch. */
static int dispatch_boot_event(uint32_t event) {
#ifdef FX_BOOT_P1
    if (event==P1_A_PENDING) {
        if (!fx_card_boot_control_ready() || !atomic_load(PHASE_R)) return 1;
        if (atomic_load(PHASE_R)==STARTED) {
            uintptr_t a=fx_card_boot_active_alias();
            if (fx_card_boot_alias_matches(a)) pending_a_mount(a);
        }
        return 0;
    }
#endif
    if (event!=FX_BOOT_CARD_MOUNT && event!=FX_BOOT_APP_READY && event!=POWER_DOWN_CANCEL) return 0;
    if (!fx_card_boot_control_ready()) return event!=POWER_DOWN_CANCEL;
    uint32_t phase=atomic_load(PHASE_R);
    if (phase || event==POWER_DOWN_CANCEL) {
        uintptr_t a=fx_card_boot_active_alias();
        if (!fx_card_boot_alias_matches(a)) return 0;
        /* Only a boot last blocked by power may consume an idle cancellation. */
        if (!phase)
            return !atomic_load(GATE_R) && !(atomic_load(CTRL_W(a,68u)) & POWER_OK) &&
                   (atomic_load(CTRL_W(a,52u)) & (1u<<FX_BOOT_APP_READY)) && powered();
        if ((phase==READY || phase==SKIPPED) &&
            atomic_load(CTRL_W(a,64u)) && (power_word(a)&POWER_OK)) {
            /* Only an explicit power-down cancellation resumes the same app. */
            atomic_fetch_and(CTRL_W(a,52u),event==POWER_DOWN_CANCEL ? 1u<<FX_BOOT_APP_READY : 0u);
#ifdef FX_BOOT_TIMING
            for (unsigned off=TIMING_WORKER;off<=TIMING_MOUNT;off+=8u)
                atomic_store(timing_field(a, off), 0);
#endif
            static const uint8_t reset_offs[]={64u,56u,48u,24u,20u,4u,0u};
            for (unsigned i=0u;i<sizeof(reset_offs);++i)
                atomic_store(CTRL_W(a,reset_offs[i]),0u);
            return 1;
        }
        if (phase!=STARTED || event!=FX_BOOT_CARD_MOUNT) return 0;
#ifdef FX_BOOT_TIMING
        timing_stamp(a, TIMING_MOUNT);
#endif
        latch_mount(a);
#ifdef FX_BOOT_P1
        atomic_fetch_and(CTRL_W(a,52u),~(1u<<P1_A_PENDING));
#endif
        atomic_store(CTRL_W(a,56u),1u);
        phase=atomic_load(PHASE_R);
    }
    return !phase && (event==FX_BOOT_CARD_MOUNT || !atomic_load(GATE_R));
}

/* A mount may precede APP_READY. Latch it without allocating a worker stack. */
static int record_boot_event(uintptr_t alias, uint32_t event) {
#ifdef FX_BOOT_P1
    if (event==P1_A_PENDING) {
        pending_a_mount(alias);
        return 0;
    }
#endif
    int power_ok=(power_word(alias)&POWER_OK)!=0u;
#ifdef FX_BOOT_TIMING
    if (event==FX_BOOT_APP_READY) timing_stamp(alias, TIMING_APP);
    if (event==FX_BOOT_CARD_MOUNT) timing_stamp(alias, TIMING_MOUNT);
#endif
    uint32_t bit=1u<<event;
    uint32_t events=atomic_fetch_or(CTRL_W(alias,52u),bit)|bit;
    if (event==FX_BOOT_CARD_MOUNT) {
        atomic_store(CTRL_W(alias,48u),FX_BOOT_MOUNT_READY);
#ifdef FX_BOOT_P1
        atomic_fetch_and(CTRL_W(alias,52u),~(1u<<P1_A_PENDING));
#endif
    }
    return (events & (1u<<FX_BOOT_APP_READY)) && (power_ok || event==FX_BOOT_CARD_MOUNT);
}

/* Publish idle before rechecking a mount that raced the last open attempt. */
static int retry_late_mount(uintptr_t alias) {
    atomic_fetch_and(CTRL_W(alias,52u),~(1u<<FX_BOOT_CARD_MOUNT));
    (void)power_word(alias);
    atomic_store(CTRL_W(alias,48u),0u);
    atomic_store(CTRL_W(alias,0u),0u);
    if (!atomic_load(CTRL_W(alias,56u))) return 0;
    uint32_t idle=0;
    if (!atomic_compare_exchange_strong(CTRL_W(alias,0u),&idle,STARTED)) return 0;
#if defined(FX_BOOT_STABLE_A) && defined(FX_BOOT_TIMING)
    atomic_store(CTRL_W(alias,TIMING_MODE),0u);
#endif
    atomic_fetch_or(CTRL_W(alias,4u),FX_BOOT_GATE_START_OPEN);
    latch_mount(alias);
    return 1;
}

/* Wait until handoff to keep the empty-card gate restartable. */
static void publish_app_ready(uintptr_t alias) {
    if (atomic_load(CTRL_W(alias,52u)) & (1u<<FX_BOOT_APP_READY))
        atomic_fetch_or(CTRL_W(alias,4u),FX_BOOT_GATE_APP_READY);
}

#ifdef FX_BOOT_P1
/* A removal can win while staging or between the two publication stores. */
static int publish_p1_handoff(uintptr_t alias, char drive) {
    if (p1_removed()) atomic_fetch_or(CTRL_W(alias,4u),FX_BOOT_GATE_ABORT);
    if (!(atomic_load(GATE_R)&FX_BOOT_GATE_ABORT)) {
        atomic_store(CTRL_W(alias,16u),FX_BOOT_DRIVE_MAGIC | (uint32_t)(uint8_t)drive);
        publish_app_ready(alias);
        if (!p1_finish_handoff(alias,drive)) atomic_fetch_or(CTRL_W(alias,4u),FX_BOOT_GATE_ABORT);
        if (!(atomic_load(GATE_R)&FX_BOOT_GATE_ABORT)) return 1;
    }
    atomic_store(CTRL_W(alias,16u),0u);
    atomic_fetch_and(CTRL_W(alias,4u),~(uint32_t)FX_BOOT_GATE_APP_READY);
    return 0;
}
#endif

/* Deadlines are cooperative: never free or unmap an executing payload. */
static FxCardMountState worker_mount_state(void *context) {
    FxCardBootDrive *d=context;
#ifdef FX_BOOT_P1
    if (atomic_load(PHASE_R)==STARTED && p1_removed())
        atomic_fetch_or(CTRL_W(d->alias,4u),FX_BOOT_GATE_ABORT);
#endif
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
 * window when only APP_READY + drive status latched readiness. Only the
 * opt-in P1 build can borrow this window for a guarded, A-only open. */
static FxResult await_card_or_open(FxCardBootDrive *card, int32_t *early_fd) {
    *early_fd=-1;
#ifdef FX_BOOT_P1
    int first_mount=1;
#endif
    uintptr_t a=card->alias;
    uint64_t slow_deadline=UINT64_MAX;
#ifdef FX_BOOT_STABLE_A
    int stable_a=0;
    uint64_t quiet_after=0;
    int saw_empty=0;
    uint64_t last=card->began;
#endif
    for (;;) {
        FxCardMountState state=worker_mount_state(card);
        if (state==FX_CARD_MOUNT_FAILED) return FX_INTERRUPTED;
        uint64_t now=fx_card_boot_clock_ms(0);
#ifdef FX_BOOT_STABLE_A
        uint32_t interval=(uint32_t)(now-last);
        last=now;
#endif
        /* Keep a mount that arrived too late for this worker to confirm. */
        if (now-card->began<=MOUNT_MS-MOUNT_CONFIRM_FAST_MS)
            atomic_store(CTRL_W(a,56u),0u);
        uint32_t events=atomic_load(CTRL_W(a,52u));
        int ready=(events & (1u<<FX_BOOT_APP_READY))!=0;
#ifdef FX_BOOT_P1
        if (events & (1u<<P1_A_PENDING)) ready=0;
#endif
        int power_ok=ready && powered();
        int ui_ok=power_ok && stock_ui_present();
        if (ui_ok) {
            int a_ready=0;
            if (state!=FX_CARD_MOUNT_READY &&
                ((a_ready=drive_ready('A')) || drive_ready('B'))) {
                atomic_store(CTRL_W(a,48u),FX_BOOT_MOUNT_READY);
                state=FX_CARD_MOUNT_READY;
            }
            if (state==FX_CARD_MOUNT_READY) {
                uint32_t confirm_ms=(events & (1u<<FX_BOOT_CARD_MOUNT))
                    ? MOUNT_CONFIRM_FAST_MS : MOUNT_CONFIRM_MS;
                if (now+confirm_ms<slow_deadline) slow_deadline=now+confirm_ms;
#ifdef FX_BOOT_STABLE_A
                /* A held FILESRV can outlive the original confirmation.
                 * A real mount can still release the worker immediately. */
                if (!(events & (1u<<FX_BOOT_CARD_MOUNT)) &&
                    now+MOUNT_CONFIRM_FAST_MS>=slow_deadline &&
                    P1_VOLUME[0x72]==4u && p1_service()==P1_HELD && drive_ready('A'))
                    slow_deadline=now+MOUNT_CONFIRM_FAST_MS;
#endif
                if (now>=slow_deadline) break;
#ifdef FX_BOOT_P1
#ifdef FX_BOOT_STABLE_A
                int mounted=(events & (1u<<FX_BOOT_CARD_MOUNT))!=0;
                /* Require a prior powered, UI-ready poll with neither drive
                 * ready. Never borrow B's wait or a delay in bringing up UI.
                 * The original 500 ms window must fit before timeout. */
                uint64_t age=now-card->began;
                int late_a=a_ready && saw_empty && age>=MOUNT_CONFIRM_MS &&
                           age<=MOUNT_MS-MOUNT_CONFIRM_MS;
                int sample=0;
                if (first_mount && !mounted && !(events & (1u<<POWER_DOWN_CANCEL)) &&
                    (late_a || (stable_a && interval<=5u*MOUNT_POLL_MS && drive_ready('A'))))
                    sample=p1_status_candidate();
                /* A busy sample restarts only the quiet period. A lost
                 * binding disarms the attempt. Only a verified hold extends the fallback. */
                if (stable_a!=P1_QUIET_SAMPLE) quiet_after=now+MOUNT_CONFIRM_FAST_MS;
                stable_a=sample;
                int status_open=sample==P1_QUIET_SAMPLE && now>=quiet_after;
#else
                enum { status_open=0 };
#endif
                /* A miss does not itself move the deadline. A real mount
                 * retains its own attempt, with A still checked first. */
                if (first_mount && ((events & (1u<<FX_BOOT_CARD_MOUNT)) || status_open) &&
                    now-card->began<=MOUNT_MS-MOUNT_CONFIRM_FAST_MS) {
#ifdef FX_BOOT_STABLE_A
                    stable_a=0;
                    /* Keep a private request pointer. Use the shared byte copy
                     * instead of two inlined, strict-alignment string loads. */
                    char path[sizeof(FX_BOOT_PAYLOAD_PATH)];
                    memcpy(path,FX_BOOT_PAYLOAD_PATH,sizeof(path));
#else
                    char path[]=FX_BOOT_PAYLOAD_PATH;
#endif
                    card->drive=path[0]='A';
#ifdef FX_BOOT_TIMING
                    /* Keep T13's four-bit field, including the status route. */
                    uint32_t mode=TIMING_EARLY_TRIED | (status_open ? TIMING_STATUS_CONFIRM : 0u);
                    atomic_store(CTRL_W(a,TIMING_MODE),mode);
                    timing_stamp(a,TIMING_OPEN);
#endif
                    *early_fd=p1_open(card,path,status_open ? P1_OPEN_STABLE_A : P1_OPEN_MOUNT);
                    if (*early_fd>=0) {
#ifdef FX_BOOT_TIMING
                        atomic_store(CTRL_W(a,TIMING_MODE),mode|TIMING_EARLY_OK);
#endif
                        atomic_store(CTRL_W(a,20u),FX_BOOT_STAGE_LOADER_READ);
                        return FX_OK;
                    }
                    if (atomic_load(GATE_R)&FX_BOOT_GATE_ABORT) return FX_INTERRUPTED;
                }
#endif
            } else {
#ifdef FX_BOOT_STABLE_A
                saw_empty=1;
#endif
                slow_deadline=UINT64_MAX;
            }
        } else {
            slow_deadline=UINT64_MAX;
#ifdef FX_BOOT_STABLE_A
            stable_a=0;
#endif
        }
#ifdef FX_BOOT_P1
        /* APP_READY may start the worker long before the first mount. */
        if (!(events & (1u<<FX_BOOT_APP_READY)) || (events & (1u<<FX_BOOT_CARD_MOUNT)))
            first_mount=0;
#endif
        /* No payload has been touched. A subsequent mount can start afresh. */
        if (now-card->began>=MOUNT_MS) return FX_EMPTY;
        uint32_t poll_ms=MOUNT_POLL_MS;
#ifdef FX_BOOT_P1
        if ((events & (1u<<P1_A_PENDING)) && now-card->began<MOUNT_CONFIRM_MS) poll_ms=2u;
#endif
        if (fx_card_boot_wait_ms(0,poll_ms)) return FX_IO;
    }
    return FX_OK; /* open_boot rechecks cancellation and mount before each open. */
}

/* Poll A then B with stepped backoff (50/50/100/100/250 ms...) until MOUNT_MS
 * elapses from worker start. A real mount authorizes A/B filesystem probes even
 * if drive status lags; APP_READY alone still requires a ready volume. */
static int32_t open_boot(FxCardBootDrive *card, int32_t open_rc[2], uint32_t *rounds_out) {
#ifdef FX_BOOT_STABLE_A
    char path[sizeof(FX_BOOT_PAYLOAD_PATH)];
    memcpy(path,FX_BOOT_PAYLOAD_PATH,sizeof(path));
#else
    char path[]=FX_BOOT_PAYLOAD_PATH;
#endif
    uint32_t round=0u;
    for (;;) {
        atomic_store(CTRL_W(card->alias,56u),0u);
        ++round;
        if (rounds_out) *rounds_out=round;
        uint32_t events=atomic_load(CTRL_W(card->alias,52u));
#ifdef FX_BOOT_P1
        if (events & (1u<<P1_A_PENDING)) return -1;
#endif
        int mounted=(events & (1u<<FX_BOOT_CARD_MOUNT))!=0;
        for (char drive='A';drive<='B';++drive) {
            if (worker_mount_state(card)!=FX_CARD_MOUNT_READY || !powered()) return -1;
            if (!mounted && !drive_ready(drive)) continue;
            path[0]=card->drive=drive;
#ifdef FX_BOOT_P1
#ifdef FX_BOOT_TIMING
            atomic_fetch_or(CTRL_W(card->alias,TIMING_MODE),
                            mounted ? TIMING_MOUNT_CONFIRM : TIMING_STATUS_CONFIRM);
            timing_stamp(card->alias,TIMING_OPEN);
#endif
            int32_t fd=p1_open(card,path,P1_OPEN_NORMAL);
            if (fd<0 && (atomic_load(GATE_R)&FX_BOOT_GATE_ABORT)) return -1;
#else
            int32_t fd=fx_card_boot_open(card,path,FX_TEXT_READ);
#endif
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
        atomic_store(CTRL_W(alias,56u),0u);
        return;
    }
    atomic_store_explicit(CTRL_W(alias,64u),1u,memory_order_release);
    if (phase==READY || phase==SKIPPED) return;
    /* Preserve COMMITTING/COMMITTED. Port owns rollback and observes ABORT
     * before and after unmap. Closing the worker window prevents new claims. */
    atomic_fetch_or_explicit(CTRL_W(alias,4u),FX_BOOT_GATE_ABORT|FX_BOOT_GATE_START_CLOSED,memory_order_release);
}
#endif
