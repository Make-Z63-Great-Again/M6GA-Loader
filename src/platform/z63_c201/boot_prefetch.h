#ifndef Z63_BOOT_PREFETCH_H
#define Z63_BOOT_PREFETCH_H

#include "boot_window.h"

/* The dispatcher owns the control alias. FileService can only read this word.
 * The slot lives beside the retained RTOS stack, never in the DMA allocation. */
#define P1_SLOT(a) ((_Atomic uintptr_t *)((uintptr_t)(a)+376u))
enum { P1_IDLE, P1_ACTIVE, P1_LOST, P1_SECTORS=256u };
#define P1_BUSY ((uintptr_t)1)
#define P1_IO_ERROR ((uint32_t)-0x332)
typedef uint32_t (*P1Read)(uintptr_t,uint64_t,uint32_t,uint8_t *);
#ifndef P1_VOLUME
#include "../../native_translation_impl.h"
#define P1_SECTION __attribute__((section(".text.p1_reader")))
/* Only FILESRV may sample the mounted A link. The stock removal event can
 * lag behind a cache hit. Never use this to authorize mounting or opening. */
#define P1_STATUS ((const volatile uint32_t *)(uintptr_t)0x17a00044u)
static int p1_status_mapped(void) {
    uint64_t par=fx_translation_probe((uintptr_t)P1_STATUS,FX_TRANSLATE_EL1_READ);
    return (par & UINT64_C(0x0000fffffffff001))==0x17a00000u;
}
/* Pinned C2.01 A volume only. B and other driver bindings stay native. */
#define P1_VOLUME ((volatile uint8_t *)UINT64_C(0xa04d40ca8))
#define P1_DEVICE ((uintptr_t)UINT64_C(0xa02fb60e0))
#define P1_NATIVE ((P1Read)(uintptr_t)0x402e87b0u)
/* A different task can use the same stock call site while FILESRV is busy.
 * Require its C2.01 stack page too. A different layout takes the native path. */
#ifdef FX_BOOT_STABLE_A
/* The compact AArch64 prologue saves x29/x30 and then calls a shared
 * register-save helper. Read the caller from the current AAPCS64 frame
 * record, since live x30 can already point back into p1_read. */
#define P1_CALLER (((uintptr_t)__builtin_frame_address(0)>>12)==0xa063b0u && \
                   ((const volatile uintptr_t *)__builtin_frame_address(0))[1]==0x4090d550u)
#else
#define P1_CALLER ((uintptr_t)__builtin_return_address(0)==0x4090d550u && \
                   ((uintptr_t)__builtin_frame_address(0)>>12)==0xa063b0u)
#endif
#define P1_REQUEST ((const volatile uint8_t *)UINT64_C(0xa02fb5cd8))
#else
#define P1_SECTION
#endif
#define P1_READER ((_Atomic(P1Read) *)(P1_VOLUME+32u))
typedef struct {
    _Atomic uintptr_t lease; /* zero, exact path pointer, or P1_BUSY */
    _Atomic uint32_t media;
    FxBootWindow window;
    uint8_t *raw;
#ifdef FX_BOOT_TIMING
    _Atomic uint32_t batches, hits;
#endif
} P1Slot;

static P1Slot *p1_slot(void) {
    return (P1Slot *)atomic_load(P1_SLOT(FX_BOOT_CONTROL_ADDRESS));
}

static int p1_removed(void) {
    P1Slot *s=p1_slot();
    return s && atomic_load(&s->media)==P1_LOST;
}

/* Invalidate before stock dispatch, including a new mount of the same slot. */
static void p1_card_event(uint32_t slot) {
    if (slot || !fx_card_boot_control_ready()) return;
    uint32_t phase=atomic_load(PHASE_R);
    if (phase!=STARTED && phase!=HANDED_OFF) return;
    P1Slot *s=p1_slot();
    uint32_t active=P1_ACTIVE;
    if (s) atomic_compare_exchange_strong(&s->media,&active,P1_LOST);
}

/* Race the last A event on the same word, then retire the slot before Core. */
static int p1_finish_handoff(uintptr_t alias,char drive) {
    P1Slot *s=p1_slot();
    uint32_t active=P1_ACTIVE;
    if (drive=='A' && (!s || !atomic_compare_exchange_strong(&s->media,&active,P1_IDLE))) return 0;
    atomic_store(P1_SLOT(alias),0);
    return 1;
}

#ifdef FX_BOOT_STABLE_A
/* Keep both the 4092-byte reader and the original two-page entry in bounds. */
P1_SECTION
#endif
static int p1_volume_live(void) {
    return *(const volatile uintptr_t *)P1_VOLUME==P1_DEVICE &&
           *(const volatile uint8_t *)(P1_DEVICE+32u) && P1_VOLUME[0x72]==4u;
}

#ifdef FX_BOOT_STABLE_A
/* C2.01 FILESRV. Observe fixed RAM only. The table value is an identity
 * check, never an address to follow. Unknown layout disables speculation. */
