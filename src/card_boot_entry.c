#include "card_boot_profile.h"
#include "card_boot_native.h"
#include "fenestra_memory.h"
#include "fenestra_version.h"
#include <stdatomic.h>

_Static_assert(FX_BOOT_LOADER_ABI == FX_LOADER_ABI_VER, "loader ABI constant sync");
_Static_assert(FX_CARD_PAYLOAD_ABI == FX_BOOT_PAYLOAD_ABI_VER, "payload ABI constant sync");

#if defined(FX_QEMU_READER_PAGE) || defined(FX_BOOT_P1)
_Static_assert(FX_CARD_PAYLOAD_ADDRESS + FX_CARD_PAYLOAD_CAPACITY + 3u * FX_BOOT_PAGE ==
               FX_BOOT_CONTROL_ADDRESS, "reader page overlaps the payload arena");
#endif

#define NATIVE(address, type) ((type)(uintptr_t)(address))
#define CTRL_W(alias, off) ((_Atomic uint32_t *)((alias) + (off)))
#define PHASE_R ((const _Atomic uint32_t *)(uintptr_t)FX_BOOT_CONTROL_ADDRESS)
#define GATE_R ((const _Atomic uint32_t *)(uintptr_t)(FX_BOOT_CONTROL_ADDRESS + 4u))
#define PROGRESS_R ((const _Atomic uint32_t *)(uintptr_t)FX_BOOT_PROGRESS_ADDRESS)
#define LOADER_FLAGS (\
                      FX_CARD_BOOT_FLAG_FNB3_EXT_HDR | FX_CARD_BOOT_FLAG_CONTROL_VER | \
                      FX_CARD_BOOT_FLAG_PIE_DDR | FX_CARD_BOOT_FLAG_MULTI_ROOT | \
                      FX_CARD_BOOT_FLAG_PROGRESS_LEASE | FX_CARD_BOOT_FLAG_LOADER_VERSION)
#ifndef FX_BOOT_LOADER_VERSION
#define FX_BOOT_LOADER_VERSION FX_LOADER_VERSION_PACK(0u, 1u, 8u, 0u)
#endif
#ifndef FX_BOOT_DDR_MIN
#define FX_BOOT_DDR_MIN UINT64_C(0xa00000000)
#endif
#ifndef FX_BOOT_DDR_MAX
#define FX_BOOT_DDR_MAX UINT64_C(0xa40000000)
#endif
#ifndef FX_BOOT_PAYLOAD_PATH
#define FX_BOOT_PAYLOAD_PATH FX_CARD_PAYLOAD_PATH
#endif
#ifdef FX_Z63_ASYNC_BOOT
#define FX_BOOT_STACK_BYTES (128u * 1024u)
#define FX_BOOT_TASK_PRIORITY 30u
#endif
#ifndef FX_BOOT_STACK_BYTES
#define FX_BOOT_STACK_BYTES 32768u
#endif
#ifndef FX_BOOT_TASK_PRIORITY
#define FX_BOOT_TASK_PRIORITY 20u
#endif
#ifndef FX_BOOT_TASK_PROCESSOR
#ifdef FX_BOOT_P1
/* C2.01 uses one-based IDs. Keep Port validation off CPU0 during early mount. */
#define FX_BOOT_TASK_PROCESSOR 2u
#else
#define FX_BOOT_TASK_PROCESSOR 1u
#endif
#endif
#ifndef FX_BOOT_MISSING_ERROR
#define FX_BOOT_MISSING_ERROR UINT32_C(0x80000010)
#endif
#ifndef FX_BOOT_EVENT_OFFSET
#define FX_BOOT_EVENT_OFFSET 32u
#endif

/* Card loader with an asynchronous C2.01 worker (loader_abi = 3, zero Nikon LOADER edits):
 * - Supports both PIE DDR Core (FNB3 + FPI1, up to 16 MiB) and legacy flat payloads.
 * - Multi-root MMU synchronization (SL-09) + dynamic alias VA probe (SL-26) +
 *   progress-lease stall timeouts (SL-10).
 * - Phase CAS admits a single loader worker across app and mount events. */
enum {
    STARTED = 1u,
    SKIPPED = 2u,
    HANDED_OFF = 3u,
    READY = 4u,
    STACK_BYTES = FX_BOOT_STACK_BYTES,
    MOUNT_MS = 10000u,
#ifdef FX_Z63_ASYNC_BOOT
    MOUNT_CONFIRM_MS = 500u,
    MOUNT_CONFIRM_FAST_MS = 150u,
    MOUNT_POLL_MS = 10u,
#else
    MOUNT_CONFIRM_MS = 100u,
#endif
    LOAD_MS = 5000u,
    BARRIER_IDLE_MS = MOUNT_MS + LOAD_MS,
    BARRIER_HARD_MS = 30000u,
    BARRIER_POLL_MS = 5u,
    BARRIER_IDLE_ITERS = (BARRIER_IDLE_MS / BARRIER_POLL_MS) + 1u,
    BARRIER_HARD_ITERS = (BARRIER_HARD_MS / BARRIER_POLL_MS) + 1u,
    COMMIT_WAIT_MAX_ITERS = 400u
};
typedef struct {
    uint32_t attributes, reserved;
    uintptr_t context, entry;
    uint32_t priority, reserved2;
    uint64_t stack_bytes;
    uintptr_t stack;
    uint32_t processor, affinity;
} BootTask;
_Static_assert(sizeof(BootTask) == 56, "original task ABI");

extern uint64_t fx_card_boot_original(void *message, uint32_t synchronous);

static void bump_progress(void *ctx) {
    FxCardBootDrive *d = ctx;
    uintptr_t alias = d ? d->alias : fx_card_boot_active_alias();
#ifdef FX_Z63_ASYNC_BOOT
    if (d) d->last = fx_card_boot_clock_ms(0);
#endif
    if (alias) atomic_fetch_add_explicit(CTRL_W(alias, 36u), 1u, memory_order_release);
}

