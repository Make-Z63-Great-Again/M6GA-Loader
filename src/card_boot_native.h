#ifndef FENESTRA_CARD_BOOT_NATIVE_H
#define FENESTRA_CARD_BOOT_NATIVE_H

#include "fenestra_card_payload.h"

#ifndef FX_BOOT_CONTROL_ADDRESS
#define FX_BOOT_CONTROL_ADDRESS 0x401ff000
#endif
#define FX_BOOT_DRIVE_ADDRESS        (FX_BOOT_CONTROL_ADDRESS + 16u)
#define FX_BOOT_STAGE_ADDRESS        (FX_BOOT_CONTROL_ADDRESS + 20u)
#define FX_BOOT_RESULT_ADDRESS       (FX_BOOT_CONTROL_ADDRESS + 24u)
#define FX_BOOT_LOADER_ABI_ADDRESS   (FX_BOOT_CONTROL_ADDRESS + 28u)
#define FX_BOOT_LOADER_FLAGS_ADDRESS (FX_BOOT_CONTROL_ADDRESS + 32u)
#define FX_BOOT_PROGRESS_ADDRESS     (FX_BOOT_CONTROL_ADDRESS + 36u)
#define FX_BOOT_ALIAS_SLOT_ADDRESS   (FX_BOOT_CONTROL_ADDRESS + 40u)
/* CardMountComplete or confirmed native drive status on the worker. */
#define FX_BOOT_MOUNT_LATCH_ADDRESS  (FX_BOOT_CONTROL_ADDRESS + 48u)
#define FX_BOOT_OPEN_TRACE_ADDRESS   (FX_BOOT_CONTROL_ADDRESS + 60u)
#define FX_BOOT_POWER_DIAG_ADDRESS   (FX_BOOT_CONTROL_ADDRESS + 68u)
enum { FX_BOOT_MOUNT_PENDING = 0u, FX_BOOT_MOUNT_READY = 1u, FX_BOOT_MOUNT_FAILED = 2u };
#ifdef FX_BOOT_P1
/* Slot A may report ready before CardMountComplete. Only its own completion clears this bit. */
enum { P1_A_PENDING=23u };
enum { P1_HELD, P1_FREE, P1_UNKNOWN };
enum { P1_OPEN_NORMAL, P1_OPEN_MOUNT, P1_OPEN_STABLE_A };
enum { P1_INVALID, P1_BUSY_SAMPLE, P1_QUIET_SAMPLE };
#endif
#define FX_BOOT_LOADER_ABI           3u
#define FX_BOOT_DRIVE_MAGIC          UINT32_C(0x46584400)
#ifndef FX_BOOT_ALIAS_ADDRESS
#define FX_BOOT_ALIAS_ADDRESS   0x70000000
#endif
#define FX_BOOT_PAGE            4096u
#ifndef FX_BOOT_DRIVE
#define FX_BOOT_DRIVE           'A'
#endif

typedef struct {
    char drive;
    uintptr_t alias;
#ifdef FX_Z63_ASYNC_BOOT
    uint64_t began, last;
#endif
} FxCardBootDrive;

static inline char fx_boot_drive_unpack(uint32_t v) {
    if ((v & UINT32_C(0xffffff00)) != FX_BOOT_DRIVE_MAGIC) return 0;
#ifdef FX_BOOT_Z63
    if ((char)(v & 0xffu) == 'B') return 'B';
#endif
    return ((char)(v & 0xffu) == FX_BOOT_DRIVE) ? (char)FX_BOOT_DRIVE : 0;
}

FxCardMountState fx_card_boot_mount_state(void *);
uint64_t fx_card_boot_clock_ms(void *);
FxResult fx_card_boot_wait_ms(void *,uint32_t);
void *fx_card_boot_allocate(void *,uint32_t);
void fx_card_boot_release(void *,void *);
int32_t fx_card_boot_open(void *,const char *,uint32_t);
uint32_t fx_card_boot_read_native(void *,int32_t,void *,uint32_t,uint32_t *);

/* Only for validated PIE in owned RAM. read_boot aligns the file to 512 bytes.
 * Header, file and memory lengths are multiples of four, not necessarily eight. */
