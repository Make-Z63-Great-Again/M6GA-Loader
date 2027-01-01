/* Exercise the P1 callback and handoff with controlled driver and event ordering. */
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include "fenestra_text.h"
#define FX_Z63_ASYNC_BOOT 1
#define FX_BOOT_P1 1
#define FX_BOOT_MISSING_ERROR UINT32_C(0x80000010)
#define FX_BOOT_CONTROL_ADDRESS ((uintptr_t)control)
#include "../src/card_boot_native.h"

enum { STARTED=1, SKIPPED, HANDED_OFF, READY, BARRIER_IDLE_MS=15000,
       BARRIER_HARD_MS=30000, MOUNT_MS=10000, MOUNT_CONFIRM_MS=500,
       MOUNT_CONFIRM_FAST_MS=150, MOUNT_POLL_MS=10 };
static _Alignas(8) uint8_t control[512], volume[192], device[64], request[0x118], sector_data[512];
static _Thread_local int caller=1;
static _Atomic uint32_t *control_word(uintptr_t a,unsigned off);
#define CTRL_W(a,off) control_word(a,off)
#define PHASE_R CTRL_W(FX_BOOT_CONTROL_ADDRESS,0)
#define GATE_R CTRL_W(FX_BOOT_CONTROL_ADDRESS,4)
static uint32_t status;
#define P1_STATUS (&status)
static int mapped;
static int device_unmapped, request_unmapped;
#ifdef FX_BOOT_STABLE_A
static uintptr_t sem_table, unmapped;
static uint32_t sem_id, sem_words[7];
#define P1_SEM_ID ((uintptr_t)&sem_id)
#define P1_SEM_TABLE ((uintptr_t)&sem_table)
#define P1_SEM_OBJECT ((uintptr_t)sem_words)
#endif
uint64_t fx_card_boot_translation(uintptr_t address,uint32_t write) {
#ifdef FX_BOOT_STABLE_A
    if (address==P1_SEM_ID && !write) return (request_unmapped || address==unmapped) ? 1u : 0u;
    if ((address==P1_SEM_TABLE || address==P1_SEM_OBJECT) && !write) return address==unmapped;
#endif
    if (address==(uintptr_t)request && !write) return request_unmapped ? 1u : 0u;
    assert(address==(uintptr_t)device && !write);
    return device_unmapped ? 1u : 0u;
}
static int p1_status_mapped(void) { return mapped; }
#define P1_REQUEST request
#define P1_VOLUME volume
#define P1_DEVICE ((uintptr_t)device)
#define P1_NATIVE native_read
#define P1_CALLER caller
static uint32_t native_read(uintptr_t,uint64_t,uint32_t,uint8_t *);
int fx_card_boot_control_ready(void) { return 1; }
static uint64_t now_ms, ready_at;
static int power_lost, ui_lost, drive_lost;
static int powered(void) { return !power_lost; }
static int stock_ui_present(void) { return !ui_lost; }
static int drive_ready(char letter) { return letter=='A' && now_ms>=ready_at && !drive_lost; }
#ifdef FX_BOOT_TIMING
#include "../src/platform/z63_c201/boot_timing.h"
static void timing_stamp(uintptr_t a,unsigned off) { atomic_store(timing_field(a,off),now_ms*1000u); }
#endif
#define FX_BOOT_CARD_MOUNT 25u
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
uint64_t fx_card_boot_clock_ms(void *ctx) { (void)ctx; return now_ms; }
FxResult fx_card_boot_wait_ms(void *ctx,uint32_t ms) { (void)ctx; now_ms+=ms; return FX_OK; }
uintptr_t fx_card_boot_active_alias(void) { return FX_BOOT_CONTROL_ADDRESS; }
int fx_card_boot_alias_matches(uintptr_t a) { return a==FX_BOOT_CONTROL_ADDRESS; }
static uint32_t power_word(uintptr_t a) { (void)a; return 1u<<25; }
#include "../src/platform/z63_c201/boot_lifecycle.h"

