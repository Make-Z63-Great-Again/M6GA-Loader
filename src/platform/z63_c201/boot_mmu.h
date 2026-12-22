#ifndef Z63_BOOT_MMU_H
#define Z63_BOOT_MMU_H

/* A context view lives only during one firmware call. The stock bitmap has
 * room for 160 pages even when the physical pool advertises more. */
static int32_t root_call(FxNativeMmuContext *pool, uintptr_t root, uint32_t op,
                         uintptr_t va, uint64_t length, uint64_t pa, uint32_t *attr) {
    FxNativeMmuContext v=*pool;
    v.root=root;
    v.private_roots=0;
    v.pages=fx_native_mmu_view_pages(pool);
    if (op==MMU_OP_ATTR)
        return NATIVE(FX_BOOT_CTX_ATTRIBUTES,int32_t (*)(void *,uint64_t,uint32_t *,int32_t))(&v,va,attr,-1);
    uint8_t before[20];
    __builtin_memcpy(before,v.allocated,sizeof(before));
    int32_t rc;
    uint32_t mode=*attr & 0x9fffffffu;
    if (op==MMU_OP_UNMAP)
        rc=NATIVE(FX_BOOT_CTX_UNMAP,int32_t (*)(void *,uint64_t,uint64_t,uint32_t,int32_t))(&v,va,length,1u,-1);
    else if (op==MMU_OP_MAP)
        rc=NATIVE(FX_BOOT_CTX_MAP,int32_t (*)(void *,uint64_t,uint64_t,uint64_t,uint32_t,uint32_t,int32_t))(
            &v,va,length,pa,mode,(*attr>>30)&1u,-1);
    else {
        if (mode&0x20u) mode &= ~(mode&4u ? 0x20u : 8u);
        rc=NATIVE(FX_BOOT_CTX_PROTECT,int32_t (*)(void *,uint64_t,uint64_t,uint32_t,uint32_t,int32_t))(
            &v,va,length,mode,0,-1);
    }
    /* Never overwrite bits allocated concurrently by other views. */
    for (unsigned i=0;i<sizeof(v.allocated);i++)
        __atomic_fetch_or(pool->allocated+i,(uint8_t)(v.allocated[i]&~before[i]),__ATOMIC_RELEASE);
    return rc;
}

static int32_t mmu_op(uint32_t op,uintptr_t va,uint64_t len,uint64_t pa,uint32_t *attr) {
    FxNativeMmuContext *pool=(FxNativeMmuContext *)(uintptr_t)FX_BOOT_MMU_CONTEXT;
    uintptr_t roots[4];
    unsigned count=0;
    for (unsigned i=0;i<(pool->private_roots ? 4u : 1u);i++) {
        uintptr_t r=i ? pool->roots[i-1] : pool->root;
        if (!r && i) continue;
        if (!r || (r&(FX_BOOT_PAGE-1u))) return -1;
        unsigned j=0;
        while (j<count && roots[j]!=r) ++j;
        if (j==count) roots[count++]=r;
    }
    if (op==MMU_OP_ATTR) return root_call(pool,roots[0],op,va,len,pa,attr);
    uint32_t prior[4], zero=0;
    if (op==MMU_OP_PROTECT)
        for (unsigned i=0;i<count;i++)
            if (root_call(pool,roots[i],MMU_OP_ATTR,va,0,0,&prior[i])) return -1;
    int32_t error=0;
    for (unsigned i=0;i<count;i++) {
        int32_t rc=root_call(pool,roots[i],op,va,len,pa,attr ? attr : &zero);
        if (!rc) continue;
        error=rc;
        if (op==MMU_OP_UNMAP && !attr) continue; /* alias cleanup */
        while (i) {
            --i;
            if (op==MMU_OP_UNMAP) {
                if (root_call(pool,roots[i],MMU_OP_MAP,va,len,pa,attr)) error=-1;
                continue;
            }
            uint32_t undo=op==MMU_OP_MAP ? MMU_OP_UNMAP : MMU_OP_PROTECT;
            if (root_call(pool,roots[i],undo,va,len,0,undo==MMU_OP_UNMAP ? &zero : &prior[i]))
                error=-1;
        }
        fx_card_boot_invalidate_tlb();
        break;
    }
    return error;
}
#endif