#ifndef P1_SEM_ID
#define P1_SEM_ID UINT64_C(0xa02fb58ac)
#define P1_SEM_TABLE UINT64_C(0xa04d1ea68)
#define P1_SEM_OBJECT UINT64_C(0xa04d16b60)
_Static_assert((P1_SEM_ID>>12)==((uintptr_t)P1_REQUEST>>12) &&
               (P1_SEM_ID>>12)==(((uintptr_t)P1_REQUEST+0x113u)>>12),
               "FILESRV request must share the checked identifier page");
#endif
static __attribute__((noinline)) int p1_service(void) {
    /* The request and semaphore identifier share a page. */
    if ((fx_card_boot_translation(P1_SEM_ID,0u)&1u) ||
        *(const volatile uint32_t *)P1_SEM_ID!=54u ||
        (fx_card_boot_translation(P1_SEM_TABLE,0u)&1u) ||
        *(const volatile uintptr_t *)P1_SEM_TABLE!=P1_SEM_OBJECT ||
        (fx_card_boot_translation(P1_SEM_OBJECT,0u)&1u)) return P1_UNKNOWN;
    return *(const volatile uint32_t *)(P1_SEM_OBJECT+24u) ? P1_FREE : P1_HELD;
}

/* A stalled FILESRV request can keep the same opcode for the whole window.
 * Require the specific trailing lookup result observed on C2.01. This
 * signature is a veto, not mount authority. Never follow request pointers. */
static __attribute__((noinline)) int p1_status_candidate(void) {
    if (P1_VOLUME[0x10]!='A' || atomic_load(P1_READER)!=P1_NATIVE ||
        (fx_card_boot_translation(P1_DEVICE,0u)&1u) || !p1_volume_live()) return 0;
    if (p1_service()!=P1_FREE) return P1_BUSY_SAMPLE;
    uint32_t op=*(const volatile uint32_t *)(P1_REQUEST+0x10cu);
    uint32_t rc=*(const volatile uint32_t *)(P1_REQUEST+0x110u);
    return op==0x1au && rc==FX_BOOT_MISSING_ERROR ? P1_QUIET_SAMPLE : P1_BUSY_SAMPLE;
}
#endif

static int p1_present(P1Slot *s) {
    return atomic_load(&s->media)==P1_ACTIVE && !(atomic_load(GATE_R)&FX_BOOT_GATE_ABORT) &&
           p1_volume_live();
}

#ifdef FX_BOOT_STABLE_A
static uint32_t p1_read(uintptr_t,uint64_t,uint32_t,uint8_t *);
static __attribute__((noinline)) P1_SECTION int p1_bound(P1Slot *s) {
    return p1_present(s) && atomic_load(P1_READER)==p1_read;
}
#else
#define p1_bound(s) (p1_present(s) && atomic_load(P1_READER)==p1_read)
#endif

static uint32_t __attribute__((noinline)) P1_SECTION
p1_read(uintptr_t dev,uint64_t sector,uint32_t count,uint8_t *dst) {
    /* C2.01 submits the original pathname pointer in the serialized open
     * request. Compare identity, never dereference another caller's path. */
    if (dev!=P1_DEVICE || !P1_CALLER || !fx_card_boot_control_ready() ||
        *(const volatile uint32_t *)P1_REQUEST!=1u)
        return P1_NATIVE(dev,sector,count,dst);
    uintptr_t path=*(const volatile uintptr_t *)(P1_REQUEST+32u);
    P1Slot *s=p1_slot();
    uintptr_t expected=path;
    if (!s || path<=P1_BUSY || !atomic_compare_exchange_strong(&s->lease,&expected,P1_BUSY))
        return P1_NATIVE(dev,sector,count,dst);
    uint8_t *raw=s->raw;
    uint8_t *buf=(uint8_t *)(((uintptr_t)raw+511u)&~(uintptr_t)511u);
    FxBootWindow *w=&s->window;
    uint32_t rc=P1_IO_ERROR;
    if (p1_bound(s)) {
        if (count!=1u || !dst || (w->spc && !w->probes && !p1_status_mapped())) w->spc=0;
        uint32_t n=fx_boot_window_plan(w,sector,P1_SECTORS);
        rc=0;
        if (n && !(*P1_STATUS&2u)) rc=P1_IO_ERROR;
        if (!rc && n>1u) {
            fx_card_boot_sync_rx(buf,n*512u);
            rc=p1_present(s) ? P1_NATIVE(dev,sector,n,buf) : P1_IO_ERROR;
            fx_card_boot_sync_rx(buf,n*512u);
#ifdef FX_BOOT_TIMING
            if (!rc) atomic_fetch_add_explicit(&s->batches,1u,memory_order_relaxed);
#endif
        }
        if (!rc && n>1u && !(*P1_STATUS&2u)) rc=P1_IO_ERROR;
        if (!rc && p1_bound(s)) {
            if (!n || (n==1u && !w->index) || !fx_boot_window_copy(w,dst,buf))
                rc=P1_NATIVE(dev,sector,count,dst);
#ifdef FX_BOOT_TIMING
            else atomic_fetch_add_explicit(&s->hits,1u,memory_order_relaxed);
#endif
        }
        if (!rc && n && !(*P1_STATUS&2u)) rc=P1_IO_ERROR;
    }
    if (rc || !p1_bound(s)) {
        atomic_store(&s->media,P1_LOST);
        rc=rc ? rc : P1_IO_ERROR;
    }
    /* Never touch raw after returning ownership. If teardown raced a read,
     * this last reader owns the release and the result must be discarded. */
    expected=P1_BUSY;
    if (!atomic_compare_exchange_strong(&s->lease,&expected,path)) {
        fx_card_boot_release(0,raw);
        return P1_IO_ERROR;
    }
    return rc;
}