static FxResult copy_at(uint32_t offset, const void *data, uint32_t bytes) {
    if (!data || !bytes || (offset & (FX_BOOT_PAGE - 1u)) ||
        offset >= FX_CARD_PAYLOAD_CAPACITY || bytes > FX_CARD_PAYLOAD_CAPACITY - offset)
        return FX_BOUNDS;
    const uintptr_t destination = FX_CARD_PAYLOAD_ADDRESS + offset;
    const uintptr_t alias = fx_card_boot_active_alias() + FX_BOOT_PAGE;
    for (uint32_t off = 0; off < bytes; off += FX_BOOT_PAGE) {
        FxResult rc = fx_card_boot_ensure_page(destination + off);
        if (rc != FX_OK) return rc;
        rc = fx_card_boot_map_alias(destination + off, alias);
        if (rc != FX_OK) return rc;
        uint32_t n = bytes - off;
        if (n > FX_BOOT_PAGE) n = FX_BOOT_PAGE;
        memcpy((void *)alias, (const uint8_t *)data + off, n);
        fx_card_boot_clean(alias, n);
        rc = fx_card_boot_unmap_alias(alias);
        if (rc != FX_OK) return rc;
    }
    fx_card_boot_sync_instructions();
    return memcmp((const void *)destination, data, bytes) ? FX_INTEGRITY : FX_OK;
}

#if defined(FX_Z63_DIAG)
/* Diagnostic fields are worker-owned, except the dispatcher's event mask. */
typedef struct {
    FxCardBootDrive card;
    uint32_t magic, phase, gate, stage_id, result, drive, events, fallback, rounds;
    int32_t open_rc[2];
    uint32_t elapsed, length, loaded, read_rc, step;
    uint32_t header[7], computed, reloc_error[2];
} BootDiag;
_Static_assert(sizeof(BootDiag)-offsetof(BootDiag,magic)==104u,"FBL3 wire bytes");
#elif defined(FX_Z63_ASYNC_BOOT)
typedef struct {
    FxCardBootDrive card;
} BootDiag;
#endif

typedef struct {
#ifdef FX_Z63_DIAG
    BootDiag *log;
#endif
    FxCardPayloadHeader header;
    FxCardPieHeader pie;
    uint8_t extra[FX_CARD_PAYLOAD_HEADER_MAX - FX_CARD_PAYLOAD_HEADER_BYTES];
    uint32_t extra_bytes;
    uintptr_t image_base;
    uint32_t image_rx_bytes, image_mem_bytes;
} StageContext;

static FxResult stage(void *context, const void *data, uint32_t bytes) {
    if (atomic_load_explicit(PHASE_R, memory_order_acquire) != STARTED ||
        (atomic_load(GATE_R)&FX_BOOT_GATE_ABORT)) return FX_INTERRUPTED;
    bump_progress(0);
    StageContext *ctx = context;
#ifdef FX_BOOT_TRACE_STAGE
    {   /* Diagnostic: record read length + first 8 header words at alias+64. */
        const uintptr_t a = fx_card_boot_active_alias();
        volatile uint32_t *t = (volatile uint32_t *)(uintptr_t)(a + 64u);
        if (a) {
            t[0] = bytes;
            for (uint32_t i = 0u; i < 8u; ++i) t[1u + i] = ((const uint32_t *)data)[i];
        }
    }
#endif
#ifdef FX_Z63_DIAG
    BootDiag *log=ctx->log;
    log->step=4;
    memcpy(log->header,data,28u);
    FxResult result=fx_diag_parse(data,bytes,FX_CARD_READ_MAX,&ctx->header,&log->computed);
#else
    FxResult result = fx_card_payload_parse(data, bytes, FX_CARD_READ_MAX, &ctx->header);
#endif
#ifdef FX_BOOT_TRACE_STAGE
    if (result != FX_OK) {
        const uintptr_t a = fx_card_boot_active_alias();
        if (a) ((volatile uint32_t *)(uintptr_t)(a + 64u))[9] = (uint32_t)result;
    }
#endif
    if (result != FX_OK) return result;
    ctx->extra_bytes = ctx->header.header_bytes - FX_CARD_PAYLOAD_HEADER_BYTES;
    if (ctx->extra_bytes)
        memcpy(ctx->extra, (const uint8_t *)data + FX_CARD_PAYLOAD_HEADER_BYTES, ctx->extra_bytes);

    const uint8_t *payload = (const uint8_t *)data + ctx->header.header_bytes;
    if ((ctx->header.flags & FX_CARD_PAYLOAD_FLAG_PIE) != 0u) {
        memcpy(&ctx->pie, (const uint8_t *)data + FX_CARD_PAYLOAD_HEADER_BYTES, sizeof(ctx->pie));
        uint32_t total_mem = (ctx->pie.rx_bytes + ctx->pie.rw_mem_bytes + FX_BOOT_PAGE - 1u) & ~(FX_BOOT_PAGE - 1u);
        uint32_t file_data = ctx->pie.rx_bytes + ctx->pie.rw_file_bytes;
#ifdef FX_Z63_DIAG
        log->step=5;
#endif
        void *raw = fx_card_boot_allocate(0, total_mem + FX_BOOT_PAGE - 1u);
        if (!raw) return FX_BUDGET;
        uintptr_t base = ((uintptr_t)raw + (FX_BOOT_PAGE - 1u)) & ~(uintptr_t)(FX_BOOT_PAGE - 1u);
#ifdef FX_Z63_ASYNC_BOOT
        fx_card_boot_init_pie((void *)base, payload, file_data, total_mem);
#else
        memcpy((void *)base, payload, file_data);
        if (total_mem > file_data)
            memset((void *)(base + file_data), 0, total_mem - file_data);
#endif
#ifdef FX_Z63_DIAG
        log->step=6;
        result=fx_diag_relocate((uint8_t *)base,file_data,base,payload+ctx->pie.reloc_offset,
                                ctx->pie.reloc_count,log->reloc_error);
#else
        result = fx_card_pie_relocate((uint8_t *)base, file_data, (uint64_t)base,
                                      payload + ctx->pie.reloc_offset, ctx->pie.reloc_count);
#endif
        if (result != FX_OK) {
            fx_card_boot_release(0, raw);
            return result;
        }
        /* Do not release raw if protect_rx fails halfway: pages in [base..base+rx_bytes)
         * may already be RO, and RTOS free() writes free-list links into the payload. */
#ifdef FX_Z63_DIAG
        log->step=7;
#endif
        result = fx_card_boot_protect_rx(base, ctx->pie.rx_bytes, total_mem - ctx->pie.rx_bytes);
        if (result != FX_OK) return result;
        ctx->image_base = base;
        ctx->image_rx_bytes = ctx->pie.rx_bytes;
        ctx->image_mem_bytes = total_mem;
        bump_progress(0);
        return FX_OK;
    }

    if (ctx->header.image_bytes > FX_CARD_PAYLOAD_CAPACITY) return FX_BOUNDS;
    result = copy_at(0u, payload, ctx->header.image_bytes);
    if (result == FX_OK) {
        ctx->image_base = (uintptr_t)FX_CARD_PAYLOAD_ADDRESS;
        ctx->image_rx_bytes = ctx->header.image_bytes;
        ctx->image_mem_bytes = ctx->header.image_bytes;
        bump_progress(0);
    }
    return result;
}

