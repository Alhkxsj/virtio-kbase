/*
 * virtio-kbase: Standalone Host loopback test on real Mali-G925 (/dev/mali0)
 *
 * Verifies:
 *   1. vkbase_device_create / vkbase_ctx_create (single memfd Arena + USER_BUFFER)
 *   2. GET_PROPS / GET_TIMEINFO / ARENA_ALLOC / BO_ALLOC (GPU-only & dma_heap)
 *   3. HEAP_CREATE / CSG_CREATE / QUEUE_CREATE
 *   4. Real Mali-G925 CSF execution: GPU reads from memfd Arena, computes +0x00112233,
 *      writes result back to memfd Arena, signals seqno via SYNC_SET32
 *   5. KCPU CQS_WAIT + FENCE_SIGNAL -> Linux sync_file poll() completion
 *   6. Both IO_COHERENT (ACE-Lite) and non-coherent (dc cvac/civac) Arena paths!
 *
 * SPDX-License-Identifier: MIT
 */

#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#include "virtio_kbase.h"

/* Minimal Mali v10/v12 CSF instruction encoders (from Mesa genxml/v12.xml) */
static inline uint64_t cs_move48(uint8_t dst, uint64_t imm48) {
   return (1ull << 56) | ((uint64_t)dst << 48) | (imm48 & 0xffffffffffffull);
}
static inline uint64_t cs_move32(uint8_t dst, uint32_t imm32) {
   return (2ull << 56) | ((uint64_t)dst << 48) | imm32;
}
static inline uint64_t cs_wait(uint16_t mask) {
   return (3ull << 56) | ((uint64_t)mask << 16);
}
static inline uint64_t cs_add_imm32(uint8_t dst, uint8_t src, int32_t imm32) {
   return (16ull << 56) | ((uint64_t)dst << 48) | ((uint64_t)src << 40) |
          (uint32_t)imm32;
}
static inline uint64_t cs_load_multiple(uint8_t base_reg, uint8_t addr_reg,
                                        uint16_t mask, int16_t off) {
   return (20ull << 56) | ((uint64_t)base_reg << 48) |
          ((uint64_t)addr_reg << 40) | ((uint64_t)mask << 16) | (uint16_t)off;
}
static inline uint64_t cs_store_multiple(uint8_t base_reg, uint8_t addr_reg,
                                         uint16_t mask, int16_t off) {
   return (21ull << 56) | ((uint64_t)base_reg << 48) |
          ((uint64_t)addr_reg << 40) | ((uint64_t)mask << 16) | (uint16_t)off;
}
static inline uint64_t cs_sync_set32(uint8_t addr_reg, uint8_t data_reg,
                                     uint8_t scope) {
   return (38ull << 56) | ((uint64_t)addr_reg << 40) |
          ((uint64_t)data_reg << 32) | ((uint64_t)(scope & 3u) << 1);
}

#if defined(__aarch64__)
static void cpu_dc_cvac(const void *addr, size_t len) {
   uintptr_t p = (uintptr_t)addr & ~63ull;
   uintptr_t end = (uintptr_t)addr + len;
   for (; p < end; p += 64)
      __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
   __asm__ volatile("dsb sy" ::: "memory");
}
static void cpu_dc_civac(const void *addr, size_t len) {
   uintptr_t p = (uintptr_t)addr & ~63ull;
   uintptr_t end = (uintptr_t)addr + len;
   for (; p < end; p += 64)
      __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
   __asm__ volatile("dsb sy" ::: "memory");
}
#else
static void cpu_dc_cvac(const void *addr, size_t len) { (void)addr; (void)len; }
static void cpu_dc_civac(const void *addr, size_t len) { (void)addr; (void)len; }
#endif

static _Alignas(64) uint8_t shmem[65536];
static uint32_t g_seqno = 1;

