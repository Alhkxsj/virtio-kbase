/* SPDX-License-Identifier: MIT */
/* CSF notifications are independent of the QEMU main loop. A queue teardown
 * can be blocked in the kernel while the driver requests a CPU queue dump.
 * Never take ctx->lock or access queue mappings from this thread. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "vkbase_internal.h"

_Static_assert(sizeof(struct base_csf_notification) == 64, "CSF notification ABI");
_Static_assert(sizeof(struct kbase_ioctl_cs_cpu_queue_info) == 16, "CPU dump ABI");

void
vkbase_device_fail(struct vkbase_device *dev, const char *reason)
{
   if (!dev)
      return;
   pthread_mutex_lock(&dev->status_lock);
   bool first = !__atomic_exchange_n(&dev->submission_stopped, true, __ATOMIC_ACQ_REL);
   if (first) {
      for (struct vkbase_context *c = dev->mapped; c; c = c->next_mapped) {
         struct vkbase_shmem *sh = (struct vkbase_shmem *)c->shmem_ptr;
         if (sh)
            __atomic_store_n(&sh->context_status, EIO, __ATOMIC_RELEASE);
      }
   }
   pthread_mutex_unlock(&dev->status_lock);
   if (first)
      vkbase_log("vkbase: DEVICE STOPPED: %s", reason ? reason : "unknown");
}

void
vkbase_ctx_fail_errno(struct vkbase_context *ctx, int err, const char *reason)
{
   if (!ctx || !ctx->dev)
      return;
   if (err <= 0 || err > 4095)
      err = EIO;
   struct vkbase_device *dev = ctx->dev;
   pthread_mutex_lock(&dev->status_lock);
   bool first = !__atomic_exchange_n(&ctx->failed, true, __ATOMIC_ACQ_REL);
   if (ctx->shmem_ptr) {
      struct vkbase_shmem *sh = (struct vkbase_shmem *)ctx->shmem_ptr;
      /* Preserve first specific errno if already set. */
      uint32_t expected = 0;
      __atomic_compare_exchange_n(&sh->context_status, &expected, (uint32_t)err,
                                  false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
   }
   pthread_mutex_unlock(&dev->status_lock);
   if (first)
      vkbase_log("vkbase: ctx=%u (%s) failed (errno=%d): %s",
                 ctx->ctx_id, ctx->name, err, reason ? reason : "unknown");
}

void
vkbase_ctx_fail(struct vkbase_context *ctx, const char *reason)
{
   vkbase_ctx_fail_errno(ctx, EIO, reason);
}

static int
reply_cpu_dump(struct vkbase_context *ctx)
{
   /* No userspace CPU queues: synchronization uses KCPU. A zero-size reply
    * does not complete dump_cmp on r49p1. Give the driver a short text line. */
   static const char line[] = "virtio-kbase: no userspace CPU queues (KCPU)\n";
   struct kbase_ioctl_cs_cpu_queue_info info = {
      .buffer = (uintptr_t)line, .size = sizeof(line) - 1,
   };
   int rc;
   do {
      rc = ioctl(ctx->mali_fd, KBASE_IOCTL_CS_CPU_QUEUE_DUMP, &info);
   } while (rc < 0 && errno == EINTR);
   return rc;
}

static void *
handle_events(void *opaque)
{
   struct vkbase_context *ctx = opaque;
   struct pollfd fds[] = {
      { .fd = ctx->event_stop_fd, .events = POLLIN },
      { .fd = ctx->mali_fd, .events = POLLIN },
   };
   for (;;) {
      int rc = poll(fds, 2, -1);
      if (rc < 0 && errno == EINTR)
         continue;
      if (rc >= 0 && fds[0].revents)
         return NULL;
      if (rc < 0 || !(fds[1].revents & POLLIN)) {
         vkbase_ctx_fail(ctx, "CSF event fd unavailable");
         return NULL;
      }
      struct base_csf_notification n;
      ssize_t len = read(ctx->mali_fd, &n, sizeof(n));
      if (len < 0 && (errno == EINTR || errno == EAGAIN))
         continue;
      if (len != sizeof(n)) {
         vkbase_ctx_fail(ctx, "invalid CSF event read");
         return NULL;
      }
      switch (n.type) {
      case BASE_CSF_NOTIFICATION_CPU_QUEUE_DUMP:
         if (reply_cpu_dump(ctx) < 0)
            vkbase_ctx_fail(ctx, "CPU queue dump acknowledgement failed");
         break;
      case BASE_CSF_NOTIFICATION_GPU_QUEUE_GROUP_ERROR: {
         const struct base_gpu_queue_group_error *e = &n.payload.csg_error.error;
         const char *kind = "UNKNOWN";
         int err_code = EIO;
         unsigned status = 0, stream = UINT32_MAX;
         unsigned long long sideband = 0;
         switch (e->error_type) {
         case BASE_GPU_QUEUE_GROUP_ERROR_FATAL:
            kind = "FATAL_GROUP";
            err_code = EIO;
            status = e->payload.fatal_group.status;
            sideband = e->payload.fatal_group.sideband;
            break;
         case BASE_GPU_QUEUE_GROUP_QUEUE_ERROR_FATAL:
            kind = "FATAL_QUEUE";
            err_code = EIO;
            stream = e->payload.fatal_queue.csi_index;
            status = e->payload.fatal_queue.status;
            sideband = e->payload.fatal_queue.sideband;
            break;
         case BASE_GPU_QUEUE_GROUP_ERROR_TIMEOUT:
            kind = "TIMEOUT";
            err_code = ETIMEDOUT;
            break;
         case BASE_GPU_QUEUE_GROUP_ERROR_TILER_HEAP_OOM:
            kind = "TILER_HEAP_OOM";
            err_code = ENOMEM;
            break;
         case BASE_GPU_QUEUE_GROUP_QUEUE_ERROR_FAULT:
            kind = "QUEUE_FAULT";
            err_code = EFAULT;
            stream = e->payload.fault_queue.csi_index;
            status = e->payload.fault_queue.status;
            sideband = e->payload.fault_queue.sideband;
            break;
         default:
            break;
         }
         vkbase_log("vkbase: ctx=%u (%s) CSF %s group=%u type=%u stream=%u status=%#x sideband=%#llx",
                    ctx->ctx_id, ctx->name, kind, n.payload.csg_error.handle,
                    e->error_type, stream, status, sideband);
         vkbase_ctx_fail_errno(ctx, err_code, kind);
         break;
      }
      default:
         /* Normal wakeups and vendor hints carry no queue completion. */
         break;
      }
   }
}

int
vkbase_events_start(struct vkbase_context *ctx)
{
   if (ctx->event_stop_fd >= 0 || ctx->mali_fd < 0)
      return -EINVAL;
   ctx->event_stop_fd = eventfd(0, EFD_CLOEXEC);
   if (ctx->event_stop_fd < 0)
      return -errno;
   int rc = pthread_create(&ctx->event_thread, NULL, handle_events, ctx);
   if (rc) {
      close(ctx->event_stop_fd);
      ctx->event_stop_fd = -1;
      return -rc;
   }
   return 0;
}

void
vkbase_events_stop(struct vkbase_context *ctx)
{
   if (ctx->event_stop_fd < 0)
      return;
   uint64_t one = 1;
   while (write(ctx->event_stop_fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
   pthread_join(ctx->event_thread, NULL);
   close(ctx->event_stop_fd);
   ctx->event_stop_fd = -1;
}
