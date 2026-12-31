#include "sm_platform.h"

#include <pthread.h>
#include <stdatomic.h>
#include <sys/event.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include "sm_appdb.h"
#include "sm_fan.h"
#include "sm_fakelib.h"
#include "sm_filesystem.h"
#include "sm_game_lifecycle.h"
#include "sm_ampr_updater.h"
#include "sm_game_patches.h"
#include "sm_gameinfo.h"
#include "sm_limits.h"
#include "sm_log.h"
#include "sm_mdbg.h"
#include "sm_path_utils.h"
#include "sm_pkg_backport.h"
#include "sm_ps4_memory.h"
#include "sm_ps4_profiles.h"
#include "sm_ps4_video.h"
#include "sm_runtime.h"
#include "sm_scan.h"
#include "sm_scanner.h"
#include "sm_shellcore_service.h"
#include "sm_time.h"

#define MAX_PENDING_GAME_EXEC_CANDIDATES 32
#define MAX_LIFECYCLE_SIGNALS 32
#define GAME_SANDBOX_ROOT "/mnt/sandbox"

typedef struct {
  pid_t pid;
  bool video_ready;
} lifecycle_signal_t;

typedef struct {
  bool active;
  pid_t pid;
  uint64_t exec_time_us;
  uint64_t deadline_us;
} pending_game_launch_t;

typedef struct {
  bool active;
  pid_t pid;
  uint32_t app_id;
  uint64_t exit_time_us;
  char title_id[MAX_TITLE_ID];
} pending_game_exit_t;

typedef struct {
  bool done;
  bool exhausted;
  uint64_t next_us;
  uint64_t deadline_us;
} sleep_retry_state_t;

typedef struct {
  bool active;
  bool entry_done;
  sleep_retry_state_t usb_alias;
  sleep_retry_state_t usb_sources;
  pid_t suspended_game_pid;
  uint32_t suspended_game_app_id;
  char suspended_game_title_id[MAX_TITLE_ID];
} sleep_lifecycle_state_t;

typedef enum {
  GAME_HANDOFF_NONE,
  GAME_HANDOFF_COMPLETE,
  GAME_HANDOFF_DEFERRED,
} game_handoff_result_t;

// SysCore can emit multiple child exec events before the actual game title_id
// becomes visible, so keep a small raw exec candidate buffer here.
static pending_game_launch_t
    g_pending_game_launches[MAX_PENDING_GAME_EXEC_CANDIDATES];
static pthread_t g_game_lifecycle_thread;
static bool g_game_lifecycle_thread_started = false;
static atomic_bool g_game_lifecycle_stop_requested = false;
static int g_game_lifecycle_wake_pipe[2] = {-1, -1};
static pthread_mutex_t g_game_lifecycle_start_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_game_lifecycle_start_cond = PTHREAD_COND_INITIALIZER;
static bool g_game_lifecycle_start_ready = false;
static bool g_game_lifecycle_start_success = false;
static _Atomic pid_t g_active_game_pid = 0;
static _Atomic bool g_game_exit_handoff_pending = false;
static lifecycle_signal_t g_lifecycle_signals[MAX_LIFECYCLE_SIGNALS];
static size_t g_lifecycle_signal_head, g_lifecycle_signal_count;
// One atomic snapshot for background policy and the protected live title.
// The lifecycle thread remains the only publisher.
#define GAME_BACKGROUND_IDLE 0u
#define GAME_BACKGROUND_BLOCKED 1u
#define GAME_BACKGROUND_TITLE_BASE 2u
#define GAME_BACKGROUND_TITLE_RANGE 100000u
#define GAME_BACKGROUND_TITLE_BLOCKED (UINT64_C(1) << 63)
#define GAME_APP_FOCUS_KNOWN (UINT64_C(1) << 32)
#define GAME_APP_FOCUS_PENDING (UINT64_C(1) << 33)
// Four base-26 letters and five decimal digits fit in one 64-bit snapshot.
static _Atomic uint64_t g_background_game_state = GAME_BACKGROUND_IDLE;
static uint32_t g_active_game_app_id = 0;
static pending_game_exit_t g_pending_game_exit;
static pid_t g_deferred_sleep_execs[MAX_PENDING_GAME_EXEC_CANDIDATES];
static size_t g_deferred_sleep_exec_count = 0;
// Retain the last focus after consumption; publish its identity and validity
// together so a concurrent update cannot combine two different observations.
static _Atomic uint64_t g_app_focus_state;
// Title storage is owned exclusively by the lifecycle thread. Other threads
// consume only atomically published state through public helpers.
static char g_active_game_title_id[MAX_TITLE_ID];

static bool register_game_exit_watch(int kq, pid_t pid);
static void handle_game_exec(int kq, pid_t pid);
static void handle_game_exit(pid_t pid);
static void finalize_pending_game_exit(void);
static void maybe_finalize_pending_game_exit(void);
static game_handoff_result_t try_game_process_handoff(
    pid_t pid, const char *title_id, uint32_t app_id);

static bool published_game_active(pid_t pid, bool handoff_pending) {
  return pid > 0 || handoff_pending;
}

static void publish_background_game_state(bool was_active) {
  pid_t pid = atomic_load(&g_active_game_pid);
  bool pending = atomic_load(&g_game_exit_handoff_pending);
  bool active = published_game_active(pid, pending);
  if (was_active != active) sm_ampr_updater_on_game_change();
  uint64_t state = active ? GAME_BACKGROUND_BLOCKED : GAME_BACKGROUND_IDLE;
  const char *title = g_active_game_title_id;
  if (pid > 0 && is_supported_game_title_id(title)) {
    uint64_t prefix = 0;
    for (size_t i = 0; i < 4u; ++i)
      prefix = prefix * 26u + (uint64_t)(title[i] - 'A');
    uint32_t number = 0;
    for (size_t i = 4u; i < 9u; ++i)
      number = number * 10u + (uint32_t)(title[i] - '0');
    state = GAME_BACKGROUND_TITLE_BASE + prefix * GAME_BACKGROUND_TITLE_RANGE + number;
    // A confirmed live title can be protected individually, irrespective of
    // focus. Transitions still block work until ownership is settled.
    if (pending)
      state |= GAME_BACKGROUND_TITLE_BLOCKED;
  }
  uint64_t previous = atomic_exchange(&g_background_game_state, state);
  bool was_blocked = previous == GAME_BACKGROUND_BLOCKED ||
                     (previous & GAME_BACKGROUND_TITLE_BLOCKED) != 0;
  bool blocked = state == GAME_BACKGROUND_BLOCKED ||
                 (state & GAME_BACKGROUND_TITLE_BLOCKED) != 0;
  if (was_active != active || was_blocked != blocked ||
      (!blocked && previous != state))
    sm_scanner_wake();
}

static void publish_active_game_pid(pid_t pid) {
  pid_t previous_pid = atomic_exchange(&g_active_game_pid, pid);
  bool handoff_pending = atomic_load(&g_game_exit_handoff_pending);
  publish_background_game_state(
      published_game_active(previous_pid, handoff_pending));
}

static void publish_game_exit_handoff_pending(bool pending) {
  bool previous_pending =
      atomic_exchange(&g_game_exit_handoff_pending, pending);
  pid_t active_pid = atomic_load(&g_active_game_pid);
  publish_background_game_state(
      published_game_active(active_pid, previous_pending));
}

static void publish_active_game(pid_t pid, const char *title_id,
                                uint32_t app_id) {
  if (pid > 0 && title_id && title_id[0] != '\0') {
    (void)strlcpy(g_active_game_title_id, title_id,
                  sizeof(g_active_game_title_id));
    g_active_game_app_id = app_id;
  } else {
    g_active_game_title_id[0] = '\0';
    g_active_game_app_id = 0;
  }
  publish_active_game_pid(pid);
  if (pid <= 0) {
    sm_game_patches_reset();
    sm_ps4_video_reset();
  }
  if (pid > 0) {
    sm_ps4_memory_on_exec(pid, title_id, app_id);
    sm_ps4_profiles_on_exec(title_id);
    sm_game_patches_on_exec(pid, title_id);
    sm_ps4_video_on_exec(pid, title_id);
  }
}

static bool consume_active_game(pid_t pid, char title_id_out[MAX_TITLE_ID],
                                uint32_t *app_id_out) {
  if (pid <= 0 || atomic_load(&g_active_game_pid) != pid ||
      g_active_game_title_id[0] == '\0')
    return false;
  (void)strlcpy(title_id_out, g_active_game_title_id, MAX_TITLE_ID);
  if (app_id_out)
    *app_id_out = g_active_game_app_id;
  g_active_game_title_id[0] = '\0';
  g_active_game_app_id = 0;
  return true;
}

static void handle_pending_app_focus(void) {
  uint64_t focus = atomic_fetch_and(&g_app_focus_state, ~GAME_APP_FOCUS_PENDING);
  if ((focus & GAME_APP_FOCUS_PENDING) == 0)
    return;

  if (atomic_load(&g_active_game_pid) <= 0 || g_active_game_app_id == 0 ||
      g_active_game_title_id[0] == '\0') {
    atomic_fetch_or(&g_app_focus_state, GAME_APP_FOCUS_PENDING);
    return;
  }
  publish_background_game_state(sm_game_lifecycle_has_active_game());
  if ((focus & GAME_APP_FOCUS_KNOWN) == 0 ||
      (uint32_t)focus != g_active_game_app_id)
    return;

  sm_fan_apply_game_target(g_active_game_title_id);
}

static bool game_lifecycle_stop_requested(void) {
  return atomic_load_explicit(&g_game_lifecycle_stop_requested,
                              memory_order_relaxed) ||
         should_stop_requested();
}

static bool snapshot_active_game_with_app(pid_t pid,
                                          char title_id[MAX_TITLE_ID],
                                          uint32_t *app_id_out) {
  title_id[0] = '\0';
  if (app_id_out)
    *app_id_out = 0;
  if (pid <= 0 || atomic_load(&g_active_game_pid) != pid ||
      g_active_game_title_id[0] == '\0')
    return false;
  (void)strlcpy(title_id, g_active_game_title_id, MAX_TITLE_ID);
  if (app_id_out)
    *app_id_out = g_active_game_app_id;
  return true;
}

