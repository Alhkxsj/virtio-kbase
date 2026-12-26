/* SPDX-License-Identifier: MIT
 * Memory-backed fake queues. No devices, no GPU commands, no QEMU.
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

static struct vkbase_device dev;
static struct vkbase_context ctx, other;
static struct {
   struct vkbase_shmem sh;
   uint8_t rsp[4096];
} mem[2];
static uint64_t insert[2], extract[2], seqno[2][2];
static uint32_t active[2], bell[2];
static uint8_t ring[2][65536], data[512];
static int kicks, imports, releases, mode;

int __wrap_open(const char *path, int flags, ...)
{
   (void)path; (void)flags;
   abort();
}

int __wrap_ioctl(int fd, unsigned long req, ...)
{
   assert(fd == -1);
   va_list ap;
   va_start(ap, req);
   if (req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_35) {
      union kbase_ioctl_cs_queue_group_create_1_35 *g =
         va_arg(ap, union kbase_ioctl_cs_queue_group_create_1_35 *);
      va_end(ap);
      assert(sizeof(*g) == 112 && offsetof(union kbase_ioctl_cs_queue_group_create_1_35, in.dvs_buf) == 32);
      assert(g->in.csi_handlers == BASE_CSF_TILER_OOM_EXCEPTION_FLAG);
      assert(g->in.dvs_buf == 0x90000006 && g->in.cs_min == 3);
      assert(!g->in.neural_mask && !g->in.neural_max);
      g->out.group_handle = 4;
      g->out.group_uid = 15;
      return 0;
   }
   if (req == KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18) {
      union kbase_ioctl_cs_queue_group_create_1_18 *g =
         va_arg(ap, union kbase_ioctl_cs_queue_group_create_1_18 *);
      va_end(ap);
      if (mode == 7) {
         errno = ENOTTY;
         return -1;
      }
      assert(g->in.csi_handlers == BASE_CSF_TILER_OOM_EXCEPTION_FLAG);
      assert(g->in.dvs_buf == (mode == 8 ? 0 : 0x90000006));
      g->out.group_handle = 2;
      g->out.group_uid = 13;
      return 0;
   }
   if (req == KBASE_IOCTL_MEM_EXEC_INIT || req == KBASE_IOCTL_MEM_JIT_INIT) {
      va_end(ap);
      if (mode == 5) {
         assert(req == KBASE_IOCTL_MEM_EXEC_INIT);
         errno = ENOMEM;
         return -1;
      }
      if (mode == 6 && req == KBASE_IOCTL_MEM_JIT_INIT) {
         errno = EINVAL;
         return -1;
      }
      return 0;
   }
   if (req == KBASE_IOCTL_CS_TILER_HEAP_TERM || req == KBASE_IOCTL_CS_EVENT_SIGNAL) {
      va_end(ap);
      errno = EIO;
      return -1;
   }
   if (req == KBASE_IOCTL_CS_QUEUE_KICK) {
      assert(insert[0] && insert[1]);
      kicks++;
      va_end(ap);
      if (mode == 4) {
         errno = EIO;
         return -1;
      }
      return 0;
   }
   if (req == KBASE_IOCTL_MEM_ALLOC_EX) {
      union kbase_ioctl_mem_alloc_ex *alloc = va_arg(ap, union kbase_ioctl_mem_alloc_ex *);
      va_end(ap);
      assert(alloc->in.flags & BASE_MEM_CSF_EVENT);
      alloc->out.flags = alloc->in.flags & ~BASE_MEM_CSF_EVENT;
      alloc->out.gpu_va = 0x80000000;
      return 0;
   }
   if (req == KBASE_IOCTL_MEM_IMPORT) {
      union kbase_ioctl_mem_import *imp = va_arg(ap, union kbase_ioctl_mem_import *);
      va_end(ap);
      assert(imp->in.flags & BASE_MEM_COHERENT_SYSTEM_REQUIRED);
      assert(imp->in.flags & BASE_MEM_COHERENT_SYSTEM);
      imports++;
      if (mode == 1) {
         errno = ENOMEM;
         return -1;
      }
      imp->out.flags = mode == 2 ? BASE_MEM_COHERENT_LOCAL : BASE_MEM_COHERENT_SYSTEM;
      imp->out.va_pages = mode == 3 ? 2 : 1;
      imp->out.gpu_va = 0x80000000;
      return 0;
   }
   va_end(ap);
   assert(req == KBASE_IOCTL_MEM_FREE);
   releases++;
   return 0;
}

static void check_import(void)
{
   uint64_t va, flags;
   void *map;
   bool coherent;
   void *ptr = aligned_alloc(4096, 4096);
   assert(ptr);
   assert(vkbase_mali_import_arena(-1,ptr,4096,false,&va,&map,&flags,&coherent) == -EOPNOTSUPP);
   assert(imports == 0);
   for (mode = 0; mode < 4; mode++) {
      int rc = vkbase_mali_import_arena(-1,ptr,4096,true,&va,&map,&flags,&coherent);
      if (!mode)
         assert(!rc && va == 0x80000000 && !map && coherent);
      else
         assert(rc == (mode == 1 ? -ENOMEM : -EOPNOTSUPP));
   }
   assert(imports == 4 && releases == 2);
   bool need_free;
   const uint64_t flags_in = BASE_MEM_SAME_VA | BASE_MEM_COHERENT_SYSTEM | BASE_MEM_CSF_EVENT;
   assert(vkbase_mali_alloc_bo(-1,4096,flags_in,true,&va,&map,&need_free) == -EFAULT);
   assert(releases == 3);
   mode = 0;
   free(ptr);
}

static void setup(unsigned size)
{
   for (int i = 0; i < 2; ++i) {
      ctx.queues[i] = (struct vkbase_queue){
         .in_use = true, .id = i+1, .ring_size = size, .ring_map = ring[i],
         .seqno_map = seqno[i], .ring_io_coherent = true, .seqno_io_coherent = true,
         .ring_va = 0x80000000ull + 0x20000*i, .seqno_va = 0x80010000ull + 0x20000*i,
         .cs_insert = insert+i, .cs_extract = extract+i, .cs_active = active+i,
         .user_io = bell+i,
      };
      insert[i] = extract[i] = seqno[i][0] = seqno[i][1] = bell[i] = 0;
      active[i] = 1;
      memset(ring[i], 0xcc, sizeof(ring[i]));
   }
   ctx.active_queue_mask = 0x3ull;
}

static void wraps(unsigned size)
{
   setup(size);
   struct vkbase_queue *q = &ctx.queues[0];
   for (unsigned i = 1; i <= 10000; ++i) {
      unsigned len = i % 3 == 0 ? 160 : i % 3 == 1 ? 184 : (i % 64 + 1)*8;
      unsigned padded = (len + 63) & ~63u;
      unsigned pos = insert[0] % size;
      unsigned tail = size - pos;
      uint64_t before = insert[0];
      extract[0] = before;
      assert(!vkbase_mali_queue_submit(&ctx, q, data, len, i));
      assert(bell[0] == 1 && !(insert[0] & 63));
      assert(insert[0] == before + padded + (tail < padded ? tail : 0));
      if (tail < padded) {
         while (pos < size)
            assert(ring[0][pos++] == 0);
         pos = 0;
      }
      assert(!memcmp(ring[0] + pos, data, len));
      for (unsigned j = len; j < padded; ++j)
         assert(!ring[0][pos+j]);
   }
}

static void batches(void)
{
   setup(65536);
   struct {
      struct vkbase_ccmd_csf_submit_req req;
      struct vkbase_csf_submit_entry e[2];
      uint8_t payload[344];
   } pkt = {
      .req = { .hdr = { .cmd = VKBASE_CCMD_CSF_SUBMIT, .seqno = 7, .len = sizeof(pkt) },
               .nr_entries = 2, .flags = VKBASE_SUBMIT_FLAG_ACK },
      .e = {{.queue_id = 1, .cmd_size = 160, .target_seqno = 1},
            {.queue_id = 2, .cmd_offset = 160, .cmd_size = 184, .target_seqno = 1}},
   };
   pkt.e[1].queue_id = 1;
   assert(vkbase_mali_submit_batch(&ctx, pkt.e, 2, data, sizeof(data)) == -EINVAL);
   pkt.e[1].queue_id = 2;
   pkt.e[1].target_seqno = 2;
   assert(vkbase_mali_submit_batch(&ctx, pkt.e, 2, data, sizeof(data)) == -EINVAL);
   pkt.e[1].target_seqno = 1;
   assert(vkbase_mali_submit_batch(&ctx, pkt.e, 2, data, 343) == -EINVAL);
   assert(!insert[0] && !bell[0] && !insert[1] && !bell[1]);
   insert[1] = ctx.queues[1].host_insert = 65536 - 4096;
   assert(!vkbase_ctx_submit_ccmd(&ctx, &pkt, sizeof(pkt), NULL));
   struct vkbase_ccmd_csf_submit_rsp *rsp = (void *)mem[0].rsp;
   assert(rsp->ret == -EAGAIN && mem[0].sh.base.seqno == 7);
   assert(!insert[0] && !bell[0] && !bell[1] && !vkbase_device_failed(&dev));
   extract[1] = insert[1];
   active[0] = active[1] = 0;
   pkt.req.hdr.seqno++;
   assert(!vkbase_ctx_submit_ccmd(&ctx, &pkt, sizeof(pkt), NULL));
   assert(!rsp->ret && kicks == 2 && insert[0] == 192 && mem[0].sh.base.seqno == 8);
   pkt.req.flags = 0;
   pkt.e[0].target_seqno = pkt.e[1].target_seqno = 2;
   rsp->ret = 1234;
   assert(!vkbase_ctx_submit_ccmd(&ctx, &pkt, sizeof(pkt), NULL));
   assert(rsp->ret == 1234);
}

static void fast_batches(void)
{
   struct vkbase_shmem *sh = &mem[0].sh;
   struct vdrm_ccmd_req nop = { .cmd = VKBASE_CCMD_NOP, .len = sizeof(nop) };
   struct {
      struct vkbase_fast_submit_hdr hdr;
      struct vkbase_csf_submit_entry entries[2];
      uint8_t bytes[160];
   } pkt = {
      .hdr = { .total_len = sizeof(pkt), .nr_entries = 2 },
      .entries = { { .queue_id = 1, .cmd_size = 80 },
                   { .queue_id = 2, .cmd_offset = 80, .cmd_size = 80 } },
   };

   /* Cross both the shared ring's uint32_t wrap and the GPU ring end. */
   setup(32768);
   sh->fast_head = sh->fast_tail = UINT32_MAX - 7;
   memset(sh->fast_ring + VKBASE_FAST_RING_SIZE - 8, 0, 8);
   for (unsigned i = 0; i < 2; i++) {
      active[i] = 0;
      insert[i] = extract[i] = ctx.queues[i].host_insert = 32768 - 192;
   }
   for (unsigned n = 1; n <= 3; n++) {
      pkt.entries[0].target_seqno = pkt.entries[1].target_seqno = n;
      pkt.bytes[0] = n;
      pkt.bytes[80] = n + 8;
      memcpy(sh->fast_ring + (n - 1) * sizeof(pkt), &pkt, sizeof(pkt));
   }
   sh->fast_head = 3 * sizeof(pkt);
   int before = kicks;
   uint64_t submits = dev.dvfs_submits;
   assert(!vkbase_ctx_submit_ccmd(&ctx, &nop, sizeof(nop), NULL));
   assert(sh->fast_tail == sh->fast_head && kicks == before + 2);
   assert(dev.dvfs_submits == submits + 3);
   for (unsigned i = 0; i < 2; i++) {
      assert(ctx.queues[i].last_target_seqno == 3 && insert[i] == 32768 + 256);
      assert(ring[i][32768 - 192] == 1 + i * 8);
      for (unsigned j = 32768 - 112; j < 32768; j++)
         assert(ring[i][j] == 0);
      assert(ring[i][0] == 2 + i * 8 && ring[i][128] == 3 + i * 8);
   }

   /* One full queue limits the whole second row. Never partially publish it. */
   setup(32768);
   insert[1] = ctx.queues[1].host_insert = 32768 - VKBASE_PAGE_SIZE - 128;
   sh->fast_tail = 0;
   sh->fast_head = 2 * sizeof(pkt);
   assert(vkbase_ctx_submit_ccmd(&ctx, &nop, sizeof(nop), NULL) == -EAGAIN);
   assert(sh->fast_tail == sizeof(pkt) && insert[0] == 128);
   assert(!vkbase_ctx_failed(&ctx));
   extract[1] = insert[1];
   assert(!vkbase_ctx_submit_ccmd(&ctx, &nop, sizeof(nop), NULL));
   assert(insert[0] == 256 && sh->fast_tail == sh->fast_head);

   /* Reordered queues start a separate publication, preserving each
    * packet's payload offsets and the per-queue target sequence. */
   setup(32768);
   sh->fast_tail = 0;
   active[0] = active[1] = 0;
   pkt.entries[0].queue_id = 2;
   pkt.entries[1].queue_id = 1;
   pkt.entries[0].target_seqno = pkt.entries[1].target_seqno = 2;
   memcpy(sh->fast_ring + sizeof(pkt), &pkt, sizeof(pkt));
   before = kicks;
   assert(!vkbase_ctx_submit_ccmd(&ctx, &nop, sizeof(nop), NULL));
   assert(kicks == before + 4 && sh->fast_tail == sh->fast_head);
   assert(ring[0][128] == pkt.bytes[80] && ring[1][128] == pkt.bytes[0]);
   pkt.entries[0].queue_id = 1;
   pkt.entries[1].queue_id = 2;

   /* A bad target in the second row must not advance either queue. */
   setup(32768);
   sh->fast_tail = 0;
   pkt.entries[0].target_seqno = 2;
   pkt.entries[1].target_seqno = 4;
   memcpy(sh->fast_ring + sizeof(pkt), &pkt, sizeof(pkt));
   assert(vkbase_ctx_submit_ccmd(&ctx, &nop, sizeof(nop), NULL) == -EINVAL);
   assert(sh->fast_tail == sizeof(pkt) && insert[0] == 128 && insert[1] == 128);
   assert(vkbase_ctx_failed(&ctx) && !vkbase_device_failed(&dev));
   ctx.failed = false;
   sh->context_status = 0;
   sh->fast_head = sh->fast_tail = 0;
}

