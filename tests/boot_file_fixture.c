/* Exercise the production sequential BOOT transport and FNB3 parser together. */
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#define FX_Z63_ASYNC_BOOT 1
#include "../src/card_boot_native.h"
#include "fenestra_memory.h"
#undef memcpy
#undef memset
#undef memcmp

typedef struct { FxCardBootDrive card; } BootDiag;
typedef FxCardPayloadHeader StageContext;
static uint8_t file[FX_CARD_READ_MAX+1u];
static uint32_t allocated_bytes, size, pos, calls, short_at, interrupt_at, fail_at, over_at, unset_at;
static unsigned closes, allocations, releases, staged, fail_alloc, fail_close;
static void *allocation;

static FxCardMountState worker_mount_state(void *ctx) {
    (void)ctx;
    return interrupt_at && calls>=interrupt_at ? FX_CARD_MOUNT_FAILED : FX_CARD_MOUNT_READY;
}
static void bump_progress(void *ctx) { (void)ctx; }
void *fx_card_boot_allocate(void *ctx,uint32_t bytes) {
    (void)ctx;
    assert(!allocation && bytes<=FX_CARD_READ_MAX+576u);
    if (fail_alloc) return NULL;
    ++allocations;
    allocated_bytes=bytes;
    allocation=malloc(bytes);
    assert(allocation);
    return allocation;
}
void fx_card_boot_release(void *ctx,void *p) {
    (void)ctx;
    assert(closes==1u && p && p==allocation);
    ++releases;
    free(p);
    allocation=NULL;
}
uint32_t fx_card_boot_close(void *ctx,int32_t fd) {
    (void)ctx;
    assert(fd==7 && !closes);
    ++closes;
    return fail_close;
}
void fx_card_boot_sync_rx(uint8_t *dst,uint32_t bytes) {
    assert(bytes && !((uintptr_t)dst&511u));
    if (allocation) {
        uintptr_t end=(uintptr_t)dst+((bytes+63u)&~63u);
        assert(end<=(uintptr_t)allocation+allocated_bytes);
    }
}
static uint32_t receive(int32_t fd,void *dst,uint32_t ask,uint32_t *got) {
    assert(fd==7 && !closes && ask && ask<=65536u && pos<=size);
    ++calls;
    if (calls==fail_at) return 1;
    if (calls==unset_at) return 0;
    if (calls==over_at) { *got=ask+1u; return 0; }
    if (calls==short_at) ask=1u;
    *got=ask>size-pos ? size-pos : ask;
    memcpy(dst,file+pos,*got);
    pos+=*got;
    return 0;
}
static uint32_t direct(int32_t fd,void *dst,uint32_t ask,uint32_t *got) {
    assert(!((uintptr_t)dst&511u));
    return receive(fd,dst,ask,got);
}
uint32_t fx_card_boot_read_native(void *ctx,int32_t fd,void *dst,uint32_t ask,uint32_t *got) {
    (void)ctx;
    assert(((uintptr_t)dst&511u) && ask<=511u);
    return receive(fd,dst,ask,got);
}
static FxResult stage(StageContext *ctx,const void *data,uint32_t bytes) {
    assert(closes==1u && !releases && pos==size && bytes==size && !memcmp(data,file,size));
    ++staged;
    return fx_card_payload_parse(data,bytes,FX_CARD_READ_MAX,ctx);
}
#include "../src/platform/z63_c201/boot_file.h"

