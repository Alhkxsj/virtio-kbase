/* SPDX-License-Identifier: MIT
 * Match Mesa queue_prepare_locked / publish_locked. No queue in a batch
 * becomes visible before all queues have space and their data is ready.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "vkbase_internal.h"

struct ring_write {
   struct vkbase_queue *q;
   const uint8_t *data;
   uint32_t pos, wrap, size, padded;
   uint64_t next, target, extract;
   bool rang;
};

static int
plan_write(struct ring_write *w, struct vkbase_queue *q,
           const void *data, uint32_t size, uint64_t target,
           const struct ring_write *prev)
{
   if (!q || !q->in_use || !q->ring_map || !q->seqno_map || !q->cs_insert ||
       !q->cs_extract || !q->cs_active || !q->user_io ||
       q->ring_size < 32768 || q->ring_size > 65536 ||
       (q->ring_size & (q->ring_size - 1)) ||
       ((q->ring_va | q->seqno_va) & (VKBASE_PAGE_SIZE - 1)) ||
       q->ring_va < BASE_MEM_FIRST_FREE_ADDRESS ||
       q->seqno_va < BASE_MEM_FIRST_FREE_ADDRESS ||
       !data || !size || (size & 7) || size > q->ring_size - VKBASE_PAGE_SIZE)
      return -EINVAL;
   uint64_t insert = prev ? prev->next : q->host_insert;
   uint64_t last = prev ? prev->target : q->last_target_seqno;
   if (insert & 63)
      return -EIO;

   /* MTK r49p1 MMU fault dump advances 64 bytes until start == stop.
    * An unaligned CS_INSERT can make that loop hold kctx->csf.lock forever. */
   uint32_t pos = insert & (q->ring_size - 1);
   uint32_t padded = (size + 63u) & ~63u;
   uint32_t wrap = padded > q->ring_size - pos ? q->ring_size - pos : 0;
   uint64_t bytes = wrap + padded;
   if (insert > UINT64_MAX - bytes)
      return -EIO;
   if (bytes + VKBASE_PAGE_SIZE > q->ring_size)
      return -E2BIG;

   uint64_t extract;
   if (prev) {
      /* Only combine packets that fit now. Never hold up earlier work
       * waiting for the GPU to make space for a later packet. */
      extract = prev->extract;
      if (insert + bytes - extract > q->ring_size - VKBASE_PAGE_SIZE)
         return -EAGAIN;
   } else {
      if (__atomic_load_n(q->cs_insert, __ATOMIC_ACQUIRE) != insert)
         return -EIO;
      extract = __atomic_load_n(q->cs_extract, __ATOMIC_ACQUIRE);
      if ((extract & 7) || extract > insert || insert - extract > q->ring_size)
         return -EIO;
   }
   if (!target || target != last + 1)
      return -EINVAL;
   *w = (struct ring_write){ .q = q, .data = data, .size = size, .pos = pos,
      .padded = padded, .wrap = wrap, .next = insert + bytes, .extract = extract,
      .target = target };
   return 0;
}

/* PanVK emits direct calls into mapped command-pool or init-stream BOs.
 * Check the entire range inside one live mapping, not just the Arena. */
static bool
stream_mapped(struct vkbase_context *ctx, uint64_t va, uint32_t size)
{
   if (!ctx->arena_gpu_va || va < ctx->arena_gpu_va || !size ||
       ((va | size) & 7))
      return false;
   uint64_t offset = va - ctx->arena_gpu_va;
   if (offset > ctx->dev->arena.size || size > ctx->dev->arena.size - offset)
      return false;

   /* O(1) MRU cache hit for active command-pool / init-stream BOs */
   uint32_t limit = ctx->arena_res_high_water;
   for (unsigned m = 0; m < 4; m++) {
      uint32_t idx = ctx->arena_res_mru[m];
      if (idx < limit) {
         const struct vkbase_arena_res *res = &ctx->arena_res[idx];
         if (res->in_use && offset >= res->arena_offset && size <= res->size &&
             offset - res->arena_offset <= res->size - size)
            return true;
      }
   }

   for (unsigned i = 0; i < limit; i++) {
      const struct vkbase_arena_res *res = &ctx->arena_res[i];
      if (res->in_use && offset >= res->arena_offset && size <= res->size &&
          offset - res->arena_offset <= res->size - size) {
         ctx->arena_res_mru[3] = ctx->arena_res_mru[2];
         ctx->arena_res_mru[2] = ctx->arena_res_mru[1];
         ctx->arena_res_mru[1] = ctx->arena_res_mru[0];
         ctx->arena_res_mru[0] = i;
         return true;
      }
   }
   return false;
}

