// Vulkan memory of the graphics layer: NVN memory pools as Vulkan
// buffers, the virtual-pool page table, GPU address resolution, page write generations for re-uploads, and the
// upload batch (command buffer, staging buffers, deferred destruction) that vk_texture.c records into.
//
// Behaviour ported from MacNativeGames games/totk/third_party/d2r_gfx/gfx/nvn/xcx_vpool.c (request checks, unmap
// semantics, 64 KiB pages) and nvn_dirty.c (generation stamps: a texture is stale when a covered page carries a
// generation newer than its upload), @ b75be8cf (MIT, Copyright (c) 2026 jhaizhou; origin d2r-mobile); and from LAS
// Recomp runtime/nvn/vulkan/exec.c:2094-2131 (vk_pages_changed: every write-watch query resets the OS bits, so each
// query stamps the pages it saw with a new generation shared by all users) and textures.c:240-270 (deferred
// destruction) @ da35b83a (MIT, Copyright (c) 2026 Peiikai). MNG aliases host VM (mach_vm_remap) and protects pages
// (fault handler); here virtual pools are a GPU-side page table over device-local memory and dirty pages come from
// GetWriteWatch (mem_written_pages), so neither is needed.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "callcap.h"
#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_pool_index.h"
#include "vk.h"
#include "vk_image_require.h"
#include "platform/platform.h"

// Timestamps for the tracking cost, in ns; qpc_ms converts.
static uint64_t qpc(void) { return plat_now_ns(); }

static double qpc_ms(uint64_t ticks) { return (double)ticks / 1e6; }

// ---------------------------------------------------------------- pools
enum { POOL_IMPORT = 1, POOL_PHYS, POOL_VIRT };
enum { MS_NONE, MS_ON, MS_REFUSED };

typedef struct { struct PoolRec *phys; uint64_t off; } VPage;   // virtual page -> physical pool and offset

typedef struct PoolRec {
    const pool_t *key;
    int kind;
    uint32_t flags;
    uint64_t lo, size;                 // GPU address range of the pool
    uint64_t import_lo, import_hi;     // POOL_IMPORT: the imported host range (aligned outwards)
    VkBuffer buf;
    VkDeviceMemory mem;                // POOL_IMPORT
    VmaAllocation alloc;               // POOL_PHYS
    VPage *pt;                         // POOL_VIRT: size / 64 KiB entries
    uint64_t npages;
    volatile int32_t used;                // resolved or copied by the GPU: it may still use the buffer at finalize
    // XC2_TRACE=perf dirty census (vk_mem_dirty_submit), replay thread under the submit lock only:
    uint32_t bound_sub;                // last submit that bound it as a buffer (dirty_sub), 0 never
    uint32_t synced_gen;               // page generation its lazy-mirror count covers; DIRTY_UNSYNCED until scanned
    uint8_t bufbound;                  // ever bound as a vertex, index, uniform, storage or indirect buffer
    uint8_t untracked;                 // the last dirty scan found no write watch over it
    // VRAM mirror (POOL_IMPORT, "VRAM mirror" below). mstate and mbuf change on the replay thread only.
    uint8_t mstate;                    // MS_NONE until the first buffer use, then MS_ON or MS_REFUSED
    uint8_t mhost;                     // MS_ON: the mirror is in host memory (it did not fit the VRAM budget)
    VkBuffer mbuf;                     // MS_ON: copy of [import_lo, import_hi), same offsets as buf
    VmaAllocation malloc_;
    uint32_t *gsub;                    // XC2_MIRROR_LAZY: per 64 KiB granule of the import range, the submission whose
    uint64_t ngran;                    // replay first used it (0: never; the mirror's bytes there are not kept)
    uint32_t wb_sub;                   // replay: the last submission that wrote mirror bytes back to guest memory
    uint32_t mgen;                     // gen_lock: every page write stamped up to this generation is in the mirror
                                       // or in a capture queued for it (vk_mem_capture)
    uint64_t fl_lo, fl_hi;             // flush_lock: nvnMemoryPoolFlushMappedRange bytes not copied yet (fl_hi 0: none)
    // Shadow storage (POOL_IMPORT in shadow mode, "shadow storage" below): buf is a host-visible copy of the guest pages.
    VmaAllocation salloc;
    uint8_t *smap;                     // its mapping; offsets as in buf (from import_lo)
    uint32_t sgen;                     // gen_lock: every page write stamped up to this generation is in the shadow
    volatile uint8_t stouched;         // on the touched list: the GPU may use it in the submission being recorded
} PoolRec;

static void mirror_forget(PoolRec *r);   // pool_lock exclusive: off the mirrored list
static int shadow_on;                    // shadow mode: imported pools get shadow storage instead (vk_mem_class_log)
static int shadow_pool(VkCtx *c, PoolRec *r, uint64_t addr, uint64_t size);
static void shadow_touch(PoolRec *r);
static void shadow_forget(PoolRec *r);
static void mirror_retiring(PoolRec *r);  // vk_pool_fini: kept until mirror_retire (or vk_mem_shutdown)
static void mirror_retire(void *arg);    // completion thread: destroys a finalized mirrored pool's record
static void grow(void **arr, int *cap, size_t elem);

static PlatMutex pool_lock = PLAT_MUTEX_INIT;
// Bumped under pool_lock (exclusive) by every change to the index or a page table: vk_mem_resolve's per-thread hits
// stay valid while it is unchanged.
static uint64_t pool_gen = 1;
// Bumped when a buffer use may get another buffer for the same span (a mirror created, refused or forgotten) and at
// every submission's start (mirror syncs are per submission). vk_mem_gen: both together.
static uint64_t mirror_gen;
static pidx pool_index;                // POOL_IMPORT, POOL_PHYS and POOL_VIRT records by GPU address
static PoolRec **phys_list;            // physical pools by key, for MapVirtual requests
static int nphys, cap_phys;
static int32_t n_imports, n_import_failures;
static PFN_vkGetMemoryHostPointerPropertiesEXT p_host_props;

static VkBufferUsageFlags pool_usage(const VkCtx *c) {
    VkBufferUsageFlags u = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                           VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
                           VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                           VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                           VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    if (c->has_transform_feedback)
        u |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT | VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT;
    if (c->has_conditional_rendering) u |= VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT;
    return u;
}

static int memory_type(const VkCtx *c, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < c->mem_props.memoryTypeCount; i++)
        if ((bits >> i & 1) && (c->mem_props.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    for (uint32_t i = 0; i < c->mem_props.memoryTypeCount; i++)
        if (bits >> i & 1) return (int)i;
    return -1;
}

// CPU-visible storage: the guest pages themselves become the buffer's memory (VK_EXT_external_memory_host).
static int import_pool(VkCtx *c, PoolRec *r, uint64_t addr, uint64_t size) {
    if (shadow_on) return shadow_pool(c, r, addr, size);
    if (!p_host_props)
        p_host_props = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(c->device, "vkGetMemoryHostPointerPropertiesEXT");
    uint64_t al = c->min_imported_host_alignment ? c->min_imported_host_alignment : 0x1000;
    r->import_lo = addr & ~(al - 1);
    r->import_hi = (addr + size + al - 1) & ~(al - 1);
    uint64_t n = r->import_hi - r->import_lo;
    VkMemoryHostPointerPropertiesEXT hp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkResult res = p_host_props ? p_host_props(c->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                               (void *)(uintptr_t)r->import_lo, &hp)
                                : VK_ERROR_EXTENSION_NOT_PRESENT;
    if (res != VK_SUCCESS || !hp.memoryTypeBits) {
        rt_log("vk: pool %#llx+%#llx: host pointer not importable (%d)", (unsigned long long)addr, (unsigned long long)size, (int)res);
        return 0;
    }
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = n,
                             .usage = pool_usage(c), .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    if ((res = vkCreateBuffer(c->device, &bi, NULL, &r->buf)) != VK_SUCCESS) {
        rt_log("vk: pool %#llx: vkCreateBuffer for the import failed (%d)", (unsigned long long)addr, (int)res);
        return 0;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(c->device, r->buf, &req);
    int type = memory_type(c, req.memoryTypeBits & hp.memoryTypeBits,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type < 0 || req.size > n) {
        rt_log("vk: pool %#llx: no memory type for the import (buffer %#x, host %#x, size %#llx of %#llx)",
               (unsigned long long)addr, req.memoryTypeBits, hp.memoryTypeBits, (unsigned long long)req.size,
               (unsigned long long)n);
        vkDestroyBuffer(c->device, r->buf, NULL);
        r->buf = VK_NULL_HANDLE;
        return 0;
    }
    VkImportMemoryHostPointerInfoEXT im = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                           .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                           .pHostPointer = (void *)(uintptr_t)r->import_lo};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &im, .allocationSize = n,
                               .memoryTypeIndex = (uint32_t)type};
    if ((res = vkAllocateMemory(c->device, &ai, NULL, &r->mem)) != VK_SUCCESS ||
        (res = vkBindBufferMemory(c->device, r->buf, r->mem, 0)) != VK_SUCCESS) {
        rt_log("vk: pool %#llx+%#llx: host memory import failed (%d)", (unsigned long long)addr, (unsigned long long)size, (int)res);
        if (r->mem) vkFreeMemory(c->device, r->mem, NULL);
        vkDestroyBuffer(c->device, r->buf, NULL);
        r->buf = VK_NULL_HANDLE;
        r->mem = VK_NULL_HANDLE;
        return 0;
    }
    plat_inc32(&n_imports);
    return 1;
}

// Physical pool: device-local memory of the pool size that both buffers and optimal-tiling images can be bound to.
static int alloc_physical(VkCtx *c, PoolRec *r) {
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = r->size, .usage = pool_usage(c),
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkResult res = vkCreateBuffer(c->device, &bi, NULL, &r->buf);
    if (res != VK_SUCCESS) { rt_log("vk: physical pool: vkCreateBuffer failed (%d)", (int)res); return 0; }
    VkMemoryRequirements rb;
    vkGetBufferMemoryRequirements(c->device, r->buf, &rb);
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {256, 256, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
    VkMemoryRequirements ri;
    // Query a temporary unbound image, avoiding the Vulkan 1.3 maintenance4 command.
    if ((res = vk_image_requirements(c->device, &ii, &ri)) != VK_SUCCESS) {
        rt_log("vk: physical pool: vkCreateImage for memory requirements failed (%d)", (int)res);
        vkDestroyBuffer(c->device, r->buf, NULL);
        r->buf = VK_NULL_HANDLE;
        return 0;
    }
    uint32_t bits = rb.memoryTypeBits & ri.memoryTypeBits;
    if (!bits) bits = rb.memoryTypeBits;
    VkDeviceSize align = NVN_VPOOL_PAGE;
    if (rb.alignment > align) align = rb.alignment;
    if (ri.alignment > align) align = ri.alignment;
    VkMemoryRequirements req = {.size = (rb.size + align - 1) & ~(align - 1), .alignment = align, .memoryTypeBits = bits};
    VmaAllocationCreateInfo aci = {.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT,
                                   .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
    if ((res = vmaAllocateMemory(c->vma, &req, &aci, &r->alloc, NULL)) != VK_SUCCESS ||
        (res = vmaBindBufferMemory(c->vma, r->alloc, r->buf)) != VK_SUCCESS) {
        rt_log("vk: physical pool of %#llx bytes: device-local allocation failed (%d)", (unsigned long long)r->size, (int)res);
        if (r->alloc) vmaFreeMemory(c->vma, r->alloc);
        vkDestroyBuffer(c->device, r->buf, NULL);
        r->buf = VK_NULL_HANDLE;
        r->alloc = NULL;
        return 0;
    }
    if (vk_fix_zero()) {   // Switch pool memory starts zeroed; once per pool, not per image placed in it
        VkCommandBuffer cb = vk_upload_begin();
        vkCmdFillBuffer(cb, r->buf, 0, VK_WHOLE_SIZE, 0);
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &di);
        vk_upload_end();
    }
    return 1;
}

int vk_fix_zero(void) {
    static int on = -1;
    if (on < 0) {
        on = cfg_bool("XC2_FIX_ZERO");
    }
    return on;
}

static void index_put(PoolRec *r) {
    __atomic_add_fetch(&pool_gen, 1, __ATOMIC_RELEASE);
    pidx_ent e = {.lo = r->lo, .hi = r->lo + r->size, .base = r->lo, .buf = r, .gpu = r->lo, .key = r->key};
    pidx_remove(&pool_index, r->key, NULL);   // an object initialized again without Finalize
    if (!pidx_insert(&pool_index, &e)) rt_fatal("vk: out of memory for the pool index");
}

static PoolRec *phys_find(const pool_t *key) {
    for (int i = 0; i < nphys; i++) if (phys_list[i]->key == key) return phys_list[i];
    return NULL;
}

static void destroy_rec(VkCtx *c, PoolRec *r) {
    if (r->mbuf) vmaDestroyBuffer(c->vma, r->mbuf, r->malloc_);
    if (r->salloc) vmaDestroyBuffer(c->vma, r->buf, r->salloc), r->buf = VK_NULL_HANDLE;
    if (r->buf) vkDestroyBuffer(c->device, r->buf, NULL);
    if (r->mem) vkFreeMemory(c->device, r->mem, NULL);
    if (r->alloc) vmaFreeMemory(c->vma, r->alloc);
    free(r->pt);
    free(r->gsub);
    free(r);
}

int vk_pool_init(pool_t *p) {
    VkCtx *c = vk_ctx();
    if (!c) { rt_log("vk: MemoryPoolInitialize before vk_init"); return 0; }
    // The GPU never sees a GPU_NO_ACCESS pool, except a physical one (0x189; 1.4.3 also 0x18c, CPU-visible) through the
    // virtual pools that map it. Either gets device-local memory: 1.4.3's CPU never writes its 0x18c pool's storage
    // (unchanged over 3600 frames of the intro), so the guest storage and the GPU copy need no sync.
    if ((p->flags & NVN_MEMORY_POOL_FLAGS_GPU_NO_ACCESS) && !(p->flags & NVN_MEMORY_POOL_FLAGS_PHYSICAL)) return 1;
    PoolRec *r = calloc(1, sizeof *r);
    if (!r) rt_fatal("vk: out of memory for a pool record");
    r->key = p;
    r->flags = p->flags;
    r->lo = (uintptr_t)p->mem;
    r->size = p->size;
    int ok;
    if (p->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) {
        r->kind = POOL_VIRT;
        r->npages = p->size / NVN_VPOOL_PAGE;
        r->pt = calloc(r->npages ? r->npages : 1, sizeof *r->pt);
        ok = r->pt != NULL;
    } else if (p->flags & NVN_MEMORY_POOL_FLAGS_PHYSICAL) {
        r->kind = POOL_PHYS;
        ok = alloc_physical(c, r);
    } else {
        r->kind = POOL_IMPORT;
        mem_thaw((uintptr_t)p->mem, p->size);   // the import may need write access to the pages
        ok = import_pool(c, r, (uintptr_t)p->mem, p->size);
        if (!ok) {
            // Not fatal for the game: the pool works for the CPU, and vk_mem_resolve reports its addresses as unbacked.
            long n = plat_inc32(&n_import_failures);
            if (n <= 8) rt_log("vk: pool %p (flags %#x, %#llx bytes) has no GPU buffer (%ld so far)", (void *)p->mem,
                               p->flags, (unsigned long long)p->size, n);
            r->buf = VK_NULL_HANDLE;
            ok = 1;
        }
    }
    if (!ok) { free(r->pt); free(r); return 0; }
    plat_mutex_lock(&pool_lock);
    index_put(r);
    if (r->kind == POOL_PHYS) {
        if (nphys == cap_phys) {
            cap_phys = cap_phys ? cap_phys * 2 : 16;
            phys_list = realloc(phys_list, (size_t)cap_phys * sizeof *phys_list);
            if (!phys_list) rt_fatal("vk: out of memory for the physical pool list");
        }
        phys_list[nphys++] = r;
    }
    plat_mutex_unlock(&pool_lock);
    return 1;
}

void vk_pool_fini(pool_t *p) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    pidx_ent e;
    plat_mutex_lock(&pool_lock);
    int had = pidx_remove(&pool_index, p, &e);
    __atomic_add_fetch(&pool_gen, 1, __ATOMIC_RELEASE);
    PoolRec *r = had ? e.buf : NULL;
    if (r && r->mstate == MS_ON) mirror_forget(r);
    if (r && r->kind == POOL_PHYS) {
        for (int i = 0; i < nphys; i++)
            if (phys_list[i] == r) { phys_list[i] = phys_list[--nphys]; break; }
        for (int i = 0; i < pool_index.n; i++) {   // virtual pages that still map it become unmapped
            PoolRec *v = pool_index.e[i].buf;
            if (v->kind != POOL_VIRT) continue;
            for (uint64_t k = 0; k < v->npages; k++)
                if (v->pt[k].phys == r) v->pt[k].phys = NULL;
        }
    }
    plat_mutex_unlock(&pool_lock);
    if (!r) return;
    if (r->smap) shadow_forget(r);
    if (r->kind == POOL_IMPORT) mem_thaw(r->lo, r->size);   // the storage goes back to the guest writable
    // Images cut from this range go first; a used buffer or memory waits until the GPU is done with it, since the
    // guest gets the storage back when this returns.
    vk_texture_range_gone(r->lo, r->size, r->alloc);
    if (r->used && r->kind != POOL_VIRT) {
        vk_upload_flush(1);
        vk_queue_lock();
        vkQueueWaitIdle(c->gfx_queue);
        vk_queue_unlock();
    }
    vk_mem_collect();
    // A mirrored pool's record and buffers outlive the submission being recorded, whose sync copies and write-backs may
    // name them (the game frees a pool only once the GPU is done with it, but its CPU writes may still be queued).
    if (r->mbuf) mirror_retiring(r), vk_completion_add(vk_sync_issued() + 1, mirror_retire, r);
    else destroy_rec(c, r);
}

// Requests were checked by the front end (nvn_api_core.c, MNG xcx_vpool.c); apply them in order.
int vk_pool_map_virtual(pool_t *v, int n, const void *requests) {
    const nvn_mapping_t *rq = requests;
    plat_mutex_lock(&pool_lock);
    const pidx_ent *e = pidx_find(&pool_index, (uintptr_t)v->mem, 0);
    PoolRec *r = e && e->key == v ? e->buf : NULL;
    int ok = r && r->kind == POOL_VIRT;
    __atomic_add_fetch(&pool_gen, 1, __ATOMIC_RELEASE);
    for (int i = 0; ok && i < n; i++) {
        PoolRec *ph = rq[i].physical_pool ? phys_find((const pool_t *)(const void *)rq[i].physical_pool) : NULL;
        if (rq[i].physical_pool && !ph) {
            rt_log("vk: MapVirtual request %d names physical pool %p that has no Vulkan memory", i,
                   (const void *)rq[i].physical_pool);
            ok = 0;
            break;
        }
        uint64_t first = (uint64_t)rq[i].virtual_offset / NVN_VPOOL_PAGE, count = rq[i].size / NVN_VPOOL_PAGE;
        if (first + count > r->npages) { ok = 0; break; }
        for (uint64_t k = 0; k < count; k++)
            r->pt[first + k] = (VPage){ph, ph ? (uint64_t)rq[i].physical_offset + k * NVN_VPOOL_PAGE : 0};
    }
    plat_mutex_unlock(&pool_lock);
    if (!ok) rt_log("vk: MapVirtual on pool %p failed", (void *)v->mem);
    return ok;
}

// Per-thread copies of resolved import and physical pools that overlap no other index entry (so pidx_find picks them for
// any range inside), valid while pool_gen is unchanged: the replay resolves a few dozen pools thousands of times per
// frame (16 vertex streams and every buffer binding of each draw). Direct-mapped by the 4 KiB page of the address, so
// a hit is one compare however many pools a frame touches. XC2_RESOLVE_CHECK=1 compares every hit with the locked
// lookup and stops on a difference.
static int rec_class(const PoolRec *r) {
    if (r->kind != POOL_IMPORT) return VK_MCLS_DEVICE;
    return r->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS ? VK_MCLS_HOST_NOACC
         : r->flags & NVN_MEMORY_POOL_FLAGS_CPU_CACHED ? VK_MCLS_HOST_CACHED : VK_MCLS_HOST_UNC;
}

// Shadow storage: a resolved pool's shadow is brought up to date before the next part (vk_mem_shadow_sync), except a
// pool with a VRAM mirror. Every buffer binding of such a pool goes to the mirror (VK_MEM_USE, VK_MEM_PICK; the other
// vk_mem_resolve callers read guest memory on the CPU), and the mirror's own copies out of the shadow refresh the bytes
// they read first (shadow_fresh). Syncing whole mirrored pools each part was most of the shadow cost on a discrete GPU.
static int shadow_wants_touch(const PoolRec *r) {
    return !r->stouched && __atomic_load_n(&r->mstate, __ATOMIC_ACQUIRE) != MS_ON;
}

typedef struct { uint64_t gen, lo, hi, base, end; VkBuffer buf; VmaAllocation alloc; int cls; void *pool; } ResolveHit;
#define RHIT_SLOTS 512
static _Thread_local ResolveHit rhit[RHIT_SLOTS];

static ResolveHit *rhit_slot(uint64_t addr) { return &rhit[(addr >> 12 ^ addr >> 21) & (RHIT_SLOTS - 1)]; }

static int resolve_check_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("XC2_RESOLVE_CHECK");
        on = e && *e && strcmp(e, "0");
    }
    return on;
}

static int resolve_locked(uint64_t addr, uint64_t size, VkMemSpan *out);

int vk_mem_resolve(uint64_t addr, uint64_t size, VkMemSpan *out) {
    memset(out, 0, sizeof *out);
    uint64_t g = __atomic_load_n(&pool_gen, __ATOMIC_ACQUIRE), end = addr + size;
    const ResolveHit *h = rhit_slot(addr);
    if (end >= addr && h->gen == g && addr >= h->lo && end <= h->hi) {
        out->buffer = h->buf;
        out->offset = addr - h->base;
        out->avail = h->end - addr;
        out->alloc = h->alloc;
        out->cls = h->cls;
        out->pool = h->pool;
        if (h->alloc) out->alloc_offset = out->offset;
        if (shadow_on && h->pool && shadow_wants_touch(h->pool)) shadow_touch(h->pool);
        if (resolve_check_on()) {
            VkMemSpan s;
            if (!resolve_locked(addr, size, &s) || memcmp(&s, out, sizeof s))
                rt_fatal("vk: resolve cache of 0x%llx differs from the pool index", (unsigned long long)addr);
        }
        if (vk_capture_on) vk_capture_note(addr, size);   // XC2_CAPTURE: every resolved range the measured frame reads
        return 1;
    }
    int ok = resolve_locked(addr, size, out);
    if (ok && vk_capture_on) vk_capture_note(addr, size);   // XC2_CAPTURE: as above, on the locked lookup path
    return ok;
}

// The pool index lookup under the lock; a non-overlapped import or physical pool goes into the address's cache slot.
static int resolve_locked(uint64_t addr, uint64_t size, VkMemSpan *out) {
    memset(out, 0, sizeof *out);
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *e = pidx_find(&pool_index, (uintptr_t)addr, size);
    PoolRec *r = e ? e->buf : NULL;
    int ok = 0;
    if (r && (r->kind == POOL_IMPORT ? r->buf != VK_NULL_HANDLE : r->kind == POOL_PHYS)) {
        int i = (int)(e - pool_index.e);
        if ((i == 0 || pool_index.maxhi[i - 1] <= e->lo) && (i + 1 == pool_index.n || pool_index.e[i + 1].lo >= e->hi)) {
            ResolveHit *h = rhit_slot(addr);
            h->gen = __atomic_load_n(&pool_gen, __ATOMIC_RELAXED);   // stable: changed only under the exclusive lock
            h->lo = e->lo, h->hi = e->hi, h->buf = r->buf, h->cls = rec_class(r);
            if (r->kind == POOL_IMPORT) h->base = r->import_lo, h->end = r->import_hi, h->alloc = NULL, h->pool = r;
            else h->base = r->lo, h->end = r->lo + r->size, h->alloc = r->alloc, h->pool = NULL;
        }
    }
    if (r && r->kind == POOL_IMPORT && r->buf) {
        out->cls = rec_class(r);
        out->pool = r;
        out->buffer = r->buf;
        out->offset = addr - r->import_lo;
        out->avail = r->import_hi - addr;
        if (r->smap && shadow_wants_touch(r)) shadow_touch(r);
        ok = 1;
    } else if (r && r->kind == POOL_PHYS) {
        out->buffer = r->buf;
        out->offset = out->alloc_offset = addr - r->lo;
        out->avail = r->size - out->offset;
        out->alloc = r->alloc;
        out->cls = VK_MCLS_DEVICE;
        ok = 1;
    } else if (r && r->kind == POOL_VIRT) {
        uint64_t rel = addr - r->lo, k = rel / NVN_VPOOL_PAGE;
        if (k < r->npages && r->pt[k].phys) {
            PoolRec *ph = r->pt[k].phys;
            uint64_t off = r->pt[k].off + rel % NVN_VPOOL_PAGE, end = r->pt[k].off + NVN_VPOOL_PAGE;
            for (uint64_t j = k + 1; j < r->npages && r->pt[j].phys == ph && r->pt[j].off == end; j++) end += NVN_VPOOL_PAGE;
            out->buffer = ph->buf;
            out->offset = out->alloc_offset = off;
            out->avail = end - off;
            out->alloc = ph->alloc;
            out->cls = VK_MCLS_DEVICE;
            ok = out->avail >= size;
            if (ok && !ph->used) plat_xchg32(&ph->used, 1);   // read first: the flag is only ever set
        }
    }
    if (ok && !r->used) plat_xchg32(&r->used, 1);
    plat_mutex_unlock_shared(&pool_lock);
    if (!ok) memset(out, 0, sizeof *out);
    return ok;
}

