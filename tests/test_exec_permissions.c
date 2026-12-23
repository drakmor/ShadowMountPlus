#include "host_platform.h"
#include "sm_exec_permissions.h"

static const char *replacement_path;
static const char *replaced_path;
static bool replace_with_symlink;
static bool replace_after_open;

static int test_open(const char *path, int flags) {
  if (!replacement_path)
    return open(path, flags);
  int fd = -1;
  if (replace_after_open)
    fd = open(path, flags);
  assert(rename(path, replaced_path) == 0);
  if (replace_with_symlink)
    assert(symlink(replacement_path, path) == 0);
  else
    assert(rename(replacement_path, path) == 0);
  replacement_path = NULL;
  return replace_after_open ? fd : open(path, flags);
}

#define open test_open
#include "../src/sm_exec_permissions.c"
#undef open

static char root[] = "/tmp/sm-exec-permissions-XXXXXX";

static void make_file(const char *path, mode_t mode) {
  int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
  assert(fd >= 0 && close(fd) == 0);
  assert(chmod(path, mode) == 0);
}

static mode_t mode_of(const char *path) {
  struct stat st;
  assert(lstat(path, &st) == 0);
  return st.st_mode & 07777;
}

static void test_file_mode_repair(mode_t before, mode_t expected_after,
                                  int expected_result) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/eboot.bin", root);
  make_file(path, before);
  assert(sm_add_exec_permission(path) == expected_result);
  assert(mode_of(path) == expected_after);
  assert(unlink(path) == 0);
}

static void test_missing_file_is_ignored(void) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/missing.prx", root);
  assert(sm_add_exec_permission(path) == 0);
}

static void test_directory_is_ignored(void) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/sce_module", root);
  const mode_t directory_mode = 0700;
  assert(mkdir(path, directory_mode) == 0);
  assert(sm_add_exec_permission(path) == 0);
  assert(mode_of(path) == directory_mode);
  assert(rmdir(path) == 0);
}

static void test_symlink_target_is_not_changed(void) {
  char target[PATH_MAX], link_path[PATH_MAX];
  snprintf(target, sizeof(target), "%s/outside.bin", root);
  snprintf(link_path, sizeof(link_path), "%s/libc.prx", root);
  const mode_t target_mode = 0644;
  make_file(target, target_mode);
  assert(symlink(target, link_path) == 0);
  assert(sm_add_exec_permission(link_path) == 0);
  assert(mode_of(target) == target_mode);
  assert(unlink(link_path) == 0 && unlink(target) == 0);
}

static void test_replacement_during_open(bool symlink_replacement,
                                         bool after_open) {
  char path[PATH_MAX], target[PATH_MAX], original[PATH_MAX];
  snprintf(path, sizeof(path), "%s/libc.prx", root);
  snprintf(target, sizeof(target), "%s/replacement.bin", root);
  snprintf(original, sizeof(original), "%s/original.bin", root);
  make_file(path, 0644);
  make_file(target, 0600);
  replacement_path = target;
  replaced_path = original;
  replace_with_symlink = symlink_replacement;
  replace_after_open = after_open;
  int result = sm_add_exec_permission(path);
  if (after_open) {
    assert(result == 1 && mode_of(original) == 0755);
  } else {
    assert(result == -1);
    assert(errno == (symlink_replacement ? ELOOP : EAGAIN));
    assert(mode_of(original) == 0644);
  }
  if (symlink_replacement) {
    assert(mode_of(target) == 0600);
    assert(unlink(target) == 0);
  } else {
    assert(mode_of(path) == 0600);
  }
  assert(unlink(path) == 0 && unlink(original) == 0);
}

typedef struct {
  char path[PATH_MAX];
  struct stat st;
} module_case_file_t;
typedef struct {
  module_case_file_t *files;
  size_t count;
} module_case_snapshot_t;
typedef struct {
  size_t fixed;
} exec_permission_repair_t;

static int interrupted_state, interrupt_after_first;
static size_t module_repairs;
static bool should_stop_requested(void) { return interrupted_state == 1; }
static bool runtime_sleep_mode_active(void) { return interrupted_state == 2; }
static bool sm_game_lifecycle_has_active_game(void) {
  return interrupted_state == 3;
}
static void repair_exec_permission(const char *path,
                                   exec_permission_repair_t *repair) {
  (void)path;
  (void)repair;
  ++module_repairs;
  interrupted_state = interrupt_after_first;
}

#include "module_exec_repair.inc"

static void test_module_repair_interruption(void) {
  module_case_file_t files[3] = {0};
  module_case_snapshot_t snapshot = {.files = files, .count = 3};
  exec_permission_repair_t repair = {0};
  for (int state = 1; state <= 3; ++state) {
    interrupted_state = state;
    module_repairs = 0;
    assert(!repair_module_exec_permissions(&snapshot, &repair));
    assert(module_repairs == 0);
    interrupted_state = 0;
    interrupt_after_first = state;
    assert(!repair_module_exec_permissions(&snapshot, &repair));
    assert(module_repairs == 1);
  }
  interrupted_state = interrupt_after_first = 0;
  module_repairs = 0;
  assert(repair_module_exec_permissions(&snapshot, &repair));
  assert(module_repairs == 3);
}

int main(void) {
  assert(mkdtemp(root));
  // Typical FTP/ZIP copy: read/write bits kept, all execute bits added.
  test_file_mode_repair(0644, 0755, 1);
  // Owner-only file: group/other read access is not widened.
  test_file_mode_repair(0600, 0711, 1);
  // Partially executable file only gains the missing bits.
  test_file_mode_repair(0744, 0755, 1);
  // Already executable file is left untouched.
  test_file_mode_repair(0755, 0755, 0);
  test_missing_file_is_ignored();
  test_directory_is_ignored();
  test_symlink_target_is_not_changed();
  test_replacement_during_open(true, false);
  test_replacement_during_open(false, false);
  test_replacement_during_open(true, true);
  test_module_repair_interruption();
  assert(rmdir(root) == 0);
  puts("Exec permissions: modes, symlinks, concurrent replacement and module interruption passed");
  return 0;
}
