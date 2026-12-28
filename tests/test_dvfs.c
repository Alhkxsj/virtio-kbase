// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#undef NDEBUG
#include "vkbase_internal.h"
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int server = -1, attempts;
static uint64_t now = 10000000000ull;
int __wrap_clock_gettime(clockid_t id, struct timespec *ts)
{
   assert(id == CLOCK_MONOTONIC);
   *ts = (struct timespec){now / 1000000000ull, now % 1000000000ull};
   return 0;
}

int __wrap_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
   const struct sockaddr_un *un = (const struct sockaddr_un *)addr;
   static const char name[] = "\0panvk-kbase-powerd";
   assert(un->sun_family == AF_UNIX);
   assert(len == offsetof(struct sockaddr_un, sun_path) + sizeof(name) - 1);
   assert(!memcmp(un->sun_path, name, sizeof(name) - 1));
   attempts++;
   if (attempts == 1) {
      errno = ECONNREFUSED;
      return -1;
   }
   int pair[2];
   assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0);
   assert(dup2(pair[0], fd) == fd);
   close(pair[0]);
   server = pair[1];
   return 0;
}

int main(void)
{
   struct vkbase_device dev = { .dvfs_sock = -1, .dvfs_lock = PTHREAD_MUTEX_INITIALIZER,
                                .usage_lock = PTHREAD_MUTEX_INITIALIZER };
   uint32_t wire[18];
   vkbase_dvfs_notify_submit(&dev, 3);
   assert(dev.dvfs_sock < 0 && attempts == 1);
   now += 30000000;
   vkbase_dvfs_notify_submit(&dev, 2);
   assert(attempts == 1);
   now += 250000000;
   vkbase_dvfs_notify_submit(&dev, 1);
   assert(attempts == 2 && server >= 0);
   assert(recv(server, wire, sizeof(wire), 0) == sizeof(wire));
   assert(wire[0] == 0x50574b50u && wire[6] == 6);
   close(server);
   now += 30000000;
   vkbase_dvfs_notify_submit(&dev, 1);
   assert(dev.dvfs_sock < 0);
   now += 30000000;
   vkbase_dvfs_notify_submit(&dev, 1);
   assert(attempts == 3);
   assert(recv(server, wire, sizeof(wire), 0) == sizeof(wire) && wire[6] == 8);
   vkbase_dvfs_close(&dev);
   assert(recv(server, wire, sizeof(wire), 0) == 0);
   close(server);
   return 0;
}