static bool snapshot_active_game(pid_t pid, char title_id[MAX_TITLE_ID]) {
  return snapshot_active_game_with_app(pid, title_id, NULL);
}

static void clear_deferred_sleep_execs(void) {
  g_deferred_sleep_exec_count = 0;
}

static void queue_deferred_sleep_exec(pid_t pid) {
  if (pid <= 0)
    return;
  for (size_t i = 0; i < g_deferred_sleep_exec_count; ++i) {
    if (g_deferred_sleep_execs[i] == pid)
      return;
  }
  if (g_deferred_sleep_exec_count >= MAX_PENDING_GAME_EXEC_CANDIDATES) {
    log_debug("  [SLEEP] replacing oldest deferred exec pid=%ld with pid=%ld",
              (long)g_deferred_sleep_execs[0], (long)pid);
    memmove(&g_deferred_sleep_execs[0], &g_deferred_sleep_execs[1],
            (MAX_PENDING_GAME_EXEC_CANDIDATES - 1u) *
                sizeof(g_deferred_sleep_execs[0]));
    g_deferred_sleep_exec_count = MAX_PENDING_GAME_EXEC_CANDIDATES - 1u;
  }
  g_deferred_sleep_execs[g_deferred_sleep_exec_count++] = pid;
}

static void remove_deferred_sleep_exec(pid_t pid) {
  if (pid <= 0)
    return;
  for (size_t i = 0; i < g_deferred_sleep_exec_count; ++i) {
    if (g_deferred_sleep_execs[i] != pid)
      continue;
    --g_deferred_sleep_exec_count;
    if (i < g_deferred_sleep_exec_count) {
      memmove(&g_deferred_sleep_execs[i], &g_deferred_sleep_execs[i + 1u],
              (g_deferred_sleep_exec_count - i) *
                  sizeof(g_deferred_sleep_execs[0]));
    }
    return;
  }
}

static void replay_deferred_sleep_execs(int kq) {
  while (g_deferred_sleep_exec_count > 0) {
    if (runtime_sleep_mode_active() || game_lifecycle_stop_requested())
      return;
    pid_t pid = g_deferred_sleep_execs[0];
    --g_deferred_sleep_exec_count;
    if (g_deferred_sleep_exec_count > 0) {
      memmove(&g_deferred_sleep_execs[0], &g_deferred_sleep_execs[1],
              g_deferred_sleep_exec_count * sizeof(g_deferred_sleep_execs[0]));
    }
    handle_game_exec(kq, pid);
  }
}

static bool title_is_usb_backed(const char *title_id, const char *source_path,
                                bool has_mount_link) {
  char image_path[MAX_PATH];
  if (read_mount_image_link(title_id, image_path, sizeof(image_path)) &&
      is_usb_storage_path(image_path)) {
    return true;
  }
  return has_mount_link && is_usb_storage_path(source_path);
}

static bool active_game_is_usb_backed(void) {
  pid_t pid = atomic_load(&g_active_game_pid);
  char title_id[MAX_TITLE_ID];
  if (!snapshot_active_game(pid, title_id))
    return false;
  char source_path[MAX_PATH];
  bool has_mount_link =
      read_mount_link(title_id, source_path, sizeof(source_path));
  return title_is_usb_backed(title_id, source_path, has_mount_link);
}

static uint64_t min_nonzero_u64(uint64_t a, uint64_t b) {
  if (a == 0)
    return b;
  if (b == 0)
    return a;
  return a < b ? a : b;
}

/*
static void bytes_to_hex(const void *src, size_t src_len, char *dst,
                         size_t dst_size) {
  static const char hex_chars[] = "0123456789abcdef";
  const uint8_t *bytes = (const uint8_t *)src;
  size_t out_pos = 0;

  if (!dst || dst_size == 0)
    return;

  for (size_t i = 0; i < src_len && out_pos + 2 < dst_size; ++i) {
    dst[out_pos++] = hex_chars[(bytes[i] >> 4) & 0x0f];
    dst[out_pos++] = hex_chars[bytes[i] & 0x0f];
  }

  dst[out_pos] = '\0';
}

static void log_app_info_response(pid_t pid, int rc, const app_info_t *appinfo) {
  if (rc != 0) {
    log_debug("  [GAME] sceKernelGetAppInfo pid=%ld failed: rc=0x%08X",
              (long)pid, (unsigned)rc);
    return;
  }

  if (!appinfo)
    return;

  char title_id[MAX_TITLE_ID];
  size_t title_len = strnlen(appinfo->title_id, sizeof(appinfo->title_id));
  if (title_len >= sizeof(title_id))
    title_len = sizeof(title_id) - 1u;
  memcpy(title_id, appinfo->title_id, title_len);
  title_id[title_len] = '\0';

  char unknown2_hex[sizeof(appinfo->unknown2) * 2u + 1u];
  bytes_to_hex(appinfo->unknown2, sizeof(appinfo->unknown2), unknown2_hex,
               sizeof(unknown2_hex));

  log_debug("  [GAME] sceKernelGetAppInfo pid=%ld app_id=0x%08X "
            "unknown1=0x%016llX title_id=\"%s\"",
            (long)pid, appinfo->app_id,
            (unsigned long long)appinfo->unknown1, title_id);
  log_debug("  [GAME] sceKernelGetAppInfo pid=%ld unknown2=%s", (long)pid,
            unknown2_hex);
}
*/

static bool resolve_game_title_id(pid_t pid, char title_id[MAX_TITLE_ID],
                                  uint32_t *app_id_out) {
  app_info_t appinfo;
  memset(&appinfo, 0, sizeof(appinfo));
  int rc = sceKernelGetAppInfo(pid, &appinfo);
  /* log_app_info_response(pid, rc, &appinfo); */
  if (rc != 0)
    return false;

  size_t title_len = strnlen(appinfo.title_id, sizeof(appinfo.title_id));
  if (title_len == 0 || title_len >= MAX_TITLE_ID)
    return false;

  memcpy(title_id, appinfo.title_id, title_len);
  title_id[title_len] = '\0';
  if (app_id_out)
    *app_id_out = appinfo.app_id;
  return true;
}

static bool is_process_alive(pid_t pid) {
  if (kill(pid, 0) == 0)
    return true;

  return errno != ESRCH;
}

static void clear_pending_game_exit(void) {
  memset(&g_pending_game_exit, 0, sizeof(g_pending_game_exit));
  publish_game_exit_handoff_pending(false);
}

static void queue_pending_game_exit(pid_t pid, const char *title_id,
                                    uint32_t app_id) {
  memset(&g_pending_game_exit, 0, sizeof(g_pending_game_exit));
  g_pending_game_exit.active = true;
  g_pending_game_exit.pid = pid;
  g_pending_game_exit.app_id = app_id;
  g_pending_game_exit.exit_time_us = monotonic_time_us();
  (void)strlcpy(g_pending_game_exit.title_id, title_id,
                sizeof(g_pending_game_exit.title_id));
  publish_game_exit_handoff_pending(true);
}

static bool same_application_identity(const char *title_id, uint32_t app_id,
                                      const char *other_title_id,
                                      uint32_t other_app_id) {
  if (!title_id || !other_title_id || strcmp(title_id, other_title_id) != 0)
    return false;
  // app_id should normally be stable across ExitSpawn. Treat zero as unknown so
  // title identity can still recover a handoff while AppInfo is incomplete.
  return app_id == 0 || other_app_id == 0 || app_id == other_app_id;
}

static game_handoff_result_t try_game_process_handoff(
    pid_t pid, const char *title_id, uint32_t app_id) {
  if (pid <= 0 || !title_id || title_id[0] == '\0')
    return GAME_HANDOFF_NONE;

  pid_t old_pid = 0;
  uint32_t old_app_id = 0;
  bool pending_exit = false;
  if (g_pending_game_exit.active &&
      same_application_identity(title_id, app_id,
                                g_pending_game_exit.title_id,
                                g_pending_game_exit.app_id)) {
    old_pid = g_pending_game_exit.pid;
    old_app_id = g_pending_game_exit.app_id;
    pending_exit = true;
  } else {
    pid_t active_pid = atomic_load(&g_active_game_pid);
    if (active_pid > 0 && active_pid != pid &&
        same_application_identity(title_id, app_id, g_active_game_title_id,
                                  g_active_game_app_id)) {
      // The replacement can execute while the previous PID is still alive.
      // A confirmed, equal app_id owns the same runtime across that overlap.
      // With an unknown app_id, require the old PID to have stopped first.
      if ((app_id == 0 || g_active_game_app_id == 0) &&
          is_process_alive(active_pid))
        return GAME_HANDOFF_DEFERRED;
      old_pid = active_pid;
      old_app_id = g_active_game_app_id;
    }
  }

  if (old_pid <= 0)
    return GAME_HANDOFF_NONE;
  // Keep the ShellCore runtime across ExitSpawn/LoadExec. If NOTE_EXEC arrives
  // first, the replacement process can reuse the fakelib overlay in the same
  // sandbox; if NOTE_EXIT arrived first, handle_game_exit() already removed it
  // and sm_fakelib_game_on_exec() mounts it again for the replacement process.
  uint32_t effective_app_id = app_id != 0 ? app_id : old_app_id;
  if ((!sm_shellcore_service_title_is_prepared(title_id) ||
       !is_data_mounted(title_id)) &&
      !sm_shellcore_ensure_title_runtime(title_id))
    return GAME_HANDOFF_DEFERRED;
  if (!sm_shellcore_service_bind_prepared_app(title_id, effective_app_id, pid))
    return GAME_HANDOFF_DEFERRED;
  sm_pkg_backport_on_exec(pid, title_id);
  sm_fakelib_game_on_exec(pid, title_id, false);
  sm_mdbg_game_handoff(old_pid, pid);
  publish_active_game(pid, title_id, effective_app_id);
  if (pending_exit)
    clear_pending_game_exit();

  log_debug("  [GAME] process handoff: %s app_id=0x%08X pid=%ld -> pid=%ld",
            title_id, effective_app_id, (long)old_pid, (long)pid);
  return GAME_HANDOFF_COMPLETE;
}

