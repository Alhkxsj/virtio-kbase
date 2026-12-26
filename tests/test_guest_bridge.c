/* SPDX-License-Identifier: MIT
 * Compile with Mesa build-virtio's kbase_virtio.c flags and the host headers.
 * Simulated transport only. Physical device access is a test failure.
 */
#include "kbase_virtio.h"
#include "vkbase_internal.h"
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>

static struct vkbase_context host;
static struct vkbase_device device;
static unsigned flushes;
static int pipefd[2];
static int inject;
static struct kbase_virtio_dev guest;
static int arm(struct vdrm_device *d, struct vdrm_execbuf_params *p,
               void *command, unsigned size)
{
   (void)d; (void)size;
   assert(((struct vdrm_ccmd_req *)command)->cmd == VKBASE_CCMD_QUEUE_WAIT);
   assert(!pipe(pipefd));
   p->fence_fd = pipefd[0];
   return 0;
}
static void *retire(void *arg)
{
   (void)arg;
   mtx_lock(&guest.cache_lock);
   ++guest.queue_generation[0];
   assert(write(pipefd[1], "x", 1) == 1);
   close(pipefd[1]);
   mtx_unlock(&guest.cache_lock);
   return NULL;
}
static void *query(void *arg)
{
   uint32_t id = *(uint32_t *)arg;
   for (int i = 0; i < 512; ++i) {
      struct vkbase_ccmd_queue_status_rsp st;
      assert(!kbase_virtio_queue_status(&guest,id,&st));
      assert(st.current_seqno == (id == 1 ? 1024 : 77));
      assert(st.cs_insert == (id == 1 ? host.queues[0].host_insert : 4096));
   }
   return NULL;
}
int __wrap_ioctl(int fd, unsigned long req, ...);
int __wrap_open(const char *path, int flags, ...);
int __wrap_ioctl(int fd, unsigned long req, ...)
{
   (void)fd; (void)req;
   abort();
}
int __wrap_open(const char *path, int flags, ...)
{
   (void)path; (void)flags;
   abort();
}

static int flush(struct vdrm_device *d, uintptr_t *fence)
{
   if (!d->reqbuf_len)
      return 0;
   if (inject) {
      d->reqbuf_len = d->reqbuf_cnt = 0;
      if (inject == 1)
         return -EIO;
      assert(fence);
      *fence = 42;
      return 0;
   }
   ++flushes;
   int rc = vkbase_ctx_submit_ccmd(&host,d->reqbuf,d->reqbuf_len,NULL);
   /* Simulate transport completion even when the host reports an error.
    * Do not synthesize success by advancing the shared command sequence. */
   assert(rc == 0 || (vkbase_ctx_failed(&host) && !vkbase_device_failed(&device)));
   d->reqbuf_len = d->reqbuf_cnt = 0;
   if (fence)
      *fence = 42;
   return 0;
}
static void wait_done(struct vdrm_device *d, uintptr_t fence)
{
   (void)d;
   assert(fence == 42);
   sched_yield();
}

