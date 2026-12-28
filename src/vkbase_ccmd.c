/*
 * virtio-kbase: ccmd dispatcher (vdrm_ccmd_req -> /dev/mali0)
 * SPDX-License-Identifier: MIT
 */

#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "vkbase_internal.h"
#include <stdio.h>

static inline uint32_t
align_up_u32(uint32_t v, uint32_t a)
{
   return (v + a - 1u) & ~(a - 1u);
}

static void *
get_rsp_ptr(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr,
            size_t rsp_len)
{
   if (!ctx->shmem_ptr || rsp_len < sizeof(struct vdrm_ccmd_rsp))
      return NULL;
   if (hdr->rsp_off & 7u)
      return NULL;
   size_t rsp_mem_sz = ctx->shmem_size - ctx->rsp_mem_offset;
   if (hdr->rsp_off > rsp_mem_sz || rsp_len > rsp_mem_sz - hdr->rsp_off)
      return NULL;
   struct vdrm_ccmd_rsp *p =
      (struct vdrm_ccmd_rsp *)(ctx->shmem_ptr + ctx->rsp_mem_offset + hdr->rsp_off);
   /* Defense in depth (inspired by virglrenderer drm_context.c): if guest
    * pre-populated rsp->len via vdrm_alloc_rsp(), never overflow it. */
   uint32_t guest_cap = *(volatile uint32_t *)&p->len;
   if (guest_cap != 0 && rsp_len > guest_cap)
      return NULL;
   memset(p, 0, rsp_len);
   p->len = (uint32_t)rsp_len;
   return p;
}

static struct vkbase_bo *
alloc_bo_slot(struct vkbase_context *ctx)
{
   /* Encode slot index in low 13 bits (VKBASE_MAX_OBJECTS == 8192) so
    * find_bo() is O(1) direct indexing. */
   for (uint32_t n = 0; n < VKBASE_MAX_OBJECTS; n++) {
      uint32_t idx = (ctx->next_bo_id + n) & (VKBASE_MAX_OBJECTS - 1u);
      if (ctx->bos[idx].kind == VKBASE_BO_NONE) {
         uint32_t gen = (++ctx->next_bo_id) & 0x7ffffu;
         if (gen == 0)
            gen = ++ctx->next_bo_id;
         memset(&ctx->bos[idx], 0, sizeof(ctx->bos[idx]));
         ctx->bos[idx].id = (gen << 13) | idx;
         ctx->bos[idx].dmabuf_fd = -1;
         return &ctx->bos[idx];
      }
   }
   return NULL;
}

static struct vkbase_bo *
find_bo(struct vkbase_context *ctx, uint32_t bo_id)
{
   if (!bo_id)
      return NULL;
   uint32_t idx = bo_id & (VKBASE_MAX_OBJECTS - 1u);
   if (ctx->bos[idx].kind != VKBASE_BO_NONE && ctx->bos[idx].id == bo_id)
      return &ctx->bos[idx];
   return NULL;
}

static struct vkbase_csg *
find_csg(struct vkbase_context *ctx, uint32_t csg_id)
{
   if (csg_id == 0 || csg_id > VKBASE_MAX_CSGS)
      return NULL;
   struct vkbase_csg *g = &ctx->csgs[csg_id - 1];
   return g->in_use ? g : NULL;
}

static struct vkbase_queue *
find_queue(struct vkbase_context *ctx, uint32_t queue_id)
{
   if (queue_id == 0 || queue_id > VKBASE_MAX_QUEUES)
      return NULL;
   struct vkbase_queue *q = &ctx->queues[queue_id - 1];
   return q->in_use ? q : NULL;
}

static uint64_t
monotonic_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int
handle_get_props(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_get_props_req))
      return -EINVAL;
   const struct vkbase_ccmd_get_props_req *req =
      (const struct vkbase_ccmd_get_props_req *)hdr;

   size_t blob_sz = ctx->dev->gpuprops_size;
   if (blob_sz > 65536u)
      blob_sz = 65536u;
   if (req->max_blob_size < blob_sz)
      blob_sz = req->max_blob_size;

   size_t total_rsp = sizeof(struct vkbase_ccmd_get_props_rsp) +
                      align_up_u32((uint32_t)blob_sz, 8u);
   struct vkbase_ccmd_get_props_rsp *rsp = get_rsp_ptr(ctx, hdr, total_rsp);
   if (!rsp)
      return -EINVAL;

   rsp->ret = 0;
   rsp->caps = ctx->dev->caps;
   if (ctx->arena_io_coherent)
      rsp->caps |= VKBASE_CAP_ARENA_IO_COHERENT;
   else
      rsp->caps &= ~VKBASE_CAP_ARENA_IO_COHERENT;
   if (!ctx->worker_lock_init || !ctx->shmem_ptr)
      rsp->caps &= ~(VKBASE_CAP_FAST_RING | VKBASE_CAP_EVENT_READ);

   if ((req->guest_caps & VKBASE_REQUIRED_CAPS) != VKBASE_REQUIRED_CAPS ||
       (rsp->caps & VKBASE_REQUIRED_CAPS) != VKBASE_REQUIRED_CAPS) {
      rsp->ret = -EPROTONOSUPPORT;
      return 0;
   }
   rsp->uapi_major = ctx->dev->uapi_major;
   rsp->uapi_minor = ctx->dev->uapi_minor;
   rsp->arena_gpu_va = ctx->arena_gpu_va;
   rsp->arena_size = ctx->dev->arena.size;
   rsp->vram_size = ctx->dev->vram_size;

   rsp->csf_version = ctx->dev->csf.version;
   rsp->csf_features = ctx->dev->csf.features;
   rsp->csf_group_count = ctx->dev->csf.group_count;
   rsp->csf_streams_per_group = ctx->dev->csf.streams_per_group;
   rsp->csf_stream_features = ctx->dev->csf.stream_features;
   rsp->csf_instr_features = ctx->dev->csf.instr_features;

   rsp->gpu_mem_group = ctx->dev->gpu_mem_group;
   rsp->blob_size = (uint32_t)blob_sz;
   if (blob_sz > 0)
      memcpy(rsp->blob, ctx->dev->gpuprops_blob, blob_sz);
   return 0;
}

static int
handle_get_timeinfo(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_get_timeinfo_req))
      return -EINVAL;
   const struct vkbase_ccmd_get_timeinfo_req *req =
      (const struct vkbase_ccmd_get_timeinfo_req *)hdr;
   struct vkbase_ccmd_get_timeinfo_rsp *rsp =
      get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;

   union kbase_ioctl_get_cpu_gpu_timeinfo ti = {0};
   ti.in.request_flags = req->request_flags;
   if (ioctl(ctx->mali_fd, KBASE_IOCTL_GET_CPU_GPU_TIMEINFO, &ti) < 0) {
      rsp->ret = -errno;
      return 0;
   }
   rsp->ret = 0;
   rsp->sec = ti.out.sec;
   rsp->nsec = ti.out.nsec;
   rsp->timestamp = ti.out.timestamp;
   rsp->cycle_counter = ti.out.cycle_counter;
   return 0;
}

static int
handle_arena_alloc(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_arena_alloc_req))
      return -EINVAL;
   const struct vkbase_ccmd_arena_alloc_req *req =
      (const struct vkbase_ccmd_arena_alloc_req *)hdr;
   struct vkbase_ccmd_arena_alloc_rsp *rsp =
      get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;

   struct vkbase_bo *bo = alloc_bo_slot(ctx);
   if (!bo) {
      rsp->ret = -ENOSPC;
      return 0;
   }

   if (!req->size || req->size > UINT64_MAX - (VKBASE_PAGE_SIZE - 1)) {
      rsp->ret = -EINVAL;
      return 0;
   }
   uint64_t size = (req->size + VKBASE_PAGE_SIZE - 1) & ~(VKBASE_PAGE_SIZE - 1);
   uint64_t off = 0;
   int ret = vkbase_arena_alloc(&ctx->dev->arena, size, req->align, &off);
   if (ret < 0) {
      rsp->ret = ret;
      return 0;
   }

   bo->kind = VKBASE_BO_ARENA;
   bo->flags = req->flags;
   bo->size = size;
   bo->arena_offset = off;
   bo->gpu_va = ctx->arena_gpu_va + off;

   rsp->ret = 0;
   rsp->bo_id = bo->id;
   rsp->arena_offset = off;
   rsp->gpu_va = bo->gpu_va;
   rsp->size = size;
   return 0;
}

static int
handle_arena_free(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_arena_free_req))
      return -EINVAL;
   const struct vkbase_ccmd_arena_free_req *req =
      (const struct vkbase_ccmd_arena_free_req *)hdr;

   struct vkbase_bo *bo = find_bo(ctx, req->bo_id);
   if (!bo || bo->kind != VKBASE_BO_ARENA)
      return 0;

   vkbase_arena_free(&ctx->dev->arena, bo->arena_offset, bo->size);
   bo->kind = VKBASE_BO_NONE;
   return 0;
}