static bool dispatch_game_launch(int kq, pid_t pid, uint64_t exec_time_us,
                                 const char *title_id, uint32_t app_id) {
  // Establish tracking before publishing or replacing any runtime owner. A
  // failed watch must leave the previous process and its mounts intact.
  if (!register_game_exit_watch(kq, pid)) {
    if (errno == ESRCH) {
      // A short-lived process can disappear before tracking is installed.
      // Only pidless pre-spawn sessions are eligible for these cleanups.
      sm_fakelib_game_on_launch_failed(title_id);
      sm_pkg_backport_on_launch_failed(title_id);
    }
    log_debug("  [GAME] skipping launch tracking for %s pid=%ld without exit watch",
              title_id, (long)pid);
    return false;
  }
  game_handoff_result_t handoff = try_game_process_handoff(pid, title_id, app_id);
  if (handoff != GAME_HANDOFF_NONE)
    return handoff == GAME_HANDOFF_COMPLETE;

  // A different application can reuse the stopped PID. Finalize the old
  // identity before binding any resources to the replacement.
  if (g_pending_game_exit.active)
    finalize_pending_game_exit();

  bool same_process = atomic_load(&g_active_game_pid) == pid &&
      same_application_identity(title_id, app_id, g_active_game_title_id,
                                g_active_game_app_id);
  if (same_process && app_id == 0)
    app_id = g_active_game_app_id;

  bool reclaimed = !same_process &&
      sm_shellcore_service_reclaim_exited_app(title_id, &app_id, pid);
  if (!reclaimed) {
    if ((!same_process ||
         !sm_shellcore_service_title_is_prepared(title_id) ||
         !is_data_mounted(title_id)) &&
        !sm_shellcore_ensure_title_runtime(title_id)) {
      return false;
    }
    if (!sm_shellcore_service_bind_prepared_app(title_id, app_id, pid))
      return false;
  }

  publish_active_game(pid, title_id, app_id);
  if (!same_process) {
    log_debug("  [GAME] started: %s pid=%ld app_id=0x%08X", title_id,
              (long)pid, app_id);
    sm_mdbg_game_on_exec(pid, title_id, exec_time_us);
  }
  sm_pkg_backport_on_exec(pid, title_id);
  sm_fakelib_game_on_exec(pid, title_id, !same_process);
  return true;
}

static void clear_pending_game_launch(pending_game_launch_t *entry) {
  memset(entry, 0, sizeof(*entry));
}

static void clear_all_pending_game_launches(void) {
  memset(g_pending_game_launches, 0, sizeof(g_pending_game_launches));
}

static void close_game_lifecycle_wake_pipe(void) {
  pthread_mutex_lock(&g_game_lifecycle_start_mutex);
  if (g_game_lifecycle_wake_pipe[0] >= 0) {
    close(g_game_lifecycle_wake_pipe[0]);
    g_game_lifecycle_wake_pipe[0] = -1;
  }
  if (g_game_lifecycle_wake_pipe[1] >= 0) {
    close(g_game_lifecycle_wake_pipe[1]);
    g_game_lifecycle_wake_pipe[1] = -1;
  }
  pthread_mutex_unlock(&g_game_lifecycle_start_mutex);
}

static int register_game_sandbox_watch(int kq) {
  int fd = open(GAME_SANDBOX_ROOT, O_RDONLY);
  if (fd < 0) {
    log_debug("  [GAME] sandbox watcher open failed: %s", strerror(errno));
    return -1;
  }

  struct kevent kev;
  EV_SET(&kev, (uintptr_t)fd, EVFILT_VNODE, EV_ADD | EV_ENABLE | EV_CLEAR,
         NOTE_WRITE | NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE,
         0, NULL);
  if (kevent(kq, &kev, 1, NULL, 0, NULL) != 0) {
    log_debug("  [GAME] sandbox watcher registration failed: %s",
              strerror(errno));
    close(fd);
    return -1;
  }
  return fd;
}

static void drain_game_lifecycle_wake_pipe(void) {
  char drain_buf[32];
  while (read(g_game_lifecycle_wake_pipe[0], drain_buf, sizeof(drain_buf)) > 0) {
  }
}

static void handle_sandbox_watch_event(int kq, int *sandbox_watch_fd,
                                       unsigned int fflags) {
  if (!sandbox_watch_fd || *sandbox_watch_fd < 0)
    return;
  if ((fflags & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE)) == 0)
    return;
  log_debug("  [GAME] sandbox watcher invalidated (fflags=0x%x); re-registering",
            fflags);
  close(*sandbox_watch_fd);
  *sandbox_watch_fd = register_game_sandbox_watch(kq);
}

static void clear_suspended_game_snapshot(sleep_lifecycle_state_t *state) {
  if (!state)
    return;
  state->suspended_game_pid = 0;
  state->suspended_game_app_id = 0;
  state->suspended_game_title_id[0] = '\0';
}

static void handle_game_exit_for_sleep(pid_t pid,
                                       sleep_lifecycle_state_t *state) {
  remove_deferred_sleep_exec(pid);
  bool had_active = atomic_load(&g_active_game_pid) == pid;
  handle_game_exit(pid);
  if (g_pending_game_exit.active)
    finalize_pending_game_exit();
  if (state && state->suspended_game_pid == pid &&
      atomic_load(&g_active_game_pid) != pid) {
    clear_suspended_game_snapshot(state);
  }
  if (state && had_active && !state->usb_sources.done) {
    memset(&state->usb_alias, 0, sizeof(state->usb_alias));
    memset(&state->usb_sources, 0, sizeof(state->usb_sources));
  }
}

static bool handle_sleep_kevent(int kq, int *sandbox_watch_fd,
                                const struct kevent *event,
                                sleep_lifecycle_state_t *state,
                                pid_t *exited_pid_out) {
  if (exited_pid_out)
    *exited_pid_out = 0;
  if (event->filter == EVFILT_READ &&
      event->ident == (uintptr_t)g_game_lifecycle_wake_pipe[0]) {
    drain_game_lifecycle_wake_pipe();
    return true;
  }
  if (sandbox_watch_fd && *sandbox_watch_fd >= 0 &&
      event->filter == EVFILT_VNODE &&
      event->ident == (uintptr_t)*sandbox_watch_fd) {
    handle_sandbox_watch_event(kq, sandbox_watch_fd, event->fflags);
    return true;
  }
  if (event->filter == EVFILT_PROC) {
    if ((event->fflags & NOTE_TRACKERR) != 0)
      log_debug("  [GAME] NOTE_TRACKERR for pid=%ld", (long)event->ident);
    pid_t pid = (pid_t)event->ident;
    bool has_exec = (event->fflags & NOTE_EXEC) != 0;
    bool has_exit = (event->fflags & NOTE_EXIT) != 0;
    if (has_exec && !has_exit)
      queue_deferred_sleep_exec(pid);
    if (has_exit) {
      if (runtime_sleep_mode_active()) {
        handle_game_exit_for_sleep(pid, state);
      } else if (!game_lifecycle_stop_requested()) {
        // The event belongs to the old registration. A replacement may
        // already have the same PID, even without a separate exec event.
        if (!is_process_alive(pid)) {
          remove_deferred_sleep_exec(pid);
        } else if (atomic_load(&g_active_game_pid) == pid) {
          char title[MAX_TITLE_ID];
          uint32_t app = 0;
          if (resolve_game_title_id(pid, title, &app) &&
              is_supported_game_title_id(title) &&
              !same_application_identity(title, app, g_active_game_title_id,
                                         g_active_game_app_id))
            queue_deferred_sleep_exec(pid);
        }
        handle_game_exit(pid);
        if (state && state->suspended_game_pid == pid &&
            atomic_load(&g_active_game_pid) != pid) {
          clear_suspended_game_snapshot(state);
        }
      }
      if (exited_pid_out)
        *exited_pid_out = pid;
    }
    return true;
  }
  return false;
}

static void dispatch_awake_kevent(int kq, int *sandbox_watch_fd,
                                  const struct kevent *event,
                                  sleep_lifecycle_state_t *state) {
  if (game_lifecycle_stop_requested())
    return;
  if (runtime_sleep_mode_active()) {
    (void)handle_sleep_kevent(kq, sandbox_watch_fd, event, state, NULL);
    return;
  }
  if (event->filter == EVFILT_READ &&
      event->ident == (uintptr_t)g_game_lifecycle_wake_pipe[0]) {
    drain_game_lifecycle_wake_pipe();
  } else if (sandbox_watch_fd && *sandbox_watch_fd >= 0 &&
             event->filter == EVFILT_VNODE &&
             event->ident == (uintptr_t)*sandbox_watch_fd) {
    handle_sandbox_watch_event(kq, sandbox_watch_fd, event->fflags);
  } else if (event->filter == EVFILT_PROC) {
    if ((event->fflags & NOTE_TRACKERR) != 0)
      log_debug("  [GAME] NOTE_TRACKERR for pid=%ld", (long)event->ident);
    pid_t pid = (pid_t)event->ident;
    if ((event->fflags & NOTE_EXEC) != 0)
      handle_game_exec(kq, pid);
    if ((event->fflags & NOTE_EXIT) != 0) {
      if (runtime_sleep_mode_active())
        handle_game_exit_for_sleep(pid, state);
      else if (!game_lifecycle_stop_requested())
        handle_game_exit(pid);
    }
  }
}

