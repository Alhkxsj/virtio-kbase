/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include "virtio/kbase_virtio.h"
#undef NDEBUG
#include <assert.h>

static struct vkbase_shmem sh;
static struct vkbase_ccmd_queue_status_rsp rsp;
static struct vdrm_device d;
static struct kbase_virtio_dev guest;
static unsigned armed, status_reads;
static int mode;
static uint64_t budget;
static int fence_fd;
static int exported[3];
static unsigned requests, merges;

int __wrap_ioctl(int fd, unsigned long op, ...);

int __wrap_ioctl(int fd, unsigned long op, ...)
{
   assert(op == SYNC_IOC_MERGE);
   va_list ap;
   va_start(ap, op);
   struct sync_merge_data *data = va_arg(ap, struct sync_merge_data *);
   va_end(ap);
   assert(fd == exported[0] && data->fd2 == exported[1]);
   assert(fcntl(fd, F_GETFD) >= 0 && fcntl(data->fd2, F_GETFD) >= 0);
   ++merges;
   if (mode == 5) {
      errno = ENOMEM;
      return -1;
   }
   data->fence = eventfd(0, EFD_CLOEXEC);
   assert(data->fence >= 0);
   return 0;
}

int vdrm_send_req(struct vdrm_device *dev, struct vdrm_ccmd_req *req, bool sync)
{
   assert(dev == &d && sync && req->cmd == VKBASE_CCMD_QUEUE_STATUS);
   ++status_reads;
   rsp.current_seqno = sh.queue_seqno[0];
   return 0;
}

int vdrm_execbuf(struct vdrm_device *dev, struct vdrm_execbuf_params *p)
{
   if (mode >= 4) {
      struct vkbase_ccmd_queue_wait_req *wait = (void *)p->req;
      assert(dev == &d && p->needs_out_fence_fd && requests < 3);
      assert(wait->hdr.cmd == VKBASE_CCMD_QUEUE_WAIT);
      assert(wait->queue_id == p->ring_idx && wait->queue_id <= 2);
      assert(wait->flags == VKBASE_QUEUE_WAIT_FLAG_ASYNC_FENCE && !wait->timeout_ns);
      assert(wait->target_seqno == wait->queue_id + 6);
      if (mode == 7 && requests == 1)
         return 0;
      exported[requests++] = p->fence_fd = eventfd(0, EFD_CLOEXEC);
      assert(p->fence_fd >= 0);
      return mode == 6 && requests == 2 ? -EIO : 0;
   }
   assert(dev == &d && p->needs_out_fence_fd && p->ring_idx == 1);
   struct vkbase_ccmd_queue_wait_req *req = (void *)p->req;
   assert(req->hdr.cmd == VKBASE_CCMD_QUEUE_WAIT && req->target_seqno == 7);
   ++armed;
   budget = req->timeout_ns;
   if (mode == 1) sh.queue_seqno[0] = 7;
   if (mode == 2) ++guest.queue_generation[0];
   if (mode == 3) sh.context_status = EIO;
   fence_fd = p->fence_fd = eventfd(mode != 0, EFD_CLOEXEC);
   assert(fence_fd >= 0);
   return 0;
}

