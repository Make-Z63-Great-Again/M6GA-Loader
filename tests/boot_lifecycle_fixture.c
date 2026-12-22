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

enum { STARTED=1, SKIPPED, HANDED_OFF, READY, BARRIER_IDLE_MS=10000,
       BARRIER_HARD_MS=30000, MOUNT_MS=5000, MOUNT_CONFIRM_MS=500, MOUNT_SETTLE_MS=100, MOUNT_POLL_MS=20 };
static _Atomic uint32_t control[16];
#define CTRL_W(a, off) ((_Atomic uint32_t *)((a)+(off)))
#define PHASE_R (&control[0])
#define GATE_R (&control[1])
static uint64_t fake_ms, ui_ready, mount_at, a_at, b_at, cancel_at;
static int on, mapped;
static unsigned probes, slow=1, detects;
static uint64_t cf_at, b_gone;
static unsigned opens[2];
static int32_t response[2];
static uint64_t sd_at;
static int slot_absent(char drive) {
    if (drive=='B') return fake_ms<sd_at;
    assert(on && fake_ms>=ui_ready && control[13]);
    ++detects;
    return fake_ms<cf_at;
}
enum { NEVER=1000000 };

uint64_t fx_card_boot_clock_ms(void *ctx) { (void)ctx; return fake_ms; }
uintptr_t fx_card_boot_active_alias(void) { return (uintptr_t)control; }
int fx_card_boot_alias_matches(uintptr_t a) { return mapped && a==(uintptr_t)control; }
int fx_card_boot_control_ready(void) { return 1; }
static int powered(void) { return on; }
static int stock_ui_present(void) { return fake_ms>=ui_ready; }
static int drive_ready(char drive) {
    assert(on && fake_ms>=ui_ready &&
           (control[13] & ((1u<<FX_BOOT_APP_READY)|(1u<<FX_BOOT_CARD_MOUNT))));
    ++probes;
    return drive=='A' ? fake_ms>=a_at : fake_ms>=b_at && fake_ms<b_gone;
}
int32_t fx_card_boot_open(void *ctx,const char *path,uint32_t mode) {
    FxCardBootDrive *d=ctx;
    assert(mode==FX_TEXT_READ && path[0]==d->drive && !strcmp(path+1,&FX_BOOT_PAYLOAD_PATH[1]));
    assert(drive_ready(path[0]));
    unsigned i=(unsigned)(path[0]-'A');
    ++opens[i];
    return response[i];
}
#include "../src/platform/z63_c201/boot_lifecycle.h"

FxResult fx_card_boot_wait_ms(void *ctx, uint32_t ms) {
    (void)ctx;
    fake_ms+=ms*slow;
    if (mount_at && fake_ms>=mount_at) {
        control[12]=FX_BOOT_MOUNT_READY;
        control[13]|=1u<<FX_BOOT_CARD_MOUNT;
    }
    if (cancel_at && fake_ms>=cancel_at) cancel_pending_load();
    return FX_OK;
}

static FxCardBootDrive card;
static void reset(void) {
    for (unsigned i=0;i<16;++i) control[i]=0;
    control[0]=STARTED;
    control[1]=FX_BOOT_GATE_START_OPEN;
    card=(FxCardBootDrive){.drive='A',.alias=(uintptr_t)control};
    fake_ms=ui_ready=mount_at=cancel_at=probes=0;
    a_at=b_at=b_gone=NEVER;
    cf_at=detects=0;
    sd_at=NEVER;
    opens[0]=opens[1]=0;
    response[0]=response[1]=(int32_t)FX_BOOT_MISSING_ERROR;
    slow=1;
    on=mapped=1;
}

