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

/* Friend accessor for DivoGPU's protected resident pool, SMMU tables and CP
 * ring. DivoGPU declares `friend struct divo_gpu_kmd_access;` so the KMD ABI
 * backend stays in one unit without widening driver state visibility. */
struct divo_gpu_kmd_access {
    static void tlbWrite32(DivoGPU *s, size_t at, uint32_t v) { s->smmuWrite32(s, at, v); }
    static int tlbRead32(DivoGPU *s, size_t at, uint32_t *v) { return s->smmuRead32(s, at, v); }
    static uint64_t *tables(DivoGPU *s) {
        return s->gpuTableMemory ? (uint64_t *)s->gpuTableMemory->getBytesNoCopy() : NULL;
    }
    static uint64_t root(DivoGPU *s) { return s->gpuRoot; }
    static size_t tablePages(DivoGPU *s) { return s->smmuGpuTables.table_pages; }
    static bool hasTables(DivoGPU *s) { return s->gpuTableMemory != NULL; }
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
    static uint32_t gxRead(DivoGPU *s, uint32_t reg) { return s->gguGxRead(reg); }
    static void gxWrite(DivoGPU *s, uint32_t reg, uint32_t v) { s->gguGxWrite(reg, v); }
    static bool devPremapped(DivoGPU *s) { return s->devPoolPremapped; }
    static int devAlloc(DivoGPU *s, uint32_t bytes, uint32_t align, uint32_t flags, uint32_t kind) {
        return ggd_alloc(&s->devPool, bytes, align, flags, kind);
    }
    static uint32_t devOffset(DivoGPU *s, unsigned index) {
        return s->devPool.allocations[index].offset;
    }
    static uint8_t *devPointer(DivoGPU *s, uint32_t off) { return s->devPointer(off); }
    static uint64_t registerDevBo(DivoGPU *s, uint32_t off, uint64_t bytes, uint64_t iova);
};

enum {
    DIVO_KMD_VA_START = 0x6a000000u,
    DIVO_KMD_VA_BYTES = 0x04000000u, /* 64 MiB, disjoint from all GGD/HFI/GMU ranges */
    DIVO_KMD_MAX_BO = 128u,
    DIVO_KMD_MAX_BO_BYTES = 0x400000u,
    DIVO_KMD_TOKEN_BASE = 0x10000000u,
    DIVO_KMD_TABLE_PAGES = 128u
};

struct divo_kmd_bo {
    uint64_t handle, bytes, pa, iova;
    uint32_t align_log2, token, metadata_bytes;
    bool used, mapped, imported;
    IOBufferMemoryDescriptor *alloc_md;
    IOMemoryDescriptor *md;
    uint8_t *cpu; /* kernel VA of the backing (dev pool or host BO) */
    char metadata[64];
};

struct divo_kmd_state {
    IOLock *lock;
    struct divo_kmd_bo bo[DIVO_KMD_MAX_BO];
    uint64_t next_handle, fence, last_fence, last_wptr;
    uint64_t faults, suspends;
    uint32_t next_table_page;
    bool tableNextInit;
    uint32_t foreground, background;
    bool registered;
};

static struct divo_kmd_state divoKmd;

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
static void divoKmdTlbSync(DivoGPU *self)
{
    uint32_t st = 0;
    divo_gpu_kmd_access::tlbWrite32(self, 0x20000u + 0x618u, 0u); /* TLBIALL on GPU bank0 */
    divo_gpu_kmd_access::tlbWrite32(self, 0x20000u + 0x7f0u, 0xffffffffu); /* TLBSYNC */
    __asm__ volatile("dsb ish" ::: "memory");
    for (unsigned i = 0; i < 1000; ++i) {
        if (divo_gpu_kmd_access::tlbRead32(self, 0x20000u + 0x7f4u, &st) || !(st & 1u)) break;
        IODelay(1);
    }
}
/* Walk/update the live 32-bit LPAE level 1/2/3 tables owned by this service.
 * All table storage is pre-allocated contiguous kernel RAM at gpuRoot. */