#ifndef FX_Z63_ASYNC_BOOT
/* Linearize abort against fx_card_port_install()'s FX_BOOT_GATE_COMMITTING section. */
static void request_abort(uintptr_t alias, int force_after_commit) {
    _Atomic uint32_t *gate_w = CTRL_W(alias, 4u);
    for (uint32_t i = 0u; i < COMMIT_WAIT_MAX_ITERS; ++i) {
        uint32_t g = atomic_load_explicit(GATE_R, memory_order_acquire);
        if (g & FX_BOOT_GATE_ABORT) return;
        if (g & FX_BOOT_GATE_COMMITTED) {
            if (force_after_commit)
                atomic_fetch_or_explicit(gate_w, FX_BOOT_GATE_ABORT, memory_order_release);
            return;
        }
        if (g & FX_BOOT_GATE_COMMITTING) {
            if (fx_card_boot_wait_ms(0, BARRIER_POLL_MS) != FX_OK) break;
            continue;
        }
        if (atomic_compare_exchange_strong_explicit(
                gate_w, &g, g | FX_BOOT_GATE_ABORT,
                memory_order_acq_rel, memory_order_acquire))
            return;
    }
    uint32_t g = atomic_load_explicit(GATE_R, memory_order_acquire);
    if (g & FX_BOOT_GATE_COMMITTED) {
        if (force_after_commit)
            atomic_fetch_or_explicit(gate_w, FX_BOOT_GATE_ABORT, memory_order_release);
        return;
    }
    uint32_t bits = FX_BOOT_GATE_ABORT |
                    ((g & FX_BOOT_GATE_COMMITTING) ? FX_BOOT_GATE_COMMIT_UNCERTAIN : 0u);
    atomic_fetch_or_explicit(gate_w, bits, memory_order_release);
}

#else
/* Never pre-arm on an unpowered APP_READY (including charging wake).
 * Optionally record the raw Sysc power-state snapshot at alias+68. */
static uint32_t power_word(uintptr_t alias) {
    const uintptr_t state=UINT64_C(0xa035cef28);
    uint32_t word=1u<<24;
    if (!(fx_card_boot_translation(state,0u)&1u)) {
        uint32_t s=*(volatile const uint32_t *)state;
        uint32_t d=*(volatile const uint8_t *)(state+13u);
        uint32_t r=*(volatile const uint32_t *)(state+24u);
        uint32_t c=*(volatile const uint8_t *)(state+20u);
        uint32_t ok=(s==1u && !r && !d) ? 1u : 0u;
        word=(s&0xffu)|(d<<8)|((r&0xffu)<<16)|(ok<<25)|((c?1u:0u)<<26);
    }
    if (alias) atomic_store_explicit(CTRL_W(alias,68u),word,memory_order_release);
    return word;
}

#define powered() ((power_word(0u)&(1u<<25))!=0u)

/* Native drive status: a name lookup and one state byte, no service call.
 * Never open a file merely because the UI appeared. */
static int drive_ready(char letter) {
    const char spec[3]={letter,':',0};
    uint32_t index=NATIVE(FX_BOOT_DRIVE_INDEX,uint32_t (*)(const char *))(spec);
    return index<=7u && !NATIVE(FX_BOOT_DRIVE_STATUS,uint32_t (*)(uint32_t))(index);
}

/* Setup and font roots are stock UI readiness signals. Do not require
 * My Menu or a runtime-specific extension before we even open BOOT. */
static __attribute__((noinline)) int stock_ui_present(void) {
    const uintptr_t page=UINT64_C(0xa02912e10), roots=UINT64_C(0xa0305f980);
    if ((fx_card_boot_translation(page,0u) | fx_card_boot_translation(roots,0u)) & 1u)
        return 0;
    if ((*(volatile const uint32_t *)page >> 16) != 690u ||
        *(volatile const uintptr_t *)(page+0x50u) != UINT64_C(0xa028d5590))
        return 0;
    for (unsigned i=0;i<2u;++i) {
        uintptr_t ptr=*(volatile const uintptr_t *)(roots+16u*i);
        if (!ptr || ptr==UINTPTR_MAX || (fx_card_boot_translation(ptr,0u)&1u))
            return 0;
    }
    return 1;
}
#endif

#ifdef FX_BOOT_TIMING
#include "platform/z63_c201/boot_timing.h"
static __attribute__((noinline,section(".text.p1_reader")))
void timing_stamp(uintptr_t alias, unsigned off) {
    uint64_t ticks;
    __asm__ volatile("isb; mrs %0,cntpct_el0":"=r"(ticks));
    atomic_store_explicit(timing_field(alias,off),ticks,memory_order_relaxed);
}
#endif

#ifdef FX_BOOT_Z63
#ifdef FX_Z63_ASYNC_BOOT
#ifdef FX_BOOT_P1
#include "platform/z63_c201/boot_prefetch.h"
#endif
#include "platform/z63_c201/boot_lifecycle.h"
#else
/* Drive queries can wait on the mount service. Only the worker may issue
 * them, so the stock dispatcher can still enforce the boot deadline. */
