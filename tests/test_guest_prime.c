/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "kbase_kmod.c"
#include <assert.h>
#include <pthread.h>

static unsigned maps, closes, allocations;
static bool reject_map, reject_export, reject_query;
static int dma;
static struct kbase_kmod_dev dev;
static struct kbase_virtio_dev guest;
static struct pan_kmod_bo *shared;
static struct vkbase_ccmd_res_get_gpu_va_rsp rsp;
static const uint32_t gem = 1;

int __wrap_open(const char *path, int flags, ...);
int __wrap_open64(const char *path, int flags, ...);
int __wrap_ioctl(int fd, unsigned long req, ...);
int __wrap_vdrm_send_req(struct vdrm_device *v, struct vdrm_ccmd_req *req, bool sync);
int __wrap_open(const char *path, int flags, ...) { abort(); }
int __wrap_open64(const char *path, int flags, ...) { abort(); }
int __wrap_ioctl(int fd, unsigned long req, ...) { abort(); }
int __wrap_vdrm_send_req(struct vdrm_device *v, struct vdrm_ccmd_req *req, bool sync)
{
   assert(sync && req->cmd == VKBASE_CCMD_RES_GET_GPU_VA);
   rsp.ret = reject_query ? -EINVAL : 0;
   rsp.gpu_va = guest.arena_gpu_va;
   rsp.size = 4096;
   return 0;
}

static void *allocate(const struct pan_kmod_allocator *a, size_t n, bool transient)
{
   return calloc(1, n);
}
static void release(const struct pan_kmod_allocator *a, void *p)
{
   free(p);
}
static uint32_t handle(struct vdrm_device *v, int fd)
{
   assert(fd >= 0);
   return gem;
}
static uint32_t resource(struct vdrm_device *v, uint32_t h)
{
   assert(h == gem);
   return 7;
}
static void *map(struct vdrm_device *v, uint32_t h, size_t n, void *p)
{
   assert(h == gem && n == 4096 && !p);
   if (reject_map)
      return MAP_FAILED;
   maps++;
   return mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}
static void drop(struct vdrm_device *v, uint32_t h)
{
   assert(h == gem);
   closes++;
}
static int export_fd(struct vdrm_device *v, uint32_t h)
{
   assert(h == gem);
   return reject_export ? -1 : dup(dma);
}
static int flush(struct vdrm_device *v, uintptr_t *fence)
{
   assert(!fence);
   return 0;
}
static uint32_t create(struct vdrm_device *v, size_t n, uint32_t flags,
                       uint64_t id, uint32_t hints, struct vdrm_ccmd_req *req)
{
   assert(n == 4096);
   allocations++;
   return gem;
}
static void *repeat(void *unused)
{
   for (unsigned i = 0; i < 512; ++i) {
      struct pan_kmod_bo *copy = pan_kmod_bo_import(&dev.base, dma);
      assert(copy == shared);
      pan_kmod_bo_put(copy);
   }
   return NULL;
}
int main(void)
{
   alarm(10);
   dma = memfd_create("prime-test", MFD_CLOEXEC);
   assert(dma >= 0 && !ftruncate(dma, 4096));
   static const struct vdrm_device_funcs ops = {
      .dmabuf_to_handle = handle, .handle_to_res_id = resource,
      .bo_map = map, .bo_close = drop, .bo_export_dmabuf = export_fd,
      .flush_locked = flush, .bo_create = create,
   };
   static struct vdrm_device v;
   v.funcs = &ops;
   v.rsp_mem = (void *)&rsp;
   v.rsp_mem_len = sizeof(rsp);
   simple_mtx_init(&v.rsp_lock, mtx_plain);
   simple_mtx_init(&v.eb_lock, mtx_plain);
   guest.vdrm = &v;
   guest.arena_gpu_va = 4096;
   guest.arena_size = 4096;
   guest.caps = VKBASE_CAP_ARENA_IO_COHERENT;
   assert(mtx_init(&guest.cache_lock, mtx_plain) == thrd_success);
   guest.cache_lock_init = true;

   static const struct pan_kmod_allocator a = {.zalloc = allocate, .free = release};
   struct pan_kmod_dev *b = &dev.base;
   b->allocator = &a;
   b->ops = &kbase_kmod_ops;
   dev.virtio = &guest;
   simple_mtx_init(&b->handle_to_bo.lock, mtx_plain);
   util_sparse_array_init(&b->handle_to_bo.array, sizeof(struct pan_kmod_bo *), 512);
   util_sparse_array_init(&dev.prime_to_bo, sizeof(struct pan_kmod_bo *), 512);

   shared = pan_kmod_bo_import(b, dma);
   assert(shared && shared->handle == 1 && maps == 1);
   assert(*(struct pan_kmod_bo **)util_sparse_array_get(&b->handle_to_bo.array, 1) == shared);
   reject_map = true;
   pthread_t threads[4];
   for (unsigned i = 0; i < 4; ++i)
      assert(!pthread_create(&threads[i], NULL, repeat, NULL));
   for (unsigned i = 0; i < 4; ++i)
      assert(!pthread_join(threads[i], NULL));
   assert(!closes && maps == 1 && dev.next_handle == 1 && shared->refcnt == 1);
   pan_kmod_bo_put(shared);
   assert(closes == 1 && !guest.hv_cache_bytes);

   assert(!pan_kmod_bo_import(b, dma) && errno == ENOMEM && closes == 2);
   reject_map = false;
   reject_query = true;
   assert(!pan_kmod_bo_import(b, dma) && errno == EINVAL && closes == 3);
   reject_query = false;
   struct pan_kmod_vm vm = {.dev = b};
   shared = pan_kmod_bo_alloc(b, &vm, 4096, 0);
   assert(shared && shared->handle != gem && allocations == 1);
   reject_export = true;
   assert(pan_kmod_bo_export(shared) < 0);
   pan_kmod_bo_put(shared);
   assert(guest.hv_cache_bytes == 4096 && closes == 3);
   shared = pan_kmod_bo_alloc(b, &vm, 4096, 0);
   assert(shared && !guest.hv_cache_bytes && allocations == 1);
   reject_export = false;
   int fd = pan_kmod_bo_export(shared);
   assert(fd >= 0);
   struct pan_kmod_bo *copy = pan_kmod_bo_import(b, fd);
   assert(shared == copy && copy->refcnt == 2);
   close(fd);
   pan_kmod_bo_put(shared);
   assert(closes == 3);
   pan_kmod_bo_put(copy);
   assert(closes == 4 && !guest.hv_cache_bytes);
   shared = pan_kmod_bo_import(b, dma);
   assert(shared && shared->handle != gem);
   dev.next_handle = UINT32_MAX;
   copy = pan_kmod_bo_import(b, dma);
   assert(copy == shared);
   pan_kmod_bo_put(copy);
   pan_kmod_bo_put(shared);
   assert(closes == 5);
   assert(!pan_kmod_bo_import(b, dma) && errno == ENOSPC && closes == 6);
   assert(!*(struct pan_kmod_bo **)util_sparse_array_get(&dev.prime_to_bo, gem));

   util_sparse_array_finish(&dev.prime_to_bo);
   util_sparse_array_finish(&b->handle_to_bo.array);
   simple_mtx_destroy(&b->handle_to_bo.lock);
   simple_mtx_destroy(&v.eb_lock);
   simple_mtx_destroy(&v.rsp_lock);
   mtx_destroy(&guest.cache_lock);
   close(dma);
   puts("PASS PRIME: 2048 concurrent reimports, GEM reuse, export/cache, map/query failure, ID exhaustion");
   return 0;
}
