/* Exercise the P1 callback and handoff with controlled driver and event ordering. */
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include "fenestra_text.h"
#define FX_Z63_ASYNC_BOOT 1
#define FX_BOOT_P1 1
#define FX_BOOT_CONTROL_ADDRESS ((uintptr_t)control)
#include "../src/card_boot_native.h"

enum { STARTED=1, SKIPPED, HANDED_OFF, READY, BARRIER_IDLE_MS=15000,
       BARRIER_HARD_MS=30000, MOUNT_MS=10000, MOUNT_CONFIRM_MS=500,
       MOUNT_CONFIRM_FAST_MS=150, MOUNT_POLL_MS=10 };
static _Alignas(8) uint8_t control[384], volume[192], device[64], request[40], sector_data[512];
static _Thread_local int caller=1;
static _Atomic uint32_t *control_word(uintptr_t a,unsigned off);
#define CTRL_W(a,off) control_word(a,off)
#define PHASE_R CTRL_W(FX_BOOT_CONTROL_ADDRESS,0)
#define GATE_R CTRL_W(FX_BOOT_CONTROL_ADDRESS,4)
static uint32_t status;
#define P1_STATUS (&status)
static int mapped;
static int p1_status_mapped(void) { return mapped; }
#define P1_REQUEST request
#define P1_VOLUME volume
#define P1_DEVICE ((uintptr_t)device)
#define P1_NATIVE native_read
#define P1_CALLER caller
static uint32_t native_read(uintptr_t,uint64_t,uint32_t,uint8_t *);
int fx_card_boot_control_ready(void) { return 1; }
static int drive_ready(char letter) { return letter=='A'; }
#include "../src/platform/z63_c201/boot_prefetch.h"

static int remove_during_publish;
static _Atomic uint32_t *control_word(uintptr_t a,unsigned off) {
    if (off==52u && remove_during_publish) {
        /* publish_app_ready reads the event mask after publishing the drive. */
        remove_during_publish=0;
        assert(atomic_load((_Atomic uint32_t *)(a+16u))==(FX_BOOT_DRIVE_MAGIC|'A'));
        p1_card_event(0);
    }
    return (_Atomic uint32_t *)(a+off);
}

#define FX_BOOT_PAYLOAD_PATH FX_CARD_PAYLOAD_PATH
#define FX_BOOT_APP_READY 20u
#define FX_BOOT_CARD_MOUNT 25u
static uint64_t now_ms;
uint64_t fx_card_boot_clock_ms(void *ctx) { (void)ctx; return now_ms; }
FxResult fx_card_boot_wait_ms(void *ctx,uint32_t ms) { (void)ctx; now_ms+=ms; return FX_OK; }
uintptr_t fx_card_boot_active_alias(void) { return FX_BOOT_CONTROL_ADDRESS; }
int fx_card_boot_alias_matches(uintptr_t a) { return a==FX_BOOT_CONTROL_ADDRESS; }
static int powered(void) { return 1; }
static uint32_t power_word(uintptr_t a) { (void)a; return 1u<<25; }
static int stock_ui_present(void) { return 1; }
#include "../src/platform/z63_c201/boot_lifecycle.h"

static P1Slot slot;
static uint8_t storage[P1_SECTORS*512+511];
static pthread_t reader;
static _Atomic int held, resume, freed, singles;
static unsigned closes, successful_after_error;
static int scenario;
enum { HIT, UNMAPPED, NO_MEMORY, OTHER_DRIVE, MISSING, UNPLUG_ALLOC, UNPLUG_READ, CANCEL,
       DRIVER_ERROR, REBIND, LINK_LOSS, DRAIN };