static bool drain_game_lifecycle_events_nowait(
    int kq, int *sandbox_watch_fd, sleep_lifecycle_state_t *state) {
  struct kevent events[16];
  struct timespec timeout;
  memset(&timeout, 0, sizeof(timeout));

  while (!runtime_sleep_mode_active() && !game_lifecycle_stop_requested()) {
    int nev = kevent(kq, NULL, 0, events, sizeof(events) / sizeof(events[0]),
                     &timeout);
    if (nev < 0) {
      if (errno == EINTR)
        continue;
      log_debug("  [GAME] stale event drain failed: %s", strerror(errno));
      return false;
    }
    if (nev == 0)
      return true;
    for (int i = 0; i < nev; ++i) {
      if (game_lifecycle_stop_requested())
        return true;
      // Drain exits into the normal handoff window before binding any
      // replacements, including execs that arrived earlier during sleep.
      (void)handle_sleep_kevent(kq, sandbox_watch_fd, &events[i], state, NULL);
    }
  }
  return true;
}

static void set_game_lifecycle_start_result(bool success) {
  pthread_mutex_lock(&g_game_lifecycle_start_mutex);
  g_game_lifecycle_start_success = success;
  g_game_lifecycle_start_ready = true;
  pthread_cond_broadcast(&g_game_lifecycle_start_cond);
  pthread_mutex_unlock(&g_game_lifecycle_start_mutex);
}

static pending_game_launch_t *find_pending_game_launch(pid_t pid) {
  for (size_t i = 0; i < MAX_PENDING_GAME_EXEC_CANDIDATES; ++i) {
    pending_game_launch_t *entry = &g_pending_game_launches[i];
    if (entry->active && entry->pid == pid)
      return entry;
  }

  return NULL;
}

static pending_game_launch_t *reserve_pending_game_launch(uint64_t now_us) {
  pending_game_launch_t *oldest_entry = NULL;

  for (size_t i = 0; i < MAX_PENDING_GAME_EXEC_CANDIDATES; ++i) {
    pending_game_launch_t *entry = &g_pending_game_launches[i];
    if (!entry->active)
      return entry;

    if (now_us != 0 && entry->deadline_us != 0 && now_us >= entry->deadline_us)
      return entry;

    if (!oldest_entry ||
        (entry->deadline_us != 0 &&
         (oldest_entry->deadline_us == 0 ||
          entry->deadline_us < oldest_entry->deadline_us))) {
      oldest_entry = entry;
    }
  }

  return oldest_entry;
}

static pending_game_launch_t *queue_pending_game_launch(pid_t pid,
                                                        uint64_t exec_time_us,
                                                        uint64_t now_us) {
  pending_game_launch_t *entry = find_pending_game_launch(pid);
  if (!entry)
    entry = reserve_pending_game_launch(now_us);

  if (entry->active && entry->pid != pid) {
    log_debug("  [GAME] replacing pending exec pid=%ld with pid=%ld",
              (long)entry->pid, (long)pid);
  }

  uint64_t base_time_us = exec_time_us != 0 ? exec_time_us : now_us;
  entry->active = true;
  entry->pid = pid;
  entry->exec_time_us = base_time_us;
  entry->deadline_us =
      base_time_us == 0 ? 0 : base_time_us + GAME_APPINFO_LOOKUP_TIMEOUT_US;
  return entry;
}

static void defer_confirmed_game_launch_retry(pid_t pid, uint64_t exec_time_us,
                                              uint64_t now_us,
                                              const char *title_id) {
  if (now_us == 0) {
    log_debug("  [GAME] cannot schedule launch retry without monotonic clock: "
              "%s pid=%ld",
              title_id, (long)pid);
    return;
  }
  pending_game_launch_t *entry = find_pending_game_launch(pid);
  uint64_t base_time_us = exec_time_us != 0 ? exec_time_us : now_us;
  uint64_t deadline_us = base_time_us + GAME_RUNTIME_PREPARE_TIMEOUT_US;
  bool already_pending = entry && entry->deadline_us == deadline_us;
  clear_all_pending_game_launches();
  entry = queue_pending_game_launch(pid, base_time_us, now_us);
  entry->deadline_us = deadline_us;

  if (!already_pending)
    log_debug("  [GAME] deferring launch retry for %s pid=%ld", title_id,
              (long)pid);
}

static uint64_t next_pending_game_wake_us(uint64_t now_us) {
  uint64_t next_wake_us = 0;

  for (size_t i = 0; i < MAX_PENDING_GAME_EXEC_CANDIDATES; ++i) {
    pending_game_launch_t *entry = &g_pending_game_launches[i];
    if (!entry->active)
      continue;

    if (now_us == 0) {
      next_wake_us = min_nonzero_u64(next_wake_us, 1);
      continue;
    }

    uint64_t poll_wake_us = now_us + GAME_LIFECYCLE_POLL_INTERVAL_US;
    uint64_t entry_wake_us = min_nonzero_u64(entry->deadline_us, poll_wake_us);
    next_wake_us = min_nonzero_u64(next_wake_us, entry_wake_us);
  }

  return next_wake_us;
}

static uint64_t next_pending_exit_wake_us(uint64_t now_us,
                                          bool sandbox_watch_active) {
  if (!g_pending_game_exit.active)
    return 0;
  if (now_us == 0)
    return 1;

  uint64_t grace_deadline_us =
      g_pending_game_exit.exit_time_us == 0
          ? 0
          : g_pending_game_exit.exit_time_us + GAME_PROCESS_HANDOFF_GRACE_US;
  uint64_t linger_deadline_us =
      g_pending_game_exit.exit_time_us + GAME_EXIT_SANDBOX_LINGER_US;
  if (g_pending_game_exit.exit_time_us != 0 && now_us < linger_deadline_us &&
      (!sandbox_watch_active || now_us >= grace_deadline_us)) {
    uint64_t poll_us = now_us + (sandbox_watch_active
                                    ? GAME_PROCESS_HANDOFF_FALLBACK_POLL_US
                                    : GAME_LIFECYCLE_POLL_INTERVAL_US);
    return poll_us < linger_deadline_us ? poll_us : linger_deadline_us;
  }
  if (sandbox_watch_active && grace_deadline_us != 0 &&
      now_us < grace_deadline_us) {
    return grace_deadline_us;
  }
  if (sandbox_watch_active)
    return now_us + GAME_PROCESS_HANDOFF_FALLBACK_POLL_US;
  return now_us + GAME_LIFECYCLE_POLL_INTERVAL_US;
}

static const struct timespec *compute_game_wait_timeout(
    struct timespec *timeout_out, bool sandbox_watch_active) {
  uint64_t now_us = monotonic_time_us();
  uint64_t next_wake_us = 0;

  next_wake_us = min_nonzero_u64(next_wake_us, next_pending_game_wake_us(now_us));
  next_wake_us = min_nonzero_u64(
      next_wake_us,
      next_pending_exit_wake_us(now_us, sandbox_watch_active));
  next_wake_us = min_nonzero_u64(next_wake_us, sm_mdbg_next_wake_us());
  next_wake_us = min_nonzero_u64(next_wake_us,
                                sm_fakelib_game_next_cleanup_us());
  next_wake_us = min_nonzero_u64(next_wake_us,
                                sm_pkg_backport_next_cleanup_us());
  next_wake_us = min_nonzero_u64(
      next_wake_us,
      sm_shellcore_service_next_exit_cleanup_us(now_us, sandbox_watch_active));
  next_wake_us = min_nonzero_u64(next_wake_us, sm_ps4_memory_next_wake_us());
  next_wake_us = min_nonzero_u64(next_wake_us, sm_ps4_video_next_wake_us());
  next_wake_us = min_nonzero_u64(next_wake_us, sm_game_patches_next_wake_us());
  if (next_wake_us == 0)
    return NULL;

  uint64_t wait_us = GAME_LIFECYCLE_POLL_INTERVAL_US;
  if (now_us != 0 && next_wake_us > now_us)
    wait_us = next_wake_us - now_us;
  else if (now_us != 0)
    wait_us = 0;

  timeout_out->tv_sec = (time_t)(wait_us / 1000000ull);
  timeout_out->tv_nsec = (long)((wait_us % 1000000ull) * 1000ull);
  return timeout_out;
}

static void poll_game_modules(int kq) {
  uint64_t now_us = monotonic_time_us();
  for (size_t i = 0; i < MAX_PENDING_GAME_EXEC_CANDIDATES; ++i) {
    pending_game_launch_t *entry = &g_pending_game_launches[i];
    if (!entry->active)
      continue;

    char title_id[MAX_TITLE_ID];
    uint32_t app_id = 0;
    if (resolve_game_title_id(entry->pid, title_id, &app_id)) {
      pid_t pid = entry->pid;
      uint64_t exec_time_us = entry->exec_time_us;
      if (is_supported_game_title_id(title_id)) {
        sm_game_patches_on_exec(pid, title_id);
        sm_ps4_video_on_exec(pid, title_id);
        entry->deadline_us = exec_time_us == 0 ? 0 :
            exec_time_us + GAME_RUNTIME_PREPARE_TIMEOUT_US;
        if (entry->deadline_us == 0 || now_us == 0 ||
            now_us >= entry->deadline_us) {
          log_debug("  [GAME] runtime preparation timed out for %s pid=%ld",
                    title_id, (long)pid);
          clear_pending_game_launch(entry);
          break;
        }
        if (dispatch_game_launch(kq, pid, exec_time_us, title_id, app_id)) {
          clear_pending_game_launch(entry);
          clear_all_pending_game_launches();
          break;
        }
        uint64_t retry_now_us = monotonic_time_us();
        if (retry_now_us == 0 || retry_now_us >= entry->deadline_us) {
          log_debug("  [GAME] runtime preparation timed out for %s pid=%ld",
                    title_id, (long)pid);
          clear_pending_game_launch(entry);
        } else {
          defer_confirmed_game_launch_retry(pid, exec_time_us, retry_now_us,
                                            title_id);
        }
        break;
      } else {
        clear_pending_game_launch(entry);
      }
    } else if (!is_process_alive(entry->pid)) {
      clear_pending_game_launch(entry);
    }

    if (entry->active && now_us != 0 && entry->deadline_us != 0 &&
        now_us >= entry->deadline_us) {
      log_debug("  [GAME] pending exec expired without title_id for pid=%ld",
                (long)entry->pid);
      clear_pending_game_launch(entry);
    }
  }

  maybe_finalize_pending_game_exit();
  sm_mdbg_poll(!g_pending_game_exit.active);
  if (g_pending_game_exit.active)
    return;

  handle_pending_app_focus();
}