static uint64_t
read_word(const uint8_t *data, unsigned index)
{
   uint64_t word;
   memcpy(&word, data + index * 8, sizeof(word));
   return word;
}

/* The outer stream uses MOVE48 for Mali VAs and MOVE32 for CALL lengths.
 * See panvk_vX_kbase_csf_encode.c and genxml/v13.xml. Do not chase GPU data. */
static int
validate_stream_refs(struct vkbase_context *ctx, const struct ring_write *w)
{
   const uint64_t mask = (1ull << 48) - 1;
   unsigned n = w->size / 8;
   bool called = false;
   for (unsigned i = 0; i < n; ++i) {
      uint64_t op = read_word(w->data, i);
      uint8_t addr = op >> 40, val = op >> 32;
      switch (op >> 56) {
      case 32: { /* CALL */
         if (i < 2)
            return -EINVAL;
         uint64_t a = read_word(w->data, i-2), b = read_word(w->data, i-1);
         if (a >> 48 != (0x100u | addr) || b >> 48 != (0x200u | val) ||
             (addr & 1) || val == addr || val == addr + 1)
            return -EINVAL;
         if (!stream_mapped(ctx, a & mask, (uint32_t)b))
            return -EFAULT;
         called = true;
         break;
      }
      case 48: { /* HEAP_SET */
         if (!i)
            return -EINVAL;
         uint64_t a = read_word(w->data, i-1);
         if (a >> 48 != (0x100u | addr) || !(a & mask))
            return -EINVAL;
         unsigned j = 0;
         while (j < VKBASE_MAX_HEAPS &&
                (!ctx->heaps[j].in_use || ctx->heaps[j].gpu_heap_va != (a & mask)))
            ++j;
         if (j == VKBASE_MAX_HEAPS)
            return -ENOENT;
         break;
      }
      }
   }
   if (called) {
      if (n < 7 || read_word(w->data, n-1) >> 56 != 47) /* ERROR_BARRIER */
         return -EINVAL;
      /* Optional PanVK alias writeback follows the queue increment. */
      if (n >= 11 && read_word(w->data, n-2) >> 56 == 51 &&
          read_word(w->data, n-3) >> 56 == 2 &&
          read_word(w->data, n-4) >> 56 == 2 &&
          read_word(w->data, n-5) >> 56 == 1) {
         uint64_t probe = read_word(w->data, n-2);
         uint8_t address = probe >> 40, value = probe >> 32;
         uint64_t va = read_word(w->data, n-5) & mask;
         if ((va & 15) || (address & 1) || (value & 1) || address == value ||
             read_word(w->data, n-5) >> 48 != (0x100u | address) ||
             read_word(w->data, n-4) >> 48 != (0x200u | value) ||
             read_word(w->data, n-3) >> 48 != (0x200u | (value + 1)))
            return -EINVAL;
         unsigned j;
         for (j = 0; j < VKBASE_MAX_OBJECTS; j++) {
            const struct vkbase_bo *bo = &ctx->bos[j];
            if (bo->kind == VKBASE_BO_ALIAS && bo->size >= 16 &&
                va >= bo->gpu_va && va - bo->gpu_va <= bo->size - 16)
               break;
         }
         if (j == VKBASE_MAX_OBJECTS)
            return -EFAULT;
         n -= 4;
      }
      uint64_t op = read_word(w->data, n-2);
      uint8_t addr = op >> 40, val = op >> 32;
      uint64_t a = read_word(w->data, n-4), b = read_word(w->data, n-3);
      if (op >> 56 != 51 || a >> 48 != (0x100u | addr) ||
          b >> 48 != (0x100u | val) || (b & mask) != 1 ||
          (addr & 1) || (val & 1) || addr == val || (a & mask) != w->q->seqno_va)
         return -EINVAL;
   }
   return 0;
}

