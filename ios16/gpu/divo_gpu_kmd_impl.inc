/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * DivoGPU hardware backend for the NativeAdreno KMD ABI v2 user client.
 * Included at the end of DivoGPU.cpp, after all DivoGPU implementation headers,
 * so it can reuse the resident host pool, CP ring and SMMU page tables.
 *
 * This is an explicit development-only BO/GPUVA service: BOs are backed by
 * physically contiguous pinned RAM, mapped into the owned GPU SMMU context
 * at client-selected 4 KiB IOVAs in [0x6a000000, 0x6e000000), and submitted
 * through the already verified GX CP ring. No cross-process isolation beyond
 * handle ownership is claimed.
 */
#ifndef DIVO_GPU_KMD_IMPL_H
#define DIVO_GPU_KMD_IMPL_H

#include "divo_gpu_publish.h"

/* Friend accessor for DivoGPU's protected resident pool and CP ring.
 * DivoGPU declares `friend struct divo_gpu_kmd_access;` so the KMD ABI backend
 * stays in one unit without widening driver state visibility. All GPU mappings
 * come from the single bulk premap; no live SMMU table editing is ever done. */
struct divo_gpu_kmd_access {
    static bool cpWaitFence(DivoGPU *s, volatile uint32_t *mp, unsigned wptr, uint32_t fence) {
        return s->gguCpWaitFence(mp, wptr, fence);
    }
    static bool cpReady(DivoGPU *s) {
        return s->cpPrepDone && s->gmuActive &&
               s->cpRingI < s->devPool.count && s->cpMemI < s->devPool.count;
    }
    static uint32_t *cpRing(DivoGPU *s) {
        return (uint32_t *)s->devPointer(s->devPool.allocations[s->cpRingI].offset);
    }
    static volatile uint32_t *cpMem(DivoGPU *s) {
        return (volatile uint32_t *)s->devPointer(s->devPool.allocations[s->cpMemI].offset);
    }
    static uint32_t cpMemIova(DivoGPU *s) {
        return GGD_IOVA(s->devPool.allocations[s->cpMemI].offset);
    }
    static uint32_t cpScratchIova(DivoGPU *s) {
        return GGD_IOVA(s->devPool.allocations[s->cpScratchI].offset);
    }
    static uint32_t cpScratchOff(DivoGPU *s) {
        return s->devPool.allocations[s->cpScratchI].offset;
    }
    static uint32_t gxRead(DivoGPU *s, uint32_t reg) { return s->gguGxRead(reg); }
    static void gxWrite(DivoGPU *s, uint32_t reg, uint32_t v) { s->gguGxWrite(reg, v); }
    static bool devPremapped(DivoGPU *s) { return s->devPoolPremapped; }
    static int devAlloc(DivoGPU *s, uint32_t bytes, uint32_t align, uint32_t flags, uint32_t kind) {
        return ggd_alloc(&s->devPool, bytes, align, flags, kind);
    }
    static uint32_t devOffset(DivoGPU *s, unsigned index) {
        return s->devPool.allocations[index].offset;
    }
    static uint32_t devCached(DivoGPU *s) { return s->devPool.cached; }
    static uint32_t devAllocCursor(DivoGPU *s) { return s->devPool.next; }
    static uint8_t *devPointer(DivoGPU *s, uint32_t off) { return s->devPointer(off); }
    static uint64_t registerDevBo(DivoGPU *s, uint32_t off, uint64_t bytes, uint64_t iova);
};

enum {
    DIVO_KMD_VA_START = 0x6a000000u,
    DIVO_KMD_VA_BYTES = 0x04000000u, /* 64 MiB, disjoint from all GGD/HFI/GMU ranges */
    DIVO_KMD_MAX_BO = 128u,
    DIVO_KMD_MAX_BO_BYTES = 0x400000u,
    DIVO_KMD_TOKEN_BASE = 0x10000000u
};

struct divo_kmd_bo {
    uint64_t handle, bytes, pa, iova;
    uint32_t align_log2, token, metadata_bytes;
    bool used, mapped, imported;
    IOBufferMemoryDescriptor *alloc_md;
    IOMemoryDescriptor *md;
    uint8_t *cpu; /* kernel VA of the backing (dev pool or host BO) */
    uint32_t devOff; /* offset into DivoGPU's premapped dev pool, 0 if host BO */
    char metadata[64];
};

struct divo_kmd_state {
    IOLock *lock;
    struct divo_kmd_bo bo[DIVO_KMD_MAX_BO];
    uint64_t next_handle, fence, last_fence, last_wptr;
    uint64_t faults, suspends;
    uint32_t foreground, background;
    bool registered;
};

static struct divo_kmd_state divoKmd;
static int divoKmdCacheInvalidate(void *p, size_t n);

static void divoKmdLock(void)
{
    if (!divoKmd.lock) divoKmd.lock = IOLockAlloc();
    if (divoKmd.lock) IOLockLock(divoKmd.lock);
}
static void divoKmdUnlock(void)
{
    if (divoKmd.lock) IOLockUnlock(divoKmd.lock);
}
static struct divo_kmd_bo *divoKmdFind(uint64_t handle)
{
    for (unsigned i = 0; i < DIVO_KMD_MAX_BO; ++i)
        if (divoKmd.bo[i].used && divoKmd.bo[i].handle == handle)
            return &divoKmd.bo[i];
    return NULL;
}
static struct divo_kmd_bo *divoKmdFindToken(uint32_t token)
{
    for (unsigned i = 0; i < DIVO_KMD_MAX_BO; ++i)
        if (divoKmd.bo[i].used && divoKmd.bo[i].token == token)
            return &divoKmd.bo[i];
    return NULL;
}
/* Register an already-mapped premapped dev-pool range as a KMD BO handle so
 * the selftest exercises the same handle/IOVA validation as a client call.
 * No allocation, no page-table edit, no TLBI. */