static bool register_game_exit_watch(int kq, pid_t pid) {
  struct kevent kev;
  EV_SET(&kev, (uintptr_t)pid, EVFILT_PROC, EV_ADD | EV_ENABLE | EV_CLEAR,
         NOTE_EXIT, 0, NULL);
  if (kevent(kq, &kev, 1, NULL, 0, NULL) != 0) {
    log_debug("  [GAME] failed to register exit watch for pid=%ld: %s",
              (long)pid, strerror(errno));
    return false;
  }
  return true;
}

static void handle_game_exec(int kq, pid_t pid) {
  if (find_pending_game_launch(pid))
    return;

  uint64_t now_us = monotonic_time_us();
  char title_id[MAX_TITLE_ID];
  uint32_t app_id = 0;
  if (resolve_game_title_id(pid, title_id, &app_id)) {
    if (is_supported_game_title_id(title_id)) {
      sm_game_patches_on_exec(pid, title_id);
      sm_ps4_video_on_exec(pid, title_id);
      if (dispatch_game_launch(kq, pid, now_us, title_id, app_id))
        clear_all_pending_game_launches();
      else
        defer_confirmed_game_launch_retry(pid, now_us, now_us, title_id);
    }
    return;
  }

  if (!is_process_alive(pid))
    return;

  if (now_us != 0)
    queue_pending_game_launch(pid, now_us, now_us);
}

static void handle_process_spawned(pid_t pid) {
  if (pid <= 0 || !is_process_alive(pid))
    return;
  char title_id[MAX_TITLE_ID];
  uint32_t app_id = 0;
  if (resolve_game_title_id(pid, title_id, &app_id)) {
    if (is_supported_game_title_id(title_id)) {
      sm_game_patches_on_exec(pid, title_id);
      sm_ps4_video_on_exec(pid, title_id);
    }
    return;
  }
  uint64_t now_us = monotonic_time_us();
  if (now_us && !find_pending_game_launch(pid))
    queue_pending_game_launch(pid, now_us, now_us);
}

static void finalize_game_exit(pid_t pid, uint64_t exit_time_us,
                               const char *fallback_title_id) {
  sm_ps4_memory_on_exit(pid);
  sm_mdbg_game_on_exit(pid);
  char owned_title_id[MAX_TITLE_ID] = {0};
  bool owned_exit =
      sm_shellcore_service_note_game_exit(pid, exit_time_us, owned_title_id);
  sm_pkg_backport_on_exit(pid);
  sm_fakelib_game_on_exit(pid);
  if (owned_exit) {
    log_debug("  [SHELLCORE] runtime release awaiting sandbox removal: %s",
              owned_title_id);
  }

  const char *exited_title_id =
      owned_exit ? owned_title_id : fallback_title_id;
  if (exited_title_id && exited_title_id[0] != '\0') {
    if (runtime_sleep_mode_active()) {
      log_debug("  [DB] skipping snd0info normalize during sleep: title=%s",
                exited_title_id);
    } else if (!game_lifecycle_stop_requested()) {
      int snd0_updates = normalize_snd0info_for_title(exited_title_id);
      if (snd0_updates >= 0)
        log_debug("  [DB] snd0info normalized after game exit rows=%d title=%s",
                  snd0_updates, exited_title_id);
    }
  }
}

static void finalize_pending_game_exit(void) {
  if (!g_pending_game_exit.active)
    return;

  pending_game_exit_t exited = g_pending_game_exit;
  memset(&g_pending_game_exit, 0, sizeof(g_pending_game_exit));
  log_debug("  [GAME] finalizing stopped application: %s pid=%ld",
            exited.title_id, (long)exited.pid);
  finalize_game_exit(exited.pid, exited.exit_time_us, exited.title_id);
  // Keep the public active state asserted until all per-game cleanup has
  // completed, then publish the single logical active -> inactive transition.
  publish_game_exit_handoff_pending(false);
}

static void maybe_finalize_pending_game_exit(void) {
  if (!g_pending_game_exit.active)
    return;

  pid_t active_pid = atomic_load(&g_active_game_pid);
  if (active_pid > 0) {
    // A different application has already taken over. This cannot be a
    // same-app process handoff, so the old process may be finalized now.
    if (!same_application_identity(g_active_game_title_id,
                                   g_active_game_app_id,
                                   g_pending_game_exit.title_id,
                                   g_pending_game_exit.app_id)) {
      finalize_pending_game_exit();
    }
    return;
  }

  // A sandbox is a handoff hint, not proof of a live application: failed
  // cleanup can leave aliases behind. Bound the wait from the original exit.
  uint64_t now_us = monotonic_time_us();
  if (sm_shellcore_service_title_sandbox_exists(
          g_pending_game_exit.title_id)) {
    if (now_us == 0 || g_pending_game_exit.exit_time_us == 0 ||
        now_us - g_pending_game_exit.exit_time_us < GAME_EXIT_SANDBOX_LINGER_US)
      return;
    log_debug("  [GAME] sandbox remains after exit grace; finalizing: %s",
              g_pending_game_exit.title_id);
  }
  if (g_pending_game_exit.exit_time_us != 0 && now_us != 0 &&
      now_us - g_pending_game_exit.exit_time_us <
          GAME_PROCESS_HANDOFF_GRACE_US) {
    return;
  }

  finalize_pending_game_exit();
}

static void handle_game_exit(pid_t pid) {
  pending_game_launch_t *entry = find_pending_game_launch(pid);
  if (entry)
    clear_pending_game_launch(entry);

  // Duplicate NOTE_EXIT after an active process was already moved into the
  // handoff window must not turn the application into exit-pending.
  if (g_pending_game_exit.active && g_pending_game_exit.pid == pid)
    return;

  char active_title_id[MAX_TITLE_ID] = {0};
  uint32_t active_app_id = 0;
  bool had_active_title =
      consume_active_game(pid, active_title_id, &active_app_id);
  if (had_active_title) {
    if (g_pending_game_exit.active)
      finalize_pending_game_exit();
    // Publish the pending flag before clearing the active PID so scanner/API
    // threads never observe an artificial "no game" gap during the handoff.
    queue_pending_game_exit(pid, active_title_id, active_app_id);
    publish_active_game_pid(0);

    // Match the 1.6 fakelib lifetime: release the overlay as soon as this PID
    // exits. Keeping common/lib covered can leave the old sandbox busy and
    // prevent it from being removed during ExitSpawn.
    // ShellCore ownership remains pending and may still be handed to a
    // replacement PID of the same title/app.
    sm_fakelib_game_on_exit(pid);

    log_debug("  [GAME] process exited, awaiting same-app handoff: %s "
              "pid=%ld app_id=0x%08X",
              active_title_id, (long)pid, active_app_id);
    return;
  }

  // Non-active exits (for example an outgoing title during a normal game
  // switch) retain the existing immediate per-process cleanup behavior.
  finalize_game_exit(pid, 0, NULL);
}

static bool terminate_game_for_sleep(int kq, int *sandbox_watch_fd, pid_t pid,
                                     const char *title_id, const char *reason,
                                     sleep_lifecycle_state_t *state) {
  if (!runtime_sleep_mode_active() || game_lifecycle_stop_requested())
    return false;
  if (kill(pid, SIGKILL) != 0) {
    if (errno == ESRCH) {
      handle_game_exit_for_sleep(pid, state);
      return true;
    }
    log_debug("  [SLEEP] failed to kill %s game: %s pid=%ld: %s", reason,
              title_id, (long)pid, strerror(errno));
    return false;
  }
  log_debug("  [SLEEP] killing %s game before suspend: %s pid=%ld", reason,
            title_id, (long)pid);

  uint64_t now_us = monotonic_time_us();
  uint64_t deadline_us =
      now_us == 0 ? 0 : now_us + GAME_SLEEP_EXIT_TIMEOUT_US;
  unsigned int fallback_polls = 0;
  const unsigned int max_fallback_polls =
      GAME_SLEEP_EXIT_TIMEOUT_US / GAME_LIFECYCLE_POLL_INTERVAL_US;
  while (runtime_sleep_mode_active() && !game_lifecycle_stop_requested()) {
    now_us = monotonic_time_us();
    uint64_t wait_us = GAME_LIFECYCLE_POLL_INTERVAL_US;
    if (deadline_us != 0 && now_us != 0) {
      if (now_us >= deadline_us)
        wait_us = 0;
      else if (deadline_us - now_us < wait_us)
        wait_us = deadline_us - now_us;
    }
    struct kevent event;
    struct timespec timeout = {
        .tv_sec = (time_t)(wait_us / 1000000ull),
        .tv_nsec = (long)((wait_us % 1000000ull) * 1000ull),
    };
    int nev = kevent(kq, NULL, 0, &event, 1, &timeout);
    if (nev < 0) {
      if (errno == EINTR)
        continue;
      log_debug("  [SLEEP] NOTE_EXIT wait failed for %s pid=%ld: %s",
                title_id, (long)pid, strerror(errno));
      return false;
    }
    if (nev > 0) {
      pid_t exited_pid = 0;
      (void)handle_sleep_kevent(kq, sandbox_watch_fd, &event, state,
                                &exited_pid);
      if (exited_pid == pid) {
        log_debug("  [SLEEP] %s game stopped: %s pid=%ld", reason, title_id,
                  (long)pid);
        return true;
      }
      if (!runtime_sleep_mode_active() || game_lifecycle_stop_requested())
        return false;
    } else if (deadline_us == 0) {
      ++fallback_polls;
    }

    now_us = monotonic_time_us();
    bool timed_out =
        (deadline_us != 0 && now_us != 0 && now_us >= deadline_us) ||
        (deadline_us == 0 && fallback_polls >= max_fallback_polls);
    if (timed_out) {
      if (!is_process_alive(pid)) {
        handle_game_exit_for_sleep(pid, state);
        log_debug("  [SLEEP] %s game exited without NOTE_EXIT: %s pid=%ld",
                  reason, title_id, (long)pid);
        return true;
      }
      log_debug("  [SLEEP] timed out waiting NOTE_EXIT: %s pid=%ld", title_id,
                (long)pid);
      return false;
    }
  }
  return false;
}

