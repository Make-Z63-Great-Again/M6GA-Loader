/* Run the C2.01 readiness and cancellation code on a virtual clock. */
#include <assert.h>
#include <string.h>
#include "fenestra_text.h"
#define FX_BOOT_PAYLOAD_PATH FX_CARD_PAYLOAD_PATH
#define FX_BOOT_MISSING_ERROR UINT32_C(0x80000010)
#include <stdatomic.h>
#define FX_Z63_ASYNC_BOOT 1
#define FX_BOOT_APP_READY 20u
#define FX_BOOT_CARD_MOUNT 25u
#include "../src/card_boot_native.h"

enum { STARTED=1, SKIPPED, HANDED_OFF, READY, BARRIER_IDLE_MS=15000,
       BARRIER_HARD_MS=30000, MOUNT_MS=10000, MOUNT_CONFIRM_MS=500,
       MOUNT_CONFIRM_FAST_MS=150, MOUNT_POLL_MS=10 };
static _Alignas(8) _Atomic uint32_t control[128];
#define CTRL_W(a, off) ((_Atomic uint32_t *)((a)+(off)))
#define PHASE_R (&control[0])
#define GATE_R (&control[1])
static uint64_t fake_ms, ui_ready, mount_at, a_at, b_at, cancel_at;
static int on, mapped;
static unsigned probes, slow=1;
static uint64_t b_gone, ui_dip, file_at, a_dip, power_dip, insert_at, first_open, volume_dip;
static uint64_t request_change, request_change2;
static unsigned opens[2], first_missing;
static int32_t response[2];
enum { NEVER=1000000 };

static unsigned syncs;
void fx_card_boot_sync_rx(uint8_t *dst,uint32_t bytes) {
    assert(!((uintptr_t)dst & 511u) && bytes);
    ++syncs;
}
static uint32_t direct_read(int32_t fd,void *dst,uint32_t bytes,uint32_t *done) {
    assert(fd==7 && !((uintptr_t)dst & 511u) && bytes==65536u);
    *done=syncs==1u ? 513u : bytes;
    return 0;
}
uint32_t fx_card_boot_read_native(void *ctx,int32_t fd,void *dst,uint32_t bytes,uint32_t *done) {
    (void)ctx;
    assert(fd==7 && ((uintptr_t)dst & 511u) && bytes<=511u);
    *done=bytes;
    return 0;
}

uint64_t fx_card_boot_clock_ms(void *ctx) { (void)ctx; return fake_ms; }
uintptr_t fx_card_boot_active_alias(void) { return (uintptr_t)control; }
int fx_card_boot_alias_matches(uintptr_t a) { return mapped && a==(uintptr_t)control; }
int fx_card_boot_control_ready(void) { return 1; }
static int powered(void) { return on && fake_ms!=power_dip; }
static uint32_t power_word(uintptr_t a) {
    assert(a==(uintptr_t)control);
    control[17]=on ? 1u<<25 : 0u;
    return control[17];
}
static int stock_ui_present(void) { return fake_ms>=ui_ready && fake_ms!=ui_dip; }
static int drive_ready(char drive) {
    assert(on && fake_ms>=ui_ready && (control[13] & (1u<<FX_BOOT_APP_READY)));
    ++probes;
    return drive=='A' ? fake_ms>=a_at && fake_ms!=a_dip : fake_ms>=b_at && fake_ms<b_gone;
}
int32_t fx_card_boot_open(void *ctx,const char *path,uint32_t mode) {
    FxCardBootDrive *d=ctx;
    assert(mode==FX_TEXT_READ && path[0]==d->drive && !strcmp(path+1,&FX_BOOT_PAYLOAD_PATH[1]));
    assert(powered() && stock_ui_present() && !(control[1]&FX_BOOT_GATE_ABORT));
    if (!opens[0] && !opens[1]) first_open=fake_ms;
    assert(control[13] & (1u<<FX_BOOT_APP_READY));
    assert((control[13] & (1u<<FX_BOOT_CARD_MOUNT)) || drive_ready(path[0]));
    unsigned i=(unsigned)(path[0]-'A');
    ++opens[i];
    if (i && fake_ms<file_at) return (int32_t)FX_BOOT_MISSING_ERROR;
    if (first_missing && opens[i]==1) return (int32_t)FX_BOOT_MISSING_ERROR;
    return response[i];
}
#ifdef FX_BOOT_P1
static int removed;
#ifdef FX_BOOT_STABLE_A
static uint64_t busy_until, busy_from;
static uint8_t volume[128]={[0x72]=4};
#define P1_VOLUME volume
static int p1_service(void) {
    return fake_ms>=busy_from && fake_ms<busy_until ? P1_HELD : P1_FREE;
}
static int p1_status_candidate(void) {
    if (p1_service()!=P1_FREE) return P1_BUSY_SAMPLE;
    if (fake_ms==volume_dip) return 0;
    return fake_ms>=request_change && fake_ms<request_change2 ? P1_BUSY_SAMPLE : P1_QUIET_SAMPLE;
}
#endif
static int p1_removed(void) { return removed; }
static int p1_finish_handoff(uintptr_t a,char drive) {
    assert(a==(uintptr_t)control && (drive=='A' || drive=='B'));
    return !removed;
}
static int32_t p1_open(FxCardBootDrive *d,const char *path,int early) {
    if (early && !drive_ready('A')) return -1;
    return fx_card_boot_open(d,path,FX_TEXT_READ);
}
#endif
#ifdef FX_BOOT_TIMING
#include "../src/platform/z63_c201/boot_timing.h"
static void timing_stamp(uintptr_t a,unsigned off) {
    atomic_store(timing_field(a,off),fake_ms*1000u);
}
#endif
#include "../src/platform/z63_c201/boot_lifecycle.h"

