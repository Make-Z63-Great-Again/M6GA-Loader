#include "card_boot_profile.h"
#include "card_boot_native.h"
#include "fenestra_memory.h"
#include "fenestra_mmu_context.h"
#include "native_translation_impl.h"
#include <stdatomic.h>

#ifdef FX_BOOT_Z63
#include "platform/z63_c201/z63_boot_read.h"
#ifdef FX_CARD_PORT_INPUTS
#include "platform/z63_c201/drive.h"
#endif
#endif

#define NATIVE(address,type) ((type)(uintptr_t)(address))

#ifndef FX_BOOT_MAX_DRIVE_INDEX
#define FX_BOOT_MAX_DRIVE_INDEX 7u
#endif
#ifndef FX_BOOT_MOUNT_PENDING_0
#define FX_BOOT_MOUNT_PENDING_0 UINT32_C(0x80001002)
#endif
#ifndef FX_BOOT_MOUNT_PENDING_1
#define FX_BOOT_MOUNT_PENDING_1 UINT32_C(0x80001003)
#endif

#if defined(FX_BOOT_Z63) || defined(FX_BOOT_DRIVE_STATE_ADDRESS)
/* Z6III: early drive probes can report ready before the filesystem is live.
 * Poll the control-page latch set when the stock CardMountComplete event
 * arrives, so the worker never opens files prematurely. */
static FxCardMountState single_drive_state(char letter) {
    (void)letter;
    if(!fx_card_boot_control_ready())return FX_CARD_MOUNT_PENDING;
    const uintptr_t alias=fx_card_boot_active_alias();
    if(!alias)return FX_CARD_MOUNT_PENDING;
    const uint32_t latch=*(const volatile uint32_t *)(uintptr_t)(alias+48u);
    if(latch==FX_BOOT_MOUNT_READY)return FX_CARD_MOUNT_READY;
    if(latch==FX_BOOT_MOUNT_FAILED)return FX_CARD_MOUNT_FAILED;
    return FX_CARD_MOUNT_PENDING;
}
#else
static FxCardMountState single_drive_state(char letter) {
    const char spec[3]={letter,':','\0'};
    uint32_t drive=NATIVE(FX_BOOT_DRIVE_INDEX,uint32_t (*)(const char *))(spec);
    if((drive&UINT32_C(0x80000000)) || drive>FX_BOOT_MAX_DRIVE_INDEX)return FX_CARD_MOUNT_PENDING;
    uint32_t status=NATIVE(FX_BOOT_DRIVE_STATUS,uint32_t (*)(uint32_t))(drive);
    if(status==0u)return FX_CARD_MOUNT_READY;
#ifdef FX_BOOT_Z63
    if(status==UINT32_C(0x80001005))return FX_CARD_MOUNT_PENDING;
#endif
    if(status==FX_BOOT_MOUNT_PENDING_0 || status==FX_BOOT_MOUNT_PENDING_1)
        return FX_CARD_MOUNT_PENDING;
    return FX_CARD_MOUNT_FAILED;
}
#endif

/* Z63 observes the common CardMountComplete latch before opening either drive. */
FxCardMountState fx_card_boot_mount_state(void *context) {
    (void)context;
    return single_drive_state((char)FX_BOOT_DRIVE);
}

uint64_t fx_card_boot_clock_ms(void *unused) {
    (void)unused;
    uint64_t ticks,frequency;
    __asm__ volatile("isb; mrs %0,cntpct_el0; mrs %1,cntfrq_el0":"=&r"(ticks),"=r"(frequency));
    if(!frequency || frequency>UINT64_MAX/1000u)return 0u;
    return (ticks/frequency)*1000u+((ticks%frequency)*1000u)/frequency;
}

FxResult fx_card_boot_wait_ms(void *unused,uint32_t ticks) {
    (void)unused;
    return NATIVE(FX_BOOT_DELAY,int32_t (*)(uint32_t))(ticks)?FX_IO:FX_OK;
}