static uint64_t next_sleep_cleanup_wake_us(uint64_t now_us,
                                           bool sandbox_watch_active) {
  uint64_t next_wake_us = sm_fakelib_game_next_cleanup_us();
  next_wake_us =
      min_nonzero_u64(next_wake_us, sm_pkg_backport_next_cleanup_us());
  return min_nonzero_u64(
      next_wake_us,
      sm_shellcore_service_next_exit_cleanup_us(now_us, sandbox_watch_active));
}

static bool wait_for_shellcore_exit_cleanup_for_sleep(
    int kq, int *sandbox_watch_fd, bool require_no_owner,
    sleep_lifecycle_state_t *state) {
  uint64_t now_us = monotonic_time_us();
  uint64_t deadline_us =
      now_us == 0 ? 0 : now_us + GAME_SLEEP_SANDBOX_WAIT_TIMEOUT_US;
  unsigned int fallback_polls = 0;
  const unsigned int max_fallback_polls =
      GAME_SLEEP_SANDBOX_WAIT_TIMEOUT_US / GAME_LIFECYCLE_POLL_INTERVAL_US;
  while (runtime_sleep_mode_active() && !game_lifecycle_stop_requested()) {
    if (g_pending_game_exit.active)
      finalize_pending_game_exit();
    sm_fakelib_game_poll_cleanup();
    sm_pkg_backport_poll_cleanup();

    int release_status = sm_shellcore_service_release_exited_titles();
    if (release_status == 0 && !g_pending_game_exit.active &&
        (!require_no_owner || !sm_shellcore_service_has_prepared_mount())) {
      return true;
    }
    if (release_status != 0 && release_status != EAGAIN) {
      log_debug("  [SLEEP] runtime release failed: %s",
                strerror(release_status));
      return false;
    }

    now_us = monotonic_time_us();
    bool timed_out =
        (deadline_us != 0 && now_us != 0 && now_us >= deadline_us) ||
        (deadline_us == 0 && fallback_polls >= max_fallback_polls);
    if (timed_out) {
      log_debug("  [SLEEP] timed out waiting for sandbox cleanup");
      return false;
    }

    bool sandbox_watch_active = sandbox_watch_fd && *sandbox_watch_fd >= 0;
    uint64_t next_wake_us =
        next_sleep_cleanup_wake_us(now_us, sandbox_watch_active);
    if (deadline_us != 0)
      next_wake_us = min_nonzero_u64(next_wake_us, deadline_us);

    uint64_t wait_us = GAME_LIFECYCLE_POLL_INTERVAL_US;
    if (now_us != 0 && next_wake_us != 0)
      wait_us = next_wake_us > now_us ? next_wake_us - now_us : 0;

    struct kevent event;
    struct timespec timeout = {
        .tv_sec = (time_t)(wait_us / 1000000ull),
        .tv_nsec = (long)((wait_us % 1000000ull) * 1000ull),
    };
    int nev = kevent(kq, NULL, 0, &event, 1, &timeout);
    if (nev < 0) {
      if (errno == EINTR)
        continue;
      log_debug("  [SLEEP] sandbox cleanup wait failed: %s", strerror(errno));
      return false;
    }
    if (nev > 0) {
      (void)handle_sleep_kevent(kq, sandbox_watch_fd, &event, state, NULL);
      if (!runtime_sleep_mode_active() || game_lifecycle_stop_requested())
        return false;
    } else if (deadline_us == 0) {
      ++fallback_polls;
    }
  }
  return false;
}

static const struct timespec *compute_sleep_wait_timeout(
    struct timespec *timeout_out, bool sandbox_watch_active,
    const sleep_lifecycle_state_t *state) {
  uint64_t now_us = monotonic_time_us();
  uint64_t next_wake_us =
      next_sleep_cleanup_wake_us(now_us, sandbox_watch_active);
  if (state) {
    if (!state->usb_alias.done && !state->usb_alias.exhausted)
      next_wake_us = min_nonzero_u64(next_wake_us, state->usb_alias.next_us);
    if (!state->usb_sources.done && !state->usb_sources.exhausted)
      next_wake_us = min_nonzero_u64(next_wake_us, state->usb_sources.next_us);
  }
  if (next_wake_us == 0)
    return NULL;

  uint64_t wait_us = GAME_LIFECYCLE_POLL_INTERVAL_US;
  if (now_us != 0 && next_wake_us > now_us)
    wait_us = next_wake_us - now_us;
  else if (now_us != 0)
    wait_us = 0;

  timeout_out->tv_sec = (time_t)(wait_us / 1000000ull);
  timeout_out->tv_nsec = (long)((wait_us % 1000000ull) * 1000ull);
  return timeout_out;
}

static void update_sleep_retry(sleep_retry_state_t *retry, bool ok,
                               bool retryable, const char *what) {
  if (ok) {
    retry->done = true;
    retry->next_us = 0;
    retry->deadline_us = 0;
    return;
  }
  if (!retryable) {
    retry->exhausted = true;
    retry->next_us = 0;
    return;
  }
  uint64_t now_us = monotonic_time_us();
  if (retry->deadline_us == 0 && now_us != 0) {
    retry->deadline_us = now_us + GAME_SANDBOX_CLEANUP_TIMEOUT_US;
    log_debug("[SLEEP] %s incomplete; bounded retry armed", what);
  }
  if (now_us == 0 || now_us >= retry->deadline_us) {
    retry->exhausted = true;
    retry->next_us = 0;
    log_debug("[SLEEP] %s retry window ended; skipping remaining cleanup",
              what);
    return;
  }
  uint64_t next_us = now_us + GAME_LIFECYCLE_POLL_INTERVAL_US;
  retry->next_us = next_us < retry->deadline_us ? next_us : retry->deadline_us;
}

static bool try_sleep_usb_cleanup(sleep_lifecycle_state_t *state,
                                  bool shellcore_clear) {
  if (state->usb_sources.done || state->usb_sources.exhausted)
    return true;
  if (!runtime_sleep_mode_active() || game_lifecycle_stop_requested())
    return false;

  // Stage 1: Detach USB aliases from a retained live internal/M.2 sandbox.
  // This touches only the live game's /mnt/usb* aliases and must not be
  // blocked by a foreign app's PKG cleanup or failed ShellCore release.
  if (!state->usb_alias.done && !state->usb_alias.exhausted) {
    if (!sm_scanner_usb_watches_suspended() || g_pending_game_exit.active ||
        active_game_is_usb_backed() || sm_fakelib_game_has_pending_cleanup()) {
      state->usb_alias.next_us = 0;
    } else {
      uint64_t now_us = monotonic_time_us();
      if (state->usb_alias.next_us == 0 || now_us == 0 ||
          now_us >= state->usb_alias.next_us) {
        errno = 0;
        bool fakelib_ok = sm_fakelib_game_set_usb_suspended(true);
        int fakelib_errno = fakelib_ok ? 0 : (errno != 0 ? errno : EIO);
        if (!runtime_sleep_mode_active() || game_lifecycle_stop_requested())
          return false;
        if (!fakelib_ok && fakelib_errno != EBUSY) {
          log_debug("[SLEEP] USB sandbox suspend failed (%s); USB source "
                    "cleanup skipped",
                    strerror(fakelib_errno));
        }
        update_sleep_retry(&state->usb_alias, fakelib_ok,
                           fakelib_errno == EBUSY, "USB alias suspend");
      }
    }
  }

  // Stage 2: Unmount underlying USB mount stacks and backing images only after
  // USB aliases and all exited-title dependencies are completely released.
  if (!state->usb_alias.done || !sm_scanner_usb_watches_suspended() ||
      g_pending_game_exit.active || active_game_is_usb_backed() ||
      sm_fakelib_game_has_pending_cleanup() ||
      sm_pkg_backport_has_pending_cleanup() || !shellcore_clear ||
      (atomic_load(&g_active_game_pid) <= 0 &&
       sm_shellcore_service_has_prepared_mount())) {
    state->usb_sources.next_us = 0;
    return true;
  }

  uint64_t now_us = monotonic_time_us();
  if (state->usb_sources.next_us != 0 && now_us != 0 &&
      now_us < state->usb_sources.next_us) {
    return true;
  }

  bool usb_ok = false;
  runtime_mount_state_lock();
  bool can_unmount = runtime_sleep_mode_active() &&
                     !game_lifecycle_stop_requested() &&
                     sm_scanner_usb_watches_suspended();
  if (can_unmount)
    usb_ok = unmount_usb_sources_for_suspend();
  runtime_mount_state_unlock();
  if (!runtime_sleep_mode_active() || game_lifecycle_stop_requested())
    return false;
  if (!can_unmount) {
    state->usb_sources.next_us = 0;
    return true;
  }
  update_sleep_retry(&state->usb_sources, usb_ok, !usb_ok, "USB cleanup");
  return true;
}

static bool process_sleep_cleanup_work(sleep_lifecycle_state_t *state) {
  if (!runtime_sleep_mode_active() || game_lifecycle_stop_requested())
    return false;
  if (g_pending_game_exit.active)
    finalize_pending_game_exit();
  sm_fakelib_game_poll_cleanup();
  sm_pkg_backport_poll_cleanup();
  int release_status = sm_shellcore_service_release_exited_titles();
  if (!runtime_sleep_mode_active() || game_lifecycle_stop_requested())
    return false;
  if (state->entry_done)
    return try_sleep_usb_cleanup(state, release_status == 0);
  return true;
}

