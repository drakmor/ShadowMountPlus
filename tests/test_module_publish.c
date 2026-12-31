#include "host_platform.h"

typedef struct {
  char path[PATH_MAX];
  struct stat st;
} module_case_file_t;

static uint64_t module_case_file_fingerprint(const module_case_file_t *file) {
  return (uint64_t)file->st.st_ino ^ (uint64_t)file->st.st_size;
}

static bool module_copy_cancelled(void *ctx) {
  (void)ctx;
  return false;
}

// As the storage copier: never over a file that's already there.
static size_t copies;
static int sm_storage_copy_path_progress(const char *source,
                                         const char *destination,
                                         void *progress, bool (*cancel)(void *),
                                         void *ctx) {
  (void)progress;
  assert(!cancel(ctx));
  ++copies;
  int in = open(source, O_RDONLY);
  int out = open(destination, O_WRONLY | O_CREAT | O_EXCL, 0755);
  int saved_errno = errno;
  char buffer[64];
  ssize_t size = in >= 0 && out >= 0 ? read(in, buffer, sizeof(buffer)) : -1;
  int result = size >= 0 && write(out, buffer, (size_t)size) == size ? 0 : -1;
  if (in >= 0)
    close(in);
  if (out >= 0)
    close(out);
  errno = saved_errno;
  return result;
}

static int link_error;
static bool link_returns_error;
static int test_link(const char *source, const char *target) {
  if (!link_error)
    return link(source, target);
  if (link_returns_error)
    return link_error;
  errno = link_error;
  return -1;
}

#define link test_link
#include "module_publish.inc"
#undef link

static char root[] = "/tmp/sm-module-publish-XXXXXX";

static void write_file(const char *path, const char *text) {
  int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0755);
  assert(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text));
  assert(close(fd) == 0);
}

static void test_publish(int error, bool returned, bool target_exists,
                         int expected_errno, size_t expected_copies) {
  module_case_file_t file = {0};
  char target[PATH_MAX], text[16] = {0};
  snprintf(file.path, sizeof(file.path), "%s/akgain.prx", root);
  snprintf(target, sizeof(target), "%s/AkGain.prx", root);
  write_file(file.path, "module");
  if (target_exists)
    write_file(target, "other");
  assert(lstat(file.path, &file.st) == 0);
  link_error = error;
  link_returns_error = returned;
  copies = 0;
  errno = 0;
  int result = publish_module_name(&file, target);
  if (expected_errno)
    assert(result == -1 && errno == expected_errno);
  else
    assert(result == 0);
  assert(copies == expected_copies);
  int fd = open(target, O_RDONLY);
  if (expected_errno && !target_exists) {
    assert(fd < 0 && errno == ENOENT);
  } else {
    assert(fd >= 0 && read(fd, text, sizeof(text) - 1) > 0 && close(fd) == 0);
    assert(!strcmp(text, target_exists ? "other" : "module"));
    assert(unlink(target) == 0);
  }
  assert(unlink(file.path) == 0);
}

int main(void) {
  assert(mkdtemp(root));
  test_publish(0, false, false, 0, 0);
  test_publish(0, false, true, EEXIST, 0);
  for (int returned = 0; returned <= 1; ++returned) {
    // No hard links on this volume: the module is copied instead.
    test_publish(EOPNOTSUPP, returned, false, 0, 1);
    test_publish(ENOSYS, returned, false, 0, 1);
    test_publish(EOPNOTSUPP, returned, true, EEXIST, 1);
    // Any other error is reported, without a copy.
    test_publish(EEXIST, returned, true, EEXIST, 0);
    test_publish(EACCES, returned, false, EACCES, 0);
  }
  assert(rmdir(root) == 0);
  puts("PASS: module publish");
  return 0;
}