static int
handle_bo_alloc(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_bo_alloc_req))
      return -EINVAL;
   const struct vkbase_ccmd_bo_alloc_req *req =
      (const struct vkbase_ccmd_bo_alloc_req *)hdr;
   struct vkbase_ccmd_bo_alloc_rsp *rsp = get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;

   struct vkbase_bo *bo = alloc_bo_slot(ctx);
   if (!bo) {
      rsp->ret = -ENOSPC;
      return 0;
   }

   if (!req->size || req->size > UINT64_MAX - (VKBASE_PAGE_SIZE - 1)) {
      rsp->ret = -EINVAL;
      return 0;
   }
   uint64_t size = (req->size + VKBASE_PAGE_SIZE - 1) & ~(VKBASE_PAGE_SIZE - 1);
   if (req->flags & VKBASE_BO_FLAG_SCANOUT_DMAHEAP) {
      int dmabuf_fd = -1;
      uint64_t gpu_va = 0;
      void *gpu_map = NULL;
      int ret = vkbase_mali_alloc_dma_heap(ctx->dev->dma_heap_path,
                                           ctx->mali_fd, size,
                                           &dmabuf_fd, &gpu_va, &gpu_map);
      if (ret < 0) {
         rsp->ret = ret;
         return 0;
      }
      bo->kind = VKBASE_BO_DMA_HEAP;
      bo->flags = req->flags;
      bo->size = size;
      bo->gpu_va = gpu_va;
      bo->cpu_map = gpu_map;
      bo->dmabuf_fd = dmabuf_fd;
   } else {
      uint64_t kflags = BASE_MEM_PROT_GPU_RD;
      bool want_cpu_map = false;
      if (req->flags & VKBASE_BO_FLAG_GPU_EXEC) {
         /* mali_kbase enforces W^X: GPU_EX must NOT combine with GPU_WR */
         kflags |= BASE_MEM_PROT_GPU_EX | BASE_MEM_PROT_CPU_RD |
                   BASE_MEM_PROT_CPU_WR | BASE_MEM_CACHED_CPU;
         want_cpu_map = true;
      } else {
         if (!(req->flags & VKBASE_BO_FLAG_GPU_RO))
            kflags |= BASE_MEM_PROT_GPU_WR;
         kflags |= BASE_MEM_SAME_VA;
         if (!(req->flags & (VKBASE_BO_FLAG_UNCACHED_GPU | VKBASE_BO_FLAG_CSF_EVENT)))
            kflags |= BASE_MEM_COHERENT_LOCAL;
      }
      if (req->flags & VKBASE_BO_FLAG_SAME_4GB)
         kflags |= BASE_MEM_GPU_VA_SAME_4GB_PAGE;
      if (req->flags & VKBASE_BO_FLAG_CSF_EVENT) {
         if (!ctx->dev->has_ace_lite || req->flags != VKBASE_BO_FLAG_CSF_EVENT) {
            rsp->ret = -EOPNOTSUPP;
            return 0;
         }
         kflags |= BASE_MEM_CSF_EVENT | BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                   BASE_MEM_CACHED_CPU | BASE_MEM_COHERENT_SYSTEM;
         want_cpu_map = true;
      }
      if (req->flags & VKBASE_BO_FLAG_UNCACHED_GPU)
         kflags |= BASE_MEM_UNCACHED_GPU;
      if (req->mem_group)
         kflags |= ((uint64_t)(req->mem_group & 0xfu) << 22);

      bool charge_vram = !(req->flags & VKBASE_BO_FLAG_CSF_EVENT);
      if (charge_vram && ctx->dev->vram_size > 0) {
         uint64_t cur = __atomic_load_n(&ctx->dev->vram_used_bytes, __ATOMIC_RELAXED);
         for (;;) {
            if (size > ctx->dev->vram_size || cur > ctx->dev->vram_size - size) {
               rsp->ret = -ENOMEM;
               return 0;
            }
            if (__atomic_compare_exchange_n(&ctx->dev->vram_used_bytes, &cur,
                                            cur + size, true,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED))
               break;
         }
      } else if (charge_vram) {
         __atomic_add_fetch(&ctx->dev->vram_used_bytes, size, __ATOMIC_RELAXED);
      }

      uint64_t gpu_va = 0;
      void *cpu_map = NULL;
      bool need_free = false;
      int ret = vkbase_mali_alloc_bo(ctx->mali_fd, size, kflags, want_cpu_map,
                                     &gpu_va, &cpu_map, &need_free);
      if (ret < 0) {
         if (charge_vram)
            __atomic_sub_fetch(&ctx->dev->vram_used_bytes, size, __ATOMIC_RELAXED);
         rsp->ret = ret;
         return 0;
      }
      bo->kind = VKBASE_BO_GPU_ONLY;
      bo->flags = req->flags;
      bo->size = size;
      bo->gpu_va = gpu_va;
      bo->cpu_map = cpu_map;
      bo->need_mem_free = need_free;
      bo->counts_vram = charge_vram;
   }

   rsp->ret = 0;
   rsp->bo_id = bo->id;
   rsp->gpu_va = bo->gpu_va;
   rsp->size = bo->size;
   return 0;
}

static int
handle_event_io(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   const struct vkbase_ccmd_event_io_req *req = (const void *)hdr;
   if (hdr->len != sizeof(*req) || req->write > 1 || !req->size ||
       req->size > sizeof(req->words) || ((req->size | req->offset) & 7))
      return -EINVAL;
   struct vkbase_bo *bo = find_bo(ctx, req->bo_id);
   if (!bo || bo->kind != VKBASE_BO_GPU_ONLY || !bo->cpu_map ||
       bo->flags != VKBASE_BO_FLAG_CSF_EVENT || req->offset > bo->size ||
       req->size > bo->size - req->offset)
      return -EINVAL;
   struct vkbase_ccmd_event_io_rsp *rsp = get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;
   uint64_t *words = (uint64_t *)bo->cpu_map + req->offset / 8;
   for (uint32_t i = 0; i < req->size / 8; ++i) {
      if (req->write)
         __atomic_store_n(&words[i], req->words[i], __ATOMIC_RELEASE);
      else
         rsp->words[i] = __atomic_load_n(&words[i], __ATOMIC_ACQUIRE);
   }
   return 0;
}

static int
handle_bo_write(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_bo_write_req))
      return -EINVAL;
   const struct vkbase_ccmd_bo_write_req *req =
      (const struct vkbase_ccmd_bo_write_req *)hdr;

   if ((size_t)req->data_size > hdr->len - sizeof(*req))
      return -EINVAL;

   struct vkbase_bo *bo = find_bo(ctx, req->bo_id);
   if (!bo || bo->kind != VKBASE_BO_GPU_ONLY ||
       !(bo->flags & VKBASE_BO_FLAG_GPU_EXEC) ||
       !bo->cpu_map || req->offset > bo->size ||
       req->data_size > bo->size - req->offset) {
      vkbase_log("vkbase: ctx=%u bo_write invalid bo=%u off=%llu sz=%u",
                 ctx->ctx_id, req->bo_id, (unsigned long long)req->offset, req->data_size);
      return -EINVAL;
   }

   /* Fire-and-forget async ccmd: NEVER touch shmem rsp_mem (rsp_off is 0 and
    * would clobber concurrent synchronous responses at rsp_mem[0]). */
   if (req->data_size > 0) {
      memcpy((uint8_t *)bo->cpu_map + req->offset, req->data, req->data_size);
      return vkbase_mali_mem_sync(ctx->mali_fd, bo->gpu_va,
                           (uintptr_t)bo->cpu_map + req->offset,
                           req->data_size, BASE_SYNCSET_OP_MSYNC);
   }
   return 0;
}

static int
handle_bo_alias_create(struct vkbase_context *ctx,
                       const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_bo_alias_create_req))
      return -EINVAL;
   const struct vkbase_ccmd_bo_alias_create_req *req =
      (const struct vkbase_ccmd_bo_alias_create_req *)hdr;
   struct vkbase_ccmd_bo_alias_create_rsp *rsp =
      get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;

   if (!req->stride_size || (req->stride_size & (VKBASE_PAGE_SIZE - 1)) ||
       !req->count || req->count > 4u ||
       req->stride_size > (1ull << 32) / req->count) {
      rsp->ret = -EINVAL;
      return 0;
   }

   struct vkbase_bo *bo = alloc_bo_slot(ctx);
   if (!bo) {
      rsp->ret = -ENOSPC;
      return 0;
   }

   uint64_t alias_va = 0, backing_va = 0;
   void *alias_map = NULL, *backing_map = NULL;
   bool backing_need_free = false;
   int ret = vkbase_mali_alloc_alias(ctx->mali_fd, req->stride_size, req->count,
                                     req->mem_group,
                                     &alias_va, &alias_map,
                                     &backing_va, &backing_map,
                                     &backing_need_free);
   if (ret < 0) {
      rsp->ret = ret;
      return 0;
   }

   bo->kind = VKBASE_BO_ALIAS;
   bo->size = req->stride_size * (uint64_t)req->count;
   bo->gpu_va = alias_va;
   bo->cpu_map = alias_map;
   bo->backing_gpu_va = backing_va;
   bo->backing_cpu_map = backing_map;
   bo->backing_size = req->stride_size;
   bo->backing_need_mem_free = backing_need_free;

   rsp->ret = 0;
   rsp->bo_id = bo->id;
   rsp->gpu_va = alias_va;
   rsp->total_size = bo->size;
   return 0;
}