void *fx_card_boot_allocate(void *unused,uint32_t bytes) {
    (void)unused;
    return NATIVE(FX_BOOT_ALLOCATE,void *(*)(uint32_t,uint32_t))(bytes,0u);
}

void fx_card_boot_release(void *unused,void *memory) {
    (void)unused;
    NATIVE(FX_BOOT_FREE,void (*)(void *))(memory);
}

int32_t fx_card_boot_open(void *context,const char *path,uint32_t mode) {
    if(mode!=FX_TEXT_READ || !path)return -1;
#if defined(FX_BOOT_Z63) && defined(FX_CARD_PORT_INPUTS)
    (void)context;
    char routed[256];
    path = fx_z63_storage_path(path, routed);
    if (!path) return -1;
#elif defined(FX_BOOT_Z63)
    const FxCardBootDrive *card = context;
    if (!card || (card->drive != 'A' && card->drive != 'B') ||
        path[0] != card->drive || path[1] != ':') return -1;
#else
    (void)context;
    if(path[0]!=(char)FX_BOOT_DRIVE || path[1]!=':')return -1;
#endif
    const int32_t fd=NATIVE(FX_BOOT_OPEN,int32_t (*)(const char *,uint32_t,uint32_t))(path,0u,0u);
#ifdef FX_BOOT_TRACE_STAGE
    {   const uintptr_t a=fx_card_boot_active_alias();
        if(a) *(volatile uint32_t *)(uintptr_t)(a+60u)=(uint32_t)fd; }
#endif
    return fd;
}

#if defined(FX_Z63_DIAG) || defined(FX_Z63_MOUNT_ONLY)
/* Dedicated whole cache lines, shared by neither the caller nor the allocator.
 * C2.01 Z63RT card_receive uses this same cache maintenance on both sides. */