static void restore_suspended_game_on_resume(int kq, pid_t suspended_pid,
                                             const char *suspended_title_id,
                                             uint32_t suspended_app_id) {
  if (suspended_pid <= 0 || atomic_load(&g_active_game_pid) != suspended_pid ||
      !same_application_identity(g_active_game_title_id, g_active_game_app_id,
                                 suspended_title_id, suspended_app_id) ||
      runtime_sleep_mode_active() || game_lifecycle_stop_requested()) {
    return;
  }
  // Resolve the old owner before a deferred exec can replace it. A reused
  // PID is dispatched once here instead of being replayed a second time.
  remove_deferred_sleep_exec(suspended_pid);
  if (!is_process_alive(suspended_pid)) {
    handle_game_exit(suspended_pid);
    if (g_pending_game_exit.active && g_pending_game_exit.pid == suspended_pid)
      finalize_pending_game_exit();
    return;
  }

  char resolved_title_id[MAX_TITLE_ID] = {0};
  uint32_t resolved_app_id = 0;
  if (resolve_game_title_id(suspended_pid, resolved_title_id,
                            &resolved_app_id) &&
      !same_application_identity(resolved_title_id, resolved_app_id,
                                 suspended_title_id, suspended_app_id)) {
    handle_game_exit(suspended_pid);
    if (g_pending_game_exit.active && g_pending_game_exit.pid == suspended_pid)
      finalize_pending_game_exit();
    if (!is_supported_game_title_id(resolved_title_id))
      return;
  }

  // When AppInfo is temporarily unavailable on resume, preserve the live
  // session conservatively and let handle_game_exec() retry lookup safely.
  handle_game_exec(kq, suspended_pid);
}

static void dispatch_lifecycle_signals(void) {
  for (size_t i = 0; i < MAX_LIFECYCLE_SIGNALS; ++i) {
    if (runtime_sleep_mode_active() || game_lifecycle_stop_requested())
      return;
    pthread_mutex_lock(&g_game_lifecycle_start_mutex);
    if (!g_lifecycle_signal_count) {
      pthread_mutex_unlock(&g_game_lifecycle_start_mutex);
      break;
    }
    lifecycle_signal_t signal = g_lifecycle_signals[g_lifecycle_signal_head];
    g_lifecycle_signal_head =
        (g_lifecycle_signal_head + 1) % MAX_LIFECYCLE_SIGNALS;
    --g_lifecycle_signal_count;
    pthread_mutex_unlock(&g_game_lifecycle_start_mutex);
    if (signal.video_ready)
      sm_ps4_video_note_module_ready(signal.pid);
    else
      handle_process_spawned(signal.pid);
  }
}

static void *game_lifecycle_watcher_main(void *arg) {
  (void)arg;

  pid_t syscore_pid = find_pid_by_name("SceSysCore.elf", false);
  if (syscore_pid <= 0) {
    log_debug("  [GAME] failed to find SceSysCore.elf");
    set_game_lifecycle_start_result(false);
    return NULL;
  }

  int kq = kqueue();
  if (kq < 0) {
    log_debug("  [GAME] kqueue failed: %s", strerror(errno));
    set_game_lifecycle_start_result(false);
    return NULL;
  }

  struct kevent kev;
  EV_SET(&kev, (uintptr_t)syscore_pid, EVFILT_PROC, EV_ADD | EV_ENABLE | EV_CLEAR,
         NOTE_FORK | NOTE_EXEC | NOTE_TRACK, 0, NULL);
  if (kevent(kq, &kev, 1, NULL, 0, NULL) != 0) {
    log_debug("  [GAME] proc watch registration failed: %s",
              strerror(errno));
    close(kq);
    set_game_lifecycle_start_result(false);
    return NULL;
  }

  EV_SET(&kev, (uintptr_t)g_game_lifecycle_wake_pipe[0], EVFILT_READ,
         EV_ADD | EV_ENABLE | EV_CLEAR, 0, 0, NULL);
  if (kevent(kq, &kev, 1, NULL, 0, NULL) != 0) {
    log_debug("  [GAME] wake pipe registration failed: %s", strerror(errno));
    close(kq);
    set_game_lifecycle_start_result(false);
    return NULL;
  }

  int sandbox_watch_fd = register_game_sandbox_watch(kq);

  set_game_lifecycle_start_result(true);
  log_debug("  [GAME] lifecycle watcher started");

  sleep_lifecycle_state_t sleep_state;
  memset(&sleep_state, 0, sizeof(sleep_state));
  while (!game_lifecycle_stop_requested()) {
    if (runtime_sleep_mode_active()) {
      bool checked_alive = false;
      if (!sleep_state.active) {
        sleep_state.active = true;
        pid_t active_pid = atomic_load(&g_active_game_pid);
        if (active_pid > 0) {
          checked_alive = true;
          if (!is_process_alive(active_pid))
            handle_game_exit_for_sleep(active_pid, &sleep_state);
        }
      }
      if (!sleep_state.entry_done && sm_scanner_usb_watches_suspended()) {
        // A process handoff cannot safely span suspend cleanup: finalize the
        // dead owner now. A replacement NOTE_EXEC is deferred until resume and
        // remounts any runtime that sleep cleanup released.
        if (g_pending_game_exit.active)
          finalize_pending_game_exit();
        sleep_state.suspended_game_pid = atomic_load(&g_active_game_pid);
        sleep_state.suspended_game_title_id[0] = '\0';
        sleep_state.suspended_game_app_id = 0;
        bool active_game = snapshot_active_game_with_app(
            sleep_state.suspended_game_pid, sleep_state.suspended_game_title_id,
            &sleep_state.suspended_game_app_id);
        if (active_game && !checked_alive &&
            !is_process_alive(sleep_state.suspended_game_pid)) {
          handle_game_exit_for_sleep(sleep_state.suspended_game_pid,
                                     &sleep_state);
          active_game = false;
        }
        char source_path[MAX_PATH];
        bool has_mount_link =
            active_game &&
            read_mount_link(sleep_state.suspended_game_title_id, source_path,
                            sizeof(source_path));
        bool usb_game =
            active_game &&
            title_is_usb_backed(sleep_state.suspended_game_title_id,
                                source_path, has_mount_link);
        clear_all_pending_game_launches();
        sm_mdbg_game_shutdown();
        sleep_state.entry_done = true;

        bool sleep_cleanup_complete = true;
        if (usb_game) {
          sleep_cleanup_complete = terminate_game_for_sleep(
              kq, &sandbox_watch_fd, sleep_state.suspended_game_pid,
              sleep_state.suspended_game_title_id, "USB-backed", &sleep_state);
          if (sleep_cleanup_complete)
            clear_suspended_game_snapshot(&sleep_state);
          if (!runtime_sleep_mode_active() || game_lifecycle_stop_requested())
            continue;
        }
        if (sleep_cleanup_complete) {
          sleep_cleanup_complete = wait_for_shellcore_exit_cleanup_for_sleep(
              kq, &sandbox_watch_fd, usb_game, &sleep_state);
          if (!runtime_sleep_mode_active() || game_lifecycle_stop_requested())
            continue;
        }
        if (!sleep_cleanup_complete) {
          log_debug("[SLEEP] initial sleep cleanup incomplete; USB source "
                    "cleanup deferred");
        }
      }

      if (!runtime_sleep_mode_active() || game_lifecycle_stop_requested())
        continue;
      if (!process_sleep_cleanup_work(&sleep_state))
        continue;
      if (!runtime_sleep_mode_active() || game_lifecycle_stop_requested())
        continue;

      struct kevent event;
      struct timespec timeout;
      const struct timespec *timeout_ptr = compute_sleep_wait_timeout(
          &timeout, sandbox_watch_fd >= 0, &sleep_state);
      int nev = kevent(kq, NULL, 0, &event, 1, timeout_ptr);
      if (nev < 0) {
        if (errno == EINTR)
          continue;
        if (game_lifecycle_stop_requested())
          break;
        log_debug("  [GAME] sleep kevent wait failed: %s", strerror(errno));
        break;
      }
      if (nev > 0) {
        (void)handle_sleep_kevent(kq, &sandbox_watch_fd, &event, &sleep_state,
                                  NULL);
      }
      continue;
    }
    if (sleep_state.active || g_deferred_sleep_exec_count > 0) {
      pid_t suspended_pid = sleep_state.suspended_game_pid;
      uint32_t suspended_app_id = sleep_state.suspended_game_app_id;
      char suspended_title_id[MAX_TITLE_ID];
      (void)strlcpy(suspended_title_id, sleep_state.suspended_game_title_id,
                    sizeof(suspended_title_id));
      bool was_sleeping = sleep_state.active;
      memset(&sleep_state, 0, sizeof(sleep_state));

      if (!drain_game_lifecycle_events_nowait(kq, &sandbox_watch_fd,
                                              &sleep_state))
        break;
      if (runtime_sleep_mode_active() || game_lifecycle_stop_requested())
        continue;
      if (was_sleeping) {
        restore_suspended_game_on_resume(kq, suspended_pid, suspended_title_id,
                                         suspended_app_id);
        if (runtime_sleep_mode_active() || game_lifecycle_stop_requested())
          continue;
      }
      replay_deferred_sleep_execs(kq);
      if (runtime_sleep_mode_active() || game_lifecycle_stop_requested())
        continue;
      if (was_sleeping) {
        if (sandbox_watch_fd < 0)
          sandbox_watch_fd = register_game_sandbox_watch(kq);
        (void)sm_fakelib_game_set_usb_suspended(false);
        (void)sm_shellcore_service_release_exited_titles();
      }
      // The pipe may have been drained while asleep. Service queued signals
      // before the first potentially indefinite wait after WORKING.
      dispatch_lifecycle_signals();
      if (runtime_sleep_mode_active() || game_lifecycle_stop_requested())
        continue;
    }

    struct kevent event;
    struct timespec timeout;
    const struct timespec *timeout_ptr = compute_game_wait_timeout(
        &timeout, sandbox_watch_fd >= 0);
    int nev = kevent(kq, NULL, 0, &event, 1, timeout_ptr);
    if (nev < 0) {
      if (errno == EINTR)
        continue;
      if (game_lifecycle_stop_requested())
        break;
      log_debug("  [GAME] kevent wait failed: %s", strerror(errno));
      break;
    }
    if (nev > 0)
      dispatch_awake_kevent(kq, &sandbox_watch_fd, &event, &sleep_state);

    if (runtime_sleep_mode_active() || game_lifecycle_stop_requested())
      continue;
    dispatch_lifecycle_signals();
    if (runtime_sleep_mode_active() || game_lifecycle_stop_requested())
      continue;
    poll_game_modules(kq);
    sm_fakelib_game_poll_cleanup();
    sm_pkg_backport_poll_cleanup();
    sm_ps4_memory_poll();
    sm_game_patches_poll();
    sm_ps4_video_poll();
    (void)sm_shellcore_service_release_exited_titles();
  }

  clear_all_pending_game_launches();
  clear_deferred_sleep_execs();
  sm_fakelib_game_shutdown();
  sm_pkg_backport_shutdown();
  sm_mdbg_game_shutdown();
  publish_active_game(0, NULL, 0);
  clear_pending_game_exit();
  if (sandbox_watch_fd >= 0)
    close(sandbox_watch_fd);
  close(kq);
  log_debug("  [GAME] lifecycle watcher stopped");
  return NULL;
}

