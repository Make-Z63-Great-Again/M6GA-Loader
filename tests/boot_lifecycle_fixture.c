/* Run the C2.01 readiness and cancellation code on a virtual clock. */
#include <assert.h>
#include <stdatomic.h>
#define FX_Z63_ASYNC_BOOT 1
#define FX_BOOT_APP_READY 20u
#include "../src/card_boot_native.h"

enum { STARTED=1, SKIPPED, HANDED_OFF, READY, BARRIER_IDLE_MS=10000,
       BARRIER_HARD_MS=30000, MOUNT_MS=5000, MOUNT_CONFIRM_MS=500 };
static _Atomic uint32_t control[16];
#define CTRL_W(a, off) ((_Atomic uint32_t *)((a)+(off)))
#define PHASE_R (&control[0])
#define GATE_R (&control[1])
static uint64_t fake_ms, ui_ready, mount_at, cancel_at;
static unsigned probes;
static int on, mapped;
static char available;

uint64_t fx_card_boot_clock_ms(void *ctx) { (void)ctx; return fake_ms; }
uintptr_t fx_card_boot_active_alias(void) { return (uintptr_t)control; }
int fx_card_boot_alias_matches(uintptr_t a) { return mapped && a==(uintptr_t)control; }
int fx_card_boot_control_ready(void) { return 1; }
static int powered(void) { return on; }
static int stock_ui_present(void) { return fake_ms>=ui_ready; }
static int drive_ready(char drive) {
    assert(on && fake_ms>=ui_ready && (control[13] & (1u<<FX_BOOT_APP_READY)));
    ++probes;
    return drive==available;
}
#include "../src/platform/z63_c201/boot_lifecycle.h"

FxResult fx_card_boot_wait_ms(void *ctx, uint32_t ms) {
    (void)ctx;
    fake_ms+=ms;
    if (fake_ms==mount_at) control[12]=FX_BOOT_MOUNT_READY;
    if (fake_ms==cancel_at) cancel_pending_load();
    return FX_OK;
}

static FxCardBootDrive card;
static void reset(void) {
    for (unsigned i=0;i<16;++i) control[i]=0;
    control[0]=STARTED;
    control[1]=FX_BOOT_GATE_START_OPEN;
    card=(FxCardBootDrive){.drive='A',.alias=(uintptr_t)control};
    fake_ms=ui_ready=mount_at=cancel_at=probes=0;
    available=0;
    on=mapped=1;
}

int main(void) {
    reset();
    control[12]=FX_BOOT_MOUNT_READY;
    ui_ready=1600;
    assert(await_card(&card)==FX_OK && fake_ms==1600 && !probes);
    assert(control[5]==FX_BOOT_STAGE_LOADER_READ);
    reset();
    mount_at=1500;
    assert(await_card(&card)==FX_OK && fake_ms==2000 && !probes);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    available='B';
    assert(await_card(&card)==FX_OK && probes==2 && fake_ms==600);
    reset();
    control[13]=1u<<FX_BOOT_APP_READY;
    assert(await_card(&card)==FX_EMPTY && probes==2 && fake_ms==5000);
    reset();
    control[12]=1; on=0;
    assert(await_card(&card)==FX_TIMEOUT && !probes && !control[5]);
    reset();
    cancel_at=500; control[12]=1;
    assert(await_card(&card)==FX_INTERRUPTED && !control[5]);
    reset();
    control[0]=HANDED_OFF;
    control[1]|=FX_BOOT_GATE_COMMITTING;
    cancel_pending_load();
    assert(control[1]==(FX_BOOT_GATE_START_OPEN|FX_BOOT_GATE_START_CLOSED|
                        FX_BOOT_GATE_COMMITTING|FX_BOOT_GATE_ABORT));
    assert(!fx_boot_start_window_open(control[1]));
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
    return 0;
}