static void sync_card_rx(uint8_t *p, uint32_t bytes) {
    const uint32_t span=(bytes+63u)&~63u;
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t off=0; off<span; off+=64)
        __asm__ volatile("dc civac,%0" :: "r"(p+off) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif

uint32_t fx_card_boot_read_native(void *unused,int32_t fd,void *buffer,uint32_t bytes,uint32_t *actual) {
    (void)unused;
#ifdef FX_BOOT_Z63
    Z63NativeCardRead read=NATIVE(FX_BOOT_READ,Z63NativeCardRead);
#if defined(FX_Z63_DIAG) || defined(FX_Z63_MOUNT_ONLY)
    if (!actual || !buffer || fd<0 || !bytes || bytes>65536u) return 0x80000001u;
    _Alignas(512) uint8_t rx[16384];
    *actual=0;
    while (*actual<bytes) {
        uint32_t ask=bytes-*actual, got=0;
        if (ask>sizeof(rx)) ask=sizeof(rx);
        sync_card_rx(rx,ask);
        uint32_t rc=read(fd,rx,ask,&got);
        sync_card_rx(rx,ask);
        if (rc || got>ask) return rc ? rc : FX_BOUNDS;
        memcpy((uint8_t *)buffer+*actual,rx,got);
        *actual+=got;
        if (got<ask) break;
    }
    const uint32_t r=0;
#else
    const uint32_t r=z63_boot_read(&read,fd,buffer,bytes,actual);
#endif
#else
    const uint32_t r=NATIVE(FX_BOOT_READ,uint32_t (*)(int32_t,void *,uint32_t,uint32_t *))(fd,buffer,bytes,actual);
#endif
#ifdef FX_BOOT_TRACE_STAGE
    {   const uintptr_t a=fx_card_boot_active_alias();
        volatile uint32_t *t=(volatile uint32_t *)(uintptr_t)(a+80u);
        if(a && !t[3]) { t[0]=r; t[1]=actual?*actual:0xffffffffu; t[2]=bytes; t[3]=1u; t[4]=(uint32_t)(uintptr_t)buffer; }
    }
#endif
    return r;
}

uint32_t fx_card_boot_close(void *unused,int32_t fd) {
    (void)unused;
    return NATIVE(FX_BOOT_CLOSE,uint32_t (*)(int32_t))(fd);
}

#define PHYS_MASK UINT64_C(0x0000fffffffff000)

#ifndef FX_BOOT_DDR_MIN
#define FX_BOOT_DDR_MIN UINT64_C(0xa00000000)
#endif
#ifndef FX_BOOT_DDR_MAX
#define FX_BOOT_DDR_MAX UINT64_C(0xa80000000)
#endif

static int is_ddr_pa(uint64_t pa) {
    return pa>=FX_BOOT_DDR_MIN && pa<FX_BOOT_DDR_MAX;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static uint64_t boot_probe(uintptr_t va,uint64_t access) {
    return fx_translation_probe(va,access);
}

int fx_card_boot_control_ready(void) {
    uint64_t r=boot_probe(FX_BOOT_CONTROL_ADDRESS,FX_TRANSLATE_EL1_READ);
    return !(r&1u) && is_ddr_pa(r&PHYS_MASK);
}

uintptr_t fx_card_boot_active_alias(void) {
    if(fx_card_boot_control_ready()) {
        uint64_t stored=atomic_load_explicit(
            (const _Atomic uint64_t *)(uintptr_t)FX_BOOT_ALIAS_SLOT_ADDRESS,memory_order_acquire);
        if(stored && !(stored&(FX_BOOT_PAGE-1u)))return (uintptr_t)stored;
    }
    return (uintptr_t)FX_BOOT_ALIAS_ADDRESS;
}

static int is_aliased(uintptr_t address,uintptr_t alias) {
    uint64_t src=boot_probe(address,FX_TRANSLATE_EL1_READ);
    uint64_t dst=boot_probe(alias,FX_TRANSLATE_EL1_WRITE);
    return !(src&1u) && !(dst&1u) && is_ddr_pa(src&PHYS_MASK) && (src&PHYS_MASK)==(dst&PHYS_MASK);
}

#ifdef FX_Z63_MOUNT_ONLY
int fx_card_boot_alias_matches(uintptr_t alias) {
    return is_aliased(FX_BOOT_CONTROL_ADDRESS,alias);
}
#endif
uintptr_t fx_card_boot_select_alias(void) {
    if(fx_card_boot_control_ready()) {
        uint64_t stored=atomic_load_explicit(
            (const _Atomic uint64_t *)(uintptr_t)FX_BOOT_ALIAS_SLOT_ADDRESS,memory_order_acquire);
        if(stored && !(stored&(FX_BOOT_PAGE-1u)))return (uintptr_t)stored;
    }
    for(uint32_t i=0u;i<8u;++i) {
        uintptr_t cand=(uintptr_t)FX_BOOT_ALIAS_ADDRESS+(uintptr_t)i*UINT32_C(0x02000000);
        if(is_aliased(FX_BOOT_CONTROL_ADDRESS,cand))return cand;
        if((boot_probe(cand,FX_TRANSLATE_EL1_READ)&1u) &&
           (boot_probe(cand+FX_BOOT_PAGE,FX_TRANSLATE_EL1_READ)&1u) &&
           (boot_probe(cand+UINT32_C(0x10000),FX_TRANSLATE_EL1_READ)&1u) &&
           (boot_probe(cand+UINT32_C(0x50000),FX_TRANSLATE_EL1_READ)&1u) &&
           (boot_probe(cand+UINT32_C(0x100000),FX_TRANSLATE_EL1_READ)&1u))
            return cand;
    }
    return 0u;
}

void fx_card_boot_invalidate_tlb(void) {
    NATIVE(FX_BOOT_INVALIDATE_ALL,void (*)(void))();
}

enum { MMU_OP_ATTR=0u, MMU_OP_MAP=1u, MMU_OP_UNMAP=2u, MMU_OP_PROTECT=3u };

/* Unified multi-root MMU dispatcher (supports private_roots != 0, SL-09). */
static int32_t mmu_op(uint32_t op,uintptr_t va,uint64_t len,uint64_t pa,uint32_t *attr_io) {
#ifdef FX_BOOT_Z63
    if (op == MMU_OP_ATTR)
        return NATIVE(FX_BOOT_ATTRIBUTES,int32_t (*)(uintptr_t,uint32_t *))(va,attr_io);
    if (op == MMU_OP_MAP)
        return NATIVE(FX_BOOT_MAP,int32_t (*)(uintptr_t,uint64_t,uint64_t,uint32_t))(va,len,pa,*attr_io);
    if (op == MMU_OP_UNMAP)
        return NATIVE(FX_BOOT_UNMAP,int32_t (*)(uintptr_t,uint64_t))(va,len);
    for (uint64_t off = 0u; off < len; off += FX_BOOT_PAGE) {
        uint64_t translated = fx_translation_probe(va + off,FX_TRANSLATE_EL1_READ);
        uint64_t physical = translated & PHYS_MASK;
        if ((translated & 1u) || !is_ddr_pa(physical)) return -1;
        if (NATIVE(FX_BOOT_UNMAP,int32_t (*)(uintptr_t,uint64_t))(va + off,FX_BOOT_PAGE))
            return -1;
        if (NATIVE(FX_BOOT_MAP,int32_t (*)(uintptr_t,uint64_t,uint64_t,uint32_t))
                (va + off,FX_BOOT_PAGE,physical,*attr_io))
            return -1;
    }
    fx_card_boot_invalidate_tlb();
    return 0;
#else
    FxNativeMmuContext *src=(FxNativeMmuContext *)(uintptr_t)FX_BOOT_MMU_CONTEXT;
    if(!src->root || (src->root&(FX_BOOT_PAGE-1u)))return -1;
    uintptr_t roots[4]={src->root,0u,0u,0u};
    uint32_t count=1u;
    if(src->private_roots) {
        for(uint32_t i=0u;i<3u;++i) {
            uintptr_t r=src->roots[i];
            if(!r)continue;
            if(r&(FX_BOOT_PAGE-1u))return -1;
            uint32_t dup=0u;
            for(uint32_t j=0u;j<count;++j)if(roots[j]==r)dup=1u;
            if(!dup)roots[count++]=r;
        }
    }
    uint32_t n=(op==MMU_OP_ATTR)?1u:count;
    uint32_t a=attr_io?*attr_io:0u;
    uint32_t mode=a&UINT32_C(0x9fffffff),dev=(a>>30u)&1u;
    if(op==MMU_OP_PROTECT && (mode&0x20u)) {
        if(mode&4u)mode&=~0x20u;
        else if(mode&8u)mode&=~8u;
    }
    int32_t err=0;
    for(uint32_t i=0u;i<n;++i) {
        FxNativeMmuContext view=*src;
        view.root=roots[i];view.private_roots=0u;view.pages=fx_native_mmu_view_pages(src);
        int32_t st=-1;
#if defined(FX_BOOT_CTX_MAP) && defined(FX_BOOT_CTX_UNMAP) && defined(FX_BOOT_CTX_PROTECT) && defined(FX_BOOT_CTX_ATTRIBUTES)
        uint8_t before[sizeof(src->allocated)];
        if(op!=MMU_OP_ATTR)memcpy(before,view.allocated,sizeof(before));
        if(op==MMU_OP_ATTR)
            st=NATIVE(FX_BOOT_CTX_ATTRIBUTES,int32_t (*)(void *,uint64_t,uint32_t *,int32_t))(&view,va,attr_io,-1);
        else if(op==MMU_OP_MAP)
            st=NATIVE(FX_BOOT_CTX_MAP,int32_t (*)(void *,uint64_t,uint64_t,uint64_t,uint32_t,uint32_t,int32_t))(&view,va,len,pa,mode,dev,-1);
        else if(op==MMU_OP_UNMAP)
            st=NATIVE(FX_BOOT_CTX_UNMAP,int32_t (*)(void *,uint64_t,uint64_t,uint32_t,int32_t))(&view,va,len,1u,-1);
        else
            st=NATIVE(FX_BOOT_CTX_PROTECT,int32_t (*)(void *,uint64_t,uint64_t,uint32_t,uint32_t,int32_t))(&view,va,len,mode,0u,-1);
        if(op!=MMU_OP_ATTR) {
            for(uint32_t k=0u;k<sizeof(src->allocated);++k) {
                uint8_t added=(uint8_t)(view.allocated[k]&~before[k]);
                if(added)src->allocated[k]|=added;
            }
        }
#else
        (void)view;(void)mode;(void)dev;
        if(count>1u)return -1;
        if(op==MMU_OP_ATTR)st=NATIVE(FX_BOOT_ATTRIBUTES,int32_t (*)(uintptr_t,uint32_t *))(va,attr_io);
        else if(op==MMU_OP_MAP)st=NATIVE(FX_BOOT_MAP,int32_t (*)(uintptr_t,uint64_t,uint64_t,uint32_t))(va,len,pa,a);
        else if(op==MMU_OP_UNMAP)st=NATIVE(FX_BOOT_UNMAP,int32_t (*)(uintptr_t,uint64_t))(va,len);
#endif
        if(st) {
            if(op==MMU_OP_UNMAP){if(!err)err=st;}
            else return st;
        }
    }
    return err;
#endif
}

static int32_t mmu_attr_query(uintptr_t va,uint32_t *attr) { return mmu_op(MMU_OP_ATTR,va,0u,0u,attr); }
static int32_t mmu_map_all(uintptr_t va,uint64_t len,uint64_t pa,uint32_t attr) { return mmu_op(MMU_OP_MAP,va,len,pa,&attr); }
static int32_t mmu_unmap_all(uintptr_t va,uint64_t len) { return mmu_op(MMU_OP_UNMAP,va,len,0u,0); }
static int32_t mmu_protect_all(uintptr_t va,uint64_t len,uint32_t attr) { return mmu_op(MMU_OP_PROTECT,va,len,0u,&attr); }

static int overlaps_page(uintptr_t address,uint32_t bytes,uintptr_t target) {
    uintptr_t page=target&~(uintptr_t)(FX_BOOT_PAGE-1u);
    return page>=address && page<address+bytes;
}

/* Migrate a contiguous non-DDR range [address, address+bytes) to DDR backing.
 * Caller guarantees all pages in [address, address+bytes) are non-DDR. */
static FxResult migrate_span(uintptr_t address,uint32_t bytes,uint32_t executable,
                             const void *src_data,uint32_t src_bytes,int copy_existing) {
    if(copy_existing && (overlaps_page(address,bytes,FX_BOOT_UNMAP) ||
                         overlaps_page(address,bytes,FX_BOOT_MAP) ||
                         overlaps_page(address,bytes,FX_BOOT_INVALIDATE_ALL)
#ifdef FX_BOOT_CTX_MAP
                         || overlaps_page(address,bytes,FX_BOOT_CTX_MAP)
                         || overlaps_page(address,bytes,FX_BOOT_CTX_UNMAP)
                         || overlaps_page(address,bytes,FX_BOOT_CTX_PROTECT)
#endif
                         ))
        return FX_CAPABILITY;
    uint32_t orig_attr=0u;
    if(mmu_attr_query(address,&orig_attr))
        return FX_CAPABILITY;
    void *raw=fx_card_boot_allocate(0,bytes+FX_BOOT_PAGE-1u);
    if(!raw)return FX_BUDGET;
    uintptr_t ddr=((uintptr_t)raw+(FX_BOOT_PAGE-1u))&~(uintptr_t)(FX_BOOT_PAGE-1u);
    for(uint32_t off=0u;off<bytes;off+=FX_BOOT_PAGE) {
        uint64_t w=boot_probe(ddr+off,FX_TRANSLATE_EL1_WRITE);
        if((w&1u) || !is_ddr_pa(w&PHYS_MASK)){fx_card_boot_release(0,raw);return FX_CAPABILITY;}
    }
    /* Query normal kernel DDR attributes from `ddr` (NOT SPI NOR XIP `address`)
     * to prevent mismatched cacheability/shareability aliasing (P1-02). */
    uint32_t ddr_attr=0u;
    if(mmu_attr_query(ddr,&ddr_attr)) {
        fx_card_boot_release(0,raw);return FX_CAPABILITY;
    }
    if(src_data) {
        memcpy((void *)ddr,src_data,src_bytes);
        if(src_bytes<bytes)memset((void *)(ddr+src_bytes),0,bytes-src_bytes);
    } else if(copy_existing) {
        memcpy((void *)ddr,(const void *)address,bytes);
    } else {
        memset((void *)ddr,0,bytes);
    }
    fx_card_boot_clean(ddr,bytes);
    if(mmu_unmap_all(address,bytes)) {
        fx_card_boot_release(0,raw);return FX_IO;
    }
    fx_card_boot_invalidate_tlb();
    uint32_t perm=(ddr_attr&~3u)|(executable?3u:1u);
    /* Coalesce physically contiguous DDR runs to minimize map calls. */
    for(uint32_t off=0u;off<bytes;) {
        uint64_t run_pa=boot_probe(ddr+off,FX_TRANSLATE_EL1_READ)&PHYS_MASK;
        uint32_t run_len=FX_BOOT_PAGE;
        while(off+run_len<bytes) {
            uint64_t next_pa=boot_probe(ddr+off+run_len,FX_TRANSLATE_EL1_READ)&PHYS_MASK;
            if(next_pa!=run_pa+run_len)break;
            run_len+=FX_BOOT_PAGE;
        }
        if(mmu_map_all(address+off,run_len,run_pa,perm)) {
            /* Restore unmapped tail back to identity XIP PA so no unmapped Data Abort hole remains. */
            (void)mmu_map_all(address+off,bytes-off,(uint64_t)(address+off),orig_attr);
            fx_card_boot_invalidate_tlb();
            if(off==0u)fx_card_boot_release(0,raw);
            return FX_IO;
        }
        off+=run_len;
    }
    fx_card_boot_invalidate_tlb();
    if(executable)fx_card_boot_sync_instructions();
    return FX_OK;
}

static FxResult ensure_ddr_common(uintptr_t address,uint32_t bytes,uint32_t executable,
                                  const void *src_data,uint32_t src_bytes,int copy_existing) {
    if(!bytes || ((address|bytes)&(FX_BOOT_PAGE-1u)) || (src_data && src_bytes>bytes))return FX_ARGUMENT;
    uint32_t ddr_pages=0u,total_pages=bytes/FX_BOOT_PAGE;
    for(uint32_t off=0u;off<bytes;off+=FX_BOOT_PAGE) {
        uint64_t r=boot_probe(address+off,FX_TRANSLATE_EL1_READ);
        if(!(r&1u) && is_ddr_pa(r&PHYS_MASK))++ddr_pages;
    }
    if(ddr_pages==total_pages)return src_data?FX_BUSY:FX_OK;
    if(ddr_pages==0u)return migrate_span(address,bytes,executable,src_data,src_bytes,copy_existing);
    /* Mixed span: migrate ONLY non-DDR pages so already-DDR pages are never wiped. */
    for(uint32_t off=0u;off<bytes;off+=FX_BOOT_PAGE) {
        uint64_t r=boot_probe(address+off,FX_TRANSLATE_EL1_READ);
        if(!(r&1u) && is_ddr_pa(r&PHYS_MASK))continue;
        FxResult mr=migrate_span(address+off,FX_BOOT_PAGE,executable,0,0u,src_data?0:copy_existing);
        if(mr!=FX_OK)return mr;
    }
    return src_data?FX_BUSY:FX_OK;
}

FxResult fx_card_boot_ensure_ddr(uintptr_t address,uint32_t bytes,uint32_t executable) {
    return ensure_ddr_common(address,bytes,executable,0,0u,0);
}

FxResult fx_card_boot_ensure_ddr_data(uintptr_t address,uint32_t bytes,uint32_t executable,
                                      const void *data,uint32_t data_bytes) {
    if(!data || !data_bytes)return FX_ARGUMENT;
    return ensure_ddr_common(address,bytes,executable,data,data_bytes,0);
}

FxResult fx_card_boot_ensure_ddr_copy(uintptr_t address,uint32_t bytes,uint32_t executable) {
    return ensure_ddr_common(address,bytes,executable,0,0u,1);
}

static uintptr_t code_alias_slot(uint32_t index) {
    return fx_card_boot_active_alias() + (uintptr_t)(index + 1u) * FX_BOOT_PAGE;
}

static int code_page_direct(uintptr_t page) {
    return !(fx_translation_probe(page,FX_TRANSLATE_EL1_WRITE)&1u);
}

static int code_page_alias(uintptr_t page,uintptr_t *alias) {
    uint64_t readable=fx_translation_probe(page,FX_TRANSLATE_EL1_READ);
    if((readable&1u) || !is_ddr_pa(readable&PHYS_MASK))return 0;
    for(uint32_t i=0u;i<7u;++i) {
        uintptr_t candidate=code_alias_slot(i);
        if(fx_translation_probe(candidate,FX_TRANSLATE_EL1_READ)&1u) {
            *alias=candidate;
            return 1;
        }
    }
    return 0;
}

int fx_card_boot_code_writable(uintptr_t address,uint32_t bytes) {
    if(!bytes)return 0;
    for(uint32_t off=0u;off<bytes;) {
        uintptr_t current=address+off,page=current&~(uintptr_t)(FX_BOOT_PAGE-1u);
        uint32_t chunk=FX_BOOT_PAGE-(uint32_t)(current-page);
        uintptr_t alias=0u;
        if(chunk>bytes-off)chunk=bytes-off;
        if(!code_page_direct(page) && !code_page_alias(page,&alias))return 0;
        off+=chunk;
    }
    return 1;
}

uint64_t fx_card_boot_translation(uintptr_t address,uint32_t write) {
    return fx_translation_probe(address,write?FX_TRANSLATE_EL1_WRITE:FX_TRANSLATE_EL1_READ);
}

FxResult fx_card_boot_code_write(uintptr_t address,const void *bytes,uint32_t len) {
    if(!bytes || !len || (address&3u) || (len&3u))return FX_ARGUMENT;
    const uint8_t *source=bytes;
    for(uint32_t off=0u;off<len;) {
        uintptr_t current=address+off,page=current&~(uintptr_t)(FX_BOOT_PAGE-1u);
        uint32_t in_page=(uint32_t)(current-page);
        uint32_t chunk=FX_BOOT_PAGE-in_page;
        if(chunk>len-off)chunk=len-off;
        if(code_page_direct(page)) {
            for(uint32_t i=0u;i<chunk;++i)((volatile uint8_t *)current)[i]=source[off+i];
            fx_card_boot_clean(current&~(uintptr_t)63u,(chunk+63u)&~(uint32_t)63u);
        } else {
            uintptr_t alias=0u;
            if(!code_page_alias(page,&alias))return FX_CAPABILITY;
            FxResult mapped=fx_card_boot_map_alias(page,alias);
            if(mapped!=FX_OK)return mapped;
            for(uint32_t i=0u;i<chunk;++i)((volatile uint8_t *)(alias+in_page))[i]=source[off+i];
            fx_card_boot_clean((alias+in_page)&~(uintptr_t)63u,(chunk+63u)&~(uint32_t)63u);
            FxResult unmapped=fx_card_boot_unmap_alias(alias);
            if(unmapped!=FX_OK)return FX_IO;
        }
        off+=chunk;
    }
    fx_card_boot_sync_instructions();
    return FX_OK;
}

FxResult fx_card_boot_protect_rx(uintptr_t base,uint32_t rx_bytes,uint32_t rw_bytes) {
    if(!base || !rx_bytes || ((base|rx_bytes|rw_bytes)&(FX_BOOT_PAGE-1u)) ||
       rx_bytes>FX_CARD_PIE_MAX_BYTES || rw_bytes>FX_CARD_PIE_MAX_BYTES-rx_bytes)
        return FX_ARGUMENT;
    uint32_t total=rx_bytes+rw_bytes;
    if(base>UINTPTR_MAX-total)return FX_ARGUMENT;
    for(uint32_t off=0u;off<total;off+=FX_BOOT_PAGE) {
        uint64_t r=boot_probe(base+off,FX_TRANSLATE_EL1_READ);
        if((r&1u) || !is_ddr_pa(r&PHYS_MASK))return FX_CAPABILITY;
    }
    uint32_t ddr_attr=0u;
    if(mmu_attr_query(base,&ddr_attr))return FX_CAPABILITY;
    fx_card_boot_clean(base,total);
    int32_t st=mmu_protect_all(base,rx_bytes,(ddr_attr&~3u)|3u);
    if(!st && rw_bytes)st=mmu_protect_all(base+rx_bytes,rw_bytes,ddr_attr&~3u);
    fx_card_boot_invalidate_tlb();
    if(st)return FX_IO;
    fx_card_boot_sync_instructions();
    return FX_OK;
}

FxResult fx_card_boot_map_alias_raw(uintptr_t address,uintptr_t alias) {
    if((address|alias)&(FX_BOOT_PAGE-1u))return FX_ARGUMENT;
    uint64_t read=boot_probe(address,FX_TRANSLATE_EL1_READ);
    uint64_t physical=read&PHYS_MASK;
    if((read&1u) || !is_ddr_pa(physical) ||
       !(boot_probe(address,FX_TRANSLATE_EL1_WRITE)&1u))return FX_CAPABILITY;
    if(!(boot_probe(alias,FX_TRANSLATE_EL1_READ)&1u))return FX_BUSY;
    uint32_t attributes=0u;
    if(mmu_attr_query(address,&attributes))return FX_CAPABILITY;
    if(mmu_map_all(alias,FX_BOOT_PAGE,physical,attributes&~3u))return FX_IO;
    return FX_OK;
}

FxResult fx_card_boot_unmap_alias_raw(uintptr_t alias) {
    return mmu_unmap_all(alias,FX_BOOT_PAGE)?FX_CLOSE:FX_OK;
}

FxResult fx_card_boot_map_alias(uintptr_t address,uintptr_t alias) {
    FxResult r=fx_card_boot_map_alias_raw(address,alias);
    if(r!=FX_OK)return r;
    fx_card_boot_invalidate_tlb();
    if(is_aliased(address,alias))return FX_OK;
    return fx_card_boot_unmap_alias(alias)!=FX_OK?FX_CLOSE:FX_CAPABILITY;
}

FxResult fx_card_boot_ensure_alias(uintptr_t address,uintptr_t alias) {
    if((address|alias)&(FX_BOOT_PAGE-1u))return FX_ARGUMENT;
    /* Check existing writable DDR alias FIRST so post-boot private_roots activation
     * never blocks notify_shutdown() or state_publish() on an already-live alias (P1-02). */
    if(is_aliased(address,alias))return FX_OK;
    FxResult r=fx_card_boot_map_alias(address,alias);
    if(r!=FX_BUSY)return r;
    return is_aliased(address,alias)?FX_OK:FX_BUSY;
}

FxResult fx_card_boot_unmap_alias(uintptr_t alias) {
    FxResult r=fx_card_boot_unmap_alias_raw(alias);
    fx_card_boot_invalidate_tlb();
    return r;
}

void fx_card_boot_clean(uintptr_t alias,uint32_t bytes) {
    uint64_t ctr;
    __asm__ volatile("mrs %0,ctr_el0":"=r"(ctr));
    uintptr_t line=(uintptr_t)4u<<((ctr>>16u)&15u);
    uintptr_t end=alias+bytes;
    for(uintptr_t p=alias&~(line-1u);p<end;p+=line)
        __asm__ volatile("dc cvau,%0"::"r"(p):"memory");
}

void fx_card_boot_sync_instructions(void) {
    __asm__ volatile("dsb ish; ic ialluis; dsb ish; isb":::"memory");
}