static __attribute__((noinline)) int32_t p1_open(FxCardBootDrive *card,const char *path,int early) {
    P1Slot *s=p1_slot();
    const volatile uint8_t *v=P1_VOLUME;
    if (!s || card->drive!='A') return early ? -1 : fx_card_boot_open(card,path,FX_TEXT_READ);
    /* A removal during allocation must not be erased by publishing ACTIVE. */
    uint32_t idle=P1_IDLE;
    if (!atomic_compare_exchange_strong(&s->media,&idle,P1_ACTIVE)) return -1;
    int32_t fd=-1;
    uint8_t *raw=0;
    /* An insertion can race the worker's last poll before it claimed ACTIVE. */
    if (atomic_load(CTRL_W(card->alias,52u)) & (1u<<P1_A_PENDING)) goto done;
    if (drive_ready('A') && *(const volatile uintptr_t *)v==P1_DEVICE &&
        v[0x72]==4u && v[0x3c]==9u && *(const volatile uint16_t *)(v+0x74)==512u &&
        atomic_load(P1_READER)==P1_NATIVE && !atomic_load(&s->lease) &&
        fx_boot_window_begin(&s->window,*(const volatile uint64_t *)(v+0xa0),
          *(const volatile uint64_t *)(v+0x90),*(const volatile uint32_t *)(v+0xb0),
          *(const volatile uint32_t *)(v+0x80)))
        raw=fx_card_boot_allocate(0,P1_SECTORS*512u+511u);
#ifdef FX_BOOT_STABLE_A
    /* Allocation can yield even when it fails. Recheck the fallback before
     * publishing a reader or falling through to a native A open. */
    if (!early && !(atomic_load(CTRL_W(card->alias,52u)) & (1u<<FX_BOOT_CARD_MOUNT)) &&
        v[0x72]==4u && p1_service()==P1_HELD) {
        if (raw) goto release;
        goto done;
    }
#endif
    if (!raw) {
        if (!early && !p1_removed() && !(atomic_load(GATE_R)&FX_BOOT_GATE_ABORT))
            fd=fx_card_boot_open(card,path,FX_TEXT_READ);
        goto done;
    }
#ifdef FX_BOOT_STABLE_A
    /* The allocation may have yielded. Recheck before publishing a
     * directory reader, without touching the link register or the card. */
    if (early==P1_OPEN_STABLE_A) {
        int sample=p1_status_candidate();
        if (!sample) atomic_store(&s->media,P1_LOST);
        if (sample!=P1_QUIET_SAMPLE || !powered() || !stock_ui_present() || !drive_ready('A') ||
            (atomic_load(CTRL_W(card->alias,52u)) & (1u<<P1_A_PENDING))) {
            goto release;
        }
    }
#endif
#ifdef FX_BOOT_TIMING
    atomic_init(&s->batches,0u);
    atomic_init(&s->hits,0u);
#endif
    s->raw=raw;
    atomic_store(&s->lease,(uintptr_t)path);
    P1Read expected=P1_NATIVE;
    if (p1_present(s) && atomic_compare_exchange_strong(P1_READER,&expected,p1_read)) {
        if (p1_present(s)) fd=fx_card_boot_open(card,path,FX_TEXT_READ);
        expected=p1_read;
        if (!atomic_compare_exchange_strong(P1_READER,&expected,P1_NATIVE) || !p1_present(s))
            atomic_store(&s->media,P1_LOST);
    } else atomic_store(&s->media,P1_LOST);
    if (atomic_exchange(&s->lease,0u)==P1_BUSY) atomic_store(&s->media,P1_LOST);
    else {
#ifdef FX_BOOT_STABLE_A
release:
#endif
        fx_card_boot_release(0,raw);
    }
done:
    if (fd<0) {
        uint32_t active=P1_ACTIVE;
        atomic_compare_exchange_strong(&s->media,&active,P1_IDLE);
    }
    if (atomic_load(&s->media)==P1_LOST) {
        atomic_fetch_or(CTRL_W(card->alias,4u),FX_BOOT_GATE_ABORT);
        return -1;
    }
#ifdef FX_BOOT_TIMING
    if (fd>=0 && raw) {
        atomic_store(CTRL_W(card->alias,TIMING_BATCHES),atomic_load(&s->batches));
        atomic_store(CTRL_W(card->alias,TIMING_HITS),atomic_load(&s->hits));
    }
#endif
    return fd;
}
#endif
