/*
 * virtio-kbase: Device & per-process Context lifecycle
 * SPDX-License-Identifier: MIT
 */

#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "vkbase_internal.h"

/* Optional MTK panvk-kbase-powerd wire protocol (mirrors panvk_kbase_power_proto.h) */
#define VKBASE_POWERD_SOCKET   "panvk-kbase-powerd"
#define VKBASE_POWERD_MAGIC    0x50574b50u /* "PKWP" */
#define VKBASE_POWERD_VERSION  2u

struct vkbase_power_sample {
   uint32_t magic;
   uint16_t version;
   uint16_t size;
   uint32_t pid;
   uint32_t profile;
   uint32_t flags;
   uint32_t pad;
   uint64_t submits;
   uint64_t presents;
   uint64_t frame_us_ema;
   uint64_t idle_us;
   uint64_t gpu_busy_us;
   uint64_t gpu_wall_us;
};

#ifdef __ANDROID__
#include <dlfcn.h>
#include <limits.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>

static void *
dvfs_start_daemon(void *unused)
{
   Dl_info info;
   char path[PATH_MAX];
   struct stat st;
   const char *name;
   (void)unused;
   if (!dladdr((void *)dvfs_start_daemon, &info) || !info.dli_fname ||
       strncmp(info.dli_fname, "/data/app/", 10) ||
       !(name = strrchr(info.dli_fname, '/')) || strcmp(name, "/libqemu-gzvm.so"))
      return NULL;

   int len = snprintf(path, sizeof(path), "%.*s/libalspower.so",
                      (int)(name - info.dli_fname), info.dli_fname);
   if (len < 0 || (size_t)len >= sizeof(path) || lstat(path, &st) ||
       !S_ISREG(st.st_mode) || (st.st_uid != 0 && st.st_uid != 1000) ||
       (st.st_mode & 0022))
      return NULL;

   char *args[] = {path, NULL};
   char *env[] = {"PATH=/system/bin", NULL};
   pid_t pid;
   int err = posix_spawn(&pid, path, NULL, NULL, args, env);
   if (err) {
      vkbase_log("vkbase: powerd spawn failed: %s", strerror(err));
      return NULL;
   }
   int status;
   while (waitpid(pid, &status, 0) < 0) {
      if (errno != EINTR)
         return NULL;
   }
   vkbase_log("vkbase: powerd launcher status=%d", status);
   return NULL;
}
#endif

static void
dvfs_connect(struct vkbase_device *dev, uint64_t now)
{
   if (now < dev->dvfs_retry_ns)
      return;
   dev->dvfs_retry_ns = now + 5000000000ull;
   int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
   if (fd < 0)
      return;
   struct sockaddr_un addr = { .sun_family = AF_UNIX };
   size_t len = sizeof(VKBASE_POWERD_SOCKET) - 1;
   memcpy(addr.sun_path + 1, VKBASE_POWERD_SOCKET, len);
   socklen_t alen = offsetof(struct sockaddr_un, sun_path) + 1 + len;
   if (connect(fd, (struct sockaddr *)&addr, alen) == 0) {
      struct ucred cred;
      socklen_t size = sizeof(cred);
      if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &size) == 0 &&
          (cred.uid == geteuid() || cred.uid == 0 || cred.uid == 1000)) {
         dev->dvfs_sock = fd;
         vkbase_log("vkbase: connected to @%s DVFS daemon uid=%u pid=%d",
                    VKBASE_POWERD_SOCKET, cred.uid, cred.pid);
         return;
      }
      errno = EACCES;
   }
   int err = errno;
   close(fd);
   if (now < dev->dvfs_next_launch_ns)
      return;
   dev->dvfs_next_launch_ns = now + 30000000000ull;
   dev->dvfs_retry_ns = now + 200000000ull;
#ifdef __ANDROID__
   if (err == ECONNREFUSED && geteuid() == 0) {
      pthread_t thread;
      if (pthread_create(&thread, NULL, dvfs_start_daemon, NULL) == 0) {
         pthread_detach(thread);
         vkbase_log("vkbase: @%s unavailable, requesting startup", VKBASE_POWERD_SOCKET);
         return;
      }
   }
#endif
   vkbase_log("vkbase: @%s connect failed: errno=%d (%s)",
              VKBASE_POWERD_SOCKET, err, strerror(err));
}