static void test_vector_submit(void)
{
   static struct vkbase_shmem sh;
   struct vdrm_device transport = { .shmem = &sh.base };
   struct kbase_virtio_dev vdev = { .vdrm = &transport, .caps = VKBASE_CAP_FAST_RING };
   simple_mtx_init(&transport.eb_lock, mtx_plain);
   assert(mtx_init(&vdev.cache_lock, mtx_plain) == thrd_success);
   vdev.cache_lock_init = true;
   sh.host_awake = 1;
   sh.fast_head = sh.fast_tail = VKBASE_FAST_RING_SIZE - 32;
   uint64_t a[] = { 4, 8 }, b[] = { 16, 32, 64 };
   const void *parts[] = { a, b };
   size_t bytes = sizeof(a) + sizeof(b);
   struct vkbase_csf_submit_entry e[] = {
      { .queue_id = 1, .target_seqno = 1, .cmd_size = sizeof(a) },
      { .queue_id = 2, .target_seqno = 1, .cmd_size = sizeof(b) },
   };
   assert(kbase_virtio_csf_submit(&vdev, e, 2, parts, bytes, false, NULL) == -1);
   assert(errno == EINVAL && sh.fast_head == sh.fast_tail);
   e[1].cmd_offset = sizeof(a);
   assert(kbase_virtio_csf_submit(&vdev, e, 2, parts, bytes-1, false, NULL) == -1);
   assert(errno == EINVAL && sh.fast_head == sh.fast_tail);
   assert(!kbase_virtio_csf_submit(&vdev, e, 2, parts, bytes, false, NULL));
   struct vkbase_fast_submit_hdr hdr;
   memcpy(&hdr, sh.fast_ring, sizeof(hdr));
   assert(hdr.nr_entries == 2 && hdr.total_len == sizeof(hdr) + sizeof(e) + bytes);
   assert(sh.fast_head == VKBASE_FAST_RING_SIZE + hdr.total_len);
   const uint8_t *buf = sh.fast_ring + sizeof(hdr);
   assert(!memcmp(buf, e, sizeof(e)));
   assert(!memcmp(buf + sizeof(e), a, sizeof(a)));
   assert(!memcmp(buf + sizeof(e) + sizeof(a), b, sizeof(b)));
   mtx_destroy(&vdev.cache_lock);
   simple_mtx_destroy(&transport.eb_lock);
}