static FxResult await_card(FxCardBootDrive *d) {
    int32_t fd;
    FxResult rc=await_card_or_open(d,&fd);
    assert(fd<0);
    return rc;
}

FxResult fx_card_boot_wait_ms(void *ctx, uint32_t ms) {
    (void)ctx;
    fake_ms+=ms*slow;
#ifdef FX_BOOT_P1
    if (fake_ms>=insert_at) {
        assert(!dispatch_boot_event(P1_A_PENDING));
        insert_at=NEVER;
    }
#endif
    if (mount_at && fake_ms>=mount_at) {
        control[13]|=1u<<FX_BOOT_APP_READY;
        assert(!dispatch_boot_event(FX_BOOT_CARD_MOUNT));
        mount_at=0;
    }
    if (cancel_at && fake_ms>=cancel_at) cancel_pending_load();
    return FX_OK;
}

static FxCardBootDrive card;
static int32_t open_rc[2];
static uint32_t rounds;
static void reset(void) {
    for (unsigned i=0;i<sizeof(control)/sizeof(control[0]);++i) control[i]=0;
    control[0]=STARTED;
    control[1]=FX_BOOT_GATE_START_OPEN;
    card=(FxCardBootDrive){.drive='A',.alias=(uintptr_t)control};
    fake_ms=ui_ready=mount_at=cancel_at=probes=0;
    a_at=b_at=b_gone=ui_dip=NEVER;
    a_dip=power_dip=insert_at=first_open=volume_dip=NEVER;
    request_change=request_change2=NEVER;
    file_at=0;
    first_missing=opens[0]=opens[1]=0;
    response[0]=response[1]=(int32_t)FX_BOOT_MISSING_ERROR;
    open_rc[0]=open_rc[1]=-1;
    rounds=0u;
    slow=1;
    on=mapped=1;
}

#ifdef FX_BOOT_STABLE_A
static void status_only(void) {
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    a_at=1045;
    busy_until=busy_from=0;
    response[0]=8;
}