static uint64_t divoKmdRegisterDevBo(DivoGPU *self, uint32_t off, uint64_t bytes, uint64_t iova)
{
    divoKmdLock();
    struct divo_kmd_bo *bo = NULL;
    for (unsigned i = 0; i < DIVO_KMD_MAX_BO; ++i)
        if (!divoKmd.bo[i].used) { bo = &divoKmd.bo[i]; break; }
    if (!bo) { divoKmdUnlock(); return 0; }
    *bo = (struct divo_kmd_bo){};
    bo->used = true;
    bo->mapped = true;
    bo->handle = ++divoKmd.next_handle;
    bo->bytes = bytes;
    bo->align_log2 = 12u;
    bo->iova = iova;
    bo->pa = 0;
    bo->cpu = divo_gpu_kmd_access::devPointer(self, off);
    bo->token = DIVO_KMD_TOKEN_BASE + (uint32_t)(bo - divoKmd.bo);
    divoKmdUnlock();
    IOLog("DIVO GPU KMD SELFTEST: dev BO handle=%llu off=%#x iova=%#llx\n",
        (unsigned long long)bo->handle, off, (unsigned long long)iova);
    return bo->handle;
}
uint64_t divo_gpu_kmd_access::registerDevBo(DivoGPU *s, uint32_t off, uint64_t bytes, uint64_t iova)
{
    return divoKmdRegisterDevBo(s, off, bytes, iova);
}
static int divoKmdMethodQuery(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    IOLog("DIVO GPU KMD: sel=1 query ok\n");
    (void)cookie; (void)in; (void)in_size;
    if (!out || !out_size || *out_size < sizeof(struct divo_kmd_params)) return 1;
    struct divo_kmd_params *p = (struct divo_kmd_params *)out;
    p->abi_version = DIVO_KMD_ABI_VERSION;
    p->input_bits = 48u;
    p->output_bits = 40u;
    p->flags = DIVO_KMD_PARAMS_HOST_IMPORT | DIVO_KMD_PARAMS_SUBMIT_BATCH;
    p->max_bo_bytes = DIVO_KMD_MAX_BO_BYTES;
    *out_size = sizeof(*p);
    return 0;
}
static int divoKmdMethodGetDeviceInfo(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    DivoGPU *self = (DivoGPU *)cookie;
    (void)in; (void)in_size;
    if (!self || !out || !out_size || *out_size < sizeof(struct divo_kmd_device_info)) return 1;
    uint32_t cached = divo_gpu_kmd_access::devAllocCursor(self);
    struct divo_kmd_device_info *p = (struct divo_kmd_device_info *)out;
    p->chip_id = 0x43051401u;
    p->gmem_bytes = 0x01000000u;
    p->gmem_base = UINT64_C(0x0000010000000000);
    p->uche_trap_base = UINT64_C(0x0000010000400000);
    /* Advertise the free tail of the premapped dev pool: GGD_BASE + cached.
     * BoAlloc also allocates from devPool.cached with flags 0x81, so the
     * client's GpuVaAllocator IOVA and the BO's fixed GGD_IOVA(off) advance
     * in lockstep and match exactly (including CP_MEM_WRITE targets in the
     * loopback IB). A separate 0x6a000000 arena mismatched bo->iova and made
     * Submit reject with sel=5 code=5. */
    p->va_start = GGD_BASE + cached;
    p->va_size = GGD_BYTES - cached;
    p->highest_bank_bit = 13u;
    p->ubwc_swizzle = 7u;
    p->macrotile_mode = 1u;
    p->ubwc_version = 4u;
    p->flags = DIVO_KMD_DEVICE_CLIENT_IOVA;
    p->reserved = 0u;
    *out_size = sizeof(*p);
    return 0;
}
static int divoKmdMethodBoAlloc(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    DivoGPU *self = (DivoGPU *)cookie;
    if (!self || !in || in_size != sizeof(struct divo_kmd_bo_alloc) ||
        !out || !out_size || *out_size < sizeof(struct divo_kmd_bo_alloc_reply)) return 1;
    const struct divo_kmd_bo_alloc *req = (const struct divo_kmd_bo_alloc *)in;
    uint64_t bytes = (req->bytes + 4095u) & ~UINT64_C(4095);
    uint32_t align = 1u << (req->align_log2 < 12 ? 12u :
                           (req->align_log2 > 22 ? 22u : req->align_log2));
    if (!bytes || bytes > DIVO_KMD_MAX_BO_BYTES || req->align_log2 < 12 ||
        req->align_log2 > 24 || req->contiguous > 1) return 2;
    /* Back BOs with the premapped dev pool: one bulk publication covered all
     * 64 MiB (gpu.hfi.cp -> premapDevPool). Editing live SMMU tables + TLBI on
     * every client BoMap crashes GT6 (esr=0xf2000001 in divoKmdMapPages). */
    if (!divo_gpu_kmd_access::devPremapped(self)) return 3;
    int bo_n = divo_gpu_kmd_access::devAlloc(self, (uint32_t)bytes, align, 0x33fu, 0u);
    if (bo_n < 0) return 4;
    uint32_t off = divo_gpu_kmd_access::devOffset(self, (unsigned)bo_n);
    uint8_t *cpu = divo_gpu_kmd_access::devPointer(self, off);
    if (!cpu) return 5;
    /* Expose the pinned kernel VA through an IOMemoryDescriptor so
     * IOConnectMapMemory64 (bo_cpu_map) can map it into the client task with
     * copyback cache attributes. Dev-pool pages are contiguous kernel RAM. */
    IOMemoryDescriptor *view = IOMemoryDescriptor::withAddressRange(
        (vm_address_t)cpu, (vm_size_t)bytes, kIODirectionInOut, kernel_task);
    if (!view || view->prepare() != kIOReturnSuccess) {
        if (view) view->release();
        return 6;
    }
    divoKmdLock();
    struct divo_kmd_bo *bo = NULL;
    for (unsigned i = 0; i < DIVO_KMD_MAX_BO; ++i)
        if (!divoKmd.bo[i].used) { bo = &divoKmd.bo[i]; break; }
    if (!bo) { divoKmdUnlock(); view->complete(); view->release(); return 7; }
    *bo = (struct divo_kmd_bo){};
    bo->used = true;
    bo->mapped = true;
    bo->handle = ++divoKmd.next_handle;
    bo->bytes = bytes;
    bo->align_log2 = req->align_log2;
    bo->iova = GGD_IOVA(off);
    bo->cpu = cpu;
    bo->md = view;
    bo->devOff = off;
    bo->token = DIVO_KMD_TOKEN_BASE + (uint32_t)(bo - divoKmd.bo);
    divoKmdUnlock();
    ((struct divo_kmd_bo_alloc_reply *)out)->handle = bo->handle;
    *out_size = sizeof(struct divo_kmd_bo_alloc_reply);
    return 0;
}
static int divoKmdMethodBoImport(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    DivoGPU *self = (DivoGPU *)cookie;
    if (!self || !in || in_size != sizeof(struct divo_kmd_bo_import) ||
        !out || !out_size || *out_size < sizeof(struct divo_kmd_bo_alloc_reply)) return 1;
    const struct divo_kmd_bo_import *req = (const struct divo_kmd_bo_import *)in;
    uint64_t bytes = (req->bytes + 4095u) & ~UINT64_C(4095);
    if (!req->address || !bytes || bytes > DIVO_KMD_MAX_BO_BYTES) return 2;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
        (vm_address_t)req->address, (vm_size_t)bytes, kIODirectionInOut, current_task());
    if (!md || md->prepare() != kIOReturnSuccess) {
        if (md) md->release();
        return 3;
    }
    divoKmdLock();
    struct divo_kmd_bo *bo = NULL;
    for (unsigned i = 0; i < DIVO_KMD_MAX_BO; ++i)
        if (!divoKmd.bo[i].used) { bo = &divoKmd.bo[i]; break; }
    if (!bo) { divoKmdUnlock(); md->complete(); md->release(); return 5; }
    *bo = (struct divo_kmd_bo){};
    bo->used = true;
    bo->imported = true;
    bo->handle = ++divoKmd.next_handle;
    bo->bytes = bytes;
    bo->align_log2 = 12u;
    bo->md = md;
    bo->cpu = (uint8_t *)(uintptr_t)req->address; /* imported page VA */
    bo->token = DIVO_KMD_TOKEN_BASE + (uint32_t)(bo - divoKmd.bo);
    divoKmdUnlock();
    ((struct divo_kmd_bo_alloc_reply *)out)->handle = bo->handle;
    *out_size = sizeof(struct divo_kmd_bo_alloc_reply);
    return 0;
}
static int divoKmdMethodBoMap(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    DivoGPU *self = (DivoGPU *)cookie;
    if (!self || !in || in_size != sizeof(struct divo_kmd_bo_map) ||
        !out || !out_size || *out_size < sizeof(struct divo_kmd_bo_map_reply)) return 1;
    (void)self;
    const struct divo_kmd_bo_map *req = (const struct divo_kmd_bo_map *)in;
    if (req->writeback > 1 || (req->shareability != 2 && req->shareability != 3)) return 2;
    divoKmdLock();
    struct divo_kmd_bo *bo = divoKmdFind(req->handle);
    /* All KMD BOs are already mapped by the single bulk premap of the dev
     * pool; BoAlloc returns their fixed GGD_IOVA(off). No live SMMU table edit
     * or TLBI is ever issued here. Client-selected IOVAs in the 0x6a000000
     * arena are accepted but ignored in favour of the premapped address. */
    if (!bo || !bo->mapped || !bo->devOff) { divoKmdUnlock(); return 3; }
    if (req->iova != bo->iova) {
        IOLog("DIVO GPU KMD: BoMap iova mismatch req=%#llx bo=%#llx\n",
            (unsigned long long)req->iova, (unsigned long long)bo->iova);
    }
    uint64_t iova = bo->iova;
    divoKmdUnlock();
    ((struct divo_kmd_bo_map_reply *)out)->iova = iova;
    *out_size = sizeof(struct divo_kmd_bo_map_reply);
    return 0;
}
static int divoKmdMethodBoFree(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    DivoGPU *self = (DivoGPU *)cookie;
    (void)out; (void)out_size;
    if (!self || !in || in_size != sizeof(struct divo_kmd_bo_free)) return 1;
    uint64_t handle = ((const struct divo_kmd_bo_free *)in)->handle;
    divoKmdLock();
    struct divo_kmd_bo *bo = divoKmdFind(handle);
    if (!bo) { divoKmdUnlock(); return 2; }
    /* All BOs share the one bulk premap until reboot: never edit live SMMU
     * tables or issue a TLBI on free. Backing stays pinned. */
    IOMemoryDescriptor *md = bo->md;
    IOBufferMemoryDescriptor *alloc = bo->alloc_md;
    bool imported = bo->imported;
    *bo = (struct divo_kmd_bo){};
    divoKmdUnlock();
    if (imported && md) { md->complete(); md->release(); }
    else if (alloc) alloc->release();
    return 0;
}
static void *divoKmdCpuMemory(void *cookie, uint32_t token)
{
    (void)cookie;
    divoKmdLock();
    struct divo_kmd_bo *bo = divoKmdFindToken(token);
    IOMemoryDescriptor *md = bo ? bo->md : NULL;
    if (md) md->retain();
    divoKmdUnlock();
    return md;
}
static int divoKmdMethodBoCpuMap(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    (void)cookie;
    if (!in || in_size != sizeof(struct divo_kmd_bo_cpu_map) ||
        !out || !out_size || *out_size < sizeof(struct divo_kmd_bo_cpu_map_reply)) return 1;
    uint64_t handle = ((const struct divo_kmd_bo_cpu_map *)in)->handle;
    divoKmdLock();
    struct divo_kmd_bo *bo = divoKmdFind(handle);
    if (!bo) { divoKmdUnlock(); return 2; }
    struct divo_kmd_bo_cpu_map_reply *r = (struct divo_kmd_bo_cpu_map_reply *)out;
    r->token = bo->token;
    r->reserved = 0;
    r->bytes = bo->bytes;
    divoKmdUnlock();
    *out_size = sizeof(*r);
    return 0;
}
static int divoKmdMethodBoCpuUnmap(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    (void)cookie; (void)out; (void)out_size;
    if (!in || in_size != sizeof(struct divo_kmd_bo_cpu_unmap)) return 1;
    const struct divo_kmd_bo_cpu_unmap *req = (const struct divo_kmd_bo_cpu_unmap *)in;
    divoKmdLock();
    struct divo_kmd_bo *bo = divoKmdFind(req->handle);
    int rc = (bo && bo->token == req->token) ? 0 : 2;
    divoKmdUnlock();
    return rc;
}
/* a750 (Gen7_9_1) framed submission, ported from the Ace 5 a750 live driver's
 * a750_submit_words(): thread-control dance (0x17), IFPC marker (0x65),
 * CP_INDIRECT_BUFFER (0x3f) per IB, fence written back through the BV / ring
 * completion events at mem+0xc and mem+4.  A bare CP_MEM_WRITE stream was
 * fetched by the CP but never executed (rptr runs to wptr, fence word stays
 * stale, int_status 0 then 0x20080); the full framing is what the a750 CP
 * expects around every user IB. */