static void bad_completion(int kind)
{
   setup(65536);
   struct vkbase_ccmd_queue_status_req query = {
      .hdr = { .cmd = VKBASE_CCMD_QUEUE_STATUS, .len = sizeof(query), .seqno = 13 },
      .queue_id = 1
   };
   memset(mem[0].rsp,0,sizeof(mem[0].rsp));
   ctx.queues[0].last_target_seqno = 2;
   seqno[0][0] = 1;
   assert(!vkbase_ctx_submit_ccmd(&ctx, &query, sizeof(query), NULL));
   assert(mem[0].sh.queue_seqno[0] == 1);
   const struct vkbase_ccmd_queue_status_rsp *status = (void *)mem[0].rsp;
   assert(status->latest_flush == 0 && mem[0].sh.latest_flush == 0);
   query.hdr.seqno++;
   seqno[0][0] = kind == 0 ? 2 : kind == 1 ? 3 : 0;
   seqno[0][1] = kind == 0;
   assert(vkbase_ctx_submit_ccmd(&ctx, &query, sizeof(query), NULL) == -EIO);
   assert(mem[0].sh.context_status == EIO && mem[1].sh.context_status == 0);
   assert(mem[0].sh.base.seqno == 13 && mem[0].sh.queue_seqno[0] == 1);
}

