#include "host_platform.h"
#include "sm_limits.h"
static bool sleeping = true, stopping = false;
static bool iter_ok = true, protected_title = false, has_image = false;
static bool inspect_ok = true, top_is_ours = true, has_nullfs = true, unmount_ok = true;
static bool stat_fail = false, read_fail = false, nonreg_link = false;
static int stat_fail_errno = EIO, read_fail_errno = EIO;
static bool flip_sleep_on_first_unmount = false;
static bool flip_sleep_on_second_entry = false;
static bool flip_sleep_on_image_slot0 = false;
static int entry_count = 1;
static const char *source_override = "/mnt/usb0/homebrew/Game";
static const char *image_override = "";
static unsigned unmount_calls = 0, image_unmount_calls = 0, dir_cleanup_calls = 0;
static bool img_slot0_present = true, img_slot1_present = false;
static bool img_unmount_ok = true;

static void log_debug(const char *fmt, ...) { (void)fmt; }
static bool runtime_sleep_mode_active(void) { return sleeping; }
static bool should_stop_requested(void) { return stopping; }
static bool sm_shellcore_title_is_protected(const char *t) { (void)t; return protected_title; }
static bool path_exists(const char *p) { (void)p; return true; }
static bool source_path_needs_cleanup(const char *p) { (void)p; return false; }
static bool read_mount_link_file(const char *p, char *out, size_t n) {
  (void)p;
  if (read_fail) { errno = read_fail_errno; out[0] = '\0'; return false; }
  strlcpy(out, source_override, n);
  return true;
}
#include "fs_types.inc"

typedef enum { ATTACH_BACKEND_NONE = 0, ATTACH_BACKEND_LVD = 1 } attach_backend_t;
typedef enum { ATTACHED_DEVICE_READY = 0, ATTACHED_DEVICE_ATTACHING = 1 } attached_device_state_t;
typedef enum { UNMOUNT_OK = 0, UNMOUNT_BUSY = 1 } unmount_result_t;
typedef struct {
  char path[MAX_PATH];
  int unit_id;
  attach_backend_t backend;
  attached_device_state_t state;
} image_cache_entry_t;

typedef bool (*title_app_dir_iter_fn)(const char *, const title_link_paths_t *, void *);
static bool resolve_mount_image_source_path(const title_link_paths_t *p, const char *s, char out[MAX_PATH]) {
  (void)p; (void)s; strlcpy(out, image_override, MAX_PATH); return has_image;
}
static bool inspect_title_stack(const char *t, const char *s, const char *r, title_mount_state_t *out) {
  (void)s; (void)r; memset(out, 0, sizeof(*out));
  snprintf(out->system_ex_path, sizeof(out->system_ex_path), "/system_ex/app/%s", t);
  out->has_our_nullfs = has_nullfs;
  out->top_is_our_nullfs = top_is_ours;
  return inspect_ok;
}
static bool unmount_controlled_mount_stack(const char *p) {
  (void)p; ++unmount_calls;
  if (flip_sleep_on_first_unmount) {
    sleeping = false;
    flip_sleep_on_first_unmount = false;
  }
  return unmount_ok;
}
static int test_stat(const char *p, struct stat *st) {
  (void)p;
  if (stat_fail) { errno = stat_fail_errno; return -1; }
  memset(st, 0, sizeof(*st));
  st->st_mode = nonreg_link ? (S_IFDIR | 0755) : (S_IFREG | 0644);
  return 0;
}
static bool for_each_title_app_dir(const char *c, bool stop, title_app_dir_iter_fn fn, void *ctx) {
  (void)c; (void)stop;
  if (!iter_ok) return false;
  for (int i = 0; i < entry_count; ++i) {
    if (i == 1 && flip_sleep_on_second_entry) {
      sleeping = false;
      flip_sleep_on_second_entry = false;
    }
    title_link_paths_t p;
    memset(&p, 0, sizeof(p));
    const char *tid = i == 0 ? "PPSA12345" : "PPSA54321";
    snprintf(p.mount_link, sizeof(p.mount_link), "/user/app/%s/mount.lnk", tid);
    if (!fn(tid, &p, ctx))
      return false;
  }
  return true;
}
static const char *attach_backend_name(attach_backend_t b) { (void)b; return "lvd"; }
static bool get_image_cache_entry(int k, image_cache_entry_t *out) {
  if (k == 0 && img_slot0_present) {
    memset(out, 0, sizeof(*out));
    strlcpy(out->path, "/mnt/usb0/homebrew/A.ffpfsc", sizeof(out->path));
    out->unit_id = 0; out->backend = ATTACH_BACKEND_LVD; out->state = ATTACHED_DEVICE_READY;
    return true;
  }
  if (k == 1 && img_slot1_present) {
    memset(out, 0, sizeof(*out));
    strlcpy(out->path, "/mnt/usb0/homebrew/B.ffpfsc", sizeof(out->path));
    out->unit_id = 1; out->backend = ATTACH_BACKEND_LVD; out->state = ATTACHED_DEVICE_READY;
    return true;
  }
  return false;
}
static unmount_result_t unmount_runtime_image(const char *p, int u, attach_backend_t b) {
  (void)p; (void)u; (void)b;
  ++image_unmount_calls;
  if (u == 0 && flip_sleep_on_image_slot0) {
    sleeping = false;
    flip_sleep_on_image_slot0 = false;
  }
  return img_unmount_ok ? UNMOUNT_OK : UNMOUNT_BUSY;
}
static bool unmount_completed(unmount_result_t r) { return r == UNMOUNT_OK; }
static bool invalidate_matching_image_cache_entry(int k, const image_cache_entry_t *e) {
  (void)k; (void)e; return true;
}
static void cleanup_mount_dirs(void) { ++dir_cleanup_calls; }
#define stat(...) test_stat(__VA_ARGS__)
#include "fs_helpers.inc"
#undef stat