static void stable_a_cases(void) {
    int32_t fd;
    /* A stale quiet lookup cannot bypass a held semaphore. */
    status_only();
    busy_until=1700;
    assert(await_card(&card)==FX_OK && fake_ms==1840 && !opens[0]);
    status_only();
    busy_from=1200; busy_until=1210;
    assert(await_card_or_open(&card,&fd)==FX_OK && first_open==1360);
    status_only();
    busy_until=NEVER; mount_at=1700;
    assert(await_card_or_open(&card,&fd)==FX_OK && first_open==1700);
    status_only();
    busy_until=NEVER; cancel_at=1600;
    assert(await_card(&card)==FX_INTERRUPTED && !opens[0]);
    status_only();
    busy_until=NEVER;
    assert(await_card(&card)==FX_EMPTY && fake_ms==MOUNT_MS && !opens[0]);
    status_only();
    a_at=0; busy_from=500; busy_until=600;
    assert(await_card(&card)==FX_OK && fake_ms==740 && !opens[0]);
    status_only();
    busy_until=NEVER; b_at=0;
    assert(await_card(&card)==FX_OK && fake_ms==500 && !opens[0]);
    /* Model the reported delay, rounded to the worker's next 10 ms poll. */
    status_only();
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && first_open==1200);
    assert(opens[0]==1 && !opens[1] && control[5]==FX_BOOT_STAGE_LOADER_READ);
    assert(control[TIMING_MODE/4]==11u); /* Existing T13/T16 Ports reject mode > 15. */
    assert(atomic_load(timing_field(card.alias,TIMING_OPEN))==1200000u);
    status_only();
    ui_ready=600; power_dip=400;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && first_open==1200);
    /* The T16 observation was at uptime 1173, with the worker at 117.
     * Only the simulated 10 ms sampling grid adds the four extra ms. */
    status_only();
    fake_ms=card.began=card.last=117;
    a_at=1173;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && first_open==1327);
    status_only();
    ui_ready=1045; a_at=0;
    assert(await_card(&card)==FX_OK && fake_ms==1550 && !opens[0]);
    status_only();
    a_at=0;
    assert(await_card(&card)==FX_OK && fake_ms==500 && !opens[0]);
    assert(open_boot(&card,NULL,NULL)==8 && first_open==500);
    /* Leave the whole early-start window on the stock policy. In a
     * long-directory boot a late mount can interrupt a speculative read. */
    for (unsigned early=10;early<500;early+=10) {
        status_only();
        a_at=early;
        assert(await_card(&card)==FX_OK && fake_ms==early+500u && !opens[0]);
        assert(open_boot(&card,NULL,NULL)==8 && first_open==early+500u);
    }
    status_only();
    a_at=500;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && first_open==650);
    status_only();
    a_at=220; mount_at=570;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && first_open==570);
    status_only();
    b_at=0; response[1]=9;
    assert(await_card(&card)==FX_OK && fake_ms==500 && !opens[0] && !opens[1]);
    assert(open_boot(&card,NULL,NULL)==9 && first_open==500);
    status_only();
    b_at=a_at; response[1]=9;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && !opens[1]);
    status_only();
    first_missing=1;
    assert(await_card(&card)==FX_OK && fake_ms==1550 && first_open==1200 && opens[0]==1);
    assert(open_boot(&card,NULL,NULL)==8 && opens[0]==2);
    assert(control[TIMING_MODE/4]==9u);
    assert(atomic_load(timing_field(card.alias,TIMING_OPEN))==1550000u);
    /* A speculative miss must not consume a subsequent real mount. */
    status_only();
    first_missing=1; mount_at=1250;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && fake_ms==1250 && opens[0]==2);
    assert(control[TIMING_MODE/4]==(TIMING_EARLY_TRIED|TIMING_EARLY_OK));
    assert(atomic_load(timing_field(card.alias,TIMING_OPEN))==1250000u);
    status_only();
    response[0]=-1; b_at=a_at; response[1]=9;
    assert(await_card(&card)==FX_OK && fake_ms==1550 && opens[0]==1 && !opens[1]);
    assert(open_boot(&card,NULL,NULL)==9 && opens[0]==2 && opens[1]==1);
    status_only();
    control[13]|=1u<<POWER_DOWN_CANCEL;
    assert(await_card(&card)==FX_OK && fake_ms==1550 && !opens[0]);
    status_only();
    a_dip=1150;
    assert(await_card(&card)==FX_OK && fake_ms==1550 && !opens[0]);
    /* A sequence of stock filesystem requests can be followed by a
     * mount while our own BOOT read is still in progress. */
    status_only();
    request_change=1090; request_change2=1290; mount_at=1390;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && first_open==1390);
    status_only();
    request_change=1090; request_change2=1400;
    assert(await_card(&card)==FX_OK && fake_ms==1550 && !opens[0]);
    status_only();
    request_change=1160;
    assert(await_card(&card)==FX_OK && fake_ms==1550 && !opens[0]);
    /* A stalled request can hold a single opcode indefinitely. Grant a
     * fresh full quiet window after a completed sample, even after a dip. */
    status_only();
    request_change=0; request_change2=1230;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && first_open==1380);
    status_only();
    request_change=1200; request_change2=1210;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && first_open==1360);
    status_only();
    request_change=0; request_change2=1410;
    assert(await_card(&card)==FX_OK && !opens[0] && fake_ms==1550);
    status_only();
    request_change=0; mount_at=1310;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && first_open==1310);
    status_only();
    volume_dip=1150;
    assert(await_card(&card)==FX_OK && fake_ms==1550 && !opens[0]);
    status_only();
    slow=12;
    assert(await_card(&card)==FX_OK && fake_ms>=1550 && !opens[0]);
    status_only();
    insert_at=1150;
    assert(await_card(&card)==FX_EMPTY && fake_ms==MOUNT_MS && !opens[0]);
    status_only();
    insert_at=1150; mount_at=1900;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && first_open==1900);
    status_only();
    mount_at=1100;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && first_open==1100);
    status_only();
    cancel_at=1200;
    assert(await_card(&card)==FX_INTERRUPTED && !opens[0] && !opens[1]);
    status_only();
    ui_dip=1190;
    assert(await_card(&card)==FX_OK && !opens[0] && fake_ms==1700);
    status_only();
    power_dip=1190;
    assert(await_card(&card)==FX_OK && !opens[0] && fake_ms==1700);
    status_only();
    a_at=MOUNT_MS-MOUNT_CONFIRM_MS;
    assert(await_card_or_open(&card,&fd)==FX_OK && first_open==9650);
    status_only();
    a_at=MOUNT_MS-MOUNT_CONFIRM_MS+MOUNT_POLL_MS;
    assert(await_card(&card)==FX_EMPTY && fake_ms==MOUNT_MS && !opens[0]);
    status_only();
    a_at=9700; mount_at=9820;
    assert(await_card_or_open(&card,&fd)==FX_OK && first_open==9820);
    status_only();
    a_at=9860;
    assert(await_card(&card)==FX_EMPTY && !opens[0] && !opens[1]);
}
#endif

