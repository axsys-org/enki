#include "test.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "axsys/fd.h"

TEST(axsys_fd, close_defers_until_blocking_borrow_finishes) {
  int pipe_fd[2];
  ASSERT_EQ(pipe(pipe_fd), 0);
  size_t handle = ax_fd_add(pipe_fd[0]);
  ASSERT_NEQ(handle, AX_FD_INVALID);

  int borrowed = -1;
  ASSERT_EQ(ax_fd_acquire(handle, &borrowed), 0);
  ASSERT_EQ(borrowed, pipe_fd[0]);
  ASSERT_EQ(ax_fd_close(handle), 0);
  ASSERT_EQ(ax_fd_get(handle), -1); /* new effects see a closed handle */

  uint8_t sent = 42, received = 0;
  ASSERT_EQ(write(pipe_fd[1], &sent, 1), 1);
  ASSERT_EQ(read(borrowed, &received, 1), 1);
  ASSERT_EQ(received, sent); /* the in-flight effect retained the fd */
  ASSERT_EQ(ax_fd_release(handle), 0);
  ASSERT_EQ(close(pipe_fd[1]), 0);
}

typedef struct socket_reader {
  int fd;
  ssize_t nread;
} socket_reader;

static void* read_until_close(void* arg) {
  socket_reader* reader = arg;
  char byte = 'R';
  if (write(reader->fd, &byte, 1) == 1) {
    do {
      reader->nread = read(reader->fd, &byte, 1);
    } while (reader->nread < 0 && errno == EINTR);
  }
  return NULL;
}

TEST(axsys_fd, close_wakes_socket_reader_with_peer_still_open) {
  int pair[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
  struct timeval timeout = {.tv_sec = 3};
  for (size_t i = 0; i < 2; i++)
    ASSERT_EQ(
        setsockopt(pair[i], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)),
        0);
  size_t handle = ax_fd_add(pair[0]);
  ASSERT_NEQ(handle, AX_FD_INVALID);
  socket_reader reader = {.nread = -1};
  ASSERT_EQ(ax_fd_acquire(handle, &reader.fd), 0);
  pthread_t thread;
  ASSERT_EQ(pthread_create(&thread, NULL, read_until_close, &reader), 0);

  char ready;
  ssize_t nready = read(pair[1], &ready, 1);
  int closed = ax_fd_close(handle);
  ASSERT_EQ(pthread_join(thread, NULL), 0);
  ASSERT_EQ(ax_fd_release(handle), 0);
  ASSERT_EQ(close(pair[1]), 0);
  ASSERT_EQ(nready, 1);
  ASSERT_EQ(closed, 0);
  ASSERT_EQ(reader.nread, 0); /* EOF from local shutdown, before peer close */
}
