/* SPDX-License-Identifier: MIT */
/* Only a socketpair and a wrapped ioctl. No GPU or hypervisor device. */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "vkbase_internal.h"

static int mock_fd;
static int fail_ack;
static unsigned replies;

int __wrap_ioctl(int fd, unsigned long cmd, ...)
{
   assert(fd == mock_fd && cmd == KBASE_IOCTL_CS_CPU_QUEUE_DUMP);
   va_list ap;
   va_start(ap, cmd);
   struct kbase_ioctl_cs_cpu_queue_info *arg = va_arg(ap, struct kbase_ioctl_cs_cpu_queue_info *);
   va_end(ap);
   assert(arg->size && arg->size < 128);
   assert(((const char *)(uintptr_t)arg->buffer)[arg->size-1] == '\n');
   __atomic_add_fetch(&replies, 1, __ATOMIC_RELEASE);
   if (fail_ack) {
      errno = EIO;
      return -1;
   }
   return 0;
}

enum scenario { NORMAL, FAULT, TILER_OOM, QUEUE_FAULT, GROUP_A, GROUP_B, SHORT_READ, DISCONNECT, ACK_ERROR };
static void exercise(enum scenario which)
{
   struct vkbase_device dev = {0};
   struct vkbase_context *ctx = calloc(1, sizeof(*ctx));
   struct vkbase_shmem shmem = {0};
   int s[2];
   assert(ctx && socketpair(AF_UNIX, SOCK_SEQPACKET, 0, s) == 0);
   mock_fd = ctx->mali_fd = s[0];
   fail_ack = which == ACK_ERROR;
   replies = 0;
   assert(pthread_mutex_init(&dev.status_lock, NULL) == 0);
   ctx->dev = &dev;
   ctx->event_stop_fd = -1;
   ctx->shmem_ptr = (uint8_t *)&shmem;
   assert(pthread_mutex_init(&ctx->lock, NULL) == 0);
   pthread_mutex_lock(&ctx->lock);
   assert(vkbase_events_start(ctx) == 0);
   assert(vkbase_events_start(ctx) == -EINVAL);
   struct base_csf_notification n = { .type = BASE_CSF_NOTIFICATION_EVENT };
   assert(write(s[1], &n, sizeof(n)) == sizeof(n));
   if (which == FAULT || which == TILER_OOM || which == QUEUE_FAULT) {
      n.type = BASE_CSF_NOTIFICATION_GPU_QUEUE_GROUP_ERROR;
      n.payload.csg_error.error.error_type =
         (which == TILER_OOM)   ? BASE_GPU_QUEUE_GROUP_ERROR_TILER_HEAP_OOM :
         (which == QUEUE_FAULT) ? BASE_GPU_QUEUE_GROUP_QUEUE_ERROR_FAULT :
                                  BASE_GPU_QUEUE_GROUP_ERROR_TIMEOUT;
      assert(write(s[1], &n, sizeof(n)) == sizeof(n));
   }
   if (which == GROUP_A || which == GROUP_B) {
      n.type = BASE_CSF_NOTIFICATION_GPU_QUEUE_GROUP_ERROR;
      struct base_gpu_queue_group_error *e = &n.payload.csg_error.error;
      e->error_type = BASE_GPU_QUEUE_GROUP_ERROR_FATAL;
      e->payload.fatal_group.status = which == GROUP_A ? 0x22c00488 : 0x2ac00488;
      assert(write(s[1], &n, sizeof(n)) == sizeof(n));
   }
   n.type = BASE_CSF_NOTIFICATION_CPU_QUEUE_DUMP;
   assert(write(s[1], &n, sizeof(n)) == sizeof(n));
   while (!__atomic_load_n(&replies, __ATOMIC_ACQUIRE))
      usleep(100);
   if (which == SHORT_READ)
      assert(write(s[1], &n, 1) == 1);
   if (which == DISCONNECT)
      assert(shutdown(s[1], SHUT_RDWR) == 0);
   if (which != NORMAL) {
      while (!vkbase_ctx_failed(ctx))
         usleep(100);
      assert(!vkbase_submission_stopped(&dev));
      assert(vkbase_mali_queue_submit(ctx, &ctx->queues[0], NULL, 0, 0) == -EIO);
      uint32_t expected_err =
         (which == TILER_OOM)   ? ENOMEM :
         (which == QUEUE_FAULT) ? EFAULT :
         (which == FAULT)       ? ETIMEDOUT : EIO;
      assert(__atomic_load_n(&shmem.context_status, __ATOMIC_ACQUIRE) == expected_err);
   }
   vkbase_events_stop(ctx);
   vkbase_events_stop(ctx);
   assert(replies == 1 && vkbase_ctx_failed(ctx) == (which != NORMAL));
   pthread_mutex_unlock(&ctx->lock);
   pthread_mutex_destroy(&ctx->lock);
   close(s[0]);
   close(s[1]);
   pthread_mutex_destroy(&dev.status_lock);
   free(ctx);
}

/* Invalid metadata must be rejected before accessing a command buffer or
 * ringing a doorbell. No valid stream is submitted, even in the mock. */
static void invalid_metadata(void)
{
   struct vkbase_device dev = {0};
   struct vkbase_context *ctx = calloc(1, sizeof(*ctx));
   assert(ctx);
   assert(pthread_mutex_init(&dev.status_lock, NULL) == 0);
   ctx->dev = &dev;
   ctx->mali_fd = -1;
   ctx->event_stop_fd = -1;
   assert(vkbase_events_start(ctx) == -EINVAL);
   uint64_t insert = 0, extract = 0, word = 0;
   uint32_t active = 1, bell = 0;
   struct vkbase_queue q = {
      .in_use = true, .ring_size = 32768, .ring_map = &word, .seqno_map = &word,
      .ring_va = BASE_MEM_FIRST_FREE_ADDRESS, .seqno_va = BASE_MEM_FIRST_FREE_ADDRESS + 32768,
      .cs_insert = &insert, .cs_extract = &extract, .cs_active = &active, .user_io = &bell,
   };
   assert(vkbase_mali_queue_submit(ctx, &q, NULL, 8, 0) == -EINVAL);
   assert(vkbase_mali_queue_submit(ctx, &q, &word, 7, 0) == -EINVAL);
   assert(vkbase_mali_queue_submit(ctx, &q, &word, q.ring_size, 0) == -EINVAL);
   q.seqno_va++;
   assert(vkbase_mali_queue_submit(ctx, &q, &word, 8, 0) == -EINVAL);
   q.seqno_va--;
   extract = 8;
   assert(vkbase_mali_queue_submit(ctx, &q, &word, 8, 0) == -EIO);
   extract = q.host_insert = UINT64_MAX - 7;
   assert(vkbase_mali_queue_submit(ctx, &q, &word, 8, 0) == -EIO);
   assert(!insert && !bell);
   pthread_mutex_destroy(&dev.status_lock);
   free(ctx);
}

int main(void)
{
   alarm(5);
   invalid_metadata();
   for (int i = NORMAL; i <= ACK_ERROR; ++i)
      exercise(i);
   return 0;
}
