#include "host_platform.h"
#include "sm_pkg_native.h"
#include "sm_thread.h"
#include "sm_pkg_server.h"
#include "pkg_types.inc"

static storage_job_t g_storage_job = {
    .mutex = PTHREAD_MUTEX_INITIALIZER, .id = 1, .accepting = true};
static bool storage_job_is_cancellable(storage_job_state_t state);
static bool storage_job_is_active(storage_job_state_t state);
static const char *storage_job_state_name(storage_job_state_t state);
static const char *expected_uri;
static int submissions, server_starts, result;
static bool cancel_before_submit, fail_submit;
// The icon the package holds, and whether the native installer must be given it.
static const unsigned char *package_icon;
static bool expect_icon;
static const unsigned char png_icon[] = "\x89PNG\r\n\x1a\nicon";
#define NOTIFY_ICON_DIR "."

#define SM_API_PKG_START_TIMEOUT_US 30000000ull
#define runtime_mutation_block_reason() NULL
#define sm_scanner_try_begin_external_mutation() true
#define sm_shellcore_try_begin_external_mutation() true
#define sm_shellcore_end_external_mutation() ((void)0)
#define sm_scanner_end_external_mutation() ((void)0)
#define sm_shellcore_title_is_protected(title) false
#define api_listener_stop_requested(ctx) false
#define sm_pkg_is_installed_content_path(path) false
#define should_stop_requested() false
#define runtime_sleep_mode_active() false
#define invalidate_app_db_title_cache() ((void)0)
#define request_scan_now(reason) true
#define package_install_cancelled(ctx) (g_storage_job.cancel_requested)
#define wait_for_package_poll(ctx) ETIMEDOUT
#define package_patch_result_installed(source, previous) false
#define snapshot_package_result(title, previous, paths) ((void)(paths), (void)(previous))
#define sm_pkg_stream_stop(stream) ((void)0)
#define sm_pkg_stream_release(stream) ((void)0)
#define sm_pkg_server_stop(server) ((void)0)
#define sm_pkg_server_complete(server) false
#define sm_pkg_is_media_remaster(info) false
#define sm_pkg_parse_stream(name, size, read, stream, info) sm_pkg_parse_file(name, NULL, info)

static uint64_t monotonic_time_us(void) { return 1000000; }
static void log_debug(const char *format, ...) { (void)format; }
static int resolve_package_path(const char *path, char *out, bool directory) {
  assert(!directory);
  strlcpy(out, path, MAX_PATH);
  return 0;
}

bool sm_pkg_parse_file(const char *path, const struct stat *st, sm_pkg_info_t *info) {
  if (st) {
    const char *name = strrchr(path, '/') + 1;
    if (name[0] == 'x') return false;
    memset(info, 0, sizeof(*info));
    info->pkg_kind = *name == 'b' ? PKG_KIND_BASE : *name == 'p' ? PKG_KIND_PATCH : PKG_KIND_DLC;
    strlcpy(info->title_id, "GAME", sizeof(info->title_id));
    strlcpy(info->path, path, sizeof(info->path));
    strlcpy(info->content_id, name + 1, sizeof(info->content_id));
    return true;
  }
  info->pkg_kind = g_storage_job.pkg_current_kind;
  info->source_size = 100;
  strlcpy(info->title_id, "GAME", sizeof(info->title_id));
  info->icon_offset = 7;
  info->icon_size = package_icon ? sizeof(png_icon) : 0;
  strlcpy(info->path, path, sizeof(info->path));
  strlcpy(info->content_id, "test-content", sizeof(info->content_id));
  return true;
}

int sm_pkg_read_icon(const char *path, unsigned char **data, size_t *size) {
  assert(path[0] && package_icon);
  *size = sizeof(png_icon);
  *data = malloc(*size);
  assert(*data);
  memcpy(*data, package_icon, *size);
  return 0;
}
int sm_pkg_stream_read(void *ctx, uint64_t offset, void *buffer, size_t size) {
  assert(ctx && offset == 7 && size == sizeof(png_icon) && package_icon);
  memcpy(buffer, package_icon, size);
  return 0;
}

static bool package_base_installed(const char *title, bool *installed) {
  (void)title;
  if (!installed) return g_storage_job.pkg_current_kind != PKG_KIND_BASE;
  *installed = g_storage_job.pkg_current_kind != PKG_KIND_BASE;
  return *installed;
}

struct sm_pkg_server { int unused; };
static sm_pkg_server_t server;
int sm_pkg_server_start(sm_pkg_server_t **out, const char *path,
                        const char *token, uint16_t *port) {
  assert(sm_smb_path(path) && !strcmp(token, "test"));
  ++server_starts;
  *out = &server;
  *port = 1234;
  return 0;
}
const char *sm_pkg_server_host(sm_pkg_server_t *s) {
  assert(s == &server);
  return "localhost";
}
#define sm_pkg_server_start_reader(out, name, size, read, stream, token, port) ((void)(size), EIO)

