/* SPDX-License-Identifier: MIT */
#include <errno.h>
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

int vdrm_send_req(struct vdrm_device *dev, struct vdrm_ccmd_req *req, bool sync)
{
   assert(dev == &d && sync && req->cmd == VKBASE_CCMD_QUEUE_STATUS);
   ++status_reads;
   rsp.current_seqno = sh.queue_seqno[0];
   return 0;
}

int vdrm_execbuf(struct vdrm_device *dev, struct vdrm_execbuf_params *p)
{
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
   simple_mtx_destroy(&d.rsp_lock);
   puts("PASS");
   return 0;
}