/* A7xx framed submission, ported from the Lenovo Adreno740 NativeAdrenoRing
 * (emitPrologue / emitFramedFence, in turn a7xx_submit() in a6xx_gpu.c).
 * Prologue: CP_THREAD_CONTROL both, CP_SET_MARKER 0x101 (IFPC off BEFORE the
 * context reset / WFI so the GMU cannot collapse GX mid-prologue), thread BR,
 * reset-context block (0x14 wait timestamp, 0x1f reset state, 0x46 LRZ flush,
 * 0x50e SRAM-init write, 0x46 0x31, 0x3c WAIT_REG_MEM on 0x50f), cache
 * flush/invalidate, WFI, thread BOTH.  The submitted words follow inline, then
 * the framed fence: 0x885 scratch, CCU invalids, BV timestamp at mem+12, BR
 * wait on it, ring timestamp (with IRQ) at mem+4, both threads, IFPC on.
 * Without IFPC off first the CP stopped on CP_THREAD_CONTROL with
 * CP_INTERRUPT_STATUS 0x20080 (illegal instruction). */
/* A7xx framed submission, ported from the Lenovo Adreno740 NativeAdrenoRing
 * (emitPrologue / emitFramedFence, in turn a7xx_submit() in a6xx_gpu.c).
 * Prologue: CP_THREAD_CONTROL both, CP_SET_MARKER 0x101 (IFPC off BEFORE the
 * context reset / WFI so the GMU cannot collapse GX mid-prologue), thread BR,
 * reset-context block (0x14 wait timestamp, 0x1f reset state, 0x46 LRZ flush,
 * 0x50e SRAM-init write, 0x46 0x31, 0x3c WAIT_REG_MEM on 0x50f), cache
 * flush/invalidate, WFI, thread BOTH.  The submitted words follow inline, then
 * the framed fence: 0x885 scratch, CCU invalids, BV timestamp at mem+12, BR
 * wait on it, ring timestamp (with IRQ) at mem+4, both threads, IFPC on.
 * Without IFPC off first the CP stopped on CP_THREAD_CONTROL with
 * CP_INTERRUPT_STATUS 0x20080 (illegal instruction). */