static int
send_cmd(struct vkbase_context *ctx, void *req, size_t len, int *out_fence_fd)
{
   struct vdrm_ccmd_req *hdr = (struct vdrm_ccmd_req *)req;
   hdr->len = (uint32_t)len;
   hdr->seqno = g_seqno++;
   hdr->rsp_off = 0;
   /* Re-advertise the whole response slot before each independent request. */
   uint32_t off = ((struct vdrm_shmem *)shmem)->rsp_mem_offset;
   ((struct vdrm_ccmd_rsp *)(shmem + off))->len = sizeof(shmem) - off;
   return vkbase_ctx_submit_ccmd(ctx, req, len, out_fence_fd);
}

static uint64_t
now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static int
compare_ns(const void *a, const void *b)
{
   uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
   return (x > y) - (x < y);
}

/* Use the same producer protocol as kbase_virtio_csf_submit. Each packet
 * increments the GPU counter once, so a missing packet cannot pass by
 * overwriting the counter with the final target. */
static void
bench_fast_ring(struct vkbase_context *ctx, uint32_t id, uint64_t va)
{
   struct vkbase_shmem *sh = (void *)shmem;
   struct {
      struct vkbase_fast_submit_hdr hdr;
      struct vkbase_csf_submit_entry entry;
      uint64_t cmds[3];
   } pkt = {
      .hdr = { .total_len = sizeof(pkt), .nr_entries = 1 },
      .entry = { .queue_id = id, .cmd_size = sizeof(pkt.cmds), .target_seqno = 1 },
      .cmds = { cs_move48(4, va), cs_move48(6, 1),
                (51ull << 56) | (4ull << 40) | (6ull << 32) },
   };
   enum { samples = 1000, warmup = 100 };
   uint64_t times[samples];
   const unsigned depths[] = {1, 16, 64};
   for (unsigned d = 0; d < sizeof(depths)/sizeof(depths[0]); d++) {
      unsigned depth = depths[d], wakes = 0;
      uint64_t sum = 0;
      for (int n = -warmup; n < samples; n++) {
         uint64_t start = now_ns();
         for (unsigned j = 0; j < depth; j++) {
            uint32_t head = __atomic_load_n(&sh->fast_head, __ATOMIC_RELAXED);
            uint32_t pos = head & VKBASE_FAST_RING_MASK;
            uint32_t rem = VKBASE_FAST_RING_SIZE - pos;
            if (rem < sizeof(pkt)) {
               memset(sh->fast_ring + pos, 0, rem);
               head += rem;
               pos = 0;
            }
            assert(head - __atomic_load_n(&sh->fast_tail, __ATOMIC_ACQUIRE) +
                   sizeof(pkt) <= VKBASE_FAST_RING_SIZE - 64);
            pkt.entry.target_seqno++;
            memcpy(sh->fast_ring + pos, &pkt, sizeof(pkt));
            __atomic_store_n(&sh->fast_head, head + sizeof(pkt), __ATOMIC_RELEASE);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (!__atomic_load_n(&sh->host_awake, __ATOMIC_ACQUIRE)) {
               struct vdrm_ccmd_req wake = { .cmd = VKBASE_CCMD_NOP };
               assert(!send_cmd(ctx, &wake, sizeof(wake), NULL));
               if (n >= 0)
                  wakes++;
            }
         }
         uint64_t cur;
         do {
            cur = __atomic_load_n(&sh->queue_seqno[id - 1], __ATOMIC_ACQUIRE);
            assert(!__atomic_load_n(&sh->context_status, __ATOMIC_ACQUIRE));
            assert(now_ns() - start < 1000000000ull);
         } while (cur < pkt.entry.target_seqno);
         assert(cur == pkt.entry.target_seqno);
         if (n >= 0) {
            times[n] = now_ns() - start;
            sum += times[n];
         }
      }
      qsort(times, samples, sizeof(times[0]), compare_ns);
      printf("fast_ring depth=%u batch_ns p50=%llu p95=%llu p99=%llu mean_ns/packet=%.1f wakes=%u\n",
             depth, (unsigned long long)times[499], (unsigned long long)times[949],
             (unsigned long long)times[989], (double)sum / samples / depth, wakes);
   }
}