static int
handle_bo_free(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_bo_free_req))
      return -EINVAL;
   const struct vkbase_ccmd_bo_free_req *req =
      (const struct vkbase_ccmd_bo_free_req *)hdr;

   struct vkbase_bo *bo = find_bo(ctx, req->bo_id);
   if (!bo)
      return 0;

   for (unsigned i = 0; i < VKBASE_MAX_CSGS; i++)
      if (ctx->csgs[i].in_use && ctx->csgs[i].dvs_bo_id == bo->id)
         return -EBUSY;

   /* Clear any scanout binding referencing this BO */
   for (uint32_t i = 0; i < VKBASE_MAX_SCANOUTS; i++) {
      if (ctx->scanouts[i].in_use && ctx->scanouts[i].bo_id == bo->id)
         ctx->scanouts[i].in_use = false;
   }

   if (bo->kind == VKBASE_BO_ARENA) {
      vkbase_arena_free(&ctx->dev->arena, bo->arena_offset, bo->size);
   } else if (bo->kind == VKBASE_BO_GPU_ONLY) {
      vkbase_mali_free_bo(ctx->mali_fd, bo->gpu_va, bo->cpu_map,
                          bo->size, bo->need_mem_free);
      if (bo->counts_vram) {
         __atomic_sub_fetch(&ctx->dev->vram_used_bytes, bo->size,
                            __ATOMIC_RELAXED);
         bo->counts_vram = false;
      }
   } else if (bo->kind == VKBASE_BO_DMA_HEAP) {
      /* Invalidate any borrowed dmabuf_res slot referencing this BO's gpu_va
       * so a subsequent re-import cannot hand back a freed Mali GPU VA. */
      for (uint32_t i = 0; i < VKBASE_MAX_DMABUF_RES; i++) {
         if (ctx->dmabuf_res[i].in_use && ctx->dmabuf_res[i].borrowed &&
             ctx->dmabuf_res[i].gpu_va == bo->gpu_va) {
            ctx->dmabuf_res[i].in_use = false;
            ctx->dmabuf_res[i].borrowed = false;
            ctx->dmabuf_res[i].gpu_va = 0;
            ctx->dmabuf_res[i].gpu_map = NULL;
         }
      }
      if (bo->cpu_map) {
         munmap(bo->cpu_map, bo->size);
      } else if (bo->gpu_va) {
         struct kbase_ioctl_mem_free mf = { .gpu_addr = bo->gpu_va };
         (void)ioctl(ctx->mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
      }
      if (bo->dmabuf_fd >= 0)
         close(bo->dmabuf_fd);
   } else if (bo->kind == VKBASE_BO_ALIAS) {
      if (bo->cpu_map && bo->cpu_map != MAP_FAILED)
         munmap(bo->cpu_map, bo->size);
      if (bo->backing_gpu_va) {
         vkbase_mali_free_bo(ctx->mali_fd, bo->backing_gpu_va,
                             bo->backing_cpu_map, bo->backing_size,
                             bo->backing_need_mem_free);
      }
   }
   bo->kind = VKBASE_BO_NONE;
   return 0;
}

static int
handle_bo_sync(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_bo_sync_req))
      return -EINVAL;
   const struct vkbase_ccmd_bo_sync_req *req =
      (const struct vkbase_ccmd_bo_sync_req *)hdr;
   struct vkbase_ccmd_bo_sync_rsp *rsp = get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;

   struct vkbase_bo *bo = find_bo(ctx, req->bo_id);
   if (!bo || bo->kind != VKBASE_BO_ARENA) {
      rsp->ret = -ENOENT;
      return 0;
   }
   if (req->offset > bo->size || req->size > bo->size - req->offset) {
      rsp->ret = -EINVAL;
      return 0;
   }
   if (req->op != VKBASE_SYNC_TO_DEVICE && req->op != VKBASE_SYNC_FROM_DEVICE) {
      rsp->ret = -EINVAL;
      return 0;
   }

   /* Hardware safety rule (MT6991 r49p1): NEVER invoke KBASE_IOCTL_MEM_SYNC on
    * a USER_BUFFER Arena region. On coherent ACE-Lite hardware CPU/GPU caches
    * are hardware-snooped; otherwise use ARM64 userspace dc cvac/civac. */
   if (ctx->arena_io_coherent) {
      rsp->ret = 0;
      return 0;
   }
   uint8_t op = (req->op == VKBASE_SYNC_FROM_DEVICE) ? BASE_SYNCSET_OP_CSYNC
                                                     : BASE_SYNCSET_OP_MSYNC;
   uint64_t user_addr =
      (uintptr_t)ctx->dev->arena.host_ptr + bo->arena_offset + req->offset;
   rsp->ret = vkbase_mali_mem_sync(ctx->mali_fd, ctx->arena_gpu_va,
                                   user_addr, req->size, op);
   return 0;
}

static int
handle_heap_create(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_heap_create_req))
      return -EINVAL;
   const struct vkbase_ccmd_heap_create_req *req =
      (const struct vkbase_ccmd_heap_create_req *)hdr;
   struct vkbase_ccmd_heap_create_rsp *rsp =
      get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;

   uint32_t slot = VKBASE_MAX_HEAPS;
   for (uint32_t i = 0; i < VKBASE_MAX_HEAPS; i++) {
      if (!ctx->heaps[i].in_use) {
         slot = i;
         break;
      }
   }
   if (slot == VKBASE_MAX_HEAPS) {
      rsp->ret = -ENOSPC;
      return 0;
   }

   uint64_t heap_va = 0, first_chunk_va = 0;
   if (req->flags & 1u) {
      union kbase_ioctl_cs_tiler_heap_init_v2 hi = {0};
      hi.in.chunk_size = req->chunk_size;
      hi.in.initial_chunks = req->initial_chunks;
      hi.in.max_chunks = req->max_chunks;
      hi.in.target_in_flight = req->target_in_flight;
      hi.in.group_id = req->group_id;
      hi.in.buf_desc_va = req->buf_desc_va;
      if (ioctl(ctx->mali_fd, KBASE_IOCTL_CS_TILER_HEAP_INIT_V2, &hi) < 0) {
         rsp->ret = -errno;
         return 0;
      }
      heap_va = hi.out.gpu_heap_va;
      first_chunk_va = hi.out.first_chunk_va;
   } else {
      union kbase_ioctl_cs_tiler_heap_init hi = {0};
      hi.in.chunk_size = req->chunk_size;
      hi.in.initial_chunks = req->initial_chunks;
      hi.in.max_chunks = req->max_chunks;
      hi.in.target_in_flight = req->target_in_flight;
      hi.in.group_id = req->group_id;
      if (ioctl(ctx->mali_fd, KBASE_IOCTL_CS_TILER_HEAP_INIT, &hi) < 0) {
         rsp->ret = -errno;
         return 0;
      }
      heap_va = hi.out.gpu_heap_va;
      first_chunk_va = hi.out.first_chunk_va;
   }

   ctx->heaps[slot].in_use = true;
   ctx->heaps[slot].id = slot + 1;
   ctx->heaps[slot].gpu_heap_va = heap_va;
   ctx->heaps[slot].first_chunk_va = first_chunk_va;

   rsp->ret = 0;
   rsp->heap_id = slot + 1;
   rsp->gpu_heap_va = heap_va;
   rsp->first_chunk_va = first_chunk_va;
   return 0;
}

static int
handle_heap_destroy(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_heap_destroy_req))
      return -EINVAL;
   const struct vkbase_ccmd_heap_destroy_req *req =
      (const struct vkbase_ccmd_heap_destroy_req *)hdr;

   if (req->heap_id == 0 || req->heap_id > VKBASE_MAX_HEAPS)
      return 0;
   struct vkbase_heap *h = &ctx->heaps[req->heap_id - 1];
   if (!h->in_use)
      return 0;

   struct kbase_ioctl_cs_tiler_heap_term term = {
      .gpu_heap_va = h->gpu_heap_va,
   };
   if (ioctl(ctx->mali_fd, KBASE_IOCTL_CS_TILER_HEAP_TERM, &term) < 0)
      return -errno;
   h->in_use = false;
   return 0;
}