static int divoKmdMethodSubmit(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    DivoGPU *self = (DivoGPU *)cookie;
    if (!self || !in || in_size != sizeof(struct divo_kmd_submit) ||
        !out || !out_size || *out_size < sizeof(struct divo_kmd_submit_reply)) return 1;
    const struct divo_kmd_submit *req = (const struct divo_kmd_submit *)in;
    if (!req->buffer_count || req->buffer_count > DIVO_KMD_MAX_SUBMIT_BUFFERS ||
        !divo_gpu_kmd_access::cpReady(self))
        return 2;
    uint32_t *ring = divo_gpu_kmd_access::cpRing(self);
    volatile uint32_t *mp = divo_gpu_kmd_access::cpMem(self);
    uint32_t mem_iova = divo_gpu_kmd_access::cpMemIova(self);
    if (!ring || !mp) return 3;
    uint32_t wp = divo_gpu_kmd_access::gxRead(self, 0x807u);
    divoKmdLock();
    uint32_t words = 0;
    for (uint32_t i = 0; i < req->buffer_count; ++i) {
        const struct divo_kmd_submit_buffer *b = &req->buffers[i];
        struct divo_kmd_bo *bo = divoKmdFind(b->handle);
        if (!bo || !bo->mapped || !b->bytes || (b->bytes & 3u) ||
            b->iova < bo->iova || b->iova + b->bytes > bo->iova + bo->bytes ||
            !bo->cpu) {
            divoKmdUnlock(); return 5;
        }
        words += (uint32_t)(b->bytes / 4u);
    }
    uint32_t need = 39u + 31u + words; /* prologue(13+26) + fence 31 + words */
    if (wp + need >= GGU_CP_RING_BYTES / 4u) { divoKmdUnlock(); return 4; }
    unsigned at = wp;
    uint64_t fence = ++divoKmd.fence;
    uint32_t previous = mp[1];
#define DIVO_P1(op, v) \
    do { ring[at++] = gguPm4((op), 1u); ring[at++] = (uint32_t)(v); } while (0)
#define DIVO_P4(op, a, b, c, d) \
    do { ring[at++] = gguPm4((op), 4u); ring[at++] = (uint32_t)(a); \
         ring[at++] = (uint32_t)(b); ring[at++] = (uint32_t)(c); \
         ring[at++] = (uint32_t)(d); } while (0)
#define DIVO_REG(r, v) \
    do { uint32_t _r = (r); \
         ring[at++] = 0x40000001u | (_r << 8) | ((1u ^ __builtin_parity(_r)) << 27); \
         ring[at++] = (uint32_t)(v); } while (0)
    /* ---- prologue: IFPC off before reset, BR/BV thread framing ---- */
    DIVO_P1(0x17u, 3u);                 /* THREAD both */
    DIVO_P1(0x65u, 0x101u);             /* CP_SET_MARKER: IFPC disable */
    DIVO_P1(0x17u, 1u);                 /* thread BR */
    DIVO_P4(0x14u, 0u, mem_iova + 4u, 0u, previous); /* CP_WAIT_TIMESTAMP */
    DIVO_P1(0x17u, 0x80000003u);        /* sync threads + both */
    DIVO_P1(0x1fu, 0xfu);               /* CP_RESET_CONTEXT_STATE */
    DIVO_P1(0x17u, 0x80000003u);
    DIVO_P1(0x46u, 0x26u);              /* LRZ_FLUSH_INVALIDATE */
    DIVO_P1(0x17u, 0x80000001u);
    DIVO_REG(0x50eu, 1u);               /* RBBM_PERFCTR_SRAM_INIT_CMD */
    DIVO_P1(0x46u, 0x31u);              /* CACHE_INVALIDATE */
    ring[at++] = gguPm4(0x3cu, 6u);     /* CP_WAIT_REG_MEM: SRAM init done */
    ring[at++] = 3u; ring[at++] = 0x50fu; ring[at++] = 0u;
    ring[at++] = 1u; ring[at++] = 1u; ring[at++] = 0u;
    DIVO_P1(0x46u, 0x32u);              /* CACHE_FLUSH7 */
    DIVO_P1(0x46u, 0x33u);              /* CACHE_INVALIDATE7 */
    ring[at++] = gguPm4(0x26u, 0u);     /* CP_WAIT_FOR_IDLE */
    DIVO_P1(0x17u, 3u);                 /* thread both */
    /* ---- user words (inline, one blob per submitted buffer) ---- */
    for (uint32_t i = 0; i < req->buffer_count; ++i) {
        const struct divo_kmd_submit_buffer *b = &req->buffers[i];
        struct divo_kmd_bo *bo = divoKmdFind(b->handle);
        const uint32_t *src = (const uint32_t *)(bo->cpu + (b->iova - bo->iova));
        uint32_t dwords = (uint32_t)(b->bytes / 4u);
        for (uint32_t j = 0; j < dwords; ++j) ring[at++] = src[j];
    }
    /* ---- framed fence (BV completion then BR-ring completion at mem+4) ---- */
    DIVO_REG(0x885u, (uint32_t)fence);  /* CP_SCRATCH(2) */
    DIVO_P1(0x17u, 1u);
    DIVO_P1(0x46u, 0x18u);              /* CCU_INVALIDATE_DEPTH */
    DIVO_P1(0x46u, 0x19u);              /* CCU_INVALIDATE_COLOR */
    DIVO_P1(0x17u, 2u);                 /* BV */
    DIVO_P4(0x46u, 0x08000031u, mem_iova + 12u, 0u, (uint32_t)fence); /* BV timestamp */
    DIVO_P1(0x17u, 1u);                 /* BR */
    DIVO_P4(0x14u, 0u, mem_iova + 12u, 0u, (uint32_t)fence);          /* BR waits BV */
    DIVO_P4(0x46u, 0x88000031u, mem_iova + 4u, 0u, (uint32_t)fence);  /* ring fence + IRQ */
    DIVO_P1(0x17u, 3u);
    DIVO_P1(0x65u, 0x100u);             /* CP_SET_MARKER: IFPC back on */
#undef DIVO_P1
#undef DIVO_P4
#undef DIVO_REG
    if (!gguFlush(ring, GGU_CP_RING_BYTES)) { divoKmdUnlock(); return 6; }
    divo_gpu_kmd_access::gxWrite(self, 0x807u, at);
    divoKmd.last_wptr = at;
    divoKmd.last_fence = fence;
    divoKmdUnlock();
    ((struct divo_kmd_submit_reply *)out)->fence = fence;
    *out_size = sizeof(struct divo_kmd_submit_reply);
    return 0;
}
static int divoKmdMethodWaitFence(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    DivoGPU *self = (DivoGPU *)cookie;
    (void)out; (void)out_size;
    if (!self || !in || in_size != sizeof(struct divo_kmd_wait_fence) ||
        !divo_gpu_kmd_access::cpReady(self))
        return 1;
    uint64_t fence = ((const struct divo_kmd_wait_fence *)in)->fence;
    volatile uint32_t *mp = divo_gpu_kmd_access::cpMem(self);
    if (!mp) return 2;
    /* Poll the fence word after invalidating the CPU cache line: the CP writes
     * mem+4 through the GPU, and a clean-only flush (gguFlush is dc cvac) can
     * leave a stale line in the CPU cache once something has read mp[1]
     * earlier in the path (it did: the old Submit pre-read mp[1] for the
     * CP_WAIT_TIMESTAMP operand, which pinned a stale copy and made the fence
     * wait always see the previous 0x22334455 value).  dc ivac drops the
     * line so the next load refetches the device-written word. */
    bool ok = false;
    for (uint32_t i = 0; i < 20000u; ++i) {
        if (!divoKmdCacheInvalidate((void *)mp, 64u)) break;
        if (mp[1] == (uint32_t)fence) { ok = true; break; }
        IODelay(100);
    }
    if (!ok) {
        IOLog("DIVO GPU KMD: WaitFence timeout fence=%llu mp1=%u rptr=%u wptr=%u last_wptr=%llu hw_fault=%#x\n",
            (unsigned long long)fence, mp[1],
            divo_gpu_kmd_access::gxRead(self, 0x806u),
            divo_gpu_kmd_access::gxRead(self, 0x807u),
            (unsigned long long)divoKmd.last_wptr,
            divo_gpu_kmd_access::gxRead(self, 0x821u));
        return 4;
    }
    return 0;
}
static int divoKmdMethodTimestamp(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    (void)cookie; (void)in; (void)in_size;
    if (!out || !out_size || *out_size < sizeof(struct divo_kmd_timestamp)) return 1;
    uint64_t t = 0;
    clock_get_uptime(&t);
    ((struct divo_kmd_timestamp *)out)->ticks = t;
    *out_size = sizeof(struct divo_kmd_timestamp);
    return 0;
}
static int divoKmdMethodStatus(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    (void)in; (void)in_size;
    if (!out || !out_size || *out_size < sizeof(struct divo_kmd_status)) return 1;
    divoKmdLock();
    ((struct divo_kmd_status *)out)->faults = divoKmd.faults;
    ((struct divo_kmd_status *)out)->suspends = divoKmd.suspends;
    divoKmdUnlock();
    *out_size = sizeof(struct divo_kmd_status);
    return 0;
}
static int divoKmdMethodSetMetadata(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    (void)cookie; (void)out; (void)out_size;
    if (!in || in_size != sizeof(struct divo_kmd_metadata)) return 1;
    const struct divo_kmd_metadata *req = (const struct divo_kmd_metadata *)in;
    if (req->bytes > 64u) return 2;
    divoKmdLock();
    struct divo_kmd_bo *bo = divoKmdFind(req->handle);
    if (!bo) { divoKmdUnlock(); return 3; }
    memcpy(bo->metadata, req->text, req->bytes);
    bo->metadata_bytes = req->bytes;
    divoKmdUnlock();
    return 0;
}
static int divoKmdMethodGetMetadata(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    (void)cookie;
    if (!in || in_size != sizeof(struct divo_kmd_metadata) ||
        !out || !out_size || *out_size < sizeof(struct divo_kmd_metadata)) return 1;
    const struct divo_kmd_metadata *req = (const struct divo_kmd_metadata *)in;
    divoKmdLock();
    struct divo_kmd_bo *bo = divoKmdFind(req->handle);
    if (!bo) { divoKmdUnlock(); return 2; }
    struct divo_kmd_metadata *r = (struct divo_kmd_metadata *)out;
    r->handle = req->handle;
    r->bytes = bo->metadata_bytes;
    r->reserved = 0;
    memcpy(r->text, bo->metadata, bo->metadata_bytes);
    divoKmdUnlock();
    *out_size = sizeof(*r);
    return 0;
}
static int divoKmdMethodCreateQueue(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    (void)in; (void)in_size;
    if (!cookie || !out || !out_size || *out_size < sizeof(struct divo_kmd_queue_reply)) return 1;
    ((struct divo_kmd_queue_reply *)out)->queue = 1u; /* single resident CP ring */
    *out_size = sizeof(struct divo_kmd_queue_reply);
    return 0;
}
static int divoKmdMethodCloseQueue(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    (void)cookie; (void)in; (void)in_size; (void)out; (void)out_size;
    return 0;
}
static int divoKmdMethodSetPriority(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    (void)cookie; (void)out; (void)out_size;
    if (!in || in_size != sizeof(struct divo_kmd_priority)) return 1;
    divoKmdLock();
    divoKmd.foreground = ((const struct divo_kmd_priority *)in)->foreground;
    divoKmd.background = ((const struct divo_kmd_priority *)in)->background;
    divoKmdUnlock();
    return 0;
}
static int divoKmdMethodNote(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    (void)cookie; (void)in; (void)in_size; (void)out; (void)out_size;
    return 0; /* Diagnostic hook: no host buffer required. */
}