static FxCardMountState worker_mount_state(void *context) {
    if (atomic_load_explicit(GATE_R, memory_order_acquire) & FX_BOOT_GATE_ABORT)
        return FX_CARD_MOUNT_FAILED;
    FxCardMountState state = fx_card_boot_mount_state(context);
    if (atomic_load_explicit(GATE_R, memory_order_acquire) & FX_BOOT_GATE_ABORT)
        return FX_CARD_MOUNT_FAILED;
    if (state != FX_CARD_MOUNT_READY || atomic_load_explicit(PHASE_R, memory_order_acquire) != STARTED ||
        atomic_load_explicit(CTRL_W(fx_card_boot_active_alias(), 20u), memory_order_acquire) != FX_BOOT_STAGE_NONE)
        return state;
    /* Initial exFAT readiness can overlap the stock startup writer. */
    if (fx_card_boot_wait_ms(0, MOUNT_CONFIRM_MS) != FX_OK ||
        (atomic_load_explicit(GATE_R, memory_order_acquire) & FX_BOOT_GATE_ABORT))
        return FX_CARD_MOUNT_FAILED;
    state = fx_card_boot_mount_state(context);
    if (atomic_load_explicit(GATE_R, memory_order_acquire) & FX_BOOT_GATE_ABORT)
        return FX_CARD_MOUNT_FAILED;
    if (state == FX_CARD_MOUNT_READY)
        atomic_store_explicit(CTRL_W(fx_card_boot_active_alias(), 20u), FX_BOOT_STAGE_LOADER_READ,
                              memory_order_release);
    return state;
}
#endif

#endif
#define EVENT_MASK 160u
#ifdef FX_Z63_DIAG
static int save_boot_log(BootDiag *d, char drive) {
    if (atomic_load(GATE_R)&FX_BOOT_GATE_ABORT) return 0;
    char name[]="A:\\FENESTRA\\BOOT.LOG";
    name[0]=drive;
    int32_t fd=NATIVE(FX_BOOT_OPEN,int32_t (*)(const char *,uint32_t,uint32_t))(name,0x301u,0u);
    if (fd<0) return 0;
    d->magic=0x334c4246u;
    d->phase=atomic_load(PHASE_R);
    d->gate=atomic_load(GATE_R);
    d->stage_id=atomic_load(CTRL_W(d->card.alias,20u));
    d->result=atomic_load(CTRL_W(d->card.alias,24u));
    d->drive=(uint32_t)drive;
    d->events=atomic_load(CTRL_W(d->card.alias,EVENT_MASK));
    uint32_t done=0;
    uint32_t rc=NATIVE(FX_BOOT_LOG_WRITE,uint32_t (*)(int32_t,const void *,uint32_t,uint32_t *,void *))(
        fd,&d->magic,104u,&done,0);
    return !fx_card_boot_close(0,fd) && !rc && done==104u;
}
static int32_t open_payload(void *context,const char *path,uint32_t mode) {
    BootDiag *d=context;
    (void)path;
    char name[]=FX_BOOT_PAYLOAD_PATH;
    d->fallback=atomic_load(CTRL_W(d->card.alias,48u))!=FX_BOOT_MOUNT_READY;
    const uint64_t start=fx_card_boot_clock_ms(0);
    for (unsigned n=0;n<52;++n) {
        d->elapsed=(uint32_t)(fx_card_boot_clock_ms(0)-start);
        if (d->elapsed>=55000u) break;
        d->rounds=n+1u;
        for (unsigned i=0;i<2;++i) {
            if (atomic_load(GATE_R)&FX_BOOT_GATE_ABORT) return -1;
            name[0]=d->card.drive=(char)('A'+i);
            int32_t fd=fx_card_boot_open(context,name,mode);
            d->open_rc[i]=fd;
            if (fd>=0) {
                atomic_store(CTRL_W(d->card.alias,48u),FX_BOOT_MOUNT_READY);
                atomic_store(CTRL_W(d->card.alias,20u),FX_BOOT_STAGE_LOADER_READ);
                return fd;
            }
        }
        if (!n && !save_boot_log(d,'A')) (void)save_boot_log(d,'B');
        if (fx_card_boot_wait_ms(0,n<12?500u:n<24?1000u:3000u)!=FX_OK) break;
    }
    return -1;
}
#else
#ifdef FX_BOOT_Z63
#ifndef FX_Z63_ASYNC_BOOT
/* Called only for the initial BOOT.BIN, after the stock mount latch and
 * confirmation. Six A/B passes keep the last try 1.1 s after the mount, as before
 * the shorter settle time, for a BOOT.BIN on a slower second card.
 * Never move to another card after accepting a descriptor. */
static int32_t open_payload(void *context, const char *path, uint32_t mode) {
    FxCardBootDrive *card = context;
    char name[] = FX_BOOT_PAYLOAD_PATH;
    (void)path;
    for (unsigned n = 0; n < 12u; ++n) {
        if (n && !(n & 1u) && fx_card_boot_wait_ms(context, 200u) != FX_OK) break;
        if (worker_mount_state(context) != FX_CARD_MOUNT_READY) break;
        name[0] = card->drive = (char)('A' + (n & 1u));
        int32_t fd = fx_card_boot_open(context, name, mode);
        if (fd >= 0) return fd;
    }
    return -1;
}
#endif
#endif

#endif