int sceAppInstUtilInstallByPackage(sm_pkg_native_metadata_t *metadata,
                                  sm_pkg_native_info_t *info, sm_pkg_native_playgo_t *playgo) {
#ifdef __linux__
  pthread_attr_t attr;
  size_t size;
  assert(pthread_getattr_np(pthread_self(), &attr) == 0);
  assert(pthread_attr_getstacksize(&attr, &size) == 0);
  assert(size >= SM_THREAD_STACK_SIZE);
  assert(pthread_attr_destroy(&attr) == 0);
#endif
  assert(playgo && !strcmp(metadata->uri, expected_uri));
  assert(!strcmp(metadata->icon, expect_icon ? "./pkg_GAME.png" : ""));
  if (expect_icon) {
    unsigned char saved[sizeof(png_icon) + 1];
    FILE *file = fopen(metadata->icon, "rb");
    assert(file && fread(saved, 1, sizeof(saved), file) == sizeof(png_icon) && !fclose(file));
    assert(!memcmp(saved, png_icon, sizeof(png_icon)));
  }
  assert(storage_job_is_active(g_storage_job.state));
  assert(!strcmp(storage_job_state_name(g_storage_job.state), "installing"));
  bool cancellable = g_storage_job.pkg_current_kind == PKG_KIND_BASE ||
                     !strncmp(expected_uri, "http://", 7);
  assert(storage_job_is_cancellable(g_storage_job.state) == cancellable);
  ++submissions;
  info->type = g_storage_job.pkg_current_kind == PKG_KIND_BASE ? SM_PKG_NATIVE_BASE :
               g_storage_job.pkg_current_kind == PKG_KIND_PATCH ? SM_PKG_NATIVE_PATCH :
               SM_PKG_NATIVE_ADDCONT;
  strlcpy(info->content_id, "test-content", sizeof(info->content_id));
  return fail_submit ? EIO : 0;
}
int sceAppInstUtilGetInstallStatus(const char *id, sm_pkg_native_status_t *status) {
  assert(!strcmp(id, "test-content"));
  if (cancel_before_submit) g_storage_job.cancel_requested = true;
  strlcpy(status->status, "completed", sizeof(status->status));
  return 0;
}
int sceAppInstUtilGetPatchInstallStatus(const char *id, sm_pkg_native_status_t *status) {
  assert(g_storage_job.pkg_current_kind == PKG_KIND_PATCH);
  return sceAppInstUtilGetInstallStatus(id, status);
}
int sceAppInstUtilGetAddcontInstalledStatus(const char *id, int *installed) {
  assert(!strcmp(id, "test-content") && g_storage_job.pkg_current_kind == PKG_KIND_DLC);
  *installed = SM_PKG_ADDCONT_INSTALLED;
  return 0;
}
int sceAppInstUtilCancelInstall(const char *id) {
  (void)id;
  abort();
}
static void finish_storage_job(uint64_t id, int status, bool queued, const char *error) {
  assert(id == 1 && queued == !status && !error);
  result = status;
}

static bool fail_allocation;
#define calloc(n, size) (fail_allocation ? NULL : calloc(n, size))
#include "pkg_worker.inc"
#undef calloc

static void install(pkg_kind_t kind, const char *path, const char *uri, int expected) {
  expected_uri = uri;
  result = -1;
  int before = submissions;
  g_storage_job.cancel_requested = false;
  bool queued = !g_storage_job.pkg_stream;
  g_storage_job.pkg_queue_running = queued;
  g_storage_job.pkg_queue_count = queued ? 1 : 0;
  if (queued) {
    g_storage_job.pkg_queue[0].pkg_kind = kind;
    strlcpy(g_storage_job.pkg_queue[0].path, path, MAX_PATH);
    assert(prepare_next_package_locked());
  } else {
    g_storage_job.pkg_current_kind = kind;
    strlcpy(g_storage_job.source, path, MAX_PATH);
  }
  strlcpy(g_storage_job.stream_token, "test", sizeof(g_storage_job.stream_token));
  package_install_thread((void *)(uintptr_t)1);
  assert(result == expected && submissions == before + (!cancel_before_submit && !fail_allocation));
  assert(g_storage_job.pkg_queue_count == (queued && expected != 0));
}

static void make_fixture(const char *name) {
  FILE *file = fopen(name, "wb");
  assert(file && fclose(file) == 0);
}