static int
handle_csg_create(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_csg_create_req))
      return -EINVAL;
   const struct vkbase_ccmd_csg_create_req *req =
      (const struct vkbase_ccmd_csg_create_req *)hdr;
   struct vkbase_ccmd_csg_create_rsp *rsp =
      get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;

   uint32_t slot = VKBASE_MAX_CSGS;
   for (uint32_t i = 0; i < VKBASE_MAX_CSGS; i++) {
      if (!ctx->csgs[i].in_use) {
         slot = i;
         break;
      }
   }
   if (slot == VKBASE_MAX_CSGS) {
      rsp->ret = -ENOSPC;
      return 0;
   }

   uint32_t dvs_bo_id = 0;
   if (req->dvs_buf) {
      uint64_t va = req->dvs_buf & ~(VKBASE_PAGE_SIZE - 1);
      uint64_t pages = req->dvs_buf & (VKBASE_PAGE_SIZE - 1);
      uint64_t shaders = ctx->dev->shader_present;
      if (!va || !pages || !shaders) {
         rsp->ret = -ENOTSUP;
         return 0;
      }
      /* Match kbase_alloc_dvs_buf, including sparse core masks. */
      uint64_t required = (pages * (64 - __builtin_clzll(shaders)) + 1) * VKBASE_PAGE_SIZE;
      for (unsigned i = 0; i < VKBASE_MAX_OBJECTS; ++i) {
         struct vkbase_bo *bo = &ctx->bos[i];
         if (bo->kind == VKBASE_BO_GPU_ONLY && bo->gpu_va == va &&
             bo->size >= required &&
             !(bo->flags & (VKBASE_BO_FLAG_GPU_EXEC | VKBASE_BO_FLAG_GPU_RO |
                            VKBASE_BO_FLAG_CSF_EVENT))) {
            dvs_bo_id = bo->id;
            break;
         }
      }
      if (!dvs_bo_id) {
         rsp->ret = -EFAULT;
         return 0;
      }
   }
   uint8_t handle = 0;
   uint32_t uid = 0;
   int ret = vkbase_mali_csg_create(ctx->mali_fd, ctx->dev->uapi_major,
                                    ctx->dev->uapi_minor, req, &handle, &uid);
   if (ret < 0) {
      rsp->ret = ret;
      return 0;
   }

   ctx->csgs[slot].in_use = true;
   ctx->csgs[slot].id = slot + 1;
   ctx->csgs[slot].handle = handle;
   ctx->csgs[slot].uid = uid;
   ctx->csgs[slot].stream_count = req->cs_min;
   ctx->csgs[slot].dvs_bo_id = dvs_bo_id;

   rsp->ret = 0;
   rsp->csg_id = slot + 1;
   rsp->group_uid = uid;
   return 0;
}

static int
handle_csg_destroy(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_csg_destroy_req))
      return -EINVAL;
   const struct vkbase_ccmd_csg_destroy_req *req =
      (const struct vkbase_ccmd_csg_destroy_req *)hdr;

   struct vkbase_csg *g = find_csg(ctx, req->csg_id);
   if (!g)
      return 0;

   for (unsigned i = 0; i < VKBASE_MAX_QUEUES; ++i)
      if (ctx->queues[i].in_use && ctx->queues[i].csg_id == g->id)
         return -EBUSY;
   struct kbase_ioctl_cs_queue_group_term term = { .group_handle = g->handle };
   if (ioctl(ctx->mali_fd, KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &term) < 0)
      return -errno;
   g->in_use = false;
   return 0;
}

static int
handle_queue_create(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_queue_create_req))
      return -EINVAL;
   const struct vkbase_ccmd_queue_create_req *req =
      (const struct vkbase_ccmd_queue_create_req *)hdr;
   struct vkbase_ccmd_queue_create_rsp *rsp =
      get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;

   struct vkbase_csg *csg = find_csg(ctx, req->csg_id);
   if (!csg) {
      rsp->ret = -ENOENT;
      return 0;
   }

   uint32_t slot = VKBASE_MAX_QUEUES;
   for (uint32_t i = 0; i < VKBASE_MAX_QUEUES; i++) {
      if (!ctx->queues[i].in_use) {
         slot = i;
         break;
      }
   }
   if (slot == VKBASE_MAX_QUEUES) {
      rsp->ret = -ENOSPC;
      return 0;
   }

   struct vkbase_queue *q = &ctx->queues[slot];
   memset(q, 0, sizeof(*q));
   int ret = vkbase_mali_queue_create(ctx, csg, req->csi_index,
                                      req->ring_size, req->priority, q);
   if (ret < 0) {
      rsp->ret = ret;
      return 0;
   }

   q->in_use = true;
   q->id = slot + 1;
   ctx->active_queue_mask |= (1ull << slot);

   vkbase_ctx_worker_wake(ctx);

   rsp->ret = 0;
   rsp->queue_id = q->id;
   rsp->ring_gpu_va = q->ring_va;
   rsp->seqno_gpu_va = q->seqno_va;
   return 0;
}

static int
handle_queue_destroy(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_queue_destroy_req))
      return -EINVAL;
   const struct vkbase_ccmd_queue_destroy_req *req =
      (const struct vkbase_ccmd_queue_destroy_req *)hdr;

   struct vkbase_queue *q = find_queue(ctx, req->queue_id);
   if (!q)
      return 0;

   int ret = vkbase_mali_queue_destroy(ctx, q);
   if (ret)
      return ret;
   if (ctx->shmem_ptr) {
      struct vkbase_shmem *sh = (struct vkbase_shmem *)ctx->shmem_ptr;
      __atomic_store_n(&sh->queue_seqno[q->id - 1], 0, __ATOMIC_RELEASE);
   }
   q->in_use = false;
   if (q->id >= 1 && q->id <= VKBASE_MAX_QUEUES)
      ctx->active_queue_mask &= ~(1ull << (q->id - 1));
   return 0;
}

static int
handle_csf_submit(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr,
                  int *out_fence_fd)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_csf_submit_req))
      return -EINVAL;
   const struct vkbase_ccmd_csf_submit_req *req =
      (const struct vkbase_ccmd_csf_submit_req *)hdr;

   if (!req->nr_entries || req->nr_entries > VKBASE_MAX_QUEUES)
      return -EINVAL;

   size_t entries_bytes =
      (size_t)req->nr_entries * sizeof(struct vkbase_csf_submit_entry);
   if (hdr->len < sizeof(*req) + entries_bytes)
      return -EINVAL;

   const struct vkbase_csf_submit_entry *entries =
      (const struct vkbase_csf_submit_entry *)(req + 1);
   const uint8_t *payload = (const uint8_t *)(entries + req->nr_entries);
   size_t payload_size = hdr->len - sizeof(*req) - entries_bytes;

   struct vkbase_ccmd_csf_submit_rsp *ack = NULL;
   if (req->flags & VKBASE_SUBMIT_FLAG_ACK) {
      ack = get_rsp_ptr(ctx, hdr, sizeof(*ack));
      if (!ack)
         return -EINVAL;
   }
   bool fenced = req->flags & VKBASE_SUBMIT_FLAG_OUT_FENCE;
   /* A single KCPU wait cannot certify completion of independent streams. */
   if ((req->flags & ~(VKBASE_SUBMIT_FLAG_OUT_FENCE | VKBASE_SUBMIT_FLAG_ACK)) ||
       (fenced && (ack || req->nr_entries != 1 || !out_fence_fd || *out_fence_fd >= 0)))
      return -EINVAL;
   int ret = vkbase_mali_submit_batch(ctx, entries, req->nr_entries, payload, payload_size);
   if (ack) {
      ack->ret = ret;
      /* Only pre-publication capacity failures may be retried. */
      if (ret == -EAGAIN && !vkbase_ctx_stopped(ctx))
         return 0;
   }
   if (!ret) {
      vkbase_dvfs_notify_submit(ctx->dev, 1);
      vkbase_ctx_worker_wake(ctx);
   }
   if (!ret && fenced) {
      struct vkbase_queue *q = find_queue(ctx, entries[0].queue_id);
      if (!q || entries[0].target_seqno == 0)
         ret = -EINVAL;
      else
         ret = vkbase_mali_kcpu_signal_after_cqs(ctx, q, q->seqno_va,
                                                 entries[0].target_seqno - 1,
                                                 out_fence_fd);
   }

   if (ret < 0) {
      vkbase_log("vkbase: ctx=%u (%s) csf_submit failed: ret=%d nr_entries=%u",
                 ctx->ctx_id, ctx->name, ret, req->nr_entries);
   }

   /* Legacy async submit must never touch rsp_mem[0]. */
   return ret < 0 ? ret : 0;
}

static uint64_t
read_queue_seqno(struct vkbase_context *ctx, struct vkbase_queue *q)
{
   if (!q->seqno_map || (!q->seqno_io_coherent &&
       vkbase_mali_mem_sync(ctx->mali_fd, q->seqno_va, (uintptr_t)q->seqno_map,
                             64, BASE_SYNCSET_OP_CSYNC) < 0)) {
      vkbase_ctx_fail(ctx, "queue completion unavailable");
      return 0;
   }
   const uint64_t cur = __atomic_load_n((const uint64_t *)q->seqno_map,
                                        __ATOMIC_ACQUIRE);
   const uint32_t error = __atomic_load_n(
      (const uint32_t *)((const uint8_t *)q->seqno_map + 8), __ATOMIC_ACQUIRE);
   if (error || cur < q->completed_seqno || cur > q->last_target_seqno) {
      vkbase_ctx_fail(ctx, error ? "CSF sync object error" : "invalid queue completion");
      return 0;
   }
   q->completed_seqno = cur;
   return cur;
}