/* GPU cache invalidate for read-back after device writes: `dc ivac` per line,
 * then dsb ish. Companion of gguFlush (clean-only publication path). */
static int divoKmdCacheInvalidate(void *p, size_t n)
{
    uintptr_t start = (uintptr_t)p, end, q;
    uint64_t ctr, pa;
    size_t line;
    if (!p || !n || start < 0xffff000000000000ULL || n > (uintptr_t)-1 - start)
        return 0;
    pa = kvtophys(start);
    if (!pa) return 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    line = (size_t)4 << ((ctr >> 16) & 15);
    if (line > 4096) return 0;
    start &= ~(uintptr_t)(line - 1);
    end = ((uintptr_t)p + n - 1) & ~(uintptr_t)(line - 1);
    for (q = start;; q += line) {
        __asm__ volatile("dc ivac, %0" :: "r"(q) : "memory");
        if (q == end) break;
    }
    __asm__ volatile("dsb ish" ::: "memory");
    return 1;
}

/* Kernel-side hardware closure of the KMD BO path.
 *
 * Uses the already premapped development pool (gpu.hfi.cp -> premapDevPool
 * mapped all 64 MiB with one bulk publication) instead of editing the live
 * SMMU tables. Rationale: divo_gpu_mapping_impl.h documents that on GT6 real
 * hardware the device intermittently wedges after ~25-30 full-pool
 * dc cvac + TLBI syncs, and gpu.hfi.clientvm already performed one rebuild +
 * TLBI right before this point. A dynamic page-table edit here would push
 * into that wedge window and has already killed the CDC link twice.
 *
 * Alloc -> IOVA is GGD_IOVA(off) (0x61000000+off), already covered by the
 * premap; CPU access goes through devPointer(off). No TLBI, no table write. */