uint64_t vk_mem_gen(void) {
    return __atomic_load_n(&pool_gen, __ATOMIC_ACQUIRE) + __atomic_load_n(&mirror_gen, __ATOMIC_ACQUIRE);
}

int vk_mem_class_of(uint64_t addr) {
    VkMemSpan m;
    return vk_mem_resolve(addr, 1, &m) ? m.cls : VK_MCLS_NONE;
}

// ---------------------------------------------------------------- census
static volatile int64_t traffic[VK_MCLS_N][VK_MUSE_N];

// Every caller is the replay (vk_exec*, under vk_sync_submit's lock), about ten adds per draw: one writer at a time, so
// a plain add, not a locked one. An add racing the census's reset may be lost.
void vk_mem_count(int cls, int use, uint64_t bytes) {
    if ((unsigned)cls < VK_MCLS_N && (unsigned)use < VK_MUSE_N)
        __atomic_store_n(&traffic[cls][use], __atomic_load_n(&traffic[cls][use], __ATOMIC_RELAXED) + (int64_t)bytes,
                         __ATOMIC_RELAXED);
}

static void flag_names(uint32_t f, char *buf, size_t n) {
    static const char *const names[] = {"CPU_NO_ACCESS", "CPU_UNCACHED", "CPU_CACHED", "GPU_NO_ACCESS", "GPU_UNCACHED",
                                        "GPU_CACHED", "SHADER_CODE", "COMPRESSIBLE", "PHYSICAL", "VIRTUAL"};
    size_t k = 0;
    buf[0] = 0;
    for (int i = 0; i < 10; i++)
        if (f >> i & 1) k += (size_t)snprintf(buf + k, k < n ? n - k : 0, "%s%s", k ? "|" : "", names[i]);
    if (!k) snprintf(buf, n, "none");
}

// One line per (kind, flags) group of the live pools, then the bytes the replay bound or copied per frame by pool
// class since the previous census (the first one: since frame 1200). Logged at frame 1800 (in the world from the
// run-game saves), at frame 600, and with XC2_TRACE=perf every 1800 frames.
static void dirty_frame(uint64_t frame);

static void mirror_log(uint64_t frame);
static void shadow_log(uint64_t frame);
static int dead_pending(void);

static void vram_log(uint64_t frame);