static int divoKmdMapPages(DivoGPU *self, uint64_t iova, const uint64_t *pa,
    uint32_t pages, uint64_t attrs, bool map)
{
    uint64_t *tables = self ? divo_gpu_kmd_access::tables(self) : NULL;
    if (!tables || !divo_gpu_kmd_access::root(self) || !pa || !pages)
        return 1;
    uint64_t pool = divo_gpu_kmd_access::root(self);
    if (!divoKmd.tableNextInit) {
        /* The builder reports how many pages of the 128-page pool are already
         * used by the resident GGD/HFI mappings; client tables continue after
         * them. Query() normally primes this, the selftest may run first. */
        divoKmd.next_table_page = (uint32_t)divo_gpu_kmd_access::tablePages(self);
        divoKmd.tableNextInit = true;
        IOLog("DIVO GPU KMD: smmu table_next=%u\n", divoKmd.next_table_page);
    }
    uint32_t next = divoKmd.next_table_page;
    static const unsigned shift[3] = { 30, 21, 12 };
    static const unsigned width[3] = { 2, 9, 9 };
    for (uint32_t p = 0; p < pages; ++p) {
        uint64_t va = iova + (uint64_t)p * 4096u;
        if (va >= (1u << 32)) return 2;
        size_t table = 0;
        for (unsigned level = 0; level < 3; ++level) {
            size_t slot = table * 512u + ((va >> shift[level]) & ((1u << width[level]) - 1u));
            if (!tables[slot]) {
                if (!map) break;
                if (next >= DIVO_KMD_TABLE_PAGES) return 3;
                /* Commit the allocation immediately: a later per-page failure
                 * must never re-issue pages that are already referenced by a
                 * live table slot. */
                tables[slot] = (pool + 4096u * next) | 3u;
                ++next;
                divoKmd.next_table_page = next;
            }
            uint64_t entry = tables[slot] & UINT64_C(0x0000fffffffff000);
            if (entry < pool || entry >= pool + 4096u * DIVO_KMD_TABLE_PAGES) return 4;
            table = (size_t)((entry - pool) / 4096u);
        }
        if (table >= DIVO_KMD_TABLE_PAGES) return 4;
        size_t leaf = table * 512u + ((va >> 12) & 511u);
        tables[leaf] = map ? (pa[p] | attrs) : 0u;
    }
    if (!divo_gpu_cache_publish(tables, DIVO_KMD_TABLE_PAGES * 4096u)) return 5;
    divoKmdTlbSync(self);
    return 0;
}