static bool
sync_shmem_queue_seqnos(struct vkbase_context *ctx)
{
   if (!ctx->shmem_ptr || !ctx->active_queue_mask)
      return false;
   struct vkbase_shmem *sh = (struct vkbase_shmem *)ctx->shmem_ptr;
   bool any_busy = false;
   uint64_t mask = ctx->active_queue_mask;
   while (mask) {
      uint32_t i = (uint32_t)__builtin_ctzll(mask);
      mask &= mask - 1ull;
      if (i >= VKBASE_MAX_QUEUES || i >= VKBASE_SHMEM_MAX_QUEUES)
         break;
      struct vkbase_queue *q = &ctx->queues[i];
      if (q->in_use && q->seqno_map) {
         uint64_t cur = read_queue_seqno(ctx, q);
         if (vkbase_ctx_stopped(ctx))
            return false;
         if (__atomic_load_n(&sh->queue_seqno[i], __ATOMIC_RELAXED) != cur)
            __atomic_store_n(&sh->queue_seqno[i], cur, __ATOMIC_RELEASE);
         if (cur < q->last_target_seqno)
            any_busy = true;
      }
   }
   return any_busy;
}

/* Drain Guest->Host lock-free fast CSF submit ring under ctx->lock.
 * Returns: >= 0 number of packets submitted (or 0 if empty),
 *          -EAGAIN if Mali ring is momentarily full (tail not advanced),
 *          < 0 on fatal protocol/submit error (context marked failed). */
static int
drain_fast_ring_locked(struct vkbase_context *ctx, bool wait_on_full)
{
   if (!ctx->shmem_ptr || vkbase_ctx_stopped(ctx))
      return 0;
   struct vkbase_shmem *sh = (struct vkbase_shmem *)ctx->shmem_ptr;
   int submitted = 0;
   uint64_t retry_deadline = 0;

   for (;;) {
      if (vkbase_ctx_stopped(ctx))
         return -EIO;
      uint32_t tail = __atomic_load_n(&sh->fast_tail, __ATOMIC_RELAXED);
      uint32_t head = __atomic_load_n(&sh->fast_head, __ATOMIC_ACQUIRE);
      if (tail == head)
         break;
      uint32_t avail = head - tail;
      if (avail > VKBASE_FAST_RING_SIZE || (avail & 7u) != 0) {
         vkbase_ctx_fail_errno(ctx, EPROTO, "fast_ring invalid head/tail");
         return -EPROTO;
      }
      uint32_t pos = tail & VKBASE_FAST_RING_MASK;
      if (VKBASE_FAST_RING_SIZE - pos < sizeof(struct vkbase_fast_submit_hdr)) {
         uint32_t skip = VKBASE_FAST_RING_SIZE - pos;
         if (skip > avail) {
            vkbase_ctx_fail_errno(ctx, EPROTO, "fast_ring truncated wrap");
            return -EPROTO;
         }
         tail += skip;
         __atomic_store_n(&sh->fast_tail, tail, __ATOMIC_RELEASE);
         continue;
      }
      /* Snapshot only contiguous published bytes, including the headers.
       * Validation and publication must use this same private copy. */
      _Alignas(8) uint8_t local_rec[VKBASE_FAST_RING_SIZE];
      uint32_t bytes = VKBASE_FAST_RING_SIZE - pos;
      if (bytes > avail)
         bytes = avail;
      if (bytes > sizeof(local_rec))
         bytes = sizeof(local_rec);
      memcpy(local_rec, sh->fast_ring + pos, bytes);
      struct vkbase_fast_submit_hdr fhdr;
      memcpy(&fhdr, local_rec, sizeof(fhdr));
      if (fhdr.total_len == 0) {
         uint32_t skip = VKBASE_FAST_RING_SIZE - pos;
         if (skip > avail) {
            vkbase_ctx_fail_errno(ctx, EPROTO, "fast_ring invalid wrap sentinel");
            return -EPROTO;
         }
         tail += skip;
         __atomic_store_n(&sh->fast_tail, tail, __ATOMIC_RELEASE);
         continue;
      }
      if (!fhdr.nr_entries || fhdr.nr_entries > VKBASE_MAX_QUEUES) {
         vkbase_ctx_fail_errno(ctx, EPROTO, "fast_ring invalid queue count");
         return -EPROTO;
      }
      const size_t prefix = sizeof(fhdr) +
         fhdr.nr_entries * sizeof(struct vkbase_csf_submit_entry);
      enum { max_packets = 16 };
      struct vkbase_submit_packet packets[max_packets];
      uint32_t ends[max_packets], off = 0;
      unsigned n = 0;
      while (n < max_packets && (n + 1) * fhdr.nr_entries <= VKBASE_MAX_QUEUES &&
             bytes - off >= sizeof(fhdr)) {
         struct vkbase_fast_submit_hdr h;
         memcpy(&h, local_rec + off, sizeof(h));
         if (h.nr_entries != fhdr.nr_entries || h.total_len <= prefix ||
             (h.total_len & 7u) || h.total_len > bytes - off)
            break;
         packets[n] = (struct vkbase_submit_packet) {
            .entries = (const void *)(local_rec + off + sizeof(h)),
            .payload = local_rec + off + prefix,
            .len = h.total_len - prefix,
         };
         off += h.total_len;
         ends[n++] = off;
      }
      if (!n) {
         vkbase_ctx_fail_errno(ctx, EPROTO, "fast_ring invalid record header");
         return -EPROTO;
      }

      int ret = vkbase_mali_submit_packets(ctx, packets, fhdr.nr_entries, &n);
      if (ret == -EAGAIN) {
         if (!wait_on_full)
            return submitted > 0 ? submitted : -EAGAIN;
         uint64_t now = monotonic_ns();
         if (!retry_deadline)
            retry_deadline = now + 16000000ull;
         if (now >= retry_deadline)
            return -EAGAIN;
         usleep(50);
         continue;
      }
      if (ret < 0) {
         vkbase_log("vkbase: ctx=%u (%s) fast_ring submit failed: ret=%d nr=%u",
                    ctx->ctx_id, ctx->name, ret, fhdr.nr_entries);
         vkbase_ctx_fail_errno(ctx, -ret, "fast_ring csf submit failed");
         return ret;
      }
      tail += ends[n - 1];
      __atomic_store_n(&sh->fast_tail, tail, __ATOMIC_RELEASE);
      submitted += n;
      vkbase_dvfs_notify_submit(ctx->dev, n);
   }
   return submitted;
}

static void
read_event_locked(struct vkbase_context *ctx, struct vkbase_shmem *sh,
                  uint64_t request)
{
   struct vkbase_bo *bo = find_bo(ctx, (uint32_t)request);
   bool valid = bo && bo->kind == VKBASE_BO_GPU_ONLY &&
                bo->flags == VKBASE_BO_FLAG_CSF_EVENT && bo->cpu_map &&
                bo->size >= sizeof(sh->event_words);
   if (valid) {
      const uint64_t *words = bo->cpu_map;
      for (unsigned i = 0; i < 2; i++)
         sh->event_words[i] = __atomic_load_n(&words[i], __ATOMIC_ACQUIRE);
   }
   sh->event_valid = valid;
   __atomic_store_n(&sh->event_reply, request, __ATOMIC_RELEASE);
}