void vk_mem_census(uint64_t frame) {
    static uint64_t window_start;
    // Every 600 frames with XC2_TRACE=perf, else every 3600 (about a minute): a long session's device-local memory
    // grows (on the PS5 past the 8 GiB heap, where pools' mirrors went to host memory), and perf is too heavy there
    if (frame && frame % ((rt_trace & RT_TRACE_PERF) ? 600 : 3600) == 0) vram_log(frame);
    if ((rt_trace & RT_TRACE_PERF) && !vk_mirror_on) dirty_frame(frame);
    if ((rt_trace & RT_TRACE_PERF) ? frame % 60 == 0 : frame == 600 || frame == 1800)
        mirror_log(frame), shadow_log(frame);   // mirror_log also logs the write-watch line
    if (frame == 1200) {   // loading is over: the first window starts here
        for (int c = 0; c < VK_MCLS_N; c++)
            for (int u = 0; u < VK_MUSE_N; u++) plat_xchg64(&traffic[c][u], 0);
        window_start = frame;
        return;
    }
    // Frame 600 as well: runs on slow machines end before 1800.
    if (frame != 600 && (frame % 1800 || !(frame == 1800 || (rt_trace & RT_TRACE_PERF)))) return;
    typedef struct { int kind; uint32_t flags; uint64_t n, bytes; } Group;
    Group g[64];
    int ng = 0;
    uint64_t total[4] = {0}, count[4] = {0};
    plat_mutex_lock_shared(&pool_lock);
    for (int i = 0; i < pool_index.n; i++) {
        const PoolRec *r = pool_index.e[i].buf;
        int j = 0;
        while (j < ng && (g[j].kind != r->kind || g[j].flags != r->flags)) j++;
        if (j == ng && ng < 64) g[ng++] = (Group){r->kind, r->flags, 0, 0};
        if (j < ng) g[j].n++, g[j].bytes += r->size;
        total[r->kind] += r->size, count[r->kind]++;
    }
    plat_mutex_unlock_shared(&pool_lock);
    rt_log("mem: census at frame %llu: import %llu pools %.1f MiB (%d without a GPU buffer), physical %llu pools %.1f MiB, "
           "virtual %llu pools %.1f MiB of address space",
           (unsigned long long)frame, (unsigned long long)count[POOL_IMPORT], total[POOL_IMPORT] / 1048576.0,
           n_import_failures, (unsigned long long)count[POOL_PHYS], total[POOL_PHYS] / 1048576.0,
           (unsigned long long)count[POOL_VIRT], total[POOL_VIRT] / 1048576.0);
    static const char *const kinds[] = {"", "import", "physical", "virtual"};
    for (int j = 0; j < ng; j++) {
        char f[160];
        flag_names(g[j].flags, f, sizeof f);
        rt_log("mem:   %s %#x %s: %llu pools, %.1f MiB", kinds[g[j].kind], g[j].flags, f, (unsigned long long)g[j].n,
               g[j].bytes / 1048576.0);
    }
    uint64_t frames = window_start && frame > window_start ? frame - window_start : frame;
    static const char *const cls[] = {"", "host CPU_NO_ACCESS", "host CPU_UNCACHED", "host CPU_CACHED", "device", "scratch"};
    rt_log("mem: traffic per frame over %llu frames, MiB (bound ranges, not bytes read): class: vertex index uniform "
           "storage indirect copy-src gpu-write cpu-read", (unsigned long long)frames);
    for (int c = 1; c < VK_MCLS_N; c++) {
        double v[VK_MUSE_N];
        for (int u = 0; u < VK_MUSE_N; u++) v[u] = plat_xchg64(&traffic[c][u], 0) / 1048576.0 / (double)(frames ? frames : 1);
        rt_log("mem:   %s: %.2f %.2f %.2f %.2f %.3f %.2f %.2f %.3f", cls[c], v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
    }
    window_start = frame;
}

int vk_mem_vram(uint64_t *used, uint64_t *budget, int *exact) {
    VkCtx *c = vk_ctx();
    *used = *budget = 0, *exact = 0;
    if (!c) return 0;
    const VkPhysicalDeviceMemoryProperties *mp = &c->mem_props;
    if (c->has_memory_budget) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT b = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &b};
        vkGetPhysicalDeviceMemoryProperties2(c->phys, &p2);
        for (uint32_t h = 0; h < p2.memoryProperties.memoryHeapCount && h < VK_MAX_MEMORY_HEAPS; h++)
            if (p2.memoryProperties.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                *used += b.heapUsage[h], *budget += b.heapBudget[h];
        if (c->vram_held && *budget > c->vram_held && *used >= c->vram_held)   // XC2_VRAM_LIMIT
            *used -= c->vram_held, *budget -= c->vram_held;
        *exact = 1;
        return *budget != 0;
    }
    VmaBudget vb[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(c->vma, vb);
    for (uint32_t h = 0; h < mp->memoryHeapCount && h < VK_MAX_MEMORY_HEAPS; h++)
        if (mp->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            *used += vb[h].statistics.blockBytes, *budget += mp->memoryHeaps[h].size;
    return *budget != 0;
}

// ---------------------------------------------------------------- page write generations
// Two-level table over the guest address space (below 2^39): 256 MiB chunks of 65,536 page generations, allocated
// when a page of the chunk is first stamped. 0 = never stamped.
#define GEN_CHUNK_SHIFT 28
#define GEN_PAGE_SHIFT 12
#define GEN_CHUNKS (RT_ADDRESS_LIMIT >> GEN_CHUNK_SHIFT)
#define GEN_PER_CHUNK (1u << (GEN_CHUNK_SHIFT - GEN_PAGE_SHIFT))
static uint32_t *gen_chunk[GEN_CHUNKS];
static uint32_t gen_now;                 // last generation handed out
// gen_lock held exclusively: hands out the next generation. The store is atomic because vk_mem_gpu_pending reads
// gen_now without the lock; the lock still keeps each generation one caller's.
static uint32_t gen_next(void) { return __atomic_add_fetch(&gen_now, 1, __ATOMIC_RELEASE); }
static PlatMutex gen_lock = PLAT_MUTEX_INIT;
// The written pages one query returns (gen_lock held): 64K pages, 256 MiB of them, so one call answers the ranges the
// capture and the texture checks query.
#define GEN_PAGES_CAP (1u << 16)
static uint64_t *gen_pages;
// The newest generation stamped on any page of each 2 MiB region (the write-watch snapshot regions below): the mirror
// sync skips regions with nothing newer than its pool's mirror.
#define REG_SHIFT 21
static uint32_t reg_max[RT_ADDRESS_LIMIT >> REG_SHIFT];

// Every write-watch query of the generation table (gen_lock held exclusively): calls, bytes and time since the last
// mirror summary, all consumers together; the queries that found written pages (they also flush TLBs) apart.
static uint64_t ww_calls, ww_bytes, ww_ticks, ww_dirty_calls, ww_dirty_ticks, ww_pages;

static uint64_t ww_query(uint64_t addr, uint64_t size) {
    if (!gen_pages && !(gen_pages = malloc(GEN_PAGES_CAP * sizeof *gen_pages)))
        rt_fatal("vk: out of memory for the write-watch query");
    uint64_t t0 = qpc(), c0 = callcap_on() ? callcap_now() : 0;
    uint64_t n = mem_written_pages(addr, size, gen_pages, GEN_PAGES_CAP);
    uint64_t dt = qpc() - t0;
    ww_ticks += dt, ww_calls++, ww_bytes += size;
    if (n && n != UINT64_MAX) ww_dirty_calls++, ww_dirty_ticks += dt, ww_pages += n;
    if (c0 && n != UINT64_MAX) {   // XC2_CALLCAP (callcap.h CC_WWQUERY): the range and the pages found written in it
        uint64_t ns = callcap_now() - c0;
        static uint32_t *idx;   // gen_lock held
        if (!idx && !(idx = malloc(GEN_PAGES_CAP * sizeof *idx))) return n;
        for (uint64_t k = 0; k < n; k++) idx[k] = (uint32_t)((gen_pages[k] - addr) >> 12);
        CcWwQuery q = {size, n, GEN_PAGES_CAP};
        CcBlob b[2] = {{&q, sizeof q}, {idx, n * sizeof *idx}};
        callcap_add(CC_WWQUERY, ns, b, 2);
    }
    return n;
}

// Frozen regions: a 2 MiB region whose pages nothing wrote for freeze_idle submissions is made read-only
// (memory.c mem_freeze), and write-watch queries skip it until a write or a file read thaws it. Most of the pool memory
// the mirror and the texture checks cover is static (meshes, textures), and a query costs about 1 us per MiB (4-5 on an
// 8th-gen i7), so this keeps the queries to the regions the CPU writes. The region need not lie wholly in pools: NVN
// pools are small and not 2 MiB aligned, so most regions also hold other guest memory, and a rule that refused those
// left 340 of 436 queried MiB a frame unfrozen in town although nothing had written them for 300 submissions. The
// other memory is safe to freeze for the same reason pools are: the only kernel writes into guest memory are file
// reads, which thaw their buffer first (fs_host.c, romfs.c), and every user-mode write faults and thaws.
#define FREEZE_PER_SUB 32
static int freeze_idle;                       // 0: off
static uint32_t ww_ep = 1;                    // gen_lock: the submission being recorded (vk_mem_mirror_begin)
static uint32_t reg_last[RT_ADDRESS_LIMIT >> REG_SHIFT];    // gen_lock: ww_ep of the region's last stamp
static uint32_t reg_tried[RT_ADDRESS_LIMIT >> REG_SHIFT];   // gen_lock: ww_ep of its last freeze candidacy
static uint32_t *fcand;                       // gen_lock: regions to try at the next freeze pass
static int nfcand, cfcand;
static uint64_t n_frz_refused;                // gen_lock: candidates mem_freeze refused
static int freeze_held, freeze_saved;         // gen_lock: a capture holds freezing off; the setting it restores

// The replay record (replay_rec.c) holds freezing off while a capture runs. A frozen page's first write thaws it without a
// stamp, so the capture would miss that write. On: every frozen region is thawed now and none freezes until off, which
// restores the setting the run had.
void vk_mem_capture_hold(int on) {
    plat_mutex_lock(&gen_lock);
    if (on && !freeze_held) {
        freeze_held = 1, freeze_saved = freeze_idle, freeze_idle = 0;
        mem_thaw(0, RT_ADDRESS_LIMIT);
    } else if (!on && freeze_held) {
        freeze_held = 0, freeze_idle = freeze_saved;
    }
    plat_mutex_unlock(&gen_lock);
}

static uint32_t *gen_slot(uint64_t page_addr, int create) {
    uint64_t ci = page_addr >> GEN_CHUNK_SHIFT;
    if (ci >= GEN_CHUNKS) return NULL;
    if (!gen_chunk[ci]) {
        if (!create) return NULL;
        gen_chunk[ci] = calloc(GEN_PER_CHUNK, sizeof(uint32_t));
        if (!gen_chunk[ci]) rt_fatal("vk: out of memory for page generations");
    }
    return &gen_chunk[ci][(page_addr >> GEN_PAGE_SHIFT) & (GEN_PER_CHUNK - 1)];
}

// gen_lock held exclusively; g is the newest generation handed out.
static void stamp_page(uint64_t a, uint32_t g) {
    uint32_t *s = gen_slot(a, 1);
    if (!s) return;
    *s = g;
    reg_max[a >> REG_SHIFT] = g;
    reg_last[a >> REG_SHIFT] = ww_ep;
}

static void stamp_range(uint64_t lo, uint64_t hi, uint32_t g) {
    for (uint64_t a = lo; a < hi; a += 1ull << GEN_PAGE_SHIFT) stamp_page(a, g);
}

// Write-watch query of [lo, hi), stamping its written pages with g (gen_lock held exclusively). One call over the whole
// range: a call costs about 0.7 us on top of its walk, and the streaming captures queried a 654 MiB pool in 164 pieces of
// 4 MiB (offline, 656 MiB with up to 2048 pages written: 0.82 instead of 0.93 ms). A call that fills gen_pages asks
// again over the same range: the query resets the bits of the pages it returns and keeps the others, so the next call
// returns the rest whatever order GetWriteWatch lists pages in (it does not document one). That walks the range again
// only after 256 MiB were written. 0 when the range is not write-watched.
static int query_stamp(uint64_t lo, uint64_t hi, uint32_t g) {
    for (;;) {
        uint64_t n = ww_query(lo, hi - lo);
        if (n == UINT64_MAX) return 0;
        for (uint64_t k = 0; k < n; k++) stamp_page(gen_pages[k], g);
        if (n < GEN_PAGES_CAP) return 1;
    }
}

void vk_guest_written(uint64_t addr, uint64_t size) {
    if (!size || nvn_gpu_only(addr)) return;
    uint64_t lo = addr & ~0xfffull, hi = (addr + size + 0xfff) & ~0xfffull;
    plat_mutex_lock(&gen_lock);
    stamp_range(lo, hi, gen_next());
    plat_mutex_unlock(&gen_lock);
}

int vk_mem_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    if (!size) { *now = since; return 0; }
    uint64_t lo = addr & ~0xfffull, hi = (addr + size + 0xfff) & ~0xfffull;
    plat_mutex_lock(&gen_lock);
    uint32_t g = gen_next();
    int tracked = 1, frozen = 1;
    for (uint64_t a = lo & ~((1ull << REG_SHIFT) - 1); a < hi && frozen; a += 1ull << REG_SHIFT) frozen = mem_frozen(a);
    if (!frozen) tracked = query_stamp(lo, hi, g);
    int changed = 0;
    for (uint64_t a = lo; tracked && a < hi && !changed; a += 1ull << GEN_PAGE_SHIFT) {
        uint32_t *s = gen_slot(a, 0);
        if (s && *s > since) changed = 1;
    }
    plat_mutex_unlock(&gen_lock);
    *now = g;
    return tracked ? changed : -1;
}

// Replay recording (replay_rec.c): the pages of [lo, hi) the CPU wrote since generation `since`, found the way the
// submit-time capture finds them: ww_query stamps every page written since its last query with a new generation, and
// the pages whose generation is newer than since are the new writes, whoever's query stamped them. page(ctx, addr) is
// called for each readable committed page among them, in address order; a page the game gave back (not committed) is
// left to the decommit record. Returns the generation to pass as since next time.
uint32_t vk_mem_record_pages(uint32_t since, uint64_t lo, uint64_t hi, void (*page)(void *ctx, uint64_t addr), void *ctx) {
    // A query returns at most as many pages as its buffer holds, and each call walks the whole range: a buffer of
    // 64K pages (512 KiB) needs a sixty-fourth of the calls the 1K buffer of the game's own queries would.
    static uint64_t *buf;
    static uint64_t buf_n = 1u << 16;
    plat_mutex_lock(&gen_lock);
    if (!buf) buf = malloc(buf_n * sizeof *buf);
    if (!buf) rt_fatal("vk: out of memory for the page query of a replay record");
    uint32_t g = gen_next();
    uint64_t n;
    do {
        n = mem_written_pages(lo, hi - lo, buf, buf_n);
        if (n == UINT64_MAX) {
            rt_log("rec: %#llx+%#llx is not write-watched: its writes are not recorded", (unsigned long long)lo,
                   (unsigned long long)(hi - lo));
            break;
        }
        for (uint64_t k = 0; k < n; k++) stamp_page(buf[k], g);
    } while (n == buf_n);
    for (uint64_t r = lo >> REG_SHIFT; r <= (hi - 1) >> REG_SHIFT; r++) {
        if (reg_max[r] <= since) continue;   // nothing in this 2 MiB region is newer
        uint64_t a = r << REG_SHIFT, end = a + (1ull << REG_SHIFT);
        if (a < lo) a = lo;
        if (end > hi) end = hi;
        // plat_mem_state reports how far the page's state holds, so one query covers a run of pages: a no-access page
        // cannot be copied, and only readable pages are passed on.
        for (uint64_t p = a; p < end;) {
            uint64_t e;
            int st = plat_mem_state(p, end, &e);
            if (e <= p) e = p + 0x1000;
            int readable = st == PLAT_PROT_READ || st == PLAT_PROT_RW;
            for (; p < e && p < end; p += 0x1000) {
                const uint32_t *s = gen_slot(p, 0);
                if (readable && s && *s > since) page(ctx, p);
            }
        }
    }
    plat_mutex_unlock(&gen_lock);
    return g;
}

// Write-watch snapshots per submission: the guest address space in 2 MiB regions, each queried at most once per epoch
// (a guest submission), at the first check that covers it. A query costs about 1.3 us plus 0.55 us per MiB, so one per
// region instead of one per texture. The snapshot only adds observations to the generation table: a page written
// before it carries a generation newer than any check before it, and a page written after it keeps its OS bit until
// the next query over it (at the latest the next epoch's snapshot).
#define SNAP_SHIFT 21
#define SNAP_REGIONS (RT_ADDRESS_LIMIT >> SNAP_SHIFT)
static uint32_t snap_at[SNAP_REGIONS];      // epoch of the region's last snapshot; 0 never
static uint8_t snap_untracked[SNAP_REGIONS];
// Shadow captures (gen_lock): the generation after the last submit-time capture that queried the region. A capture at
// least as new as the submission being replayed (cur_gen) already stamped every write to it up to that submit call, so
// the replay's own snapshot of the region would only repeat the query (a PAGEMAP_SCAN, a fifth of the replay thread
// on the Steam Deck); writes after it are the next capture's.
static uint32_t snap_capgen[SNAP_REGIONS];
#define SNAP_FROZEN_SPAN 16u   // frozen 2 MiB regions one capture query may span (snap_regions)
static uint32_t cur_gen;               // replay: its gen (0: none, as in the probes' own submissions)
static uint64_t n_snap_checks, n_snap_calls, n_snap_untracked;

// gen_lock held exclusively. Queries the regions r0..r1 that were not snapped in epoch, one query per run of them;
// returns the number of queries. Epoch 0 (the submit-time capture, vk_mem_capture) queries every region that is not
// frozen and leaves the epochs alone: the capture runs on the submitting thread, the epochs are the replay's.
static uint64_t snap_regions(uint64_t r0, uint64_t r1, uint32_t epoch) {
    uint32_t g = 0;
    uint64_t calls = 0;
    for (uint64_t r = r0; r <= r1;) {
        if (epoch && snap_at[r] == epoch) { r++; continue; }
        if (epoch && cur_gen && snap_capgen[r] >= cur_gen) {   // the capture queried it (snap_capgen)
            snap_at[r] = epoch;
            r++;
            continue;
        }
        if (mem_frozen(r << SNAP_SHIFT)) {   // nothing in it changed since its freeze
            if (epoch) snap_at[r] = epoch;
            snap_untracked[r] = 0;
            r++;
            continue;
        }
        uint64_t k = r;   // one query over a run of regions not seen in this epoch
        while (k + 1 <= r1 && (!epoch || snap_at[k + 1] != epoch) && !mem_frozen((k + 1) << SNAP_SHIFT)) k++;
        // The capture's query also spans up to SNAP_FROZEN_SPAN frozen regions to the next region that is not frozen.
        // The reset of a query costs a TLB flush on every processor the process runs on, about 15 us and up to 130 us
        // a call against about 2 us a MiB for the walk, and the flush also costs the other threads their TLB entries;
        // frozen regions in a pool cut its run into pieces, about 20 queries a frame on the walk route, 8 this way.
        // A frozen region has no written pages to return, and one thawed meanwhile is stamped like any other.
        while (!epoch) {
            uint64_t j = k + 1;
            while (j <= r1 && j - k <= SNAP_FROZEN_SPAN && mem_frozen(j << SNAP_SHIFT)) j++;
            if (j > r1 || j - k > SNAP_FROZEN_SPAN) break;
            k = j;
            while (k + 1 <= r1 && !mem_frozen((k + 1) << SNAP_SHIFT)) k++;
        }
        uint64_t a = r << SNAP_SHIFT, b = (k + 1) << SNAP_SHIFT;
        if (!g) g = gen_next();
        int tracked = query_stamp(a, b, g);
        calls++;
        for (uint64_t j = r; j <= k; j++) {
            if (epoch) snap_at[j] = epoch;
            if (!epoch && mem_frozen(j << SNAP_SHIFT)) {   // a frozen region the query spanned
                snap_untracked[j] = 0;
                continue;
            }
            snap_untracked[j] = (uint8_t)!tracked;
            if (tracked && freeze_idle && ww_ep - reg_last[j] >= (uint32_t)freeze_idle &&
                ww_ep - reg_tried[j] >= (uint32_t)freeze_idle) {
                reg_tried[j] = ww_ep;
                if (nfcand == cfcand) grow((void **)&fcand, &cfcand, sizeof *fcand);
                fcand[nfcand++] = (uint32_t)j;
            }
        }
        r = k + 1;
    }
    return calls;
}

int vk_mem_changed_snap(uint64_t addr, uint64_t size, uint32_t since, uint32_t epoch, uint32_t *now) {
    if (!size) { *now = since; return 0; }
    uint64_t lo = addr & ~0xfffull, hi = (addr + size + 0xfff) & ~0xfffull;
    uint64_t r0 = lo >> SNAP_SHIFT, r1 = (hi - 1) >> SNAP_SHIFT;
    if (!epoch || r1 >= SNAP_REGIONS) return vk_mem_changed(addr, size, since, now);
    int excl = 0;
    plat_mutex_lock_shared(&gen_lock);
    for (uint64_t r = r0; r <= r1; r++)
        if (snap_at[r] != epoch) { excl = 1; break; }
    if (excl) {
        plat_mutex_unlock_shared(&gen_lock);
        plat_mutex_lock(&gen_lock);
        n_snap_calls += snap_regions(r0, r1, epoch);
    }
    int untracked = 0, changed = 0;
    for (uint64_t r = r0; r <= r1; r++) untracked |= snap_untracked[r];
    // Pages only in regions stamped after since (reg_max; REG_SHIFT is SNAP_SHIFT): an unchanged texture of 4 MiB was
    // 1,024 page reads, at about 1,100 texture checks a frame.
    for (uint64_t r = r0; !untracked && r <= r1 && !changed; r++) {
        if (reg_max[r] <= since) continue;
        uint64_t a = r << REG_SHIFT > lo ? r << REG_SHIFT : lo, b = (r + 1) << REG_SHIFT < hi ? (r + 1) << REG_SHIFT : hi;
        for (; a < b && !changed; a += 1ull << GEN_PAGE_SHIFT) {
            uint32_t *s = gen_slot(a, 0);
            if (s && *s > since) changed = 1;
        }
    }
    *now = gen_now;   // every observation so far is in the table
    __atomic_add_fetch(&n_snap_checks, 1, __ATOMIC_RELAXED);
    if (untracked) __atomic_add_fetch(&n_snap_untracked, 1, __ATOMIC_RELAXED);
    if (excl) plat_mutex_unlock(&gen_lock);
    else plat_mutex_unlock_shared(&gen_lock);
    return untracked ? -1 : changed;
}

void vk_mem_snap_stats(uint64_t *checks, uint64_t *calls, uint64_t *untracked) {
    *checks = __atomic_exchange_n(&n_snap_checks, 0, __ATOMIC_RELAXED);
    *calls = __atomic_exchange_n(&n_snap_calls, 0, __ATOMIC_RELAXED);
    *untracked = __atomic_exchange_n(&n_snap_untracked, 0, __ATOMIC_RELAXED);
}

// ---------------------------------------------------------------- dirty census (XC2_TRACE=perf)
// What a device-local mirror of the buffer-bound pools would upload. The replay notes every
// imported pool it binds as a vertex, index, uniform, storage or indirect buffer (vk_mem_bound_note). At the start of
// each submit one write-watch query per run of such pools stamps the pages written since with a new generation, in the
// shared generation table (no second consumer of the OS bits: texture checks see the stamps), and the pages of those
// pools are counted:
// - eager: pages stamped after the previous submit's scan, in every buffer-bound pool (upload at every submit);
// - lazy: pages stamped after the pool's previous count, in pools the previous submit bound (upload when bound);
// - first use: the size of a pool the first time it is bound (a mirror copies the whole pool then).
// Classes: CPU_CACHED, CPU_UNCACHED, other (CPU_NO_ACCESS). Logged as `mem: dirty` every 60 frames.
#define DIRTY_UNSYNCED UINT32_MAX
#define DIRTY_GAP 0x100000ull   // pools closer than this share one query (the gap's pages are stamped too)
#define DIRTY_WIN 60
enum { DC_CACHED, DC_UNC, DC_OTHER, DC_N };
typedef struct {
    uint64_t eager[DC_N], lazy[DC_N], first[DC_N];
    uint64_t submits, queries, scan_ns, sub_max, frames;
} DirtyAcc;
static uint32_t dirty_sub = 1, dirty_gen;   // submit lock: the current submit number, generation of the last scan
static uint64_t first_pending[DC_N], ever_n[DC_N], ever_bytes[DC_N];   // submit lock
static PoolRec **dlist;                     // submit lock: the buffer-bound pools of a scan
static int dcap;
static PlatMutex dirty_lock = PLAT_MUTEX_INIT;   // everything below
static DirtyAcc dfr, dwin;                  // this frame, this window
static uint32_t dwin_kib[DIRTY_WIN][DC_N];  // eager KiB of each frame of the window
static uint64_t live_n[DC_N], live_bytes[DC_N], live_untracked, ever_snap_n[DC_N], ever_snap_bytes[DC_N];

static int dc_class(const PoolRec *r) {
    int c = rec_class(r);
    return c == VK_MCLS_HOST_CACHED ? DC_CACHED : c == VK_MCLS_HOST_UNC ? DC_UNC : DC_OTHER;
}

void vk_mem_bound_note(void *pool) {
    PoolRec *r = pool;
    if (r->bound_sub == dirty_sub) return;
    r->bound_sub = dirty_sub;
    if (r->bufbound) return;
    r->bufbound = 1, r->synced_gen = DIRTY_UNSYNCED;
    int k = dc_class(r);
    ever_n[k]++, ever_bytes[k] += r->size, first_pending[k] += r->size;
}

static uint64_t page_lo(const PoolRec *r) { return r->lo & ~0xfffull; }
static uint64_t page_hi(const PoolRec *r) { return (r->lo + r->size + 0xfff) & ~0xfffull; }

// ---------------------------------------------------------------- shadow storage
// Where importing guest memory costs too much (Linux: re-protecting pages that amdgpu imported as a userptr
// invalidates the buffer, about 1.3 ms per 16 MiB at the next submit, and the import's write pinning clears the
// write watch), a CPU-visible pool gets a host-visible buffer of its own instead, at the offsets the import would have:
// - CPU -> shadow: right before each submit (vk_mem_shadow_sync), the pools the replay resolved since the last one are
//   queried for written pages; pages stamped after a pool's sgen are copied in by the CPU.
// - GPU -> guest: the replay notes each GPU write into CPU-visible memory at record time (vk_mem_gpu_pending) and
//   reports it at the fence (vk_gpu_written), which copies those bytes back into guest memory. Until then the CPU
//   copies skip them: a page the CPU and the GPU both write keeps the GPU's bytes.
// XC2_SHADOW=1/0 forces the mode on or off; the default is on for Linux.
//
// Submit-time captures (XC2_SHADOW_CAPTURE=1): instead of the per-part sync, the game's submit call copies the pages
// written since each shadow's sgen into a staging arena (vk_mem_capture), and the replay's first prologue of that
// submission copies the arena into the shadows on the GPU, in queue order (apply_shadow). The shadows then hold the
// CPU's bytes as of the submit call, as the VRAM mirrors do, so vk_mem_snapshots is true: the replay runs on its own
// thread and the frame guard goes. A GPU-ordered copy rather than a CPU one: the previous frame's draws may still read
// the shadow, and XC2 rewrites its data for the next frame with no fence.
typedef struct { uint64_t lo, hi; uint32_t g, sub; uint8_t *snap; } SRange;   // g: the page generation when the GPU
                                     // write was recorded; sub: the replay's submission then (s_sub); snap: the
                                     // shadow's bytes then (XC2_SHADOW_WB=diff)
static PlatMutex shadow_lock = PLAT_MUTEX_INIT;   // after pool_lock; before gen_lock
static PoolRec **stouch;                          // shadow_lock: pools resolved since the last sync
static int nstouch, cstouch;
static SRange *spend;                             // shadow_lock: GPU writes recorded and not copied back yet
static int nspend, cspend;
static int64_t s_live_n, s_live_bytes;            // shadow_lock
static uint64_t s_syncs, s_copied, s_queries, s_untracked, s_wb_bytes, s_ticks;   // shadow_lock: since the last log
// XC2_SHADOW_DIAG=1 (diagnostics, shadow_lock): what the fence write-backs do to bytes the CPU wrote while the GPU write
// was in flight. pend: GPU-written ranges recorded (count, bytes, largest); skip: guest bytes a CPU->shadow sync left out
// because a GPU write over them was pending; cpu_pages: write-back pages the CPU wrote in flight; clob: bytes of those the
// write-back changed (the CPU's newer bytes reverted to the shadow's). XC2_SHADOW_WB_SKIP_CPU=1 leaves such pages out of
// the write-back (the CPU's bytes win).
static int s_diag = -1, s_wb_skip_cpu = -1;
// Diff write-back (the default): a GPU-written range keeps a copy of its shadow bytes from record time, which the CPU's
// writes were copied into first (vk_mem_gpu_pending), and the fence
// write-back copies only the bytes the GPU changed. The recorded range is the whole bound storage range (often far more
// than the shader writes), and the CPU keeps writing it for the next frame while the GPU runs: a whole-range copy put
// the shadow's older bytes over those writes (about 2.3 KB a frame on the Steam Deck title screen). On the Deck the GPU
// changes about 16 % of the bytes recorded (23 of 148 MiB per 60 frames), at no measurable frame cost.
// XC2_SHADOW_WB=full copies the whole range back, as before.
static int s_wb_diff = -1;
static uint64_t s_diff_bytes;   // shadow_lock: bytes the diff write-backs copied
static int wb_diff_on(void) {
    if (s_wb_diff < 0) {
        const char *e = getenv("XC2_SHADOW_WB");
        s_wb_diff = !(e && !strcmp(e, "full"));
        if (!s_wb_diff) rt_log("mem: shadow write-backs copy the whole range (XC2_SHADOW_WB=full)");
    }
    return s_wb_diff;
}
static int shadow_cap;              // XC2_SHADOW_CAPTURE: submit-time captures (above)
static uint32_t s_sub;              // replay: its submission number, bumped in vk_mem_mirror_begin
// Write-backs done (vk_gpu_written) that a capture taken before them may predate: its bytes there are older than the
// GPU's and are left out when it is applied. seq counts write-backs; a capture keeps the count before its copy.
typedef struct { uint64_t lo, hi, seq; } SDone;
static SDone *sdone;                // shadow_lock
static int nsdone, csdone;
static volatile uint64_t s_wbseq;   // shadow_lock to write, atomic to read
static void shadow_overlay(uint64_t addr, uint64_t size, uint8_t *snap);
// Diff write-back snapshots come from size classes of powers of two that are kept for reuse: a fresh malloc of the
// bound range (about 2.5 MiB a frame on the Deck, many blocks over glibc's mmap threshold) page-faulted on every first
// write, 7 % of the asynchronous replay thread. A block's class is in the 16 bytes before it.
#define SNAP_CLASSES 40
static void *snap_free_list[SNAP_CLASSES];
static PlatMutex snap_lock = PLAT_MUTEX_INIT;
static uint8_t *snap_alloc(uint64_t size) {
    int k = 4;
    while ((1ull << k) < size) k++;
    if (k >= SNAP_CLASSES) return NULL;
    plat_mutex_lock(&snap_lock);
    void *b = snap_free_list[k];
    if (b) snap_free_list[k] = *(void **)((uint8_t *)b + 16);   // the link is in the data (snap_release)
    plat_mutex_unlock(&snap_lock);
    if (!b) {
        if (!(b = malloc((1ull << k) + 16))) return NULL;
        *(int *)b = k;
    }
    return (uint8_t *)b + 16;
}
static void snap_release(uint8_t *p) {
    if (!p) return;
    void *b = p - 16;
    int k = *(int *)b;
    plat_mutex_lock(&snap_lock);
    *(void **)p = snap_free_list[k];   // the link lives in the block's data: the class header stays
    snap_free_list[k] = p - 16;
    plat_mutex_unlock(&snap_lock);
}
static void sapl_prune(void);
static uint64_t s_pend_n, s_pend_bytes, s_pend_max, s_skip_bytes, s_wb_n, s_cpu_pages, s_clob_bytes, s_wb_skipped;
#define S_TOP 6
static struct { uint64_t addr, size, clob, n; } s_top[S_TOP];

static int shadow_pool(VkCtx *c, PoolRec *r, uint64_t addr, uint64_t size) {
    r->import_lo = addr & ~0xfffull;
    r->import_hi = (addr + size + 0xfff) & ~0xfffull;
    uint64_t n = r->import_hi - r->import_lo;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = pool_usage(c),
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    // Cached where the device has it: the fence copies read it back on the CPU.
    VmaAllocationCreateInfo ai = {.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                  .requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                  .preferredFlags = VK_MEMORY_PROPERTY_HOST_CACHED_BIT};
    VmaAllocationInfo info;
    VkResult res = vmaCreateBuffer(c->vma, &bi, &ai, &r->buf, &r->salloc, &info);
    if (res != VK_SUCCESS) {
        rt_log("vk: pool %#llx+%#llx: shadow allocation failed (%d)", (unsigned long long)addr, (unsigned long long)size,
               (int)res);
        r->buf = VK_NULL_HANDLE, r->salloc = NULL;
        return 0;
    }
    r->smap = info.pMappedData;
    plat_mutex_lock(&gen_lock);
    r->sgen = gen_now;   // the copy below holds every write stamped so far; later stamps are copied again
    plat_mutex_unlock(&gen_lock);
    memcpy(r->smap, (const void *)(uintptr_t)r->import_lo, n);
    plat_mutex_lock(&shadow_lock);
    s_live_n++, s_live_bytes += (int64_t)n;
    plat_mutex_unlock(&shadow_lock);
    plat_inc32(&n_imports);
    return 1;
}

static void shadow_touch(PoolRec *r) {
    plat_mutex_lock(&shadow_lock);
    if (!r->stouched) {
        if (nstouch == cstouch) grow((void **)&stouch, &cstouch, sizeof *stouch);
        stouch[nstouch++] = r;
        r->stouched = 1;
    }
    plat_mutex_unlock(&shadow_lock);
}

// vk_pool_fini, after the pool left the index: off the touched list before its record goes.
static void shadow_forget(PoolRec *r) {
    plat_mutex_lock(&shadow_lock);
    for (int i = 0; i < nstouch; i++)
        if (stouch[i] == r) { stouch[i] = stouch[--nstouch]; break; }
    s_live_n--, s_live_bytes -= (int64_t)(r->import_hi - r->import_lo);
    plat_mutex_unlock(&shadow_lock);
}

// shadow_lock held: copies guest [a, b) into the shadow, leaving out the bytes of GPU writes not copied back yet
// (spend from index i on).
static void shadow_copy(PoolRec *r, uint64_t a, uint64_t b, int i) {
    for (; i < nspend; i++)
        if (spend[i].lo < b && spend[i].hi > a) {
            if (spend[i].lo > a) shadow_copy(r, a, spend[i].lo, i + 1);
            if (spend[i].hi < b) shadow_copy(r, spend[i].hi, b, i + 1);
            s_skip_bytes += (spend[i].hi < b ? spend[i].hi : b) - (spend[i].lo > a ? spend[i].lo : a);
            return;
        }
    memcpy(r->smap + (a - r->import_lo), (const void *)(uintptr_t)a, b - a);
    s_copied += b - a;
}

// Replay thread: the mirror of r is about to copy these regions (srcOffset, size) out of r's shadow on the GPU. A
// mirrored pool is not synced each part (shadow_wants_touch), so the regions get the CPU's bytes here; GPU writes not
// copied back yet stay as they are (shadow_copy leaves pending ranges out), as in the per-part sync.
static void shadow_fresh(PoolRec *r, const VkBufferCopy *m, int k) {
    if (!shadow_on || !r->smap) return;
    plat_mutex_lock(&shadow_lock);
    for (int j = 0; j < k; j++) {
        uint64_t a = r->import_lo + m[j].srcOffset;
        shadow_copy(r, a, a + m[j].size, 0);
    }
    plat_mutex_unlock(&shadow_lock);
}

// shadow_lock and gen_lock held: stamps the pool's written pages and copies those newer than its shadow.
static void shadow_sync_pool(PoolRec *r) {
    uint64_t lo = r->import_lo, hi = r->import_hi;
    uint32_t g = gen_next();
    int tracked = 1;
    for (uint64_t a = lo; a < hi;) {   // one query per run of regions that are not frozen
        uint64_t b = (a | ((1ull << REG_SHIFT) - 1)) + 1;
        if (b > hi) b = hi;
        if (mem_frozen(a)) { a = b; continue; }
        while (b < hi && !mem_frozen(b)) b = b + (1ull << REG_SHIFT) < hi ? b + (1ull << REG_SHIFT) : hi;
        s_queries++;
        if (!query_stamp(a, b, g)) tracked = 0;
        a = b;
    }
    uint32_t since = r->sgen;
    r->sgen = gen_now;
    if (!tracked) {   // nothing tells which pages changed: all of them
        s_untracked++;
        shadow_copy(r, lo, hi, 0);
        return;
    }
    uint64_t run = 0;
    for (uint64_t k = lo >> REG_SHIFT; k <= (hi - 1) >> REG_SHIFT; k++) {
        uint64_t a = k << REG_SHIFT, b = a + (1ull << REG_SHIFT);
        if (a < lo) a = lo;
        if (b > hi) b = hi;
        const uint32_t *ch = gen_chunk[a >> GEN_CHUNK_SHIFT];   // a 2 MiB region lies in one chunk
        if (reg_max[k] <= since || !ch) {
            if (run) shadow_copy(r, run, a, 0), run = 0;
            continue;
        }
        for (uint64_t x = a; x < b; x += 1ull << GEN_PAGE_SHIFT) {
            int dirty = ch[(x >> GEN_PAGE_SHIFT) & (GEN_PER_CHUNK - 1)] > since;
            if (dirty && !run) run = x;
            else if (!dirty && run) shadow_copy(r, run, x, 0), run = 0;
        }
    }
    if (run) shadow_copy(r, run, hi, 0);
}

void vk_mem_shadow_sync(void) {
    if (!shadow_on) return;
    uint64_t t0 = qpc();
    plat_mutex_lock(&shadow_lock);
    if (shadow_cap) {   // the submit-time capture brought the shadows up to date: forget the touched list
        for (int i = 0; i < nstouch; i++) stouch[i]->stouched = 0;
        nstouch = 0;
        plat_mutex_unlock(&shadow_lock);
        return;
    }
    if (nstouch) {
        plat_mutex_lock(&gen_lock);
        for (int i = 0; i < nstouch; i++) shadow_sync_pool(stouch[i]), stouch[i]->stouched = 0;
        plat_mutex_unlock(&gen_lock);
        s_syncs += (uint64_t)nstouch;
        nstouch = 0;
    }
    s_ticks += qpc() - t0;
    plat_mutex_unlock(&shadow_lock);
}

// shadow_lock held: the write-back of [addr, addr+size) with the diagnostics and/or the skip of pages the CPU wrote
// since the GPU write was recorded (its spend entry's g).
static void shadow_wb_checked(PoolRec *r, uint64_t addr, uint64_t size) {
    uint32_t since = UINT32_MAX;
    for (int i = 0; i < nspend; i++)
        if (spend[i].lo == addr && spend[i].hi == addr + size) { since = spend[i].g; break; }
    uint64_t lo = addr & ~0xfffull, hi = (addr + size + 0xfff) & ~0xfffull, clob = 0;
    plat_mutex_lock(&gen_lock);
    if (since != UINT32_MAX) {
        uint32_t g = gen_next();
        for (uint64_t a = lo; a < hi;) {
            uint64_t b = (a | ((1ull << REG_SHIFT) - 1)) + 1;
            if (b > hi) b = hi;
            if (!mem_frozen(a)) query_stamp(a, b, g);
            a = b;
        }
    }
    mem_thaw(addr, size);
    for (uint64_t pg = lo; pg < hi; pg += 0x1000) {
        uint64_t a = pg < addr ? addr : pg, b = pg + 0x1000 > addr + size ? addr + size : pg + 0x1000;
        const uint32_t *st = since != UINT32_MAX ? gen_slot(pg, 0) : NULL;
        int cpu = st && *st > since;
        const uint8_t *src = r->smap + (a - r->import_lo);
        uint8_t *dst = (uint8_t *)(uintptr_t)a;
        if (cpu) {
            s_cpu_pages++;
            for (uint64_t k = 0; k < b - a; k++) clob += dst[k] != src[k];
            if (s_wb_skip_cpu) { s_wb_skipped += b - a; continue; }
        }
        memcpy(dst, src, b - a);
    }
    plat_mutex_unlock(&gen_lock);
    s_wb_n++, s_clob_bytes += clob;
    int slot = -1;
    for (int i = 0; i < S_TOP && slot < 0; i++)
        if (s_top[i].addr == addr && s_top[i].size == size) slot = i;
    if (slot < 0 && clob) {
        slot = 0;
        for (int i = 1; i < S_TOP; i++) if (s_top[i].clob < s_top[slot].clob) slot = i;
        if (s_top[slot].clob >= clob) slot = -1;
        else s_top[slot].addr = addr, s_top[slot].size = size, s_top[slot].clob = 0, s_top[slot].n = 0;
    }
    if (slot >= 0) s_top[slot].clob += clob, s_top[slot].n++;
}

void vk_mem_gpu_pending(uint64_t addr, uint64_t size) {
    if (!shadow_on || !size) return;
    uint8_t *snap = NULL;
    if (wb_diff_on()) {
        // With captures, the shadow may still lack copies the GPU has not run yet: those are laid over the snapshot,
        // after the pruning, so that a copy the GPU ran between the two is not lost from both.
        if (shadow_cap) sapl_prune();
        plat_mutex_lock_shared(&pool_lock);
        const pidx_ent *e = pidx_find(&pool_index, addr, size);
        PoolRec *r = e ? e->buf : NULL;
        if (r && r->smap && addr >= r->import_lo && addr + size <= r->import_hi && (snap = snap_alloc(size))) {
            // Without captures the CPU's writes go into the shadow at the submit, which leaves this range out once it is
            // pending: they go in here, before the snapshot. Otherwise the snapshot still holds what the last GPU write
            // left, and where the GPU writes those bytes again over the CPU's newer ones (a readback the game cleared),
            // the write-back finds no change and the CPU keeps its own.
            if (!shadow_cap) {
                plat_mutex_lock(&shadow_lock);
                shadow_copy(r, addr, addr + size, 0);
                plat_mutex_unlock(&shadow_lock);
            }
            memcpy(snap, r->smap + (addr - r->import_lo), size);
            if (shadow_cap) shadow_overlay(addr, size, snap);
        }
        plat_mutex_unlock_shared(&pool_lock);
    }
    plat_mutex_lock(&shadow_lock);
    if (nspend == cspend) grow((void **)&spend, &cspend, sizeof *spend);
    // Read without gen_lock, which a submit-time capture on the guest thread holds for its whole query and copy: g only
    // dates the write for shadow_wb_checked, where a generation a step old leaves the check conservative.
    uint32_t g = __atomic_load_n(&gen_now, __ATOMIC_ACQUIRE);
    spend[nspend++] = (SRange){addr, addr + size, g, s_sub, snap};
    s_pend_n++, s_pend_bytes += size;
    if (size > s_pend_max) s_pend_max = size;
    plat_mutex_unlock(&shadow_lock);
}

void vk_gpu_written(uint64_t addr, uint64_t size) {
    if (shadow_on && size) {
        plat_mutex_lock_shared(&pool_lock);
        const pidx_ent *e = pidx_find(&pool_index, addr, size);
        PoolRec *r = e ? e->buf : NULL;
        plat_mutex_lock(&shadow_lock);
        if (r && r->smap && addr >= r->import_lo && addr + size <= r->import_hi) {
            if (s_diag < 0) {
                const char *e = getenv("XC2_SHADOW_DIAG"), *k = getenv("XC2_SHADOW_WB_SKIP_CPU");
                s_diag = e && !strcmp(e, "1");
                s_wb_skip_cpu = k && !strcmp(k, "1");
                if (s_diag || s_wb_skip_cpu)
                    rt_log("mem: shadow diagnostics %s, write-backs %s", s_diag ? "on" : "off",
                           s_wb_skip_cpu ? "leave out pages the CPU wrote in flight" : "copy the whole range");
            }
            const uint8_t *snap = NULL;
            for (int i = 0; i < nspend && wb_diff_on(); i++)
                if (spend[i].lo == addr && spend[i].hi == addr + size) { snap = spend[i].snap; break; }
            // XC2_SHADOW_WB_SKIP_CPU, and XC2_SHADOW_DIAG without a diff snapshot, take the checked path
            if (snap ? s_wb_skip_cpu : s_diag || s_wb_skip_cpu) shadow_wb_checked(r, addr, size);
            else {
                // The copy runs without shadow_lock: up to 9 MiB a frame behind mirrors (Linux on a discrete GPU), and
                // the replay thread takes the lock for every pool it binds (shadow_touch) and every GPU write it records
                // (vk_mem_gpu_pending), so holding it here stalled the replay. The range keeps its spend entry until the
                // lock is taken again below, so no CPU sync writes these shadow bytes meanwhile (shadow_copy leaves
                // pending ranges out), and only this call releases the snapshot. pool_lock (shared) keeps r alive.
                plat_mutex_unlock(&shadow_lock);
                mem_thaw(addr, size);
                const uint8_t *src = r->smap + (addr - r->import_lo);
                uint8_t *dst = (uint8_t *)(uintptr_t)addr;
                uint64_t diff = 0;
                if (snap) {
                    for (uint64_t k = 0; k < size;) {   // runs of changed bytes, 8 at a time where whole words match
                        if (k + 8 <= size && !memcmp(src + k, snap + k, 8)) { k += 8; continue; }
                        if (src[k] == snap[k]) { k++; continue; }
                        uint64_t j = k;
                        while (j < size && src[j] != snap[j]) j++;
                        memcpy(dst + k, src + k, j - k);
                        diff += j - k;
                        k = j;
                    }
                } else memcpy(dst, src, size);
                plat_mutex_lock(&shadow_lock);
                s_diff_bytes += diff;
            }
            s_wb_bytes += size;
            if (shadow_cap) {
                if (nsdone == csdone) grow((void **)&sdone, &csdone, sizeof *sdone);
                uint64_t seq = s_wbseq + 1;
                sdone[nsdone++] = (SDone){addr, addr + size, seq};
                __atomic_store_n(&s_wbseq, seq, __ATOMIC_RELEASE);
            }
        }
        // The oldest matching entry goes, and the rest keep their order: the same range can be pending from several
        // submissions, and each completion must take the snapshot of the write it completes.
        for (int i = 0; i < nspend; i++)
            if (spend[i].lo == addr && spend[i].hi == addr + size) {
                snap_release(spend[i].snap);
                memmove(&spend[i], &spend[i + 1], sizeof *spend * (size_t)(nspend - i - 1));
                nspend--;
                break;
            }
        plat_mutex_unlock(&shadow_lock);
        plat_mutex_unlock_shared(&pool_lock);
    }
    vk_guest_written(addr, size);
}

static void shadow_log(uint64_t frame) {
    if (!shadow_on) return;
    plat_mutex_lock(&shadow_lock);
    rt_log("mem: shadow at frame %llu: %lld pools %.1f MiB; since the last: %llu pool syncs, %llu queries, %.1f MiB "
           "copied in (%llu untracked), %.1f MiB written back, %.2f ms, %d GPU writes pending",
           (unsigned long long)frame, (long long)s_live_n, s_live_bytes / 1048576.0, (unsigned long long)s_syncs,
           (unsigned long long)s_queries, s_copied / 1048576.0, (unsigned long long)s_untracked, s_wb_bytes / 1048576.0,
           qpc_ms(s_ticks), nspend);
    if (s_wb_diff > 0) rt_log("mem: shadow diff write-backs: %.2f MiB changed by the GPU copied back", s_diff_bytes / 1048576.0);
    s_diff_bytes = 0;
    s_syncs = s_queries = s_copied = s_untracked = s_wb_bytes = s_ticks = 0;
    if (s_diag > 0 || s_wb_skip_cpu > 0) {
        rt_log("mem: shadow diag at frame %llu: GPU writes recorded %llu (%.1f MiB, largest %.2f MiB), CPU bytes left out "
               "of syncs while pending %.1f MiB; write-backs %llu: pages the CPU wrote in flight %llu, bytes reverted %llu, "
               "bytes left out %.2f MiB", (unsigned long long)frame, (unsigned long long)s_pend_n,
               s_pend_bytes / 1048576.0, s_pend_max / 1048576.0, s_skip_bytes / 1048576.0, (unsigned long long)s_wb_n,
               (unsigned long long)s_cpu_pages, (unsigned long long)s_clob_bytes, s_wb_skipped / 1048576.0);
        for (int i = 0; i < S_TOP; i++)
            if (s_top[i].clob)
                rt_log("mem:   reverted %llu bytes in %llu write-backs of %#llx+%#llx", (unsigned long long)s_top[i].clob,
                       (unsigned long long)s_top[i].n, (unsigned long long)s_top[i].addr, (unsigned long long)s_top[i].size);
        s_pend_n = s_pend_bytes = s_pend_max = s_skip_bytes = s_wb_n = s_cpu_pages = s_clob_bytes = s_wb_skipped = 0;
        memset(s_top, 0, sizeof s_top);
    }
    plat_mutex_unlock(&shadow_lock);
}

void vk_mem_dirty_submit(void) {
    // The mirror's own line replaces the census, and so does the shadow line with captures: the census's write-watch
    // queries at every submit were a fifth of the replay thread on the Steam Deck, under XC2_TRACE=perf only, so the
    // benchmark ran slower than play.
    if (!(rt_trace & RT_TRACE_PERF) || vk_mirror_on || shadow_cap) return;
    uint64_t t0 = kern_now_ns();
    uint32_t prev = dirty_sub;   // the submit whose replay noted the bindings
    dirty_sub = prev + 1 ? prev + 1 : 1;
    uint64_t eager[DC_N] = {0}, lazy[DC_N] = {0}, ln[DC_N] = {0}, lb[DC_N] = {0}, untracked = 0, queries = 0;
    plat_mutex_lock_shared(&pool_lock);
    if (dcap < pool_index.n) {
        dcap = pool_index.n * 2;
        dlist = realloc(dlist, (size_t)dcap * sizeof *dlist);
        if (!dlist) rt_fatal("vk: out of memory for the dirty census");
    }
    int n = 0;
    for (int i = 0; i < pool_index.n; i++) {
        PoolRec *r = pool_index.e[i].buf;
        if (r->kind == POOL_IMPORT && r->bufbound) dlist[n++] = r;
    }
    plat_mutex_lock(&gen_lock);
    uint32_t g = gen_next(), since = dirty_gen;
    dirty_gen = g;
    for (int i = 0; i < n;) {   // one query per run of pools (sorted by address)
        uint64_t lo = page_lo(dlist[i]), hi = page_hi(dlist[i]);
        int j = i + 1;
        for (; j < n && page_lo(dlist[j]) <= hi + DIRTY_GAP; j++)
            if (page_hi(dlist[j]) > hi) hi = page_hi(dlist[j]);
        queries++;
        int ok = query_stamp(lo, hi, g);
        for (int k = i; k < j; k++) {
            dlist[k]->untracked = 0;
            if (!ok) queries++, dlist[k]->untracked = (uint8_t)!query_stamp(page_lo(dlist[k]), page_hi(dlist[k]), g);
        }
        i = j;
    }
    uint64_t covered = 0;
    for (int i = 0; i < n; i++) {
        PoolRec *r = dlist[i];
        int k = dc_class(r);
        ln[k]++, lb[k] += r->size;
        int fresh = r->synced_gen == DIRTY_UNSYNCED, lz = !fresh && r->bound_sub == prev;
        uint32_t ls = r->synced_gen;
        if (fresh || r->bound_sub == prev) r->synced_gen = g;
        if (r->untracked) { untracked += r->size; continue; }
        if (fresh) continue;   // counted as first use
        uint64_t lo = page_lo(r), hi = page_hi(r), ne = 0, nl = 0;
        if (lo < covered) lo = covered;   // overlapping pools: each page once
        if (lo >= hi) continue;
        covered = hi;
        for (uint64_t a = lo; a < hi;) {
            uint64_t ci = a >> GEN_CHUNK_SHIFT, ce = (ci + 1) << GEN_CHUNK_SHIFT;
            if (ce > hi) ce = hi;
            const uint32_t *ch = ci < GEN_CHUNKS ? gen_chunk[ci] : NULL;
            if (ch)
                for (uint64_t x = a; x < ce; x += 1ull << GEN_PAGE_SHIFT) {
                    uint32_t v = ch[(x >> GEN_PAGE_SHIFT) & (GEN_PER_CHUNK - 1)];
                    ne += v > since;
                    nl += lz && v > ls;
                }
            a = ce;
        }
        eager[k] += ne << GEN_PAGE_SHIFT, lazy[k] += nl << GEN_PAGE_SHIFT;
    }
    plat_mutex_unlock(&gen_lock);
    plat_mutex_unlock_shared(&pool_lock);
    uint64_t tot = 0;
    for (int k = 0; k < DC_N; k++) tot += eager[k];
    plat_mutex_lock(&dirty_lock);
    for (int k = 0; k < DC_N; k++) {
        dfr.eager[k] += eager[k], dfr.lazy[k] += lazy[k], dfr.first[k] += first_pending[k];
        first_pending[k] = 0;
        live_n[k] = ln[k], live_bytes[k] = lb[k], ever_snap_n[k] = ever_n[k], ever_snap_bytes[k] = ever_bytes[k];
    }
    live_untracked = untracked;
    dfr.submits++, dfr.queries += queries;
    if (tot > dfr.sub_max) dfr.sub_max = tot;
    dfr.scan_ns += kern_now_ns() - t0;
    plat_mutex_unlock(&dirty_lock);
}

static void dirty_frame(uint64_t frame) {
    plat_mutex_lock(&dirty_lock);
    if (dwin.frames < DIRTY_WIN)
        for (int k = 0; k < DC_N; k++) dwin_kib[dwin.frames][k] = (uint32_t)(dfr.eager[k] >> 10);
    for (int k = 0; k < DC_N; k++) dwin.eager[k] += dfr.eager[k], dwin.lazy[k] += dfr.lazy[k], dwin.first[k] += dfr.first[k];
    dwin.submits += dfr.submits, dwin.queries += dfr.queries, dwin.scan_ns += dfr.scan_ns, dwin.frames++;
    if (dfr.sub_max > dwin.sub_max) dwin.sub_max = dfr.sub_max;
    memset(&dfr, 0, sizeof dfr);
    if (frame % DIRTY_WIN) { plat_mutex_unlock(&dirty_lock); return; }
    DirtyAcc w = dwin;
    uint32_t kib[DIRTY_WIN][DC_N];
    memcpy(kib, dwin_kib, sizeof kib);
    uint64_t lv[DC_N], lvb[DC_N], ev[DC_N], evb[DC_N], unt = live_untracked;
    for (int k = 0; k < DC_N; k++) lv[k] = live_n[k], lvb[k] = live_bytes[k], ev[k] = ever_snap_n[k], evb[k] = ever_snap_bytes[k];
    memset(&dwin, 0, sizeof dwin);
    plat_mutex_unlock(&dirty_lock);
    if (!w.frames) return;
    uint64_t fl[2][3][2];
    nvn_flush_stats(fl);
    double f = (double)w.frames, M = 1048576.0;
    uint64_t sub_tot = 0;
    for (int k = 0; k < DC_N; k++) sub_tot += w.eager[k];
#define C3(a, d) (a)[0] / (d), (a)[1] / (d), (a)[2] / (d)
    rt_log("mem: dirty frame %llu: frames %llu submits_per_frame %.2f; per frame, cached/uncached/other: eager_mib "
           "%.3f/%.3f/%.3f lazy_mib %.3f/%.3f/%.3f first_mib %.3f/%.3f/%.3f flush_pool_calls %.1f/%.1f/%.1f "
           "flush_pool_mib %.3f/%.3f/%.3f flush_buf_calls %.1f/%.1f/%.1f flush_buf_mib %.3f/%.3f/%.3f; per submit: "
           "avg_mib %.3f max_mib %.3f; mirror: live_pools %llu/%llu/%llu live_mib %.1f/%.1f/%.1f ever_pools %llu/%llu/%llu "
           "ever_mib %.1f/%.1f/%.1f untracked_mib %.1f; cost: queries_per_frame %.1f scan_ms_per_frame %.3f",
           (unsigned long long)frame, (unsigned long long)w.frames, w.submits / f,
           C3(w.eager, f * M), C3(w.lazy, f * M), C3(w.first, f * M),
           fl[0][0][0] / f, fl[0][1][0] / f, fl[0][2][0] / f, fl[0][0][1] / f / M, fl[0][1][1] / f / M, fl[0][2][1] / f / M,
           fl[1][0][0] / f, fl[1][1][0] / f, fl[1][2][0] / f, fl[1][0][1] / f / M, fl[1][1][1] / f / M, fl[1][2][1] / f / M,
           w.submits ? sub_tot / (double)w.submits / M : 0.0, w.sub_max / M,
           (unsigned long long)lv[0], (unsigned long long)lv[1], (unsigned long long)lv[2], C3(lvb, M),
           (unsigned long long)ev[0], (unsigned long long)ev[1], (unsigned long long)ev[2], C3(evb, M), unt / M,
           w.queries / f, w.scan_ns / 1e6 / f);
#undef C3
    char line[DIRTY_WIN * 36 + 64];
    size_t k = (size_t)snprintf(line, sizeof line, "mem: dirty frames KiB cached/uncached/other:");
    for (uint64_t i = 0; i < w.frames && i < DIRTY_WIN; i++)
        k += (size_t)snprintf(line + k, k < sizeof line ? sizeof line - k : 0, " %u/%u/%u", kib[i][0], kib[i][1], kib[i][2]);
    rt_log("%s", line);
}

// ---------------------------------------------------------------- VRAM mirror of buffer-bound pools
// An imported pool keeps vertices, indices, constants
// and storage buffers in system memory, so a discrete GPU reads them over PCIe on every draw (GTX 1050 Ti and RTX
// 3090 Ti: about 110 ms of GPU time per frame in the field). In mirror mode (device class discrete, XC2_MEMORY) an
// imported pool gets a device-local buffer over its imported range the first time the replay uses it as a vertex,
// index, uniform, storage or indirect buffer (vk_mem_use). From then on those bindings, and the buffer copies, fills
// and uniform updates that touch the pool (vk_mem_pick), use the mirror at the same offsets. Guest memory stays what
// the CPU reads and writes; textures and every host path that reads or writes pool bytes keep using it.
// - CPU -> mirror, at submit time (vk_mem_capture, called by vk_backend.c vk_be_submit inside the game's submit call,
//   in queue order, before the replay, which may run up to a frame later on its own thread): one write-watch query per
//   run of the 2 MiB regions of the mirrored pools and of the imported pools not used as buffers yet (snap_regions,
//   epoch 0; the OS bits keep one consumer, the shared page generations), then every page of a mirror stamped after its
//   mgen, and the nvnMemoryPoolFlushMappedRange ranges, are copied into a staging arena (the capture). The replay
//   copies the capture into the mirrors in the first prologue of that submission (vk_mem_mirror_prologue), a command
//   buffer that vk_sync.c submits right before the part, between full barriers. The game rewrites vertex and storage
//   data for its next frame with no fence (props sliding above 30 fps), so nothing the GPU reads from a mirror may be
//   read from guest memory after the submit call.
// - A pool's first use as a buffer (mirror_create, on the replay thread) queues a copy of its whole range: a CPU copy
//   into an arena when it is at most STAGE_RANGE, checked afterwards against the page generations and the write-watch
//   bits for a write since the submission's capture (range_clean), else a GPU copy from guest memory. Either way the
//   bytes are newer than the submit call when the CPU wrote the pool since; such a submission is a live read
//   (m_live_fence, nvn_reads_snapshot), and the frame guard covers it.
// - GPU -> guest: what the replay writes into a mirror (storage buffers its shaders write, buffer copies, fills,
//   uniform updates, texture-to-buffer copies: vk_mem_gpu_wrote) goes back to guest memory at the submission's fence,
//   before the fence counts as done: the bytes of those ranges the submission changed (the diff write-back, below).
// - XC2_MEMORY=verify: every submission also copies up to VERIFY_BYTES of mirror pages, round robin, into host memory;
//   at its fence the pages the CPU has not written since their sync are compared with guest memory.
// A pool whose mirror would not fit the VRAM budget gets its mirror in host memory instead (issue 28: a 420 MiB pool on
// a 4 GB card). The point of a mirror there is not speed but the sync: the GPU reads the bytes as of the submission,
// while an imported pool is read live, and the game rewrites vertex and storage data after its submit with no fence, so
// late draws of the frame read the next frame's half-written data (the whole scene torn apart for a few frames).
// A pool stays imported when its range is not write-watched, it overlaps another pool or the allocation fails.
// - Write-backs in flight: guest memory gets a write-back's bytes only when the GPU runs it, so the bytes of a capture
//   that a write-back of a submission not complete at the capture (fence above MCap.done) touches are stale; the
//   mirror already holds the GPU's bytes there (the replay records submissions in order), and the prologue leaves those
//   bytes out (apply_capture). The CPU may have written some of them meanwhile (a range is the whole bound storage range,
//   and the game reuses memory the GPU still writes): the diff write-back keeps those writes in guest memory and has
//   their pages captured again once the fence is done. The submission's own write-backs are not in flight for its
//   capture: they run after it (put_staged).
// - Staged uploads (XC2_MIRROR_STAGE, on): with 0, or past STAGE_MAX bytes of a capture, the capture keeps only the
//   ranges, and the GPU copies them from guest memory when it runs the prologue (a live read).
// - Lazy granules (XC2_MIRROR_LAZY, on): a mirror keeps only the 64 KiB granules the replay has used as a buffer
//   (gsub). Most of what the CPU writes into the mirrored pools is never read by the GPU as a buffer: on a streaming
//   route about 89 % of the bytes the large captures staged lay in granules no binding, copy or fill ever touched (the
//   streaming jobs' staging area in a 380 MiB pool, which they fill with file reads and memcpy and copy out of again,
//   and texture storage, which the replay uploads from guest memory). A pool's first use queues no whole-pool copy;
//   each granule's first use as a buffer (mirror_touch, from vk_mem_use and vk_mem_pick with the bytes the GPU
//   touches) queues a copy of that granule, as a pool's first use did, with the same live-read check; captures copy
//   the written pages of used granules only. A capture that skips a write saw the granule unused, so the granule's
//   first use, which comes later, copies guest memory after that write.
#define GRAN_SHIFT 16
#define VERIFY_BYTES (4u << 20)
#define VERIFY_SAMPLES 64
#define VERIFY_LOG 16
enum { MR_BUDGET, MR_UNTRACKED, MR_OVERLAP, MR_ALLOC, MR_N };

int vk_mirror_on;
static int mirror_verify;
static int mirror_lazy = 1;            // XC2_MIRROR_LAZY: mirrors keep only the granules used as buffers
static volatile int64_t m_gran_n, m_gran_bytes;   // granules first used, over the run
static int mirror_gap = 2;             // pre-snap: hot pools at most this many 2 MiB regions apart share one query
static PoolRec **mlist;                // pool_lock: mirrored pools by import_lo
static int nm, mcap;
static uint32_t msub;                  // replay: number of the submission being recorded
static uint32_t mepoch;                // replay: its write-watch snapshot epoch (vk_texture_epoch)
typedef struct { PoolRec *r; uint64_t off, size; } MRange;
static MRange *pend, *wbl;             // replay: first-use copies for the next prologue; GPU writes into mirrors this
static int npend, cpend, nwbl, cwbl;   // submission
// A submit-time capture: ranges of mirrors with their bytes at src in st (CAP_LIVE: copied from guest memory by the GPU).
#define CAP_LIVE UINT64_MAX
typedef struct { PoolRec *r; uint64_t off, size, src; } CRange;
typedef struct StageArena StageArena;
typedef struct MCap {
    uint32_t gen;                      // every page write stamped up to this generation is in this or an earlier capture
    uint64_t done;                     // vk_sync_fence_done before the copy: later write-backs are not in its bytes
    uint64_t wbseq;                    // shadow: s_wbseq before the copy (the same for shadow write-backs)
    int shadow;                        // taken over the shadows (apply_shadow), not the mirrors (apply_capture)
    StageArena *st;
    CRange *c;
    int n;
} MCap;
static MCap *cur;                      // replay: the capture of the submission being recorded, until its prologue
static int cur_have;
static volatile uint64_t m_live_fence; // the newest submission that read guest memory for a mirror after its submit call
static PlatMutex cap_lock = PLAT_MUTEX_INIT;   // vk_mem_capture's range list
static MRange *cr;
static int ncr, ccr;
static VkBufferCopy *mregions;         // replay: vkCmdCopyBuffer regions
static int cregions;
static PlatMutex flush_lock = PLAT_MUTEX_INIT;

typedef struct {
    uint64_t subs, upload_bytes, upload_copies, first_n, first_bytes, wb_bytes, wb_copies, wb_ranges, prologues;
    uint64_t create_queries, live_subs, left_out, live_ranges;   // replay
    uint64_t captures, cap_pools, cap_queries, cap_qbytes, cap_t;   // submitting thread (vk_mem_capture)
} MirrorAcc;
static MirrorAcc mrep;                 // replay: this submission
static void freeze_pass(void);
static MirrorAcc macc;                 // mirror_stat_lock: since the last summary
static PlatMutex mirror_stat_lock = PLAT_MUTEX_INIT;
static volatile int64_t m_live_n, m_live_bytes, m_refused_n[MR_N], m_refused_bytes[MR_N];
static volatile int64_t m_host_n, m_host_bytes;   // mirrors in host memory (counted apart from m_live_*)
#ifdef XC2_PS5
static volatile int64_t m_budget_over;              // mirrors made device-local past the driver's budget
#endif
static volatile int64_t m_host_logged;            // all of them ever made: caps the log line in mirror_create
static volatile int64_t m_flush_calls, m_flush_bytes, v_pages, v_skipped, v_mismatch;

// ---- staged uploads
#define STAGE_MAX (64ull << 20)    // bytes of one prologue that go through a CPU copy; the rest is copied by the GPU
#define STAGE_MIN (1ull << 20)     // smallest arena
#define STAGE_RANGE (8ull << 20)   // a larger merged range (a pool's first use) is copied by the GPU
#define STAGE_KEEP 16              // free arenas kept for reuse; the rest are destroyed as they come back (as vk_usnap's)
struct StageArena {
    struct StageArena *next;
    VkBuffer buf;
    VmaAllocation alloc;
    uint8_t *map;
    uint64_t size;
};
typedef struct { PoolRec *r; uint64_t lo, hi, fence; } WbFlight;
static int mirror_stage = 1;
static int mirror_wb_diff = 1;         // XC2_MIRROR_WB: only the bytes the GPU changed go back (diff write-back, below)
typedef struct { uint64_t lo, hi, fence; } WbRedo;
static int nwredo;                     // redo_lock (read without it as a hint): pages the diff write-back has the
static void wb_redo_take(void);        // first capture after their fence copy again
static StageArena *stage_free;         // stage_lock: arenas the GPU is done with
static int stage_nfree;                // stage_lock: arenas on stage_free
static PlatMutex stage_lock = PLAT_MUTEX_INIT;
static WbFlight *wbf;                  // replay: write-backs of submissions not known to be complete
static int nwbf, cwbf;
static VkBufferCopy *sregions;         // replay: regions copied from the arena
static int csregions;
static volatile int64_t m_stage_bytes, m_stage_direct;   // since the last summary: staged bytes, ranges left to the GPU
static volatile int64_t m_stage_arena_n, m_stage_arena_bytes;   // arenas made so far

static StageArena *stage_get(uint64_t need) {
    plat_mutex_lock(&stage_lock);
    StageArena **best = NULL, *a = NULL;   // the smallest free arena that fits, so a small capture leaves the big ones
    for (StageArena **pp = &stage_free; *pp; pp = &(*pp)->next)
        if ((*pp)->size >= need && (!best || (*pp)->size < (*best)->size)) best = pp;
    if (best) a = *best, *best = a->next, stage_nfree--;
    plat_mutex_unlock(&stage_lock);
    if (a) return a;
    if (!(a = calloc(1, sizeof *a))) return NULL;
    a->size = need < STAGE_MIN ? STAGE_MIN : (need + STAGE_MIN - 1) & ~(STAGE_MIN - 1);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = a->size,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    // Shadow captures are read back on the CPU too (shadow_overlay): cached memory there.
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = (shadow_on ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                                      : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT) |
                                           VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(vk_ctx()->vma, &bi, &ai, &a->buf, &a->alloc, &info) != VK_SUCCESS) {
        static int warned;
        if (!warned++) rt_log("mem: staging arena of %.1f MiB failed: mirror copies read guest memory on the GPU",
                              a->size / 1048576.0);
        free(a);
        return NULL;
    }
    a->map = info.pMappedData;
    plat_inc64(&m_stage_arena_n);
    plat_add64(&m_stage_arena_bytes, (int64_t)a->size);
    return a;
}