#if defined(FX_Z63_DIAG) || defined(FX_Z63_ASYNC_BOOT)
/* Boot-only exact-size reader. The Core keeps its original IO ABI. */
static __attribute__((noinline)) FxResult read_boot(BootDiag *d, StageContext *ctx) {
#ifdef FX_Z63_ASYNC_BOOT
    int32_t fd;
    FxResult readiness=await_card_or_open(&d->card,&fd);
    if (readiness!=FX_OK) return readiness;
#else
    for (unsigned i=0;i<MOUNT_MS/10u;++i) {
        FxCardMountState state=worker_mount_state(d);
        if (state==FX_CARD_MOUNT_READY) break;
        if (state!=FX_CARD_MOUNT_PENDING || fx_card_boot_wait_ms(0,10u)) return FX_IO;
    }
#endif
#ifdef FX_Z63_ASYNC_BOOT
#ifdef FX_Z63_DIAG
    if (fd<0) fd=open_boot(&d->card,d->open_rc,&d->rounds);
    else { d->open_rc[0]=fd; d->rounds=1u; }
#else
    if (fd<0) fd=open_boot(&d->card,0,0);
#endif
    if (fd<0) return FX_EMPTY;
#ifdef FX_BOOT_TIMING
    timing_stamp(d->card.alias, TIMING_OPENED);
#endif
#else
    int32_t fd=open_payload(d,FX_BOOT_PAYLOAD_PATH,FX_TEXT_READ);
    if (fd<0) return FX_IO;
#endif
    uint32_t pos=UINT32_MAX,length=0u,loaded=0u;
    typedef int32_t (*Seek)(int32_t,int32_t,uint32_t,uint32_t *);
    Seek seek=NATIVE(FX_BOOT_SEEK,Seek);
#ifdef FX_Z63_DIAG
    d->step=1;
#endif
    /* This ABI reports the position through the out parameter. */
#ifdef FX_BOOT_P1
    if (worker_mount_state(d)!=FX_CARD_MOUNT_READY) {
        if (!p1_removed()) (void)fx_card_boot_close(0,fd);
        return FX_INTERRUPTED;
    }
#endif
    seek(fd,0,2,&length);
    if (worker_mount_state(d)==FX_CARD_MOUNT_READY)
        seek(fd,0,0,&pos);
    FxResult rc=FX_IO;
    uint8_t *raw=0,*buf=0;
    if (!pos && length>=28 && length<=FX_CARD_READ_MAX) {
#ifdef FX_Z63_DIAG
        d->step=2;
#endif
        raw=fx_card_boot_allocate(0,((length+63u)&~63u)+512u);
        rc=FX_BUDGET;
        if (raw) {
            buf=(uint8_t *)(((uintptr_t)raw+511u)&~(uintptr_t)511u);
#ifdef FX_Z63_DIAG
            d->step=3;
#endif
            while (loaded<length) {
                rc=FX_INTERRUPTED;
                if (worker_mount_state(d)!=FX_CARD_MOUNT_READY) break;
                uint32_t ask=length-loaded,got=0u;
                if (ask>65536u) ask=65536u;
                uint32_t read_rc=fx_card_boot_read_chunk(NATIVE(FX_BOOT_READ,Z63NativeCardRead),
                                                         fd,buf+loaded,ask,&got);
#ifdef FX_Z63_DIAG
                d->read_rc=read_rc;
#endif
                rc=FX_IO;
                if (read_rc || !got || got>ask) break;
                loaded+=got;
                if (worker_mount_state(d)!=FX_CARD_MOUNT_READY) { rc=FX_INTERRUPTED; break; }
                bump_progress(d);
                rc=FX_OK;
            }
        }
    }
#ifdef FX_BOOT_P1
    if (p1_removed()) rc=FX_INTERRUPTED;
    else
#endif
    if (fx_card_boot_close(0,fd)) rc=FX_CLOSE;
#ifdef FX_BOOT_TIMING
    if (rc==FX_OK) timing_stamp(d->card.alias, TIMING_CLOSED);
#endif
    if (rc==FX_OK && worker_mount_state(d)!=FX_CARD_MOUNT_READY) rc=FX_INTERRUPTED;
    if (rc==FX_OK) {
#ifdef FX_Z63_DIAG
        d->step=4u;
#endif
        rc=stage(ctx,buf,loaded);
    }
#ifdef FX_Z63_DIAG
    d->length=length;
    d->loaded=loaded;
#endif
    if (raw) fx_card_boot_release(0,raw);
    return rc;
}
#endif

