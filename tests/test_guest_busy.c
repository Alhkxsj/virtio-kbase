/* SPDX-License-Identifier: MIT */
#include "kbase_csf.c"
#undef NDEBUG
#include <assert.h>
static struct kbase_virtio_dev guest;
struct kbase_virtio_dev *kbase_kmod_dev_virtio(const struct pan_kmod_dev *dev)
{
   (void)dev;
   return &guest;
}
int main(void)
{
   struct vkbase_shmem mem = {0};
   struct vdrm_device d = {.shmem = &mem.base, .context_status = &mem.context_status};
   guest.vdrm = &d;
   struct kbase_csf_context ctx = {0};
   assert(mtx_init(&ctx.lock, mtx_plain) == thrd_success);
   struct kbase_csf_queue q = {.ctx = &ctx, .virtio_queue_id = 1};
   atomic_init(&q.published_target, 0);
   assert(!kbase_csf_queue_is_busy(&q));
   atomic_store(&q.published_target,277);
   mem.queue_seqno[0] = 276;
   if (!kbase_csf_queue_is_busy(&q)) {
      puts("FAIL: target 277 misreported idle at 276");
      return 1;
   }
   mem.queue_seqno[0] = 277;
   assert(!kbase_csf_queue_is_busy(&q));
   mem.context_status = EIO;
   assert(kbase_csf_queue_is_busy(&q));
   puts("Mesa: idle / delayed subqueue / confirmed completion / device lost passed");
   return 0;
}