static void stage_done(void *arg) {   // completion thread: the prologue that read it has run
    StageArena *a = arg;
    plat_mutex_lock(&stage_lock);
    int keep = stage_nfree < STAGE_KEEP;
    if (keep) a->next = stage_free, stage_free = a, stage_nfree++;
    plat_mutex_unlock(&stage_lock);
    if (!keep) vmaDestroyBuffer(vk_ctx()->vma, a->buf, a->alloc), free(a);
}

// A write-back of a submission that is not done touches [lo, hi) of r's mirror.
static int wb_inflight(const PoolRec *r, uint64_t lo, uint64_t hi) {
    uint64_t done = vk_sync_fence_done();
    for (int i = 0; i < nwbf; i++)
        if (wbf[i].r == r && wbf[i].fence > done && wbf[i].lo < hi && lo < wbf[i].hi) return 1;
    return 0;
}

// Drops the write-backs done by done: the oldest capture still to be applied was taken after them.
static void wbf_prune(uint64_t done) {
    int n = 0;
    for (int i = 0; i < nwbf; i++)
        if (wbf[i].fence > done) wbf[n++] = wbf[i];
    nwbf = n;
}

static void mirror_mode(int discrete, int host_import) {
    const char *e = cfg_value("XC2_MEMORY");
    const char *sh = cfg_get("XC2_SHADOW");
#ifdef _WIN32
    shadow_on = sh && *sh && strcmp(sh, "0");
#else
    shadow_on = !sh || !*sh || strcmp(sh, "0");
#endif
    // A driver without VK_EXT_external_memory_host cannot import guest pages: shadow storage is then the only way
    // (vk_require.h makes the extension optional for this). XC2_VK_HIDE_EXT=VK_EXT_external_memory_host tests it.
    if (!host_import) {
        if (sh && *sh && !strcmp(sh, "0")) rt_log("mem: XC2_SHADOW=0 ignored: the device cannot import host memory");
        shadow_on = 1;
    }
    // 0 import, 1 mirror, 2 verify. Mirror on integrated GPUs too: there the point is not bandwidth but the staged
    // uploads, which let the frame guard go (Iris Xe, first battle: 45 fps with import, 59 with mirror, for 1.3 GiB more
    // system memory). Not with shadow storage (the default off Windows) on an integrated GPU: XC2_SHADOW_CAPTURE lets
    // the guard go there without the mirror's memory. Nor below UMA_MIRROR_MB of system memory: the game alone holds about 5.6 GiB
    // and the device budget, which is that same memory, let all 1.3 GiB of mirrors in with 2 GiB left (XC2_VRAM_LIMIT on
    // the Iris Xe), so an 8 GB machine would page instead of losing a quarter of its frame rate.
#define UMA_MIRROR_MB 11000.0f   // a "12 GB" machine reports a little less
    float ram_used, ram_total = 0, ram_proc;
    if (!discrete) plat_mem_info(&ram_used, &ram_total, &ram_proc);
    int mode = discrete || (!shadow_on && ram_total >= UMA_MIRROR_MB);
    char uma_why[96];
    snprintf(uma_why, sizeof uma_why, "auto, uma with %.1f GiB of system memory", ram_total / 1024.0f);
    const char *why = discrete ? "auto, discrete gpu" : shadow_on ? "auto, uma with shadow storage" : uma_why;
    if (strcmp(e, "auto")) {
        if (!strcmp(e, "import")) mode = 0, why = "XC2_MEMORY=import";
        else if (!strcmp(e, "mirror")) mode = 1, why = "XC2_MEMORY=mirror";
        else if (!strcmp(e, "verify")) mode = 2, why = "XC2_MEMORY=verify";
        else rt_log("mem: XC2_MEMORY=%s is not import, mirror, verify or auto: auto", e);
    }
    vk_mirror_on = mode > 0;
    mirror_verify = mode == 2;
    const char *g = cfg_get("XC2_MIRROR_GAP");
    mirror_gap = g && *g ? atoi(g) : 2;
    if (mirror_gap < 0) mirror_gap = 0;
    mirror_stage = rt_knob("MIRROR_STAGE", "1") == 1;
    mirror_lazy = rt_knob("MIRROR_LAZY", "1") == 1;
    const char *wb = cfg_get("XC2_MIRROR_WB");
    mirror_wb_diff = !(wb && !strcmp(wb, "full"));
    if (vk_mirror_on && !mirror_wb_diff)
        rt_log("mem: mirror write-backs copy each range whole (XC2_MIRROR_WB=full): CPU writes made in flight are reverted");
    // Submissions a region stays unwritten before it is frozen. 60 rather than 300: in a fight 100 of the 257 MiB
    // queried a frame lay in regions idle for 30-299 submissions, and a thaw by a write costs about 60 us.
    const char *fi = cfg_get("XC2_FREEZE_IDLE");
    freeze_idle = fi && *fi ? atoi(fi) : 60;
    if (freeze_idle < 0) freeze_idle = 0;
    // Freezing stays on by default; a capture holds it off while it runs (vk_mem_capture_hold).
    const char *sc = cfg_get("XC2_SHADOW_CAPTURE");
    shadow_cap = shadow_on && sc && *sc && strcmp(sc, "0");
    if (shadow_cap && vk_mirror_on) {   // vk_mem_capture takes the mirrors then, and the shadows would get no CPU writes
        rt_log("mem: XC2_SHADOW_CAPTURE is off with VRAM mirrors (%s): the shadows keep their per-part sync", why);
        shadow_cap = 0;
    }
    if (shadow_on) rt_log("mem: shadow storage: CPU-visible pools are host-visible copies of guest memory, not imports%s; "
                          "%s", !host_import ? " (no VK_EXT_external_memory_host)" : sh && *sh ? " (XC2_SHADOW)" : "",
                          shadow_cap ? "the CPU's writes are captured in the submit call (XC2_SHADOW_CAPTURE)"
                                     : "the CPU's writes are copied in before each part");
    rt_log("mem: mode %s (%s): %s", mode == 2 ? "verify" : mode ? "mirror" : "import", why,
           mode ? "pools used as buffers get a device-local mirror" : "every CPU-visible pool is imported host memory");
}