static uint64_t
dvfs_monotonic_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void
vkbase_dvfs_transition(struct vkbase_device *dev, bool busy)
{
   pthread_mutex_lock(&dev->usage_lock);
   vkbase_usage_transition(&dev->usage, busy, dvfs_monotonic_ns());
   pthread_mutex_unlock(&dev->usage_lock);
}

static void
dvfs_send_sample_locked(struct vkbase_device *dev, uint64_t now)
{
   if (dev->dvfs_sock < 0)
      dvfs_connect(dev, now);
   __atomic_store_n(&dev->dvfs_last_send_ns, now, __ATOMIC_RELAXED);
   if (dev->dvfs_sock < 0)
      return;

   pthread_mutex_lock(&dev->usage_lock);
   uint64_t sample_ns = dvfs_monotonic_ns();
   uint64_t busy_ns = vkbase_usage_busy_ns(&dev->usage, sample_ns);
   uint64_t wall_ns = dev->usage.start_ns ? sample_ns - dev->usage.start_ns : 0;
   pthread_mutex_unlock(&dev->usage_lock);

   uint64_t last_sub = __atomic_load_n(&dev->dvfs_last_submit_ns, __ATOMIC_RELAXED);
   uint64_t idle_us = (last_sub && sample_ns > last_sub)
                         ? (sample_ns - last_sub) / 1000ull
                         : 0;
   struct vkbase_power_sample s = {
      .magic = VKBASE_POWERD_MAGIC,
      .version = VKBASE_POWERD_VERSION,
      .size = sizeof(s),
      .pid = (uint32_t)getpid(),
      .profile = 0u, /* PANVK_POWER_PROFILE_AUTO */
      .flags = 1u,   /* PANVK_POWER_FLAG_DDR */
      .submits = __atomic_load_n(&dev->dvfs_submits, __ATOMIC_RELAXED),
      .presents = __atomic_load_n(&dev->dvfs_presents, __ATOMIC_RELAXED),
      .frame_us_ema = __atomic_load_n(&dev->dvfs_frame_us_ema, __ATOMIC_RELAXED),
      .idle_us = idle_us,
      .gpu_busy_us = busy_ns / 1000ull,
      .gpu_wall_us = wall_ns / 1000ull,
   };
   ssize_t rc = send(dev->dvfs_sock, &s, sizeof(s), MSG_NOSIGNAL | MSG_DONTWAIT);
   if (rc < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
      close(dev->dvfs_sock);
      dev->dvfs_sock = -1;
      dev->dvfs_retry_ns = 0;
   }
}

void
vkbase_dvfs_notify_present(struct vkbase_device *dev)
{
   if (!dev)
      return;
   __atomic_fetch_add(&dev->dvfs_presents, 1, __ATOMIC_RELAXED);
}

void
vkbase_dvfs_wake_burst(struct vkbase_device *dev)
{
   if (!dev)
      return;
   uint64_t last = __atomic_load_n(&dev->dvfs_last_send_ns, __ATOMIC_RELAXED);
   uint64_t now = dvfs_monotonic_ns();
   /* On idle -> busy transition after >= 12 ms quiet period, notify powerd
    * immediately instead of waiting for the 24 ms throttle window so Mali
    * exits low-clock sleep promptly on interactive frame bursts. */
   if (last && now > last && now - last < 12000000ull)
      return;
   if (pthread_mutex_trylock(&dev->dvfs_lock) != 0)
      return;
   now = dvfs_monotonic_ns();
   last = __atomic_load_n(&dev->dvfs_last_send_ns, __ATOMIC_RELAXED);
   if (!last || now - last >= 12000000ull)
      dvfs_send_sample_locked(dev, now);
   pthread_mutex_unlock(&dev->dvfs_lock);
}

