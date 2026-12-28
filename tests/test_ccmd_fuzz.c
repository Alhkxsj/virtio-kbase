/* SPDX-License-Identifier: MIT
 * Offline ccmd boundary, integer-overflow, EVENT_IO, and fast_ring isolation tests.
 * Never opens /dev/mali0 or touches real GPU hardware.
 */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "vkbase_internal.h"

static int ioctl_calls;
static int mem_sync_calls;

int __wrap_ioctl(int fd, unsigned long req, ...)
{
   (void)fd;
   ioctl_calls++;
   if (req == KBASE_IOCTL_MEM_SYNC)
      mem_sync_calls++;
   errno = ENOSYS;
   return -1;
}

static struct vkbase_device dev;
static struct vkbase_context ctx;
static struct {
   struct vkbase_shmem sh;
   uint8_t rsp[4096];
} shbuf;
static _Alignas(4096) uint8_t event_page[4096];
static _Alignas(4096) uint8_t fake_arena[65536];

static void
reset_ctx(void)
{
   memset(&dev, 0, sizeof(dev));
   memset(&ctx, 0, sizeof(ctx));
   memset(&shbuf, 0, sizeof(shbuf));
   memset(event_page, 0, sizeof(event_page));
   ioctl_calls = 0;
   mem_sync_calls = 0;

   pthread_mutex_init(&dev.status_lock, NULL);
   pthread_mutex_init(&dev.dvfs_lock, NULL);
   pthread_mutex_init(&dev.usage_lock, NULL);
   dev.dvfs_sock = -1;
   dev.arena.host_ptr = fake_arena;
   dev.arena.size = sizeof(fake_arena);
   dev.has_ace_lite = true;

   ctx.dev = &dev;
   ctx.ctx_id = 1;
   ctx.mali_fd = -1;
   ctx.event_stop_fd = -1;
   ctx.arena_gpu_va = 0x100000000ull;
   ctx.arena_io_coherent = true;
   pthread_mutex_init(&ctx.lock, NULL);
   assert(vkbase_ctx_set_shmem(&ctx, &shbuf, sizeof(shbuf)) == 0);
}

static void
test_malformed_headers(void)
{
   reset_ctx();
   struct vdrm_ccmd_req bad_short = { .cmd = VKBASE_CCMD_NOP, .len = 4 };
   assert(vkbase_ctx_submit_ccmd(&ctx, &bad_short, sizeof(bad_short), NULL) == -EINVAL);
   assert(vkbase_ctx_failed(&ctx));
   assert(!vkbase_device_failed(&dev));

   reset_ctx();
   struct vdrm_ccmd_req bad_align = { .cmd = VKBASE_CCMD_NOP, .len = 20 };
   uint8_t pad[24] = {0};
   memcpy(pad, &bad_align, sizeof(bad_align));
   assert(vkbase_ctx_submit_ccmd(&ctx, pad, sizeof(pad), NULL) == -EINVAL);

   reset_ctx();
   struct vdrm_ccmd_req bad_cmd = { .cmd = 0xdeadbeefu, .len = sizeof(bad_cmd) };
   assert(vkbase_ctx_submit_ccmd(&ctx, &bad_cmd, sizeof(bad_cmd), NULL) == -EINVAL);
   assert(ioctl_calls == 0);
}

static void
test_bo_alias_overflow(void)
{
   reset_ctx();
   struct vkbase_ccmd_bo_alias_create_req req = {
      .hdr = { .cmd = VKBASE_CCMD_BO_ALIAS_CREATE, .len = sizeof(req) },
      .stride_size = UINT64_MAX & ~4095ull,
      .count = 4,
   };
   shbuf.rsp[0] = 0;
   assert(vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL) == 0);
   struct vkbase_ccmd_bo_alias_create_rsp *rsp = (void *)shbuf.rsp;
   assert(rsp->ret == -EINVAL);
   assert(ioctl_calls == 0);

   /* Zero count and excessive count must also be rejected cleanly */
   req.stride_size = 4096;
   req.count = 0;
   assert(vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL) == 0);
   assert(rsp->ret == -EINVAL);

   req.count = 8;
   assert(vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL) == 0);
   assert(rsp->ret == -EINVAL);

   /* Unaligned stride */
   req.stride_size = 4097;
   req.count = 2;
   assert(vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL) == 0);
   assert(rsp->ret == -EINVAL);
   assert(ioctl_calls == 0);
}