static void range_add(MRange **a, int *n, int *cap, PoolRec *r, uint64_t off, uint64_t size) {
    if (*n && (*a)[*n - 1].r == r && (*a)[*n - 1].off + (*a)[*n - 1].size == off) {
        (*a)[*n - 1].size += size;
        return;
    }
    if (*n == *cap) grow((void **)a, cap, sizeof **a);
    (*a)[(*n)++] = (MRange){r, off, size};
}

static int range_cmp(const void *x, const void *y) {
    const MRange *a = x, *b = y;
    if (a->r != b->r) return (uintptr_t)a->r < (uintptr_t)b->r ? -1 : 1;
    return a->off < b->off ? -1 : a->off > b->off;
}

// Records the ranges as one vkCmdCopyBuffer per pool, overlapping and adjacent ranges merged; to_mirror: buf -> mbuf,
// else mbuf -> buf. With st (to_mirror only), a merged range that fits the arena's room past *st_used and no write-back
// in flight touches is copied into the arena now and from there to mbuf. Returns the commands recorded; adds what they
// move to *bytes and *copies; sets *gpu (when given) if a region is copied from guest memory by the GPU.
static int copy_ranges(VkCommandBuffer cb, MRange *a, int n, int to_mirror, uint64_t *bytes, uint64_t *copies,
                       StageArena *st, uint64_t *st_used, int *gpu) {
    qsort(a, (size_t)n, sizeof *a, range_cmp);
    int rec = 0;
    for (int i = 0; i < n;) {
        PoolRec *r = a[i].r;
        uint64_t lim = r->import_hi - r->import_lo;
        int k = 0;
        for (; i < n && a[i].r == r; i++) {
            uint64_t lo = a[i].off, hi = a[i].off + a[i].size;
            if (hi > lim) hi = lim;
            if (lo >= hi) continue;
            if (k && lo <= mregions[k - 1].srcOffset + mregions[k - 1].size) {
                uint64_t end = mregions[k - 1].srcOffset + mregions[k - 1].size;
                if (hi > end) mregions[k - 1].size += hi - end;
                continue;
            }
            if (k == cregions) grow((void **)&mregions, &cregions, sizeof *mregions);
            mregions[k++] = (VkBufferCopy){lo, lo, hi - lo};
        }
        if (!k) continue;
        for (int j = 0; j < k; j++) *bytes += mregions[j].size;
        *copies += (uint64_t)k;
        int ks = 0;
        if (st) {   // the staged regions leave mregions; what stays is copied from guest memory by the GPU
            int kd = 0;
            for (int j = 0; j < k; j++) {
                VkBufferCopy m = mregions[j];
                if (m.size > STAGE_RANGE || m.size > st->size - *st_used ||
                    wb_inflight(r, m.srcOffset, m.srcOffset + m.size)) {
                    mregions[kd++] = m;
                    continue;
                }
                memcpy(st->map + *st_used, (const void *)(uintptr_t)(r->import_lo + m.srcOffset), m.size);
                if (ks == csregions) grow((void **)&sregions, &csregions, sizeof *sregions);
                sregions[ks++] = (VkBufferCopy){*st_used, m.dstOffset, m.size};
                *st_used += (m.size + 15) & ~15ull;   // keeps the next source offset aligned for the copy engine
                if (*st_used > st->size) *st_used = st->size;
            }
            k = kd;
            plat_add64(&m_stage_direct, k);
        }
        if (ks) vkCmdCopyBuffer(cb, st->buf, r->mbuf, (uint32_t)ks, sregions), rec++;
        if (!k) continue;
        if (gpu) *gpu = 1;
        if (to_mirror) shadow_fresh(r, mregions, k), vkCmdCopyBuffer(cb, r->buf, r->mbuf, (uint32_t)k, mregions);
        else vkCmdCopyBuffer(cb, r->mbuf, r->buf, (uint32_t)k, mregions);
        rec++;
    }
    return rec;
}

static void mbarrier(VkCommandBuffer cb, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds,
                     VkAccessFlags2 da) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = ss, .srcAccessMask = sa,
                           .dstStageMask = ds, .dstAccessMask = da};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

static void refuse(PoolRec *r, int why, const char *what) {
    r->mstate = MS_REFUSED;
    uint64_t n = r->import_hi - r->import_lo;
    if (plat_inc64(&m_refused_n[why]) <= 4) {
        char f[160];
        flag_names(r->flags, f, sizeof f);
        rt_log("mem: pool %#llx+%#llx (%s) stays imported: %s", (unsigned long long)r->lo, (unsigned long long)r->size,
               f, what);
    }
    plat_add64(&m_refused_bytes[why], (int64_t)n);
}