static int divoKmdMethodQuery(void *cookie, const void *in, uint32_t in_size,
    void *out, uint32_t *out_size)
{
    if (!divoKmd.next_table_page && cookie) {
        divoKmd.next_table_page =
            (uint32_t)divo_gpu_kmd_access::tablePages((DivoGPU *)cookie);
        IOLog("DIVO GPU KMD: SMMU table_next=%u\n", divoKmd.next_table_page);
    }
    (void)in; (void)in_size;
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
    (void)cookie; (void)in; (void)in_size;
    if (!out || !out_size || *out_size < sizeof(struct divo_kmd_device_info)) return 1;
    struct divo_kmd_device_info *p = (struct divo_kmd_device_info *)out;
    p->chip_id = 0x43051401u;
    p->gmem_bytes = 0x01000000u;
    p->gmem_base = UINT64_C(0x0000010000000000);
    p->uche_trap_base = UINT64_C(0x0000010000400000);
    p->va_start = DIVO_KMD_VA_START;
    p->va_size = DIVO_KMD_VA_BYTES;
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
    if (!bytes || bytes > DIVO_KMD_MAX_BO_BYTES || req->align_log2 < 12 ||
        req->align_log2 > 24 || req->contiguous > 1) return 2;
    IOBufferMemoryDescriptor *md = gpuAllocateHostMemory((size_t)bytes);
    if (!md) return 3;
    IOByteCount span = 0;
    uint64_t pa = md->getPhysicalSegment(0, &span, kIOMemoryMapperNone);
    if (!pa || (uint64_t)span < bytes) { md->release(); return 4; }
    divoKmdLock();
    struct divo_kmd_bo *bo = NULL;
    for (unsigned i = 0; i < DIVO_KMD_MAX_BO; ++i)
        if (!divoKmd.bo[i].used) { bo = &divoKmd.bo[i]; break; }
    if (!bo) { divoKmdUnlock(); md->release(); return 5; }
    *bo = (struct divo_kmd_bo){};
    bo->used = true;
    bo->handle = ++divoKmd.next_handle;
    bo->bytes = bytes;
    bo->align_log2 = req->align_log2;
    bo->pa = pa;
    bo->alloc_md = md;
    bo->md = md;
    bo->cpu = (uint8_t *)md->getBytesNoCopy();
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
    const struct divo_kmd_bo_map *req = (const struct divo_kmd_bo_map *)in;
    divoKmdLock();
    struct divo_kmd_bo *bo = divoKmdFind(req->handle);
    if (!bo || (req->iova & 4095u) || req->iova < DIVO_KMD_VA_START ||
        req->iova > DIVO_KMD_VA_START + DIVO_KMD_VA_BYTES - bo->bytes ||
        req->writeback > 1 || (req->shareability != 2 && req->shareability != 3)) {
        divoKmdUnlock(); return 2;
    }
    uint32_t pages = (uint32_t)(bo->bytes / 4096u);
    uint64_t *pas = (uint64_t *)IOMalloc((size_t)pages * sizeof(uint64_t));
    if (!pas) { divoKmdUnlock(); return 3; }
    for (uint32_t i = 0; i < pages; ++i) {
        IOByteCount span = 0;
        uint64_t pa = bo->md->getPhysicalSegment((IOByteCount)i * 4096u, &span,
            kIOMemoryMapperNone);
        if (!pa || span < 4096u) { IOFree(pas, (size_t)pages * sizeof(uint64_t)); divoKmdUnlock(); return 4; }
        pas[i] = pa;
    }
    uint64_t attrs = (1u << 11) | (1u << 10) | 3u | (UINT64_C(3) << 53) | (1u << 6) |
        ((uint64_t)req->shareability << 8) | (req->writeback ? 4u : 0u);
    if (!(req->permissions & 2u)) attrs |= 1u << 7; /* RO */
    int rc = divoKmdMapPages(self, req->iova, pas, pages, attrs, true);
    IOFree(pas, (size_t)pages * sizeof(uint64_t));
    if (!rc) {
        if (bo->mapped) {
            uint64_t zero = 0;
            (void)divoKmdMapPages(self, bo->iova, &zero, (uint32_t)(bo->bytes / 4096u), 0, false);
        }
        bo->mapped = true;
        bo->iova = req->iova;
    } else {
        IOLog("DIVO GPU KMD: map failed rc=%d iova=%#llx bytes=%llu\n", rc,
            (unsigned long long)req->iova, (unsigned long long)bo->bytes);
    }
    divoKmdUnlock();
    if (rc) return 5;
    ((struct divo_kmd_bo_map_reply *)out)->iova = req->iova;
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
    if (bo->mapped) {
        uint64_t zero = 0;
        (void)divoKmdMapPages(self, bo->iova, &zero, (uint32_t)(bo->bytes / 4096u), 0, false);
    }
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
    if (!ring || !mp) return 3;
    uint32_t wp = divo_gpu_kmd_access::gxRead(self, 0x807u);
    /* Inline each submitted IB's dwords directly into the CP ring. The
     * CP_INDIRECT_BUFFER form (opcode 0x3f) was observed to be consumed by the
     * CP (rptr advances past the packet) but the referenced IB never executed
     * and the following fence packet never ran (rptr stalls, hw_fault=0).
     * Inlining is semantically equivalent for the client (one IB per buffer)
     * and uses the already-verified direct-ring path. Ring space is checked
     * before any write. */
    uint32_t need = 5u;
    divoKmdLock();
    for (uint32_t i = 0; i < req->buffer_count; ++i) {
        const struct divo_kmd_submit_buffer *b = &req->buffers[i];
        struct divo_kmd_bo *bo = divoKmdFind(b->handle);
        if (!bo || !bo->mapped || !b->bytes || (b->bytes & 3u) ||
            b->iova < bo->iova || b->iova + b->bytes > bo->iova + bo->bytes ||
            !bo->cpu) {
            divoKmdUnlock(); return 5;
        }
        need += (uint32_t)(b->bytes / 4u);
    }
    if (wp + need >= GGU_CP_RING_BYTES / 4u) { divoKmdUnlock(); return 4; }
    unsigned at = wp;
    for (uint32_t i = 0; i < req->buffer_count; ++i) {
        const struct divo_kmd_submit_buffer *b = &req->buffers[i];
        struct divo_kmd_bo *bo = divoKmdFind(b->handle);
        const uint32_t *src = (const uint32_t *)(bo->cpu + (b->iova - bo->iova));
        uint32_t dwords = (uint32_t)(b->bytes / 4u);
        for (uint32_t j = 0; j < dwords; ++j) ring[at++] = src[j];
    }
    uint64_t fence = ++divoKmd.fence;
    at = gguCpFence(ring, at, divo_gpu_kmd_access::cpMemIova(self), (uint32_t)fence);
    if (!at || !gguFlush(ring, GGU_CP_RING_BYTES)) { divoKmdUnlock(); return 6; }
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
    uint32_t cap = (uint32_t)(((const struct divo_kmd_wait_fence *)in)->timeout_ns / 100000u);
    if (!cap || cap > 20000u) cap = 20000u;
    for (uint32_t i = 0; i < cap; ++i) {
        if (!gguFlush((void *)mp, 64u)) return 3;
        if (mp[1] == (uint32_t)fence &&
            divo_gpu_kmd_access::gxRead(self, 0x806u) == divoKmd.last_wptr)
            return 0;
        IODelay(100);
    }
    return 4;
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
    int bo_n = divo_gpu_kmd_access::devAlloc(self, 0x2000u, 4096u, 0x81u, 0u);
    if (bo_n < 0) { IOLog("DIVO GPU KMD SELFTEST: dev alloc failed\n"); return 3; }
    uint32_t bo_off = divo_gpu_kmd_access::devOffset(self, (unsigned)bo_n);
    uint32_t *cpu = (uint32_t *)divo_gpu_kmd_access::devPointer(self, bo_off);
    if (!cpu) return 4;
    uint64_t iova = GGD_IOVA(bo_off);
    const uint32_t magic = 0x4b4d4455u; /* 'UDMK' */
    const uint32_t words = 8u;
    bzero(cpu, 0x2000u);
    unsigned at = 0;
    for (uint32_t i = 0; i < words; ++i) {
        uint32_t dst = (uint32_t)(iova + 0x1000u + i * 4u);
        if (at + 4u > 0x2000u / 4u) return 5;
        cpu[at++] = gguPm4(0x3du, 3u); /* CP_MEM_WRITE */
        cpu[at++] = dst;
        cpu[at++] = 0u;
        cpu[at++] = magic + i;
    }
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
    if (!divoKmdCacheInvalidate(cpu, 0x2000u)) return 10;
    uint32_t bad = 0;
    for (uint32_t i = 0; i < words; ++i)
        if (cpu[0x1000u / 4u + i] != magic + i) ++bad;
    IOLog("DIVO GPU KMD SELFTEST: loopback words=%u bad=%u w0=%#x expect=%#x\n",
        words, bad, cpu[0x1000u / 4u], magic);
    struct divo_kmd_bo_free free_req = { handle };
    int fr = divoKmdMethodBoFree(self, &free_req, sizeof(free_req), NULL, NULL);
    if (bad) return 11;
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
        divoKmd.next_table_page = 0;
        divoKmd.foreground = 1u;
        divoKmd.background = 3u;
        divoKmd.registered = true;
        IOLog("DIVO GPU KMD: ABI v2 backend ready va=%#x+%#x\n",
            DIVO_KMD_VA_START, DIVO_KMD_VA_BYTES);
    }
    return &divoKmdOps;
}
#endif