bool start_game_lifecycle_watcher(void) {
  if (g_game_lifecycle_thread_started)
    return true;
  int wake_pipe[2];
  if (pipe(wake_pipe) != 0) {
    log_debug("  [GAME] wake pipe creation failed: %s", strerror(errno));
    return false;
  }
  if (!sm_set_fd_nonblocking(wake_pipe[0]) ||
      !sm_set_fd_nonblocking(wake_pipe[1])) {
    log_debug("  [GAME] wake pipe nonblocking setup failed: %s",
              strerror(errno));
    close(wake_pipe[0]);
    close(wake_pipe[1]);
    return false;
  }

  atomic_store_explicit(&g_game_lifecycle_stop_requested, false,
                        memory_order_relaxed);
  atomic_store(&g_app_focus_state, 0);
  clear_pending_game_exit();
  pthread_mutex_lock(&g_game_lifecycle_start_mutex);
  g_lifecycle_signal_head = g_lifecycle_signal_count = 0;
  g_game_lifecycle_wake_pipe[0] = wake_pipe[0];
  g_game_lifecycle_wake_pipe[1] = wake_pipe[1];
  g_game_lifecycle_start_ready = false;
  g_game_lifecycle_start_success = false;
  pthread_mutex_unlock(&g_game_lifecycle_start_mutex);

  int rc =
      pthread_create(&g_game_lifecycle_thread, NULL, game_lifecycle_watcher_main,
                     NULL);
  if (rc != 0) {
    log_debug("  [GAME] watcher start failed: %s", strerror(rc));
    close_game_lifecycle_wake_pipe();
    return false;
  }

  pthread_mutex_lock(&g_game_lifecycle_start_mutex);
  while (!g_game_lifecycle_start_ready)
    pthread_cond_wait(&g_game_lifecycle_start_cond, &g_game_lifecycle_start_mutex);
  bool start_success = g_game_lifecycle_start_success;
  pthread_mutex_unlock(&g_game_lifecycle_start_mutex);

  if (!start_success) {
    (void)pthread_join(g_game_lifecycle_thread, NULL);
    close_game_lifecycle_wake_pipe();
    return false;
  }

  g_game_lifecycle_thread_started = true;
  return true;
}

static int write_game_lifecycle_wake_locked(void) {
  if (g_game_lifecycle_wake_pipe[1] < 0)
    return ENOENT;
  char wake = 'x';
  ssize_t written;
  do {
    written = write(g_game_lifecycle_wake_pipe[1], &wake, sizeof(wake));
  } while (written < 0 && errno == EINTR);
  if (written == sizeof(wake) ||
      (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)))
    return 0;
  return written < 0 ? errno : EIO;
}

void wake_game_lifecycle_watcher(void) {
  pthread_mutex_lock(&g_game_lifecycle_start_mutex);
  int write_errno = write_game_lifecycle_wake_locked();
  pthread_mutex_unlock(&g_game_lifecycle_start_mutex);
  if (write_errno != 0 && write_errno != ENOENT) {
    log_debug("  [GAME] wake pipe write failed: %s", strerror(write_errno));
  }
}

static bool queue_lifecycle_signal(pid_t pid, bool video_ready) {
  if (pid <= 0)
    return false;
  pthread_mutex_lock(&g_game_lifecycle_start_mutex);
  bool queued = g_game_lifecycle_wake_pipe[1] >= 0 &&
                !atomic_load_explicit(&g_game_lifecycle_stop_requested,
                                      memory_order_relaxed) &&
                g_lifecycle_signal_count < MAX_LIFECYCLE_SIGNALS;
  if (queued) {
    size_t tail = (g_lifecycle_signal_head + g_lifecycle_signal_count) %
                  MAX_LIFECYCLE_SIGNALS;
    g_lifecycle_signals[tail] = (lifecycle_signal_t){pid, video_ready};
    ++g_lifecycle_signal_count;
  }
  int write_errno = queued ? write_game_lifecycle_wake_locked() : 0;
  if (write_errno) {
    --g_lifecycle_signal_count;
    queued = false;
  }
  pthread_mutex_unlock(&g_game_lifecycle_start_mutex);
  if (write_errno)
    log_debug("  [GAME] lifecycle signal wake failed: %s",
              strerror(write_errno));
  return queued;
}

bool sm_game_lifecycle_note_video_ready(pid_t pid) {
  return queue_lifecycle_signal(pid, true);
}

bool sm_game_lifecycle_note_process_spawned(pid_t pid) {
  return queue_lifecycle_signal(pid, false);
}

void stop_game_lifecycle_watcher(void) {
  if (!g_game_lifecycle_thread_started)
    return;

  atomic_store_explicit(&g_game_lifecycle_stop_requested, true,
                        memory_order_relaxed);
  wake_game_lifecycle_watcher();

  (void)pthread_join(g_game_lifecycle_thread, NULL);
  g_game_lifecycle_thread_started = false;
  atomic_store(&g_app_focus_state, 0);
  pthread_mutex_lock(&g_game_lifecycle_start_mutex);
  g_lifecycle_signal_head = g_lifecycle_signal_count = 0;
  pthread_mutex_unlock(&g_game_lifecycle_start_mutex);
  publish_active_game(0, NULL, 0);
  close_game_lifecycle_wake_pipe();
  atomic_store_explicit(&g_game_lifecycle_stop_requested, false,
                        memory_order_relaxed);
}

bool sm_game_lifecycle_has_active_game(void) {
  return atomic_load(&g_active_game_pid) > 0 ||
         atomic_load(&g_game_exit_handoff_pending);
}

pid_t sm_game_lifecycle_active_process(char title_id[MAX_TITLE_ID]) {
  title_id[0] = '\0';
  pid_t pid = atomic_load(&g_active_game_pid);
  if (pid > 0 && resolve_game_title_id(pid, title_id, NULL) &&
      is_supported_game_title_id(title_id)) return pid;
  title_id[0] = '\0';
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  size_t size = 0;
  if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size || size > 4u * 1024u * 1024u) return 0;
  uint8_t *data = malloc(size);
  if (!data) return 0;
  pid_t found = 0;
  if (!sysctl(mib, 4, data, &size, NULL, 0)) {
    for (size_t offset = 0; offset + sizeof(int) <= size;) {
      int record_size;
      memcpy(&record_size, data + offset, sizeof(record_size));
      if (record_size <= 0 || (size_t)record_size > size - offset ||
          (size_t)record_size < offsetof(struct kinfo_proc, ki_tdname) + sizeof(((struct kinfo_proc *)0)->ki_tdname)) break;
      const struct kinfo_proc *process = (const struct kinfo_proc *)(data + offset);
      if (process->ki_pid > 0 && !strncmp(process->ki_tdname, "eboot", 5) &&
          resolve_game_title_id(process->ki_pid, title_id, NULL) && is_supported_game_title_id(title_id)) {
        found = process->ki_pid;
        break;
      }
      offset += (size_t)record_size;
    }
  }
  free(data);
  if (!found) title_id[0] = '\0';
  return found;
}

bool sm_game_lifecycle_active_title(char title_id[MAX_TITLE_ID]) {
  return sm_game_lifecycle_active_process(title_id) > 0;
}

bool sm_game_lifecycle_background_title(char title_id[MAX_TITLE_ID]) {
  uint64_t state = atomic_load(&g_background_game_state);
  bool allowed = state != GAME_BACKGROUND_BLOCKED &&
                 (state & GAME_BACKGROUND_TITLE_BLOCKED) == 0;
  if (title_id)
    title_id[0] = '\0';
  if (state == GAME_BACKGROUND_BLOCKED || state == GAME_BACKGROUND_IDLE ||
      !title_id)
    return allowed;
  uint64_t identity =
      (state & ~GAME_BACKGROUND_TITLE_BLOCKED) - GAME_BACKGROUND_TITLE_BASE;
  uint64_t prefix = identity / GAME_BACKGROUND_TITLE_RANGE;
  for (size_t i = 4u; i > 0; --i) {
    title_id[i - 1u] = (char)('A' + prefix % 26u);
    prefix /= 26u;
  }
  (void)snprintf(title_id + 4u, MAX_TITLE_ID - 4u, "%05u",
                 (unsigned int)(identity % GAME_BACKGROUND_TITLE_RANGE));
  return allowed;
}

static void publish_app_focus(uint64_t focus) {
  // The flag monitor is the only producer; the lifecycle consumer clears only
  // PENDING, keeping this comparison stable across consumption.
  uint64_t previous = atomic_load(&g_app_focus_state);
  if ((previous & ~GAME_APP_FOCUS_PENDING) == focus)
    return;
  atomic_store(&g_app_focus_state, focus | GAME_APP_FOCUS_PENDING);
  wake_game_lifecycle_watcher();
}

void sm_game_lifecycle_note_app_focus(uint32_t app_id) {
  publish_app_focus(GAME_APP_FOCUS_KNOWN | app_id);
}

void sm_game_lifecycle_invalidate_app_focus(void) {
  publish_app_focus(0);
}

bool refresh_game_lifecycle_watcher(void) {
  if (!g_game_lifecycle_thread_started)
    return start_game_lifecycle_watcher();

  wake_game_lifecycle_watcher();
  return true;
}