static P1Slot slot;
static uint8_t storage[P1_SECTORS*512+511];
static pthread_t reader;
static _Atomic int held, resume, freed, singles;
static unsigned closes, successful_after_error;
static int scenario;
enum { HIT, UNMAPPED, NO_MEMORY, OTHER_DRIVE, MISSING, UNPLUG_ALLOC, UNPLUG_READ, CANCEL,
       DRIVER_ERROR, REBIND, LINK_LOSS, DRAIN, POWER_ALLOC, UI_ALLOC, DRIVE_ALLOC, CANCEL_ALLOC,
       BAD_GEOMETRY, REBIND_ALLOC, SLOT_CHANGE_ALLOC, REQUEST_ALLOC, PENDING_ALLOC, HELD_ALLOC };
static uint32_t replacement(uintptr_t dev,uint64_t lba,uint32_t n,uint8_t *out) {
    return native_read(dev,lba,n,out);
}
void *fx_card_boot_allocate(void *ctx,uint32_t bytes) {
    assert(!ctx && bytes==sizeof(storage));
    if (scenario==UNPLUG_ALLOC) p1_card_event(0);
    if (scenario==POWER_ALLOC) power_lost=1;
    if (scenario==UI_ALLOC) ui_lost=1;
    if (scenario==DRIVE_ALLOC) drive_lost=1;
    if (scenario==CANCEL_ALLOC) cancel_pending_load();
    if (scenario==REBIND_ALLOC) atomic_store(P1_READER,replacement);
    if (scenario==SLOT_CHANGE_ALLOC) volume[0x10]='B';
#ifdef FX_BOOT_STABLE_A
    if (scenario==HELD_ALLOC) sem_words[6]=0;
#endif
    if (scenario==REQUEST_ALLOC) *(uint32_t *)(request+0x10c)=0x19u;
    if (scenario==PENDING_ALLOC) pending_a_mount(FX_BOOT_CONTROL_ADDRESS);
    assert(scenario!=BAD_GEOMETRY);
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
    assert(ctx && mode==FX_TEXT_READ && scenario!=UNPLUG_ALLOC && scenario<=DRAIN);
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
#ifdef FX_BOOT_STABLE_A
    sem_id=54; sem_table=P1_SEM_OBJECT; sem_words[6]=1;
#endif
    atomic_store(P1_SLOT(FX_BOOT_CONTROL_ADDRESS),(uintptr_t)&slot);
    atomic_store(PHASE_R,STARTED);
    *(uintptr_t *)volume=P1_DEVICE;
    volume[0x10]='A';
    device[32]=1; volume[0x72]=4; volume[0x3c]=9;
    *(uint16_t *)(volume+0x74)=512;
    *(uint32_t *)(volume+0x80)=256;
    *(uint64_t *)(volume+0x90)=10000;
    *(uint64_t *)(volume+0xa0)=100;
    *(uint32_t *)(volume+0xb0)=2;
    *(uint32_t *)request=1;
    *(uint32_t *)(request+0x10c)=0x1au;
    *(uint32_t *)(request+0x110)=FX_BOOT_MISSING_ERROR;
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

#ifdef FX_BOOT_STABLE_A
/* Exercise the real P1 lease, callback, and release through the new gate. */
static void status_case(int which) {
    uintptr_t a=FX_BOOT_CONTROL_ADDRESS;
    FxCardBootDrive card={.alias=a};
    int32_t fd;
    memset(control,0,sizeof(control));
    init_volume();
    assert(p1_status_candidate());
    device_unmapped=1;
    assert(!p1_status_candidate());
    device_unmapped=0;
    assert(p1_service()==P1_FREE);
    sem_words[6]=0;
    assert(p1_service()==P1_HELD && p1_status_candidate()==P1_BUSY_SAMPLE);
    sem_words[6]=1;
    sem_id=55;
    assert(p1_service()==P1_UNKNOWN && p1_status_candidate()==P1_BUSY_SAMPLE);
    sem_id=54;
    sem_table=1;
    assert(p1_service()==P1_UNKNOWN);
    sem_table=P1_SEM_OBJECT;
    unmapped=P1_SEM_TABLE;
    assert(p1_service()==P1_UNKNOWN);
    unmapped=P1_SEM_OBJECT;
    assert(p1_service()==P1_UNKNOWN);
    unmapped=0;
    request_unmapped=1;
    assert(p1_status_candidate()==P1_BUSY_SAMPLE);
    request_unmapped=0;
    *(uint32_t *)(request+0x10c)=0xffffffffu;
    assert(p1_status_candidate()==P1_BUSY_SAMPLE);
    *(uint32_t *)(request+0x10c)=0x15u;
    assert(p1_status_candidate()==P1_BUSY_SAMPLE);
    *(uint32_t *)(request+0x10c)=0x1au;
    *(uint32_t *)(request+0x110)=0;
    assert(p1_status_candidate()==P1_BUSY_SAMPLE);
    *(uint32_t *)(request+0x110)=FX_BOOT_MISSING_ERROR;
    assert(p1_status_candidate()==P1_QUIET_SAMPLE);
    volume[0x10]='B';
    assert(!p1_status_candidate());
    volume[0x10]='A';
    atomic_store(P1_READER,replacement);
    assert(!p1_status_candidate());
    atomic_store(P1_READER,native_read);
    now_ms=0;
    ready_at=1045;
    power_lost=ui_lost=drive_lost=0;
    scenario=which;
    if (scenario==BAD_GEOMETRY) volume[0x3c]=8u;
    freed=singles=0;
    slot.media=P1_IDLE;
    atomic_store(GATE_R,FX_BOOT_GATE_START_OPEN);
    assert(record_boot_event(a,FX_BOOT_APP_READY));
    FxResult result=await_card_or_open(&card,&fd);
    assert(atomic_load(P1_READER)==(scenario==REBIND_ALLOC ? replacement : native_read) && !slot.lease);
    assert(freed==(scenario!=NO_MEMORY && scenario!=BAD_GEOMETRY));
    assert(atomic_load(timing_field(a,TIMING_OPEN))==1200000u);
    uint32_t mode=atomic_load(CTRL_W(a,TIMING_MODE));
    assert(mode==(scenario==HIT ? 11u : 9u));
    if (scenario==HIT) {
        assert(result==FX_OK && now_ms==1200 && fd==7 && slot.media==P1_ACTIVE);
        assert(atomic_load(CTRL_W(a,TIMING_BATCHES))==1u && atomic_load(CTRL_W(a,TIMING_HITS))==2u);
        assert(!fx_card_boot_close(NULL,fd));
        atomic_store(PHASE_R,HANDED_OFF);
        assert(publish_p1_handoff(a,'A') && !p1_slot());
        return;
    }
    assert(fd<0 && slot.media!=P1_ACTIVE);
    if (scenario==CANCEL_ALLOC || scenario==UNPLUG_ALLOC || scenario==DRIVER_ERROR ||
        scenario==REBIND_ALLOC || scenario==SLOT_CHANGE_ALLOC) {
        assert(result==FX_INTERRUPTED && (atomic_load(GATE_R)&FX_BOOT_GATE_ABORT));
    } else if (scenario==UI_ALLOC || scenario==POWER_ALLOC || scenario==PENDING_ALLOC || scenario==HELD_ALLOC) {
        assert(result==FX_EMPTY && now_ms==MOUNT_MS);
    } else {
        assert(result==FX_OK && now_ms==1550);
    }
}
#endif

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
#ifdef FX_BOOT_STABLE_A
    const int cases[]={HIT, NO_MEMORY, BAD_GEOMETRY, MISSING, DRIVER_ERROR, UNPLUG_ALLOC,
                       POWER_ALLOC, UI_ALLOC, DRIVE_ALLOC, CANCEL_ALLOC, REBIND_ALLOC, SLOT_CHANGE_ALLOC,
                       REQUEST_ALLOC, PENDING_ALLOC, HELD_ALLOC};
    for (unsigned i=0;i<sizeof(cases)/sizeof(*cases);++i) status_case(cases[i]);
#endif
    return 0;
}