static void worker(void *unused) {
    (void)unused;
    const uintptr_t alias = fx_card_boot_active_alias();
#if defined(FX_Z63_DIAG)
    BootDiag diag={.card={.drive=FX_BOOT_DRIVE,.alias=alias},.open_rc={-1,-1}};
#define drive_ctx diag.card
#elif defined(FX_Z63_ASYNC_BOOT)
    BootDiag diag={.card={.drive=FX_BOOT_DRIVE,.alias=alias}};
#define drive_ctx diag.card
#else
    FxCardBootDrive drive_ctx = {(char)FX_BOOT_DRIVE, alias};
#endif
    FxCardBootIO io = {
        .context = &drive_ctx,
#ifdef FX_BOOT_Z63
        .mount_state = worker_mount_state,
#else
        .mount_state = fx_card_boot_mount_state,
#endif
        .clock_ms = fx_card_boot_clock_ms,
        .wait_ms = fx_card_boot_wait_ms, .allocate = fx_card_boot_allocate, .release = fx_card_boot_release,
        .progress = bump_progress,
        .files = {.context = &drive_ctx, .open = fx_card_boot_open, .read = fx_card_boot_read_native, .close = fx_card_boot_close},
        .missing_file_error = FX_BOOT_MISSING_ERROR
    };
#ifdef FX_BOOT_Z63
#ifdef FX_Z63_ASYNC_BOOT
retry_mount: ;
#ifdef FX_Z63_DIAG
    diag.rounds=0u;
    diag.step=0u;
    diag.open_rc[0]=diag.open_rc[1]=-1;
    diag.length=diag.loaded=diag.read_rc=0u;
#endif
#else
    io.files.open = open_payload;
#endif
#endif
    StageContext staged;
    memset(&staged, 0, sizeof(staged));
#ifndef FX_BOOT_Z63
    atomic_store_explicit(CTRL_W(alias, 20u), FX_BOOT_STAGE_LOADER_READ, memory_order_release);
#endif
#ifdef FX_Z63_ASYNC_BOOT
    drive_ctx.began=fx_card_boot_clock_ms(0);
#ifdef FX_BOOT_TIMING
    timing_stamp(alias, TIMING_WORKER);
#endif
#endif
    bump_progress(&drive_ctx);
#ifdef FX_Z63_DIAG
    staged.log=&diag;
#endif
#if defined(FX_Z63_DIAG) || defined(FX_Z63_ASYNC_BOOT)
    FxResult result=read_boot(&diag,&staged);
#else
    FxResult result = fx_card_boot_read(&io, FX_BOOT_PAYLOAD_PATH, FX_CARD_PAYLOAD_HEADER_BYTES + 4u,
        FX_CARD_READ_MAX, MOUNT_MS, LOAD_MS, stage, &staged);
#endif
#ifdef FX_BOOT_Z63
#ifndef FX_Z63_ASYNC_BOOT
    io.files.open = fx_card_boot_open; /* Core and Port stay on this drive. */
#endif
#ifdef FX_Z63_ASYNC_BOOT
    /* Nothing has been read yet. Yield to a later mount without leaving
     * a spinning task. Pair with the dispatcher's store then phase recheck. */
    uint32_t open_gate=FX_BOOT_GATE_START_OPEN;
    if (result==FX_EMPTY && atomic_compare_exchange_strong(CTRL_W(alias,4u),&open_gate,0u)) {
        if (retry_late_mount(alias)) goto retry_mount;
        return;
    }
    uint32_t gate=atomic_load(GATE_R);
    if (gate&FX_BOOT_GATE_ABORT) result=(gate&FX_BOOT_GATE_BARRIER_EXPIRED)?FX_TIMEOUT:FX_INTERRUPTED;
#endif
    uint32_t initial = FX_OK;
    if (!atomic_compare_exchange_strong(CTRL_W(alias, 24u), &initial, (uint32_t)result)) return;
#else
    atomic_store_explicit(CTRL_W(alias, 24u), (uint32_t)result, memory_order_release);
#endif
#ifndef FX_BOOT_P1
    if (result == FX_OK) {
        atomic_store_explicit(CTRL_W(alias, 16u), FX_BOOT_DRIVE_MAGIC | (uint32_t)(uint8_t)drive_ctx.drive, memory_order_release);
    }
#endif
    uint32_t expected = STARTED;
    if (result != FX_OK) {
        (void)atomic_compare_exchange_strong(CTRL_W(alias, 0u), &expected, SKIPPED);
#ifdef FX_Z63_DIAG
        if (diag.open_rc[0]>=0 || diag.open_rc[1]>=0)
            (void)save_boot_log(&diag,drive_ctx.drive);
        else if (!save_boot_log(&diag,'A')) (void)save_boot_log(&diag,'B');
#endif
        return;
    }
    if (atomic_load_explicit(GATE_R, memory_order_acquire) & FX_BOOT_GATE_ABORT) {
#ifdef FX_BOOT_Z63
        uint32_t ok = FX_OK;
        (void)atomic_compare_exchange_strong(CTRL_W(alias, 24u), &ok, (uint32_t)FX_INTERRUPTED);
#else
        atomic_store_explicit(CTRL_W(alias, 24u), (uint32_t)FX_INTERRUPTED, memory_order_release);
#endif
        (void)atomic_compare_exchange_strong(CTRL_W(alias, 0u), &expected, SKIPPED);
        return;
    }
    if (!atomic_compare_exchange_strong_explicit(CTRL_W(alias, 0u), &expected, HANDED_OFF,
        memory_order_seq_cst, memory_order_relaxed))
        return;

#if defined(FX_Z63_ASYNC_BOOT) && !defined(FX_BOOT_P1)
    publish_app_ready(alias);
#endif
    /* Reset Core stage/result so standalone non-Fenestra payloads read as STAGE_NONE / FX_OK
     * while Fenestra Core records exact Port validation/install/attach diagnostics. */
    atomic_store_explicit(CTRL_W(alias, 20u), FX_BOOT_STAGE_NONE, memory_order_release);
    atomic_store_explicit(CTRL_W(alias, 24u), (uint32_t)FX_OK, memory_order_release);
    const FxCardPayloadBoot boot = {
        .abi = FX_CARD_PAYLOAD_ABI, .bytes = sizeof(boot), .io = &io,
        .target = FX_BOOT_TARGET, .application = fx_boot_application_sha,
        .image_bytes = staged.header.image_bytes,
        .capacity = FX_CARD_PAYLOAD_CAPACITY, .copy = copy_at,
        .loader_abi = FX_BOOT_LOADER_ABI, .loader_flags = LOADER_FLAGS,
        .arena_address = FX_CARD_PAYLOAD_ADDRESS, .control_address = FX_BOOT_CONTROL_ADDRESS,
        .alias_address = alias, .boot_drive = (uint32_t)(uint8_t)drive_ctx.drive,
        .payload_flags = staged.header.flags,
        .header_extra = staged.extra_bytes ? staged.extra : 0,
        .header_extra_bytes = staged.extra_bytes,
        .reserved = FX_BOOT_LOADER_VERSION,
        .image_base = staged.image_base,
        .image_rx_bytes = staged.image_rx_bytes,
        .image_mem_bytes = staged.image_mem_bytes,
        .protect_rx = fx_card_boot_protect_rx,
        .ddr_min = FX_BOOT_DDR_MIN,
        .ddr_max = FX_BOOT_DDR_MAX
    };
#ifdef FX_Z63_DIAG
    (void)save_boot_log(&diag,drive_ctx.drive);
#endif
#ifdef FX_Z63_ASYNC_BOOT
#ifdef FX_BOOT_P1
    if (!publish_p1_handoff(alias,drive_ctx.drive)) {
#else
    if (atomic_load(GATE_R)&FX_BOOT_GATE_ABORT) {
#endif
        atomic_store(CTRL_W(alias,24u),FX_INTERRUPTED);
        atomic_store(CTRL_W(alias,0u),SKIPPED);
        return;
    }
#endif
#ifdef FX_BOOT_TIMING
    timing_stamp(alias, TIMING_HANDOFF);
    atomic_store_explicit(CTRL_W(alias, TIMING_MAGIC), 0x31543150u, memory_order_release);
#endif
    NATIVE(staged.image_base + staged.header.entry_offset, FxCardPayloadEntry)(&boot);
    atomic_store_explicit(CTRL_W(alias, 0u), READY, memory_order_release);
#ifdef FX_Z63_DIAG
    (void)save_boot_log(&diag,drive_ctx.drive);
#undef drive_ctx
#endif
}

#ifdef FX_Z63_ASYNC_BOOT
static void start(uint32_t event) {
    const uint32_t gate_bits=FX_BOOT_GATE_START_OPEN;
#else
static void start(uint32_t gate_bits) {
    if (fx_card_boot_control_ready() && atomic_load_explicit(PHASE_R, memory_order_acquire)) {
        uintptr_t alias = fx_card_boot_active_alias();
        if (gate_bits && fx_card_boot_ensure_alias(FX_BOOT_CONTROL_ADDRESS, alias) == FX_OK)
            atomic_fetch_or_explicit(CTRL_W(alias, 4u), gate_bits, memory_order_release);
        return;
    }
#endif
#ifndef FX_BOOT_Z63
    if (fx_card_boot_mount_state(0) == FX_CARD_MOUNT_FAILED) return;
#endif
    if (fx_card_boot_ensure_page(FX_BOOT_CONTROL_ADDRESS) != FX_OK) return;
    uintptr_t alias = fx_card_boot_select_alias();
    if (!alias) return;
    if (fx_card_boot_ensure_alias(FX_BOOT_CONTROL_ADDRESS, alias) != FX_OK) return;
    atomic_store_explicit((_Atomic uint64_t *)(alias + 40u), (uint64_t)alias, memory_order_release);
    atomic_store_explicit(CTRL_W(alias, 28u), FX_BOOT_LOADER_ABI, memory_order_release);
    atomic_store_explicit(CTRL_W(alias, 32u), LOADER_FLAGS, memory_order_release);
#ifdef FX_Z63_ASYNC_BOOT
    if (!record_boot_event(alias,event)) return;
    if (atomic_load(GATE_R)&FX_BOOT_GATE_ABORT) return;
#endif
    if (gate_bits) atomic_fetch_or_explicit(CTRL_W(alias, 4u), gate_bits, memory_order_release);
    uint32_t expected = 0u;
    if (!atomic_compare_exchange_strong_explicit(CTRL_W(alias, 0u), &expected, STARTED,
            memory_order_release, memory_order_relaxed))
        return;
#ifdef FX_BOOT_P1
    atomic_store(CTRL_W(alias,16u),0u);
    void *allocation = fx_card_boot_allocate(0, STACK_BYTES + 15u + sizeof(P1Slot));
#else
    void *allocation = fx_card_boot_allocate(0, STACK_BYTES + 15u);
#endif
    if (!allocation) {
        atomic_store(CTRL_W(alias,24u),FX_BUDGET);
        atomic_store(CTRL_W(alias,0u),SKIPPED);
        return;
    }
    const uintptr_t stack = ((uintptr_t)allocation + 15u) & ~(uintptr_t)15u;
    const BootTask task = {.entry = (uintptr_t)worker, .priority = FX_BOOT_TASK_PRIORITY,
        .stack_bytes = STACK_BYTES, .stack = stack,
        .processor = FX_BOOT_TASK_PROCESSOR, .affinity = UINT32_MAX};
    const int32_t id = NATIVE(FX_BOOT_TASK_CREATE, int32_t (*)(const BootTask *))(&task);
#ifdef FX_BOOT_P1
    if (id>=1) {
#ifdef FX_BOOT_TIMING
        atomic_store(CTRL_W(alias,TIMING_MAGIC),0u);
        atomic_store(CTRL_W(alias,TIMING_MODE),0u);
        atomic_store(CTRL_W(alias,TIMING_BATCHES),0u);
        atomic_store(CTRL_W(alias,TIMING_HITS),0u);
#endif
        P1Slot *slot=(P1Slot *)(stack+STACK_BYTES);
        atomic_init(&slot->media,P1_IDLE);
        atomic_init(&slot->lease,0u);
        atomic_store(P1_SLOT(alias),(uintptr_t)slot);
    }
#endif
    if (id < 1) fx_card_boot_release(0, allocation);
    /* Once created, the original RTOS may retain its task stack. */
    if (id < 1 || NATIVE(FX_BOOT_TASK_RESUME, int32_t (*)(int32_t))(id)) {
        atomic_store(CTRL_W(alias,24u),FX_STATE);
        atomic_store(CTRL_W(alias,0u),SKIPPED);
    }
}

#ifndef FX_Z63_ASYNC_BOOT
static int is_non_card_boot_stage(uint32_t event) {
#ifdef FX_Z63_DIAG
    /* Also admit fast resume and mount when earlier dispatches were missed. */
    if (event == 16u || event == FX_BOOT_CARD_MOUNT) return 1;
#endif
    return event == FX_BOOT_CREATE_2ND || event == FX_BOOT_INIT_2ND ||
           event == FX_BOOT_ALL_APP_READY || event == FX_BOOT_APP_READY_SYNC ||
           event == FX_BOOT_APP_READY;
}

#if defined(FX_BOOT_Z63) && !defined(FX_BOOT_NON_BLOCKING_BOOT)
static void close_start_window(void) {
    if (atomic_load_explicit(GATE_R, memory_order_acquire) & FX_BOOT_GATE_START_CLOSED) return;
    if (atomic_load_explicit(PHASE_R, memory_order_acquire) != 0u ||
        (fx_card_boot_ensure_page(FX_BOOT_CONTROL_ADDRESS) == FX_OK &&
         fx_card_boot_ensure_alias(FX_BOOT_CONTROL_ADDRESS, fx_card_boot_active_alias()) == FX_OK))
        atomic_fetch_or_explicit(CTRL_W(fx_card_boot_active_alias(), 4u),
                                 FX_BOOT_GATE_START_CLOSED, memory_order_release);
}
#endif

static void barrier_wait(void) {
    if (!fx_card_boot_control_ready()) return;
    uint32_t phase = atomic_load_explicit(PHASE_R, memory_order_acquire);
    if (phase != STARTED && phase != HANDED_OFF) return;
    if (atomic_load_explicit(GATE_R, memory_order_acquire) & (FX_BOOT_GATE_ABORT | FX_BOOT_GATE_BARRIER_EXPIRED))
        return;
#ifdef FX_BOOT_NON_BLOCKING_BOOT
    /* Z6III: holding Stage-4 in this barrier while the worker issues PrFILE2
     * I/O deadlocks the card request queue and trips the body's boot-hung
     * supervisor (save-and-power-off). Never block Stage-4 here; the worker
     * and Core load in the background and the Port binds lazily. */
    return;
#endif
    const uintptr_t alias = fx_card_boot_active_alias();
    const uint64_t began = fx_card_boot_clock_ms(0);
    uint64_t last_progress_ms = began;
    uint32_t last_seq = atomic_load_explicit(PROGRESS_R, memory_order_acquire);
    uint32_t idle_iters = 0u;
#ifdef FX_BOOT_Z63
    uint32_t failure = FX_TIMEOUT;
#endif
    /* Progress-lease wait (SL-10): renews idle lease while progress_seq advances,
     * still bounded by independent idle and hard iteration/time caps. */
    for (uint32_t iter = 0u; iter < BARRIER_HARD_ITERS; ++iter) {
        phase = atomic_load_explicit(PHASE_R, memory_order_acquire);
        if (phase != STARTED && phase != HANDED_OFF) return;
        uint32_t gate = atomic_load_explicit(GATE_R, memory_order_acquire);
        if (gate & (FX_BOOT_GATE_ABORT | FX_BOOT_GATE_BARRIER_EXPIRED)) return;
#ifndef FX_BOOT_Z63
        if (phase == STARTED && fx_card_boot_mount_state(0) == FX_CARD_MOUNT_FAILED) {
            request_abort(alias, 0);
            uint32_t expected = STARTED;
            (void)atomic_compare_exchange_strong(CTRL_W(alias, 0u), &expected, SKIPPED);
            return;
        }
#endif
        uint64_t now = fx_card_boot_clock_ms(0);
        uint32_t seq = atomic_load_explicit(PROGRESS_R, memory_order_acquire);
        if (seq != last_seq) {
            last_seq = seq;
            last_progress_ms = now;
            idle_iters = 0u;
        } else {
            ++idle_iters;
        }
        if (idle_iters >= BARRIER_IDLE_ITERS ||
            (now >= last_progress_ms && (now - last_progress_ms) >= BARRIER_IDLE_MS) ||
            (now >= began && (now - began) >= BARRIER_HARD_MS)) {
            break;
        }
#ifdef FX_BOOT_Z63
        /* A blocked native mount call cannot enforce its own deadline. */
        if (phase == STARTED &&
            atomic_load_explicit(CTRL_W(alias, 20u), memory_order_acquire) == FX_BOOT_STAGE_NONE &&
            (iter >= MOUNT_MS / BARRIER_POLL_MS || (now >= began && now - began >= MOUNT_MS)))
            break;
#endif
        if (fx_card_boot_wait_ms(0, BARRIER_POLL_MS) != FX_OK) {
#ifdef FX_BOOT_Z63
            failure = FX_IO;
#endif
            break;
        }
    }
    atomic_fetch_or_explicit(CTRL_W(alias, 4u), FX_BOOT_GATE_BARRIER_EXPIRED, memory_order_release);
    request_abort(alias, 0);
    uint32_t expected = STARTED;
#ifdef FX_BOOT_Z63
    if (atomic_compare_exchange_strong(CTRL_W(alias, 0u), &expected, SKIPPED))
        atomic_store_explicit(CTRL_W(alias, 24u), failure, memory_order_release);
#else
    (void)atomic_compare_exchange_strong(CTRL_W(alias, 0u), &expected, SKIPPED);
#endif
}

#endif

uint64_t fx_card_boot_dispatch(void *message, uint32_t synchronous) {
    const uint32_t event = message ? *(const uint32_t *)((const uint8_t *)message + FX_BOOT_EVENT_OFFSET) : UINT32_MAX;
#ifdef FX_Z63_ASYNC_BOOT
#ifdef FX_BOOT_P1
    uint32_t slot=event>=23u && event<=28u ? *(const uint32_t *)((const uint8_t *)message+40u) : 0;
    int handled=other_slot_event(event,slot);
    /* Close an existing worker's open window before the stock mount handler runs. */
    if (event==P1_A_PENDING && !slot) handled=!dispatch_boot_event(event);
    if (event>=23u && event<=28u) p1_card_event(slot);
#endif
    if (event == FX_BOOT_SHUTDOWN) cancel_pending_load();
    uint64_t result=fx_card_boot_original(message,synchronous);
#ifdef FX_BOOT_P1
    if (handled) return result;
#endif
    if (dispatch_boot_event(event)) start(event);
    return result;
#else
    /* Slot-0 mount latch: the stock CardMountComplete event is the documented
     * readiness contract; once it fires the filesystem is live and the worker's
     * mount_state poll may open the payload. */
    if (event == FX_BOOT_CARD_MOUNT && fx_card_boot_control_ready()) {
        const uintptr_t a = fx_card_boot_active_alias();
        if (a) {
            atomic_store_explicit(CTRL_W(a, 48u), FX_BOOT_MOUNT_READY, memory_order_release);
            bump_progress(0);
        }
    }
#ifdef FX_BOOT_TRACE_STAGE
    if (fx_card_boot_control_ready()) {
        const uintptr_t a = fx_card_boot_active_alias();
        if (a && event < 32u) {
            _Atomic uint32_t *last = CTRL_W(a, 144u);
            _Atomic uint32_t *mask = CTRL_W(a, 148u);
            atomic_store_explicit(last, event, memory_order_release);
            atomic_fetch_or_explicit(mask, 1u << event, memory_order_release);
            if (event == FX_BOOT_CARD_MOUNT) atomic_fetch_add_explicit(CTRL_W(a, 152u), 1u, memory_order_release);
        }
    }
#endif
    if (event == FX_BOOT_SHUTDOWN && fx_card_boot_control_ready() &&
        atomic_load_explicit(PHASE_R, memory_order_acquire) != 0u) {
        uintptr_t alias = fx_card_boot_active_alias();
        if (fx_card_boot_ensure_alias(FX_BOOT_CONTROL_ADDRESS, alias) == FX_OK) {
            request_abort(alias, 1);
            uint32_t expected = STARTED;
            (void)atomic_compare_exchange_strong(CTRL_W(alias, 0u), &expected, SKIPPED);
        }
    } else if (is_non_card_boot_stage(event)) {
        /* Single-owner AppSeq thread initializes 0x401ff000 and spawns worker. */
#ifdef FX_BOOT_Z63
        if (event == FX_BOOT_CREATE_2ND) {
            start(FX_BOOT_GATE_START_OPEN);
        } else {
#ifndef FX_BOOT_NON_BLOCKING_BOOT
            close_start_window();
#endif
            start(0u);
        }
#else
        start(0u);
#endif
        barrier_wait();
#if defined(FX_BOOT_Z63) && !defined(FX_BOOT_NON_BLOCKING_BOOT)
        close_start_window();
#endif
    }
#ifdef FX_Z63_DIAG
    if (event<32u && event!=FX_BOOT_SHUTDOWN && fx_card_boot_control_ready()) {
        const uintptr_t a=fx_card_boot_active_alias();
        if (a && !(fx_card_boot_translation(a,1u)&1u))
            atomic_fetch_or(CTRL_W(a,EVENT_MASK),1u<<event);
    }
#endif
    return fx_card_boot_original(message, synchronous);
#endif
}