void
vkbase_dvfs_notify_submit(struct vkbase_device *dev, unsigned count)
{
   if (!dev)
      return;
   __atomic_fetch_add(&dev->dvfs_submits, count, __ATOMIC_RELAXED);

   uint64_t now = dvfs_monotonic_ns();
   uint64_t prev_sub = __atomic_exchange_n(&dev->dvfs_last_submit_ns, now,
                                           __ATOMIC_RELAXED);
   if (prev_sub && now > prev_sub) {
      uint64_t dt_us = (now - prev_sub) / 1000ull;
      if (dt_us > 0 && dt_us <= 200000ull) {
         uint64_t ema = __atomic_load_n(&dev->dvfs_frame_us_ema, __ATOMIC_RELAXED);
         uint64_t next_ema = ema ? ((ema * 7ull + dt_us) / 8ull) : dt_us;
         __atomic_store_n(&dev->dvfs_frame_us_ema, next_ema, __ATOMIC_RELAXED);
      }
   }

   /* Fast lock-free throttle: only touch socket every ~24 ms */
   uint64_t last = __atomic_load_n(&dev->dvfs_last_send_ns, __ATOMIC_RELAXED);
   if (now <= last || now - last < 24000000ull)
      return;

   if (pthread_mutex_trylock(&dev->dvfs_lock) != 0)
      return;
   now = dvfs_monotonic_ns();
   last = __atomic_load_n(&dev->dvfs_last_send_ns, __ATOMIC_RELAXED);
   if (now - last >= 24000000ull)
      dvfs_send_sample_locked(dev, now);
   pthread_mutex_unlock(&dev->dvfs_lock);
}

void
vkbase_dvfs_close(struct vkbase_device *dev)
{
   if (!dev)
      return;
   pthread_mutex_lock(&dev->dvfs_lock);
   if (dev->dvfs_sock >= 0) {
      close(dev->dvfs_sock);
      dev->dvfs_sock = -1;
   }
   pthread_mutex_unlock(&dev->dvfs_lock);
}

static bool
detect_mtk_platform(void)
{
   return access("/sys/devices/platform/mgm", F_OK) == 0 ||
          access("/proc/ged", F_OK) == 0 ||
          access("/dev/dma_heap/mtk_mm", F_OK) == 0;
}

struct vkbase_device *
vkbase_device_create(const struct vkbase_config *cfg)
{
   if (cfg && !cfg->try_io_coherent) {
      errno = EOPNOTSUPP;
      return NULL;
   }
   struct vkbase_device *dev = calloc(1, sizeof(*dev));
   if (!dev)
      return NULL;

   snprintf(dev->mali_dev_path, sizeof(dev->mali_dev_path), "%s",
            (cfg && cfg->mali_dev_path) ? cfg->mali_dev_path : "/dev/mali0");
   snprintf(dev->dma_heap_path, sizeof(dev->dma_heap_path), "%s",
            (cfg && cfg->dma_heap_path) ? cfg->dma_heap_path
                                        : "/dev/dma_heap/system");
   dev->try_io_coherent = cfg ? cfg->try_io_coherent : true;
   dev->vram_size = cfg ? cfg->vram_size : 0;
   dev->vram_used_bytes = 0;

   uint64_t arena_sz = (cfg && cfg->arena_size) ? cfg->arena_size
                                                : VKBASE_DEFAULT_ARENA;
   if (vkbase_arena_init(&dev->arena, arena_sz) < 0) {
      free(dev);
      return NULL;
   }

   /* Probe /dev/mali0 capabilities with a temporary fd */
   void *track = NULL;
   int fd = vkbase_mali_open_and_handshake(dev->mali_dev_path,
                                           &dev->uapi_major,
                                           &dev->uapi_minor,
                                           &track);
   if (fd < 0) {
      vkbase_arena_destroy(&dev->arena);
      free(dev);
      return NULL;
   }

   if (vkbase_mali_get_gpuprops(fd, &dev->gpuprops_blob, &dev->gpuprops_size) < 0 ||
       vkbase_mali_get_csf_info(fd, &dev->csf) < 0) {
      if (track)
         munmap(track, VKBASE_PAGE_SIZE);
      close(fd);
      free(dev->gpuprops_blob);
      vkbase_arena_destroy(&dev->arena);
      free(dev);
      return NULL;
   }

   bool has_ace_lite = false;
   vkbase_mali_parse_basic_props(dev->gpuprops_blob, dev->gpuprops_size,
                                 &dev->gpu_id, &dev->shader_present,
                                 &has_ace_lite);
   dev->has_ace_lite = has_ace_lite;

   dev->caps = VKBASE_CAP_CSF | VKBASE_CAP_EXEC_VA | VKBASE_CAP_MEM_ALIAS |
               VKBASE_CAP_SUBMIT_ACK | VKBASE_CAP_EVENT_IO |
               VKBASE_CAP_FAST_RING | VKBASE_CAP_EVENT_READ |
               VKBASE_CAP_MULTI_WAIT;
   if (access(dev->dma_heap_path, R_OK) == 0)
      dev->caps |= VKBASE_CAP_DMA_HEAP_SCANOUT | VKBASE_CAP_DMA_HEAP_IMPORT;
   if (dev->uapi_major > 1 || dev->uapi_minor >= 14)
      dev->caps |= VKBASE_CAP_TILER_HEAP_V2;
   if (has_ace_lite && dev->try_io_coherent) {
      /* Verify USER_BUFFER accepts BASE_MEM_COHERENT_SYSTEM on this kernel */
      uint64_t test_va = 0, test_flags = 0;
      void *test_map = NULL;
      bool is_coh = false;
      if (vkbase_mali_import_arena(fd, dev->arena.host_ptr, dev->arena.size,
                                   true, &test_va, &test_map, &test_flags,
                                   &is_coh) == 0) {
         if (is_coh)
            dev->caps |= VKBASE_CAP_ARENA_IO_COHERENT;
         if (test_map) {
            munmap(test_map, dev->arena.size);
         } else {
            struct kbase_ioctl_mem_free mf = { .gpu_addr = test_va };
            (void)ioctl(fd, KBASE_IOCTL_MEM_FREE, &mf);
         }
      }
   }

   dev->gpu_mem_group = detect_mtk_platform() ? 6u : 0u;

   if (track)
      munmap(track, VKBASE_PAGE_SIZE);
   close(fd);
   pthread_mutex_init(&dev->status_lock, NULL);
   pthread_mutex_init(&dev->dvfs_lock, NULL);
   pthread_mutex_init(&dev->usage_lock, NULL);
   dev->dvfs_sock = -1;
   return dev;
}