static void
test_csf_submit_and_wait_bounds(void)
{
   reset_ctx();
   struct vkbase_ccmd_csf_submit_req sub = {
      .hdr = { .cmd = VKBASE_CCMD_CSF_SUBMIT, .len = sizeof(sub) },
      .nr_entries = 0,
   };
   assert(vkbase_ctx_submit_ccmd(&ctx, &sub, sizeof(sub), NULL) == -EINVAL);

   reset_ctx();
   sub.nr_entries = VKBASE_MAX_QUEUES + 1;
   assert(vkbase_ctx_submit_ccmd(&ctx, &sub, sizeof(sub), NULL) == -EINVAL);

   /* ASYNC_FENCE queue_wait with target_seqno == 0 must fail cleanly (no underflow) */
   reset_ctx();
   ctx.queues[0].in_use = true;
   ctx.queues[0].id = 1;
   ctx.queues[0].last_target_seqno = 5;
   struct vkbase_ccmd_queue_wait_req wreq = {
      .hdr = { .cmd = VKBASE_CCMD_QUEUE_WAIT, .len = sizeof(wreq) },
      .queue_id = 1,
      .flags = VKBASE_QUEUE_WAIT_FLAG_ASYNC_FENCE,
      .target_seqno = 0,
   };
   int fd = -1;
   assert(vkbase_ctx_submit_ccmd(&ctx, &wreq, sizeof(wreq), &fd) == -EINVAL);
   assert(fd == -1);
   assert(ioctl_calls == 0);
}

static void
test_bo_sync_never_calls_kbase_mem_sync(void)
{
   reset_ctx();
   ctx.bos[1].id = (1u << 13) | 1u;
   ctx.bos[1].kind = VKBASE_BO_ARENA;
   ctx.bos[1].arena_offset = 0;
   ctx.bos[1].size = 8192;

   struct vkbase_ccmd_bo_sync_req req = {
      .hdr = { .cmd = VKBASE_CCMD_BO_SYNC, .len = sizeof(req) },
      .bo_id = ctx.bos[1].id,
      .offset = 0,
      .size = 4096,
      .op = VKBASE_SYNC_TO_DEVICE,
   };
   assert(vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL) == 0);
   struct vkbase_ccmd_bo_sync_rsp *rsp = (void *)shbuf.rsp;
   assert(rsp->ret == 0);
   assert(mem_sync_calls == 0);

   /* Invalid op and out-of-bounds range must return -EINVAL */
   req.op = 99;
   assert(vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL) == 0);
   assert(rsp->ret == -EINVAL);

   req.op = VKBASE_SYNC_FROM_DEVICE;
   req.offset = 8192;
   req.size = 4096;
   assert(vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL) == 0);
   assert(rsp->ret == -EINVAL);
   assert(mem_sync_calls == 0);
}

static void
test_scanout_bind_bounds(void)
{
   reset_ctx();
   ctx.bos[2].id = (1u << 13) | 2u;
   ctx.bos[2].kind = VKBASE_BO_DMA_HEAP;
   ctx.bos[2].size = 4096;
   ctx.bos[2].dmabuf_fd = 99; /* never closed by bind */

   struct vkbase_ccmd_scanout_bind_req req = {
      .hdr = { .cmd = VKBASE_CCMD_SCANOUT_BIND, .len = sizeof(req) },
      .res_id = 10,
      .bo_id = ctx.bos[2].id,
      .width = 0,
      .height = 64,
      .stride = 256,
      .modifier = 0,
   };
   assert(vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL) == 0);
   struct vkbase_ccmd_scanout_bind_rsp *rsp = (void *)shbuf.rsp;
   assert(rsp->ret == -EINVAL);

   /* Linear stride * height > bo->size must be rejected */
   req.width = 64;
   req.height = 64;
   req.stride = 256; /* 16384 > 4096 */
   assert(vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL) == 0);
   assert(rsp->ret == -EINVAL);

   /* Valid linear bind fits within 4096 */
   req.width = 16;
   req.height = 16;
   req.stride = 64; /* 1024 <= 4096 */
   assert(vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL) == 0);
   assert(rsp->ret == 0);
   assert(__atomic_load_n(&dev.dvfs_presents, __ATOMIC_RELAXED) == 1);
}

