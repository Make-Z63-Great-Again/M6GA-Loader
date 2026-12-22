/* Run the C2.01 readiness and cancellation code on a virtual clock. */
#include <assert.h>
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
static unsigned probes, slow=1;
static int on, mapped;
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
    return fake_ms>=(drive=='A'?a_at:b_at);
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
    a_at=b_at=NEVER;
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
    assert(control[5]==FX_BOOT_STAGE_LOADER_READ);
    reset();
    mount_at=1500;
    assert(await_card(&card)==FX_OK && fake_ms==1980);
    /* Event 25 and a ready drive A need only the settle time. */
    reset();
    mount_at=1500; a_at=1400;
    assert(await_card(&card)==FX_OK && fake_ms==1580);
    reset();
    mount_at=1500; a_at=1700;
    assert(await_card(&card)==FX_OK && fake_ms==1780);
    /* A coarse delay service must not stretch the confirmation. */
    reset();
    mount_at=1500; slow=3;
    assert(await_card(&card)==FX_OK && fake_ms>=1940 && fake_ms<2060);
    /* Card B never shortens the wait: a slower card A keeps its priority. */
    reset();
    mount_at=1500; b_at=1400;
    assert(await_card(&card)==FX_OK && fake_ms==1980);
    /* Drive status without event 25 is polled, not sampled once. */
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    a_at=900;
    assert(await_card(&card)==FX_OK && fake_ms==1400 && control[12]==FX_BOOT_MOUNT_READY);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    b_at=0;
    assert(await_card(&card)==FX_OK && fake_ms==500);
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
    return 0;
}