int divo_gpu_kmd_selftest(DivoGPU *self)
{
    if (!self || !divo_gpu_kmd_access::cpReady(self)) return 1;
    if (!divo_gpu_kmd_access::devPremapped(self)) {
        IOLog("DIVO GPU KMD SELFTEST: dev pool not premapped\n");
        return 2;
    }
    /* Two 4 KiB pages from the premapped dev pool: page 0 holds the PM4
     * indirect buffer, page 1 receives the CP_MEM_WRITE magic words. */
    /* The CP fetches the IB with execute permission: allocate from the cached
     * region (< GGD_CACHE_BYTES, ucode=1 in premapDevPool) so the leaf carries
     * GPU execute. A 0x33f allocation lands above 0x800000, which is
     * non-executable and makes the CP consume the INDIRECT_BUFFER header then
     * stall before the fence (observed rptr=83 wptr=88 hw_fault=0). */
    int bo_n = divo_gpu_kmd_access::devAlloc(self, 0x2000u, 4096u, 0x33fu, 0u);
    if (bo_n < 0) { IOLog("DIVO GPU KMD SELFTEST: dev alloc failed\n"); return 3; }
    uint32_t bo_off = divo_gpu_kmd_access::devOffset(self, (unsigned)bo_n);
    uint32_t *cpu = (uint32_t *)divo_gpu_kmd_access::devPointer(self, bo_off);
    if (!cpu) return 4;
    uint64_t iova = GGD_IOVA(bo_off);
    const uint32_t magic = 0x4b4d4455u; /* 'UDMK' */
    const uint32_t words = 8u;
    bzero(cpu, 0x2000u);
    unsigned at = 0;
    uint64_t fresh_iova = 0;
    /* v3: prepend the probe's exact leading packet to test whether a
     * CP_THREAD_CONTROL switch inside a user IB kills subsequent
     * CP_MEM_WRITE side effects on this CP state. */
    unsigned pre = 0;
    {
        unsigned at0 = at;
        auto emit2 = [&](uint32_t h, uint32_t v) {
            if (at0 + 2u > 0x2000u / 4u) return;
            cpu[at0++] = h; cpu[at0++] = v;
        };
        auto emit1 = [&](uint32_t h) {
            if (at0 + 1u > 0x2000u / 4u) return;
            cpu[at0++] = h;
        };
        emit2(gguPm4(0x17u, 1u), 0x88000001u);          /* probe's leading thread switch */
        emit2(0x408e0701u, 0u);                          /* TYPE4 reg 0x8e07 = 0 */
        emit2(gguPm4(0x46u, 1u), 0x19u);                 /* CCU_INVALIDATE_COLOR */
        emit2(gguPm4(0x46u, 1u), 0x18u);                 /* CCU_INVALIDATE_DEPTH */
        emit2(gguPm4(0x46u, 1u), 0x33u);                 /* CACHE_INVALIDATE7 */
        emit1(gguPm4(0x26u, 0u));                        /* WFI */
        pre = at0 - at;
    }
    for (uint32_t i = 0; i < words; ++i) {
        uint32_t dst;
        if (i < 6) {
            dst = (uint32_t)(divo_gpu_kmd_access::cpScratchIova(self) + 0x180u + i * 4u);
        } else {
            /* last two writes target a freshly (post-premap) allocated 0x33f BO page */
            if (!fresh_iova) {
                int fn = divo_gpu_kmd_access::devAlloc(self, 0x2000u, 4096u, 0x33fu, 0u);
                if (fn >= 0)
                    fresh_iova = GGD_IOVA(divo_gpu_kmd_access::devOffset(self, (unsigned)fn));
            }
            if (!fresh_iova) return 12;
            dst = (uint32_t)(fresh_iova + 0x1000u + (i - 6u) * 4u);
        }
        if (at + 4u > 0x2000u / 4u) return 5;
        cpu[at++] = gguPm4(0x3du, 3u); /* CP_MEM_WRITE */
        cpu[at++] = dst;
        cpu[at++] = 0u;
        cpu[at++] = magic + i;
    }
    IOLog("DIVO GPU KMD SELFTEST: fresh_bo_iova=%#llx ib_prefix=%u\n",
        (unsigned long long)fresh_iova, pre);
    if (!gguFlush(cpu, 0x2000u)) return 6;
    /* Register a KMD BO handle that points at this premapped dev-pool range
     * so Submit's handle/IOVA validation runs exactly like a client call. */
    uint64_t handle = divo_gpu_kmd_access::registerDevBo(self, bo_off, 0x2000u, iova);
    if (!handle) { IOLog("DIVO GPU KMD SELFTEST: register dev BO failed\n"); return 7; }
    struct divo_kmd_submit sub = {};
    sub.buffer_count = 1u;
    sub.buffers[0] = { handle, iova, at * 4u };
    struct divo_kmd_submit_reply sub_rep = {};
    uint32_t out = sizeof(sub_rep);
    int rc = divoKmdMethodSubmit(self, &sub, sizeof(sub), &sub_rep, &out);
    if (rc) { IOLog("DIVO GPU KMD SELFTEST: submit failed code=%d\n", rc); return 8; }
    struct divo_kmd_wait_fence wait = { sub_rep.fence, 2000000000ull };
    rc = divoKmdMethodWaitFence(self, &wait, sizeof(wait), NULL, NULL);
    IOLog("DIVO GPU KMD SELFTEST: fence=%llu wait code=%d rptr=%u wptr=%u hw_fault=%#x\n",
        (unsigned long long)sub_rep.fence, rc,
        divo_gpu_kmd_access::gxRead(self, 0x806u),
        divo_gpu_kmd_access::gxRead(self, 0x807u),
        divo_gpu_kmd_access::gxRead(self, 0x821u));
    if (rc) return 9;
    uint8_t *sc = divo_gpu_kmd_access::devPointer(
        self, divo_gpu_kmd_access::cpScratchOff(self));
    if (!sc) return 10;
    if (!divoKmdCacheInvalidate(sc + 0x180u, 0x100u)) return 10;
    const uint32_t *scw = (const uint32_t *)(sc + 0x180u);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < 6u; ++i)
        if (scw[i] != magic + i) ++bad;
    uint32_t fresh_bad = 99;
    if (fresh_iova) {
        uint32_t foff = (uint32_t)(fresh_iova - GGD_BASE);
        uint8_t *fp = divo_gpu_kmd_access::devPointer(self, foff);
        if (fp) {
            if (!divoKmdCacheInvalidate(fp + 0x1000u, 64u)) return 10;
            const uint32_t *fw = (const uint32_t *)(fp + 0x1000u);
            fresh_bad = 0;
            for (uint32_t i = 0; i < 2u; ++i)
                if (fw[i] != magic + 6u + i) ++fresh_bad;
            IOLog("DIVO GPU KMD SELFTEST: fresh readback w0=%#x w1=%#x expect=%#x/%#x\n",
                fw[0], fw[1], magic + 6u, magic + 7u);
        }
    }
    IOLog("DIVO GPU KMD SELFTEST: loopback scratch_bad=%u fresh_bad=%u w0=%#x expect=%#x\n",
        bad, fresh_bad, scw[0], magic);
    struct divo_kmd_bo_free free_req = { handle };
    int fr = divoKmdMethodBoFree(self, &free_req, sizeof(free_req), NULL, NULL);
    if (bad || fresh_bad) return 11;
    if (fr) return 12;
    return 0;
}