static void check_dvs(void)
{
   struct vkbase_ccmd_csg_create_req req = {
      .hdr = {.cmd = VKBASE_CCMD_CSG_CREATE, .len = sizeof(req)},
      .cs_min = 3, .csi_handlers = BASE_CSF_TILER_OOM_EXCEPTION_FLAG,
   };
   uint8_t handle;
   uint32_t uid;
   mode = 8;
   assert(vkbase_mali_csg_create(-1, 1, 11, &req, &handle, &uid) == -ENOTSUP);
   assert(!vkbase_mali_csg_create(-1, 1, 12, &req, &handle, &uid));
   req.dvs_buf = 0x90000006;
   assert(vkbase_mali_csg_create(-1, 1, 18, &req, &handle, &uid) == -ENOTSUP);
   mode = 7;
   assert(vkbase_mali_csg_create(-1, 1, 19, &req, &handle, &uid) == -ENOTSUP);
   mode = 0;
   dev.uapi_major = 1;
   assert(!vkbase_mali_csg_create(-1, 1, 19, &req, &handle, &uid));
   assert(handle == 2 && uid == 13);
   dev.uapi_minor = 30;
   dev.shader_present = 9;
   struct vkbase_ccmd_csg_create_rsp *rsp = (void *)mem[0].rsp;
   memset(rsp, 0, sizeof(*rsp));
   ctx.bos[1] = (struct vkbase_bo){.kind = VKBASE_BO_GPU_ONLY, .id = 1,
                                  .gpu_va = 0x90000000, .size = 24 * 4096};
   assert(!vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL));
   assert(rsp->ret == -EFAULT);
   ctx.bos[1].size += 4096;
   ctx.bos[1].flags = VKBASE_BO_FLAG_GPU_RO;
   assert(!vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL));
   assert(rsp->ret == -EFAULT);
   ctx.bos[1].flags = 0;
   assert(!vkbase_ctx_submit_ccmd(&ctx, &req, sizeof(req), NULL));
   assert(!rsp->ret && rsp->group_uid == 15 && ctx.csgs[0].dvs_bo_id == 1);
   struct vkbase_ccmd_bo_free_req drop = {
      .hdr = {.cmd = VKBASE_CCMD_BO_FREE, .len = sizeof(drop)}, .bo_id = 1,
   };
   assert(vkbase_ctx_submit_ccmd(&ctx, &drop, sizeof(drop), NULL) == -EBUSY);
   assert(vkbase_ctx_failed(&ctx) && !vkbase_device_failed(&dev) &&
          ctx.bos[1].kind == VKBASE_BO_GPU_ONLY);
   ctx.csgs[0].in_use = false;
   ctx.bos[1].kind = VKBASE_BO_NONE;
   ctx.failed = false;
   dev.submission_stopped = false;
   mem[0].sh.context_status = mem[1].sh.context_status = 0;
   memset(mem[0].rsp, 0, sizeof(mem[0].rsp));
}

