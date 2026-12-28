/*
 * virtio-kbase: Direct /dev/mali0 (mali_kbase CSF) & dma_heap ioctl backend
 * SPDX-License-Identifier: MIT
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "vkbase_internal.h"

#define KBASE_MAX_PROPS_SIZE (64u * 1024u)
#define KBASE_EXEC_VA_PAGES  (1ull << 20) /* 4 GiB EXEC_VA zone */

struct kbase_user_buffer_desc {
   uint64_t ptr;
   uint64_t length;
};

static inline int
xioctl(int fd, unsigned long req, void *arg)
{
   int r;
   do {
      r = ioctl(fd, req, arg);
   } while (r < 0 && errno == EINTR);
   return r;
}

static inline bool
uapi_at_least(uint16_t maj, uint16_t min, uint16_t want_maj, uint16_t want_min)
{
   return maj > want_maj || (maj == want_maj && min >= want_min);
}

int
vkbase_mali_init_zones(int fd)
{
   struct kbase_ioctl_mem_exec_init exec_init = {
      .va_pages = KBASE_EXEC_VA_PAGES,
   };
   if (xioctl(fd, KBASE_IOCTL_MEM_EXEC_INIT, &exec_init) < 0)
      return -errno;

   struct kbase_ioctl_mem_jit_init jit_init = {
      .va_pages = 1024 * 1024, /* 4 GiB JIT VA zone for CSF tiler heaps */
      .max_allocations = 255,
      .trim_level = 0,
      .group_id = 0,
      .phys_pages = 1024 * 1024,
   };
   if (xioctl(fd, KBASE_IOCTL_MEM_JIT_INIT, &jit_init) < 0)
      return -errno;
   return 0;
}

int
vkbase_mali_open_and_handshake(const char *path,
                               uint16_t *out_major,
                               uint16_t *out_minor,
                               void **out_tracking_map)
{
   int fd = open(path ? path : "/dev/mali0", O_RDWR | O_CLOEXEC);
   if (fd < 0)
      return -errno;

   struct kbase_ioctl_version_check ver = { .major = 1, .minor = 30 };
   if (xioctl(fd, KBASE_IOCTL_VERSION_CHECK_CSF, &ver) < 0) {
      int err = -errno;
      close(fd);
      return err;
   }

   struct kbase_ioctl_set_flags sf = {
      .create_flags = BASE_CONTEXT_CREATE_FLAG_NONE,
   };
   if (xioctl(fd, KBASE_IOCTL_SET_FLAGS, &sf) < 0) {
      int err = -errno;
      close(fd);
      return err;
   }

   void *track = mmap(NULL, VKBASE_PAGE_SIZE, PROT_NONE, MAP_SHARED, fd,
                      BASE_MEM_MAP_TRACKING_HANDLE);
   if (track == MAP_FAILED) {
      int err = -errno;
      close(fd);
      return err;
   }

   int ret = vkbase_mali_init_zones(fd);
   if (ret < 0) {
      munmap(track, VKBASE_PAGE_SIZE);
      close(fd);
      return ret;
   }

   if (out_major)
      *out_major = ver.major;
   if (out_minor)
      *out_minor = ver.minor;
   if (out_tracking_map)
      *out_tracking_map = track;

   return fd;
}

int
vkbase_mali_get_gpuprops(int mali_fd, uint8_t **out_buf, size_t *out_size)
{
   struct kbase_ioctl_get_gpuprops req = {0};
   int sz = xioctl(mali_fd, KBASE_IOCTL_GET_GPUPROPS, &req);
   if (sz <= 0 || (uint32_t)sz > KBASE_MAX_PROPS_SIZE)
      return sz < 0 ? -errno : -EINVAL;

   uint8_t *buf = calloc(1, (size_t)sz);
   if (!buf)
      return -ENOMEM;

   req.buffer = (uintptr_t)buf;
   req.size = (uint32_t)sz;
   int ret = xioctl(mali_fd, KBASE_IOCTL_GET_GPUPROPS, &req);
   if (ret < 0 || ret > sz) {
      int err = ret < 0 ? -errno : -EINVAL;
      free(buf);
      return err;
   }

   *out_buf = buf;
   *out_size = ret > 0 ? (size_t)ret : (size_t)sz;
   return 0;
}

static bool
gpuprop_find(const uint8_t *buf, size_t size, uint32_t key, uint64_t *out)
{
   size_t off = 0;
   while (off + 4 <= size) {
      uint32_t hdr;
      memcpy(&hdr, buf + off, 4);
      off += 4;
      uint32_t k = hdr >> 2;
      uint32_t sz = 1u << (hdr & 3u);
      if (off + sz > size)
         return false;
      if (k == key) {
         uint64_t val = 0;
         memcpy(&val, buf + off, sz);
         *out = val;
         return true;
      }
      off += sz;
   }
   return false;
}