static void *
vkbase_worker_main(void *opaque)
{
   struct vkbase_context *ctx = opaque;
   struct vkbase_shmem *sh = (struct vkbase_shmem *)ctx->shmem_ptr;
   if (!sh)
      return NULL;

   (void)prctl(PR_SET_NAME, "vkbase-worker", 0, 0, 0);
   (void)prctl(PR_SET_TIMERSLACK, 1ul, 0, 0, 0);
   /* Best-effort latency boost so CFS does not preempt sub-us ring pickup. */
   (void)setpriority(PRIO_PROCESS, 0, -4);

   uint64_t busy_spin_ns = 2000000ull;
   uint64_t idle_spin_ns = 1500000ull;
   const char *env_busy = getenv("VKBASE_WORKER_BUSY_SPIN_US");
   if (env_busy && *env_busy) {
      unsigned long v = strtoul(env_busy, NULL, 0);
      if (v <= 8000ul)
         busy_spin_ns = (uint64_t)v * 1000ull;
   }
   const char *env_idle = getenv("VKBASE_WORKER_SPIN_US");
   if (env_idle && *env_idle) {
      unsigned long v = strtoul(env_idle, NULL, 0);
      if (v <= 8000ul)
         idle_spin_ns = (uint64_t)v * 1000ull;
   }

   __atomic_store_n(&sh->host_awake, 1u, __ATOMIC_RELEASE);
   uint64_t last_active_ns = monotonic_ns();
   uint64_t busy_start_ns = 0;
   bool counted_busy = false;
   bool gpu_busy = true; /* probe once on start/wakeup */

   while (!__atomic_load_n(&ctx->worker_stop, __ATOMIC_ACQUIRE) &&
          !vkbase_ctx_stopped(ctx)) {
      bool did_work = false;

      bool ring_pending =
         __atomic_load_n(&sh->fast_head, __ATOMIC_ACQUIRE) !=
         __atomic_load_n(&sh->fast_tail, __ATOMIC_RELAXED);

      uint64_t request = __atomic_load_n(&sh->event_request, __ATOMIC_ACQUIRE);
      bool read_pending = request != __atomic_load_n(&sh->event_reply, __ATOMIC_RELAXED);
      bool need_work = ring_pending || read_pending ||
                       __atomic_load_n(&ctx->worker_kicked, __ATOMIC_ACQUIRE);
      if (need_work || gpu_busy) {
         int locked = need_work ? (pthread_mutex_lock(&ctx->lock), 0)
                                : pthread_mutex_trylock(&ctx->lock);
         if (locked == 0) {
            __atomic_store_n(&ctx->worker_kicked, false, __ATOMIC_RELEASE);
            if (!vkbase_ctx_stopped(ctx) && ctx->shmem_ptr) {
               if (read_pending) {
                  read_event_locked(ctx, sh, request);
                  did_work = true;
               }
               if (ring_pending) {
                  int r = drain_fast_ring_locked(ctx, false);
                  if (r > 0)
                     did_work = true;
               }
               gpu_busy = sync_shmem_queue_seqnos(ctx);
               uint64_t req2 = __atomic_load_n(&sh->event_request, __ATOMIC_ACQUIRE);
               if (req2 != __atomic_load_n(&sh->event_reply, __ATOMIC_RELAXED) &&
                   !vkbase_ctx_stopped(ctx)) {
                  read_event_locked(ctx, sh, req2);
                  did_work = true;
               }
            } else {
               gpu_busy = false;
            }
            pthread_mutex_unlock(&ctx->lock);
         }
      }

      if (gpu_busy != counted_busy) {
         vkbase_dvfs_transition(ctx->dev, gpu_busy);
         if (gpu_busy)
            vkbase_dvfs_wake_burst(ctx->dev);
         counted_busy = gpu_busy;
      }

      uint64_t now = monotonic_ns();
      if (did_work) {
         last_active_ns = now;
         busy_start_ns = now;
         continue;
      }

      if (gpu_busy) {
         last_active_ns = now;
         if (!busy_start_ns)
            busy_start_ns = now;
         /* Keep <1us mirror & fast_ring pickup latency on sub-2ms frames.
          * For heavy >2ms frames, sleep in brief 50us timedwait slices while
          * keeping host_awake==1 so Guest never panics into 300us VM-exits. */
         if (now - busy_start_ns < busy_spin_ns) {
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#else
            sched_yield();
#endif
         } else {
            pthread_mutex_lock(&ctx->worker_lock);
            bool recheck =
               __atomic_load_n(&sh->fast_head, __ATOMIC_ACQUIRE) !=
               __atomic_load_n(&sh->fast_tail, __ATOMIC_RELAXED) ||
               __atomic_load_n(&sh->event_request, __ATOMIC_ACQUIRE) !=
               __atomic_load_n(&sh->event_reply, __ATOMIC_RELAXED);
            if (!recheck && !__atomic_load_n(&ctx->worker_kicked, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&ctx->worker_stop, __ATOMIC_ACQUIRE) &&
                !vkbase_ctx_stopped(ctx)) {
               struct timespec ts;
               clock_gettime(CLOCK_MONOTONIC, &ts);
               ts.tv_nsec += 50000l; /* 50 us */
               if (ts.tv_nsec >= 1000000000l) {
                  ts.tv_sec += 1;
                  ts.tv_nsec -= 1000000000l;
               }
               pthread_cond_timedwait(&ctx->worker_cond, &ctx->worker_lock, &ts);
            }
            __atomic_store_n(&ctx->worker_kicked, false, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&ctx->worker_lock);
         }
         continue;
      }

      busy_start_ns = 0;
      uint64_t idle_ns = now - last_active_ns;
      if (idle_ns < idle_spin_ns) {
         /* Stay hot with host_awake==1 for 1.5ms after last activity so
          * back-to-back frames avoid wake NOPs without starving Guest vCPUs. */
#if defined(__aarch64__)
         __asm__ volatile("yield" ::: "memory");
#else
         sched_yield();
#endif
         continue;
      }

      /* Park cleanly at 0% CPU with Dekker barrier against Guest fast_head. */
      pthread_mutex_lock(&ctx->worker_lock);
      __atomic_store_n(&sh->host_awake, 0u, __ATOMIC_RELEASE);
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
      bool recheck_ring =
         __atomic_load_n(&sh->fast_head, __ATOMIC_ACQUIRE) !=
         __atomic_load_n(&sh->fast_tail, __ATOMIC_RELAXED) ||
         __atomic_load_n(&sh->event_request, __ATOMIC_ACQUIRE) !=
         __atomic_load_n(&sh->event_reply, __ATOMIC_RELAXED);
      if (!recheck_ring && !__atomic_load_n(&ctx->worker_kicked, __ATOMIC_ACQUIRE) &&
          !__atomic_load_n(&ctx->worker_stop, __ATOMIC_ACQUIRE) &&
          !vkbase_ctx_stopped(ctx)) {
         pthread_cond_wait(&ctx->worker_cond, &ctx->worker_lock);
      }
      __atomic_store_n(&ctx->worker_kicked, false, __ATOMIC_RELEASE);
      __atomic_store_n(&sh->host_awake, 1u, __ATOMIC_RELEASE);
      pthread_mutex_unlock(&ctx->worker_lock);
      gpu_busy = true;
      last_active_ns = monotonic_ns();
   }

   if (counted_busy)
      vkbase_dvfs_transition(ctx->dev, false);
   __atomic_store_n(&sh->host_awake, 0u, __ATOMIC_RELEASE);
   return NULL;
}

void
vkbase_ctx_worker_wake(struct vkbase_context *ctx)
{
   if (!ctx || !ctx->worker_lock_init || !ctx->shmem_ptr || vkbase_ctx_stopped(ctx))
      return;
   pthread_mutex_lock(&ctx->worker_lock);
   if (!ctx->worker_started && !ctx->worker_stop) {
      if (pthread_create(&ctx->worker_thread, NULL, vkbase_worker_main, ctx) == 0)
         ctx->worker_started = true;
   }
   __atomic_store_n(&ctx->worker_kicked, true, __ATOMIC_RELEASE);
   pthread_cond_signal(&ctx->worker_cond);
   pthread_mutex_unlock(&ctx->worker_lock);
}

void
vkbase_ctx_worker_stop(struct vkbase_context *ctx)
{
   if (!ctx || !ctx->worker_lock_init)
      return;
   pthread_t tid;
   bool join = false;
   pthread_mutex_lock(&ctx->worker_lock);
   __atomic_store_n(&ctx->worker_stop, true, __ATOMIC_RELEASE);
   __atomic_store_n(&ctx->worker_kicked, true, __ATOMIC_RELEASE);
   pthread_cond_broadcast(&ctx->worker_cond);
   if (ctx->worker_started) {
      tid = ctx->worker_thread;
      ctx->worker_started = false;
      join = true;
   }
   pthread_mutex_unlock(&ctx->worker_lock);
   if (join)
      pthread_join(tid, NULL);
}

static int
handle_queue_wait(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr,
                  int *out_fence_fd)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_queue_wait_req))
      return -EINVAL;
   const struct vkbase_ccmd_queue_wait_req *req =
      (const struct vkbase_ccmd_queue_wait_req *)hdr;

   struct vkbase_queue *q = find_queue(ctx, req->queue_id);

   /*
    * Non-blocking async fence mode (inspired by DroidVM's rule against
    * stalling the single-threaded VMM main loop):
    *   - Never writes shmem rsp_mem (sent via vdrm_execbuf with out_fence_fd).
    *   - If seqno already reached target, completes immediately (0 us).
    *   - Otherwise arms a per-queue KCPU CQS_WAIT + FENCE_SIGNAL sync_file
    *     fd and hands it to the VMM fd handler; Guest sleeps via sync_wait().
    */
   if (req->flags & VKBASE_QUEUE_WAIT_FLAG_ASYNC_FENCE) {
      if (!q || !out_fence_fd || *out_fence_fd >= 0 ||
          req->target_seqno == 0 || req->target_seqno > q->last_target_seqno)
         return -EINVAL;
      uint64_t cur = read_queue_seqno(ctx, q);
      if (vkbase_ctx_stopped(ctx))
         return -EIO;
      if (cur >= req->target_seqno)
         return 0;
      return vkbase_mali_kcpu_signal_after_cqs(ctx, q, q->seqno_va,
                                               req->target_seqno - 1, out_fence_fd);
   }

   /* Legacy synchronous mode (used by standalone host unit tests) */
   struct vkbase_ccmd_queue_wait_rsp *rsp =
      get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;

   if (!q) {
      rsp->ret = -ENOENT;
      return 0;
   }

   uint64_t cur = read_queue_seqno(ctx, q);
   if (vkbase_ctx_stopped(ctx))
      return -EIO;
   if (cur >= req->target_seqno) {
      rsp->ret = 0;
      rsp->current_seqno = cur;
      rsp->cs_extract = __atomic_load_n(q->cs_extract, __ATOMIC_ACQUIRE);
      return 0;
   }

   if (req->timeout_ns == 0) {
      rsp->ret = -ETIMEDOUT;
      rsp->current_seqno = cur;
      rsp->cs_extract = __atomic_load_n(q->cs_extract, __ATOMIC_ACQUIRE);
      return 0;
   }

   /* Keep both the queue slot and the response mapping pinned during
    * legacy waits. The guest normally uses asynchronous fences. */
   uint64_t deadline = monotonic_ns() +
      (req->timeout_ns < 20000000ull ? req->timeout_ns : 20000000ull);
   while (cur < req->target_seqno && monotonic_ns() < deadline) {
      usleep(50);
      cur = read_queue_seqno(ctx, q);
      if (vkbase_ctx_stopped(ctx))
         return -EIO;
   }
   rsp->ret = cur >= req->target_seqno ? 0 : -ETIMEDOUT;
   rsp->current_seqno = cur;
   rsp->cs_extract = __atomic_load_n(q->cs_extract, __ATOMIC_ACQUIRE);
   return 0;
}