static uint64_t now(void)
{
   struct timespec ts;
   assert(!clock_gettime(CLOCK_MONOTONIC, &ts));
   return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static void export_cases(void)
{
   uint64_t va[] = {0x1000, 0x2000, 0x3000};
   uint64_t targets[] = {7, 8, 9};
   int out;
   sh.context_status = 0;
   assert(!mtx_init(&guest.cache_lock, mtx_plain));
   guest.cache_lock_init = true;
   for (unsigned i = 0; i < 3; ++i)
      guest.queue_seqno_va[i] = va[i];
   sh.queue_seqno[2] = 9;
   for (mode = 4; mode <= 7; ++mode) {
      requests = merges = 0;
      int ret = kbase_virtio_export_sync_file(&guest, va, targets, 3, &out);
      assert(requests == (mode == 7 ? 1 : 2));
      assert(merges == (mode <= 5 ? 1 : 0));
      if (mode == 4) {
         assert(ret == 0 && out >= 0 && fcntl(out, F_GETFD) >= 0);
         assert(!close(out));
      } else {
         assert(ret == -1 && out == -1 && errno == (mode == 5 ? ENOMEM : EIO));
      }
      for (unsigned i = 0; i < requests; ++i)
         assert(fcntl(exported[i], F_GETFD) == -1 && errno == EBADF);
   }
   requests = merges = 0;
   mode = 4;
   sh.queue_seqno[0] = 7;
   assert(!kbase_virtio_export_sync_file(&guest, va, targets, 3, &out));
   assert(requests == 1 && !merges && out == exported[0]);
   assert(!close(out));
   requests = 0;
   va[2] = va[1];
   targets[1] = 5;
   targets[2] = 8;
   assert(!kbase_virtio_export_sync_file(&guest, va, targets, 3, &out));
   assert(requests == 1 && !merges && out == exported[0]);
   assert(!close(out));
   guest.queue_seqno_va[63] = 0x4000;
   assert(kbase_virtio_export_sync_file(&guest, va, targets, 3, &out) == -1);
   assert(errno == ENOTSUP && out == -1 && requests == 1);
   guest.queue_seqno_va[63] = 0;
   va[2] = 0;
   assert(kbase_virtio_export_sync_file(&guest, va, targets, 3, &out) == -1);
   assert(errno == ENOTSUP && out == -1 && requests == 1);
   mtx_destroy(&guest.cache_lock);
}

int main(void)
{
   mtx_t lock;
   assert(!mtx_init(&lock, mtx_plain));
   assert(!mtx_lock(&lock));
   d.shmem = &sh.base;
   d.context_status = &sh.context_status;
   d.rsp_mem = (void *)&rsp;
   d.rsp_mem_len = sizeof(rsp);
   simple_mtx_init(&d.rsp_lock, mtx_plain);
   guest.vdrm = &d;
   guest.caps = VKBASE_CAP_FAST_RING;
   uint64_t cur = 0;
   sh.host_awake = 1;
   assert(kbase_virtio_queue_wait(&guest, 1, 7, 0, &cur, &lock) == -1);
   assert(errno == ETIMEDOUT && !armed && !status_reads);
   sh.host_awake = 0;
   mode = 1;
   int ret = kbase_virtio_queue_wait(&guest, 1, 7, 500000, &cur, &lock);
   printf("parked host ret=%d current=%llu armed=%u\n", ret, (unsigned long long)cur, armed);
   if (ret || cur != 7 || armed != 1) return 1;
   assert(close(fence_fd) == -1 && errno == EBADF);
   assert(!kbase_virtio_queue_wait(&guest, 1, 7, 0, &cur, &lock));
   assert(armed == 1 && !status_reads);
   sh.queue_seqno[0] = 6;
   mode = 0;
   sh.host_awake = 1;
   uint64_t start = now();
   assert(kbase_virtio_queue_wait(&guest, 1, 7, 5000000, &cur, &lock) == -1);
   assert(errno == ETIMEDOUT && now() - start >= 5000000 && cur == 6);
   assert(armed == 1 || (armed == 2 && budget < 5000000 && status_reads == 1));
   sh.host_awake = 0;
   for (mode=2;mode<=3;mode++) {
      assert(kbase_virtio_queue_wait(&guest, 1, 7, 20000000, &cur, &lock) == -1);
      assert(errno == (mode == 2 ? ECANCELED : EIO));
      assert(close(fence_fd) == -1 && errno == EBADF);
   }
   assert(!mtx_unlock(&lock));
   mtx_destroy(&lock);
   export_cases();
   simple_mtx_destroy(&d.rsp_lock);
   puts("PASS");
   return 0;
}