void
vkbase_mali_parse_basic_props(const uint8_t *buf, size_t size,
                              uint32_t *out_gpu_id,
                              uint64_t *out_shader_present,
                              bool *out_has_ace_lite)
{
   uint64_t v = 0;
   uint32_t gpu_id = 0;
   if (gpuprop_find(buf, size, KBASE_GPUPROP_RAW_GPU_ID, &v)) {
      gpu_id = (uint32_t)v;
   } else {
      uint64_t prod = 0, maj = 0, min = 0, st = 0;
      gpuprop_find(buf, size, KBASE_GPUPROP_PRODUCT_ID, &prod);
      gpuprop_find(buf, size, KBASE_GPUPROP_MAJOR_REVISION, &maj);
      gpuprop_find(buf, size, KBASE_GPUPROP_MINOR_REVISION, &min);
      gpuprop_find(buf, size, KBASE_GPUPROP_VERSION_STATUS, &st);
      gpu_id = (uint32_t)((prod << 16) | (maj << 12) | (min << 4) | st);
   }

   uint64_t shader_present = 0;
   gpuprop_find(buf, size, KBASE_GPUPROP_RAW_SHADER_PRESENT, &shader_present);

   uint64_t coh_mode = 31, mem_feat = 0;
   bool has_ace_lite = false;
   if (gpuprop_find(buf, size, KBASE_GPUPROP_RAW_COHERENCY_MODE, &coh_mode) &&
       gpuprop_find(buf, size, KBASE_GPUPROP_RAW_MEM_FEATURES, &mem_feat)) {
      has_ace_lite = (coh_mode != 31) && ((mem_feat & 1u) != 0);
   }

   if (out_gpu_id)
      *out_gpu_id = gpu_id;
   if (out_shader_present)
      *out_shader_present = shader_present;
   if (out_has_ace_lite)
      *out_has_ace_lite = has_ace_lite;
}

int
vkbase_mali_get_csf_info(int mali_fd, struct vkbase_csf_info *out)
{
   memset(out, 0, sizeof(*out));
   union kbase_ioctl_cs_get_glb_iface req = {0};
   if (xioctl(mali_fd, KBASE_IOCTL_CS_GET_GLB_IFACE, &req) < 0)
      return -errno;

   uint32_t gnum = req.out.group_num;
   uint32_t snum = req.out.total_stream_num;
   if (gnum == 0 || snum == 0)
      return -ENODEV;

   struct basep_cs_group_control *groups = calloc(gnum, sizeof(*groups));
   struct basep_cs_stream_control *streams = calloc(snum, sizeof(*streams));
   if (!groups || !streams) {
      free(groups);
      free(streams);
      return -ENOMEM;
   }

   memset(&req, 0, sizeof(req));
   req.in.max_group_num = gnum;
   req.in.max_total_stream_num = snum;
   req.in.groups_ptr = (uintptr_t)groups;
   req.in.streams_ptr = (uintptr_t)streams;
   int ret = xioctl(mali_fd, KBASE_IOCTL_CS_GET_GLB_IFACE, &req);
   if (ret < 0) {
      int err = -errno;
      free(groups);
      free(streams);
      return err;
   }

   out->version = req.out.glb_version;
   out->features = req.out.features;
   out->group_count = req.out.group_num;
   out->streams_per_group = groups[0].stream_num;
   out->stream_features = streams[0].features;
   out->instr_features = req.out.instr_features;

   free(groups);
   free(streams);
   return 0;
}