int main(void) {
    /* Waits run from the last poll without the evidence, so up to 20 ms early.
     * Event 25 alone keeps the full confirmation. */
    reset();
    control[12]=FX_BOOT_MOUNT_READY;
    ui_ready=1600;
    assert(await_card(&card)==FX_OK && fake_ms==1600);
    assert(!control[5]);
    reset();
    mount_at=1500;
    assert(await_card(&card)==FX_OK && fake_ms==1980);
    /* APP_READY alone must not re-poll a confirmed drive while settling. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    b_at=sd_at=0; cf_at=NEVER;
    assert(await_card(&card)==FX_OK && fake_ms==500 && probes==2 && !detects);
    b_gone=fake_ms; sd_at=NEVER;
    assert(open_boot(&card)<0 && !opens[0] && !opens[1]);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    b_at=sd_at=0; cf_at=NEVER; mount_at=160;
    assert(await_card(&card)==FX_OK && fake_ms==260 && detects==6);
    /* Event 25 and a ready drive A need only the settle time. */
    reset();
    mount_at=1500; a_at=1400;
    assert(await_card(&card)==FX_OK && fake_ms==1600 && !detects);
    reset();
    mount_at=1500; a_at=1700;
    assert(await_card(&card)==FX_OK && fake_ms==1800 && !detects);
    /* A coarse delay service must not stretch the confirmation. */
    reset();
    mount_at=1500; slow=3;
    assert(await_card(&card)==FX_OK && fake_ms>=1940 && fake_ms<2060);
    /* SD only, with continuous empty-slot evidence for 100 ms. */
    reset();
    mount_at=1500; b_at=1400; cf_at=NEVER;
    assert(await_card(&card)==FX_OK && fake_ms==1600 && detects==6);
    reset();
    mount_at=1500; b_at=1740; cf_at=NEVER;
    assert(await_card(&card)==FX_OK && fake_ms==1840);
    /* CFB present or unknown: keep the original fallback window. */
    reset();
    mount_at=1500; b_at=1400;
    assert(await_card(&card)==FX_OK && fake_ms==1980 && detects);
    /* CFB appears while the SD fast path is settling. Wait for A. */
    reset();
    mount_at=1500; b_at=1400; cf_at=1560; a_at=1740;
    assert(await_card(&card)==FX_OK && fake_ms==1840);
    reset();
    mount_at=1500; b_at=a_at=1400;
    assert(await_card(&card)==FX_OK && fake_ms==1600 && !detects);
    /* Loss of B cancels early entry. No bypass of power or cancellation. */
    reset();
    mount_at=1500; b_at=1400; b_gone=1580; cf_at=NEVER;
    assert(await_card(&card)==FX_OK && fake_ms==1980);
    reset();
    mount_at=1500; b_at=1400; cf_at=NEVER; cancel_at=1580;
    assert(await_card(&card)==FX_INTERRUPTED && !control[5]);
    reset();
    mount_at=1500; b_at=1400; cf_at=NEVER; slow=6;
    assert(await_card(&card)==FX_OK && detects>=2 && fake_ms==1680);
    /* Drive status without event 25 is polled, not sampled once. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    a_at=900;
    assert(await_card(&card)==FX_OK && fake_ms==1400 && control[12]==FX_BOOT_MOUNT_READY);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    b_at=0; cf_at=NEVER;
    assert(await_card(&card)==FX_OK && fake_ms==500 && !detects);
    /* No card. No query is allowed before an application or mount event. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    assert(await_card(&card)==FX_EMPTY && probes && fake_ms==5000);
    reset();
    assert(await_card(&card)==FX_EMPTY && !probes && fake_ms==5000);
    reset();
    control[12]=1; on=0;
    assert(await_card(&card)==FX_TIMEOUT && !probes && !control[5]);
    reset();
    cancel_at=400; control[12]=1;
    assert(await_card(&card)==FX_INTERRUPTED && !control[5]);
    reset();
    control[0]=HANDED_OFF;
    control[1]|=FX_BOOT_GATE_COMMITTING;
    cancel_pending_load();
    assert(control[1]==(FX_BOOT_GATE_START_OPEN|FX_BOOT_GATE_START_CLOSED|
                        FX_BOOT_GATE_COMMITTING|FX_BOOT_GATE_ABORT));
    assert(!fx_boot_start_window_open(control[1]));
    /* After an empty wait the Loader is idle: shutdown must leave no ABORT. */
    reset();
    control[0]=0;
    cancel_pending_load();
    assert(control[1]==FX_BOOT_GATE_START_OPEN);
    reset();
    mapped=0;
    cancel_pending_load();
    assert(control[1]==FX_BOOT_GATE_START_OPEN);
    reset();
    control[0]=READY;
    cancel_pending_load();
    assert(control[1]==FX_BOOT_GATE_START_OPEN);
    reset();
    fake_ms=10000;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_FAILED);
    assert(control[1]&FX_BOOT_GATE_BARRIER_EXPIRED);
    reset();
    fake_ms=29999; card.last=29000; control[12]=1;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_READY);
    ++fake_ms;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_FAILED);
    assert(control[1]&FX_BOOT_GATE_ABORT);
    /* A payload that polls restarts the idle limit, never the hard one. */
    reset();
    control[0]=HANDED_OFF; control[12]=1;
    fake_ms=9000;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_READY);
    fake_ms=18000;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_READY);
    fake_ms=28000;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_FAILED);
    reset();
    control[0]=HANDED_OFF; control[12]=1; card.last=29000;
    fake_ms=30000;
    assert(worker_mount_state(&card)==FX_CARD_MOUNT_FAILED);
    /* File opens must use the ready drive, not the previous latch. */
    reset();
    mount_at=1500; b_at=sd_at=1400; cf_at=NEVER;
    response[1]=17;
    assert(await_card(&card)==FX_OK && open_boot(&card)==17 && fake_ms==1600);
    assert(!opens[0] && opens[1]==1 && card.drive=='B');
    assert(control[5]==FX_BOOT_STAGE_LOADER_READ);
    reset();
    mount_at=100; a_at=0;
    assert(await_card(&card)==FX_OK && open_boot(&card)<0 && fake_ms==200);
    assert(opens[0]==1 && !opens[1] && !control[5]);
    reset();
    mount_at=100; a_at=b_at=sd_at=0;
    response[0]=8; response[1]=9;
    assert(await_card(&card)==FX_OK && open_boot(&card)==8 && !opens[1]);
    reset();
    mount_at=100; a_at=b_at=sd_at=0;
    response[1]=9;
    assert(await_card(&card)==FX_OK && open_boot(&card)==9 && fake_ms==200);
    assert(opens[0]==1 && opens[1]==1);
    reset();
    mount_at=100; a_at=0; sd_at=0; b_at=750; response[1]=9;
    assert(await_card(&card)==FX_OK && open_boot(&card)==9 && fake_ms==800);
    assert(opens[1]==1);
    reset();
    mount_at=100; a_at=0; response[0]=-1;
    assert(await_card(&card)==FX_OK && open_boot(&card)<0 && fake_ms==1200);
    assert(opens[0]==6 && !opens[1]);
    reset();
    mount_at=100; a_at=0; response[0]=-1; cancel_at=330;
    assert(await_card(&card)==FX_OK && open_boot(&card)<0 && opens[0]==1);
    assert(control[1]&FX_BOOT_GATE_ABORT);
    return 0;
}