static uint32_t replacement(uintptr_t dev,uint64_t lba,uint32_t n,uint8_t *out) {
    return native_read(dev,lba,n,out);
}
void *fx_card_boot_allocate(void *ctx,uint32_t bytes) {
    assert(!ctx && bytes==sizeof(storage));
    if (scenario==UNPLUG_ALLOC) p1_card_event(0);
    return scenario==NO_MEMORY ? NULL : storage;
}
void fx_card_boot_release(void *ctx,void *raw) {
    assert(!ctx && raw==storage && !atomic_exchange(&freed,1));
}
void fx_card_boot_sync_rx(uint8_t *p,uint32_t size) {
    assert(!((uintptr_t)p&511) && size==1536 && !freed);
}
static uint32_t native_read(uintptr_t dev,uint64_t lba,uint32_t n,uint8_t *out) {
    assert(dev==P1_DEVICE);
    if (n==1) { ++singles; memset(out,7,512); return 0; }
    assert(lba==101 && n==3 && !freed);
    memset(out,5,n*512);
    if (scenario==UNPLUG_READ || scenario==DRAIN) {
        held=1;
        while (!resume) {}
        assert(!freed);
    }
    if (scenario==CANCEL) atomic_fetch_or(GATE_R,FX_BOOT_GATE_ABORT);
    if (scenario==REBIND) atomic_store(P1_READER,replacement);
    return scenario==DRIVER_ERROR ? 37u : 0u;
}
static void *read_batch(void *unused) {
    (void)unused;
    assert(p1_read(P1_DEVICE,101,1,sector_data)==P1_IO_ERROR);
    return NULL;
}
uint32_t fx_card_boot_close(void *ctx,int32_t fd) {
    (void)ctx;
    assert(fd==7);
    ++closes;
    return 0;
}
int32_t fx_card_boot_open(void *ctx,const char *path,uint32_t mode) {
    assert(ctx && mode==FX_TEXT_READ && scenario!=UNPLUG_ALLOC);
    if (scenario==NO_MEMORY || scenario==OTHER_DRIVE) {
        assert(atomic_load(P1_READER)==native_read);
        return 7;
    }
    assert(atomic_load(P1_READER)==p1_read);
    if (scenario==MISSING) return -1;
    *(uintptr_t *)(request+32)=(uintptr_t)path+1;
    assert(!p1_read(P1_DEVICE,100,1,sector_data) && !slot.window.probes);
    *(uintptr_t *)(request+32)=(uintptr_t)path;
    caller=0;
    assert(!p1_read(P1_DEVICE,100,1,sector_data) && !slot.window.probes);
    caller=1;
    p1_card_event(1);
    assert(!p1_read(P1_DEVICE,100,1,sector_data));
    if (scenario==UNMAPPED) {
        assert(!slot.window.spc && !p1_read(P1_DEVICE,101,1,sector_data) && singles==4);
        return 7;
    }
    assert(slot.window.probes==1);
    memset(sector_data,0,512);
    if (scenario==UNPLUG_READ || scenario==DRAIN) {
        assert(!pthread_create(&reader,NULL,read_batch,NULL));
        while (!held) {}
        uint8_t other[512];
        assert(!p1_read(P1_DEVICE,102,1,other) && other[0]==7 && !freed);
        if (scenario==DRAIN) return 7;
        p1_card_event(0);
        resume=1;
        assert(!pthread_join(reader,NULL));
    } else {
        uint32_t rc=p1_read(P1_DEVICE,101,1,sector_data);
        if (scenario==LINK_LOSS) {
            assert(!rc && sector_data[0]==5);
            status=0;
            memset(sector_data,0,512);
            assert(p1_read(P1_DEVICE,102,1,sector_data)==P1_IO_ERROR && !sector_data[0]);
            return 7;
        }
        if (scenario==HIT) {
            assert(!rc && sector_data[0]==5 && !p1_read(P1_DEVICE,102,1,sector_data));
            assert(sector_data[0]==5 && singles==3);
            return 7;
        }
        assert(rc==(scenario==DRIVER_ERROR ? 37u : P1_IO_ERROR));
    }
    assert(!sector_data[0]);
    ++successful_after_error;
    return 7; /* Even a successful stock open must not survive cancellation. */
}
static void init_volume(void) {
    atomic_store(P1_SLOT(FX_BOOT_CONTROL_ADDRESS),(uintptr_t)&slot);
    atomic_store(PHASE_R,STARTED);
    *(uintptr_t *)volume=P1_DEVICE;
    device[32]=1; volume[0x72]=4; volume[0x3c]=9;
    *(uint16_t *)(volume+0x74)=512;
    *(uint32_t *)(volume+0x80)=256;
    *(uint64_t *)(volume+0x90)=10000;
    *(uint64_t *)(volume+0xa0)=100;
    *(uint32_t *)(volume+0xb0)=2;
    *(uint32_t *)request=1;
    atomic_store(P1_READER,native_read);
    mapped=1;
    status=2u;
}
static void run_cases(int early) {
    init_volume();
    for (scenario=HIT;scenario<=DRAIN;++scenario) {
        FxCardBootDrive card={.drive=scenario==OTHER_DRIVE?'B':'A',.alias=FX_BOOT_CONTROL_ADDRESS};
        atomic_store(P1_READER,native_read);
        atomic_store(GATE_R,0);
        mapped=scenario!=UNMAPPED;
        status=mapped ? 2u : 0u;
        held=resume=freed=singles=0;
        successful_after_error=closes=0;
        slot.media=P1_IDLE;
        if (scenario==HIT) {
            atomic_store(CTRL_W(card.alias,52u),1u<<P1_A_PENDING);
            assert(p1_open(&card,"A:BOOT",early)<0 && slot.media==P1_IDLE && !freed);
            atomic_store(CTRL_W(card.alias,52u),0u);
        }
        int fallback=scenario==NO_MEMORY || scenario==OTHER_DRIVE;
        if (early && fallback) {
            assert(p1_open(&card,"A:BOOT",1)<0 && slot.media==P1_IDLE && !freed);
            continue;
        }
        int fd=p1_open(&card,card.drive=='A'?"A:BOOT":"B:BOOT",early);
        assert(atomic_load(P1_READER)==(scenario==REBIND?replacement:native_read));
        assert(!slot.lease && fd==(scenario>=MISSING?-1:7));
        /* The stock success alone cannot establish ownership after loss. */
        if (scenario==CANCEL || scenario==REBIND || scenario==UNPLUG_READ)
            assert(successful_after_error==1 && !closes);
        if (scenario==DRAIN) {
            assert(!freed);
            resume=1;
            assert(!pthread_join(reader,NULL) && !sector_data[0]);
        }
        assert(freed==(scenario!=NO_MEMORY && scenario!=OTHER_DRIVE));
        assert(p1_removed()==(scenario>=UNPLUG_ALLOC));
        assert(!!(atomic_load(GATE_R)&FX_BOOT_GATE_ABORT)==p1_removed());
        if (scenario==HIT) { p1_card_event(0); assert(p1_removed()); }
        if (scenario==MISSING) assert(slot.media==P1_IDLE);
    }
}

