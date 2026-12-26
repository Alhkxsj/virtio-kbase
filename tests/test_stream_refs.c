/* SPDX-License-Identifier: MIT
 * Pure offline decoder test. Link only the Mesa encoders and parser.
 * The archived addresses are opaque integers and never dereferenced.
 */
#undef NDEBUG
#include <assert.h>
#include "panvk_kbase_csf_encode.h"
#include "vkbase_submit.c"

static struct vkbase_device dev;
static struct vkbase_context ctx;
static struct vkbase_queue q;

static void test_encoder(unsigned arch, bool (*encode)(
   const struct panvk_kbase_csf_encode_info *, uint64_t *, uint32_t, uint32_t *))
{
   struct panvk_kbase_csf_stream batch[] = {{0x300000, 65528}, {0x310000, 160}};
   struct panvk_kbase_timeline_wait wait = {0x500000, UINT64_MAX};
   struct panvk_kbase_timeline_signal signal = {
      .address = 0x500010, .value = UINT64_MAX, .add_value = UINT64_MAX,
   };
   struct panvk_kbase_csf_encode_info info = {
      .register_count = 128, .unpreserved_count = 4, .scoreboard_count = 8,
      .ls_slot = 0, .flush_slot = 2, .deferred_slot = 1, .iterator_slot = 3,
      .iterator_mask = 0xf8, .context_register = 0, .resource_mask = 1,
      .context_address = 0x100000, .heap_address = 0x200000,
      .streams = batch, .stream_count = 2, .flush_id = 17,
      .seqno_address = 0x400000, .timeline_waits = &wait, .timeline_wait_count = 1,
      .timeline_signals = &signal, .timeline_signal_count = 1,
      .post_clean_timeline_l2 = true,
   };
   uint64_t data[512];
   struct ring_write w = { .data = (const uint8_t *)data, .q = &q };
   q.seqno_va = info.seqno_address;
   dev.arena.size = 131072;
   ctx.arena_gpu_va = batch[0].address;
   ctx.heaps[0] = (struct vkbase_heap){ .in_use = true, .gpu_heap_va = info.heap_address };
   ctx.arena_res[0] = (struct vkbase_arena_res){true, 1, 0, 65536};
   ctx.arena_res[1] = (struct vkbase_arena_res){true, 2, 65536, 65536};
   assert(encode(&info, data, sizeof(data), &w.size));
   assert(!validate_stream_refs(&ctx, &w));
   ctx.arena_res[0].size = 65520;
   assert(validate_stream_refs(&ctx, &w) == -EFAULT);
   ctx.arena_res[0].size = 65536;
   ctx.arena_res[1].in_use = false;
   assert(validate_stream_refs(&ctx, &w) == -EFAULT);
   ctx.arena_res[1].in_use = true;
   ctx.heaps[0].in_use = false;
   assert(validate_stream_refs(&ctx, &w) == -ENOENT);
   ctx.heaps[0].in_use = true;
   q.seqno_va += 4096;
   assert(validate_stream_refs(&ctx, &w) == -EINVAL);
   q.seqno_va = info.seqno_address;
   info.heap_address = 0;
   info.probe_address = 0x620000;
   info.probe_value = 0x1122334455667788ull;
   assert(encode(&info, data, sizeof(data), &w.size));
   ctx.bos[0].kind = VKBASE_BO_NONE;
   assert(validate_stream_refs(&ctx, &w) == -EFAULT);
   ctx.bos[0] = (struct vkbase_bo){.kind = VKBASE_BO_ALIAS, .gpu_va = 0x610000, .size = 131072};
   assert(!validate_stream_refs(&ctx, &w));
   printf("PanVK v%u encoder: multi-call, timeline, alias and rejected references passed\n", arch);
}

int main(void)
{
   ctx.dev = &dev;
   test_encoder(10, panvk_v10_kbase_csf_encode);
   test_encoder(11, panvk_v11_kbase_csf_encode);
   test_encoder(12, panvk_v12_kbase_csf_encode);
   test_encoder(13, panvk_v13_kbase_csf_encode);
   test_encoder(14, panvk_v14_kbase_csf_encode);
   uint64_t data[24], table[53];
   assert(fread(table, sizeof(table), 1, stdin) == 1);
   ctx.arena_gpu_va = table[0];
   dev.arena.size = table[52] - table[0] + 65536;
   for (unsigned i = 0; i < 53; ++i)
      ctx.arena_res[i] = (struct vkbase_arena_res){true, i+1, table[i]-table[0], 65536};
   for (unsigned j = 0; j < 277; ++j) {
      unsigned n;
      assert(fread(&n, sizeof(n), 1, stdin) == 1 && (n == 20 || n == 23 || n == 24));
      assert(fread(data, 8, n, stdin) == n);
      if (!j) {
         ctx.heaps[0].gpu_heap_va = data[7] & ((1ull<<48)-1);
         q.seqno_va = data[n-4] & ((1ull<<48)-1);
      }
      struct ring_write w = {.q = &q, .size = n*8, .data = (const uint8_t *)data};
      assert(!validate_stream_refs(&ctx, &w));
      w.size -= 8;
      assert(validate_stream_refs(&ctx, &w) == -EINVAL);
   }
   puts("08:25:50: 277 archived packets consistent with simulated 64 KiB slots, 277 truncated tails rejected");
}