static uint64_t
now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static inline void
gpu_barrier(void)
{
#if defined(__aarch64__)
   __asm__ volatile("dsb sy" ::: "memory");
#else
   __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static int
publish(struct vkbase_context *ctx, struct ring_write *all,
        uint32_t count, unsigned packets)
{
   /* Rows have identical queue order. Copy every row, but only expose
    * the final insert and ring each queue once. */
   struct ring_write *writes = all + (packets - 1) * count;
   uint64_t deadline = 0;
   for (uint32_t i = 0; i < count; i++) {
      struct ring_write *w = &writes[i];
      struct vkbase_queue *q = w->q;
      if (w->next - w->extract <= q->ring_size - VKBASE_PAGE_SIZE)
         continue;
      if (!deadline)
         deadline = now_us() + 5000;
      for (;;) {
         if (vkbase_ctx_stopped(ctx))
            return -EIO;
         uint64_t extract = __atomic_load_n(q->cs_extract, __ATOMIC_ACQUIRE);
         if ((extract & 7) || extract > q->host_insert ||
             q->host_insert - extract > q->ring_size)
            return -EIO;
         if (w->next - extract <= q->ring_size - VKBASE_PAGE_SIZE)
            break;
         if (now_us() >= deadline)
            return -EAGAIN;
         usleep(50);
      }
   }
   if (vkbase_ctx_stopped(ctx))
      return -EIO;
   bool all_coherent = true;
   for (uint32_t i = 0; i < count * packets; i++) {
      struct ring_write *w = &all[i];
      struct vkbase_queue *q = w->q;
      uint8_t *ring = q->ring_map;
      uint32_t pos = w->wrap ? 0 : w->pos;
      if (w->wrap)
         memset(ring + w->pos, 0, w->wrap);
      memcpy(ring + pos, w->data, w->size);
      memset(ring + pos + w->size, 0, w->padded - w->size);
      if (!q->ring_io_coherent) {
         all_coherent = false;
         if ((w->wrap && vkbase_mali_mem_sync(ctx->mali_fd, q->ring_va,
              (uintptr_t)(ring + w->pos), w->wrap, BASE_SYNCSET_OP_MSYNC)) ||
             vkbase_mali_mem_sync(ctx->mali_fd, q->ring_va,
              (uintptr_t)(ring + pos), w->padded, BASE_SYNCSET_OP_MSYNC))
            return -EIO;
      }
   }
   if (all_coherent) {
#if defined(__aarch64__)
      __asm__ volatile("dmb ishst" ::: "memory");
#else
      __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
   } else {
      gpu_barrier();
   }
   if (vkbase_ctx_stopped(ctx))
      return -EIO;
   for (uint32_t i = 0; i < count; i++) {
      struct vkbase_queue *q = writes[i].q;
      q->last_target_seqno = writes[i].target;
      q->host_insert = writes[i].next;
      __atomic_store_n(q->cs_insert, q->host_insert, __ATOMIC_RELEASE);
   }
   gpu_barrier();
   for (uint32_t i = 0; i < count; i++) {
      struct vkbase_queue *q = writes[i].q;
      if (vkbase_ctx_stopped(ctx))
         return -EIO;
      if (__atomic_load_n(q->cs_active, __ATOMIC_ACQUIRE)) {
         *(volatile uint32_t *)q->user_io = 1;
         writes[i].rang = true;
      }
   }
   gpu_barrier();
   for (uint32_t i = 0; i < count; i++) {
      struct vkbase_queue *q = writes[i].q;
      if (vkbase_ctx_stopped(ctx))
         return -EIO;
      /* Suspend between CS_ACTIVE and the doorbell needs a scheduler kick. */
      if (writes[i].rang && __atomic_load_n(q->cs_active, __ATOMIC_ACQUIRE))
         continue;
      struct kbase_ioctl_cs_queue_kick kick = { .buffer_gpu_addr = q->ring_va };
      int rc;
      do {
         rc = ioctl(ctx->mali_fd, KBASE_IOCTL_CS_QUEUE_KICK, &kick);
      } while (rc < 0 && errno == EINTR);
      if (rc < 0) {
         int err = -errno;
         vkbase_ctx_fail(ctx, "CS_QUEUE_KICK failed after publication");
         return err;
      }
   }
   return 0;
}

static int
plan_packet(struct vkbase_context *ctx, const struct vkbase_submit_packet *pkt,
            uint32_t count, struct ring_write *writes, const struct ring_write *prev)
{
   uint64_t seen = 0;
   for (uint32_t i = 0; i < count; i++) {
      const struct vkbase_csf_submit_entry *e = &pkt->entries[i];
      if (!e->queue_id || e->queue_id > VKBASE_MAX_QUEUES ||
          (e->cmd_offset & 7) || e->cmd_offset > pkt->len ||
          e->cmd_size > pkt->len - e->cmd_offset)
         return -EINVAL;
      uint64_t bit = 1ull << (e->queue_id - 1);
      if (seen & bit)
         return -EINVAL;
      seen |= bit;
      struct vkbase_queue *q = &ctx->queues[e->queue_id - 1];
      if (prev && prev[i].q != q)
         return -EINVAL;
      int ret = plan_write(&writes[i], q, pkt->payload + e->cmd_offset,
                           e->cmd_size, e->target_seqno, prev ? &prev[i] : NULL);
      if (ret)
         return ret;
      ret = validate_stream_refs(ctx, &writes[i]);
      if (ret) {
         if (!prev)
            vkbase_log("vkbase: ctx=%u (%s) queue=%u target=%llu invalid stream reference (%d)",
                       ctx->ctx_id, ctx->name, e->queue_id,
                       (unsigned long long)e->target_seqno, ret);
         return ret;
      }
   }
   return 0;
}

int
vkbase_mali_submit_packets(struct vkbase_context *ctx,
                           const struct vkbase_submit_packet *packets,
                           uint32_t count, unsigned *nr_packets)
{
   if (vkbase_ctx_stopped(ctx))
      return -EIO;
   if (!count || count > VKBASE_MAX_QUEUES || !*nr_packets ||
       *nr_packets > VKBASE_MAX_QUEUES / count)
      return -EINVAL;
   struct ring_write writes[VKBASE_MAX_QUEUES];
   unsigned n = 0;
   for (; n < *nr_packets; n++) {
      struct ring_write *row = writes + n * count;
      int ret = plan_packet(ctx, &packets[n], count, row, n ? row - count : NULL);
      if (ret) {
         if (!n)
            return ret;
         /* The consumer retries the first unconsumed record independently. */
         break;
      }
   }
   *nr_packets = n;
   return publish(ctx, writes, count, n);
}

int
vkbase_mali_submit_batch(struct vkbase_context *ctx,
                         const struct vkbase_csf_submit_entry *entries,
                         uint32_t count, const uint8_t *payload, size_t len)
{
   if (!entries || !payload)
      return -EINVAL;
   const struct vkbase_submit_packet pkt = { entries, payload, len };
   unsigned n = 1;
   return vkbase_mali_submit_packets(ctx, &pkt, count, &n);
}

int
vkbase_mali_queue_submit(struct vkbase_context *ctx, struct vkbase_queue *q,
                          const void *cmds, uint32_t size, uint64_t target)
{
   if (vkbase_ctx_stopped(ctx))
      return -EIO;
   struct ring_write write;
   int ret = plan_write(&write, q, cmds, size, target, NULL);
   return ret ? ret : publish(ctx, &write, 1, 1);
}
