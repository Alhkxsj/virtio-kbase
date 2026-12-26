"""Compile two source fragments against memory-only fixtures. No renderer."""
from pathlib import Path
import subprocess, tempfile
root=Path(__file__).resolve().parents[2]
q=(root/'qemu-gzvm/hw/display/virtio-gpu-kbase.c').read_text()
display=q[q.index('static bool vkbase_sync_arena_for_display'):q.index('static void vkbase_copy_guest_blob_rect')]
m=(root/'mesa-virtio/src/panfrost/vulkan/csf/panvk_kbase_compute_queue.inc').read_text()
start=m.index('   if (renew_heap) {\n      struct kbase_kmod_heap *old')
heap=m[start:m.index('   /* Waits the signal entry',start)]
source=r"""
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <time.h>
#include <errno.h>
typedef struct {bool fence_failed; void *vkdev; int *ctxs;} VirtIOGPUKbase;
typedef struct {int *ctxs; unsigned i;} GHashTableIter;
typedef void *gpointer;
static void g_hash_table_iter_init(GHashTableIter *it,int *c){*it=(GHashTableIter){c,0};}
static bool g_hash_table_iter_next(GHashTableIter *it,void *k,void **v){
   assert(!k); if(it->i==3)return false; *v=&it->ctxs[it->i++]; return true;
}
struct vkbase_arena_info {uint64_t size;};
static int failed,cleans,drains;
static uint64_t end;
static void vkbase_device_get_arena(void *d,struct vkbase_arena_info *a){assert(d);a->size=4096;}
static bool vkbase_device_failed(void *d){assert(d);return failed!=0;}
static int vkbase_ctx_drain_until(void *c,uint64_t t) {
   if(!drains)end=t;
   assert(t==end);
   ++drains;
   int e=*(int*)c;
   if(e==1){failed=1;return 0;}
   return e;
}
static void vkbase_arena_invalidate_cpu(void *d,uint64_t off,uint64_t len){
   assert(d && off==8 && len==4088); ++cleans;
}
""" +display+r"""
#define VK_SUCCESS 0
struct kbase_kmod_heap { int id; };
struct kbase_compute_entry { int id; };
struct queue {struct {struct kbase_kmod_heap *heap,*retired_heap; bool hide_retire_enabled;} kbase; int vk;};
static int state,mode;
static int kbase_compute_execute(struct queue *q,const struct kbase_compute_entry **e,int n,bool wait) {
  assert(!state && wait && n==2 && e[0]->id==0 && e[1]->id==1 && q->kbase.heap->id==2);
  state=1;
  return mode==1?-1:0;
}
static void kbase_graphics_heap_desc(struct queue *q,struct kbase_kmod_heap *h){
  assert(state==1 && q->kbase.heap==h); state=2;
}
static void pan_kmod_flush_bo_map_syncs(void *p){assert(p && state==2);state=3;}
static bool kbase_retire_heap_async(struct queue *q,struct kbase_kmod_heap *h){
  assert(q->kbase.retired_heap==h && state==3); return mode==2;
}
static int kbase_kmod_heap_destroy(struct kbase_kmod_heap *h){assert(state==3 && h->id==1); state=4;return mode==3;}
static bool kbase_hide_timing_enabled(void){return false;}
static uint64_t os_time_get_nano(void){return 0;}
static int vk_queue_set_lost(int *p,const char *s){assert(p && s);return -2;}
static void renew(void) {
   struct {struct {bool quarantined;} kbase; struct {void *dev;} kmod;} d={0},*dev=&d;
   d.kmod.dev=&d;
   struct kbase_kmod_heap old_heap={1},next={2},*replacement=&next;
   struct queue q={0},*queue=&q;
   queue->kbase.heap=&old_heap;
   queue->kbase.hide_retire_enabled=mode>=2;
   struct kbase_compute_entry rearm[2]={{0},{1}};
   int result=0;
   bool renew_heap=true;
   state=0;
"""+heap+r"""
out:
   assert(state==(mode==1?1:mode==2?3:4));
   assert(result==(mode==1?-1:mode==3?-2:0));
   assert(dev->kbase.quarantined==(mode==3));
   assert(queue->kbase.retired_heap==((mode==1 || mode==3)?&old_heap:NULL));
}
int main(void) {
   int c[3]={0,0,0};
   VirtIOGPUKbase k={false,c,c};
   assert(!vkbase_sync_arena_for_display(&k,8,4089));
   assert(!vkbase_sync_arena_for_display(&k,UINT64_MAX,8));
   k.fence_failed=true;
   assert(!vkbase_sync_arena_for_display(&k,8,4088));
   assert(!cleans && !drains);
   k.fence_failed=false;
   c[1]=-ETIMEDOUT;
   assert(!vkbase_sync_arena_for_display(&k,8,4088) && drains==2 && !cleans);
   drains=0; c[1]=0; c[2]=1;
   assert(!vkbase_sync_arena_for_display(&k,8,4088) && drains==3 && !cleans);
   drains=failed=c[2]=0;
   assert(vkbase_sync_arena_for_display(&k,8,4088) && drains==3 && cleans==1);
   k.ctxs=NULL;
   assert(vkbase_sync_arena_for_display(&k,8,4088) && drains==3 && cleans==2);
   for(mode=0;mode<4;++mode)renew();
   puts("7 display cases and 4 heap renewal order cases passed");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    binary=Path(tmp)/'test'
    subprocess.run(['cc','-x','c','-','-Wall','-Wextra','-Werror','-fsanitize=undefined','-fno-sanitize-recover=all','-o',binary],input=source,text=True,check=True)
    subprocess.run([binary],check=True,timeout=5)
