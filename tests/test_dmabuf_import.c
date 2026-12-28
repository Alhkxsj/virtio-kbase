/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include "vkbase_internal.h"

static int imports, frees;
static bool drop_local;
int __wrap_ioctl(int fd, unsigned long cmd, ...)
{
   assert(fd == 12);
   va_list ap;
   va_start(ap, cmd);
   void *arg = va_arg(ap, void *);
   va_end(ap);
   if (cmd == KBASE_IOCTL_MEM_FREE) {
      assert(((struct kbase_ioctl_mem_free *)arg)->gpu_addr == 0x1000000);
      frees++;
      return 0;
   }
   assert(cmd == KBASE_IOCTL_MEM_IMPORT);
   union kbase_ioctl_mem_import *imp = arg;
   assert(imp->in.type == BASE_MEM_IMPORT_TYPE_UMM);
   assert(*(int *)(uintptr_t)imp->in.phandle == 15);
   assert(imp->in.flags & BASE_MEM_IMPORT_SHARED);
   assert(imp->in.flags & BASE_MEM_COHERENT_LOCAL);
   assert(!(imp->in.flags & BASE_MEM_COHERENT_SYSTEM));
   imports++;
   imp->out.flags = drop_local ? 0 : BASE_MEM_COHERENT_LOCAL;
   imp->out.gpu_va = 0x1000000;
   imp->out.va_pages = 1;
   return 0;
}

int main(void)
{
   uint64_t va = 0;
   void *map = NULL;
   assert(vkbase_mali_import_dmabuf(12, 15, 4096, &va, &map) == 0);
   assert(va == 0x1000000 && imports == 1 && frees == 0);
   drop_local = true;
   va = 0;
   assert(vkbase_mali_import_dmabuf(12, 15, 4096, &va, &map) == -EOPNOTSUPP);
   assert(!va && imports == 2 && frees == 1);
   return 0;
}