int main(void)
{
   alarm(10);
   test_vector_submit();
   static struct { struct vkbase_shmem sh; uint8_t rsp[4096]; } mem;
   static uint8_t ring[65536], data[184];
   const void *commands[] = { data };
   static uint64_t insert, extract, seqno[2];
   static uint32_t active = 1, bell;
   static const struct vdrm_device_funcs ops = {
      .execbuf_locked = arm, .flush_locked = flush, .wait_fence = wait_done,
   };
   static struct vdrm_device d;
   d.funcs = &ops;
   d.shmem = &mem.sh.base;
   d.context_status = &mem.sh.context_status;
   d.rsp_mem = mem.rsp;
   d.rsp_mem_len = sizeof(mem.rsp);
   simple_mtx_init(&d.eb_lock, mtx_plain);
   simple_mtx_init(&d.rsp_lock, mtx_plain);
   guest.vdrm = &d;
   guest.caps = VKBASE_CAP_SUBMIT_ACK | VKBASE_CAP_EVENT_IO;
   assert(mtx_init(&guest.cache_lock, mtx_plain) == thrd_success);
   guest.cache_lock_init = true;
   assert(!pthread_mutex_init(&device.status_lock,NULL));
   assert(!pthread_mutex_init(&host.lock,NULL));
   host.dev = &device;
   host.active_queue_mask = 1;
   device.dvfs_last_send_ns = UINT64_MAX;
   device.dvfs_sock = -1;
   host.mali_fd = -1;
   assert(!vkbase_ctx_set_shmem(&host,&mem,sizeof(mem)));
   host.queues[0] = (struct vkbase_queue) {
      .id = 1, .in_use = true, .ring_size = sizeof(ring), .ring_map = ring,
      .seqno_map = seqno, .ring_io_coherent = true, .seqno_io_coherent = true,
      .ring_va = 0x80000000, .seqno_va = 0x80010000,
      .cs_insert = &insert, .cs_extract = &extract, .cs_active = &active,
      .user_io = &bell,
   };
   struct vkbase_csf_submit_entry e = { .queue_id = 1, .cmd_size = sizeof(data) };
   for (int i=1; i<=1024; ++i) {
      e.target_seqno = i;
      assert(!kbase_virtio_csf_submit(&guest,&e,1,commands,sizeof(data),false,NULL));
      extract = insert;
      seqno[0] = i;
   }
   assert(flushes == 1024 && !mem.sh.context_status);
   e.target_seqno++;
   extract -= 65536-4096;
   uint64_t old = insert;
   assert(kbase_virtio_csf_submit(&guest,&e,1,commands,sizeof(data),false,NULL) == -1);
   assert(errno == EAGAIN && insert == old && !mem.sh.context_status);
   extract = insert;
   assert(!kbase_virtio_csf_submit(&guest,&e,1,commands,sizeof(data),false,NULL));
   mtx_lock(&guest.cache_lock);
   assert(!kbase_virtio_queue_wait(&guest,1,1024,0,NULL,&guest.cache_lock));
   pthread_t a,b;
   assert(!pthread_create(&a,NULL,retire,NULL));
   assert(kbase_virtio_queue_wait(&guest,1,1025,UINT64_MAX,NULL,&guest.cache_lock) == -1);
   assert(errno == ECANCELED);
   mtx_unlock(&guest.cache_lock);
   assert(!pthread_join(a,NULL));

   uint64_t other[2] = {77,0};
   host.queues[1] = host.queues[0];
   host.queues[1].id = 2;
   host.queues[1].completed_seqno = 0;
   host.queues[1].host_insert = 4096;
   host.queues[1].seqno_map = other;
   host.queues[1].last_target_seqno = 77;
   d.rsp_mem_len = sizeof(struct vkbase_ccmd_queue_status_rsp);
   assert(!pthread_create(&a,NULL,query,&host.queues[0].id));
   assert(!pthread_create(&b,NULL,query,&host.queues[1].id));
   assert(!pthread_join(a,NULL) && !pthread_join(b,NULL));
   d.rsp_mem_len = sizeof(mem.rsp);
   host.queues[1].in_use = false;

   uint64_t cells[16] = {0}, shadow[16] = {4, 0, 1};
   host.bos[1] = (struct vkbase_bo){.kind = VKBASE_BO_GPU_ONLY, .id = 1,
      .flags = VKBASE_BO_FLAG_CSF_EVENT, .cpu_map = cells, .size = sizeof(cells)};
   assert(!kbase_virtio_event_io(&guest,1,0,shadow,128,true));
   assert(cells[0] == 4 && cells[2] == 1);
   cells[1] = 9;
   shadow[0] = 22;
   assert(!kbase_virtio_event_io(&guest,1,0,shadow,8,true));
   assert(cells[1] == 9 && cells[0] == 22);
   cells[0] = 23;
   assert(!kbase_virtio_event_io(&guest,1,0,shadow,16,false));
   assert(shadow[0] == 23 && shadow[1] == 9);

   guest.caps |= VKBASE_CAP_EVENT_READ;
   unsigned initial = flushes;
   assert(!kbase_virtio_event_io(&guest,1,0,shadow,16,false));
   assert(flushes == initial + 1 && mem.sh.event_request == 0);
   mem.sh.host_awake = 1;
   mem.sh.base.rsp_mem_offset = offsetof(struct vkbase_shmem, event_request);
   assert(!kbase_virtio_event_io(&guest,1,0,shadow,16,false));
   assert(flushes == initial + 2 && !mem.sh.event_request);
   mem.sh.base.rsp_mem_offset = sizeof(mem.sh);
   guest.event_read_busy = true;
   assert(!kbase_virtio_event_io(&guest,1,0,shadow,16,false));
   assert(flushes == initial + 3 && !mem.sh.event_request);
   guest.event_read_busy = false;
   mem.sh.event_request = mem.sh.event_reply = UINT64_MAX;
   assert(!kbase_virtio_event_io(&guest,1,0,shadow,16,false));
   assert(flushes == initial + 4 && mem.sh.event_request == 1);
   cells[0] = 29;
   assert(!kbase_virtio_event_io(&guest,1,0,shadow,16,false));
   assert(flushes == initial + 5 && shadow[0] == 29 && shadow[1] == 9);
   assert(mem.sh.event_request == 1 && mem.sh.event_reply == UINT64_MAX);
   assert(!pthread_mutex_init(&host.worker_lock, NULL));
   assert(!pthread_cond_init(&host.worker_cond, NULL));
   host.worker_lock_init = true;
   mem.sh.host_awake = 0;
   vkbase_ctx_worker_wake(&host);
   assert(host.worker_started);
   while (__atomic_load_n(&mem.sh.event_reply, __ATOMIC_ACQUIRE) != 1)
      sched_yield();
   assert(mem.sh.event_valid && mem.sh.event_words[0] == 29 && mem.sh.event_words[1] == 9);
   unsigned start = flushes;
   for (unsigned i = 0; i < 1024; ++i) {
      __atomic_store_n(&cells[0], i, __ATOMIC_RELEASE);
      __atomic_store_n(&cells[1], ~((uint64_t)i), __ATOMIC_RELEASE);
      if (!__atomic_load_n(&mem.sh.host_awake, __ATOMIC_ACQUIRE))
         vkbase_ctx_worker_wake(&host);
      assert(!kbase_virtio_event_io(&guest,1,0,shadow,16,false));
      assert(shadow[0] == i && shadow[1] == ~((uint64_t)i));
   }
   printf("shared event reads %u/1024\n", 1024 - (flushes - start));
   assert(flushes - start < 1024);
   uint64_t bad = ((uint64_t)2000 << 32) | 8193;
   __atomic_store_n(&mem.sh.event_request, bad, __ATOMIC_RELEASE);
   vkbase_ctx_worker_wake(&host);
   while (__atomic_load_n(&mem.sh.event_reply, __ATOMIC_ACQUIRE) != bad)
      sched_yield();
   assert(!mem.sh.event_valid);
   vkbase_ctx_worker_stop(&host);
   host.worker_lock_init = false;
   pthread_cond_destroy(&host.worker_cond);
   pthread_mutex_destroy(&host.worker_lock);
   guest.caps &= ~VKBASE_CAP_EVENT_READ;

   static uint8_t upload[16007], gpu[16016];
   memset(upload,0x67,sizeof(upload));
   host.bos[2] = (struct vkbase_bo){.kind = VKBASE_BO_GPU_ONLY, .id = 2,
      .flags = VKBASE_BO_FLAG_GPU_EXEC, .cpu_map = gpu, .size = sizeof(gpu)};
   assert(!kbase_virtio_bo_write(&guest,2,8,upload,sizeof(upload)));
   struct vkbase_ccmd_queue_status_rsp st;
   assert(!kbase_virtio_queue_status(&guest,1,&st));
   assert(!memcmp(upload,gpu+8,sizeof(upload)) && gpu[7] == 0 && gpu[16015] == 0);

   struct vdrm_ccmd_req oversized = {.len = UINT32_MAX};
   assert(vdrm_send_req(&d,&oversized,false) == -EMSGSIZE && !d.reqbuf_len);
   inject = 1;
   static uint8_t split[17000];
   assert(kbase_virtio_bo_write(&guest,2,0,split,sizeof(split)) < 0);
   assert(d.transport_failed && kbase_virtio_csf_submit(&guest,&e,1,commands,sizeof(data),false,NULL) < 0);
   d.transport_failed = false;
   inject = 2;
   assert(kbase_virtio_queue_status(&guest,1,&st) < 0 && d.transport_failed);
   d.transport_failed = false;
   inject = 0;
   unsigned before = flushes;
   /* Duplicated target is terminal, and vdrm_host_sync must not spin. */
   assert(kbase_virtio_csf_submit(&guest,&e,1,commands,sizeof(data),false,NULL) == -1);
   assert(errno == EIO && mem.sh.context_status && flushes == before+1);
   assert(kbase_virtio_queue_wait(&guest,1,1024,0,NULL,&guest.cache_lock) == -1 && errno == EIO);
   assert(kbase_virtio_context_status(&guest) == -1 && errno == EIO);
   int fd = 9;
   assert(kbase_virtio_export_sync_file(&guest,NULL,NULL,0,&fd) == -1 && fd == -1);
   assert(flushes == before+1);
   vkbase_ctx_clear_shmem(&host,NULL);
   assert(!device.mapped);
   mem.sh.context_status = 0;
   vkbase_ctx_fail(&host,"late event");
   assert(!mem.sh.context_status);
   puts("Mesa/host bridge: 1024 submissions, 1024 concurrent replies, cancellation, event I/O, split upload, lost ACK, ring retry and failed context passed");
   return 0;
}