void
vkbase_device_destroy(struct vkbase_device *dev)
{
   if (!dev)
      return;
   vkbase_dvfs_close(dev);
   pthread_mutex_destroy(&dev->dvfs_lock);
   pthread_mutex_destroy(&dev->usage_lock);
   pthread_mutex_destroy(&dev->status_lock);
   free(dev->gpuprops_blob);
   vkbase_arena_destroy(&dev->arena);
   free(dev);
}

void
vkbase_device_get_arena(const struct vkbase_device *dev,
                        struct vkbase_arena_info *out)
{
   if (!dev || !out)
      return;
   out->memfd = dev->arena.memfd;
   out->host_ptr = dev->arena.host_ptr;
   out->size = dev->arena.size;
}

void
vkbase_device_get_capset(const struct vkbase_device *dev,
                         struct vkbase_capset *out)
{
   memset(out, 0, sizeof(*out));
   if (!dev)
      return;
   out->proto_version = VIRTIO_KBASE_PROTO_VERSION;
   out->caps = dev->caps;
   out->uapi_major = dev->uapi_major;
   out->uapi_minor = dev->uapi_minor;
   out->gpu_id = dev->gpu_id;
   out->arena_size = dev->arena.size;
   out->vram_size = dev->vram_size;
   out->max_gpuprops_size = (uint32_t)dev->gpuprops_size;
   out->gpu_mem_group = dev->gpu_mem_group;
}

struct vkbase_context *
vkbase_ctx_create(struct vkbase_device *dev, uint32_t ctx_id, const char *name)
{
   if (!dev || vkbase_submission_stopped(dev))
      return NULL;

   struct vkbase_context *ctx = calloc(1, sizeof(*ctx));
   if (!ctx)
      return NULL;

   ctx->dev = dev;
   ctx->ctx_id = ctx_id;
   ctx->mali_fd = -1;
   ctx->event_stop_fd = -1;
   ctx->next_bo_id = 1;
   snprintf(ctx->name, sizeof(ctx->name), "%s", name ? name : "vkbase");
   pthread_mutex_init(&ctx->lock, NULL);
   pthread_mutex_init(&ctx->worker_lock, NULL);
   {
      pthread_condattr_t cattr;
      pthread_condattr_init(&cattr);
      pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
      pthread_cond_init(&ctx->worker_cond, &cattr);
      pthread_condattr_destroy(&cattr);
   }
   ctx->worker_lock_init = true;

   uint16_t maj = 0, min = 0;
   ctx->mali_fd = vkbase_mali_open_and_handshake(dev->mali_dev_path, &maj, &min,
                                                 &ctx->tracking_map);
   if (ctx->mali_fd < 0)
      goto fail;

   /* Import the device's single memfd Arena into this context's GPU VA space */
   int ret = vkbase_mali_import_arena(ctx->mali_fd, dev->arena.host_ptr,
                                      dev->arena.size, dev->try_io_coherent,
                                      &ctx->arena_gpu_va, &ctx->arena_gpu_map,
                                      &ctx->arena_kbase_flags,
                                      &ctx->arena_io_coherent);
   if (ret < 0) {
      vkbase_log("vkbase: ctx=%u (%s) required USER_BUFFER mapping failed rc=%d",
                 ctx_id, ctx->name, ret);
      goto fail;
   }
   vkbase_log("vkbase: ctx=%u (%s) uapi=%u.%u arena=%llu flags=%#llx coherent=%d",
              ctx_id, ctx->name, maj, min, (unsigned long long)dev->arena.size,
              (unsigned long long)ctx->arena_kbase_flags, ctx->arena_io_coherent);

   if (vkbase_events_start(ctx) < 0)
      goto fail;
   return ctx;

fail:
   vkbase_ctx_destroy(ctx);
   return NULL;
}