static inline void fx_card_boot_init_pie(void *base, const void *payload,
                                         uint32_t file_data, uint32_t total_mem) {
    typedef uint32_t Word __attribute__((__may_alias__));
    Word *dst = (Word *)base;
    const Word *src = (const Word *)payload;
    uint32_t i = 0;
#ifdef FX_BOOT_P1
    /* Keep four-byte alignment for the 52-byte PIE header. */
    for (; i + 8u <= file_data / 4u; i += 8u) {
        Word a=src[i], b=src[i+1], c=src[i+2], d=src[i+3];
        dst[i]=a; dst[i+1]=b; dst[i+2]=c; dst[i+3]=d;
        a=src[i+4]; b=src[i+5]; c=src[i+6]; d=src[i+7];
        dst[i+4]=a; dst[i+5]=b; dst[i+6]=c; dst[i+7]=d;
    }
#endif
    for (; i < file_data / 4u; ++i) dst[i] = src[i];
#ifdef FX_BOOT_P1
    for (; i + 8u <= total_mem / 4u; i += 8u) {
        dst[i] = dst[i+1] = dst[i+2] = dst[i+3] = 0;
        dst[i+4] = dst[i+5] = dst[i+6] = dst[i+7] = 0;
    }
#endif
    for (; i < total_mem / 4u; ++i) dst[i] = 0;
}

#if defined(FX_Z63_DIAG) || defined(FX_Z63_ASYNC_BOOT)
#include "platform/z63_c201/z63_boot_read.h"
/* Caller guarantees [p, p + ((bytes + 63u) & ~63u)) is valid and 64 B aligned. */
void fx_card_boot_sync_rx(uint8_t *p,uint32_t bytes);

/* After a short read, bounce only the prefix up to the next aligned block. */
static inline uint32_t fx_card_boot_read_chunk(Z63NativeCardRead read, int32_t fd,
        uint8_t *dst, uint32_t bytes, uint32_t *done) {
    uint32_t gap=(uint32_t)(-(uintptr_t)dst & 511u);
    if (gap) return fx_card_boot_read_native(0,fd,dst,bytes<gap ? bytes : gap,done);
    fx_card_boot_sync_rx(dst,bytes);
    uint32_t rc=read(fd,dst,bytes,done);
    fx_card_boot_sync_rx(dst,bytes);
    return rc;
}
#endif
uint32_t fx_card_boot_close(void *,int32_t);

/* Returns nonzero iff FX_BOOT_CONTROL_ADDRESS is currently mapped to DDR
 * (safe AT probe that never traps during concurrent BBM windows). */
int fx_card_boot_control_ready(void);
#ifdef FX_Z63_ASYNC_BOOT
int fx_card_boot_alias_matches(uintptr_t alias);
#endif
/* Select an unmapped 2 MiB-aligned alias VA window (default FX_BOOT_ALIAS_ADDRESS
 * first, falling back to probed unmapped windows if occupied on future targets). */
uintptr_t fx_card_boot_select_alias(void);
/* Return the active control-page writable alias VA recorded at CONTROL + 40
 * (falls back to FX_BOOT_ALIAS_ADDRESS before initialization). */
uintptr_t fx_card_boot_active_alias(void);

/* Only borrow writable aliases for application DDR. */
FxResult fx_card_boot_ensure_page(uintptr_t address);
/* Z63 C2.01 read-only code caves: use a verified writable alias to the same DDR page. */
int fx_card_boot_code_writable(uintptr_t address,uint32_t bytes);
FxResult fx_card_boot_code_write(uintptr_t address,const void *bytes,uint32_t len);
uint64_t fx_card_boot_translation(uintptr_t address,uint32_t write);
/* Protect a PIE DDR image across all active MMU roots: [base, base+rx_bytes) RX
 * and [base+rx_bytes, base+rx_bytes+rw_bytes) RW+XN, with full cache/TLB sync. */
FxResult fx_card_boot_protect_rx(uintptr_t base,uint32_t rx_bytes,uint32_t rw_bytes);
FxResult fx_card_boot_map_alias(uintptr_t address,uintptr_t alias);
FxResult fx_card_boot_map_alias_raw(uintptr_t address,uintptr_t alias);
FxResult fx_card_boot_ensure_alias(uintptr_t address,uintptr_t alias);
FxResult fx_card_boot_unmap_alias(uintptr_t alias);
FxResult fx_card_boot_unmap_alias_raw(uintptr_t alias);
void fx_card_boot_invalidate_tlb(void);
void fx_card_boot_clean(uintptr_t alias,uint32_t bytes);
void fx_card_boot_sync_instructions(void);