static const struct divo_gpu_kmd_ops divoKmdOps = {
    {
        NULL,
        divoKmdMethodQuery, divoKmdMethodBoAlloc, divoKmdMethodBoMap,
        divoKmdMethodBoFree, divoKmdMethodSubmit, divoKmdMethodWaitFence,
        divoKmdMethodTimestamp, divoKmdMethodStatus, divoKmdMethodSetMetadata,
        divoKmdMethodGetMetadata, divoKmdMethodCreateQueue, divoKmdMethodCloseQueue,
        divoKmdMethodBoCpuMap, divoKmdMethodBoCpuUnmap, divoKmdMethodGetDeviceInfo,
        divoKmdMethodBoImport, divoKmdMethodSetPriority, divoKmdMethodNote
    },
    divoKmdCpuMemory
};

extern "C" const struct divo_gpu_kmd_ops *divo_gpu_kmd_backend_ops(void)
{
    if (!divoKmd.registered) {
        divoKmd.foreground = 1u;
        divoKmd.background = 3u;
        divoKmd.registered = true;
        IOLog("DIVO GPU KMD: ABI v2 backend ready va=%#x+%#x\n",
            DIVO_KMD_VA_START, DIVO_KMD_VA_BYTES);
    }
    return &divoKmdOps;
}
#endif