static int
handle_queue_wait_multi(struct vkbase_context *ctx,
                        const struct vdrm_ccmd_req *hdr,
                        int *out_fence_fd)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_queue_wait_multi_req))
      return -EINVAL;
   const struct vkbase_ccmd_queue_wait_multi_req *req =
      (const struct vkbase_ccmd_queue_wait_multi_req *)hdr;

   if (!(req->flags & VKBASE_QUEUE_WAIT_FLAG_ASYNC_FENCE) ||
       !out_fence_fd || *out_fence_fd >= 0 ||
       !req->count || req->count > VKBASE_QUEUE_WAIT_MULTI_MAX)
      return -EINVAL;

   uint64_t vas[VKBASE_QUEUE_WAIT_MULTI_MAX];
   uint64_t vals[VKBASE_QUEUE_WAIT_MULTI_MAX];
   uint32_t nr_pending = 0;
   struct vkbase_queue *kcpu_q = NULL;

   for (uint32_t i = 0; i < req->count; i++) {
      struct vkbase_queue *q = find_queue(ctx, req->queue_ids[i]);
      if (!q || req->target_seqnos[i] == 0 ||
          req->target_seqnos[i] > q->last_target_seqno)
         return -EINVAL;
      uint64_t cur = read_queue_seqno(ctx, q);
      if (vkbase_ctx_stopped(ctx))
         return -EIO;
      if (cur >= req->target_seqnos[i])
         continue;
      if (!kcpu_q)
         kcpu_q = q;
      vas[nr_pending] = q->seqno_va;
      vals[nr_pending] = req->target_seqnos[i] - 1;
      nr_pending++;
   }

   if (nr_pending == 0)
      return 0;
   return vkbase_mali_kcpu_signal_after_cqs_multi(ctx, kcpu_q, vas, vals,
                                                  nr_pending, out_fence_fd);
}

static int
handle_queue_status(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_queue_status_req))
      return -EINVAL;
   const struct vkbase_ccmd_queue_status_req *req =
      (const struct vkbase_ccmd_queue_status_req *)hdr;
   struct vkbase_ccmd_queue_status_rsp *rsp =
      get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;

   struct vkbase_queue *q = find_queue(ctx, req->queue_id);
   if (!q) {
      rsp->ret = -ENOENT;
      return 0;
   }

   rsp->ret = 0;
   rsp->current_seqno = read_queue_seqno(ctx, q);
   rsp->cs_insert = q->host_insert;
   rsp->cs_extract = __atomic_load_n(q->cs_extract, __ATOMIC_ACQUIRE);
   rsp->cs_active = __atomic_load_n(q->cs_active, __ATOMIC_ACQUIRE);
   rsp->latest_flush = 0;
   return 0;
}

static int
handle_scanout_bind(struct vkbase_context *ctx, const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_scanout_bind_req))
      return -EINVAL;
   const struct vkbase_ccmd_scanout_bind_req *req =
      (const struct vkbase_ccmd_scanout_bind_req *)hdr;
   struct vkbase_ccmd_scanout_bind_rsp *rsp =
      get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;

   struct vkbase_bo *bo = find_bo(ctx, req->bo_id);
   if (!bo || bo->kind != VKBASE_BO_DMA_HEAP || bo->dmabuf_fd < 0) {
      rsp->ret = -ENOENT;
      return 0;
   }
   if (!req->res_id || !req->width || !req->height || !req->stride ||
       req->stride > UINT64_MAX / req->height ||
       (req->modifier == 0 && (uint64_t)req->stride * req->height > bo->size)) {
      rsp->ret = -EINVAL;
      return 0;
   }

   struct vkbase_scanout_entry *entry = NULL;
   for (uint32_t i = 0; i < VKBASE_MAX_SCANOUTS; i++) {
      if (ctx->scanouts[i].in_use && ctx->scanouts[i].res_id == req->res_id) {
         entry = &ctx->scanouts[i];
         break;
      }
      if (!ctx->scanouts[i].in_use && !entry)
         entry = &ctx->scanouts[i];
   }
   if (!entry) {
      rsp->ret = -ENOSPC;
      return 0;
   }

   entry->in_use = true;
   entry->res_id = req->res_id;
   entry->bo_id = bo->id;
   entry->info.dmabuf_fd = bo->dmabuf_fd;
   entry->info.width = req->width;
   entry->info.height = req->height;
   entry->info.stride = req->stride;
   entry->info.fourcc = req->fourcc;
   entry->info.modifier = req->modifier;

   vkbase_dvfs_notify_present(ctx->dev);
   rsp->ret = 0;
   return 0;
}

static int
handle_event_signal(struct vkbase_context *ctx,
                    const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_event_signal_req))
      return -EINVAL;
   if (ioctl(ctx->mali_fd, KBASE_IOCTL_CS_EVENT_SIGNAL, NULL) < 0)
      return -errno;
   return 0;
}

static int
handle_res_get_gpu_va(struct vkbase_context *ctx,
                      const struct vdrm_ccmd_req *hdr)
{
   if (hdr->len < sizeof(struct vkbase_ccmd_res_get_gpu_va_req))
      return -EINVAL;
   const struct vkbase_ccmd_res_get_gpu_va_req *req =
      (const struct vkbase_ccmd_res_get_gpu_va_req *)hdr;
   struct vkbase_ccmd_res_get_gpu_va_rsp *rsp =
      get_rsp_ptr(ctx, hdr, sizeof(*rsp));
   if (!rsp)
      return -EINVAL;

   uint32_t limit = ctx->arena_res_high_water;
   if (limit > VKBASE_MAX_OBJECTS)
      limit = VKBASE_MAX_OBJECTS;
   for (uint32_t i = 0; i < limit; i++) {
      if (ctx->arena_res[i].in_use && ctx->arena_res[i].res_id == req->res_id) {
         rsp->ret = 0;
         rsp->arena_offset = ctx->arena_res[i].arena_offset;
         rsp->gpu_va = ctx->arena_gpu_va + ctx->arena_res[i].arena_offset;
         rsp->size = ctx->arena_res[i].size;
         return 0;
      }
   }

   for (uint32_t i = 0; i < VKBASE_MAX_DMABUF_RES; i++) {
      if (ctx->dmabuf_res[i].in_use && ctx->dmabuf_res[i].res_id == req->res_id) {
         rsp->ret = 0;
         rsp->arena_offset = UINT64_MAX;
         rsp->gpu_va = ctx->dmabuf_res[i].gpu_va;
         rsp->size = ctx->dmabuf_res[i].size;
         return 0;
      }
   }

   rsp->ret = -ENOENT;
   return 0;
}

int
vkbase_ctx_get_sync_fence(struct vkbase_context *ctx, int *out_fence_fd)
{
   if (!out_fence_fd)
      return -EINVAL;
   *out_fence_fd = -1;
   if (!ctx)
      return 0;

   pthread_mutex_lock(&ctx->lock);
   if (vkbase_ctx_stopped(ctx)) {
      pthread_mutex_unlock(&ctx->lock);
      return -EIO;
   }
   if (drain_fast_ring_locked(ctx, true) < 0) {
      pthread_mutex_unlock(&ctx->lock);
      return -EIO;
   }
   struct vkbase_queue *first_q = NULL;
   uint64_t vas[VKBASE_MAX_QUEUES];
   uint64_t vals[VKBASE_MAX_QUEUES];
   uint32_t nr_pending = 0;
   uint64_t mask = ctx->active_queue_mask;
   while (mask) {
      uint32_t i = (uint32_t)__builtin_ctzll(mask);
      mask &= mask - 1ull;
      if (i >= VKBASE_MAX_QUEUES)
         break;
      struct vkbase_queue *q = &ctx->queues[i];
      if (!q->in_use || !q->last_target_seqno || !q->seqno_map)
         continue;
      uint64_t cur = read_queue_seqno(ctx, q);
      if (vkbase_ctx_stopped(ctx)) {
         pthread_mutex_unlock(&ctx->lock);
         return -EIO;
      }
      if (cur < q->last_target_seqno) {
         if (!first_q)
            first_q = q;
         vas[nr_pending] = q->seqno_va;
         vals[nr_pending] = q->last_target_seqno - 1;
         nr_pending++;
      }
   }
   int ret = 0;
   if (nr_pending == 1) {
      ret = vkbase_mali_kcpu_signal_after_cqs(ctx, first_q, vas[0], vals[0],
                                              out_fence_fd);
   } else if (nr_pending > 1) {
      ret = vkbase_mali_kcpu_signal_after_cqs_multi(ctx, first_q, vas, vals,
                                                    nr_pending, out_fence_fd);
   }
   pthread_mutex_unlock(&ctx->lock);
   return ret;
}