static int
finalize_import_mapping(int mali_fd, uint64_t cookie, uint64_t out_flags,
                        uint64_t size, uint64_t *out_gpu_va,
                        void **out_gpu_map)
{
   uint64_t gpu_va = 0;
   void *map = NULL;

   if (out_flags & (BASE_MEM_NEED_MMAP | BASE_MEM_SAME_VA)) {
      map = mmap(NULL, size, PROT_NONE, MAP_SHARED, mali_fd, (off_t)cookie);
      if (map == MAP_FAILED) {
         int err = -errno;
         struct kbase_ioctl_mem_free mf = { .gpu_addr = cookie };
         (void)xioctl(mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
         return err;
      }
      gpu_va = (uintptr_t)map;
   } else {
      gpu_va = cookie;
   }

   /* Safety guardrail: never expose a raw cookie or unaligned address as GPU VA */
   if (gpu_va < BASE_MEM_FIRST_FREE_ADDRESS || (gpu_va & (VKBASE_PAGE_SIZE - 1))) {
      if (map) {
         munmap(map, size);
      } else {
         struct kbase_ioctl_mem_free mf = { .gpu_addr = cookie };
         (void)xioctl(mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
      }
      return -EFAULT;
   }

   *out_gpu_va = gpu_va;
   if (out_gpu_map)
      *out_gpu_map = map;
   return 0;
}

int
vkbase_mali_import_arena(int mali_fd, void *host_ptr, uint64_t size,
                         bool try_io_coherent, uint64_t *out_gpu_va,
                         void **out_gpu_map, uint64_t *out_flags,
                         bool *out_is_coherent)
{
   struct kbase_user_buffer_desc ub = {
      .ptr = (uintptr_t)host_ptr,
      .length = size,
   };
   uint64_t base_flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                         BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
                         BASE_MEM_CACHED_CPU;

   union kbase_ioctl_mem_import imp = {0};
   /* r49p1 kbase_gpu_mmap leaves imported USER_BUFFER pages EMPTY
    * without KBASE_REG_SHARE_BOTH. We do not implement MAP_IMPORT/UNMAP_IMPORT.
    * A successful mmap of a local-only cookie is not a GPU page mapping. */
   if (!try_io_coherent)
      return -EOPNOTSUPP;
   if (!host_ptr || !size || (((uintptr_t)host_ptr | size) & (VKBASE_PAGE_SIZE - 1)))
      return -EINVAL;
   imp.in.flags = base_flags | BASE_MEM_COHERENT_SYSTEM |
                  BASE_MEM_COHERENT_SYSTEM_REQUIRED;
   imp.in.phandle = (uintptr_t)&ub;
   imp.in.type = BASE_MEM_IMPORT_TYPE_USER_BUFFER;
   if (xioctl(mali_fd, KBASE_IOCTL_MEM_IMPORT, &imp) < 0)
      return -errno;
   if (!(imp.out.flags & BASE_MEM_COHERENT_SYSTEM) ||
       imp.out.va_pages != size / VKBASE_PAGE_SIZE) {
      struct kbase_ioctl_mem_free mf = { .gpu_addr = imp.out.gpu_va };
      (void)xioctl(mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
      return -EOPNOTSUPP;
   }

   int mret = finalize_import_mapping(mali_fd, imp.out.gpu_va, imp.out.flags,
                                      size, out_gpu_va, out_gpu_map);
   if (mret < 0)
      return mret;

   *out_flags = imp.out.flags;
   *out_is_coherent = (imp.out.flags & BASE_MEM_COHERENT_SYSTEM) != 0;
   return 0;
}

int
vkbase_mali_alloc_bo(int mali_fd, uint64_t size, uint64_t kbase_flags,
                     bool need_mmap, uint64_t *out_gpu_va,
                     void **out_cpu_map, bool *out_need_mem_free)
{
   uint64_t pages = (size + VKBASE_PAGE_SIZE - 1) / VKBASE_PAGE_SIZE;
   if (pages == 0)
      return -EINVAL;

   union kbase_ioctl_mem_alloc_ex req = {0};
   req.in.va_pages = pages;
   req.in.commit_pages = pages;
   req.in.flags = kbase_flags;

   int ret = xioctl(mali_fd, KBASE_IOCTL_MEM_ALLOC_EX, &req);
   if (ret < 0 && errno == ENOTTY) {
      union kbase_ioctl_mem_alloc leg = {0};
      leg.in.va_pages = pages;
      leg.in.commit_pages = pages;
      leg.in.flags = kbase_flags;
      ret = xioctl(mali_fd, KBASE_IOCTL_MEM_ALLOC, &leg);
      if (ret < 0)
         return -errno;
      req.out.gpu_va = leg.out.gpu_va;
      req.out.flags = leg.out.flags;
   } else if (ret < 0) {
      return -errno;
   }

   /* Never treat an unmapped cookie as a GPU address. */
   uint64_t required = kbase_flags & (BASE_MEM_SAME_VA | BASE_MEM_COHERENT_SYSTEM |
                                      BASE_MEM_CSF_EVENT | BASE_MEM_PROT_GPU_EX);
   if ((req.out.flags & required) != required) {
      struct kbase_ioctl_mem_free mf = { .gpu_addr = req.out.gpu_va };
      (void)xioctl(mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
      return -EFAULT;
   }
   bool is_same_va = (req.out.flags & BASE_MEM_SAME_VA) != 0;
   bool is_need_mmap = (req.out.flags & BASE_MEM_NEED_MMAP) != 0;

   void *map = NULL;
   uint64_t gpu_va = req.out.gpu_va;
   bool need_free = true;

   if (need_mmap || is_same_va || is_need_mmap) {
      int prot = need_mmap ? (PROT_READ | PROT_WRITE) : PROT_NONE;
      map = mmap(NULL, pages * VKBASE_PAGE_SIZE, prot, MAP_SHARED,
                 mali_fd, (off_t)req.out.gpu_va);
      if (map == MAP_FAILED) {
         int err = -errno;
         struct kbase_ioctl_mem_free mf = { .gpu_addr = req.out.gpu_va };
         (void)xioctl(mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
         return err;
      }
      if (is_same_va || is_need_mmap) {
         gpu_va = (uintptr_t)map;
         /* SAME_VA regions are freed on munmap() */
         need_free = false;
      }
   }

   if (gpu_va < BASE_MEM_FIRST_FREE_ADDRESS || (gpu_va & (VKBASE_PAGE_SIZE - 1)) ||
       size > UINT64_MAX - gpu_va) {
      vkbase_mali_free_bo(mali_fd, gpu_va, map, size, need_free);
      return -EFAULT;
   }
   *out_gpu_va = gpu_va;
   if (out_cpu_map)
      *out_cpu_map = map;
   if (out_need_mem_free)
      *out_need_mem_free = need_free;
   return 0;
}

void
vkbase_mali_free_bo(int mali_fd, uint64_t gpu_va, void *cpu_map,
                    uint64_t size, bool need_mem_free)
{
   uint64_t aligned = (size + VKBASE_PAGE_SIZE - 1) & ~(VKBASE_PAGE_SIZE - 1);
   if (cpu_map && cpu_map != MAP_FAILED)
      munmap(cpu_map, aligned);
   if (need_mem_free && gpu_va) {
      struct kbase_ioctl_mem_free mf = { .gpu_addr = gpu_va };
      (void)xioctl(mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
   }
}

int
vkbase_mali_import_dmabuf(int mali_fd, int dmabuf_fd, uint64_t size,
                          uint64_t *out_gpu_va, void **out_gpu_map)
{
   if (mali_fd < 0 || dmabuf_fd < 0 || !size)
      return -EINVAL;
   uint64_t aligned = (size + VKBASE_PAGE_SIZE - 1) & ~(VKBASE_PAGE_SIZE - 1);
   int phandle_fd = dmabuf_fd;
   /* Android Mali EGL imports these same dma-bufs as inner-shareable.
    * IMPORT_SHARED selects the VA zone only. Mixing cache shareability
    * across GPU mappings can trigger GPU_SHAREABILITY_FAULT (0x88). */
   uint64_t flags = BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
                    BASE_MEM_IMPORT_SHARED | BASE_MEM_COHERENT_LOCAL;

   union kbase_ioctl_mem_import imp = {0};
   imp.in.flags = flags;
   imp.in.phandle = (uintptr_t)&phandle_fd;
   imp.in.type = BASE_MEM_IMPORT_TYPE_UMM;
   if (xioctl(mali_fd, KBASE_IOCTL_MEM_IMPORT, &imp) < 0)
      return -errno;

   if (!(imp.out.flags & BASE_MEM_COHERENT_LOCAL)) {
      struct kbase_ioctl_mem_free mf = { .gpu_addr = imp.out.gpu_va };
      (void)xioctl(mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
      return -EOPNOTSUPP;
   }

   return finalize_import_mapping(mali_fd, imp.out.gpu_va, imp.out.flags,
                                  aligned, out_gpu_va, out_gpu_map);
}

int
vkbase_mali_alloc_dma_heap(const char *heap_path, int mali_fd,
                           uint64_t size, int *out_dmabuf_fd,
                           uint64_t *out_gpu_va, void **out_gpu_map)
{
   uint64_t aligned = (size + VKBASE_PAGE_SIZE - 1) & ~(VKBASE_PAGE_SIZE - 1);
   int heap_fd = open(heap_path ? heap_path : "/dev/dma_heap/system",
                      O_RDONLY | O_CLOEXEC);
   if (heap_fd < 0)
      return -errno;

   struct dma_heap_allocation_data alloc = {
      .len = aligned,
      .fd_flags = O_RDWR | O_CLOEXEC,
   };
   if (xioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &alloc) < 0) {
      int err = -errno;
      close(heap_fd);
      return err;
   }
   close(heap_fd);

   int dmabuf_fd = (int)alloc.fd;
   int mret = vkbase_mali_import_dmabuf(mali_fd, dmabuf_fd, aligned,
                                        out_gpu_va, out_gpu_map);
   if (mret < 0) {
      close(dmabuf_fd);
      return mret;
   }

   *out_dmabuf_fd = dmabuf_fd;
   return 0;
}

int
vkbase_mali_mem_sync(int mali_fd, uint64_t handle_va, uint64_t user_addr,
                     uint64_t size, uint8_t op)
{
   (void)mali_fd;
   (void)handle_va;
   if (!size)
      return 0;
   if (!user_addr || size > UINTPTR_MAX - user_addr)
      return -EINVAL;

#if defined(__aarch64__)
   /* Explicit CPU cache maintenance does not create a missing GPU mapping. */
   uint64_t ctr = 0;
   __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
   size_t line = 4u << ((ctr >> 16) & 0xfu);
   if (line < 16)
      line = 64;
   uintptr_t p = (uintptr_t)user_addr & ~(uintptr_t)(line - 1);
   uintptr_t end = (uintptr_t)user_addr + (uintptr_t)size;
   if (op == BASE_SYNCSET_OP_MSYNC) {
      for (; p < end; p += line)
         __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
   } else {
      for (; p < end; p += line)
         __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
   }
   __asm__ volatile("dsb sy" ::: "memory");
   return 0;
#else
   struct kbase_ioctl_mem_sync sync = {
      .handle = handle_va,
      .user_addr = user_addr,
      .size = size,
      .type = op,
   };
   if (xioctl(mali_fd, KBASE_IOCTL_MEM_SYNC, &sync) < 0)
      return -errno;
   return 0;
#endif
}

int
vkbase_mali_csg_create(int mali_fd, uint16_t uapi_major, uint16_t uapi_minor,
                       const struct vkbase_ccmd_csg_create_req *req,
                       uint8_t *out_handle, uint32_t *out_uid)
{
   if ((req->dvs_buf && !uapi_at_least(uapi_major, uapi_minor, 1, 19)) ||
       (req->csi_handlers && !uapi_at_least(uapi_major, uapi_minor, 1, 12)))
      return -ENOTSUP;
   if (uapi_at_least(uapi_major, uapi_minor, 1, 36)) {
      union kbase_ioctl_cs_queue_group_create g = {0};
      g.in.tiler_mask = req->tiler_mask;
      g.in.fragment_mask = req->fragment_mask;
      g.in.compute_mask = req->compute_mask;
      g.in.cs_min = req->cs_min;
      g.in.priority = req->priority;
      g.in.tiler_max = req->tiler_max;
      g.in.fragment_max = req->fragment_max;
      g.in.compute_max = req->compute_max;
      g.in.csi_handlers = req->csi_handlers;
      g.in.dvs_buf = req->dvs_buf;
      if (xioctl(mali_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE, &g) == 0) {
         *out_handle = g.out.group_handle;
         *out_uid = g.out.group_uid;
         return 0;
      }
      if (errno != ENOTTY)
         return -errno;
   }

   if (uapi_at_least(uapi_major, uapi_minor, 1, 25)) {
      union kbase_ioctl_cs_queue_group_create_1_35 g = {0};
      g.in.tiler_mask = req->tiler_mask;
      g.in.fragment_mask = req->fragment_mask;
      g.in.compute_mask = req->compute_mask;
      g.in.cs_min = req->cs_min;
      g.in.priority = req->priority;
      g.in.tiler_max = req->tiler_max;
      g.in.fragment_max = req->fragment_max;
      g.in.compute_max = req->compute_max;
      g.in.csi_handlers = req->csi_handlers;
      g.in.dvs_buf = req->dvs_buf;
      if (xioctl(mali_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_35, &g) == 0) {
         *out_handle = g.out.group_handle;
         *out_uid = g.out.group_uid;
         return 0;
      }
      if (errno != ENOTTY)
         return -errno;
   }

   if (uapi_at_least(uapi_major, uapi_minor, 1, 12)) {
      union kbase_ioctl_cs_queue_group_create_1_18 g = {0};
      g.in.tiler_mask = req->tiler_mask;
      g.in.fragment_mask = req->fragment_mask;
      g.in.compute_mask = req->compute_mask;
      g.in.cs_min = req->cs_min;
      g.in.priority = req->priority;
      g.in.tiler_max = req->tiler_max;
      g.in.fragment_max = req->fragment_max;
      g.in.compute_max = req->compute_max;
      g.in.csi_handlers = req->csi_handlers;
      g.in.dvs_buf = req->dvs_buf;
      if (xioctl(mali_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_18, &g) == 0) {
         *out_handle = g.out.group_handle;
         *out_uid = g.out.group_uid;
         return 0;
      }
      if (errno != ENOTTY)
         return -errno;
   }

   if (req->dvs_buf || req->csi_handlers)
      return -ENOTSUP;
   union kbase_ioctl_cs_queue_group_create_1_6 g = {0};
   g.in.tiler_mask = req->tiler_mask;
   g.in.fragment_mask = req->fragment_mask;
   g.in.compute_mask = req->compute_mask;
   g.in.cs_min = req->cs_min;
   g.in.priority = req->priority;
   g.in.tiler_max = req->tiler_max;
   g.in.fragment_max = req->fragment_max;
   g.in.compute_max = req->compute_max;
   if (xioctl(mali_fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE_1_6, &g) < 0)
      return -errno;

   *out_handle = g.out.group_handle;
   *out_uid = g.out.group_uid;
   return 0;
}

int
vkbase_mali_alloc_alias(int mali_fd, uint64_t stride_size, uint32_t count,
                        uint32_t mem_group,
                        uint64_t *out_alias_va, void **out_alias_map,
                        uint64_t *out_backing_va, void **out_backing_map,
                        bool *out_backing_need_free)
{
   if (mali_fd < 0 || !stride_size || (stride_size & (VKBASE_PAGE_SIZE - 1)) ||
       count == 0 || count > 4 || stride_size > (1ull << 32) / count)
      return -EINVAL;

   uint64_t kflags = BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
                     BASE_MEM_PROT_CPU_RD | BASE_MEM_COHERENT_LOCAL |
                     BASE_MEM_SAME_VA;
   if (mem_group)
      kflags |= ((uint64_t)(mem_group & 0xfu) << 22);

   uint64_t backing_va = 0;
   void *backing_map = NULL;
   bool backing_need_free = false;
   int ret = vkbase_mali_alloc_bo(mali_fd, stride_size, kflags, false,
                                  &backing_va, &backing_map, &backing_need_free);
   if (ret < 0)
      return ret;

   struct base_mem_aliasing_info entries[4] = {0};
   uint64_t stride_pages = stride_size / VKBASE_PAGE_SIZE;
   uint64_t total_size = stride_size * count;
   for (uint32_t i = 0; i < count; i++) {
      entries[i].handle = backing_va;
      entries[i].offset = 0;
      entries[i].length = stride_pages;
   }

   for (unsigned attempt = 0; attempt < 16; attempt++) {
      union kbase_ioctl_mem_alias req = {0};
      req.in.flags = BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
                     BASE_MEM_PROT_CPU_RD;
      req.in.stride = stride_pages;
      req.in.nents = count;
      req.in.aliasing_info = (uintptr_t)entries;

      if (xioctl(mali_fd, KBASE_IOCTL_MEM_ALIAS, &req) < 0) {
         ret = -errno;
         goto fail_backing;
      }

      uint64_t cookie = req.out.gpu_va;
      bool valid = cookie && cookie <= INT64_MAX &&
                   !(cookie & (VKBASE_PAGE_SIZE - 1)) &&
                   req.out.va_pages == total_size / VKBASE_PAGE_SIZE &&
                   (req.out.flags & BASE_MEM_NEED_MMAP);
      if (!valid) {
         ret = -EINVAL;
         goto fail_backing;
      }

      void *map = mmap(NULL, total_size, PROT_READ, MAP_SHARED,
                       mali_fd, (off_t)cookie);
      if (map == MAP_FAILED) {
         ret = -errno;
         struct kbase_ioctl_mem_free mf = { .gpu_addr = cookie };
         (void)xioctl(mali_fd, KBASE_IOCTL_MEM_FREE, &mf);
         goto fail_backing;
      }

      uintptr_t start = (uintptr_t)map;
      if (start >= BASE_MEM_FIRST_FREE_ADDRESS &&
          start <= UINTPTR_MAX - (total_size - 1) &&
          (start >> 32) == ((start + total_size - 1) >> 32)) {
         *out_alias_va = start;
         *out_alias_map = map;
         *out_backing_va = backing_va;
         *out_backing_map = backing_map;
         *out_backing_need_free = backing_need_free;
         return 0;
      }

      munmap(map, total_size);
   }

   ret = -ENOSPC;
fail_backing:
   vkbase_mali_free_bo(mali_fd, backing_va, backing_map,
                       stride_size, backing_need_free);
   return ret;
}

int
vkbase_mali_queue_create(struct vkbase_context *ctx,
                         struct vkbase_csg *csg,
                         uint32_t csi_index,
                         uint32_t ring_size,
                         uint8_t priority,
                         struct vkbase_queue *q)
{
   if (csi_index >= csg->stream_count || csi_index >= ctx->dev->csf.streams_per_group ||
       priority > 15 || ring_size < VKBASE_PAGE_SIZE || (ring_size & (ring_size - 1)) != 0)
      return -EINVAL;

   /* Keep the memory budget bounded. Alignment is enforced in vkbase_submit.c. */
   if (ring_size < 32u * 1024u)
      ring_size = 32u * 1024u;
   if (ring_size > 64u * 1024u)
      ring_size = 64u * 1024u;

   uint64_t coh = ctx->dev->has_ace_lite ? BASE_MEM_COHERENT_SYSTEM : 0;
   uint64_t ring_flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                         BASE_MEM_PROT_GPU_RD | BASE_MEM_CACHED_CPU |
                         BASE_MEM_SAME_VA | coh;
   uint64_t seqno_flags = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
                          BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
                          BASE_MEM_CACHED_CPU | BASE_MEM_SAME_VA |
                          BASE_MEM_CSF_EVENT | coh;

   q->ring_size = ring_size; /* also needed for partial creation cleanup */
   bool dummy_free = false;
   int ret = vkbase_mali_alloc_bo(ctx->mali_fd, ring_size, ring_flags, true,
                                  &q->ring_va, &q->ring_map, &dummy_free);
   if (ret < 0)
      return ret;

   ret = vkbase_mali_alloc_bo(ctx->mali_fd, VKBASE_PAGE_SIZE, seqno_flags, true,
                              &q->seqno_va, &q->seqno_map, &dummy_free);
   if (ret < 0) {
      vkbase_mali_free_bo(ctx->mali_fd, q->ring_va, q->ring_map, ring_size, false);
      q->ring_map = NULL;
      return ret;
   }

   memset(q->ring_map, 0, ring_size);
   memset(q->seqno_map, 0, VKBASE_PAGE_SIZE);
   q->ring_io_coherent = (coh != 0);
   q->seqno_io_coherent = (coh != 0);

   if (!q->ring_io_coherent)
      vkbase_mali_mem_sync(ctx->mali_fd, q->ring_va, (uintptr_t)q->ring_map,
                           ring_size, BASE_SYNCSET_OP_MSYNC);
   if (!q->seqno_io_coherent)
      vkbase_mali_mem_sync(ctx->mali_fd, q->seqno_va, (uintptr_t)q->seqno_map,
                           VKBASE_PAGE_SIZE, BASE_SYNCSET_OP_MSYNC);

   struct kbase_ioctl_cs_queue_register reg = {
      .buffer_gpu_addr = q->ring_va,
      .buffer_size = ring_size,
      .priority = priority,
   };
   if (xioctl(ctx->mali_fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &reg) < 0) {
      ret = -errno;
      goto fail;
   }
   q->registered = true;

   union kbase_ioctl_cs_queue_bind bind = {0};
   bind.in.buffer_gpu_addr = q->ring_va;
   bind.in.group_handle = csg->handle;
   bind.in.csi_index = (uint8_t)csi_index;
   if (xioctl(ctx->mali_fd, KBASE_IOCTL_CS_QUEUE_BIND, &bind) < 0) {
      ret = -errno;
      goto fail;
   }

   void *pages = mmap(NULL, BASEP_QUEUE_NR_MMAP_USER_PAGES * VKBASE_PAGE_SIZE,
                      PROT_READ | PROT_WRITE, MAP_SHARED, ctx->mali_fd,
                      (off_t)bind.out.mmap_handle);
   if (pages == MAP_FAILED) {
      ret = -errno;
      goto fail;
   }

   uint32_t io_off = uapi_at_least(ctx->dev->uapi_major, ctx->dev->uapi_minor, 1, 35)
                        ? csi_index * CS_USER_INPUT_BLOCK_SIZE
                        : 0;
   q->user_io = pages;
   q->cs_insert = (volatile uint64_t *)((uint8_t *)pages + VKBASE_PAGE_SIZE +
                                        io_off + CS_USER_IO_INPUT_CS_INSERT);
   q->cs_extract = (volatile uint64_t *)((uint8_t *)pages + 2 * VKBASE_PAGE_SIZE +
                                         io_off + CS_USER_IO_OUTPUT_CS_EXTRACT);
   q->cs_active = (volatile uint32_t *)((uint8_t *)pages + 2 * VKBASE_PAGE_SIZE +
                                        io_off + CS_USER_IO_OUTPUT_CS_ACTIVE);
   q->csg_id = csg->id;
   q->group_handle = csg->handle;
   q->csi_index = csi_index;
   q->ring_size = ring_size;
   q->host_insert = 0;
   q->last_target_seqno = 0;

   /* Give each CSF queue its own KCPU queue to prevent cross-subqueue
    * head-of-line blocking or deadlock when waiting on CQS fences. */
   struct kbase_ioctl_kcpu_queue_new kq = {0};
   if (xioctl(ctx->mali_fd, KBASE_IOCTL_KCPU_QUEUE_CREATE, &kq) == 0) {
      q->kcpu_valid = true;
      q->kcpu_id = kq.id;
   } else {
      ret = -errno;
      goto fail;
   }
   return 0;

fail:
   if (vkbase_mali_queue_destroy(ctx, q) < 0)
      q->in_use = true; /* retain for final teardown, never reuse this slot */
   return ret;
}

int
vkbase_mali_queue_destroy(struct vkbase_context *ctx, struct vkbase_queue *q)
{
   if (q->kcpu_valid && ctx->mali_fd >= 0) {
      struct kbase_ioctl_kcpu_queue_delete del = { .id = q->kcpu_id };
      if (xioctl(ctx->mali_fd, KBASE_IOCTL_KCPU_QUEUE_DELETE, &del) < 0) {
         int err = -errno;
         vkbase_ctx_fail(ctx, "KCPU cancellation failed");
         return err;
      }
      q->kcpu_valid = false;
   }
   if (q->registered) {
      struct kbase_ioctl_cs_queue_terminate term = {
         .buffer_gpu_addr = q->ring_va,
      };
      if (xioctl(ctx->mali_fd, KBASE_IOCTL_CS_QUEUE_TERMINATE, &term) < 0) {
         int err = -errno;
         vkbase_ctx_fail(ctx, "queue termination failed");
         return err;
      }
      q->registered = false;
   }
   if (q->user_io && q->user_io != MAP_FAILED) {
      munmap(q->user_io, BASEP_QUEUE_NR_MMAP_USER_PAGES * VKBASE_PAGE_SIZE);
      q->user_io = NULL;
   }
   if (q->seqno_map) {
      vkbase_mali_free_bo(ctx->mali_fd, q->seqno_va, q->seqno_map,
                          VKBASE_PAGE_SIZE, false);
      q->seqno_map = NULL;
   }
   if (q->ring_map) {
      vkbase_mali_free_bo(ctx->mali_fd, q->ring_va, q->ring_map,
                          q->ring_size, false);
      q->ring_map = NULL;
   }
   return 0;
}

int
vkbase_mali_kcpu_signal_after_cqs_multi(struct vkbase_context *ctx,
                                        struct vkbase_queue *kcpu_q,
                                        const uint64_t *seqno_vas,
                                        const uint64_t *target_vals,
                                        uint32_t nr_objs,
                                        int *out_fence_fd)
{
   if (!kcpu_q || !kcpu_q->kcpu_valid || !seqno_vas || !target_vals ||
       !nr_objs || nr_objs > VKBASE_QUEUE_WAIT_MULTI_MAX || !out_fence_fd)
      return -EINVAL;
   if (vkbase_ctx_stopped(ctx))
      return -EIO;
   base_kcpu_queue_id kid = kcpu_q->kcpu_id;

   struct base_cqs_wait_operation_info wait_ops[VKBASE_QUEUE_WAIT_MULTI_MAX];
   struct base_cqs_wait_info wait_objs[VKBASE_QUEUE_WAIT_MULTI_MAX];
   for (uint32_t i = 0; i < nr_objs; i++) {
      wait_ops[i] = (struct base_cqs_wait_operation_info){
         .addr = seqno_vas[i],
         .val = target_vals[i],
         .operation = BASEP_CQS_WAIT_OPERATION_GT,
         .data_type = BASEP_CQS_DATA_TYPE_U64,
      };
      wait_objs[i] = (struct base_cqs_wait_info){
         .addr = seqno_vas[i],
         .val = (uint32_t)target_vals[i],
      };
   }
   struct base_fence fence_obj = {
      .basep = { .fd = -1, .stream_fd = -1 },
   };
   struct base_kcpu_command wait_cmd = {0};
   struct base_kcpu_command sig_cmd = {0};

   /* Mali r49p1 KCPU enqueue requires FENCE_SIGNAL in its own nr_commands=1
    * ioctl, while CQS_WAIT_OPERATION accepts all nr_objs in a single command. */
   bool used_op = false;
   if (!ctx->cqs_wait_op_unsupported) {
      wait_cmd.type = BASE_KCPU_COMMAND_TYPE_CQS_WAIT_OPERATION;
      wait_cmd.info.cqs_wait_operation.objs = (uintptr_t)wait_ops;
      wait_cmd.info.cqs_wait_operation.nr_objs = nr_objs;
      struct kbase_ioctl_kcpu_queue_enqueue enq = {
         .addr = (uintptr_t)&wait_cmd,
         .nr_commands = 1,
         .id = kid,
      };
      if (xioctl(ctx->mali_fd, KBASE_IOCTL_KCPU_QUEUE_ENQUEUE, &enq) == 0) {
         used_op = true;
      } else if (errno == EINVAL || errno == ENOTTY || errno == EOPNOTSUPP) {
         ctx->cqs_wait_op_unsupported = true;
      } else {
         int err = -errno;
         vkbase_log("vkbase: KCPU CQS_WAIT_OP failed: %d (id=%u nr=%u)",
                    err, kid, nr_objs);
         return err;
      }
   }

   if (!used_op) {
      for (uint32_t i = 0; i < nr_objs; i++) {
         if (target_vals[i] >= UINT32_MAX)
            return -EOVERFLOW;
      }
      memset(&wait_cmd, 0, sizeof(wait_cmd));
      wait_cmd.type = BASE_KCPU_COMMAND_TYPE_CQS_WAIT;
      wait_cmd.info.cqs_wait.objs = (uintptr_t)wait_objs;
      wait_cmd.info.cqs_wait.nr_objs = nr_objs;
      struct kbase_ioctl_kcpu_queue_enqueue enq = {
         .addr = (uintptr_t)&wait_cmd,
         .nr_commands = 1,
         .id = kid,
      };
      if (xioctl(ctx->mali_fd, KBASE_IOCTL_KCPU_QUEUE_ENQUEUE, &enq) < 0) {
         int err = -errno;
         vkbase_log("vkbase: KCPU CQS_WAIT failed: %d (id=%u nr=%u)",
                    err, kid, nr_objs);
         return err;
      }
   }

   sig_cmd.type = BASE_KCPU_COMMAND_TYPE_FENCE_SIGNAL;
   sig_cmd.info.fence.fence = (uintptr_t)&fence_obj;
   struct kbase_ioctl_kcpu_queue_enqueue enq_sig = {
      .addr = (uintptr_t)&sig_cmd,
      .nr_commands = 1,
      .id = kid,
   };
   if (xioctl(ctx->mali_fd, KBASE_IOCTL_KCPU_QUEUE_ENQUEUE, &enq_sig) < 0) {
      int err = -errno;
      vkbase_log("vkbase: KCPU FENCE_SIGNAL failed: %d (id=%u nr=%u)",
                 err, kid, nr_objs);
      return err;
   }

   if (fence_obj.basep.fd < 0)
      return -EIO;
   *out_fence_fd = fence_obj.basep.fd;
   return 0;
}

int
vkbase_mali_kcpu_signal_after_cqs(struct vkbase_context *ctx,
                                  struct vkbase_queue *q,
                                  uint64_t seqno_va,
                                  uint64_t target_val,
                                  int *out_fence_fd)
{
   if (!q || seqno_va != q->seqno_va)
      return -EINVAL;
   return vkbase_mali_kcpu_signal_after_cqs_multi(ctx, q, &seqno_va,
                                                  &target_val, 1, out_fence_fd);
}
