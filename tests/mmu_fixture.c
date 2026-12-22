#include "fenestra_mmu_context.h"
#include <assert.h>
#define FX_BOOT_PAGE 4096u
static FxNativeMmuContext mock_pool;
#define FX_BOOT_MMU_CONTEXT (&mock_pool)
#define NATIVE(addr, type) addr
enum { MMU_OP_ATTR, MMU_OP_MAP, MMU_OP_UNMAP, MMU_OP_PROTECT };
static unsigned trace[32], n, fail;
static unsigned idx(void *ctx) {
    FxNativeMmuContext *v=ctx;
    assert(v->pages==160 && !v->private_roots);
    return (unsigned)(v->root/FX_BOOT_PAGE);
}
static void fx_card_boot_invalidate_tlb(void) { trace[n++]=99; }
#define COMMON void *ctx,uint64_t va,uint64_t len
#define CHECK assert(va==4096 && len==4096 && lock==-1)
static int FX_BOOT_CTX_ATTRIBUTES(void *ctx,uint64_t va,uint32_t *a,int lock) {
    assert(va==4096 && lock==-1);
    *a=idx(ctx);
    return fail==100+*a ? -1 : 0;
}
static int FX_BOOT_CTX_MAP(COMMON,uint64_t pa,uint32_t mode,uint32_t flag,int lock) {
    CHECK;
    assert(pa==4096 && mode==7 && flag==0);
    trace[n++]=idx(ctx);
    ((FxNativeMmuContext *)ctx)->allocated[0]|=2;
    mock_pool.allocated[0]|=4;
    return idx(ctx)==fail ? -1 : 0;
}
static int FX_BOOT_CTX_UNMAP(COMMON,uint32_t flag,int lock) {
    CHECK;
    assert(flag==1);
    trace[n++]=10+idx(ctx);
    return fail==10+idx(ctx) ? -1 : 0;
}
static int FX_BOOT_CTX_PROTECT(COMMON,uint32_t mode,uint32_t flag,int lock) {
    CHECK;
    assert(!flag);
    trace[n++]=idx(ctx)*10+mode;
    return fail==idx(ctx) ? -1 : 0;
}
#include "platform/z63_c201/boot_mmu.h"
int main(void) {
    mock_pool=(FxNativeMmuContext){.root=4096,.roots={8192,4096,12288},.pages=192,.private_roots=1};
    uint32_t a=7;
    fail=3;
    assert(mmu_op(MMU_OP_MAP,4096,4096,4096,&a));
    assert(n==6 && trace[3]==12 && trace[4]==11 && trace[5]==99);
    assert(mock_pool.allocated[0]==6);
    n=0;
    assert(mmu_op(MMU_OP_PROTECT,4096,4096,0,&a));
    assert(n==6 && trace[3]==22 && trace[4]==11);
    n=0; fail=13;
    assert(mmu_op(MMU_OP_UNMAP,4096,4096,4096,&a));
    assert(n==6 && trace[3]==2 && trace[4]==1);
    n=0; fail=103;
    assert(mmu_op(MMU_OP_PROTECT,4096,4096,0,&a) && !n);
    mock_pool.roots[2]++;
    assert(mmu_op(MMU_OP_MAP,4096,4096,4096,&a) && !n);
    mock_pool.private_roots=0;
    assert(!mmu_op(MMU_OP_MAP,4096,4096,4096,&a) && n==1);
    return 0;
}