void
vkbase_ctx_refresh_shmem(struct vkbase_context *ctx)
{
   if (!ctx)
      return;
   pthread_mutex_lock(&ctx->lock);
   if (ctx->shmem_ptr) {
      drain_fast_ring_locked(ctx, false);
      sync_shmem_queue_seqnos(ctx);
   }
   pthread_mutex_unlock(&ctx->lock);
}

static int
drain_locked(struct vkbase_context *ctx, uint64_t deadline)
{
   if (drain_fast_ring_locked(ctx, true) < 0)
      return -EIO;
   for (uint32_t i = 0; i < VKBASE_MAX_QUEUES; i++) {
      struct vkbase_queue *q = &ctx->queues[i];
      if (!q->in_use || !q->last_target_seqno)
         continue;
      for (;;) {
         if (vkbase_ctx_stopped(ctx))
            return -EIO;
         uint64_t cur = read_queue_seqno(ctx, q);
         if (vkbase_ctx_stopped(ctx))
            return -EIO;
         if (cur >= q->last_target_seqno)
            break;
         if (monotonic_ns() >= deadline)
            return -ETIMEDOUT;
         usleep(50);
      }
   }
   sync_shmem_queue_seqnos(ctx);
   return vkbase_ctx_stopped(ctx) ? -EIO : 0;
}

int
vkbase_ctx_drain_until(struct vkbase_context *ctx, uint64_t deadline)
{
   if (!ctx)
      return -EINVAL;
   pthread_mutex_lock(&ctx->lock);
   int ret = drain_locked(ctx, deadline);
   pthread_mutex_unlock(&ctx->lock);
   return ret;
}

int
vkbase_ctx_sync_arena_to_cpu(struct vkbase_context *ctx,
                             uint64_t arena_offset,
                             uint64_t size)
{
   if (!ctx || arena_offset > ctx->dev->arena.size ||
       size > ctx->dev->arena.size - arena_offset ||
       (size && !ctx->arena_gpu_va))
      return -EINVAL;

   pthread_mutex_lock(&ctx->lock);
   int ret = drain_locked(ctx, monotonic_ns() + 16000000ull);
   if (!ret && size)
      vkbase_arena_invalidate_cpu(ctx->dev, arena_offset, size);
   pthread_mutex_unlock(&ctx->lock);
   return ret;
}

int
vkbase_ctx_submit_ccmd(struct vkbase_context *ctx,
                       const void *cmd_buf,
                       size_t cmd_len,
                       int *out_fence_fd)
{
   if (!ctx || !cmd_buf || cmd_len < sizeof(struct vdrm_ccmd_req))
      return -EINVAL;
   if (out_fence_fd)
      *out_fence_fd = -1;

   pthread_mutex_lock(&ctx->lock);

   /* Strictly drain any Guest fast-ring CSF submits before executing control
    * ccmds so FIFO ordering is preserved across both channels. */
   int fast_rc = drain_fast_ring_locked(ctx, true);
   if (fast_rc < 0) {
      pthread_mutex_unlock(&ctx->lock);
      return fast_rc;
   }

   size_t pos = 0;
   int ret = 0;
   uint32_t last_cmd = 0;
   while (pos < cmd_len) {
      if (vkbase_ctx_stopped(ctx)) {
         ret = -EIO;
         break;
      }
      if (cmd_len - pos < sizeof(struct vdrm_ccmd_req)) {
         ret = -EINVAL;
         break;
      }
      const struct vdrm_ccmd_req *hdr =
         (const struct vdrm_ccmd_req *)((const uint8_t *)cmd_buf + pos);
      last_cmd = hdr->cmd;
      if (hdr->len < sizeof(*hdr) || hdr->len > cmd_len - pos ||
          (hdr->len & 7u) != 0) {
         ret = -EINVAL;
         break;
      }

      switch (hdr->cmd) {
      case VKBASE_CCMD_NOP:
         if (ctx->active_queue_mask)
            vkbase_ctx_worker_wake(ctx);
         ret = 0;
         break;
      case VKBASE_CCMD_GET_PROPS:
         ret = handle_get_props(ctx, hdr);
         break;
      case VKBASE_CCMD_GET_TIMEINFO:
         ret = handle_get_timeinfo(ctx, hdr);
         break;
      case VKBASE_CCMD_ARENA_ALLOC:
         ret = handle_arena_alloc(ctx, hdr);
         break;
      case VKBASE_CCMD_ARENA_FREE:
         ret = handle_arena_free(ctx, hdr);
         break;
      case VKBASE_CCMD_BO_ALLOC:
         ret = handle_bo_alloc(ctx, hdr);
         break;
      case VKBASE_CCMD_BO_FREE:
         ret = handle_bo_free(ctx, hdr);
         break;
      case VKBASE_CCMD_BO_SYNC:
         ret = handle_bo_sync(ctx, hdr);
         break;
      case VKBASE_CCMD_HEAP_CREATE:
         ret = handle_heap_create(ctx, hdr);
         break;
      case VKBASE_CCMD_HEAP_DESTROY:
         ret = handle_heap_destroy(ctx, hdr);
         break;
      case VKBASE_CCMD_CSG_CREATE:
         ret = handle_csg_create(ctx, hdr);
         break;
      case VKBASE_CCMD_CSG_DESTROY:
         ret = handle_csg_destroy(ctx, hdr);
         break;
      case VKBASE_CCMD_QUEUE_CREATE:
         ret = handle_queue_create(ctx, hdr);
         break;
      case VKBASE_CCMD_QUEUE_DESTROY:
         ret = handle_queue_destroy(ctx, hdr);
         break;
      case VKBASE_CCMD_CSF_SUBMIT:
         ret = handle_csf_submit(ctx, hdr, out_fence_fd);
         break;
      case VKBASE_CCMD_QUEUE_WAIT:
         ret = handle_queue_wait(ctx, hdr, out_fence_fd);
         break;
      case VKBASE_CCMD_QUEUE_WAIT_MULTI:
         ret = handle_queue_wait_multi(ctx, hdr, out_fence_fd);
         break;
      case VKBASE_CCMD_QUEUE_STATUS:
         ret = handle_queue_status(ctx, hdr);
         break;
      case VKBASE_CCMD_SCANOUT_BIND:
         ret = handle_scanout_bind(ctx, hdr);
         break;
      case VKBASE_CCMD_RES_GET_GPU_VA:
         ret = handle_res_get_gpu_va(ctx, hdr);
         break;
      case VKBASE_CCMD_EVENT_IO:
         ret = handle_event_io(ctx, hdr);
         break;
      case VKBASE_CCMD_BO_WRITE:
         ret = handle_bo_write(ctx, hdr);
         break;
      case VKBASE_CCMD_BO_ALIAS_CREATE:
         ret = handle_bo_alias_create(ctx, hdr);
         break;
      case VKBASE_CCMD_EVENT_SIGNAL:
         ret = handle_event_signal(ctx, hdr);
         break;
      default:
         ret = -EINVAL;
         break;
      }

      if (ret < 0)
         break;
      if (vkbase_ctx_stopped(ctx)) {
         ret = -EIO;
         break;
      }

      if (ctx->shmem_ptr) {
         struct vkbase_shmem *sh = (struct vkbase_shmem *)ctx->shmem_ptr;
         sync_shmem_queue_seqnos(ctx);
         if (vkbase_ctx_stopped(ctx)) {
            ret = -EIO;
            break;
         }
         __atomic_store_n(&sh->base.seqno, hdr->seqno, __ATOMIC_RELEASE);
      }

      pos += hdr->len;
   }

   /* Async commands have no response slot: a dropped command must
    * invalidate THIS context, while keeping other contexts and new ones alive. */
   if (ret < 0) {
      vkbase_log("vkbase: ctx=%u (%s) ccmd=%u batch failed ret=%d",
                 ctx->ctx_id, ctx->name, last_cmd, ret);
      vkbase_ctx_fail(ctx, "ccmd batch failed");
   }
   pthread_mutex_unlock(&ctx->lock);
   return ret;
}