static int
run_mode(bool try_io_coherent)
{
   printf("\n=== Testing virtio-kbase (try_io_coherent=%d) ===\n",
          try_io_coherent);

   struct vkbase_config cfg = {
      .mali_dev_path = "/dev/mali0",
      .dma_heap_path = "/dev/dma_heap/system",
      .arena_size = 16ull * 1024ull * 1024ull,
      .try_io_coherent = try_io_coherent,
   };
   struct vkbase_device *dev = vkbase_device_create(&cfg);
   if (!dev) {
      fprintf(stderr, "FAIL: vkbase_device_create failed (errno=%d)\n", errno);
      return 1;
   }

   struct vkbase_capset cap;
   vkbase_device_get_capset(dev, &cap);
   printf("Device: gpu_id=0x%08x uapi=%u.%u caps=0x%x arena=%llu MiB mem_group=%u\n",
          cap.gpu_id, cap.uapi_major, cap.uapi_minor, cap.caps,
          (unsigned long long)(cap.arena_size >> 20), cap.gpu_mem_group);

   struct vkbase_arena_info arena;
   vkbase_device_get_arena(dev, &arena);
   assert(arena.memfd >= 0 && arena.host_ptr != NULL && arena.size == cfg.arena_size);

   struct vkbase_context *ctx = vkbase_ctx_create(dev, 1, "loopback");
   if (!ctx) {
      fprintf(stderr, "FAIL: vkbase_ctx_create failed\n");
      vkbase_device_destroy(dev);
      return 1;
   }

   memset(shmem, 0, sizeof(shmem));
   assert(vkbase_ctx_set_shmem(ctx, shmem, sizeof(shmem)) == 0);
   uint8_t *rsp_base = shmem + ((struct vdrm_shmem *)shmem)->rsp_mem_offset;

   /* 1. GET_PROPS */
   struct vkbase_ccmd_get_props_req gp_req = {
      .hdr.cmd = VKBASE_CCMD_GET_PROPS,
      .max_blob_size = 8192,
      .guest_caps = VKBASE_REQUIRED_CAPS,
   };
   assert(send_cmd(ctx, &gp_req, sizeof(gp_req), NULL) == 0);
   struct vkbase_ccmd_get_props_rsp *gp_rsp =
      (struct vkbase_ccmd_get_props_rsp *)rsp_base;
   assert(gp_rsp->ret == 0);
   bool is_io_coh = (gp_rsp->caps & VKBASE_CAP_ARENA_IO_COHERENT) != 0;
   printf("GET_PROPS: OK, arena_gpu_va=0x%llx io_coherent=%d csf_groups=%u streams/g=%u blob=%uB\n",
          (unsigned long long)gp_rsp->arena_gpu_va, is_io_coh,
          gp_rsp->csf_group_count, gp_rsp->csf_streams_per_group,
          gp_rsp->blob_size);

   /* 2. GET_TIMEINFO */
   struct vkbase_ccmd_get_timeinfo_req ti_req = {
      .hdr.cmd = VKBASE_CCMD_GET_TIMEINFO,
      .request_flags = 7,
   };
   assert(send_cmd(ctx, &ti_req, sizeof(ti_req), NULL) == 0);
   struct vkbase_ccmd_get_timeinfo_rsp *ti_rsp =
      (struct vkbase_ccmd_get_timeinfo_rsp *)rsp_base;
   printf("GET_TIMEINFO: ret=%d ts=%llu cycles=%llu\n", ti_rsp->ret,
          (unsigned long long)ti_rsp->timestamp,
          (unsigned long long)ti_rsp->cycle_counter);

   /* 3. ARENA_ALLOC (64 KiB) */
   struct vkbase_ccmd_arena_alloc_req aa_req = {
      .hdr.cmd = VKBASE_CCMD_ARENA_ALLOC,
      .size = 65536,
      .align = 4096,
   };
   assert(send_cmd(ctx, &aa_req, sizeof(aa_req), NULL) == 0);
   struct vkbase_ccmd_arena_alloc_rsp *aa_rsp =
      (struct vkbase_ccmd_arena_alloc_rsp *)rsp_base;
   assert(aa_rsp->ret == 0);
   uint32_t arena_bo_id = aa_rsp->bo_id;
   uint64_t arena_off = aa_rsp->arena_offset;
   uint64_t arena_va = aa_rsp->gpu_va;
   printf("ARENA_ALLOC: bo_id=%u off=0x%llx gpu_va=0x%llx\n",
          arena_bo_id, (unsigned long long)arena_off, (unsigned long long)arena_va);

   /* 4. BO_ALLOC (GPU-only + dma_heap scanout) */
   struct vkbase_ccmd_bo_alloc_req bo_req = {
      .hdr.cmd = VKBASE_CCMD_BO_ALLOC,
      .size = 65536,
      .flags = 0,
      .mem_group = cap.gpu_mem_group,
   };
   assert(send_cmd(ctx, &bo_req, sizeof(bo_req), NULL) == 0);
   struct vkbase_ccmd_bo_alloc_rsp *bo_rsp =
      (struct vkbase_ccmd_bo_alloc_rsp *)rsp_base;
   assert(bo_rsp->ret == 0);
   uint32_t gpu_bo_id = bo_rsp->bo_id;
   printf("BO_ALLOC (GPU-only): bo_id=%u gpu_va=0x%llx\n",
          gpu_bo_id, (unsigned long long)bo_rsp->gpu_va);

   struct vkbase_ccmd_bo_alloc_req sc_req = {
      .hdr.cmd = VKBASE_CCMD_BO_ALLOC,
      .size = 1920 * 1080 * 4,
      .flags = VKBASE_BO_FLAG_SCANOUT_DMAHEAP,
   };
   assert(send_cmd(ctx, &sc_req, sizeof(sc_req), NULL) == 0);
   assert(bo_rsp->ret == 0);
   uint32_t scanout_bo_id = bo_rsp->bo_id;
   printf("BO_ALLOC (dma_heap scanout): bo_id=%u gpu_va=0x%llx\n",
          scanout_bo_id, (unsigned long long)bo_rsp->gpu_va);

   struct vkbase_ccmd_scanout_bind_req sb_req = {
      .hdr.cmd = VKBASE_CCMD_SCANOUT_BIND,
      .bo_id = scanout_bo_id,
      .res_id = 42,
      .width = 1920,
      .height = 1080,
      .stride = 1920 * 4,
      .fourcc = 0x34325241, /* AR24 */
   };
   assert(send_cmd(ctx, &sb_req, sizeof(sb_req), NULL) == 0);
   struct vkbase_scanout_info sc_info;
   assert(vkbase_ctx_get_scanout(ctx, 42, &sc_info) == 0);
   assert(sc_info.dmabuf_fd >= 0 && sc_info.width == 1920);
   printf("SCANOUT_BIND: OK (res_id=42 -> dmabuf_fd=%d, %ux%u)\n",
          sc_info.dmabuf_fd, sc_info.width, sc_info.height);

   /* 5. HEAP_CREATE */
   struct vkbase_ccmd_heap_create_req hc_req = {
      .hdr.cmd = VKBASE_CCMD_HEAP_CREATE,
      .chunk_size = 2 * 1024 * 1024,
      .initial_chunks = 1,
      .max_chunks = 4,
      .target_in_flight = 1,
      .group_id = (uint8_t)cap.gpu_mem_group,
   };
   assert(send_cmd(ctx, &hc_req, sizeof(hc_req), NULL) == 0);
   struct vkbase_ccmd_heap_create_rsp *hc_rsp =
      (struct vkbase_ccmd_heap_create_rsp *)rsp_base;
   assert(hc_rsp->ret == 0);
   uint32_t heap_id = hc_rsp->heap_id;
   printf("HEAP_CREATE: heap_id=%u gpu_heap_va=0x%llx\n",
          heap_id, (unsigned long long)hc_rsp->gpu_heap_va);

   /* 6. CSG_CREATE + QUEUE_CREATE */
   struct vkbase_ccmd_csg_create_req csg_req = {
      .hdr.cmd = VKBASE_CCMD_CSG_CREATE,
      .tiler_mask = 1,
      .fragment_mask = 0xfff,
      .compute_mask = 0xfff,
      .cs_min = 1,
      .priority = 1,
      .tiler_max = 1,
      .fragment_max = 12,
      .compute_max = 12,
   };
   assert(send_cmd(ctx, &csg_req, sizeof(csg_req), NULL) == 0);
   struct vkbase_ccmd_csg_create_rsp *csg_rsp =
      (struct vkbase_ccmd_csg_create_rsp *)rsp_base;
   assert(csg_rsp->ret == 0);
   uint32_t csg_id = csg_rsp->csg_id;
   printf("CSG_CREATE: csg_id=%u uid=%u\n", csg_id, csg_rsp->group_uid);

   struct vkbase_ccmd_queue_create_req q_req = {
      .hdr.cmd = VKBASE_CCMD_QUEUE_CREATE,
      .csg_id = csg_id,
      .csi_index = 0,
      .ring_size = 32768,
      .priority = 1,
   };
   assert(send_cmd(ctx, &q_req, sizeof(q_req), NULL) == 0);
   struct vkbase_ccmd_queue_create_rsp *q_rsp =
      (struct vkbase_ccmd_queue_create_rsp *)rsp_base;
   assert(q_rsp->ret == 0);
   uint32_t queue_id = q_rsp->queue_id;
   uint64_t seqno_va = q_rsp->seqno_gpu_va;
   printf("QUEUE_CREATE: queue_id=%u ring_va=0x%llx seqno_va=0x%llx\n",
          queue_id, (unsigned long long)q_rsp->ring_gpu_va,
          (unsigned long long)seqno_va);

   /* 7. REAL MALI-G925 GPU EXECUTION ON memfd ARENA! */
   assert(arena_va >= 0x10000000ull && (arena_va & 4095) == 0);
   assert(seqno_va >= 0x10000000ull && (seqno_va & 4095) == 0);
   volatile uint32_t *words = (volatile uint32_t *)((uint8_t *)arena.host_ptr + arena_off);
   words[0] = 0x11223344u;
   words[1] = 0xDEADBEEFu;
   if (!is_io_coh) {
      cpu_dc_cvac((const void *)words, 64);
   }

   uint64_t csf_cmds[9] = {
      cs_move48(0, arena_va),                /* r0:r1 = arena_va */
      cs_load_multiple(2, 0, 0x0001, 0),     /* r2 = *(u32 *)(arena_va + 0) */
      cs_wait(0x0001),                       /* wait for LS load to complete */
      cs_add_imm32(3, 2, 0x00112233),        /* r3 = r2 + 0x00112233 = 0x11335577 */
      cs_store_multiple(3, 0, 0x0001, 4),    /* *(u32 *)(arena_va + 4) = r3 */
      cs_wait(0x0001),                       /* wait for LS store to complete */
      cs_move48(4, seqno_va),                /* r4:r5 = seqno_va */
      cs_move32(6, 1),                       /* r6 = 1 */
      cs_sync_set32(4, 6, 0 /* System */),   /* *seqno_va = 1 (wakes KCPU!) */
   };

   struct {
      struct vkbase_ccmd_csf_submit_req req;
      struct vkbase_csf_submit_entry entry;
      uint64_t cmds[9];
   } submit_pkt;
   memset(&submit_pkt, 0, sizeof(submit_pkt));
   submit_pkt.req.hdr.cmd = VKBASE_CCMD_CSF_SUBMIT;
   submit_pkt.req.flags = VKBASE_SUBMIT_FLAG_OUT_FENCE;
   submit_pkt.req.nr_entries = 1;
   submit_pkt.entry.queue_id = queue_id;
   submit_pkt.entry.cmd_offset = 0;
   submit_pkt.entry.cmd_size = sizeof(csf_cmds);
   submit_pkt.entry.target_seqno = 1;
   memcpy(submit_pkt.cmds, csf_cmds, sizeof(csf_cmds));

   int fence_fd = -1;
   int sret = send_cmd(ctx, &submit_pkt, sizeof(submit_pkt), &fence_fd);
   assert(sret == 0);
   assert(fence_fd >= 0);

   /* Wait on the KCPU sync_file fence with poll()! */
   struct pollfd pfd = { .fd = fence_fd, .events = POLLIN };
   int pret = poll(&pfd, 1, 2000);
   close(fence_fd);
   if (pret <= 0 || !(pfd.revents & POLLIN)) {
      fprintf(stderr, "FAIL: KCPU sync_file poll timed out (pret=%d revents=0x%x)\n",
              pret, pfd.revents);
      vkbase_ctx_destroy(ctx);
      vkbase_device_destroy(dev);
      return 1;
   }
   printf("KCPU sync_file poll(): SIGNALED!\n");

   /* Read back GPU output from memfd Arena! */
   if (!is_io_coh) {
      cpu_dc_civac((const void *)words, 64);
   }
   uint32_t gpu_out = words[1];
   printf("Mali-G925 GPU read 0x%08x -> wrote 0x%08x (expected 0x11335577): %s\n",
          words[0], gpu_out, gpu_out == 0x11335577u ? "PASS" : "FAIL");
   assert(gpu_out == 0x11335577u);

   if (getenv("VKBASE_BENCH_FAST_RING") && (cap.caps & VKBASE_CAP_FAST_RING))
      bench_fast_ring(ctx, queue_id, seqno_va);

   /* Cleanup via ccmd */
   struct vkbase_ccmd_queue_destroy_req qd = { .hdr.cmd = VKBASE_CCMD_QUEUE_DESTROY, .queue_id = queue_id };
   struct vkbase_ccmd_csg_destroy_req gd = { .hdr.cmd = VKBASE_CCMD_CSG_DESTROY, .csg_id = csg_id };
   struct vkbase_ccmd_heap_destroy_req hd = { .hdr.cmd = VKBASE_CCMD_HEAP_DESTROY, .heap_id = heap_id };
   struct vkbase_ccmd_bo_free_req bf1 = { .hdr.cmd = VKBASE_CCMD_BO_FREE, .bo_id = gpu_bo_id };
   struct vkbase_ccmd_bo_free_req bf2 = { .hdr.cmd = VKBASE_CCMD_BO_FREE, .bo_id = scanout_bo_id };
   struct vkbase_ccmd_arena_free_req af = { .hdr.cmd = VKBASE_CCMD_ARENA_FREE, .bo_id = arena_bo_id };
   assert(send_cmd(ctx, &qd, sizeof(qd), NULL) == 0);
   assert(send_cmd(ctx, &gd, sizeof(gd), NULL) == 0);
   assert(send_cmd(ctx, &hd, sizeof(hd), NULL) == 0);
   assert(send_cmd(ctx, &bf1, sizeof(bf1), NULL) == 0);
   assert(send_cmd(ctx, &bf2, sizeof(bf2), NULL) == 0);
   assert(send_cmd(ctx, &af, sizeof(af), NULL) == 0);

   vkbase_ctx_destroy(ctx);
   vkbase_device_destroy(dev);
   return 0;
}

int
main(void)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   setvbuf(stderr, NULL, _IONBF, 0);
   /* Test 1: ACE-Lite IO_COHERENT mode (zero cache maintenance!) */
   if (run_mode(true) != 0)
      return 1;

   printf("\nALL MALI-G925 LOOPBACK TESTS PASSED!\n");
   return 0;
}