// Replay thread: the pool's mirror on its first buffer use.
static void mirror_create(PoolRec *r) {
    VkCtx *c = vk_ctx();
    uint64_t n = r->import_hi - r->import_lo;
    r->mstate = MS_REFUSED;
    __atomic_add_fetch(&mirror_gen, 1, __ATOMIC_RELEASE);
    if (r->kind != POOL_IMPORT || !r->buf || !n) return;
    plat_mutex_lock_shared(&pool_lock);
    int i = pidx_upper(&pool_index, r->lo) - 1;
    while (i >= 0 && pool_index.e[i].buf != r) i--;
    int alone = i >= 0 && (i == 0 || pool_index.maxhi[i - 1] <= pool_index.e[i].lo) &&
                (i + 1 == pool_index.n || pool_index.e[i + 1].lo >= pool_index.e[i].hi);
    plat_mutex_unlock_shared(&pool_lock);
    if (i < 0) return;   // finalized meanwhile
    if (!alone) return refuse(r, MR_OVERLAP, "it overlaps another pool");
    uint64_t r0 = r->import_lo >> SNAP_SHIFT, r1 = (r->import_hi - 1) >> SNAP_SHIFT;
    if (r1 >= SNAP_REGIONS) return refuse(r, MR_UNTRACKED, "outside the write-watched address space");
    uint64_t used, budget;
    int exact, host = vk_mem_vram(&used, &budget, &exact) && used + n + budget / 8 > budget;
#ifdef XC2_PS5
    // The console's heaps are one pool of direct memory that RADV reports as 8 GiB device-local and 4 GiB host, and
    // its budget counts the imported guest memory too: usage read 7.6-9.5 GiB of the 8 through a session while every
    // allocation succeeded. Going by it put the 480 MiB pool's mirror in host memory, which the GPU reads through the
    // CPU's caches. The mirror goes device-local, and to host memory only when that allocation fails (below).
    int budget_host = host;
    host = 0;
#endif
    uint32_t host_types = 0;
    if (host) {
        for (uint32_t t = 0; t < c->mem_props.memoryTypeCount; t++)
            if (!(c->mem_props.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) host_types |= 1u << t;
        if (!host_types) {
            char why[128];
            snprintf(why, sizeof why, "its %.1f MiB mirror does not fit the VRAM budget (%.0f of %.0f MiB in use)",
                     n / 1048576.0, used / 1048576.0, budget / 1048576.0);
            return refuse(r, MR_BUDGET, why);
        }
    }
    plat_mutex_lock(&gen_lock);
    mrep.create_queries += snap_regions(r0, r1, mepoch);
    int untracked = 0;
    for (uint64_t k = r0; k <= r1; k++) untracked |= snap_untracked[k];
    r->mgen = gen_now;   // the whole-range copy below holds every write observed so far
    plat_mutex_unlock(&gen_lock);
    if (untracked) return refuse(r, MR_UNTRACKED, "its range is not write-watched");
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = pool_usage(c),
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                                  .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
    if (host) ai = (VmaAllocationCreateInfo){.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST, .memoryTypeBits = host_types};
    VkResult res = vmaCreateBuffer(c->vma, &bi, &ai, &r->mbuf, &r->malloc_, NULL);
#ifdef XC2_PS5
    if (res != VK_SUCCESS && !host) {   // device-local memory refused: host memory, as the budget would have chosen
        for (uint32_t t = 0; t < c->mem_props.memoryTypeCount; t++)
            if (!(c->mem_props.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) host_types |= 1u << t;
        if (host_types) {
            host = 1;
            ai = (VmaAllocationCreateInfo){.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST, .memoryTypeBits = host_types};
            res = vmaCreateBuffer(c->vma, &bi, &ai, &r->mbuf, &r->malloc_, NULL);
        }
    }
    if (budget_host && !host && plat_inc64(&m_budget_over) <= 4)
        rt_log("mem: pool %#llx+%#llx gets its %.1f MiB mirror device-local past the driver's budget (%.0f of %.0f MiB "
               "in use): the console's heaps are one memory", (unsigned long long)r->lo, (unsigned long long)r->size,
               n / 1048576.0, used / 1048576.0, budget / 1048576.0);
#endif
    if (res != VK_SUCCESS) {
        r->mbuf = VK_NULL_HANDLE, r->malloc_ = NULL;
        char why[96];
        snprintf(why, sizeof why, "%s allocation of %.1f MiB failed (%d)", host ? "host" : "device-local",
                 n / 1048576.0, (int)res);
        return refuse(r, MR_ALLOC, why);
    }
    r->mhost = (uint8_t)host;
    if (mirror_lazy) {   // before the pool goes on the mirrored list: the capture reads gsub from then on
        r->ngran = (n + (1ull << GRAN_SHIFT) - 1) >> GRAN_SHIFT;
        if (!(r->gsub = calloc((size_t)r->ngran, sizeof *r->gsub))) rt_fatal("vk: out of memory (mirror granules)");
    }
    if (host) plat_inc64(&m_host_n);
    if (host && plat_inc64(&m_host_logged) <= 4)   // short-lived small pools come back all session long
        rt_log("mem: pool %#llx+%#llx gets its mirror in host memory: its %.1f MiB do not fit the VRAM budget (%.0f of "
               "%.0f MiB in use)", (unsigned long long)r->lo, (unsigned long long)r->size, n / 1048576.0,
               used / 1048576.0, budget / 1048576.0);
    plat_mutex_lock(&pool_lock);
    if (nm == mcap) grow((void **)&mlist, &mcap, sizeof *mlist);
    int at = nm;
    while (at > 0 && mlist[at - 1]->import_lo > r->import_lo) at--;
    memmove(mlist + at + 1, mlist + at, (size_t)(nm - at) * sizeof *mlist);
    mlist[at] = r;
    nm++;
    plat_mutex_unlock(&pool_lock);
    __atomic_store_n(&r->mstate, MS_ON, __ATOMIC_RELEASE);
    mrep.first_n++;
    if (!r->gsub) range_add(&pend, &npend, &cpend, r, 0, n), mrep.first_bytes += n;   // lazy: each granule on its first use
    if (host) {
        plat_add64(&m_host_bytes, (int64_t)n);
        return;
    }
    plat_inc64(&m_live_n);
    plat_add64(&m_live_bytes, (int64_t)n);
}

static void mirror_forget(PoolRec *r) {
    __atomic_add_fetch(&mirror_gen, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < nm; i++)
        if (mlist[i] == r) {
            memmove(mlist + i, mlist + i + 1, (size_t)(nm - i - 1) * sizeof *mlist);
            nm--;
            if (r->mhost) {
                plat_dec64(&m_host_n);
                plat_add64(&m_host_bytes, -(int64_t)(r->import_hi - r->import_lo));
            } else {
                plat_dec64(&m_live_n);
                plat_add64(&m_live_bytes, -(int64_t)(r->import_hi - r->import_lo));
            }
            break;
        }
}

// Finalized mirrored pools waiting for mirror_retire; vk_mem_shutdown destroys those whose callback never ran.
static PoolRec **retiring;
static int nretiring, cretiring;
static PlatMutex retire_lock = PLAT_MUTEX_INIT;

static void mirror_retiring(PoolRec *r) {
    plat_mutex_lock(&retire_lock);
    if (nretiring == cretiring) grow((void **)&retiring, &cretiring, sizeof *retiring);
    retiring[nretiring++] = r;
    plat_mutex_unlock(&retire_lock);
}

static void mirror_retire(void *arg) {
    plat_mutex_lock(&retire_lock);
    for (int i = 0; i < nretiring; i++)
        if (retiring[i] == arg) { retiring[i] = retiring[--nretiring]; break; }
    plat_mutex_unlock(&retire_lock);
    destroy_rec(vk_ctx(), arg);
}

// XC2_MIRROR_LAZY: the replay has used the granule at offset off of r's import range as a buffer.
static int gran_used(const PoolRec *r, uint64_t off) {
    return !r->gsub || __atomic_load_n(&r->gsub[off >> GRAN_SHIFT], __ATOMIC_ACQUIRE) != 0;
}

// Queues [off, off + size) of r into cr, without the granules not used yet (lazy mirrors).
static void capture_add(PoolRec *r, uint64_t off, uint64_t size) {
    if (!r->gsub) {
        range_add(&cr, &ncr, &ccr, r, off, size);
        return;
    }
    for (uint64_t a = off, end = off + size, b; a < end; a = b) {
        b = ((a >> GRAN_SHIFT) + 1) << GRAN_SHIFT;
        if (b > end) b = end;
        if (gran_used(r, a)) range_add(&cr, &ncr, &ccr, r, a, b - a);
    }
}

// Submitting thread, gen_lock held exclusively: queues into cr the pages of r's mirror stamped after its mgen and its
// flushed ranges. Returns 1 when it queued any.
static int capture_pool(PoolRec *r) {
    uint64_t lo = r->import_lo, hi = r->import_hi;
    uint64_t r0 = lo >> SNAP_SHIFT, r1 = (hi - 1) >> SNAP_SHIFT;
    uint32_t since = r->mgen;
    int n0 = ncr;
    for (uint64_t k = r0; k <= r1; k++) {
        uint64_t a = k << SNAP_SHIFT, b = a + (1ull << SNAP_SHIFT);
        if (a < lo) a = lo;
        if (b > hi) b = hi;
        if (snap_untracked[k]) {   // mirror_create refuses untracked ranges; a region that became so: all of it
            capture_add(r, a - lo, b - a);
            continue;
        }
        if (reg_max[k] <= since) continue;
        const uint32_t *ch = gen_chunk[a >> GEN_CHUNK_SHIFT];   // a 2 MiB region lies in one chunk
        if (!ch) continue;
        for (uint64_t x = a; x < b; x += 1ull << GEN_PAGE_SHIFT)
            if (ch[(x >> GEN_PAGE_SHIFT) & (GEN_PER_CHUNK - 1)] > since && gran_used(r, x - lo))
                range_add(&cr, &ncr, &ccr, r, x - lo, 1ull << GEN_PAGE_SHIFT);
    }
    r->mgen = gen_now;
    if (__atomic_load_n(&r->fl_hi, __ATOMIC_ACQUIRE)) {
        plat_mutex_lock(&flush_lock);
        uint64_t a = r->fl_lo, b = r->fl_hi;
        r->fl_hi = 0;
        plat_mutex_unlock(&flush_lock);
        a = a > lo ? a & ~0xfffull : lo;
        b = b < hi ? (b + 0xfff) & ~0xfffull : hi;
        if (a < b) capture_add(r, a - lo, b - a);
    }
    return ncr > n0;
}

// Submitting thread, gen_lock held exclusively, after the queries: queues into cr the pages of r's shadow stamped after
// its sgen. Returns 1 when it queued any.
static int shadow_capture_pool(PoolRec *r) {
    uint64_t lo = r->import_lo, hi = r->import_hi;
    uint32_t since = r->sgen;
    int n0 = ncr;
    uint64_t run = 0;
    for (uint64_t k = lo >> SNAP_SHIFT; k <= (hi - 1) >> SNAP_SHIFT; k++) {
        uint64_t a = k << SNAP_SHIFT, b = a + (1ull << SNAP_SHIFT);
        if (a < lo) a = lo;
        if (b > hi) b = hi;
        const uint32_t *ch = gen_chunk[a >> GEN_CHUNK_SHIFT];   // a 2 MiB region lies in one chunk
        if (snap_untracked[k]) {   // nothing tells which pages changed: all of them
            if (!run) run = a;
            continue;
        }
        if (reg_max[k] <= since || !ch) {
            if (run) range_add(&cr, &ncr, &ccr, r, run - lo, a - run), run = 0;
            continue;
        }
        for (uint64_t x = a; x < b; x += 1ull << GEN_PAGE_SHIFT) {
            int dirty = ch[(x >> GEN_PAGE_SHIFT) & (GEN_PER_CHUNK - 1)] > since;
            if (dirty && !run) run = x;
            else if (!dirty && run) range_add(&cr, &ncr, &ccr, r, run - lo, x - run), run = 0;
        }
    }
    if (run) range_add(&cr, &ncr, &ccr, r, run - lo, hi - run);
    r->sgen = gen_now;
    return ncr > n0;
}

void *vk_mem_capture(void) {
    MCap *cap = calloc(1, sizeof *cap);
    if (!cap) rt_fatal("vk: out of memory (mirror capture)");
    uint64_t span0 = perf_begin();   // the submitting thread's time here: the flight recorder's capture_ms
    uint64_t t0 = qpc(), q = 0, qb = 0, pools = 0;
    plat_mutex_lock(&cap_lock);
    ncr = 0;
    plat_mutex_lock_shared(&pool_lock);
    plat_mutex_lock(&gen_lock);
    ww_ep++;
    if (vk_mirror_on) {
        // One query per run of the regions of the pools the GPU may read as buffers: the mirrored ones, and the imported
        // ones not used as buffers yet, so that a first use finds the writes before this submit call already stamped.
        uint64_t b0 = ww_bytes, run0 = 0, run1 = 0;
        int have = 0;
        static uint64_t (*runs)[2];   // gen_lock: the runs queried, marked in snap_capgen below
        static int cruns;
        int nruns = 0;
        for (int i = 0; i <= pool_index.n; i++) {
            const PoolRec *r = i < pool_index.n ? pool_index.e[i].buf : NULL;
            uint64_t a = 0, b = 0;
            if (r) {
                if (r->kind != POOL_IMPORT || !r->buf || r->import_hi <= r->import_lo) continue;
                if (__atomic_load_n(&r->mstate, __ATOMIC_ACQUIRE) == MS_REFUSED) continue;
                a = r->import_lo >> SNAP_SHIFT, b = (r->import_hi - 1) >> SNAP_SHIFT;
                if (b >= SNAP_REGIONS) continue;
                if (have && a >= run0 && a <= run1 + 1 + (uint64_t)mirror_gap) {   // the index is sorted by address
                    if (b > run1) run1 = b;
                    continue;
                }
            }
            if (have) {
                q += snap_regions(run0, run1, 0);
                if (nruns == cruns) grow((void **)&runs, &cruns, sizeof *runs);
                runs[nruns][0] = run0, runs[nruns][1] = run1, nruns++;
            }
            if (r) run0 = a, run1 = b, have = 1;
        }
        qb = ww_bytes - b0;
        perf_count_by(PERF_CNT_MIRROR_KB, qb >> 10);
        // A capture that queries a large part of the pools (a load, a title screen): say how large, a few times a run.
        if (qb >= (256ull << 20)) {
            static int32_t logged;
            if (plat_inc32(&logged) <= 6) {
                uint64_t big = 0;
                for (int i = 0; i < pool_index.n; i++) {
                    const PoolRec *r = pool_index.e[i].buf;
                    if (r->kind == POOL_IMPORT && r->import_hi > r->import_lo && r->import_hi - r->import_lo > big)
                        big = r->import_hi - r->import_lo;
                }
                rt_log("mem: mirror capture queried %llu MiB in %d pools (largest import %llu MiB)",
                       (unsigned long long)(qb >> 20), (int)pool_index.n, (unsigned long long)(big >> 20));
            }
        }
        for (int i = 0; i < nm; i++) pools += (uint64_t)capture_pool(mlist[i]);
        if (__atomic_load_n(&nwredo, __ATOMIC_RELAXED)) wb_redo_take();
        // A generation of its own, also when nothing was queried: a region stamped by an earlier capture and not covered
        // by this one (its pool refused since) must not pass the replay's snap_capgen test for this submission.
        cap->gen = gen_next();
        // The regions just queried (frozen ones count: nothing wrote them), as the shadow captures mark theirs: the
        // replay's texture checks of this submission take their stamps instead of querying them again on its thread.
        for (int i = 0; i < nruns; i++)
            for (uint64_t k = runs[i][0]; k <= runs[i][1]; k++) snap_capgen[k] = cap->gen;
    } else if (shadow_cap) {   // the same over the shadow pools, all of them: the replay has not resolved any yet
        cap->shadow = 1;
        uint64_t b0 = ww_bytes, run0 = 0, run1 = 0;
        int have = 0;
        for (int i = 0; i < pool_index.n; i++) {
            const PoolRec *r = pool_index.e[i].buf;
            if (r->kind != POOL_IMPORT || !r->smap || r->import_hi <= r->import_lo) continue;
            uint64_t a = r->import_lo >> SNAP_SHIFT, b = (r->import_hi - 1) >> SNAP_SHIFT;
            if (b >= SNAP_REGIONS) continue;
            if (have && a >= run0 && a <= run1 + 1 + (uint64_t)mirror_gap) {
                if (b > run1) run1 = b;
                continue;
            }
            if (have) q += snap_regions(run0, run1, 0);
            run0 = a, run1 = b, have = 1;
        }
        if (have) q += snap_regions(run0, run1, 0);
        qb = ww_bytes - b0;
        for (int i = 0; i < pool_index.n; i++) {
            PoolRec *r = pool_index.e[i].buf;
            if (r->kind == POOL_IMPORT && r->smap && r->import_hi > r->import_lo) pools += (uint64_t)shadow_capture_pool(r);
        }
        cap->gen = gen_next();   // a generation of its own, as above
        for (int i = 0; i < pool_index.n; i++) {   // the regions just queried (frozen ones count: nothing wrote them)
            const PoolRec *r = pool_index.e[i].buf;
            if (r->kind != POOL_IMPORT || !r->smap || r->import_hi <= r->import_lo) continue;
            uint64_t a = r->import_lo >> SNAP_SHIFT, b = (r->import_hi - 1) >> SNAP_SHIFT;
            for (uint64_t k = a; k <= b && k < SNAP_REGIONS; k++) snap_capgen[k] = cap->gen;
        }
    }
    if (freeze_idle) freeze_pass();
    plat_mutex_unlock(&gen_lock);
    plat_mutex_unlock_shared(&pool_lock);
    // The records stay: vk_be_pool_fini holds the back end's capture lock while it drains the replay and finalizes.
    // The bytes are copied after the queries: a page written since keeps its write-watch bit for the next capture.
    cap->done = vk_sync_fence_done();
    cap->wbseq = __atomic_load_n(&s_wbseq, __ATOMIC_ACQUIRE);
    uint64_t staged_all = 0;
    if (ncr) {
        qsort(cr, (size_t)ncr, sizeof *cr, range_cmp);
        int m = 0;   // merged: a flushed range may overlap the pages
        for (int i = 0; i < ncr; i++) {
            if (m && cr[m - 1].r == cr[i].r && cr[i].off <= cr[m - 1].off + cr[m - 1].size) {
                uint64_t end = cr[i].off + cr[i].size;
                if (end > cr[m - 1].off + cr[m - 1].size) cr[m - 1].size = end - cr[m - 1].off;
                continue;
            }
            cr[m++] = cr[i];
        }
        ncr = m;
        uint64_t need = 0;
        for (int i = 0; i < ncr; i++) need += (cr[i].size + 15) & ~15ull;
        if (need > STAGE_MAX && !shadow_cap) need = STAGE_MAX;   // a shadow has no GPU path from guest memory
        cap->st = mirror_stage ? stage_get(need) : NULL;
        if (!(cap->c = malloc(sizeof *cap->c * (size_t)ncr))) rt_fatal("vk: out of memory (mirror capture)");
        uint64_t used = 0, staged = 0;
        for (int i = 0; i < ncr; i++) {
            CRange c = {cr[i].r, cr[i].off, cr[i].size, CAP_LIVE};
            if (cap->st && c.size <= cap->st->size - used) {
                const void *from = (const void *)(uintptr_t)(c.r->import_lo + c.off);
                memcpy(cap->st->map + used, from, c.size);
                c.src = used;
                staged += c.size;
                used += (c.size + 15) & ~15ull;   // keeps the next source offset aligned for the copy engine
                if (used > cap->st->size) used = cap->st->size;
            }
            cap->c[cap->n++] = c;
        }
        if (cap->st) vmaFlushAllocation(vk_ctx()->vma, cap->st->alloc, 0, used);   // a no-op on coherent memory
        plat_add64(&m_stage_bytes, (int64_t)staged);
        staged_all = staged;
        perf_count_by(PERF_CNT_STAGE_KB, staged >> 10);
    }
    plat_mutex_unlock(&cap_lock);
    if (shadow_cap) {
        plat_mutex_lock(&shadow_lock);
        s_syncs += pools, s_queries += q, s_copied += staged_all, s_ticks += qpc() - t0;
        plat_mutex_unlock(&shadow_lock);
    }
    plat_mutex_lock(&mirror_stat_lock);
    macc.captures++, macc.cap_pools += pools, macc.cap_queries += q, macc.cap_qbytes += qb, macc.cap_t += qpc() - t0;
    plat_mutex_unlock(&mirror_stat_lock);
    perf_span(PERF_SPAN_CAPTURE, span0);
    return cap;
}

static void capture_free(MCap *c) {
    if (!c) return;
    if (c->st) stage_done(c->st);
    free(c->c);
    free(c);
}

void vk_mem_capture_drop(void *cap) { capture_free(cap); }

// Replay thread, lazy mirrors: [off, off + n) of r is used as a buffer by the submission being recorded. Each granule
// of it not used before is queued for the next prologue, whole, as a pool's first use is (vk_mem_mirror_prologue copies
// it and checks it for a CPU write since the capture).
static void mirror_touch(PoolRec *r, uint64_t off, uint64_t n) {
    uint64_t lim = r->import_hi - r->import_lo;
    if (!r->gsub || off >= lim || !n) return;
    uint64_t end = n > lim - off ? lim : off + n;
    for (uint64_t g = off >> GRAN_SHIFT, g1 = (end - 1) >> GRAN_SHIFT; g <= g1; g++) {
        if (__atomic_load_n(&r->gsub[g], __ATOMIC_RELAXED)) continue;
        // Marked before the copy is queued: a capture that still sees the granule unused skips only writes this
        // granule's copy, which runs later, includes.
        __atomic_store_n(&r->gsub[g], msub ? msub : 1, __ATOMIC_RELEASE);
        uint64_t a = g << GRAN_SHIFT, b = a + (1ull << GRAN_SHIFT) < lim ? a + (1ull << GRAN_SHIFT) : lim;
        range_add(&pend, &npend, &cpend, r, a, b - a);
        mrep.first_bytes += b - a;
        plat_inc64(&m_gran_n);
        plat_add64(&m_gran_bytes, (int64_t)(b - a));
    }
}

void vk_mem_use(VkMemSpan *sp, uint64_t n) {
    PoolRec *r = sp->pool;
    if (r->mstate == MS_NONE) mirror_create(r);
    if (r->mstate != MS_ON) return;
    sp->buffer = r->mbuf;
    mirror_touch(r, sp->offset, n);
}

void vk_mem_pick(VkMemSpan *sp, uint64_t n) {
    PoolRec *r = sp->pool;
    if (!r || r->mstate != MS_ON) return;
    sp->buffer = r->mbuf;
    mirror_touch(r, sp->offset, n);
}

int vk_mem_mirror_probe(uint64_t addr) {
    VkMemSpan sp;
    if (!vk_mirror_on || !vk_mem_resolve(addr, 1, &sp) || !sp.pool) return 0;
    mepoch = vk_texture_epoch();
    vk_mem_use(&sp, sp.avail);
    return ((PoolRec *)sp.pool)->mstate == MS_ON;
}

void vk_mem_gpu_wrote(const VkMemSpan *sp, uint64_t size) {
    PoolRec *r = sp->pool;
    if (!r || r->mstate != MS_ON || sp->buffer != r->mbuf || !size) return;
    range_add(&wbl, &nwbl, &cwbl, r, sp->offset, size);
}

void nvn_pool_flushed(const pool_t *p, uint64_t off, uint64_t size) {
    if (!vk_mirror_on || !size || !p->mem) return;
    plat_inc64(&m_flush_calls);
    plat_add64(&m_flush_bytes, (int64_t)size);
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *e = pidx_find(&pool_index, (uintptr_t)p->mem, 0);
    PoolRec *r = e && e->key == p ? e->buf : NULL;
    if (r && r->mstate == MS_ON) {
        uint64_t a = (uintptr_t)p->mem + off, b = a + size;
        plat_mutex_lock(&flush_lock);
        if (!r->fl_hi) r->fl_lo = a, r->fl_hi = b;
        else {
            if (a < r->fl_lo) r->fl_lo = a;
            if (b > r->fl_hi) r->fl_hi = b;
        }
        plat_mutex_unlock(&flush_lock);
    }
    plat_mutex_unlock_shared(&pool_lock);
}

// gen_lock exclusive: freezes up to FREEZE_PER_SUB candidate regions still idle. The query after the
// protection collects the writes made before it took effect.
static void freeze_pass(void) {
    for (int done = 0; nfcand && done < FREEZE_PER_SUB;) {
        uint64_t j = fcand[--nfcand], a = j << REG_SHIFT;
        if (ww_ep - reg_last[j] < (uint32_t)freeze_idle || mem_frozen(a)) continue;
        done++;
        if (!mem_freeze(a)) { n_frz_refused++; continue; }
        query_stamp(a, a + (1ull << REG_SHIFT), gen_next());
    }
}

// ---- diff write-back of the mirrors (XC2_MIRROR_WB: diff, the default, or full)
// What the replay writes into a mirror goes back to guest memory with its submission (vk_mem_gpu_wrote ranges). A
// recorded range is the whole bound storage range, often far more than the shader stores, and the CPU keeps writing
// guest memory while the replay runs up to a frame behind: the game's heap, part of which is a mirrored pool, hands a
// freed block to the next allocation and writes its header and footer while a submission that wrote the old block's
// range is still in flight. A copy of the whole range put the mirror's older bytes over those writes (issue 158: the
// footer of a 0x608-byte block read back as stale bytes, and the block's free crashed in the game's allocator at
// main+0x6e7850). As the shadow storage does (its diff write-back, above), only the bytes the GPU changed go back:
// - each prologue copies the ranges recorded since the last one, without the bytes an earlier prologue of the
//   submission copied, out of the mirror into a readback buffer (before): the part it precedes is the first to write them;
// - the end of the submission copies its ranges out of the mirror into another readback buffer (after), not into guest
//   memory;
// - at the fence, wb_done (queued at the start of the submission, ahead of the completion work that reports the writes to
//   the texture cache and the captures) copies into guest memory the bytes where before and after differ.
// A page whose guest bytes then differ from after holds CPU writes the mirror may lack (a capture taken while the
// write-back was in flight left those bytes out, apply_capture): the first capture taken after the fence copies it again
// (wb_redo_take). A merged range over WB_DIFF_MAX is still copied whole by the GPU; XC2_MIRROR_WB=full copies every range
// whole, as before.
#define WB_DIFF_MAX (32ull << 20)
typedef struct { VkBuffer buf; VmaAllocation alloc; const uint8_t *map; } WbBuf;
typedef struct { uint64_t lo, hi, off; int b; } WbPiece;   // guest [lo, hi): its bytes at off in bufs[b] (none: b -1)
typedef struct {
    uint64_t fence;
    WbBuf *bufs;
    WbPiece *before, *after;   // before: disjoint, in the order the prologues copied them
    int nbufs, cbufs, nbefore, cbefore, nafter, cafter;
} WbJob;
typedef struct { PoolRec *r; uint64_t lo, hi; } WbNew;   // a guest range of r's mirror
static WbJob *wbj;                     // replay: the job of the submission being recorded
static int wsnap_n;                    // replay: wbl entries the prologues went through, and the size the last of them
static uint64_t wsnap_last;            // had then (range_add may extend it)
static WbNew *wnew;                    // replay: the ranges one prologue copies
static int nwnew, cwnew;
static WbRedo *wredo;                  // redo_lock: pages for the first capture taken once their fence is done
static int cwredo;
static PlatMutex redo_lock = PLAT_MUTEX_INIT;
static volatile int64_t m_wb_changed, m_wb_kept, m_wb_redo, m_wb_whole;   // since the last summary

// A host-visible buffer the GPU copies mirror bytes into and the completion thread reads; its index in j->bufs, -1 when
// the allocation failed.
static int wb_buf(WbJob *j, uint64_t size) {
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    WbBuf b = {0};
    if (vmaCreateBuffer(vk_ctx()->vma, &bi, &ai, &b.buf, &b.alloc, &info) != VK_SUCCESS) {
        static int warned;
        if (!warned++) rt_log("mem: a mirror write-back buffer of %.1f MiB failed: its ranges are copied back whole",
                              size / 1048576.0);
        return -1;
    }
    b.map = info.pMappedData;
    if (j->nbufs == j->cbufs) grow((void **)&j->bufs, &j->cbufs, sizeof *j->bufs);
    j->bufs[j->nbufs] = b;
    return j->nbufs++;
}

// Queues into wnew the parts of guest [lo, hi) of r that no before piece from index i on holds.
static void wb_uncovered(PoolRec *r, uint64_t lo, uint64_t hi, int i) {
    for (; i < wbj->nbefore; i++) {
        const WbPiece *p = &wbj->before[i];
        if (p->lo < hi && p->hi > lo) {
            if (p->lo > lo) wb_uncovered(r, lo, p->lo, i + 1);
            if (p->hi < hi) wb_uncovered(r, p->hi, hi, i + 1);
            return;
        }
    }
    if (nwnew == cwnew) grow((void **)&wnew, &cwnew, sizeof *wnew);
    wnew[nwnew++] = (WbNew){r, lo, hi};
}

static int wnew_cmp(const void *x, const void *y) {
    const WbNew *a = x, *b = y;
    return a->lo < b->lo ? -1 : a->lo > b->lo;
}

// Replay: the ranges the prologue being recorded has to copy into before pieces.
static int wb_unsnapped(void) {
    return wbj && (nwbl > wsnap_n || (wsnap_n && wbl[wsnap_n - 1].size != wsnap_last));
}

// Replay, in a prologue after its copies into the mirrors: records the copy of the new ranges' bytes out of the mirrors.
// Returns the commands recorded.
static int wb_snapshot(VkCommandBuffer cb) {
    if (!wb_unsnapped()) return 0;
    nwnew = 0;
    for (int i = wsnap_n ? wsnap_n - 1 : 0; i < nwbl; i++) {
        PoolRec *r = wbl[i].r;
        uint64_t lim = r->import_hi - r->import_lo, lo = wbl[i].off, hi = wbl[i].off + wbl[i].size;
        if (hi > lim) hi = lim;
        if (lo < hi && hi - lo <= WB_DIFF_MAX) wb_uncovered(r, r->import_lo + lo, r->import_lo + hi, 0);
    }
    wsnap_n = nwbl;
    wsnap_last = nwbl ? wbl[nwbl - 1].size : 0;
    if (!nwnew) return 0;
    qsort(wnew, (size_t)nwnew, sizeof *wnew, wnew_cmp);
    int m = 0;   // entries recorded in one part may overlap: merge them (within one pool)
    for (int i = 0; i < nwnew; i++) {
        if (m && wnew[m - 1].r == wnew[i].r && wnew[i].lo <= wnew[m - 1].hi) {
            if (wnew[i].hi > wnew[m - 1].hi) wnew[m - 1].hi = wnew[i].hi;
            continue;
        }
        wnew[m++] = wnew[i];
    }
    nwnew = m;
    uint64_t need = 0;
    for (int i = 0; i < nwnew; i++) need += (wnew[i].hi - wnew[i].lo + 15) & ~15ull;
    int b = wb_buf(wbj, need);
    if (b < 0) {
        // These ranges get pieces without bytes (b -1), which wb_done copies back whole. They also keep a later
        // prologue of the submission from taking before bytes of them after a part has written them (wb_snapshot goes
        // through the last range again, as range_add may have extended it), which would hide that part's writes.
        for (int i = 0; i < nwnew; i++) {
            if (wbj->nbefore == wbj->cbefore) grow((void **)&wbj->before, &wbj->cbefore, sizeof *wbj->before);
            wbj->before[wbj->nbefore++] = (WbPiece){wnew[i].lo, wnew[i].hi, 0, -1};
        }
        return 0;
    }
    mbarrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
             VK_ACCESS_2_TRANSFER_READ_BIT);   // after the prologue's copies into the mirrors
    int rec = 1;
    uint64_t off = 0;
    for (int i = 0; i < nwnew;) {
        PoolRec *r = wnew[i].r;
        int k = 0;
        for (; i < nwnew && wnew[i].r == r; i++) {
            if (k == cregions) grow((void **)&mregions, &cregions, sizeof *mregions);
            mregions[k++] = (VkBufferCopy){wnew[i].lo - r->import_lo, off, wnew[i].hi - wnew[i].lo};
            if (wbj->nbefore == wbj->cbefore) grow((void **)&wbj->before, &wbj->cbefore, sizeof *wbj->before);
            wbj->before[wbj->nbefore++] = (WbPiece){wnew[i].lo, wnew[i].hi, off, b};
            off += (wnew[i].hi - wnew[i].lo + 15) & ~15ull;
        }
        vkCmdCopyBuffer(cb, r->mbuf, wbj->bufs[b].buf, (uint32_t)k, mregions);
        rec++;
    }
    return rec;
}

static MRange *wtmp, *wbig;   // replay: wb_after's merged ranges, and those copied whole
static int cwtmp, cwbig;

// Replay, at the end of a submission (vk_mem_mirror_end): records the copy of its ranges, merged, out of the mirrors into
// an after buffer; a range over WB_DIFF_MAX (or every range, when the buffer fails) into guest memory, whole, as before.
// Returns the commands recorded.
static int wb_after(VkCommandBuffer cb) {
    while (cwtmp < nwbl) grow((void **)&wtmp, &cwtmp, sizeof *wtmp);
    memcpy(wtmp, wbl, sizeof *wtmp * (size_t)nwbl);   // a copy: the last prologue still reads wbl in its order
    qsort(wtmp, (size_t)nwbl, sizeof *wtmp, range_cmp);
    int m = 0, nbig = 0, rec = 0;
    for (int i = 0; i < nwbl; i++) {
        uint64_t lim = wtmp[i].r->import_hi - wtmp[i].r->import_lo, hi = wtmp[i].off + wtmp[i].size;
        if (hi > lim) hi = lim;
        if (wtmp[i].off >= hi) continue;
        if (m && wtmp[m - 1].r == wtmp[i].r && wtmp[i].off <= wtmp[m - 1].off + wtmp[m - 1].size) {
            if (hi > wtmp[m - 1].off + wtmp[m - 1].size) wtmp[m - 1].size = hi - wtmp[m - 1].off;
            continue;
        }
        wtmp[m++] = (MRange){wtmp[i].r, wtmp[i].off, hi - wtmp[i].off};
    }
    uint64_t need = 0;
    for (int i = 0; i < m; i++)
        if (wtmp[i].size <= WB_DIFF_MAX) need += (wtmp[i].size + 15) & ~15ull;
    int b = need ? wb_buf(wbj, need) : -1;
    uint64_t off = 0;
    for (int i = 0; i < m;) {
        PoolRec *r = wtmp[i].r;
        int k = 0;
        for (; i < m && wtmp[i].r == r; i++) {
            const MRange *x = &wtmp[i];
            if (b < 0 || x->size > WB_DIFF_MAX) {
                if (nbig == cwbig) grow((void **)&wbig, &cwbig, sizeof *wbig);
                wbig[nbig++] = *x;
                continue;
            }
            if (k == cregions) grow((void **)&mregions, &cregions, sizeof *mregions);
            mregions[k++] = (VkBufferCopy){x->off, off, x->size};
            if (wbj->nafter == wbj->cafter) grow((void **)&wbj->after, &wbj->cafter, sizeof *wbj->after);
            wbj->after[wbj->nafter++] = (WbPiece){r->import_lo + x->off, r->import_lo + x->off + x->size, off, b};
            mrep.wb_bytes += x->size;
            off += (x->size + 15) & ~15ull;
        }
        if (!k) continue;
        vkCmdCopyBuffer(cb, r->mbuf, wbj->bufs[b].buf, (uint32_t)k, mregions);
        mrep.wb_copies += (uint64_t)k;
        rec++;
    }
    if (nbig) {
        uint64_t whole = 0, copies = 0;
        rec += copy_ranges(cb, wbig, nbig, 0, &whole, &copies, NULL, NULL, NULL);
        mrep.wb_bytes += whole, mrep.wb_copies += copies;
        plat_add64(&m_wb_whole, (int64_t)whole);
    }
    return rec;
}

static int piece_cmp(const void *x, const void *y) {
    const WbPiece *a = x, *b = y;
    return a->lo < b->lo ? -1 : a->lo > b->lo;
}

static void wb_redo_add(uint64_t lo, uint64_t hi, uint64_t fence) {
    plat_mutex_lock(&redo_lock);
    if (nwredo && wredo[nwredo - 1].hi == lo && wredo[nwredo - 1].fence == fence) wredo[nwredo - 1].hi = hi;
    else {
        if (nwredo == cwredo) grow((void **)&wredo, &cwredo, sizeof *wredo);
        wredo[nwredo++] = (WbRedo){lo, hi, fence};
    }
    plat_mutex_unlock(&redo_lock);
}

// Completion thread, at the submission's fence: the bytes of each after range that differ from the before pieces go
// into guest memory; a range part no piece holds goes whole.
static void wb_done(void *arg) {
    WbJob *j = arg;
    VkCtx *c = vk_ctx();
    for (int i = 0; i < j->nbufs; i++) vmaInvalidateAllocation(c->vma, j->bufs[i].alloc, 0, VK_WHOLE_SIZE);
    qsort(j->before, (size_t)j->nbefore, sizeof *j->before, piece_cmp);
    int64_t changed = 0, kept = 0, redo = 0;
    for (int i = 0; i < j->nafter; i++) {
        const WbPiece *a = &j->after[i];
        const uint8_t *am = j->bufs[a->b].map + a->off;
        uint8_t *g = (uint8_t *)(uintptr_t)a->lo;
        int thawed = 0;
        int lo = 0, hi = j->nbefore;   // the first piece that ends past a->lo
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            if (j->before[mid].hi <= a->lo) lo = mid + 1;
            else hi = mid;
        }
        for (uint64_t x = a->lo; x < a->hi;) {
            const WbPiece *p = lo < j->nbefore && j->before[lo].lo < a->hi ? &j->before[lo] : NULL;
            uint64_t y = p ? (p->lo > x ? p->lo : p->hi) : a->hi;   // the end of the gap before p, or of p
            if (y > a->hi) y = a->hi;
            const uint8_t *src = am + (x - a->lo);
            if (!p || p->lo > x || p->b < 0) {   // no before bytes: all of them
                if (!thawed++) mem_thaw(a->lo, a->hi - a->lo);
                memcpy(g + (x - a->lo), src, y - x);
                changed += (int64_t)(y - x);
                if (p && p->lo <= x && y == p->hi) lo++;
            } else {
                const uint8_t *bm = j->bufs[p->b].map + p->off + (x - p->lo);
                uint8_t *dst = g + (x - a->lo);
                uint64_t n = y - x;
                for (uint64_t k = 0; k < n;) {   // runs of changed bytes, 8 at a time where whole words match
                    if (k + 8 <= n && !memcmp(src + k, bm + k, 8)) { k += 8; continue; }
                    if (src[k] == bm[k]) { k++; continue; }
                    uint64_t e = k;
                    while (e < n && src[e] != bm[e]) e++;
                    if (!thawed++) mem_thaw(a->lo, a->hi - a->lo);
                    memcpy(dst + k, src + k, e - k);
                    changed += (int64_t)(e - k);
                    k = e;
                }
                if (y == p->hi) lo++;
            }
            x = y;
        }
        // Pages where guest memory keeps CPU bytes the GPU did not change: the mirror may lack them.
        for (uint64_t pg = a->lo & ~0xfffull; pg < a->hi; pg += 0x1000) {
            uint64_t s = pg > a->lo ? pg : a->lo, e = pg + 0x1000 < a->hi ? pg + 0x1000 : a->hi;
            const uint8_t *gm = g + (s - a->lo), *mm = am + (s - a->lo);
            if (!memcmp(gm, mm, e - s)) continue;
            for (uint64_t k = 0; k < e - s; k++) kept += gm[k] != mm[k];
            wb_redo_add(s, e, j->fence);
            redo++;
        }
    }
    plat_add64(&m_wb_changed, changed);
    plat_add64(&m_wb_kept, kept);
    plat_add64(&m_wb_redo, redo);
    for (int i = 0; i < j->nbufs; i++) vmaDestroyBuffer(c->vma, j->bufs[i].buf, j->bufs[i].alloc);
    free(j->bufs), free(j->before), free(j->after), free(j);
}

// Submitting thread in vk_mem_capture, pool_lock shared and cap_lock held: queues the redo pages whose fence is done into
// the capture. The completion thread adds them before it marks their fence done, so a capture that sees the fence done
// sees them; one that does not leaves them for the next.
static void wb_redo_take(void) {
    plat_mutex_lock(&redo_lock);
    uint64_t done = vk_sync_fence_done();
    int n = 0;
    for (int i = 0; i < nwredo; i++) {
        const WbRedo *w = &wredo[i];
        if (w->fence > done) {
            wredo[n++] = *w;
            continue;
        }
        // Each mirrored pool the range overlaps (wb_redo_add merges adjacent pages, which can lie in two pools); a pool
        // finalized since has left the list, and its pages go.
        for (int k = 0; k < nm; k++) {
            PoolRec *r = mlist[k];
            uint64_t lo = w->lo > r->import_lo ? w->lo : r->import_lo, hi = w->hi < r->import_hi ? w->hi : r->import_hi;
            if (lo < hi) capture_add(r, lo - r->import_lo, hi - lo);
        }
    }
    nwredo = n;
    plat_mutex_unlock(&redo_lock);
}

