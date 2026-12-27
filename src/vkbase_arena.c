/*
 * virtio-kbase: Single-slot memfd Host-Visible Arena sub-allocator
 *
 * Uses a pre-allocated node pool so vkbase_arena_free() never silently leaks
 * extents on heap OOM (fixes BUG-003), validates range bounds and overlap,
 * and provides ARM64 D-cache maintenance helpers.
 *
 * SPDX-License-Identifier: MIT
 */

#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "vkbase_internal.h"

static inline uint64_t
align_up_u64(uint64_t v, uint64_t a)
{
   return (v + a - 1) & ~(a - 1);
}

static struct vkbase_arena_node *
arena_node_alloc_locked(struct vkbase_arena *arena)
{
   if (arena->pool_free) {
      struct vkbase_arena_node *n = arena->pool_free;
      arena->pool_free = n->next;
      n->offset = 0;
      n->size = 0;
      n->next = NULL;
      n->from_pool = true;
      return n;
   }
   struct vkbase_arena_node *n = calloc(1, sizeof(*n));
   if (n)
      n->from_pool = false;
   return n;
}

static void
arena_node_free_locked(struct vkbase_arena *arena, struct vkbase_arena_node *n)
{
   if (!n)
      return;
   if (n->from_pool) {
      n->next = arena->pool_free;
      arena->pool_free = n;
   } else {
      free(n);
   }
}

int
vkbase_arena_init(struct vkbase_arena *arena, uint64_t size)
{
   memset(arena, 0, sizeof(*arena));
   arena->memfd = -1;

   if (size == 0)
      size = VKBASE_DEFAULT_ARENA;
   size = align_up_u64(size, VKBASE_PAGE_SIZE);

   int fd = memfd_create("virtio-kbase-arena", MFD_CLOEXEC);
   if (fd < 0)
      return -errno;

   if (ftruncate(fd, (off_t)size) < 0) {
      int err = -errno;
      close(fd);
      return err;
   }

   void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (ptr == MAP_FAILED) {
      int err = -errno;
      close(fd);
      return err;
   }
#ifdef MADV_HUGEPAGE
   (void)madvise(ptr, size, MADV_HUGEPAGE);
#endif

   struct vkbase_arena_node *pool =
      calloc(VKBASE_ARENA_NODE_POOL, sizeof(*pool));
   if (!pool) {
      munmap(ptr, size);
      close(fd);
      return -ENOMEM;
   }

   for (uint32_t i = 0; i < VKBASE_ARENA_NODE_POOL; i++) {
      pool[i].from_pool = true;
      pool[i].next = (i + 1 < VKBASE_ARENA_NODE_POOL) ? &pool[i + 1] : NULL;
   }

   pthread_mutex_init(&arena->lock, NULL);
   arena->memfd = fd;
   arena->host_ptr = ptr;
   arena->size = size;
   arena->node_pool = pool;
   arena->pool_free = pool;

   struct vkbase_arena_node *node = arena_node_alloc_locked(arena);
   node->offset = 0;
   node->size = size;
   node->next = NULL;
   arena->free_list = node;
   return 0;
}

void
vkbase_arena_destroy(struct vkbase_arena *arena)
{
   if (!arena)
      return;

   pthread_mutex_lock(&arena->lock);
   struct vkbase_arena_node *cur = arena->free_list;
   while (cur) {
      struct vkbase_arena_node *next = cur->next;
      if (!cur->from_pool)
         free(cur);
      cur = next;
   }
   arena->free_list = NULL;
   free(arena->node_pool);
   arena->node_pool = NULL;
   arena->pool_free = NULL;
   pthread_mutex_unlock(&arena->lock);
   pthread_mutex_destroy(&arena->lock);

   if (arena->host_ptr && arena->host_ptr != MAP_FAILED) {
      munmap(arena->host_ptr, arena->size);
      arena->host_ptr = NULL;
   }
   if (arena->memfd >= 0) {
      close(arena->memfd);
      arena->memfd = -1;
   }
   arena->size = 0;
}

