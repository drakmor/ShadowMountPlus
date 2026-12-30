// Host regression test for sm_log.c: verifies thread-local g_last_error
// isolation across threads and size-based debug.log rotation.
#include "host_platform.h"

#include "sm_paths.h"
#undef LOG_DIR
#undef LOG_FILE
#undef LOG_FILE_PREV
#undef NOTIFY_ICON_DIR
#undef NOTIFY_ICON_FILE
#define LOG_DIR "./log_test_dir"
#define LOG_FILE LOG_DIR "/debug.log"
#define LOG_FILE_PREV LOG_DIR "/debug.log.1"
#define NOTIFY_ICON_DIR LOG_DIR "/icon"
#define NOTIFY_ICON_FILE NOTIFY_ICON_DIR "/smp_icon.png"

#ifndef SM_LOG_MAX_BYTES
#define SM_LOG_MAX_BYTES 512u
#endif

#include "sm_l10n.h"
#ifndef SHADOWMOUNT_VERSION
#define SHADOWMOUNT_VERSION "test"
#endif

typedef struct {
  char message[3075];
} notify_request_t;

unsigned char smp_icon_png[] = {0};
unsigned int smp_icon_png_len = 0;

static int sceKernelSendNotificationRequest(int dev, notify_request_t *req,
                                            size_t size, int blocking) {
  (void)dev;
  (void)req;
  (void)size;
  (void)blocking;
  return 0;
}

int sceNotificationSend(int userId, bool isLogged, const char *payload) {
  (void)userId;
  (void)isLogged;
  (void)payload;
  return 0;
}

int sceNotificationSendById(int userid, bool logged_in, const char *useCaseId,
                            const char *message) {
  (void)userid;
  (void)logged_in;
  (void)useCaseId;
  (void)message;
  return 0;
}

bool sm_config_debug_enabled(void) { return true; }
bool sm_config_quiet_mode(void) { return false; }
const char *sm_l10n_get(sm_l10n_key_t key) {
  (void)key;
  return "msg";
}

#include "../src/sm_log.c"

static pthread_barrier_t g_barrier;

static void *error_worker(void *arg) {
  int id = *(int *)arg;
  sm_error_set("TEST", id, "/tmp/path", "thread-%d", id);
  (void)pthread_barrier_wait(&g_barrier);
  for (int i = 0; i < 64; ++i) {
    const sm_error_t *err = sm_last_error();
    assert(err->valid);
    assert(err->code == id);
    char expected[32];
    snprintf(expected, sizeof(expected), "thread-%d", id);
    assert(strcmp(err->message, expected) == 0);
    if (i == 16)
      sm_error_mark_notified();
    assert(sm_error_notified() == (i >= 16));
  }
  sm_error_clear();
  assert(!sm_last_error()->valid);
  return NULL;
}

static void test_thread_local_last_error(void) {
  enum { THREAD_COUNT = 6 };
  pthread_t threads[THREAD_COUNT];
  int ids[THREAD_COUNT];
  assert(pthread_barrier_init(&g_barrier, NULL, THREAD_COUNT) == 0);
  for (int i = 0; i < THREAD_COUNT; ++i) {
    ids[i] = 100 + i;
    assert(pthread_create(&threads[i], NULL, error_worker, &ids[i]) == 0);
  }
  for (int i = 0; i < THREAD_COUNT; ++i)
    assert(pthread_join(threads[i], NULL) == 0);
  assert(pthread_barrier_destroy(&g_barrier) == 0);
}

static void test_log_rotation(void) {
  (void)unlink(LOG_FILE);
  (void)unlink(LOG_FILE_PREV);
  (void)rmdir(LOG_DIR);

  for (int i = 0; i < 40; ++i)
    log_debug("rotation line %02d xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", i);

  struct stat prev_st, cur_st;
  assert(stat(LOG_FILE_PREV, &prev_st) == 0 && prev_st.st_size >= SM_LOG_MAX_BYTES);
  assert(stat(LOG_FILE, &cur_st) == 0 && cur_st.st_size > 0);

  sm_log_shutdown();
  assert(unlink(LOG_FILE) == 0);
  assert(unlink(LOG_FILE_PREV) == 0);
  assert(rmdir(LOG_DIR) == 0);
}

int main(void) {
  test_thread_local_last_error();
  test_log_rotation();
  printf("Thread-local last_error and debug.log rotation passed\n");
  return 0;
}