// The replay, at the start of a submission's recording: cap is its capture (vk_mem_capture), taken in its submit call;
// the first prologue copies it into the mirrors. fence: the value the submission signals.
void vk_mem_mirror_begin(void *cap, uint64_t fence) {
    if (cur) capture_free(cur);   // a submission recorded without a prologue (none in vk_sync.c)
    s_sub++;
    if (shadow_cap && cap) {   // captures apply in queue order: later ones were taken after these write-backs
        uint64_t seq = ((MCap *)cap)->wbseq;
        plat_mutex_lock(&shadow_lock);
        int n = 0;
        for (int i = 0; i < nsdone; i++)
            if (sdone[i].seq > seq) sdone[n++] = sdone[i];
        nsdone = n;
        plat_mutex_unlock(&shadow_lock);
    }
    cur = cap;
    cur_have = cur != NULL;
    cur_gen = cur ? cur->gen : 0;
    // The write-backs left are those its bytes may lack (later captures were taken later still).
    wbf_prune(cur ? cur->done : vk_sync_fence_done());
    if (cur && !cur->n) capture_free(cur), cur = NULL;
    if (!vk_mirror_on) return;
    msub = msub + 1 ? msub + 1 : 1;
    __atomic_add_fetch(&mirror_gen, 1, __ATOMIC_RELEASE);
    mepoch = vk_texture_epoch();
    mrep.subs++;
    if (mirror_wb_diff) {   // the last submission's prologues are recorded: its ranges are done with
        nwbl = wsnap_n = 0;
        wsnap_last = 0;
        if (!(wbj = calloc(1, sizeof *wbj))) rt_fatal("vk: out of memory (mirror write-back)");
        wbj->fence = fence;
        vk_completion_add(fence, wb_done, wbj);   // first: ahead of the completion work recorded for this submission
    }
}

int vk_mem_mirror_pending(void) { return npend || cur || wb_unsnapped(); }

// The GPU reads every buffer of the mirrors as of the submit call: no pool stays imported, the captures are staged,
// and no submission that read guest memory later (a first use, a capture past STAGE_MAX) may still run.
int vk_mem_shadow_captures(void) { return shadow_on && shadow_cap; }

// Shadow storage with submit-time captures gives the same (apply_shadow). So do the mirrors over shadow storage (Linux
// on a discrete GPU): a capture copies guest memory itself, not the shadow, and what it reads from the shadow (a range
// past STAGE_MAX, a first use) marks a live read, as with imports. The shadow then stands where the import would, and
// is no later than one: its sync runs before the part is submitted, the GPU reads an import when it runs.
int vk_mem_snapshots(void) { return mirror_stage && (vk_mirror_on || shadow_cap); }

int nvn_reads_snapshot(void) {
    if (!vk_mem_snapshots()) return 0;
    for (int i = 0; i < MR_N; i++)
        if (__atomic_load_n(&m_refused_n[i], __ATOMIC_RELAXED)) return 0;
    uint64_t live = __atomic_load_n(&m_live_fence, __ATOMIC_ACQUIRE);
    return !live || vk_sync_fence_done() >= live;
}

static void live_read(uint64_t fence) {
    uint64_t prev = __atomic_load_n(&m_live_fence, __ATOMIC_RELAXED);
    while (fence > prev && !__atomic_compare_exchange_n(&m_live_fence, &prev, fence, 1, __ATOMIC_RELEASE,
                                                         __ATOMIC_RELAXED)) {}
}

// The CPU wrote none of [off, off + size) of r since the capture of generation since: no page stamped later, no
// write-watch bit set.
static int range_clean(const PoolRec *r, uint64_t off, uint64_t size, uint32_t since) {
    uint64_t lo = r->import_lo + off, hi = lo + size;
    int dirty = 0;
    plat_mutex_lock_shared(&gen_lock);
    for (uint64_t k = lo >> REG_SHIFT; !dirty && k <= (hi - 1) >> REG_SHIFT; k++) {
        if (reg_max[k] <= since) continue;
        uint64_t a = k << REG_SHIFT > lo ? k << REG_SHIFT : lo, b = (k + 1) << REG_SHIFT < hi ? (k + 1) << REG_SHIFT : hi;
        const uint32_t *ch = gen_chunk[a >> GEN_CHUNK_SHIFT];
        for (uint64_t x = a; ch && x < b && !dirty; x += 1ull << GEN_PAGE_SHIFT)
            dirty = ch[(x >> GEN_PAGE_SHIFT) & (GEN_PER_CHUNK - 1)] > since;
    }
    uint64_t p[1];   // under the lock, as page_dirty; UINT64_MAX (not watched) counts as written
    if (!dirty) dirty = mem_written_peek(lo, hi - lo, p, 1) != 0;
    plat_mutex_unlock_shared(&gen_lock);
    return !dirty;
}

// Records the copy of [lo, hi) of r's mirror from the arena at src, leaving out what write-backs of earlier submissions
// (fence below the one of the submission being recorded) from wbf index i on touch. The submission's own write-backs
// are on wbf too when its last prologue applies the capture, as vk_mem_mirror_end runs before it: their GPU copies run
// after this one in queue order, so the capture's bytes go in there. Leaving them out lost the CPU's writes made before
// the submit call into a range the submission writes back: the mirror kept the GPU's older bytes, and the write-back
// then put those over the CPU's in guest memory too (issue 189: the head of the opening cutscene's ping-pong particle
// buffers, written just before the submit that reads them, so the cloud haze came and went from frame to frame).
// src CAP_LIVE: a copy from guest memory (the imported buffer at the same offset) into mregions instead. With the diff
// write-back, guest memory gets an earlier submission's GPU bytes only at its fence, on the CPU (wb_done), which can be
// after the GPU runs this copy: a live copy would then put guest memory's older bytes over them in the mirror, so the
// write-backs in flight are left out of live copies too.
// The bytes left out may hold CPU writes the mirror lacks: the capture took their write-watch state, and wb_done may
// have compared that page before the write. With the diff write-back they are queued for the first capture after the
// write-back's fence (wb_redo_add), which copies them again from guest memory, which then holds both the GPU's changes
// and the CPU's writes.
static void wb_redo_add(uint64_t lo, uint64_t hi, uint64_t fence);
static void put_staged(PoolRec *r, uint64_t lo, uint64_t hi, uint64_t src, int i, int *k, uint64_t fence) {
    for (; i < nwbf; i++)
        if (wbf[i].r == r && wbf[i].fence < fence && wbf[i].lo < hi && wbf[i].hi > lo) {
            uint64_t a = wbf[i].lo > lo ? wbf[i].lo : lo, b = wbf[i].hi < hi ? wbf[i].hi : hi;
            if (src != CAP_LIVE || mirror_wb_diff) {
                if (wbf[i].lo > lo) put_staged(r, lo, wbf[i].lo, src, i + 1, k, fence);
                if (wbf[i].hi < hi)
                    put_staged(r, wbf[i].hi, hi, src == CAP_LIVE ? CAP_LIVE : src + (wbf[i].hi - lo), i + 1, k, fence);
                mrep.left_out += b - a;
                if (mirror_wb_diff) wb_redo_add(r->import_lo + a, r->import_lo + b, wbf[i].fence);
                return;
            }
        }
    if (src == CAP_LIVE) {
        if (*k == cregions) grow((void **)&mregions, &cregions, sizeof *mregions);
        mregions[(*k)++] = (VkBufferCopy){lo, lo, hi - lo};
        return;
    }
    if (*k == csregions) grow((void **)&sregions, &csregions, sizeof *sregions);
    sregions[(*k)++] = (VkBufferCopy){src, lo, hi - lo};
}

// Records the capture's copies into the mirrors: staged ranges from the arena, without the bytes of write-backs not
// done when it was taken; unstaged ones from guest memory, without those bytes too unless the write-backs are whole GPU
// copies, which run before them in queue order (XC2_MIRROR_WB=full).
static void apply_capture(VkCommandBuffer cb, MCap *c, uint64_t fence) {
    int live = 0;   // wbf holds the write-backs not done at c->done (vk_mem_mirror_begin)
    for (int i = 0; i < c->n;) {
        PoolRec *r = c->c[i].r;
        int ks = 0, kd = 0;
        for (; i < c->n && c->c[i].r == r; i++) {
            const CRange *x = &c->c[i];
            mrep.upload_bytes += x->size;
            put_staged(r, x->off, x->off + x->size, x->src, 0, x->src == CAP_LIVE ? &kd : &ks, fence);
        }
        if (ks) vkCmdCopyBuffer(cb, c->st->buf, r->mbuf, (uint32_t)ks, sregions);
        if (kd) shadow_fresh(r, mregions, kd), vkCmdCopyBuffer(cb, r->buf, r->mbuf, (uint32_t)kd, mregions), live = 1;
        mrep.upload_copies += (uint64_t)(ks + kd);
        mrep.live_ranges += (uint64_t)kd;
        plat_add64(&m_stage_direct, kd);
    }
    if (live) live_read(fence), mrep.live_subs++;
    if (c->st) vk_completion_add(fence, stage_done, c->st), c->st = NULL;
}

// ---- shadow captures, replay side
// Copies apply_shadow recorded that the GPU may not have run yet, oldest first (the source stays in its arena until
// then), and the arenas with the fence of the submission that reads them. The replay hands an arena back itself
// (sapl_prune), not the completion thread: shadow_overlay reads arenas too, and a returned one may be refilled at once.
typedef struct { uint64_t lo, hi, fence; const uint8_t *src; } SApplied;
typedef struct { StageArena *st; uint64_t fence; } SArena;
static SApplied *sapl;   // replay
static int nsapl, csapl;
static SArena *sar;      // replay
static int nsar, csar;

static void sapl_prune(void) {
    uint64_t done = vk_sync_fence_done();
    int n = 0;
    for (int i = 0; i < nsapl; i++)
        if (sapl[i].fence > done) sapl[n++] = sapl[i];
    nsapl = n, n = 0;
    for (int i = 0; i < nsar; i++)
        if (sar[i].fence > done) sar[n++] = sar[i];
        else stage_done(sar[i].st);
    nsar = n;
}

// Replay, after sapl_prune and a copy of the shadow's [addr, addr+size) into snap: the bytes the GPU will find there
// once the copies queued so far have run.
static void shadow_overlay(uint64_t addr, uint64_t size, uint8_t *snap) {
    for (int i = 0; i < nsapl; i++) {   // oldest first: a later copy of the same bytes wins
        uint64_t a = sapl[i].lo > addr ? sapl[i].lo : addr, b = sapl[i].hi < addr + size ? sapl[i].hi : addr + size;
        if (a < b) memcpy(snap + (a - addr), sapl[i].src + (a - sapl[i].lo), b - a);
    }
}

// shadow_lock held: records the copy of guest [lo, hi) of r's shadow from the capture's arena at src, leaving out the
// bytes of GPU writes still in flight from earlier submissions (spend entries of another s_sub) and of write-backs done
// after the capture's copy (sdone, pruned in vk_mem_mirror_begin); from index i of the two lists on.
static void shadow_put(MCap *c, PoolRec *r, uint64_t lo, uint64_t hi, uint64_t src, int i, int *k, uint64_t fence,
                       int *live) {
    for (; i < nspend + nsdone; i++) {
        uint64_t elo, ehi;
        if (i < nspend) {
            if (spend[i].sub == s_sub) continue;   // recorded in this submission: runs after the copy
            elo = spend[i].lo, ehi = spend[i].hi;
        } else elo = sdone[i - nspend].lo, ehi = sdone[i - nspend].hi;
        if (elo < hi && ehi > lo) {
            if (elo > lo) shadow_put(c, r, lo, elo, src, i + 1, k, fence, live);
            if (ehi < hi) shadow_put(c, r, ehi, hi, src == CAP_LIVE ? CAP_LIVE : src + (ehi - lo), i + 1, k, fence, live);
            s_skip_bytes += (ehi < hi ? ehi : hi) - (elo > lo ? elo : lo);
            return;
        }
    }
    const uint8_t *bytes;
    if (src == CAP_LIVE) {   // no arena: a CPU copy now, which the GPU may see before the submission (live_read)
        memcpy(r->smap + (lo - r->import_lo), (const void *)(uintptr_t)lo, hi - lo);
        bytes = r->smap + (lo - r->import_lo);
        *live = 1;
    } else {
        if (*k == csregions) grow((void **)&sregions, &csregions, sizeof *sregions);
        sregions[(*k)++] = (VkBufferCopy){src, lo - r->import_lo, hi - lo};
        bytes = c->st->map + src;
        if (nsapl == csapl) grow((void **)&sapl, &csapl, sizeof *sapl);
        sapl[nsapl++] = (SApplied){lo, hi, fence, bytes};
    }
    // This submission's GPU writes recorded before the copy (its first part) took their snapshots without it.
    for (int j = 0; j < nspend; j++)
        if (spend[j].sub == s_sub && spend[j].snap && spend[j].lo < hi && spend[j].hi > lo) {
            uint64_t a = spend[j].lo > lo ? spend[j].lo : lo, b = spend[j].hi < hi ? spend[j].hi : hi;
            memcpy(spend[j].snap + (a - spend[j].lo), bytes + (a - lo), b - a);
        }
}

// The first prologue of a submission: records the copies of its capture into the shadows (shadow storage's
// apply_capture).
static void apply_shadow(VkCommandBuffer cb, MCap *c, uint64_t fence) {
    sapl_prune();
    int live = 0;
    // A range without arena bytes (no arena, or one too small) is copied by the CPU straight into the shadow, which
    // earlier submissions may still read: wait for them first (rare: the arena is sized to the capture).
    for (int i = 0; i < c->n; i++)
        if (c->c[i].src == CAP_LIVE) {
            vk_sync_fence_wait(vk_sync_issued(), UINT64_MAX);   // every submission before this one
            break;
        }
    plat_mutex_lock(&shadow_lock);
    for (int i = 0; i < c->n;) {
        PoolRec *r = c->c[i].r;
        int k = 0;
        for (; i < c->n && c->c[i].r == r; i++) {
            uint64_t lo = r->import_lo + c->c[i].off;
            shadow_put(c, r, lo, lo + c->c[i].size, c->c[i].src, 0, &k, fence, &live);
        }
        if (k) {
            // Captures include pools no binding resolved. Finalize must wait for these copies too.
            if (!r->used) plat_xchg32(&r->used, 1);
            vkCmdCopyBuffer(cb, c->st->buf, r->buf, (uint32_t)k, sregions);
        }
    }
    plat_mutex_unlock(&shadow_lock);
    if (live) {
        static int warned;
        if (!warned++) rt_log("mem: a shadow capture did not fit a staging arena: copied live (the frame guard waits)");
        live_read(fence);
    }
    if (c->st) {
        if (nsar == csar) grow((void **)&sar, &csar, sizeof *sar);
        sar[nsar++] = (SArena){c->st, fence};
        c->st = NULL;
    }
}

void vk_mem_mirror_prologue(VkCommandBuffer cb, uint64_t fence) {
    if (!npend && !cur && !wb_unsnapped()) return;
    mbarrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
             VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (npend) {   // first uses
        StageArena *st = NULL;
        uint64_t used = 0;
        if (mirror_stage) {
            // An upper bound (ranges may overlap). A first use queues its whole pool, often more than STAGE_MAX: such a
            // range is copied by the GPU anyway and does not size the arena, or arenas of STAGE_MAX pile up in the free
            // list.
            uint64_t need = 0;
            for (int i = 0; i < npend && need < STAGE_MAX; i++)
                if (pend[i].size <= STAGE_RANGE) need += (pend[i].size + 15) & ~15ull;
            st = need ? stage_get(need < STAGE_MAX ? need : STAGE_MAX) : NULL;
        }
        int gpu = 0;
        copy_ranges(cb, pend, npend, 1, &mrep.upload_bytes, &mrep.upload_copies, st, &used, &gpu);
        if (st) {
            vmaFlushAllocation(vk_ctx()->vma, st->alloc, 0, used);   // a no-op on coherent memory
            plat_add64(&m_stage_bytes, (int64_t)used);
            vk_completion_add(fence, stage_done, st);
        }
        // Copied after the submit call: as of it only if the CPU wrote nothing there since the capture.
        int clean = !gpu && cur_have;
        for (int i = 0; clean && i < npend; i++) clean = range_clean(pend[i].r, pend[i].off, pend[i].size, cur_gen);
        if (!clean) live_read(fence), mrep.live_subs++;
        npend = 0;
        if (cur)   // the capture's copies may cover the same bytes: they go after
            mbarrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
    if (cur) {
        if (cur->shadow) apply_shadow(cb, cur, fence);
        else apply_capture(cb, cur, fence);
        capture_free(cur), cur = NULL;
    }
    wb_snapshot(cb);   // the mirror's bytes the part's GPU writes will change, before it runs
    // The final barrier also orders the part's writes after the before copies' reads.
    mbarrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
             VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    mrep.prologues++;
}

// ---- verify mode
typedef struct { PoolRec *r; uint64_t off, len, dst; uint32_t mgen; } VSample;
typedef struct { uint32_t sub; int n; VkBuffer buf; VmaAllocation alloc; const uint8_t *map; VSample s[VERIFY_SAMPLES]; } VJob;
static int ver_i;
static uint64_t ver_off;

// The CPU wrote the page since the mirror's sync that mgen records: stamped later, or its write-watch bit is set. Under
// gen_lock: a query (on any thread) resets the bits before it stamps the pages it found.
static int page_dirty(uint64_t a, uint32_t mgen) {
    plat_mutex_lock_shared(&gen_lock);
    uint32_t *s = gen_slot(a, 0);
    uint64_t p[1];
    // UINT64_MAX (not watched) counts as written
    int dirty = (s && *s > mgen) || mem_written_peek(a, 1ull << GEN_PAGE_SHIFT, p, 1) != 0;
    plat_mutex_unlock_shared(&gen_lock);
    return dirty;
}

static void verify_cb(void *arg) {   // completion thread
    VJob *j = arg;
    static volatile int32_t logged;
    uint64_t pages = 0, skipped = 0, bad = 0;
    for (int i = 0; i < j->n; i++) {
        const VSample *s = &j->s[i];
        PoolRec *r = s->r;
        uint32_t wb = __atomic_load_n(&r->wb_sub, __ATOMIC_RELAXED);
        if (wb != j->sub && wb - j->sub < 0x80000000u) {   // a later submission wrote back into it
            skipped += s->len >> GEN_PAGE_SHIFT;
            continue;
        }
        for (uint64_t o = 0; o < s->len; o += 1ull << GEN_PAGE_SHIFT) {
            uint64_t a = r->import_lo + s->off + o;
            if (r->gsub) {   // a lazy mirror holds a granule from the submission of its first use on
                uint32_t g = __atomic_load_n(&r->gsub[(s->off + o) >> GRAN_SHIFT], __ATOMIC_ACQUIRE);
                if (!g || (int32_t)(g - j->sub) > 0) { skipped++; continue; }
            }
            const uint8_t *m = j->map + s->dst + o, *g = (const uint8_t *)(uintptr_t)a;
            pages++;
            if (!memcmp(m, g, 1ull << GEN_PAGE_SHIFT)) continue;
            if (page_dirty(a, s->mgen)) { skipped++; continue; }
            bad++;
            if (plat_inc32(&logged) <= VERIFY_LOG) {
                int k = 0, e = (1 << GEN_PAGE_SHIFT) - 1;
                while (k < e && m[k] == g[k]) k++;
                while (e > k && m[e] == g[e]) e--;
                char f[160];
                flag_names(r->flags, f, sizeof f);
                rt_log("mem: verify mismatch: pool %#llx+%#llx (%s) offset %#llx: bytes %#x..%#x of the page differ, "
                       "mirror %02x guest %02x at the first (submission %u)", (unsigned long long)r->lo,
                       (unsigned long long)r->size, f, (unsigned long long)(a - r->lo), k, e, m[k], g[k], j->sub);
            }
        }
    }
    plat_add64(&v_pages, (int64_t)pages);
    plat_add64(&v_skipped, (int64_t)skipped);
    plat_add64(&v_mismatch, (int64_t)bad);
    vmaDestroyBuffer(vk_ctx()->vma, j->buf, j->alloc);
    free(j);
}

static int verify_record(VkCommandBuffer cb, uint64_t fence) {
    VJob *j = calloc(1, sizeof *j);
    if (!j) rt_fatal("vk: out of memory");
    uint64_t left = VERIFY_BYTES, dst = 0;
    plat_mutex_lock_shared(&pool_lock);
    for (int tries = 0; nm && left && j->n < VERIFY_SAMPLES && tries <= nm; tries++) {
        if (ver_i >= nm) ver_i = 0, ver_off = 0;
        PoolRec *r = mlist[ver_i];
        uint64_t size = r->import_hi - r->import_lo;
        if (ver_off >= size) { ver_i++, ver_off = 0; continue; }
        uint64_t len = size - ver_off < left ? size - ver_off : left;
        // The mirror holds every page stamped up to the capture of this submission (a pool created since may hold
        // newer bytes; its pages written after the capture are stamped later or keep their write-watch bit).
        j->s[j->n++] = (VSample){r, ver_off, len, dst, cur_have ? cur_gen : __atomic_load_n(&r->mgen, __ATOMIC_RELAXED)};
        dst += len, left -= len, ver_off += len;
        if (ver_off >= size) ver_i++, ver_off = 0;
    }
    plat_mutex_unlock_shared(&pool_lock);
    if (!j->n) { free(j); return 0; }
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = dst,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(vk_ctx()->vma, &bi, &ai, &j->buf, &j->alloc, &info) != VK_SUCCESS) { free(j); return 0; }
    j->map = info.pMappedData;
    j->sub = msub;
    mbarrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
             VK_ACCESS_2_TRANSFER_READ_BIT);
    for (int i = 0; i < j->n; i++) {
        VkBufferCopy c = {j->s[i].off, j->s[i].dst, j->s[i].len};
        vkCmdCopyBuffer(cb, j->s[i].r->mbuf, j->buf, 1, &c);
    }
    mbarrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
             VK_ACCESS_2_HOST_READ_BIT);
    vk_completion_add(fence, verify_cb, j);
    return j->n + 2;
}

int vk_mem_mirror_end(VkCommandBuffer cb, uint64_t fence) {
    if (!vk_mirror_on) return 0;
    int rec = 0;
    if (nwbl) {
        mbarrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                 VK_ACCESS_2_TRANSFER_READ_BIT);
        for (int i = 0; i < nwbl; i++) {
            wbl[i].r->wb_sub = msub;
            // In flight for the captures applied before the fence: staged ones (put_staged), and with the diff
            // write-back live ones too, which read guest memory before wb_done has put these bytes there.
            if (!mirror_stage && !wbj) continue;
            if (nwbf == cwbf) grow((void **)&wbf, &cwbf, sizeof *wbf);
            wbf[nwbf++] = (WbFlight){wbl[i].r, wbl[i].off, wbl[i].off + wbl[i].size, fence};
        }
        mrep.wb_ranges += (uint64_t)nwbl;
        if (wbj) rec += wb_after(cb) + 2;
        else rec += copy_ranges(cb, wbl, nwbl, 0, &mrep.wb_bytes, &mrep.wb_copies, NULL, NULL, NULL) + 2;
        mbarrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                 VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
        if (!wbj) nwbl = 0;   // diff: the last part's prologue, recorded after this, still copies its before bytes
    }
    if (mirror_verify) rec += verify_record(cb, fence);
    plat_mutex_lock(&mirror_stat_lock);
    uint64_t *d = (uint64_t *)&macc, *s = (uint64_t *)&mrep;
    for (size_t i = 0; i < sizeof macc / sizeof(uint64_t); i++) d[i] += s[i];
    plat_mutex_unlock(&mirror_stat_lock);
    memset(&mrep, 0, sizeof mrep);
    return rec;
}