static void test_folder_batch(void) {
  package_batch_t *batch = calloc(1, sizeof(*batch));
  assert(batch && !mkdir("folder", 0700));
  make_fixture("folder/d1.pkg");
  make_fixture("folder/p1.pkg");
  make_fixture("folder/x-invalid.pkg");
  make_fixture("folder/ignore.txt");
  assert(!mkdir("folder/nested.pkg", 0700));
  g_storage_job.pkg_current_kind = PKG_KIND_BASE;
  assert(collect_folder_packages("folder", batch) == ENOENT);
  batch->count = 0;
  make_fixture("folder/b1.pkg");
  make_fixture("folder/D1.pkg");
  assert(!collect_folder_packages("folder", batch));
  assert(batch->count == 3 && batch->entries[0].pkg_kind == PKG_KIND_BASE &&
         batch->entries[1].pkg_kind == PKG_KIND_PATCH && batch->entries[2].pkg_kind == PKG_KIND_DLC);

  // Exercise the real worker loop with a single start for the full batch.
  expected_uri = "/user/data/game.pkg";
  g_storage_job.pkg_queue_count = batch->count;
  g_storage_job.pkg_queue_running = true;
  for (size_t i = 0; i < batch->count; ++i) {
    g_storage_job.pkg_queue[i] = batch->entries[i];
    strlcpy(g_storage_job.pkg_queue[i].path, "/data/game.pkg", MAX_PATH);
  }
  assert(prepare_next_package_locked());
  result = -1;
  package_install_thread((void *)(uintptr_t)1);
  assert(!result && submissions == 3 && g_storage_job.pkg_queue_completed == 3);
  assert(!g_storage_job.pkg_queue_running && !g_storage_job.pkg_queue_count);

  batch->count = 0;
  assert(!collect_folder_packages("folder", batch) && batch->count == 2);
  g_storage_job.pkg_current_kind = PKG_KIND_BASE;
  make_fixture("folder/b2.PKG");
  batch->count = 0;
  assert(collect_folder_packages("folder", batch) == EEXIST);
  for (unsigned i = 0; i <= SM_PKG_QUEUE_MAX; ++i) {
    char name[64];
    snprintf(name, sizeof(name), "folder/d%u.pkg", i);
    make_fixture(name);
  }
  batch->count = 0;
  assert(collect_folder_packages("folder", batch) == ENOSPC);
  assert(!g_storage_job.pkg_queue_count);
  free(batch);
}

int main(void) {
  test_folder_batch();
  install(PKG_KIND_BASE, "/data/game.pkg", "/user/data/game.pkg", 0);
  install(PKG_KIND_PATCH, "/mnt/usb0/my patch.pkg", "/mnt/usb0/my patch.pkg", 0);
  install(PKG_KIND_DLC, "/data/dlc.pkg", "/user/data/dlc.pkg", 0);
  install(PKG_KIND_PATCH, "/mnt/ext1/update.pkg", "/mnt/ext1/update.pkg", 0);
  assert(!server_starts);
  install(PKG_KIND_DLC, "smb://nas/a b.pkg", "http://localhost:1234/test/a%20b.pkg", 0);
  assert(server_starts == 1);
  g_storage_job.pkg_stream = (sm_pkg_stream_t *)&server;
  g_storage_job.pkg_server = &server;
  g_storage_job.pkg_server_port = 5678;
  install(PKG_KIND_PATCH, "pc.pkg", "http://localhost:5678/test/pc.pkg", 0);
  assert(server_starts == 1);
  package_icon = png_icon;
  expect_icon = true;
  g_storage_job.pkg_stream = (sm_pkg_stream_t *)&server;
  g_storage_job.pkg_server = &server;
  g_storage_job.pkg_server_port = 5678;
  install(PKG_KIND_PATCH, "pc.pkg", "http://localhost:5678/test/pc.pkg", 0);
  install(PKG_KIND_DLC, "/data/dlc.pkg", "/user/data/dlc.pkg", 0);
  static const unsigned char not_png[sizeof(png_icon)] = "not a PNG";
  package_icon = not_png;  // the install goes on without it
  expect_icon = false;
  install(PKG_KIND_BASE, "/data/game.pkg", "/user/data/game.pkg", 0);
  package_icon = NULL;
  pkg_job_context_t ctx = {.server = &server};
  char uri[sizeof("http://localhost:1234/test/a%20b")];
  assert(prepare_package_uri(&ctx, "a b", "smb://nas/a b", 42, "test",
                             1234, uri, sizeof(uri)) == 0);
  assert(!strcmp(uri, "http://localhost:1234/test/a%20b"));
  assert(prepare_package_uri(&ctx, "a b", "smb://nas/a b", 42, "test",
                             1234, uri, sizeof(uri) - 1) == ENAMETOOLONG);
  fail_allocation = true;
  install(PKG_KIND_PATCH, "/data/p.pkg", "/user/data/p.pkg", ENOMEM);
  fail_allocation = false;
  cancel_before_submit = true;
  install(PKG_KIND_PATCH, "/data/p.pkg", "/user/data/p.pkg", ECANCELED);
  cancel_before_submit = false;
  fail_submit = true;
  install(PKG_KIND_DLC, "/data/d.pkg", "/user/data/d.pkg", EIO);
  puts("PKG install paths, cancellation and queue retention passed");
  return 0;
}