int
vkbase_arena_alloc(struct vkbase_arena *arena, uint64_t size,
                   uint64_t align, uint64_t *out_offset)
{
   if (!arena || !out_offset || size == 0)
      return -EINVAL;

   if (align < VKBASE_PAGE_SIZE)
      align = VKBASE_PAGE_SIZE;
   if ((align & (align - 1)) != 0)
      return -EINVAL;

   size = align_up_u64(size, VKBASE_PAGE_SIZE);
   if (size == 0 || size > arena->size)
      return -ENOMEM;

   pthread_mutex_lock(&arena->lock);
   struct vkbase_arena_node **pp = &arena->free_list;
   while (*pp) {
      struct vkbase_arena_node *cur = *pp;
      uint64_t aligned_off = align_up_u64(cur->offset, align);
      if (aligned_off < cur->offset) {
         pp = &cur->next;
         continue;
      }
      uint64_t prefix = aligned_off - cur->offset;
      if (cur->size >= prefix && (cur->size - prefix) >= size) {
         uint64_t suffix = cur->size - prefix - size;

         if (prefix > 0 && suffix > 0) {
            struct vkbase_arena_node *tail = arena_node_alloc_locked(arena);
            if (!tail) {
               pthread_mutex_unlock(&arena->lock);
               return -ENOMEM;
            }
            tail->offset = aligned_off + size;
            tail->size = suffix;
            tail->next = cur->next;
            cur->size = prefix;
            cur->next = tail;
         } else if (prefix > 0) {
            cur->size = prefix;
         } else if (suffix > 0) {
            cur->offset = aligned_off + size;
            cur->size = suffix;
         } else {
            *pp = cur->next;
            arena_node_free_locked(arena, cur);
         }

         *out_offset = aligned_off;
         pthread_mutex_unlock(&arena->lock);
         return 0;
      }
      pp = &cur->next;
   }
   pthread_mutex_unlock(&arena->lock);
   return -ENOMEM;
}

void
vkbase_arena_free(struct vkbase_arena *arena, uint64_t offset, uint64_t size)
{
   if (!arena || size == 0)
      return;
   size = align_up_u64(size, VKBASE_PAGE_SIZE);
   if (offset > arena->size || size > arena->size - offset)
      return;

   pthread_mutex_lock(&arena->lock);
   struct vkbase_arena_node **pp = &arena->free_list;
   struct vkbase_arena_node *prev = NULL;
   while (*pp && (*pp)->offset < offset) {
      prev = *pp;
      pp = &(*pp)->next;
   }

   struct vkbase_arena_node *next = *pp;
   /* Reject overlapping / double-free ranges defensively */
   if ((prev && prev->offset + prev->size > offset) ||
       (next && offset + size > next->offset)) {
      pthread_mutex_unlock(&arena->lock);
      return;
   }

   bool merge_prev = prev && (prev->offset + prev->size == offset);
   bool merge_next = next && (offset + size == next->offset);

   if (merge_prev && merge_next) {
      prev->size += size + next->size;
      prev->next = next->next;
      arena_node_free_locked(arena, next);
   } else if (merge_prev) {
      prev->size += size;
   } else if (merge_next) {
      next->offset = offset;
      next->size += size;
   } else {
      struct vkbase_arena_node *node = arena_node_alloc_locked(arena);
      if (node) {
         node->offset = offset;
         node->size = size;
         node->next = next;
         *pp = node;
      }
   }
   pthread_mutex_unlock(&arena->lock);
}

void
vkbase_arena_invalidate_cpu(const struct vkbase_device *dev,
                            uint64_t arena_offset,
                            uint64_t size)
{
   if (!dev || !dev->arena.host_ptr || !size)
      return;
   if (arena_offset > dev->arena.size || size > dev->arena.size - arena_offset)
      return;

#if defined(__aarch64__)
   uint64_t ctr = 0;
   __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
   size_t line = 4u << ((ctr >> 16) & 0xfu);
   if (line < 16)
      line = 64;
   uintptr_t p = ((uintptr_t)dev->arena.host_ptr + arena_offset) &
                 ~(uintptr_t)(line - 1);
   uintptr_t end = (uintptr_t)dev->arena.host_ptr + arena_offset + size;
   for (; p < end; p += line)
      __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
   __asm__ volatile("dsb sy" ::: "memory");
#else
   (void)arena_offset;
   (void)size;
#endif
}