// One summary line: with XC2_TRACE=perf every 60 frames, else at frames 600 and 1800.
static void mirror_log(uint64_t frame) {
    static uint64_t last, ww_last;
    plat_mutex_lock(&gen_lock);
    uint64_t wc = ww_calls, wb = ww_bytes, wt = ww_ticks, dc = ww_dirty_calls, dt = ww_dirty_ticks, wp = ww_pages;
    ww_pages = 0;
    uint64_t nr = n_frz_refused;
    ww_calls = ww_bytes = ww_ticks = ww_dirty_calls = ww_dirty_ticks = n_frz_refused = 0;
    plat_mutex_unlock(&gen_lock);
    double wf = frame > ww_last ? (double)(frame - ww_last) : 1.0;
    ww_last = frame;
    uint64_t fz, ff, ft, fo;
    mem_freeze_stats(&fz, &ff, &ft, &fo);
    if (rt_trace & RT_TRACE_PERF)
        rt_log("mem: write-watch frame %llu: per frame, every consumer: %.1f queries over %.1f MiB, %.3f ms (%.1f found "
               "%.0f written pages, %.3f ms); frozen %.0f MiB; since the last line: freezes %llu, thaws by a write %llu, by a file read "
               "or mapping change %llu, refused %llu",
               (unsigned long long)frame, wc / wf, wb / wf / 1048576.0, qpc_ms(wt) / wf, dc / wf, wp / wf, qpc_ms(dt) / wf,
               fz * 2.0, (unsigned long long)ff, (unsigned long long)ft, (unsigned long long)fo, (unsigned long long)nr);
    if (!vk_mirror_on) return;
    plat_mutex_lock(&mirror_stat_lock);
    MirrorAcc a = macc;
    memset(&macc, 0, sizeof macc);
    plat_mutex_unlock(&mirror_stat_lock);
    double f = frame > last ? (double)(frame - last) : 1.0, M = 1048576.0;
    last = frame;
    uint64_t fc = (uint64_t)plat_xchg64(&m_flush_calls, 0), fb = (uint64_t)plat_xchg64(&m_flush_bytes, 0);
    char ver[320] = "";
    int vn = 0;
    if (mirror_lazy)
        vn = snprintf(ver, sizeof ver, "; lazy granules used %lld (%.1f MiB) over the run",
                       (long long)__atomic_load_n(&m_gran_n, __ATOMIC_RELAXED),
                       __atomic_load_n(&m_gran_bytes, __ATOMIC_RELAXED) / 1048576.0);
    if (mirror_verify)
        snprintf(ver + vn, sizeof ver - (size_t)vn,
                 "; verify: pages compared %lld, skipped %lld (written since, or a granule not used yet), mismatches %lld",
                 (long long)plat_xchg64(&v_pages, 0), (long long)plat_xchg64(&v_skipped, 0),
                 (long long)plat_xchg64(&v_mismatch, 0));
    double sb = (double)plat_xchg64(&m_stage_bytes, 0), sd = (double)plat_xchg64(&m_stage_direct, 0);
    char wbd[160] = "";
    if (mirror_wb_diff)
        snprintf(wbd, sizeof wbd, " (changed by the GPU %.3f MiB, CPU bytes written in flight kept %.1f KiB in %.1f pages "
                 "captured again, copied whole %.3f MiB)", (double)plat_xchg64(&m_wb_changed, 0) / f / M,
                 (double)plat_xchg64(&m_wb_kept, 0) / f / 1024.0, (double)plat_xchg64(&m_wb_redo, 0) / f,
                 (double)plat_xchg64(&m_wb_whole, 0) / f / M);
    rt_log("mem: mirror frame %llu: pools %lld, %.1f MiB device-local; in host memory %lld (%.1f MiB); stay imported: "
           "budget %lld (%.1f MiB), untracked "
           "%lld, overlapping %lld, failed %lld; per frame: submits %.2f, captures %.2f of %.1f pools, upload %.3f MiB "
           "in %.1f ranges (staged %.3f MiB, %.1f ranges read on the GPU, %.3f MiB left out for write-backs in flight; "
           "staging arenas %lld, %.1f MiB), first use %.2f pools %.3f MiB, prologues with a live read %.2f, write-back %.3f MiB in %.1f "
           "ranges%s, flush calls %.1f (%.3f MiB), queries %.1f at capture (%.1f MiB) + %.1f at first use, prologues "
           "%.2f, capture cpu %.3f ms%s",
           (unsigned long long)frame, (long long)m_live_n, m_live_bytes / M, (long long)m_host_n, m_host_bytes / M,
           (long long)m_refused_n[MR_BUDGET],
           m_refused_bytes[MR_BUDGET] / M, (long long)m_refused_n[MR_UNTRACKED], (long long)m_refused_n[MR_OVERLAP],
           (long long)m_refused_n[MR_ALLOC], a.subs / f, a.captures / f, a.cap_pools / f, a.upload_bytes / f / M,
           a.upload_copies / f, sb / f / M, sd / f, a.left_out / f / M, (long long)m_stage_arena_n,
           m_stage_arena_bytes / M, a.first_n / f, a.first_bytes / f / M, a.live_subs / f,
           a.wb_bytes / f / M, a.wb_copies / f, wbd, fc / f, fb / f / M, a.cap_queries / f, a.cap_qbytes / f / M,
           a.create_queries / f, a.prologues / f, qpc_ms(a.cap_t) / f, ver);
}

// With XC2_TRACE=perf every 600 frames: what holds device-local memory, to see what grows over a long session.
// VMA's blocks and allocations on the device-local heaps, texture entries with their own memory, the VRAM mirrors and
// the objects waiting for their last submission to retire.
static void vram_log(uint64_t frame) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    VmaBudget vb[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(c->vma, vb);
    uint64_t blocks = 0, block_bytes = 0, allocs = 0, alloc_bytes = 0;
    for (uint32_t h = 0; h < c->mem_props.memoryHeapCount && h < VK_MAX_MEMORY_HEAPS; h++)
        if (c->mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            blocks += vb[h].statistics.blockCount, block_bytes += vb[h].statistics.blockBytes,
                allocs += vb[h].statistics.allocationCount, alloc_bytes += vb[h].statistics.allocationBytes;
    VkTexCensus t;
    vk_texture_census(&t);
    const double M = 1048576.0;
    uint64_t used = 0, budget = 0;
    int exact = 0;
    vk_mem_vram(&used, &budget, &exact);   // the driver's own count where it has VK_EXT_memory_budget
    rt_log("mem: vram frame %llu: %s %.0f of %.0f MiB; vma %llu blocks %.0f MiB, %llu allocations %.0f MiB; textures live "
           "%llu (own memory %llu, %.0f MiB), released %llu (own memory %llu, %.0f MiB); mirrors %lld %.0f MiB, in host "
           "memory %lld %.0f MiB; releases pending %d",
           (unsigned long long)frame, exact ? "driver" : "vma", used / M, budget / M, (unsigned long long)blocks,
           block_bytes / M, (unsigned long long)allocs, alloc_bytes / M, (unsigned long long)t.live,
           (unsigned long long)t.own_live, t.bytes_live / M, (unsigned long long)t.released,
           (unsigned long long)t.own_released, t.bytes_released / M, (long long)m_live_n, m_live_bytes / M,
           (long long)m_host_n, m_host_bytes / M, dead_pending());
}

// Device class: INTEGRATED -> uma; a discrete GPU with a DEVICE_LOCAL heap of 1 GiB or more beside a
// heap that is not device-local (host memory) -> discrete; otherwise uma (import everywhere). Sets the mirror mode.
void vk_mem_class_log(const VkPhysicalDeviceProperties *p, const VkPhysicalDeviceMemoryProperties *m, int host_import) {
    int big_local = -1, host_heap = -1;
    for (uint32_t h = 0; h < m->memoryHeapCount; h++) {
        if (m->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
            if (m->memoryHeaps[h].size >= (1ull << 30) && big_local < 0) big_local = (int)h;
        } else if (host_heap < 0) host_heap = (int)h;
    }
    static const char *const types[] = {"other", "integrated", "discrete", "virtual", "cpu"};
    int t = (int)p->deviceType;
    const char *tn = t >= 0 && t <= 4 ? types[t] : "unknown";
    const char *cls, *why;
    if (p->deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) cls = "uma", why = "integrated gpu";
    else if (p->deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) cls = "uma", why = "not a discrete gpu";
    else if (big_local < 0) cls = "uma", why = "no device-local heap of 1 GiB or more";
    else if (host_heap < 0) cls = "uma", why = "every heap is device-local";
    else cls = "discrete", why = "device-local heap separate from host memory";
    int discrete = cls[0] == 'd';
    char line[2048];
    size_t k = (size_t)snprintf(line, sizeof line, "mem: class %s (%s; device type %d %s, %s)", cls, why, t, tn, p->deviceName);
    for (uint32_t h = 0; h < m->memoryHeapCount; h++)
        k += (size_t)snprintf(line + k, k < sizeof line ? sizeof line - k : 0, "; heap %u %.0f MiB flags %#x%s%s", h,
                              m->memoryHeaps[h].size / 1048576.0, m->memoryHeaps[h].flags,
                              m->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? " DEVICE_LOCAL" : "",
                              m->memoryHeaps[h].flags & VK_MEMORY_HEAP_MULTI_INSTANCE_BIT ? " MULTI_INSTANCE" : "");
    rt_log("%s", line);
    k = (size_t)snprintf(line, sizeof line, "mem: types");
    for (uint32_t i = 0; i < m->memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = m->memoryTypes[i].propertyFlags;
        k += (size_t)snprintf(line + k, k < sizeof line ? sizeof line - k : 0, "; %u heap %u flags %#x%s%s%s%s%s", i,
                              m->memoryTypes[i].heapIndex, f, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? " DEVICE_LOCAL" : "",
                              f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? " HOST_VISIBLE" : "",
                              f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? " HOST_COHERENT" : "",
                              f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? " HOST_CACHED" : "",
                              f & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT ? " LAZY" : "");
    }
    rt_log("%s", line);
    mirror_mode(discrete, host_import);
}

// ---------------------------------------------------------------- upload batches and deferred destruction
typedef struct { VkBuffer buf; VmaAllocation alloc; } Staging;
typedef struct {
    VkCommandBuffer cb;
    VkFence fence;
    uint64_t seq;
    Staging *stg;
    int nstg, cap;
} Batch;

enum { DEAD_IMAGE = 1, DEAD_IMAGE_VMA, DEAD_VIEW, DEAD_BUFFER_VMA };
typedef struct { int kind; uint64_t handle; VmaAllocation alloc; uint64_t seq, tl; } Dead;

static PlatRMutex cmd_lock;
static PlatOnce cmd_once = PLAT_ONCE_INIT;
static VkCommandPool cmd_pool;
static Batch open_b;
static int open_active;
static Batch *inflight;
static int ninflight, cap_inflight;
static Batch *spare;                  // completed batches whose command buffer and fence are reused
static int nspare, cap_spare;
static uint64_t next_seq, done_seq;   // batches handed out / completed (all batches up to done_seq)
static Dead *dead;
static int ndead, cap_dead;
static uint64_t tl_noted;             // newest timeline value vk_sync.c reported submitted

static void cmd_init(void *p) {
    (void)p;
    return;
}

static void grow(void **arr, int *cap, size_t elem) {
    *cap = *cap ? *cap * 2 : 16;
    void *n = realloc(*arr, (size_t)*cap * elem);
    if (!n) rt_fatal("vk: out of memory (upload bookkeeping)");
    *arr = n;
}

static void free_staging(VkCtx *c, Batch *b) {
    for (int i = 0; i < b->nstg; i++) vmaDestroyBuffer(c->vma, b->stg[i].buf, b->stg[i].alloc);
    b->nstg = 0;
}

// Batches complete in submission order (one queue): retire from the front while their fences are signalled.
static void retire(VkCtx *c, int wait_all) {
    int k = 0;
    for (; k < ninflight; k++) {
        Batch *b = &inflight[k];
        if (wait_all) vkWaitForFences(c->device, 1, &b->fence, VK_TRUE, UINT64_MAX);
        else if (vkGetFenceStatus(c->device, b->fence) != VK_SUCCESS) break;
        free_staging(c, b);
        done_seq = b->seq;
        if (nspare == cap_spare) grow((void **)&spare, &cap_spare, sizeof *spare);
        spare[nspare++] = *b;
    }
    memmove(inflight, inflight + k, (size_t)(ninflight - k) * sizeof *inflight);
    ninflight -= k;
}

static void collect_locked(VkCtx *c) {
    retire(c, 0);
    uint64_t tl = 0;
    if (c->timeline) vkGetSemaphoreCounterValue(c->device, c->timeline, &tl);
    int k = 0;
    for (int i = 0; i < ndead; i++) {
        Dead *d = &dead[i];
        if (d->seq > done_seq || d->tl > tl) { dead[k++] = *d; continue; }
        switch (d->kind) {
        case DEAD_IMAGE: vkDestroyImage(c->device, (VkImage)(uintptr_t)d->handle, NULL); break;
        case DEAD_IMAGE_VMA: vmaDestroyImage(c->vma, (VkImage)(uintptr_t)d->handle, d->alloc); break;
        case DEAD_VIEW: vkDestroyImageView(c->device, (VkImageView)(uintptr_t)d->handle, NULL); break;
        case DEAD_BUFFER_VMA: vmaDestroyBuffer(c->vma, (VkBuffer)(uintptr_t)d->handle, d->alloc); break;
        }
    }
    ndead = k;
}

VkCommandBuffer vk_upload_begin(void) {
    plat_once(&cmd_once, cmd_init, NULL);
    plat_rmutex_lock(&cmd_lock);
    VkCtx *c = vk_ctx();
    if (!c) rt_fatal("vk: upload before vk_init");
    if (open_active) return open_b.cb;
    if (!cmd_pool) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                      .queueFamilyIndex = c->gfx_family};
        if (vkCreateCommandPool(c->device, &pi, NULL, &cmd_pool) != VK_SUCCESS) rt_fatal("vk: upload command pool");
    }
    retire(c, 0);
    memset(&open_b, 0, sizeof open_b);
    if (nspare) {
        Batch s = spare[--nspare];
        open_b.cb = s.cb, open_b.fence = s.fence, open_b.stg = s.stg, open_b.cap = s.cap;
        vkResetCommandBuffer(open_b.cb, 0);
        vkResetFences(c->device, 1, &open_b.fence);
    } else {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmd_pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkAllocateCommandBuffers(c->device, &ai, &open_b.cb) != VK_SUCCESS ||
            vkCreateFence(c->device, &fi, NULL, &open_b.fence) != VK_SUCCESS)
            rt_fatal("vk: upload command buffer");
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(open_b.cb, &bi);
    open_b.seq = ++next_seq;
    vk_crumb(open_b.cb, VK_CRUMB_UPLOAD, open_b.seq);
    open_active = 1;
    return open_b.cb;
}

void vk_upload_end(void) { plat_rmutex_unlock(&cmd_lock); }

// Staging memory comes from a pool of its own that keeps STG_MIN_BLOCKS blocks from its first use (at boot). In the
// default pools VMA creates a block under the lock of its memory type (VmaBlockVector::Allocate), so a block made by
// the headroom thread (vk_headroom.c) or a burst of uploads held every staging allocation of the render thread: one
// took 47-50 ms, for a few bytes, in the first frame after a save load. Larger buffers than a block go to the default
// pool.
#define STG_BLOCK (64ull << 20)
#define STG_MIN_BLOCKS 2
static VmaPool stg_pool;
static int stg_pool_tried;

void *vk_staging(VkDeviceSize size, VkBuffer *buf, VmaAllocation *alloc) {
    VkCtx *c = vk_ctx();
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size ? size : 16,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo aci = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                   .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    if (!__atomic_load_n(&stg_pool_tried, __ATOMIC_ACQUIRE)) {
        plat_once(&cmd_once, cmd_init, NULL);
        plat_rmutex_lock(&cmd_lock);
        if (!stg_pool_tried) {
            uint32_t type;
            // On an integrated GPU the pool starts without blocks (XC2_STG_LAZY=0 restores the two made at start).
            // Those two are 128 MiB of the memory the game and the headroom thread share; issue #83's Intel HD 520 crash
            // came right after they were made. Not tested on that GPU.
            int lazy = c->props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && cfg_bool("XC2_STG_LAZY");
            VmaPoolCreateInfo pi = {.blockSize = STG_BLOCK, .minBlockCount = lazy ? 0 : STG_MIN_BLOCKS};
            if (vmaFindMemoryTypeIndexForBufferInfo(c->vma, &bi, &aci, &type) == VK_SUCCESS) {
                pi.memoryTypeIndex = type;
                if (vmaCreatePool(c->vma, &pi, &stg_pool) != VK_SUCCESS) stg_pool = NULL;
            }
            rt_log("vk: staging pool %s (%u blocks of %llu MiB kept at start)", stg_pool ? "created" : "unavailable: default pool",
                   (unsigned)pi.minBlockCount, (unsigned long long)(STG_BLOCK >> 20));
            __atomic_store_n(&stg_pool_tried, 1, __ATOMIC_RELEASE);
        }
        plat_rmutex_unlock(&cmd_lock);
    }
    if (stg_pool && bi.size <= STG_BLOCK / 2) aci.pool = stg_pool;
    VmaAllocationInfo info;
    VkBuffer b;
    VmaAllocation a;
    VkResult r = vmaCreateBuffer(c->vma, &bi, &aci, &b, &a, &info);
    if (r != VK_SUCCESS) rt_fatal("vk: staging buffer of %llu bytes failed (%d)", (unsigned long long)size, (int)r);
    *buf = b;
    if (alloc) *alloc = a;   // the caller destroys it (vmaDestroyBuffer) after vk_upload_flush(1)
    else {
        if (open_b.nstg == open_b.cap) grow((void **)&open_b.stg, &open_b.cap, sizeof *open_b.stg);
        open_b.stg[open_b.nstg++] = (Staging){b, a};
    }
    return info.pMappedData;
}

uint64_t vk_upload_flush(int wait) {
    plat_once(&cmd_once, cmd_init, NULL);
    plat_rmutex_lock(&cmd_lock);
    VkCtx *c = vk_ctx();
    uint64_t seq = next_seq;
    // Uploads queue their deswizzles under cmd_lock (vk_texture.c tj_add): with it held, none is added meanwhile
    if (open_active) vk_texture_jobs_wait();
    if (c && open_active) {
        for (int i = 0; i < open_b.nstg; i++) vmaFlushAllocation(c->vma, open_b.stg[i].alloc, 0, VK_WHOLE_SIZE);
        vk_crumb(open_b.cb, VK_CRUMB_UPLOAD_END, open_b.seq);
        vkEndCommandBuffer(open_b.cb);
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &open_b.cb};
        vk_queue_lock();
        VkResult r = vkQueueSubmit(c->gfx_queue, 1, &si, open_b.fence);
        vk_queue_unlock();
        if (r != VK_SUCCESS) {
            vk_device_fault_report(r);
            rt_fatal("vk: upload submit failed (%d)", (int)r);
        }
        if (ninflight == cap_inflight) grow((void **)&inflight, &cap_inflight, sizeof *inflight);
        inflight[ninflight++] = open_b;
        open_active = 0;
    }
    if (c && wait) {
        while (ninflight && done_seq < seq) {
            vkWaitForFences(c->device, 1, &inflight[0].fence, VK_TRUE, UINT64_MAX);
            retire(c, 0);
        }
    }
    if (c) collect_locked(c);
    plat_rmutex_unlock(&cmd_lock);
    return seq;
}

static void defer(int kind, uint64_t handle, VmaAllocation alloc) {
    plat_once(&cmd_once, cmd_init, NULL);
    plat_rmutex_lock(&cmd_lock);
    if (ndead == cap_dead) grow((void **)&dead, &cap_dead, sizeof *dead);
    // The open batch may record into the object: it counts as the newest user.
    dead[ndead++] = (Dead){kind, handle, alloc, open_active ? open_b.seq : next_seq, tl_noted};
    plat_rmutex_unlock(&cmd_lock);
}

static int dead_pending(void) {
    plat_once(&cmd_once, cmd_init, NULL);
    plat_rmutex_lock(&cmd_lock);
    int n = ndead;
    plat_rmutex_unlock(&cmd_lock);
    return n;
}

void vk_defer_image(VkImage img, VmaAllocation alloc) {
    if (img) defer(alloc ? DEAD_IMAGE_VMA : DEAD_IMAGE, (uint64_t)(uintptr_t)img, alloc);
}
void vk_defer_view(VkImageView view) { if (view) defer(DEAD_VIEW, (uint64_t)(uintptr_t)view, NULL); }
void vk_defer_buffer(VkBuffer buf, VmaAllocation alloc) {
    if (buf) defer(DEAD_BUFFER_VMA, (uint64_t)(uintptr_t)buf, alloc);
}

void vk_mem_note_submit(uint64_t timeline_value) {
    plat_once(&cmd_once, cmd_init, NULL);
    plat_rmutex_lock(&cmd_lock);
    if (timeline_value > tl_noted) tl_noted = timeline_value;
    plat_rmutex_unlock(&cmd_lock);
}

void vk_mem_collect(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    plat_once(&cmd_once, cmd_init, NULL);
    plat_rmutex_lock(&cmd_lock);
    collect_locked(c);
    plat_rmutex_unlock(&cmd_lock);
}

void vk_mem_stats(VkMemStats *s) {
    memset(s, 0, sizeof *s);
    plat_mutex_lock_shared(&pool_lock);
    for (int i = 0; i < pool_index.n; i++) {
        const PoolRec *r = pool_index.e[i].buf;
        if (r->kind == POOL_IMPORT) s->imported_pools++;
        else if (r->kind == POOL_PHYS) s->physical_pools++;
        else s->virtual_pools++;
    }
    plat_mutex_unlock_shared(&pool_lock);
    s->import_failures = (uint64_t)n_import_failures;
    s->upload_batches = next_seq;
}

void vk_mem_shutdown(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    vk_upload_flush(1);
    vk_queue_lock();
    vkDeviceWaitIdle(c->device);
    vk_queue_unlock();
    vk_texture_shutdown();
    plat_rmutex_lock(&cmd_lock);
    retire(c, 1);
    uint64_t keep = tl_noted;
    tl_noted = 0;
    for (int i = 0; i < ndead; i++) dead[i].seq = 0, dead[i].tl = 0;   // the device is idle
    collect_locked(c);
    tl_noted = keep;
    for (int i = 0; i < nspare; i++) {
        vkDestroyFence(c->device, spare[i].fence, NULL);
        free(spare[i].stg);
    }
    nspare = 0;
    if (cmd_pool) vkDestroyCommandPool(c->device, cmd_pool, NULL);
    cmd_pool = VK_NULL_HANDLE;
    if (stg_pool) vmaDestroyPool(c->vma, stg_pool);   // after retire: no staging buffer is left in it
    stg_pool = NULL;
    stg_pool_tried = 0;
    plat_rmutex_unlock(&cmd_lock);
    for (int i = 0; i < nsar; i++) stage_done(sar[i].st);   // the shadow captures' arenas (apply_shadow): the device is idle
    nsar = nsapl = 0;
    plat_mutex_lock(&stage_lock);   // the free arenas; one whose completion has not run yet stays to process exit
    for (StageArena *a = stage_free, *next; a; a = next) next = a->next, vmaDestroyBuffer(c->vma, a->buf, a->alloc), free(a);
    stage_free = NULL, stage_nfree = 0;
    plat_mutex_unlock(&stage_lock);
    nwbf = 0;
    plat_mutex_lock(&pool_lock);
    for (int i = 0; i < pool_index.n; i++) destroy_rec(c, pool_index.e[i].buf);
    pool_index.n = 0;
    nm = npend = nwbl = wsnap_n = 0;   // mirrors went with their pools
    wbj = NULL;   // its completion owns it
    plat_mutex_lock(&redo_lock);
    nwredo = 0;
    plat_mutex_unlock(&redo_lock);
    plat_mutex_lock(&shadow_lock);
    for (int i = 0; i < nspend; i++) snap_release(spend[i].snap);
    nstouch = nspend = nsdone = 0;   // shadows too, and the write-backs a capture may predate
    s_live_n = s_live_bytes = 0;
    plat_mutex_unlock(&shadow_lock);
    for (int i = 0; i < nretiring; i++) destroy_rec(c, retiring[i]);   // finalized ones whose callback never ran
    nretiring = 0;
    __atomic_add_fetch(&pool_gen, 1, __ATOMIC_RELEASE);
    nphys = 0;
    plat_mutex_unlock(&pool_lock);
    plat_mutex_lock(&gen_lock);
    for (uint64_t i = 0; i < GEN_CHUNKS; i++) free(gen_chunk[i]), gen_chunk[i] = NULL;
    plat_mutex_unlock(&gen_lock);
}

// ---- crash report (crash.c)
// Which pool holds guest address a, and how the GPU sees its bytes. 0 when no pool holds a. The crashed thread, or one
// stopped meanwhile, may hold pool_lock exclusively: after 200 ms without it the pools are not read at all (a writer
// may be moving the index or freeing a record, and a fault here would cut the report short), and out says so.
int vk_mem_describe(uint64_t a, char *out, size_t n) {
    if (!vk_ctx() || !n) return 0;
    static int gave_up;   // a report describes many addresses: after one wait, the others try once
    int locked = 0;
    uint64_t until = plat_now_ns() + (gave_up ? 0 : 200000000ull);
    while (!(locked = plat_mutex_trylock_shared(&pool_lock)) && plat_now_ns() < until) plat_sleep_ms(1);
    if (!locked) {
        gave_up = 1;
        snprintf(out, n, "NVN pools not read: their lock is held (by this thread or a stopped one)");
        return 1;
    }
    const pidx_ent *e = pidx_find(&pool_index, (uintptr_t)a, 1);
    int found = 0;
    if (e && e->buf) {
        const PoolRec *r = e->buf;
        const char *kind = r->kind == POOL_IMPORT ? "imported" : r->kind == POOL_PHYS ? "physical" : "virtual";
        const char *how = r->kind != POOL_IMPORT ? ""
                        : r->salloc ? ", shadow storage"
                        : r->mstate == MS_ON ? (r->mhost ? ", VRAM mirror in host memory" : ", VRAM mirror")
                        : r->mstate == MS_REFUSED ? ", mirror refused (read live)" : ", read live";
        char gran[64] = "";
        if (r->mstate == MS_ON && r->gsub && a >= r->import_lo && ((a - r->import_lo) >> GRAN_SHIFT) < r->ngran)
            snprintf(gran, sizeof gran, ", granule first used by submission %u",
                     r->gsub[(a - r->import_lo) >> GRAN_SHIFT]);
        snprintf(out, n, "NVN %s pool %#llx+%#llx flags %#x, offset %#llx%s%s%s", kind, (unsigned long long)r->lo,
                 (unsigned long long)r->size, r->flags, (unsigned long long)(a - r->lo), how, gran,
                 r->bufbound ? ", bound as a buffer" : "");
        found = 1;
    }
    plat_mutex_unlock_shared(&pool_lock);
    return found;
}