static void prepare(uint32_t bytes) {
    FxCardPayloadHeader header={FX_CARD_PAYLOAD_MAGIC,24u,bytes-24u,0u,0u,0u};
    memcpy(file,&header,sizeof(header));
    header.crc32=fx_card_payload_file_crc32(file,bytes);
    memcpy(file,&header,sizeof(header));
    size=bytes;
    pos=calls=short_at=interrupt_at=fail_at=over_at=unset_at=0;
    closes=allocations=releases=staged=fail_alloc=fail_close=0;
}
static FxResult run(void) {
    BootDiag d={0};
    StageContext ctx;
    FxResult rc=read_boot_file(&d,&ctx,7,direct);
    assert(closes==1u && releases==allocations && !allocation);
    return rc;
}
static void test_ram(void) {
    _Alignas(8) uint8_t dst[80], ref[80];
    for (unsigned src=0;src<8u;++src) for (unsigned off=0;off<8u;++off) {
        for (unsigned n=0;n<=65u;++n) {
            memset(dst,0x55,sizeof(dst));
            memset(ref,0x55,sizeof(ref));
            memcpy(ref+off,file+src,n);
            assert(fx_memcpy(dst+off,file+src,n)==dst+off && !memcmp(ref,dst,sizeof(dst)));
        }
    }
    uint64_t words[]={5u,6u,7u};
    uint32_t offsets[]={0u,16u};
    assert(fx_card_pie_relocate((uint8_t *)words,sizeof(words),128u,offsets,2)==FX_OK);
    assert(words[0]==133u && words[1]==6u && words[2]==135u);
    offsets[0]=4u;
    assert(fx_card_pie_relocate((uint8_t *)words,sizeof(words),128u,offsets,1)==FX_INTEGRITY);
    offsets[0]=24u;
    assert(fx_card_pie_relocate((uint8_t *)words,sizeof(words),128u,offsets,1)==FX_INTEGRITY);
    assert(fx_card_pie_relocate((uint8_t *)words+1,sizeof(words)-1,128u,offsets,1)==FX_ARGUMENT);
}
int main(void) {
    for (unsigned i=0;i<sizeof(file);++i) file[i]=(uint8_t)(i*37u);
    test_ram();
    static const uint32_t sizes[]={28u,511u,512u,513u,66048u,347036u,FX_CARD_READ_MAX};
    for (unsigned i=0;i<sizeof(sizes)/sizeof(*sizes);++i) {
        prepare(sizes[i]);
        assert(run()==FX_OK && staged==1u && allocations==1u);
        if (size==347036u) assert(calls==8u);
    }
    prepare(70000); short_at=1; assert(run()==FX_OK);
    prepare(70000); short_at=2; assert(run()==FX_OK);
    prepare(70000); --size; assert(run()!=FX_OK && !staged);
    prepare(70000); ++size; assert(run()!=FX_OK && !staged);
    prepare(28); ++size; assert(run()!=FX_OK && !allocations && !staged);
    prepare(28); size=11; assert(run()!=FX_OK && !allocations && !staged);
    prepare(512); memset(file+8,255,4); assert(run()!=FX_OK && !allocations);
    prepare(512); file[4]=25; assert(run()!=FX_OK && !allocations);
    prepare(512); file[5]=2; assert(run()!=FX_OK && !allocations);
    prepare(512); file[11]=1; assert(run()!=FX_OK && !allocations);
    prepare(512); file[0]=0; assert(run()!=FX_OK && !allocations);
    prepare(512); file[24]^=1u; assert(run()==FX_INTEGRITY && staged==1u);
    prepare(513); fail_alloc=1; assert(run()==FX_BUDGET && !staged);
    prepare(513); fail_close=1; assert(run()==FX_CLOSE && !staged);
    prepare(513); interrupt_at=1; assert(run()==FX_INTERRUPTED && !allocations && !staged);
    prepare(513); interrupt_at=2; assert(run()==FX_INTERRUPTED && calls==2u && !staged);
    prepare(513); interrupt_at=3; assert(run()==FX_INTERRUPTED && calls==3u && !staged);
    prepare(513); fail_at=3; assert(run()==FX_IO && !staged);
    prepare(513); over_at=2; assert(run()==FX_IO && !staged);
    prepare(512); unset_at=2; assert(run()==FX_IO && !staged);
    return 0;
}