static void
test_event_io_roundtrip_and_bounds(void)
{
   reset_ctx();
   ctx.bos[3].id = (1u << 13) | 3u;
   ctx.bos[3].kind = VKBASE_BO_GPU_ONLY;
   ctx.bos[3].flags = VKBASE_BO_FLAG_CSF_EVENT;
   ctx.bos[3].cpu_map = event_page;
   ctx.bos[3].size = sizeof(event_page);

   /* Write 2 words at offset 16 */
   struct vkbase_ccmd_event_io_req wreq = {
      .hdr = { .cmd = VKBASE_CCMD_EVENT_IO, .len = sizeof(wreq) },
      .bo_id = ctx.bos[3].id,
      .offset = 16,
      .size = 16,
      .write = 1,
      .words = { 0x1122334455667788ull, 0xdeadbeefcafebabeull },
   };
   assert(vkbase_ctx_submit_ccmd(&ctx, &wreq, sizeof(wreq), NULL) == 0);

   /* Read back and verify exact match */
   struct vkbase_ccmd_event_io_req rreq = {
      .hdr = { .cmd = VKBASE_CCMD_EVENT_IO, .len = sizeof(rreq) },
      .bo_id = ctx.bos[3].id,
      .offset = 16,
      .size = 16,
      .write = 0,
   };
   assert(vkbase_ctx_submit_ccmd(&ctx, &rreq, sizeof(rreq), NULL) == 0);
   struct vkbase_ccmd_event_io_rsp *rrsp = (void *)shbuf.rsp;
   assert(rrsp->words[0] == 0x1122334455667788ull);
   assert(rrsp->words[1] == 0xdeadbeefcafebabeull);

   /* Out-of-bounds offset must fail */
   rreq.offset = sizeof(event_page) - 8;
   rreq.size = 16;
   assert(vkbase_ctx_submit_ccmd(&ctx, &rreq, sizeof(rreq), NULL) == -EINVAL);

   /* Unaligned offset must fail */
   reset_ctx();
   ctx.bos[3].id = (1u << 13) | 3u;
   ctx.bos[3].kind = VKBASE_BO_GPU_ONLY;
   ctx.bos[3].flags = VKBASE_BO_FLAG_CSF_EVENT;
   ctx.bos[3].cpu_map = event_page;
   ctx.bos[3].size = sizeof(event_page);
   rreq.offset = 4;
   rreq.size = 8;
   assert(vkbase_ctx_submit_ccmd(&ctx, &rreq, sizeof(rreq), NULL) == -EINVAL);
}

static void
test_fast_ring_bad_head_tail_isolation(void)
{
   reset_ctx();
   /* Oversized head - tail > VKBASE_FAST_RING_SIZE */
   shbuf.sh.fast_tail = 0;
   shbuf.sh.fast_head = VKBASE_FAST_RING_SIZE + 8u;
   struct vdrm_ccmd_req nop = { .cmd = VKBASE_CCMD_NOP, .len = sizeof(nop) };
   assert(vkbase_ctx_submit_ccmd(&ctx, &nop, sizeof(nop), NULL) == -EPROTO);
   assert(vkbase_ctx_failed(&ctx));
   assert(!vkbase_device_failed(&dev));
   assert(__atomic_load_n(&shbuf.sh.context_status, __ATOMIC_ACQUIRE) == EPROTO);
}

int
main(void)
{
   test_malformed_headers();
   test_bo_alias_overflow();
   test_csf_submit_and_wait_bounds();
   test_bo_sync_never_calls_kbase_mem_sync();
   test_scanout_bind_bounds();
   test_event_io_roundtrip_and_bounds();
   test_fast_ring_bad_head_tail_isolation();
   printf("test_ccmd_fuzz: ALL PASSED\n");
   return 0;
}
