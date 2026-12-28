#ifndef Z63_LOADER_BOOT_TIMING_H
#define Z63_LOADER_BOOT_TIMING_H

/* T13 control-page record. Timestamp fields use raw CNTPCT ticks. */
enum {
    TIMING_WORKER=400u, TIMING_APP=408u, TIMING_MOUNT=416u,
    TIMING_OPEN=424u, TIMING_OPENED=432u, TIMING_CLOSED=440u,
    TIMING_HANDOFF=448u, TIMING_MODE=456u, TIMING_BATCHES=460u,
    TIMING_HITS=464u, TIMING_MAGIC=468u,
    TIMING_EARLY_TRIED=1u, TIMING_EARLY_OK=2u,
    TIMING_MOUNT_CONFIRM=4u, TIMING_STATUS_CONFIRM=8u
};
static _Atomic uint64_t *timing_field(uintptr_t alias, unsigned off) {
    return (_Atomic uint64_t *)(alias+off);
}
static __attribute__((noinline,section(".text.p1_reader")))
void timing_stamp(uintptr_t alias, unsigned off) {
    uint64_t ticks;
    __asm__ volatile("isb; mrs %0,cntpct_el0":"=r"(ticks));
    atomic_store_explicit(timing_field(alias,off),ticks,memory_order_relaxed);
}

#endif