/* Shared boot-control layout in FX_BOOT_CONTROL_ADDRESS (loader_abi = 3):
 *   +0  : _Atomic uint32_t phase        (0, STARTED=1, SKIPPED=2, HANDED_OFF=3, READY=4)
 *   +4  : _Atomic uint32_t gate         (FX_BOOT_GATE_* bitmask)
 *   +8  : _Atomic uintptr_t port_state  (early zero-.bss State* slot for Port)
 *   +16 : _Atomic uint32_t boot_drive   (fixed slot 0 compat field: FX_BOOT_DRIVE_MAGIC | drive)
 *   +20 : _Atomic uint32_t core_stage   (FX_BOOT_STAGE_*: distinguishes entry return vs Port install)
 *   +24 : _Atomic uint32_t core_result  (FxResult recorded at core_stage; 0 = FX_OK)
 *   +28 : _Atomic uint32_t loader_abi   (FX_BOOT_LOADER_ABI = 3u; 0 on pre-negotiation loaders)
 *   +32 : _Atomic uint32_t loader_flags (FX_CARD_BOOT_FLAG_* capability mask)
 *   +36 : _Atomic uint32_t progress_seq (monotonically bumped on forward I/O & boot steps, SL-10)
 *   +40 : _Atomic uint64_t alias_va     (active dynamically-selected control alias VA, SL-26)
 *   +48 : mount latch, +52 : accepted startup event mask
 *   +56 : new mount during BOOT open attempts (Loader private)
 *   +60 : BOOT open trace (Loader private)
 *   +64 : seen_shutdown, set when a non-idle Loader observes SHUTDOWN
 *   +68 : last Sysc power snapshot (Loader private):
 *         [7:0]=state(+0), [15:8]=powerdown_done(+13), [23:16]=shutdown_req(+24),
 *         [24]=AT_fault, [25]=powered_ok, [26]=cancel_done(+20) */
enum {
    FX_BOOT_GATE_AFTER = 1u,
    FX_BOOT_GATE_ATTACHED = 2u,
    FX_BOOT_GATE_ABORT = 4u,
    FX_BOOT_GATE_READY = 8u,
    FX_BOOT_GATE_COMMITTING = 16u,
    FX_BOOT_GATE_COMMITTED = 32u,
    FX_BOOT_GATE_ROLLBACK_FAILED = 64u,
    FX_BOOT_GATE_COMMIT_UNCERTAIN = 128u,
    FX_BOOT_GATE_BARRIER_EXPIRED = 256u,
    FX_BOOT_GATE_START_OPEN = 512u,
    FX_BOOT_GATE_START_CLOSED = 1024u,
    FX_BOOT_GATE_WORKERS_CLAIMED = 2048u,
    FX_BOOT_GATE_WORKERS_CONFIRMED = 4096u,
    FX_BOOT_GATE_APP_READY = 8192u
};

static inline int fx_boot_start_window_open(uint32_t gate) {
    const uint32_t ready = FX_BOOT_GATE_START_OPEN | FX_BOOT_GATE_COMMITTED | FX_BOOT_GATE_ATTACHED;
    return (gate & ready) == ready && !(gate & (FX_BOOT_GATE_START_CLOSED | FX_BOOT_GATE_ABORT));
}

static inline int fx_boot_workers_can_run(uint32_t gate) {
    return (gate & FX_BOOT_GATE_WORKERS_CLAIMED) && !(gate & FX_BOOT_GATE_ABORT) &&
        ((gate & FX_BOOT_GATE_WORKERS_CONFIRMED) || fx_boot_start_window_open(gate));
}

enum {
    FX_BOOT_STAGE_NONE = 0u,
    FX_BOOT_STAGE_LOADER_READ = 1u,
    FX_BOOT_STAGE_CORE_ENTERED = 2u,
    FX_BOOT_STAGE_PORT_READ = 3u,
    FX_BOOT_STAGE_PORT_VALIDATE = 4u,
    FX_BOOT_STAGE_PORT_COPY = 5u,
    FX_BOOT_STAGE_PORT_INSTALL = 6u,
    FX_BOOT_STAGE_PORT_ATTACH = 7u,
    FX_BOOT_STAGE_COMPLETE = 8u,
    FX_BOOT_STAGE_ATTACH_DEFERRED = 9u
};
#endif