static void test_usage(void)
{
   struct vkbase_gpu_usage usage = {0};
   assert(!vkbase_usage_busy_ns(&usage, 100));
   vkbase_usage_transition(&usage, true, 100);
   vkbase_usage_transition(&usage, true, 140);
   assert(vkbase_usage_busy_ns(&usage, 170) == 70);
   vkbase_usage_transition(&usage, false, 200);
   assert(vkbase_usage_busy_ns(&usage, 260) == 160);
   vkbase_usage_transition(&usage, false, 300);
   assert(vkbase_usage_busy_ns(&usage, 400) == 200);
   vkbase_usage_transition(&usage, true, 420);
   assert(vkbase_usage_busy_ns(&usage, 450) == 230);
   vkbase_usage_transition(&usage, false, 500);
   assert(!usage.active && usage.start_ns == 100 && usage.busy_ns == 280);
}

int main(void)
{
   test_usage();
   alarm(6);
   assert(!pthread_mutex_init(&dev.status_lock, NULL));
   assert(!pthread_mutex_init(&dev.dvfs_lock, NULL));
   assert(!pthread_mutex_init(&dev.usage_lock, NULL));
   dev.dvfs_sock = -1;
   dev.dvfs_last_send_ns = UINT64_MAX;
   ctx.dev = other.dev = &dev;
   ctx.mali_fd = -1;
   assert(!pthread_mutex_init(&ctx.lock, NULL));
   assert(!pthread_mutex_init(&other.lock, NULL));
   mem[0].sh.latest_flush = 0x12345678;
   assert(!vkbase_ctx_set_shmem(&ctx, &mem[0],sizeof(mem[0])));
   assert(mem[0].sh.latest_flush == 0);
   assert(!vkbase_ctx_set_shmem(&other, &mem[1],sizeof(mem[1])));
   memset(data,0x5a,sizeof(data));
   struct vkbase_ccmd_get_props_req gp = {
      .hdr = {.cmd = VKBASE_CCMD_GET_PROPS, .len = sizeof(gp)},
   };
   struct vkbase_ccmd_get_props_rsp *props = (void *)mem[0].rsp;
   dev.caps = VKBASE_REQUIRED_CAPS;
   ctx.arena_io_coherent = true;
   assert(!vkbase_ctx_submit_ccmd(&ctx, &gp, sizeof(gp), NULL));
   assert(props->ret == -EPROTONOSUPPORT);
   gp.guest_caps = VKBASE_REQUIRED_CAPS;
   assert(!vkbase_ctx_submit_ccmd(&ctx, &gp, sizeof(gp), NULL));
   assert(!props->ret);
   ctx.arena_io_coherent = false;
   assert(!vkbase_ctx_submit_ccmd(&ctx, &gp, sizeof(gp), NULL));
   assert(props->ret == -EPROTONOSUPPORT);
   ctx.arena_io_coherent = true;
   mode = 5;
   assert(vkbase_mali_init_zones(-1) == -ENOMEM);
   mode = 6;
   assert(vkbase_mali_init_zones(-1) == -EINVAL);
   mode = 0;
   assert(!vkbase_mali_init_zones(-1));
   check_import();
   check_dvs();
   puts("DVS 1.11/12/18/19/30, sparse core span, fallback and lifetime passed");
   wraps(32768);
   wraps(65536);
   batches();
   fast_batches();
   setup(65536);
   ctx.queues[0].last_target_seqno = 1;
   assert(vkbase_ctx_drain_until(&ctx, 0) == -ETIMEDOUT);
   assert(vkbase_ctx_sync_arena_to_cpu(&ctx, 0, 0) == -ETIMEDOUT);
   assert(!vkbase_device_failed(&dev));
   seqno[0][0] = 1;
   assert(!vkbase_ctx_drain_until(&ctx, 0));
   assert(mem[0].sh.queue_seqno[0] == 1);
   assert(vkbase_ctx_sync_arena_to_cpu(&ctx, UINT64_MAX, 1) == -EINVAL);
   seqno[0][1] = 1;
   assert(vkbase_ctx_drain_until(&ctx, 0) == -EIO);
   assert(vkbase_ctx_failed(&ctx) && !vkbase_device_failed(&dev));
   ctx.failed = false;
   dev.submission_stopped = false;
   mem[0].sh.context_status = mem[1].sh.context_status = 0;
   for (int kind = 0; kind < 3; kind++) {
      bad_completion(kind);
      ctx.failed = false;
      dev.submission_stopped = false;
      mem[0].sh.context_status = mem[1].sh.context_status = 0;
   }
   struct vkbase_ccmd_heap_destroy_req heap = {
      .hdr = { .cmd = VKBASE_CCMD_HEAP_DESTROY, .len = sizeof(heap) }, .heap_id = 1,
   };
   ctx.heaps[0].in_use = true;
   assert(vkbase_ctx_submit_ccmd(&ctx,&heap,sizeof(heap),NULL) == -EIO);
   assert(ctx.heaps[0].in_use && mem[0].sh.context_status == EIO && mem[1].sh.context_status == 0);
   ctx.failed = false;
   dev.submission_stopped = false;
   mem[0].sh.context_status = mem[1].sh.context_status = 0;
   struct vkbase_ccmd_event_signal_req evt = {
      .hdr = { .cmd = VKBASE_CCMD_EVENT_SIGNAL, .len = sizeof(evt) },
   };
   assert(vkbase_ctx_submit_ccmd(&ctx,&evt,sizeof(evt),NULL) == -EIO);
   assert(mem[0].sh.context_status == EIO && mem[1].sh.context_status == 0);
   ctx.failed = false;
   dev.submission_stopped = false;
   mem[0].sh.context_status = mem[1].sh.context_status = 0;
   setup(65536);
   ctx.queues[0].last_target_seqno = 2;
   insert[1] = 192;
   active[0] = 0;
   mode = 4;
   assert(vkbase_mali_queue_submit(&ctx,&ctx.queues[0],data,160,3) == -EIO);
   assert(mem[0].sh.context_status == EIO && mem[1].sh.context_status == 0);
   assert(vkbase_mali_queue_submit(&ctx,&ctx.queues[0],data,160,4) == -EIO);
   /* Device-wide failure propagates to all mapped contexts */
   vkbase_device_fail(&dev, "test device stop");
   assert(vkbase_device_failed(&dev) && mem[1].sh.context_status == EIO);
   vkbase_ctx_clear_shmem(&other,&mem[1]);
   assert(dev.mapped == &ctx && !other.shmem_ptr);
   vkbase_ctx_clear_shmem(&ctx,NULL);
   assert(!dev.mapped);
   pthread_mutex_destroy(&ctx.lock);
   pthread_mutex_destroy(&other.lock);
   pthread_mutex_destroy(&dev.status_lock);
   pthread_mutex_destroy(&dev.usage_lock);
   pthread_mutex_destroy(&dev.dvfs_lock);
   return 0;
}
