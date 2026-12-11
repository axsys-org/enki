#include "axsys/fd.h"

#include "axsys/assume.h"

#include <errno.h>
#include <stdint.h>
#ifndef ENKI_WASM
#include <pthread.h>
#include <sys/socket.h>
#endif
#include <unistd.h>

#ifdef ENKI_WASM
#define AX_FD_LOCK()   ((void)0)
#define AX_FD_UNLOCK() ((void)0)
#else
static pthread_mutex_t ax_fd_mu = PTHREAD_MUTEX_INITIALIZER;
#define AX_FD_LOCK()   pthread_mutex_lock(&ax_fd_mu)
#define AX_FD_UNLOCK() pthread_mutex_unlock(&ax_fd_mu)
#endif

ax_fd_table ax_global_fd_table = {
    .next = 3,
    .slots =
        {
            [0] = {.live = true, .fd = 0, .refs = 1},
            [1] = {.live = true, .fd = 1, .refs = 1},
            [2] = {.live = true, .fd = 2, .refs = 1},
        },
};

size_t ax_fd_add(int fd) {
  AX_FD_LOCK();
  if (ax_global_fd_table.next < AX_FD_MAX) {
    size_t hdl = ax_global_fd_table.next++;
    ax_global_fd_table.slots[hdl] =
        (ax_fd_slot){.live = true, .fd = fd, .refs = 1};
    AX_FD_UNLOCK();
    return hdl;
  }
  for (size_t k = 0; k < AX_FD_MAX; k++) {
    ax_fd_slot* slot = &ax_global_fd_table.slots[k];
    if (!slot->live && !slot->closing && slot->refs == 0) {
      slot->fd = fd;
      slot->refs = 1;
      slot->live = true;
      AX_FD_UNLOCK();
      return k;
    }
  }
  AX_FD_UNLOCK();
  return AX_FD_INVALID;
}

int ax_fd_get(size_t hdl) {
  if (hdl >= AX_FD_MAX)
    return -1;
  AX_FD_LOCK();
  ax_fd_slot* slot = &ax_global_fd_table.slots[hdl];
  int fd = slot->live ? slot->fd : -1;
  AX_FD_UNLOCK();
  return fd;
}

int ax_fd_acquire(size_t hdl, int* out_fd) {
  if (hdl >= AX_FD_MAX || out_fd == NULL)
    return -1;
  AX_FD_LOCK();
  ax_fd_slot* slot = &ax_global_fd_table.slots[hdl];
  if (!slot->live || slot->refs == SIZE_MAX) {
    AX_FD_UNLOCK();
    return -1;
  }
  slot->refs++;
  *out_fd = slot->fd;
  AX_FD_UNLOCK();
  return 0;
}

static int ax_fd_finish_close(size_t hdl, int fd) {
  int rc = close(fd);
  AX_FD_LOCK();
  ax_fd_slot* slot = &ax_global_fd_table.slots[hdl];
  slot->fd = -1;
  slot->closing = false;
  AX_FD_UNLOCK();
  return rc;
}

int ax_fd_close(size_t hdl) {
  if (hdl >= AX_FD_MAX) {
    errno = EMFILE;
    return -1;
  }
  AX_FD_LOCK();
  ax_fd_slot* slot = &ax_global_fd_table.slots[hdl];
  if (!slot->live) {
    AX_FD_UNLOCK();
    errno = EBADF;
    return -1;
  }
  slot->live = false;
  ax_assume(slot->refs > 0, "live fd slot has no owner reference");
  bool borrowed = slot->refs > 1;
  int fd = slot->fd;
  AX_FD_UNLOCK();

  /* Keep the owner's reference through shutdown so a borrower finishing
   * concurrently cannot close and recycle fd underneath us. */
#ifndef ENKI_WASM
  if (borrowed)
    (void)shutdown(fd, SHUT_RDWR); /* Non-sockets retain deferred close. */
#else
  (void)borrowed;
  (void)fd;
#endif
  return ax_fd_release(hdl);
}

int ax_fd_retain(size_t hdl) {
  if (hdl >= AX_FD_MAX)
    return -1;
  AX_FD_LOCK();
  ax_fd_slot* slot = &ax_global_fd_table.slots[hdl];
  if (!slot->live || slot->refs == SIZE_MAX) {
    AX_FD_UNLOCK();
    return -1;
  }
  slot->refs++;
  AX_FD_UNLOCK();
  return 0;
}

int ax_fd_release(size_t hdl) {
  if (hdl >= AX_FD_MAX)
    return -1;
  AX_FD_LOCK();
  ax_fd_slot* slot = &ax_global_fd_table.slots[hdl];
  if (slot->refs == 0) {
    AX_FD_UNLOCK();
    return -1;
  }
  slot->refs--;
  if (slot->refs != 0) {
    AX_FD_UNLOCK();
    return 0;
  }
  slot->live = false;
  int fd = slot->fd;
  slot->closing = true;
  AX_FD_UNLOCK();
  return ax_fd_finish_close(hdl, fd);
}
