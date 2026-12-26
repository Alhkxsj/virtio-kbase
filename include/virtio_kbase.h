/*
 * virtio-kbase: Host VMM library C ABI
 *
 * Pure C, zero OpenGL/EGL/virglrenderer/libdrm dependencies.
 * Designed to plug directly into qemu-gzvm (virtio-gpu-kbase.c) or
 * standalone Host unit tests.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef VIRTIO_KBASE_H_
#define VIRTIO_KBASE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kbase_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

struct vkbase_device;
struct vkbase_context;

struct vkbase_config {
   const char *mali_dev_path;     /* default: "/dev/mali0" */
   const char *dma_heap_path;     /* default: "/dev/dma_heap/system" */
   uint64_t arena_size;           /* default: 256 MiB (must be page-aligned) */
   uint64_t vram_size;            /* 0 = auto/unlimited; >0 = Heap 0 VRAM cap */
   bool try_io_coherent;          /* required for USER_BUFFER GPU mappings */
};

struct vkbase_arena_info {
   int memfd;
   void *host_ptr;
   uint64_t size;
};

struct vkbase_scanout_info {
   int dmabuf_fd; /* borrowed fd owned by context; dup() if keeping */
   uint32_t width;
   uint32_t height;
   uint32_t stride;
   uint32_t fourcc;
   uint64_t modifier;
};

/* Device lifecycle (one per VM) */
struct vkbase_device *vkbase_device_create(const struct vkbase_config *cfg);
void vkbase_device_destroy(struct vkbase_device *dev);

/* Query the single fixed memfd Host-Visible Arena to map into 1 gzvm slot */
void vkbase_device_get_arena(const struct vkbase_device *dev,
                             struct vkbase_arena_info *out);

/* Fill vkbase_capset for VirtIO-GPU GET_CAPSET(DRM) */
void vkbase_device_get_capset(const struct vkbase_device *dev,
                              struct vkbase_capset *out);

/* Per-Guest-process context lifecycle (each owns a /dev/mali0 fd) */
struct vkbase_context *vkbase_ctx_create(struct vkbase_device *dev,
                                         uint32_t ctx_id,
                                         const char *name);
void vkbase_ctx_destroy(struct vkbase_context *ctx);

/* Attach/update context shmem buffer (vdrm_shmem + response ring) */
int vkbase_ctx_set_shmem(struct vkbase_context *ctx,
                         void *shmem_ptr,
                         size_t shmem_size);

/* Unlink before the VMM may reuse a shmem mapping. */
void vkbase_ctx_clear_shmem(struct vkbase_context *ctx, void *ptr);
void vkbase_ctx_fail(struct vkbase_context *ctx, const char *reason);
bool vkbase_ctx_failed(const struct vkbase_context *ctx);
bool vkbase_device_failed(const struct vkbase_device *dev);

/* Context Arena GPU VA inside this context's /dev/mali0 address space */
uint64_t vkbase_ctx_arena_gpu_va(const struct vkbase_context *ctx);

/* Dispatch packed vdrm_ccmd_req stream from Guest SUBMIT_3D.
 * If out_fence_fd != NULL, *out_fence_fd is set to >= 0 if a KCPU sync_file
 * fence was created (caller owns and must close() it), or -1 otherwise. */
int vkbase_ctx_submit_ccmd(struct vkbase_context *ctx,
                           const void *cmd_buf,
                           size_t cmd_len,
                           int *out_fence_fd);

/* Record/clear hostmem Arena offset for a virtio-gpu blob resource_id */
int vkbase_ctx_bind_arena_res(struct vkbase_context *ctx,
                              uint32_t res_id,
                              uint64_t arena_offset,
                              uint64_t size);
void vkbase_ctx_unbind_arena_res(struct vkbase_context *ctx,
                                 uint32_t res_id);

/* Export a dup()'d dma-buf fd from a VKBASE_BO_DMA_HEAP BO owned by ctx */
int vkbase_ctx_export_bo_dmabuf(struct vkbase_context *ctx, uint32_t bo_id);

/* Bind/unbind a Host dma_heap dma-buf fd to a virtio-gpu resource_id in ctx
 * (reuses owner_bo_id's GPU VA when nonzero, or UMM-imports into ctx->mali_fd). */
int vkbase_ctx_bind_dmabuf_res(struct vkbase_context *ctx,
                               uint32_t res_id,
                               int dmabuf_fd,
                               uint64_t size,
                               uint32_t owner_bo_id);
void vkbase_ctx_unbind_dmabuf_res(struct vkbase_context *ctx,
                                  uint32_t res_id);

/* Arm a non-blocking KCPU sync_file fd for the latest in-flight queue on ctx.
 * Sets *out_fence_fd = -1 and returns 0 immediately if ctx has no pending GPU work. */
int vkbase_ctx_get_sync_fence(struct vkbase_context *ctx, int *out_fence_fd);

/* Look up scanout dma-buf bound to a VirtIO-GPU resource_id */
int vkbase_ctx_get_scanout(struct vkbase_context *ctx,
                           uint32_t res_id,
                           struct vkbase_scanout_info *out);

/* Absolute CLOCK_MONOTONIC nanoseconds, shared by every context in one frame. */
int vkbase_ctx_drain_until(struct vkbase_context *ctx, uint64_t deadline);

/* Wait for in-flight GPU work on ctx and invalidate Host CPU cache for an
 * Arena subrange so CPU/EGL scanout reads fresh GPU-rendered pixels. */
int vkbase_ctx_sync_arena_to_cpu(struct vkbase_context *ctx,
                                 uint64_t arena_offset,
                                 uint64_t size);

/* Refresh shmem->queue_seqno[] for Guest fast-path polling
 * (called when an async KCPU sync_file fence fires on the VMM main loop). */
void vkbase_ctx_refresh_shmem(struct vkbase_context *ctx);

/* Clean+invalidate Host CPU D-cache for an Arena subrange (ARM64 dc civac). */
void vkbase_arena_invalidate_cpu(const struct vkbase_device *dev,
                                 uint64_t arena_offset,
                                 uint64_t size);

#ifdef __cplusplus
}
#endif

#endif /* VIRTIO_KBASE_H_ */