enum { LATE_MOUNT, REINSERT, REMOVE_AT_HANDOFF, REMOVE_DURING_PUBLISH, SHUTDOWN, BOOT_A, BOOT_B };
static void handoff_case(int event) {
    uintptr_t a=FX_BOOT_CONTROL_ADDRESS;
    FxCardBootDrive card={.drive='A',.alias=a};
    int32_t fd;
    memset(control,0,sizeof(control));
    init_volume();
    now_ms=0;
    scenario=event==BOOT_B ? OTHER_DRIVE : HIT;
    freed=singles=0;
    slot.media=P1_IDLE;
    atomic_store(GATE_R,FX_BOOT_GATE_START_OPEN);
    assert(record_boot_event(a,FX_BOOT_APP_READY));
    if (event==BOOT_B) {
        card.drive='B';
        fd=p1_open(&card,"B:BOOT",0);
    } else {
        assert(await_card_or_open(&card,&fd)==FX_OK && fd<0 && now_ms==500);
        fd=open_boot(&card,NULL,NULL);
        assert(slot.media==P1_ACTIVE);
    }
    assert(fd==7);
    if (event==LATE_MOUNT || event==REINSERT) {
        /* The same volume fields can also reappear after an insertion. */
        if (event==REINSERT) {
            assert(!dispatch_boot_event(P1_A_PENDING));
            p1_card_event(0);
        }
        assert(!other_slot_event(FX_BOOT_CARD_MOUNT,0));
        p1_card_event(0);
        assert(!dispatch_boot_event(FX_BOOT_CARD_MOUNT));
        assert(worker_mount_state(&card)==FX_CARD_MOUNT_FAILED);
        assert(p1_removed() && (atomic_load(GATE_R)&FX_BOOT_GATE_ABORT));
        return;
    }
    assert(!fx_card_boot_close(NULL,fd));
    atomic_store(PHASE_R,HANDED_OFF);
    if (event==SHUTDOWN) cancel_pending_load();
    else if (event==REMOVE_DURING_PUBLISH) remove_during_publish=1;
    else p1_card_event(event==BOOT_A ? 1u : 0u);
    int ready=publish_p1_handoff(a,card.drive);
    assert(!remove_during_publish);
    assert(ready==(event==BOOT_A || event==BOOT_B));
    if (ready) {
        assert(atomic_load(CTRL_W(a,16u))==(FX_BOOT_DRIVE_MAGIC|(uint32_t)card.drive));
        assert(atomic_load(GATE_R)==(FX_BOOT_GATE_START_OPEN|FX_BOOT_GATE_APP_READY));
        p1_card_event(0);
        assert(slot.media==P1_IDLE && !p1_slot());
        return;
    }
    assert((atomic_load(GATE_R)&FX_BOOT_GATE_ABORT) && !atomic_load(CTRL_W(a,16u)));
    assert(!(atomic_load(GATE_R)&FX_BOOT_GATE_APP_READY));
    if (event==SHUTDOWN) assert(atomic_load(GATE_R)&FX_BOOT_GATE_START_CLOSED);
}

int main(void) {
    run_cases(0);
    run_cases(1);
    /* A mount racing the last missing open must remain retryable. */
    memset(control,0,sizeof(control));
    init_volume();
    atomic_store(GATE_R,0);
    assert(!dispatch_boot_event(FX_BOOT_CARD_MOUNT));
    assert(retry_late_mount(FX_BOOT_CONTROL_ADDRESS));
    for (int event=LATE_MOUNT;event<=BOOT_B;++event) handoff_case(event);
    return 0;
}