static void reset_fs(void) {
  sleeping = true; stopping = false;
  iter_ok = true; protected_title = false; has_image = false;
  inspect_ok = true; top_is_ours = true; has_nullfs = true; unmount_ok = true;
  stat_fail = false; read_fail = false; nonreg_link = false;
  stat_fail_errno = EIO; read_fail_errno = EIO;
  flip_sleep_on_first_unmount = false;
  flip_sleep_on_second_entry = false;
  flip_sleep_on_image_slot0 = false;
  entry_count = 1;
  source_override = "/mnt/usb0/homebrew/Game";
  image_override = "";
  unmount_calls = image_unmount_calls = dir_cleanup_calls = 0;
  img_slot0_present = true; img_slot1_present = false;
  img_unmount_ok = true;
}

int main(void) {
  // Normal USB stack + USB image unmount succeeds.
  reset_fs();
  assert(unmount_usb_sources_for_suspend());
  assert(unmount_calls == 1 && image_unmount_calls == 1 && dir_cleanup_calls == 1);

  // stat(mount.lnk)=-1/ENOENT is normal absence -> succeeds & unmounts image.
  reset_fs(); stat_fail = true; stat_fail_errno = ENOENT;
  assert(unmount_usb_sources_for_suspend());
  assert(unmount_calls == 0 && image_unmount_calls == 1);

  // stat(mount.lnk)=-1/EIO -> returns false, skips backing image teardown.
  reset_fs(); stat_fail = true; stat_fail_errno = EIO;
  assert(!unmount_usb_sources_for_suspend());
  assert(unmount_calls == 0 && image_unmount_calls == 0 && dir_cleanup_calls == 0);

  // read_mount_link_file()=false/EIO -> returns false, skips backing image teardown.
  reset_fs(); read_fail = true; read_fail_errno = EIO;
  assert(!unmount_usb_sources_for_suspend());
  assert(unmount_calls == 0 && image_unmount_calls == 0 && dir_cleanup_calls == 0);

  // read_mount_link_file()=false/ENOENT -> normal absence -> succeeds.
  reset_fs(); read_fail = true; read_fail_errno = ENOENT;
  assert(unmount_usb_sources_for_suspend());
  assert(unmount_calls == 0 && image_unmount_calls == 1);

  // Stack EBUSY -> returns false, skips backing image teardown.
  reset_fs(); unmount_ok = false;
  assert(!unmount_usb_sources_for_suspend());
  assert(unmount_calls == 1 && image_unmount_calls == 0 && dir_cleanup_calls == 0);

  // Unmanaged top / inspect failure / directory traversal failure -> false, skips images.
  reset_fs(); top_is_ours = false;
  assert(!unmount_usb_sources_for_suspend() && unmount_calls == 0 && image_unmount_calls == 0);
  reset_fs(); inspect_ok = false;
  assert(!unmount_usb_sources_for_suspend() && image_unmount_calls == 0);
  reset_fs(); iter_ok = false;
  assert(!unmount_usb_sources_for_suspend() && image_unmount_calls == 0);

  // Image-backed title with unknown backing image & active nullfs -> false, skips images.
  reset_fs(); source_override = "/mnt/shadowmnt/Game"; has_image = false; has_nullfs = true;
  assert(!unmount_usb_sources_for_suspend() && unmount_calls == 0 && image_unmount_calls == 0);
  // Same path when not mounted (has_nullfs==false) does not block backing images.
  reset_fs(); source_override = "/mnt/shadowmnt/Game"; has_image = false; has_nullfs = false;
  assert(unmount_usb_sources_for_suspend() && unmount_calls == 0 && image_unmount_calls == 1);

  // M.2 title skipped (not unmounted), USB-image-backed M.2 path unmounted.
  reset_fs(); source_override = "/mnt/ext1/homebrew/Game";
  assert(unmount_usb_sources_for_suspend() && unmount_calls == 0 && image_unmount_calls == 1);
  reset_fs(); source_override = "/mnt/ext1/homebrew/Game"; has_image = true;
  image_override = "/mnt/usb0/homebrew/Game.ffpfsc";
  assert(unmount_usb_sources_for_suspend() && unmount_calls == 1 && image_unmount_calls == 1);

  // Phase flips to WORKING during link traversal -> aborts 2nd entry & skips images.
  reset_fs(); entry_count = 2; flip_sleep_on_second_entry = true;
  assert(!unmount_usb_sources_for_suspend());
  assert(unmount_calls == 1 && image_unmount_calls == 0 && dir_cleanup_calls == 0);

  // Phase flips to WORKING right after link unmount -> skips image teardown.
  reset_fs(); flip_sleep_on_first_unmount = true;
  assert(!unmount_usb_sources_for_suspend());
  assert(unmount_calls == 1 && image_unmount_calls == 0 && dir_cleanup_calls == 0);

  // Phase flips to WORKING mid-image-loop -> stops before 2nd image and returns false.
  reset_fs(); img_slot0_present = true; img_slot1_present = true;
  flip_sleep_on_image_slot0 = true;
  assert(!unmount_usb_sources_for_suspend());
  assert(unmount_calls == 1 && image_unmount_calls == 1 && dir_cleanup_calls == 0);

  // Stop requested aborts immediately without touching mounts.
  reset_fs(); stopping = true;
  assert(!unmount_usb_sources_for_suspend());
  assert(unmount_calls == 0 && image_unmount_calls == 0 && dir_cleanup_calls == 0);

  puts("USB suspend ordering and phase checks passed");
  return 0;
}