void
vkbase_ctx_destroy(struct vkbase_context *ctx)
{
   if (!ctx)
      return;

   vkbase_ctx_clear_shmem(ctx, NULL);
   vkbase_ctx_worker_stop(ctx);
   pthread_mutex_lock(&ctx->lock);

   for (uint32_t i = 0; i < VKBASE_MAX_QUEUES; i++) {
      if (ctx->queues[i].in_use) {
         if (vkbase_mali_queue_destroy(ctx, &ctx->queues[i]) < 0)
            goto quarantine;
         ctx->queues[i].in_use = false;
      }
   }

   for (uint32_t i = 0; i < VKBASE_MAX_CSGS; i++) {
      if (ctx->csgs[i].in_use && ctx->mali_fd >= 0) {
         struct kbase_ioctl_cs_queue_group_term term = {
            .group_handle = ctx->csgs[i].handle,
         };
         if (ioctl(ctx->mali_fd, KBASE_IOCTL_CS_QUEUE_GROUP_TERMINATE, &term) < 0)
            goto quarantine;
         ctx->csgs[i].in_use = false;
      }
   }

   for (uint32_t i = 0; i < VKBASE_MAX_HEAPS; i++) {
      if (ctx->heaps[i].in_use && ctx->mali_fd >= 0) {
         struct kbase_ioctl_cs_tiler_heap_term term = {
            .gpu_heap_va = ctx->heaps[i].gpu_heap_va,
         };
         (void)ioctl(ctx->mali_fd, KBASE_IOCTL_CS_TILER_HEAP_TERM, &term);
         ctx->heaps[i].in_use = false;
      }
   }

   for (uint32_t i = 0; i < VKBASE_MAX_OBJECTS; i++) {
      struct vkbase_bo *bo = &ctx->bos[i];
      if (bo->kind == VKBASE_BO_ARENA) {
         vkbase_arena_free(&ctx->dev->arena, bo->arena_offset, bo->size);
      } else if (bo->kind == VKBASE_BO_GPU_ONLY && ctx->mali_fd >= 0) {
         vkbase_mali_free_bo(ctx->mali_fd, bo->gpu_va, bo->cpu_map,
                             bo->size, bo->need_mem_free);
         if (bo->counts_vram) {
            __atomic_sub_fetch(&ctx->dev->vram_used_bytes, bo->size,
                               __ATOMIC_RELAXED);
            bo->counts_vram = false;
         }
      } else if (bo->kind == VKBASE_BO_DMA_HEAP) {
         if (bo->cpu_map) {
            munmap(bo->cpu_map, bo->size);
         } else if (ctx->mali_fd >= 0 && bo->gpu_va) {
            struct kbase_ioctl_mem_free mf = { .gpu_addr = bo->gpu_va };
            (void)ioctl(ctx->mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
         }
         if (bo->dmabuf_fd >= 0)
            close(bo->dmabuf_fd);
      } else if (bo->kind == VKBASE_BO_ALIAS) {
         if (bo->cpu_map && bo->cpu_map != MAP_FAILED)
            munmap(bo->cpu_map, bo->size);
         if (ctx->mali_fd >= 0 && bo->backing_gpu_va) {
            vkbase_mali_free_bo(ctx->mali_fd, bo->backing_gpu_va,
                                bo->backing_cpu_map, bo->backing_size,
                                bo->backing_need_mem_free);
         }
      }
      bo->kind = VKBASE_BO_NONE;
   }

   for (uint32_t i = 0; i < VKBASE_MAX_DMABUF_RES; i++) {
      struct vkbase_dmabuf_res *dr = &ctx->dmabuf_res[i];
      if (!dr->in_use)
         continue;
      if (!dr->borrowed) {
         if (dr->gpu_map) {
            munmap(dr->gpu_map, dr->size);
         } else if (ctx->mali_fd >= 0 && dr->gpu_va) {
            struct kbase_ioctl_mem_free mf = { .gpu_addr = dr->gpu_va };
            (void)ioctl(ctx->mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
         }
      }
      dr->in_use = false;
   }

   if (ctx->arena_gpu_map) {
      munmap(ctx->arena_gpu_map, ctx->dev->arena.size);
      ctx->arena_gpu_map = NULL;
      ctx->arena_gpu_va = 0;
   } else if (ctx->arena_gpu_va && ctx->mali_fd >= 0) {
      struct kbase_ioctl_mem_free mf = { .gpu_addr = ctx->arena_gpu_va };
      (void)ioctl(ctx->mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
      ctx->arena_gpu_va = 0;
   }

   /* Handle driver requests even during queue teardown. Join before fd close. */
   vkbase_events_stop(ctx);
   if (ctx->tracking_map && ctx->tracking_map != MAP_FAILED) {
      munmap(ctx->tracking_map, VKBASE_PAGE_SIZE);
      ctx->tracking_map = NULL;
   }
   if (ctx->mali_fd >= 0) {
      close(ctx->mali_fd);
      ctx->mali_fd = -1;
   }

   pthread_mutex_unlock(&ctx->lock);
   if (ctx->worker_lock_init) {
      pthread_cond_destroy(&ctx->worker_cond);
      pthread_mutex_destroy(&ctx->worker_lock);
      ctx->worker_lock_init = false;
   }
   pthread_mutex_destroy(&ctx->lock);
   free(ctx);
   return;

quarantine:
   /* Termination could not be confirmed. Never recycle a still-referenced
    * VA in this process. Device is terminal; leave mappings to process exit. */
   vkbase_device_fail(ctx->dev, "context teardown unconfirmed, retaining GPU mappings");
   vkbase_events_stop(ctx);
   pthread_mutex_unlock(&ctx->lock);
   if (ctx->worker_lock_init) {
      pthread_cond_destroy(&ctx->worker_cond);
      pthread_mutex_destroy(&ctx->worker_lock);
      ctx->worker_lock_init = false;
   }
   pthread_mutex_destroy(&ctx->lock);
   free(ctx);
}

int
vkbase_ctx_set_shmem(struct vkbase_context *ctx,
                     void *shmem_ptr,
                     size_t shmem_size)
{
   if (!ctx || !shmem_ptr || shmem_size < sizeof(struct vkbase_shmem) + 4096)
      return -EINVAL;

   pthread_mutex_lock(&ctx->lock);
   if (ctx->shmem_ptr || ((uintptr_t)shmem_ptr & 7)) {
      pthread_mutex_unlock(&ctx->lock);
      return -EINVAL;
   }
   pthread_mutex_lock(&ctx->dev->status_lock);
   ctx->next_mapped = ctx->dev->mapped;
   ctx->dev->mapped = ctx;
   ctx->shmem_ptr = (uint8_t *)shmem_ptr;
   ctx->shmem_size = shmem_size;
   ctx->rsp_mem_offset = sizeof(struct vkbase_shmem);
   if (ctx->worker_lock_init) {
      pthread_mutex_lock(&ctx->worker_lock);
      __atomic_store_n(&ctx->worker_stop, false, __ATOMIC_RELEASE);
      pthread_mutex_unlock(&ctx->worker_lock);
   }

   struct vkbase_shmem *hdr = (struct vkbase_shmem *)ctx->shmem_ptr;
   memset(hdr, 0, sizeof(*hdr));
   hdr->base.seqno = 0;
   hdr->base.rsp_mem_offset = (uint32_t)ctx->rsp_mem_offset;
   /* An asynchronous register sample may predate guest CPU writes. Keep
    * zero (unconditional flush) for guests that consume this ABI field. */
   hdr->latest_flush = 0;
   __atomic_store_n(&hdr->context_status,
                    vkbase_ctx_stopped(ctx) ? EIO : 0, __ATOMIC_RELEASE);
   pthread_mutex_unlock(&ctx->dev->status_lock);
   pthread_mutex_unlock(&ctx->lock);
   return 0;
}

uint64_t
vkbase_ctx_arena_gpu_va(const struct vkbase_context *ctx)
{
   return ctx ? ctx->arena_gpu_va : 0;
}

int
vkbase_ctx_bind_arena_res(struct vkbase_context *ctx,
                          uint32_t res_id,
                          uint64_t arena_offset,
                          uint64_t size)
{
   if (!ctx || !res_id || arena_offset > ctx->dev->arena.size ||
       size > ctx->dev->arena.size - arena_offset)
      return -EINVAL;

   pthread_mutex_lock(&ctx->lock);
   int32_t slot_idx = -1;
   uint32_t limit = ctx->arena_res_high_water;
   for (uint32_t i = 0; i < limit; i++) {
      if (ctx->arena_res[i].in_use && ctx->arena_res[i].res_id == res_id) {
         slot_idx = (int32_t)i;
         break;
      }
      if (!ctx->arena_res[i].in_use && slot_idx < 0)
         slot_idx = (int32_t)i;
   }
   if (slot_idx < 0 && limit < VKBASE_MAX_OBJECTS)
      slot_idx = (int32_t)limit;
   if (slot_idx < 0) {
      pthread_mutex_unlock(&ctx->lock);
      return -ENOSPC;
   }
   struct vkbase_arena_res *slot = &ctx->arena_res[slot_idx];
   slot->in_use = true;
   slot->res_id = res_id;
   slot->arena_offset = arena_offset;
   slot->size = size;
   if ((uint32_t)slot_idx >= ctx->arena_res_high_water)
      ctx->arena_res_high_water = (uint32_t)slot_idx + 1u;
   pthread_mutex_unlock(&ctx->lock);
   return 0;
}

void
vkbase_ctx_unbind_arena_res(struct vkbase_context *ctx, uint32_t res_id)
{
   if (!ctx || !res_id)
      return;
   pthread_mutex_lock(&ctx->lock);
   uint32_t limit = ctx->arena_res_high_water;
   for (uint32_t i = 0; i < limit; i++) {
      if (ctx->arena_res[i].in_use && ctx->arena_res[i].res_id == res_id) {
         ctx->arena_res[i].in_use = false;
         break;
      }
   }
   while (ctx->arena_res_high_water > 0 &&
          !ctx->arena_res[ctx->arena_res_high_water - 1u].in_use) {
      ctx->arena_res_high_water--;
   }
   pthread_mutex_unlock(&ctx->lock);
}

int
vkbase_ctx_get_scanout(struct vkbase_context *ctx,
                       uint32_t res_id,
                       struct vkbase_scanout_info *out)
{
   if (!ctx || !out)
      return -EINVAL;

   pthread_mutex_lock(&ctx->lock);
   for (uint32_t i = 0; i < VKBASE_MAX_SCANOUTS; i++) {
      if (ctx->scanouts[i].in_use && ctx->scanouts[i].res_id == res_id) {
         *out = ctx->scanouts[i].info;
         pthread_mutex_unlock(&ctx->lock);
         return 0;
      }
   }
   pthread_mutex_unlock(&ctx->lock);
   return -ENOENT;
}

void
vkbase_ctx_clear_shmem(struct vkbase_context *ctx, void *ptr)
{
   if (!ctx)
      return;
   pthread_mutex_lock(&ctx->lock);
   bool matches = ctx->shmem_ptr && (!ptr || ptr == ctx->shmem_ptr);
   pthread_mutex_unlock(&ctx->lock);
   if (!matches)
      return;

   /* Join fast-ring worker BEFORE unlinking shmem so worker never derefs freed shmem. */
   vkbase_ctx_worker_stop(ctx);

   pthread_mutex_lock(&ctx->lock);
   if (ctx->shmem_ptr && (!ptr || ptr == ctx->shmem_ptr)) {
      pthread_mutex_lock(&ctx->dev->status_lock);
      struct vkbase_context **link = &ctx->dev->mapped;
      while (*link && *link != ctx)
         link = &(*link)->next_mapped;
      if (*link)
         *link = ctx->next_mapped;
      ctx->next_mapped = NULL;
      ctx->shmem_ptr = NULL;
      ctx->shmem_size = 0;
      pthread_mutex_unlock(&ctx->dev->status_lock);
   }
   pthread_mutex_unlock(&ctx->lock);
}

bool
vkbase_ctx_failed(const struct vkbase_context *ctx)
{
   return vkbase_ctx_stopped(ctx);
}

bool
vkbase_device_failed(const struct vkbase_device *dev)
{
   return vkbase_submission_stopped(dev);
}

int
vkbase_ctx_export_bo_dmabuf(struct vkbase_context *ctx, uint32_t bo_id)
{
   if (!ctx || !bo_id)
      return -EINVAL;
   pthread_mutex_lock(&ctx->lock);
   uint32_t idx = bo_id & (VKBASE_MAX_OBJECTS - 1u);
   struct vkbase_bo *bo = &ctx->bos[idx];
   if (bo->kind != VKBASE_BO_DMA_HEAP || bo->id != bo_id || bo->dmabuf_fd < 0) {
      pthread_mutex_unlock(&ctx->lock);
      return -ENOENT;
   }
   int dup_fd = dup(bo->dmabuf_fd);
   int ret = dup_fd >= 0 ? dup_fd : -errno;
   pthread_mutex_unlock(&ctx->lock);
   return ret;
}

int
vkbase_ctx_bind_dmabuf_res(struct vkbase_context *ctx,
                           uint32_t res_id,
                           int dmabuf_fd,
                           uint64_t size,
                           uint32_t owner_bo_id)
{
   if (!ctx || !res_id || dmabuf_fd < 0 || !size)
      return -EINVAL;
   if (vkbase_ctx_stopped(ctx))
      return -EIO;

   uint64_t aligned = (size + VKBASE_PAGE_SIZE - 1) & ~(VKBASE_PAGE_SIZE - 1);
   pthread_mutex_lock(&ctx->lock);
   struct vkbase_dmabuf_res *slot = NULL;
   for (uint32_t i = 0; i < VKBASE_MAX_DMABUF_RES; i++) {
      if (ctx->dmabuf_res[i].in_use && ctx->dmabuf_res[i].res_id == res_id) {
         pthread_mutex_unlock(&ctx->lock);
         return 0;
      }
      if (!ctx->dmabuf_res[i].in_use && !slot)
         slot = &ctx->dmabuf_res[i];
   }
   if (!slot) {
      pthread_mutex_unlock(&ctx->lock);
      return -ENOSPC;
   }

   if (owner_bo_id) {
      uint32_t idx = owner_bo_id & (VKBASE_MAX_OBJECTS - 1u);
      struct vkbase_bo *bo = &ctx->bos[idx];
      if (bo->kind == VKBASE_BO_DMA_HEAP && bo->id == owner_bo_id &&
          bo->gpu_va && bo->size >= aligned) {
         slot->in_use = true;
         slot->borrowed = true;
         slot->res_id = res_id;
         slot->gpu_va = bo->gpu_va;
         slot->gpu_map = NULL;
         slot->size = bo->size;
         pthread_mutex_unlock(&ctx->lock);
         return 0;
      }
   }

   uint64_t gpu_va = 0;
   void *gpu_map = NULL;
   int ret = vkbase_mali_import_dmabuf(ctx->mali_fd, dmabuf_fd, aligned,
                                       &gpu_va, &gpu_map);
   if (ret < 0) {
      vkbase_log("vkbase: ctx=%u (%s) UMM import dmabuf res=%u size=%llu failed rc=%d",
                 ctx->ctx_id, ctx->name, res_id, (unsigned long long)aligned, ret);
      pthread_mutex_unlock(&ctx->lock);
      return ret;
   }

   slot->in_use = true;
   slot->borrowed = false;
   slot->res_id = res_id;
   slot->gpu_va = gpu_va;
   slot->gpu_map = gpu_map;
   slot->size = aligned;
   pthread_mutex_unlock(&ctx->lock);
   return 0;
}

void
vkbase_ctx_unbind_dmabuf_res(struct vkbase_context *ctx, uint32_t res_id)
{
   if (!ctx || !res_id)
      return;
   pthread_mutex_lock(&ctx->lock);
   for (uint32_t i = 0; i < VKBASE_MAX_DMABUF_RES; i++) {
      struct vkbase_dmabuf_res *dr = &ctx->dmabuf_res[i];
      if (dr->in_use && dr->res_id == res_id) {
         if (!dr->borrowed) {
            if (dr->gpu_map) {
               munmap(dr->gpu_map, dr->size);
            } else if (ctx->mali_fd >= 0 && dr->gpu_va) {
               struct kbase_ioctl_mem_free mf = { .gpu_addr = dr->gpu_va };
               (void)ioctl(ctx->mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
            }
         }
         dr->in_use = false;
         dr->gpu_va = 0;
         dr->gpu_map = NULL;
         break;
      }
   }
   pthread_mutex_unlock(&ctx->lock);
}
