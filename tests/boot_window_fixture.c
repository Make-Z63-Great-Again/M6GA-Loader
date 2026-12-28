/* Synthetic read-only windows. No block device or firmware required. */
#include <assert.h>
#include <string.h>
#include "../src/platform/z63_c201/boot_window.h"

static void walk(unsigned spc, unsigned skip, unsigned capacity) {
    FxBootWindow w;
    uint64_t heap = 0x100000001ull, end = heap + 6u * spc + spc/2u;
    assert(fx_boot_window_begin(&w,heap,end,4,spc));
    uint64_t start = 0u;
    uint32_t count = 0u;
    for (uint64_t sector=heap+2u*spc+skip; sector<end; ++sector) {
        uint32_t n = fx_boot_window_plan(&w,sector,capacity);
        assert(n && n <= capacity && n <= 256u);
        if (w.index) {
            assert(n == 1u && w.index < count && sector == start + w.index);
        } else {
            start = sector;
            count = n;
            assert(n <= end-sector && n <= spc-(sector-heap)%spc);
        }
    }
    assert(!fx_boot_window_plan(&w,end,capacity));
}

int main(void) {
    FxBootWindow w;
    assert(!fx_boot_window_begin(&w,0,16,2,0));
    assert(!fx_boot_window_begin(&w,0,16,2,3));
    assert(!fx_boot_window_begin(&w,0,16,1,8));
    assert(!fx_boot_window_begin(&w,9,9,2,8));
    assert(!fx_boot_window_begin(&w,UINT64_MAX-7u,UINT64_MAX,2,8));
    assert(!fx_boot_window_begin(&w,0,16,4,8));
    assert(!fx_boot_window_begin(&w,0,UINT64_MAX,0xfffffff7u,8));
    for (unsigned spc=1u; spc<=65536u; spc*=2u) {
        walk(spc,0,1);
        walk(spc,0,17);
        walk(spc,spc>1u,256);
    }
    assert(fx_boot_window_begin(&w,4224,10880,4,256));
    unsigned calls=0, sectors=0;
    for (uint64_t lba=4737; lba<=10819; ++lba) {
        uint32_t n=fx_boot_window_plan(&w,lba,256);
        assert(n);
        if (!w.index) { ++calls; sectors+=n; }
    }
    /* The live entry is then reread through the normal directory path. */
    assert(calls==27 && sectors==6143);
    assert(!fx_boot_window_plan(&w,10821,256));
    assert(!fx_boot_window_plan(&w,10820,256));
    assert(fx_boot_window_begin(&w,0,512,2,256));
    assert(!fx_boot_window_plan(&w,0,0));
    assert(fx_boot_window_begin(&w,0,512,2,256));
    assert(fx_boot_window_plan(&w,0,256)==1);
    assert(fx_boot_window_plan(&w,1,256)==3);
    assert(!fx_boot_window_plan(&w,2,2));

    _Alignas(8) uint8_t buf[3*512], dest[528];
    for (unsigned i=0; i<sizeof(buf); ++i) buf[i]=(uint8_t)(1u+i%127u);
    memset(dest,0xa5,sizeof(dest));
    assert(fx_boot_window_begin(&w,0,512,2,256));
    assert(fx_boot_window_plan(&w,0,256)==1);
    assert(fx_boot_window_plan(&w,1,256)==3);
    assert(fx_boot_window_plan(&w,2,256)==1 && w.index==1u);
    assert(fx_boot_window_copy(&w,dest+8,buf));
    assert(!memcmp(buf+512,dest+8,512) && dest[7]==0xa5 && dest[520]==0xa5);
    for (unsigned value=0; value<=255; value+=1) {
        if (value && value<128) continue;
        FxBootWindow state=w;
        memset(dest,0xa5,sizeof(dest));
        buf[512+480]=(uint8_t)value;
        assert(!fx_boot_window_copy(&state,dest+8,buf));
        for (unsigned i=0; i<sizeof(dest); ++i) assert(dest[i]==0xa5);
        assert(!fx_boot_window_plan(&state,3,256));
    }
    buf[512+480]=5;
    assert(!fx_boot_window_copy(&w,dest+1,buf));
    return 0;
}
