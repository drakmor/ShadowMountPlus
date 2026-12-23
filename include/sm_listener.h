#ifndef SM_LISTENER_H
#define SM_LISTENER_H

#include <errno.h>
#include <stdbool.h>

static inline bool sm_listener_retry_immediately(int error) {
  return error == EINTR || error == ECONNABORTED;
}

static inline bool sm_listener_invalid(int error) {
  return error == EBADF || error == EINVAL || error == ENOTSOCK;
}

#endif
