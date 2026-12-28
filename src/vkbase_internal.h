/*
 * virtio-kbase: Internal Host structures and helpers
 * SPDX-License-Identifier: MIT
 */

#ifndef VKBASE_INTERNAL_H_
#define VKBASE_INTERNAL_H_

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __ANDROID__
#include <android/log.h>
#define vkbase_log(fmt, ...) \
   __android_log_print(ANDROID_LOG_WARN, "virtio-kbase", fmt, ##__VA_ARGS__)
#else
#define vkbase_log(fmt, ...) fprintf(stderr, fmt "\n", ##__VA_ARGS__)
#endif

#include "kbase_proto.h"
#include "mali_kbase_ioctl.h"
#include "virtio_kbase.h"

#define VKBASE_PAGE_SIZE       4096ull
#define VKBASE_DEFAULT_ARENA   (256ull * 1024ull * 1024ull)
#define VKBASE_MAX_OBJECTS     8192u
#define VKBASE_MAX_HEAPS       64u
#define VKBASE_MAX_CSGS        32u
#define VKBASE_MAX_QUEUES      64u
#define VKBASE_MAX_SCANOUTS    64u
#define VKBASE_MAX_DMABUF_RES  512u

#define VKBASE_ARENA_NODE_POOL 8192u

struct vkbase_arena_node {
   uint64_t offset;
   uint64_t size;
   struct vkbase_arena_node *next;
   bool from_pool;
};

struct vkbase_arena {
   int memfd;
   void *host_ptr;
   uint64_t size;
   pthread_mutex_t lock;
   struct vkbase_arena_node *free_list;
   struct vkbase_arena_node *node_pool;
   struct vkbase_arena_node *pool_free;
};

struct vkbase_csf_info {
   uint32_t version;
   uint32_t features;
   uint32_t group_count;
   uint32_t streams_per_group;
   uint32_t stream_features;
   uint32_t instr_features;
};

/* Sum the union of intervals with outstanding CSF work. Multiple contexts
 * on this device can be executing concurrently. */
struct vkbase_gpu_usage {
   uint64_t start_ns;
   uint64_t active_since_ns;
   uint64_t busy_ns;
   unsigned active;
};

static inline void
vkbase_usage_transition(struct vkbase_gpu_usage *usage, bool busy, uint64_t now)
{
   if (busy) {
      if (!usage->start_ns)
         usage->start_ns = now;
      if (!usage->active++)
         usage->active_since_ns = now;
   } else if (usage->active && !--usage->active) {
      usage->busy_ns += now - usage->active_since_ns;
   }
}

static inline uint64_t
vkbase_usage_busy_ns(const struct vkbase_gpu_usage *usage, uint64_t now)
{
   return usage->busy_ns + (usage->active ? now - usage->active_since_ns : 0);
}

struct vkbase_device {
   char mali_dev_path[128];
   char dma_heap_path[128];
   bool try_io_coherent;
   /* Protect the list and mapping lifetime only. No driver calls under it. */
   pthread_mutex_t status_lock;
   struct vkbase_context *mapped;
   bool submission_stopped; /* atomic; shared by all contexts on this device */

   struct vkbase_arena arena;
   uint64_t vram_size;       /* 0 = auto/unlimited; >0 = Host GPU-only VRAM cap */
   uint64_t vram_used_bytes; /* atomic bytes currently allocated in GPU-only BOs */

   /* Cached device-wide properties probed at device_create */
   uint16_t uapi_major;
   uint16_t uapi_minor;
   uint32_t gpu_id;
   uint32_t caps;
   uint32_t gpu_mem_group;
   uint64_t shader_present;
   bool has_ace_lite;
   struct vkbase_csf_info csf;

   uint8_t *gpuprops_blob;
   size_t gpuprops_size;

   /* Optional MTK panvk-kbase-powerd DVFS client (non-blocking SOCK_SEQPACKET) */
   pthread_mutex_t dvfs_lock;
   int dvfs_sock;
   uint64_t dvfs_submits;         /* atomic cumulative submits */
   uint64_t dvfs_presents;        /* atomic cumulative scanout presents */
   uint64_t dvfs_last_submit_ns;  /* atomic monotonic timestamp of last submit */
   uint64_t dvfs_frame_us_ema;    /* atomic smoothed inter-submit/frame interval */
   uint64_t dvfs_last_send_ns;
   uint64_t dvfs_retry_ns;
   uint64_t dvfs_next_launch_ns;
   pthread_mutex_t usage_lock;
   struct vkbase_gpu_usage usage;
};

enum vkbase_bo_kind {
   VKBASE_BO_NONE = 0,
   VKBASE_BO_ARENA,       /* Slice of device->arena (Host-Visible) */
   VKBASE_BO_GPU_ONLY,    /* KBASE_IOCTL_MEM_ALLOC_EX */
   VKBASE_BO_DMA_HEAP,    /* Host-only dma_heap imported via UMM */
   VKBASE_BO_ALIAS,       /* KBASE_IOCTL_MEM_ALIAS + owned backing BO */
};

struct vkbase_bo {
   uint32_t id;
   enum vkbase_bo_kind kind;
   uint32_t flags;
   uint64_t size;
   uint64_t gpu_va;
   uint64_t arena_offset; /* valid if kind == VKBASE_BO_ARENA */
   void *cpu_map;         /* valid if SAME_VA / ring / seqno / alias mmap */
   int dmabuf_fd;         /* valid if kind == VKBASE_BO_DMA_HEAP */
   bool need_mem_free;
   bool counts_vram;      /* true if charged against dev->vram_used_bytes */
   /* Backing BO fields for VKBASE_BO_ALIAS */
   uint64_t backing_gpu_va;
   void *backing_cpu_map;
   uint64_t backing_size;
   bool backing_need_mem_free;
};

struct vkbase_heap {
   uint32_t id;
   bool in_use;
   uint64_t gpu_heap_va;
   uint64_t first_chunk_va;
};

struct vkbase_csg {
   uint32_t id;
   bool in_use;
   uint8_t handle;
   uint32_t uid;
   uint32_t stream_count;
   uint32_t dvs_bo_id;
};

struct vkbase_queue {
   uint32_t id;
   bool in_use;
   uint32_t csg_id;
   uint8_t group_handle;
   uint32_t csi_index;
   uint32_t ring_size;

   /* Ring buffer & seqno event BOs (Host-side SAME_VA) */
   uint64_t ring_va;
   void *ring_map;
   uint64_t seqno_va;
   void *seqno_map;
   bool ring_io_coherent;
   bool seqno_io_coherent;

   void *user_io;
   volatile uint64_t *cs_insert;
   volatile uint64_t *cs_extract;
   volatile uint32_t *cs_active;

   uint64_t host_insert;
   uint64_t last_target_seqno;
   uint64_t completed_seqno;
   bool registered;

   /* Per-queue KCPU queue to avoid cross-subqueue head-of-line blocking */
   bool kcpu_valid;
   base_kcpu_queue_id kcpu_id;
};

struct vkbase_scanout_entry {
   bool in_use;
   uint32_t res_id;
   uint32_t bo_id;
   struct vkbase_scanout_info info;
};

struct vkbase_arena_res {
   bool in_use;
   uint32_t res_id;
   uint64_t arena_offset;
   uint64_t size;
};

struct vkbase_dmabuf_res {
   bool in_use;
   bool borrowed; /* true if gpu_va belongs to ctx's own VKBASE_BO_DMA_HEAP */
   uint32_t res_id;
   uint64_t gpu_va;
   void *gpu_map;
   uint64_t size;
};

struct vkbase_context {
   struct vkbase_device *dev;
   uint32_t ctx_id;
   char name[64];
   pthread_mutex_t lock;
   bool failed; /* atomic; per-context isolation */

   int mali_fd;
   int event_stop_fd;
   pthread_t event_thread;
   void *tracking_map;

   /* Device Arena imported into this context's /dev/mali0 VA space */
   uint64_t arena_gpu_va;
   void *arena_gpu_map;
   uint64_t arena_kbase_flags;
   bool arena_io_coherent;

   bool cqs_wait_op_unsupported;

   /* Guest/Host shmem buffer */
   struct vkbase_context *next_mapped;
   uint8_t *shmem_ptr;
   size_t shmem_size;
   size_t rsp_mem_offset;

   /* Fast-ring consumer & real-time seqno mirror worker thread */
   pthread_t worker_thread;
   pthread_mutex_t worker_lock;
   pthread_cond_t worker_cond;
   bool worker_lock_init;
   bool worker_started;
   bool worker_stop;
   bool worker_kicked;

   /* Per-context object tables */
   struct vkbase_bo bos[VKBASE_MAX_OBJECTS];
   uint32_t next_bo_id;

   struct vkbase_heap heaps[VKBASE_MAX_HEAPS];
   struct vkbase_csg csgs[VKBASE_MAX_CSGS];
   struct vkbase_queue queues[VKBASE_MAX_QUEUES];
   uint64_t active_queue_mask;
   struct vkbase_scanout_entry scanouts[VKBASE_MAX_SCANOUTS];
   struct vkbase_arena_res arena_res[VKBASE_MAX_OBJECTS];
   uint32_t arena_res_high_water;
   uint32_t arena_res_mru[4];
   struct vkbase_dmabuf_res dmabuf_res[VKBASE_MAX_DMABUF_RES];
};

/* Arena allocator (vkbase_arena.c) */
int vkbase_arena_init(struct vkbase_arena *arena, uint64_t size);
void vkbase_arena_destroy(struct vkbase_arena *arena);
int vkbase_arena_alloc(struct vkbase_arena *arena, uint64_t size,
                       uint64_t align, uint64_t *out_offset);
void vkbase_arena_free(struct vkbase_arena *arena, uint64_t offset,
                       uint64_t size);

/* Mali kbase ioctl helpers (vkbase_mali.c) */
int vkbase_mali_init_zones(int fd);
int vkbase_mali_open_and_handshake(const char *path,
                                   uint16_t *out_major,
                                   uint16_t *out_minor,
                                   void **out_tracking_map);
int vkbase_mali_get_gpuprops(int mali_fd, uint8_t **out_buf, size_t *out_size);
void vkbase_mali_parse_basic_props(const uint8_t *buf, size_t size,
                                   uint32_t *out_gpu_id,
                                   uint64_t *out_shader_present,
                                   bool *out_has_ace_lite);
int vkbase_mali_get_csf_info(int mali_fd, struct vkbase_csf_info *out);
int vkbase_mali_import_arena(int mali_fd, void *host_ptr, uint64_t size,
                             bool try_io_coherent, uint64_t *out_gpu_va,
                             void **out_gpu_map, uint64_t *out_flags,
                             bool *out_is_coherent);
int vkbase_mali_alloc_bo(int mali_fd, uint64_t size, uint64_t kbase_flags,
                         bool need_mmap, uint64_t *out_gpu_va,
                         void **out_cpu_map, bool *out_need_mem_free);
void vkbase_mali_free_bo(int mali_fd, uint64_t gpu_va, void *cpu_map,
                         uint64_t size, bool need_mem_free);
int vkbase_mali_alloc_dma_heap(const char *heap_path, int mali_fd,
                               uint64_t size, int *out_dmabuf_fd,
                               uint64_t *out_gpu_va, void **out_gpu_map);
int vkbase_mali_import_dmabuf(int mali_fd, int dmabuf_fd, uint64_t size,
                              uint64_t *out_gpu_va, void **out_gpu_map);
int vkbase_mali_mem_sync(int mali_fd, uint64_t handle_va, uint64_t user_addr,
                         uint64_t size, uint8_t op);
int vkbase_mali_csg_create(int mali_fd, uint16_t uapi_major, uint16_t uapi_minor,
                           const struct vkbase_ccmd_csg_create_req *req,
                           uint8_t *out_handle, uint32_t *out_uid);
int vkbase_mali_queue_create(struct vkbase_context *ctx,
                             struct vkbase_csg *csg,
                             uint32_t csi_index,
                             uint32_t ring_size,
                             uint8_t priority,
                             struct vkbase_queue *q);
int vkbase_mali_queue_destroy(struct vkbase_context *ctx,
                               struct vkbase_queue *q);
int vkbase_events_start(struct vkbase_context *ctx);
void vkbase_events_stop(struct vkbase_context *ctx);
void vkbase_ctx_worker_wake(struct vkbase_context *ctx);
void vkbase_ctx_worker_stop(struct vkbase_context *ctx);
void vkbase_dvfs_notify_submit(struct vkbase_device *dev, unsigned count);
void vkbase_dvfs_notify_present(struct vkbase_device *dev);
void vkbase_dvfs_wake_burst(struct vkbase_device *dev);
void vkbase_dvfs_transition(struct vkbase_device *dev, bool busy);
void vkbase_dvfs_close(struct vkbase_device *dev);
void vkbase_device_fail(struct vkbase_device *dev, const char *reason);
void vkbase_ctx_fail_errno(struct vkbase_context *ctx, int err, const char *reason);
static inline bool vkbase_submission_stopped(const struct vkbase_device *dev)
{
   return !dev || __atomic_load_n(&dev->submission_stopped, __ATOMIC_ACQUIRE);
}
static inline bool vkbase_ctx_stopped(const struct vkbase_context *ctx)
{
   return !ctx || __atomic_load_n(&ctx->failed, __ATOMIC_ACQUIRE) ||
          vkbase_submission_stopped(ctx->dev);
}

struct vkbase_submit_packet {
   const struct vkbase_csf_submit_entry *entries;
   const uint8_t *payload;
   size_t len;
};
int vkbase_mali_submit_packets(struct vkbase_context *ctx,
                               const struct vkbase_submit_packet *packets,
                               uint32_t count, unsigned *nr_packets);
int vkbase_mali_submit_batch(struct vkbase_context *ctx,
                              const struct vkbase_csf_submit_entry *entries,
                              uint32_t count, const uint8_t *payload, size_t len);
int vkbase_mali_queue_submit(struct vkbase_context *ctx,
                             struct vkbase_queue *q,
                             const void *cmds,
                             uint32_t cmd_size,
                             uint64_t target_seqno);
int vkbase_mali_alloc_alias(int mali_fd, uint64_t stride_size, uint32_t count,
                            uint32_t mem_group,
                            uint64_t *out_alias_va, void **out_alias_map,
                            uint64_t *out_backing_va, void **out_backing_map,
                            bool *out_backing_need_free);
int vkbase_mali_kcpu_signal_after_cqs(struct vkbase_context *ctx,
                                      struct vkbase_queue *q,
                                      uint64_t seqno_va,
                                      uint64_t target_val,
                                      int *out_fence_fd);
int vkbase_mali_kcpu_signal_after_cqs_multi(struct vkbase_context *ctx,
                                            struct vkbase_queue *kcpu_q,
                                            const uint64_t *seqno_vas,
                                            const uint64_t *target_vals,
                                            uint32_t nr_objs,
                                            int *out_fence_fd);

#endif /* VKBASE_INTERNAL_H_ */
