#ifndef SM_THREAD_H
#define SM_THREAD_H

#include <pthread.h>
#include <stdbool.h>

// PS5 can default to 64 KiB. Allow room for nested filesystem walks and
// library callbacks. Never fall back to the default if setting the size fails.
#define SM_THREAD_STACK_SIZE (1024u * 1024u)

static inline int sm_thread_create(pthread_t *thread, bool detached,
                                   void *(*start)(void *), void *arg) {
  pthread_attr_t attr;
  int rc = pthread_attr_init(&attr);
  if (rc != 0)
    return rc;
  rc = pthread_attr_setstacksize(&attr, SM_THREAD_STACK_SIZE);
  if (rc == 0 && detached)
    rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (rc == 0)
    rc = pthread_create(thread, &attr, start, arg);
  (void)pthread_attr_destroy(&attr);
  return rc;
}

#endif
