#include "kbase_csf.c"
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
static struct kbase_virtio_dev guest;
struct kbase_virtio_dev *kbase_kmod_dev_virtio(const struct pan_kmod_dev *dev)
{
    return &guest;
}
static uint64_t nano(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC_RAW, &t);
   return t.tv_sec * 1000000000ull + t.tv_nsec;
}
int main(void) {
   static struct vkbase_shmem sh;
   static struct vdrm_device d;
   d.shmem=&sh.base;
   d.context_status=&sh.context_status;
   simple_mtx_init(&d.eb_lock,mtx_plain);
   guest.vdrm=&d;
   guest.caps=VKBASE_CAP_FAST_RING;
   if (mtx_init(&guest.cache_lock,mtx_plain)) abort();
   guest.cache_lock_init=true;
   sh.host_awake=1;
   static struct kbase_csf_context ctx;
   if (mtx_init(&ctx.lock,mtx_plain)) abort();
   struct kbase_csf_queue q[4]={0};
   struct kbase_csf_submit_entry e[4]={0};
   uint64_t payload[4][112];
   for(unsigned i=0;i<4;i++){
     q[i].ctx=&ctx; q[i].virtio_queue_id=i+1;
     memset(payload[i], 23+i,sizeof(payload[i]));
     e[i].commands=payload[i];e[i].queue=&q[i];
   }
   for (unsigned n=1;n<=4;n*=2) for(unsigned bytes=64;bytes<=896;bytes=bytes==64?256:bytes+640) {
     for(unsigned i=0;i<n;i++)e[i].size=bytes;
     unsigned loops=100000;
     uint64_t start=nano();
     for(unsigned j=0;j<loops;j++) {
        for(unsigned i=0;i<n;i++) e[i].target++;
        if(kbase_csf_submit(e,n)) {perror("submit");return 1;}
        sh.fast_tail=sh.fast_head;
     }
     uint64_t end=nano();
     size_t offset=(sh.fast_head-n*bytes)&VKBASE_FAST_RING_MASK;
     for (unsigned i=0;i<n;i++)
       if (memcmp(sh.fast_ring+offset+i*bytes,payload[i],bytes))abort();
     printf("%u,%u,%.2f\n",n,bytes,(end-start)/(double)loops);
   }
}