int main(void) {
#ifdef FX_BOOT_STABLE_A
    stable_a_cases();
#endif
    /* A 513-byte short read needs just 511 bounced bytes before direct I/O resumes. */
    static _Alignas(512) uint8_t buf[65536+1024];
    uint32_t n;
    assert(!fx_card_boot_read_chunk(direct_read,7,buf,65536,&n) && n==513 && syncs==2);
    assert(!fx_card_boot_read_chunk(direct_read,7,buf+513,65536,&n) && n==511 && syncs==2);
    assert(!fx_card_boot_read_chunk(direct_read,7,buf+1024,65536,&n) && n==65536 && syncs==4);
    assert(!fx_card_boot_read_chunk(direct_read,7,buf+513,9,&n) && n==9 && syncs==4);

#ifdef FX_BOOT_P1
    static _Alignas(8) uint32_t src[19], dst[19];
    for (unsigned i=0; i<19; ++i) src[i]=i+1;
    for (n=0; n<=18; ++n) {
        memset(dst,0xff,sizeof(dst));
        fx_card_boot_init_pie(dst,src+1,n*4,18*4);
        for (unsigned i=0; i<18; ++i) assert(dst[i]==(i<n ? src[i+1] : 0));
        assert(dst[18]==UINT32_MAX);
    }
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    removed=1;
    assert(!publish_p1_handoff(card.alias,'A'));
    assert(!control[4] && (control[1]&FX_BOOT_GATE_ABORT) && !(control[1]&FX_BOOT_GATE_APP_READY));
    removed=0;
    assert(!publish_p1_handoff(card.alias,'B'));
    assert(!control[4] && !(control[1]&FX_BOOT_GATE_APP_READY));
    control[1]=FX_BOOT_GATE_START_OPEN;
    assert(publish_p1_handoff(card.alias,'B'));
    assert(control[4]==(FX_BOOT_DRIVE_MAGIC|'B') && (control[1]&FX_BOOT_GATE_APP_READY));
    int32_t fd;
    /* A new insertion invalidates even a previously complete mount. */
    reset();
    control[0]=0;
    assert(!record_boot_event(card.alias,FX_BOOT_CARD_MOUNT));
    assert(!record_boot_event(card.alias,P1_A_PENDING));
    assert(record_boot_event(card.alias,FX_BOOT_APP_READY));
    control[0]=STARTED;
    a_at=0; mount_at=640; response[0]=8;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && fake_ms==640);
    assert(!other_slot_event(FX_BOOT_CARD_MOUNT,1));
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    assert(!dispatch_boot_event(FX_BOOT_CARD_MOUNT) && control[14]);
    assert(!dispatch_boot_event(P1_A_PENDING));
    assert(!control[14]);
    assert(other_slot_event(FX_BOOT_CARD_MOUNT,1) && !other_slot_event(FX_BOOT_CARD_MOUNT,0));
    assert(open_boot(&card,open_rc,&rounds)<0 && !opens[0] && !opens[1]);
    a_at=0; response[0]=8; cancel_at=720;
    assert(await_card(&card)==FX_INTERRUPTED && !opens[0] && !opens[1]);
    reset();
    assert(!other_slot_event(FX_BOOT_CARD_MOUNT,1) && other_slot_event(P1_A_PENDING,1));
    /* Poll more frequently only during the first half second of pending A. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    assert(!dispatch_boot_event(P1_A_PENDING));
    a_at=0; mount_at=244; response[0]=8;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && fake_ms==244);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    assert(!dispatch_boot_event(P1_A_PENDING));
    a_at=0; mount_at=504; response[0]=8;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && fake_ms==510);
    /* A status may precede the actual mount by more than 500 ms. */
    reset();
    control[0]=0;
    assert(dispatch_boot_event(P1_A_PENDING));
    assert(!record_boot_event(card.alias,P1_A_PENDING) && !probes);
    assert(record_boot_event(card.alias,FX_BOOT_APP_READY));
    control[0]=STARTED;
    a_at=240; mount_at=1120; response[0]=8;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && fake_ms==1120 && opens[0]==1);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    assert(!dispatch_boot_event(P1_A_PENDING));
    a_at=0; response[0]=8; cancel_at=720;
    assert(await_card(&card)==FX_INTERRUPTED && !opens[0] && !opens[1]);
    /* A missing completion must time out without probing the filesystem. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    assert(!dispatch_boot_event(P1_A_PENDING));
    a_at=0; response[0]=8;
    assert(await_card(&card)==FX_EMPTY && fake_ms==MOUNT_MS && !opens[0] && !opens[1]);
    assert(!dispatch_boot_event(FX_BOOT_CARD_MOUNT) && control[14]);
    assert(retry_late_mount(card.alias));
    card.began=card.last=fake_ms;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && opens[0]==1);
    /* APP_READY may launch the worker before CardMountComplete. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    a_at=mount_at=240; response[0]=8;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && fake_ms==240);
    assert(opens[0]==1 && !opens[1] && control[5]==FX_BOOT_STAGE_LOADER_READ);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    a_at=mount_at=240; response[1]=9;
    assert(await_card(&card)==FX_OK && fake_ms==390 && opens[0]==1 && !opens[1]);
    assert(open_boot(&card,open_rc,&rounds)==9 && opens[0]==2 && opens[1]==1);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    a_at=mount_at=9990; response[0]=8;
    assert(await_card(&card)==FX_EMPTY && control[14] && !opens[0]);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    latch_mount(card.alias);
    a_at=b_at=0; response[0]=8; response[1]=9;
    assert(await_card_or_open(&card,&fd)==FX_OK && fd==8 && !fake_ms);
    assert(opens[0]==1 && !opens[1] && control[5]==FX_BOOT_STAGE_LOADER_READ);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    latch_mount(card.alias);
    a_at=b_at=0; response[1]=9;
    assert(await_card(&card)==FX_OK && fake_ms==150 && opens[0]==1 && !opens[1]);
    assert(open_boot(&card,open_rc,&rounds)==9 && opens[0]==2 && opens[1]==1);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    latch_mount(card.alias);
    a_at=0; response[0]=8; ui_ready=20;
    assert(await_card(&card)==FX_OK && fake_ms==170 && !opens[0]);
#endif

    /* A mount alone cannot release Fenestra's deferred APP_READY work. */
    reset();
    assert(!record_boot_event(card.alias,FX_BOOT_CARD_MOUNT));
    assert(control[12]==FX_BOOT_MOUNT_READY);
    publish_app_ready(card.alias);
    assert(control[1]==FX_BOOT_GATE_START_OPEN);
    assert(await_card(&card)==FX_EMPTY && !probes && !opens[0] && !opens[1]);
    card.began=card.last=fake_ms;
    assert(record_boot_event(card.alias,FX_BOOT_APP_READY));
    assert(await_card(&card)==FX_OK && fake_ms==MOUNT_MS+MOUNT_CONFIRM_FAST_MS);
    control[1]|=FX_BOOT_GATE_ATTACHED;
    publish_app_ready(card.alias);
    publish_app_ready(card.alias);
    assert(control[1]==(FX_BOOT_GATE_START_OPEN|FX_BOOT_GATE_ATTACHED|8192u));

    /* USB charging can deliver APP_READY before power, then only cancel-down. */
    reset();
    control[0]=control[1]=0;
    assert(!dispatch_boot_event(16u));
    on=0;
    assert(dispatch_boot_event(FX_BOOT_APP_READY));
    assert(!record_boot_event(card.alias,FX_BOOT_APP_READY));
    assert(!probes && !opens[0] && !opens[1]);
    assert(!dispatch_boot_event(16u));
    on=1;
    mapped=0;
    assert(!dispatch_boot_event(16u));
    mapped=1;
    control[1]=FX_BOOT_GATE_ABORT;
    assert(!dispatch_boot_event(16u));
    control[1]=0;
    assert(dispatch_boot_event(16u));
    assert(record_boot_event(card.alias,16u));
    control[0]=STARTED;
    assert(!dispatch_boot_event(16u));
    b_at=0; response[1]=17;
    assert(await_card(&card)==FX_OK && fake_ms==500);
    assert(open_boot(&card,open_rc,&rounds)==17 && !opens[0] && opens[1]==1);
    control[0]=READY;
    assert(!dispatch_boot_event(16u));

    /* An empty boot must not turn repeated USB notifications into more I/O. */
    reset();
    control[0]=control[1]=0;
    on=0;
    assert(!record_boot_event(card.alias,FX_BOOT_APP_READY));
    on=1;
    assert(dispatch_boot_event(16u) && record_boot_event(card.alias,16u));
    control[0]=STARTED;
    control[1]=FX_BOOT_GATE_START_OPEN;
    assert(!dispatch_boot_event(FX_BOOT_CARD_MOUNT));
    assert(!dispatch_boot_event(FX_BOOT_CARD_MOUNT));
    b_at=0;
    assert(await_card(&card)==FX_OK);
    assert(open_boot(&card,open_rc,&rounds)<0 && opens[0] && opens[1]);
    control[1]=0;
    assert(!retry_late_mount(card.alias));
    assert(!control[0] && !control[12] && !(control[13]&(1u<<FX_BOOT_CARD_MOUNT)));
    for (unsigned i=0;i<32u;++i) assert(!dispatch_boot_event(16u));
    on=0;
    assert(dispatch_boot_event(FX_BOOT_APP_READY));
    assert(!record_boot_event(card.alias,FX_BOOT_APP_READY));
    on=1;
    assert(dispatch_boot_event(16u) && record_boot_event(card.alias,16u));
    assert(!dispatch_boot_event(16u));
    control[0]=STARTED;
    control[1]=FX_BOOT_GATE_START_OPEN;
    card.began=card.last=fake_ms;
    unsigned before=opens[0];
    response[1]=17;
    assert(await_card(&card)==FX_OK && fake_ms==card.began+500);
    assert(open_boot(&card,open_rc,&rounds)==17 && opens[0]==before);

    /* A power drop while polling can be retried once power returns. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    control[1]=0;
    on=0;
    assert(!retry_late_mount(card.alias));
    assert(!dispatch_boot_event(16u));
    on=1;
    assert(dispatch_boot_event(16u) && record_boot_event(card.alias,16u));
    assert(!dispatch_boot_event(16u));
    assert(dispatch_boot_event(FX_BOOT_CARD_MOUNT));
    assert(record_boot_event(card.alias,FX_BOOT_CARD_MOUNT));

    /* A late mount during startup is for the existing worker. */
    reset();
    assert(!dispatch_boot_event(FX_BOOT_CARD_MOUNT));
    assert(control[12]==FX_BOOT_MOUNT_READY && control[14]);
    control[13]|=1u<<FX_BOOT_APP_READY;
    control[0]=READY;
    cancel_pending_load();
    on=0;
    assert(!dispatch_boot_event(16u) && control[16]);
    on=1;
    assert(dispatch_boot_event(16u));
    assert(!control[0] && !control[1] && !control[12] && !control[14] && !control[16]);
    assert(control[13]==(1u<<FX_BOOT_APP_READY));
    assert(record_boot_event(card.alias,16u));

    /* A fresh mount after shutdown must wait for a fresh APP_READY. */
    control[0]=SKIPPED;
    cancel_pending_load();
    assert(dispatch_boot_event(FX_BOOT_CARD_MOUNT));
    assert(!record_boot_event(card.alias,FX_BOOT_CARD_MOUNT));
    assert(!dispatch_boot_event(16u));
    assert(dispatch_boot_event(FX_BOOT_APP_READY));
    assert(record_boot_event(card.alias,FX_BOOT_APP_READY));

    /* An idle shutdown invalidates APP_READY even if a later cancel is powered. */
    reset();
    control[0]=control[1]=0;
    on=0;
    assert(!record_boot_event(card.alias,FX_BOOT_APP_READY));
    on=1;
    cancel_pending_load();
    assert(!dispatch_boot_event(16u));
    assert(!record_boot_event(card.alias,FX_BOOT_CARD_MOUNT));
    assert(!dispatch_boot_event(16u));
    assert(!probes && !opens[0] && !opens[1]);

    /* A latched mount cannot consume the UI stability window. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    control[12]=FX_BOOT_MOUNT_READY;
    ui_ready=1600;
    assert(await_card(&card)==FX_OK && fake_ms==2100);
    assert(!control[5]);

    /* UI dip resets both the 150 ms CARD_MOUNT window and the 500 ms APP_READY window. */
    reset();
    mount_at=100; a_at=0; ui_ready=1000; ui_dip=1080;
    assert(await_card(&card)==FX_OK && fake_ms==1240);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY; a_at=0; ui_ready=1000; ui_dip=1080;
    assert(await_card(&card)==FX_OK && fake_ms==1590);

    /* Late UI still gets full confirm inside the 10 s MOUNT_MS budget. */
    reset();
    mount_at=100; a_at=0; ui_ready=9400;
    assert(await_card(&card)==FX_OK && fake_ms==9550);

    /* UI after 9980 ms times out at 10 s without opening any drive. */
    reset();
    mount_at=100; a_at=0; ui_ready=9980;
    assert(await_card(&card)==FX_EMPTY && !opens[0] && !opens[1] && fake_ms==10000);

    /* CARD_MOUNT (event 25) at 1500 ms uses the 150 ms fast confirm window. */
    reset();
    mount_at=1500;
    assert(await_card(&card)==FX_OK && fake_ms==1650 && !probes);
    reset();
    mount_at=1500; a_at=1400;
    assert(await_card(&card)==FX_OK && fake_ms==1650);
    reset();
    mount_at=1500; b_at=1400;
    assert(await_card(&card)==FX_OK && fake_ms==1650);

    /* Coarse delay service must not stretch the confirmation excessively. */
    reset();
    mount_at=1500; slow=3;
    assert(await_card(&card)==FX_OK && fake_ms>=1620 && fake_ms<1710);

    /* APP_READY alone polls drive_ready, never opens unready drive, waits 500 ms. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    b_at=0;
    assert(await_card(&card)==FX_OK && fake_ms==500 && probes==2);
    b_gone=fake_ms;
    assert(open_boot(&card,open_rc,&rounds)<0 && !opens[0] && !opens[1] && fake_ms>=10000 && fake_ms<=10250);
    assert(rounds>=35u);

    /* Drive status without event 25 is polled until ready, then waits 500 ms. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    a_at=900;
    assert(await_card(&card)==FX_OK && fake_ms==1400 && control[12]==FX_BOOT_MOUNT_READY);

    /* A late real mount can shorten, but never extend, an active confirmation. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY; a_at=0; mount_at=100;
    assert(await_card(&card)==FX_OK && fake_ms==250);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY; a_at=0; mount_at=450;
    assert(await_card(&card)==FX_OK && fake_ms==500);

    /* A mount too late to settle must survive the worker's return to idle. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY; mount_at=9990;
    assert(await_card(&card)==FX_EMPTY && fake_ms==10000 && control[14]);
    control[1]=0;
    assert(retry_late_mount(card.alias));
    assert(control[0]==STARTED && control[1]==FX_BOOT_GATE_START_OPEN);
    assert(control[12]==FX_BOOT_MOUNT_READY && (control[13] & (1u<<FX_BOOT_CARD_MOUNT)));
    card.began=card.last=fake_ms;
    assert(await_card(&card)==FX_OK && fake_ms==10150);

    /* No card: APP_READY polls for 10 s, idle wait makes no drive query. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    assert(await_card(&card)==FX_EMPTY && probes && fake_ms==10000);
    reset();
    assert(await_card(&card)==FX_EMPTY && !probes && fake_ms==10000);

    /* Power loss during await_card returns FX_EMPTY with no opens. */
    reset();
    control[12]=1; on=0;
    assert(await_card(&card)==FX_EMPTY && !probes && !control[5]);

    /* Shutdown cancellation during await_card aborts immediately. */
    reset();
    cancel_at=400; control[12]=1;
    assert(await_card(&card)==FX_INTERRUPTED && !control[5]);

    /* Shutdown preserves COMMITTING/COMMITTED while closing the start window. */
    reset();
    control[0]=HANDED_OFF;
    control[1]|=FX_BOOT_GATE_COMMITTING;
    cancel_pending_load();
    assert(control[1]==(FX_BOOT_GATE_START_OPEN|FX_BOOT_GATE_START_CLOSED|
                        FX_BOOT_GATE_COMMITTING|FX_BOOT_GATE_ABORT));
    assert(control[16]==1u);
    assert(!fx_boot_start_window_open(control[1]));

    reset();
    control[0]=STARTED;
    cancel_pending_load();
    assert(control[1]==(FX_BOOT_GATE_START_OPEN|FX_BOOT_GATE_START_CLOSED|FX_BOOT_GATE_ABORT));
    assert(control[16]==1u);

    /* After an empty wait the Loader is idle: shutdown must leave no ABORT or seen_shutdown. */
    reset();
    control[0]=0;
    control[12]=FX_BOOT_MOUNT_READY;
    control[13]=(1u<<FX_BOOT_APP_READY)|(1u<<FX_BOOT_CARD_MOUNT);
    cancel_pending_load();
    assert(control[1]==FX_BOOT_GATE_START_OPEN && control[16]==0u);
    assert(!control[12] && !control[13]);
    reset();
    mapped=0;
    cancel_pending_load();
    assert(control[1]==FX_BOOT_GATE_START_OPEN && control[16]==0u);
    /* READY/SKIPPED record seen_shutdown without touching gate bits. */
    reset();
    control[0]=READY;
    cancel_pending_load();
    assert(control[1]==FX_BOOT_GATE_START_OPEN && control[16]==1u);
    reset();
    control[0]=SKIPPED;
    cancel_pending_load();
    assert(control[1]==FX_BOOT_GATE_START_OPEN && control[16]==1u);

    /* Deadlines: 15000 ms idle, 30000 ms hard, polls refresh idle lease. */
    reset();
    fake_ms=14999; control[12]=1;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_READY);
    fake_ms=15000;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_FAILED);
    assert(control[1]&FX_BOOT_GATE_BARRIER_EXPIRED);
    reset();
    fake_ms=29999; card.last=29000; control[12]=1;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_READY);
    ++fake_ms;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_FAILED);
    assert(control[1]&FX_BOOT_GATE_ABORT);
    reset();
    control[0]=HANDED_OFF; control[12]=1;
    fake_ms=14000;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_READY);
    fake_ms=28000;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_READY);
    fake_ms=30000;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_FAILED);

    /* Slow SD cold boot: BOOT.BIN not readable until 3500 ms and 7500 ms. */
    reset();
    mount_at=100; file_at=3500; response[1]=17;
    assert(await_card(&card)==FX_OK && fake_ms==250);
    assert(open_boot(&card,open_rc,&rounds)==17 && card.drive=='B');
    assert(open_rc[1]==17 && fake_ms==3550 && rounds==17u);
    assert(control[5]==FX_BOOT_STAGE_LOADER_READ);

    reset();
    mount_at=100; file_at=7500; response[1]=19;
    assert(await_card(&card)==FX_OK && fake_ms==250);
    assert(open_boot(&card,open_rc,&rounds)==19 && card.drive=='B');
    assert(open_rc[1]==19 && fake_ms==7550 && rounds==33u);
    assert(control[5]==FX_BOOT_STAGE_LOADER_READ);

    /* Real mount probes A then B even when drive_ready lags on both; 50 ms stepped retry. */
    reset();
    mount_at=100; response[1]=17; first_missing=1;
    assert(await_card(&card)==FX_OK && fake_ms==250);
    assert(open_boot(&card,open_rc,&rounds)==17 && opens[0]==2 && opens[1]==2 && fake_ms==300 && rounds==2u);

    /* Dual card A preferred over B. */
    reset();
    mount_at=100; a_at=b_at=0; response[0]=8; response[1]=9;
    assert(await_card(&card)==FX_OK && open_boot(&card,open_rc,&rounds)==8);
    assert(card.drive=='A' && opens[0]==1 && !opens[1] && open_rc[0]==8 && open_rc[1]==-1);

    /* Empty card polls until MOUNT_MS (10000 ms), returns -1, leaves stage clear. */
    reset();
    mount_at=100; a_at=0;
    assert(await_card(&card)==FX_OK && fake_ms==250);
    assert(open_boot(&card,open_rc,&rounds)<0 && fake_ms>=10000 && !control[5]);
    assert(opens[0]==rounds && opens[1]==rounds && open_rc[0]==(int32_t)FX_BOOT_MISSING_ERROR);

    /* Power loss during open_boot stops immediately without opening. */
    reset();
    mount_at=100; a_at=0;
    assert(await_card(&card)==FX_OK);
    on=0;
    assert(open_boot(&card,open_rc,&rounds)<0 && !opens[0] && !opens[1]);

    /* Shutdown cancellation during open_boot aborts immediately. */
    reset();
    mount_at=100; a_at=0; response[0]=-1; cancel_at=280;
    assert(await_card(&card)==FX_OK && open_boot(&card,open_rc,&rounds)<0 && opens[0]==1);
    assert(control[1]&FX_BOOT_GATE_ABORT);
    return 0;
}
