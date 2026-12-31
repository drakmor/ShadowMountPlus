#include "host_platform.h"
#include "sm_limits.h"

static void sm_ampr_updater_on_game_change(void) {}
static void sm_ps4_memory_on_exec(pid_t p, const char *t, uint32_t id) {
  (void)p; (void)t; (void)id;
}
static void sm_ps4_profiles_on_exec(const char *t) { (void)t; }
static void sm_game_patches_on_exec(pid_t p, const char *t) { (void)p; (void)t; }
static void sm_ps4_video_on_exec(pid_t p, const char *t) { (void)p; (void)t; }
static void sm_ps4_memory_on_exit(pid_t p) { (void)p; }
static void sm_game_patches_reset(void) {}
static void sm_ps4_video_reset(void) {}
static uint64_t sm_ps4_memory_next_wake_us(void) { return 0; }
static uint64_t sm_ps4_video_next_wake_us(void) { return 0; }
static uint64_t sm_game_patches_next_wake_us(void) { return 0; }

enum {
  EVFILT_READ = -1,
  EVFILT_VNODE = -4,
  EVFILT_PROC = -5,
  NOTE_DELETE = 0x0001u,
  NOTE_WRITE = 0x0002u,
  NOTE_RENAME = 0x0020u,
  NOTE_REVOKE = 0x0040u,
  NOTE_EXIT = 0x80000000u,
  NOTE_EXEC = 0x20000000u,
  NOTE_TRACKERR = 0x00000002u,
};

struct kevent {
  uintptr_t ident;
  short filter;
  unsigned short flags;
  unsigned int fflags;
  intptr_t data;
  void *udata;
};

typedef int sm_l10n_key_t;

// --- Synthetic environment state ---
static uint64_t now_us;
static bool sleeping;
static bool stop_requested_flag;
static bool scanner_usb_suspended;
static bool sandbox_present;
static bool sandbox_present_by_title;
static char sandbox_present_title[MAX_TITLE_ID];
static bool mount_present_primary;
static bool mount_present_secondary;
static int shell_fail_count;
static int shell_fail_errno;
static bool shell_protected_primary;
static int fake_fail_count;
static int fake_fail_errno;
static int pkg_fail_count;
static int pkg_fail_errno;
static bool usb_links_fail;
static bool usb_images_fail;
static int usb_links_fail_count;
static int usb_images_fail_count;
static unsigned usb_image_stage_calls;
static unsigned usb_dir_cleanup_calls;
static bool flip_sleep_off_after_links;
static bool flip_sleep_off_after_images;
static bool mount_link_is_usb;
static bool mount_link_is_m2;
static bool image_link_is_usb;
static bool reregister_sandbox_watch_ok;
static int next_reregister_watch_fd;

static pid_t kill_reject_pid;
static int kill_reject_errno;
static pid_t alive_pids[8];
static size_t alive_pid_count;
static bool appinfo_valid;
static pid_t appinfo_pid;
static uint32_t appinfo_app_id;
static char appinfo_title_id[MAX_TITLE_ID];
static bool data_mounted_primary;
static bool ensure_runtime_ok;
static bool register_watch_ok;
static int register_watch_errno;
static unsigned mdbg_exec_calls;
static unsigned mdbg_handoff_calls;
static unsigned fakelib_exec_calls;
static unsigned pkg_exec_calls;
static unsigned ensure_runtime_calls;

static pthread_mutex_t g_game_lifecycle_start_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned signal_count;

static void handle_process_spawned(pid_t pid) {
  assert(!sleeping && pid == 456 && signal_count == 0);
  ++signal_count;
}

static void sm_ps4_video_note_module_ready(pid_t pid) {
  assert(!sleeping && pid == 456 && signal_count == 1);
  ++signal_count;
}

static void sm_ps4_memory_launch_failed(const char *title, bool pending) {
  (void)title;
  (void)pending;
}

static bool sm_game_lifecycle_background_title(char title[MAX_TITLE_ID]) {
  title[0] = 0;
  return false;
}

static uint8_t sm_config_get_title_ps4_policy(const char *title, uint64_t *revision) {
  (void)title;
  *revision = 0;
  return 0;
}

static bool sm_ps4_profiles_apply_title(const char *title, bool launch,
                                        uint8_t policy, uint64_t revision) {
  (void)title;
  (void)launch;
  (void)policy;
  (void)revision;
  return true;
}

// --- Counters ---
static unsigned db_calls;
static char last_db_title[MAX_TITLE_ID];
static unsigned shell_calls;
static unsigned sleep_delays;
static unsigned fake_calls;
static unsigned pkg_calls;
static unsigned wake_count;
static unsigned scanner_wakes;
static unsigned drain_pipe_calls;
static unsigned usb_cleanup_calls;
static unsigned usb_cleanup_while_awake;
static unsigned sigkill_calls;
static unsigned sandbox_reregister_calls;
static unsigned mdbg_shutdown_calls;
static unsigned mdbg_exit_calls;
static unsigned fakelib_usb_resume_calls;

static pid_t exec_log[32];
static size_t exec_log_count;
static unsigned exec_while_sleeping;

// --- Event queue for synthetic kevent() ---
typedef struct {
  uint64_t at_us;
  struct kevent kev;
  bool flip_sleep_off;
  bool flip_sleep_on;
  bool flip_stop_on;
  bool clear_sandbox;
  bool set_scanner_suspended;
  bool delivered;
} scheduled_event_t;

static scheduled_event_t g_events[32];
static size_t g_event_count;
static unsigned kevent_calls;
static unsigned infinite_kevent_waits;
static unsigned max_kevent_calls;
static bool break_on_infinite_wait;
static bool flip_sleep_off_on_lock;
static bool mount_locked, verify_mount_lock, resleep_before_second_release;
static bool old_gone_on_resume;
static pid_t publish_replayed_pid;
static bool reuse_live_pid, replay_handoff;
static bool flip_sleep_on_on_lock;
static bool flip_stop_on_lock;
static bool flip_scanner_off_on_lock;
static bool flip_sleep_on_mid_drain;
static bool flip_sleep_on_mid_drain_done;

static void clear_alive_pids(void) { alive_pid_count = 0; }
static void add_alive_pid(pid_t pid) {
  assert(alive_pid_count < sizeof(alive_pids) / sizeof(alive_pids[0]));
  alive_pids[alive_pid_count++] = pid;
}
static void remove_alive_pid(pid_t pid) {
  for (size_t i = 0; i < alive_pid_count; ++i) {
    if (alive_pids[i] == pid) {
      alive_pids[i] = alive_pids[--alive_pid_count];
      return;
    }
  }
}
static bool is_pid_in_alive_set(pid_t pid) {
  if (reuse_live_pid && pid == 122 && !sleeping)
    return true;
  if (pid == 122 && old_gone_on_resume && !sleeping)
    return false;
  for (size_t i = 0; i < alive_pid_count; ++i) {
    if (alive_pids[i] == pid)
      return true;
  }
  return false;
}

static void push_event(scheduled_event_t ev) {
  assert(g_event_count < sizeof(g_events) / sizeof(g_events[0]));
  g_events[g_event_count++] = ev;
}

// --- Stubs required by extracted production functions ---
static uint64_t monotonic_time_us(void) { return now_us; }
static bool runtime_sleep_mode_active(void) { return sleeping; }
static bool should_stop_requested(void) { return stop_requested_flag; }
static void sm_scanner_wake(void) { ++scanner_wakes; }
static void wake_game_lifecycle_watcher(void) { ++wake_count; }
static void log_debug(const char *fmt, ...) { (void)fmt; }
static void runtime_mount_state_lock(void) {
  assert(!mount_locked);
  mount_locked = true;
  if (resleep_before_second_release && shell_calls == 1)
    sleeping = true;
  if (flip_sleep_off_on_lock) {
    sleeping = false;
    flip_sleep_off_on_lock = false;
  }
  if (flip_sleep_on_on_lock) {
    sleeping = true;
    flip_sleep_on_on_lock = false;
  }
  if (flip_stop_on_lock) {
    stop_requested_flag = true;
    flip_stop_on_lock = false;
  }
  if (flip_scanner_off_on_lock) {
    scanner_usb_suspended = false;
    flip_scanner_off_on_lock = false;
  }
}
static void runtime_mount_state_unlock(void) {
  assert(mount_locked);
  mount_locked = false;
}
static int sceKernelUsleep(unsigned int delay) {
  now_us += delay;
  ++sleep_delays;
  return 0;
}
static bool sm_scanner_usb_watches_suspended(void) {
  return scanner_usb_suspended;
}
static void sm_mdbg_game_shutdown(void) { ++mdbg_shutdown_calls; }
static void sm_mdbg_game_on_exit(pid_t pid) {
  (void)pid;
  ++mdbg_exit_calls;
}
static void sm_mdbg_game_on_exec(pid_t pid, const char *title_id,
                                 uint64_t exec_time_us) {
  (void)pid;
  (void)title_id;
  (void)exec_time_us;
  ++mdbg_exec_calls;
}
static void sm_mdbg_game_handoff(pid_t old_pid, pid_t new_pid) {
  (void)old_pid;
  (void)new_pid;
  ++mdbg_handoff_calls;
}
static uint64_t sm_mdbg_next_wake_us(void) { return 0; }
static bool is_data_mounted(const char *title_id) {
  if (verify_mount_lock)
    assert(mount_locked);
  return data_mounted_primary && title_id && strcmp(title_id, "PPSA12345") == 0;
}
static bool sm_shellcore_ensure_title_runtime(const char *title_id) {
  (void)title_id;
  ++ensure_runtime_calls;
  return ensure_runtime_ok;
}
static void sm_fakelib_game_on_launch_failed(const char *title_id) {
  (void)title_id;
}
static void sm_pkg_backport_on_launch_failed(const char *title_id) {
  (void)title_id;
}
static void sm_fakelib_game_on_exec(pid_t pid, const char *title_id,
                                    bool notify_user) {
  (void)pid;
  (void)title_id;
  (void)notify_user;
  ++fakelib_exec_calls;
}
static void sm_pkg_backport_on_exec(pid_t pid, const char *title_id) {
  (void)pid;
  (void)title_id;
  ++pkg_exec_calls;
}
static bool register_game_exit_watch(int kq, pid_t pid) {
  (void)kq;
  (void)pid;
  if (!register_watch_ok) {
    errno = register_watch_errno != 0 ? register_watch_errno : ESRCH;
    return false;
  }
  return true;
}
static bool is_supported_game_title_id(const char *s) {
  return s && strlen(s) == 9 && strncmp(s, "PPSA", 4) == 0;
}
static bool read_mount_link(const char *title, char *source, size_t size) {
  assert(title && title[0]);
  if (mount_link_is_usb)
    strlcpy(source, "/mnt/usb0/homebrew/Game", size);
  else if (mount_link_is_m2)
    strlcpy(source, "/mnt/ext1/homebrew/Game", size);
  else
    strlcpy(source, "/data/homebrew/Game", size);
  return true;
}
static bool read_mount_image_link(const char *title, char *out, size_t len) {
  (void)title;
  if (!image_link_is_usb)
    return false;
  strlcpy(out, "/mnt/usb0/homebrew/Game.ffpfsc", len);
  return true;
}
static int normalize_snd0info_for_title(const char *title) {
  assert(title && title[0]);
  ++db_calls;
  strlcpy(last_db_title, title, sizeof(last_db_title));
  return 1;
}
static bool sm_shellcore_title_is_protected(const char *title) {
  return shell_protected_primary && strcmp(title, "PPSA12345") == 0;
}
static bool unmount_title_runtime_layers(const char *title) {
  assert(title && title[0]);
  ++shell_calls;
  if (shell_fail_count > 0) {
    --shell_fail_count;
    errno = shell_fail_errno != 0 ? shell_fail_errno : EBUSY;
    return false;
  }
  if (strcmp(title, "PPSA12345") == 0)
    mount_present_primary = false;
  if (strcmp(title, "PPSA54321") == 0)
    mount_present_secondary = false;
  return true;
}
static bool unmount_title_runtime_layers_quiet(const char *title) {
  return unmount_title_runtime_layers(title);
}
static bool release_backing_image(const char *title) {
  (void)title;
  return true;
}
static bool sm_shellcore_service_title_sandbox_exists(const char *tid) {
  if (sandbox_present_by_title)
    return tid && strcmp(tid, sandbox_present_title) == 0;
  return sandbox_present;
}
static bool cleanup_usb_mount_links_for_suspend(void) {
  bool ok = true;
  if (usb_links_fail_count > 0) {
    --usb_links_fail_count;
    ok = false;
  } else if (usb_links_fail) {
    ok = false;
  }
  if (flip_sleep_off_after_links) {
    sleeping = false;
    flip_sleep_off_after_links = false;
  }
  return ok;
}
static bool unmount_usb_image_mounts_for_suspend(void) {
  ++usb_image_stage_calls;
  bool ok = true;
  if (usb_images_fail_count > 0) {
    --usb_images_fail_count;
    ok = false;
  } else if (usb_images_fail) {
    ok = false;
  }
  if (flip_sleep_off_after_images) {
    sleeping = false;
    flip_sleep_off_after_images = false;
  }
  return ok;
}
static void cleanup_mount_dirs(void) { ++usb_dir_cleanup_calls; }
static int register_game_sandbox_watch(int kq) {
  (void)kq;
  ++sandbox_reregister_calls;
  return reregister_sandbox_watch_ok ? next_reregister_watch_fd : -1;
}
static int test_close(int fd) {
  (void)fd;
  return 0;
}
static int test_kill(pid_t pid, int sig) {
  if (sig == SIGKILL) {
    ++sigkill_calls;
    if (kill_reject_pid == pid && kill_reject_errno != 0) {
      errno = kill_reject_errno;
      return -1;
    }
    if (!is_pid_in_alive_set(pid)) {
      errno = ESRCH;
      return -1;
    }
    return 0;
  }
  if (sig == 0) {
    if (is_pid_in_alive_set(pid))
      return 0;
    errno = ESRCH;
    return -1;
  }
  return 0;
}
static bool resolve_game_title_id(pid_t pid, char title_id[MAX_TITLE_ID],
                                  uint32_t *app_id_out) {
  if (!appinfo_valid || pid != appinfo_pid)
    return false;
  strlcpy(title_id, appinfo_title_id, MAX_TITLE_ID);
  if (app_id_out)
    *app_id_out = appinfo_app_id;
  return true;
}

static bool sm_game_lifecycle_has_active_game(void);

#include "sleep_types.inc"

// FakeLib & PKG I/O stubs operating on production structs
static bool unmount_sandbox_layer(fakelib_layer_t *layer) {
  assert(layer->owned_mount);
  ++fake_calls;
  if (fake_fail_count > 0) {
    --fake_fail_count;
    errno = fake_fail_errno != 0 ? fake_fail_errno : EBUSY;
    return false;
  }
  return true;
}
static bool mount_sandbox_storage_roots(const char *title, const char *path,
                                        bool usb) {
  (void)title;
  (void)path;
  if (usb)
    ++fakelib_usb_resume_calls;
  return true;
}
static bool cleanup_session_locked(pkg_backport_session_t *session,
                                   const char *reason) {
  (void)reason;
  session->ready = false;
  ++pkg_calls;
  if (pkg_fail_count > 0) {
    --pkg_fail_count;
    errno = pkg_fail_errno != 0 ? pkg_fail_errno : EBUSY;
    return false;
  }
  session->installed = false;
  session->cleanup_next_us = 0;
  session->cleanup_deadline_us = 0;
  return true;
}

static void drain_game_lifecycle_wake_pipe(void) { ++drain_pipe_calls; }
static void publish_active_game(pid_t pid, const char *title_id, uint32_t app_id);
static bool dispatch_game_launch(int kq, pid_t pid, uint64_t exec_time_us,
                                 const char *title_id, uint32_t app_id);
static int claim_prepared_title(const char *title_id, bool request, bool *claimed);
static void finish_prepared_title(const char *title_id, bool cancel_launch);

static void handle_game_exec(int kq, pid_t pid) {
  if (reuse_live_pid && pid == 122) {
    bool claimed = false;
    assert(!claim_prepared_title("PPSA54321", true, &claimed));
    finish_prepared_title("PPSA54321", false);
    assert(dispatch_game_launch(kq, pid, now_us, "PPSA54321", 44));
  } else if (replay_handoff && pid == 456) {
    assert(dispatch_game_launch(kq, pid, now_us, "PPSA12345", 33));
  }
  if (pid == publish_replayed_pid)
    publish_active_game(pid, "PPSA54321", 44);
  (void)kq;
  if (sleeping)
    ++exec_while_sleeping;
  if (exec_log_count < sizeof(exec_log) / sizeof(exec_log[0]))
    exec_log[exec_log_count++] = pid;
  if (flip_sleep_on_mid_drain && !flip_sleep_on_mid_drain_done) {
    sleeping = true;
    flip_sleep_on_mid_drain_done = true;
  }
}

static int kevent(int kq, const struct kevent *changes, int nchanges,
                  struct kevent *events, int cap,
                  const struct timespec *timeout) {
  assert(kq == 44 && changes == NULL && nchanges == 0 && cap >= 1);
  ++kevent_calls;
  assert(kevent_calls <= max_kevent_calls);

  // Check if any undelivered event is already due at now_us.
  int delivered = 0;
  for (size_t i = 0; i < g_event_count && delivered < cap; ++i) {
    if (g_events[i].delivered)
      continue;
    if (g_events[i].at_us <= now_us) {
      g_events[i].delivered = true;
      if (g_events[i].flip_sleep_off)
        sleeping = false;
      if (g_events[i].flip_sleep_on)
        sleeping = true;
      if (g_events[i].flip_stop_on)
        stop_requested_flag = true;
      if (g_events[i].clear_sandbox)
        sandbox_present = false;
      if (g_events[i].set_scanner_suspended)
        scanner_usb_suspended = true;
      events[delivered++] = g_events[i].kev;
      if (g_events[i].kev.filter == EVFILT_PROC &&
          (g_events[i].kev.fflags & NOTE_EXIT) != 0) {
        remove_alive_pid((pid_t)g_events[i].kev.ident);
      }
      if (cap == 1)
        return 1;
    }
  }
  if (delivered > 0)
    return delivered;

  // Non-blocking poll (timeout == 0).
  if (timeout && timeout->tv_sec == 0 && timeout->tv_nsec == 0)
    return 0;

  // Find earliest future scheduled event.
  size_t next_idx = g_event_count;
  for (size_t i = 0; i < g_event_count; ++i) {
    if (g_events[i].delivered)
      continue;
    if (next_idx == g_event_count ||
        g_events[i].at_us < g_events[next_idx].at_us) {
      next_idx = i;
    }
  }

  if (timeout == NULL) {
    ++infinite_kevent_waits;
    if (next_idx == g_event_count) {
      if (break_on_infinite_wait) {
        errno = EIO;
        return -1;
      }
      assert(!"unexpected indefinite kevent wait with no remaining events");
    }
    now_us = g_events[next_idx].at_us;
    g_events[next_idx].delivered = true;
    if (g_events[next_idx].flip_sleep_off)
      sleeping = false;
    if (g_events[next_idx].flip_sleep_on)
      sleeping = true;
    if (g_events[next_idx].flip_stop_on)
      stop_requested_flag = true;
    if (g_events[next_idx].clear_sandbox)
      sandbox_present = false;
    if (g_events[next_idx].set_scanner_suspended)
      scanner_usb_suspended = true;
    events[0] = g_events[next_idx].kev;
    if (g_events[next_idx].kev.filter == EVFILT_PROC &&
        (g_events[next_idx].kev.fflags & NOTE_EXIT) != 0) {
      remove_alive_pid((pid_t)g_events[next_idx].kev.ident);
    }
    return 1;
  }

  uint64_t wait_us = (uint64_t)timeout->tv_sec * 1000000ull +
                     (uint64_t)timeout->tv_nsec / 1000ull;
  uint64_t target_us = now_us + wait_us;
  if (next_idx < g_event_count && g_events[next_idx].at_us <= target_us) {
    now_us = g_events[next_idx].at_us;
    g_events[next_idx].delivered = true;
    if (g_events[next_idx].flip_sleep_off)
      sleeping = false;
    if (g_events[next_idx].flip_sleep_on)
      sleeping = true;
    if (g_events[next_idx].flip_stop_on)
      stop_requested_flag = true;
    if (g_events[next_idx].clear_sandbox)
      sandbox_present = false;
    if (g_events[next_idx].set_scanner_suspended)
      scanner_usb_suspended = true;
    events[0] = g_events[next_idx].kev;
    if (g_events[next_idx].kev.filter == EVFILT_PROC &&
        (g_events[next_idx].kev.fflags & NOTE_EXIT) != 0) {
      remove_alive_pid((pid_t)g_events[next_idx].kev.ident);
    }
    return 1;
  }

  now_us = target_us;
  return 0;
}

#define close test_close
#define kill test_kill
#define unmount_usb_sources_for_suspend prod_unmount_usb_sources_for_suspend
#include "sleep_scan.inc"
#undef unmount_usb_sources_for_suspend

static bool unmount_usb_sources_for_suspend(void) {
  ++usb_cleanup_calls;
  if (!sleeping)
    ++usb_cleanup_while_awake;
  return prod_unmount_usb_sources_for_suspend();
}

// Model a second thread finishing its release immediately after the service
// mutex is dropped. Disarm before calling back into the service.
static void end_runtime_release(const char *title_id);
static bool finish_on_unlock;

static int unlock_then_finish(pthread_mutex_t *mutex) {
  int rc = pthread_mutex_unlock(mutex);
  if (rc == 0 && finish_on_unlock && mutex == &g_service.mutex) {
    finish_on_unlock = false;
    end_runtime_release("PPSA88888");
  }
  return rc;
}

#define pthread_mutex_unlock unlock_then_finish
#include "sleep_helpers.inc"
#undef pthread_mutex_unlock
#undef kill
#undef close

static const char *const TID_PRIMARY = "PPSA12345";
static const char *const TID_SECONDARY = "PPSA54321";

static void seed_state(bool with_owner, bool in_sleep) {
  assert(!mount_locked);
  verify_mount_lock = resleep_before_second_release = old_gone_on_resume = false;
  publish_replayed_pid = 0;
  reuse_live_pid = replay_handoff = false;
  now_us = 1000000ull;
  sleeping = in_sleep;
  stop_requested_flag = false;
  scanner_usb_suspended = true;
  sandbox_present = false;
  sandbox_present_by_title = false;
  sandbox_present_title[0] = '\0';
  mount_present_primary = with_owner;
  mount_present_secondary = false;
  shell_fail_count = 0;
  shell_fail_errno = EBUSY;
  shell_protected_primary = false;
  fake_fail_count = 0;
  fake_fail_errno = EBUSY;
  pkg_fail_count = 0;
  pkg_fail_errno = EBUSY;
  usb_links_fail = false;
  usb_images_fail = false;
  usb_links_fail_count = 0;
  usb_images_fail_count = 0;
  usb_image_stage_calls = 0;
  usb_dir_cleanup_calls = 0;
  flip_sleep_off_after_links = false;
  flip_sleep_off_after_images = false;
  mount_link_is_usb = false;
  mount_link_is_m2 = false;
  image_link_is_usb = false;
  reregister_sandbox_watch_ok = false;
  next_reregister_watch_fd = 77;
  kill_reject_pid = 0;
  kill_reject_errno = 0;
  clear_alive_pids();
  add_alive_pid(122);
  appinfo_valid = true;
  appinfo_pid = 122;
  appinfo_app_id = 33;
  strlcpy(appinfo_title_id, TID_PRIMARY, sizeof(appinfo_title_id));
  data_mounted_primary = with_owner;
  ensure_runtime_ok = true;
  register_watch_ok = true;
  register_watch_errno = 0;
  mdbg_exec_calls = 0;
  mdbg_handoff_calls = 0;
  fakelib_exec_calls = 0;
  pkg_exec_calls = 0;
  ensure_runtime_calls = 0;

  db_calls = 0;
  last_db_title[0] = '\0';
  shell_calls = 0;
  sleep_delays = 0;
  fake_calls = 0;
  pkg_calls = 0;
  wake_count = 0;
  scanner_wakes = 0;
  drain_pipe_calls = 0;
  usb_cleanup_calls = 0;
  usb_cleanup_while_awake = 0;
  sigkill_calls = 0;
  sandbox_reregister_calls = 0;
  mdbg_shutdown_calls = 0;
  mdbg_exit_calls = 0;
  fakelib_usb_resume_calls = 0;
  exec_log_count = 0;
  exec_while_sleeping = 0;
  g_event_count = 0;
  kevent_calls = 0;
  infinite_kevent_waits = 0;
  max_kevent_calls = 200;
  break_on_infinite_wait = false;
  flip_sleep_off_on_lock = false;
  flip_sleep_on_on_lock = false;
  flip_stop_on_lock = false;
  flip_scanner_off_on_lock = false;
  flip_sleep_on_mid_drain = false;
  flip_sleep_on_mid_drain_done = false;

  atomic_store(&g_game_lifecycle_stop_requested, false);
  signal_count = 0;
  g_lifecycle_signal_head = g_lifecycle_signal_count = 0;
  g_game_lifecycle_wake_pipe[0] = 8;
  g_game_lifecycle_wake_pipe[1] = 9;
  clear_all_pending_game_launches();
  clear_deferred_sleep_execs();
  clear_pending_game_exit();
  publish_active_game(122, TID_PRIMARY, 33);

  clear_mount_owner(&g_service.prepared);
  clear_mount_owner(&g_service.outgoing);
  g_service.stop_requested = false;
  g_service.prepare_in_progress = false;
  g_service.launch_pending = false;
  g_service.pending_launch_title_id[0] = '\0';
  g_service.external_mutation_in_progress = false;
  g_service.releasing_title_id[0] = '\0';
  memset(g_service.unresolved_releases, 0,
         sizeof(g_service.unresolved_releases));
  memset(g_service.unresolved_release_errnos, 0,
         sizeof(g_service.unresolved_release_errnos));
  g_service.unresolved_release_overflow = false;
  g_service.unresolved_release_waiting = false;
  if (with_owner) {
    set_mount_owner(&g_service.prepared, TID_PRIMARY);
    g_service.prepared.pid = 122;
    g_service.prepared.app_id = 33;
  }

  memset(&g_fakelib_mount, 0, sizeof(g_fakelib_mount));
  g_fakelib_mount.pid = 122;
  g_fakelib_mount.mounts_ready = true;
  strlcpy(g_fakelib_mount.title_id, TID_PRIMARY, sizeof(g_fakelib_mount.title_id));
  const char *paths[] = {"/data", "/mnt/usb0", "/preinst/common/font"};
  for (int i = 0; i < 3; ++i) {
    fakelib_layer_t *layer = &g_fakelib_mount.layers[i];
    layer->label = "directory";
    layer->owned_mount = true;
    strlcpy(layer->source_path, paths[i], sizeof(layer->source_path));
    snprintf(layer->mount_path, sizeof(layer->mount_path),
             "/mnt/sandbox/PPSA12345_000%s", paths[i]);
  }
  g_fakelib_mount.layer_count = 3;

  memset(g_pkg_backport_sessions, 0, sizeof(g_pkg_backport_sessions));
  g_pkg_backport_sessions[0] = (pkg_backport_session_t){
      .installed = true,
      .ready = true,
      .pid = 122,
  };
  strlcpy(g_pkg_backport_sessions[0].title_id, TID_PRIMARY,
          sizeof(g_pkg_backport_sessions[0].title_id));
}

static bool has_exec_pid(pid_t pid) {
  for (size_t i = 0; i < exec_log_count; ++i) {
    if (exec_log[i] == pid)
      return true;
  }
  return false;
}

static unsigned count_exec_pid(pid_t pid) {
  unsigned n = 0;
  for (size_t i = 0; i < exec_log_count; ++i) {
    if (exec_log[i] == pid)
      ++n;
  }
  return n;
}

// Live internal & M.2 game preserved across sleep + zero idle polling
static void test_live_internal_and_m2_games(void) {
  for (int is_m2 = 0; is_m2 < 2; ++is_m2) {
    seed_state(true, true);
    mount_link_is_m2 = (is_m2 == 1);
    push_event((scheduled_event_t){
        .at_us = 10000000ull,
        .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
        .flip_sleep_off = true,
    });
    int watch_fd = 55;
    simulate_watcher_loop(&watch_fd);
    assert(sigkill_calls == 0);
    assert(usb_cleanup_calls == 1 && usb_cleanup_while_awake == 0);
    assert(infinite_kevent_waits == 1); // Zero idle polling during sleep.
    assert(fake_calls == 1);            // Only /mnt/usb0 detached.
    assert(g_fakelib_mount.layer_count == 2);
    assert(strcmp(g_fakelib_mount.layers[0].source_path, "/data") == 0);
    assert(strcmp(g_fakelib_mount.layers[1].source_path,
                  "/preinst/common/font") == 0);
    assert(mount_present_primary && shell_calls == 0 && pkg_calls == 0);
    assert(atomic_load(&g_active_game_pid) == 122);
    assert(exec_while_sleeping == 0);
    assert(count_exec_pid(122) == 1);
    assert(fakelib_usb_resume_calls == 1);
    assert(db_calls == 0);
  }
}

// USB-backed game killed once; failed kill never repeated; late exit recovers USB cleanup
static void test_usb_game_policy_and_no_repeated_kill(void) {
  // Direct USB game killed once and cleaned up.
  seed_state(true, true);
  mount_link_is_usb = true;
  push_event((scheduled_event_t){
      .at_us = 1100000ull,
      .kev = {.ident = 122, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
  });
  push_event((scheduled_event_t){
      .at_us = 5000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  int watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(sigkill_calls == 1);
  assert(atomic_load(&g_active_game_pid) == 0);
  assert(!mount_present_primary && shell_calls == 1);
  assert(fake_calls == 3 && !fakelib_session_active());
  assert(pkg_calls == 1 && !g_pkg_backport_sessions[0].installed);
  assert(usb_cleanup_calls == 1 && usb_cleanup_while_awake == 0);
  assert(db_calls == 0); // Sleep exits skip SQLite during sleep and wakeup.
  assert(exec_log_count == 0);

  // USB image-backed game fails kill timeout -> no repeated SIGKILL, USB skipped;
  // then late NOTE_EXIT during sleep cleans up and runs skipped USB cleanup safely.
  seed_state(true, true);
  image_link_is_usb = true;
  push_event((scheduled_event_t){
      .at_us = 8000000ull, // After 5s kill timeout (at 6s), still sleeping.
      .kev = {.ident = 122, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
  });
  push_event((scheduled_event_t){
      .at_us = 12000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(sigkill_calls == 1); // Never sent SIGKILL twice.
  assert(!mount_present_primary && shell_calls == 1);
  assert(usb_cleanup_calls == 1 && usb_cleanup_while_awake == 0);
  assert(atomic_load(&g_active_game_pid) == 0 && db_calls == 0);
}

// Late NOTE_EXIT during sleep handled immediately; SQLite skipped in sleep & wakeup, preserved awake
static void test_late_exit_during_sleep_and_db_skip(void) {
  seed_state(true, true);
  push_event((scheduled_event_t){
      .at_us = 3000000ull,
      .kev = {.ident = 122, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
  });
  // Break at the post-exit idle wait before resume so we inspect mid-sleep state.
  break_on_infinite_wait = true;
  int watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(sleeping);
  assert(now_us == 3000000ull);
  assert(atomic_load(&g_active_game_pid) == 0);
  assert(!g_pending_game_exit.active);
  assert(!fakelib_session_active() && fake_calls == 3);
  assert(!g_pkg_backport_sessions[0].installed && pkg_calls == 1);
  assert(!mount_present_primary && shell_calls == 1);
  assert(db_calls == 0); // Zero SQLite writes in sleep.

  // Resume must not perform extra synchronous SQLite writes or re-exec dead PID 122.
  sleeping = false;
  break_on_infinite_wait = false;
  simulate_watcher_loop(&watch_fd);
  assert(db_calls == 0);
  assert(exec_log_count == 0);

  // Normal awake exit still normalizes snd0Info via SQLite.
  seed_state(true, false);
  handle_game_exit(122);
  finalize_pending_game_exit();
  assert(db_calls == 1 && strcmp(last_db_title, TID_PRIMARY) == 0);
}

// Sandbox linger timing, vnode watch reaction, revoke/missing 250ms fallback
static void test_sandbox_linger_and_watch_fallback(void) {
  // With healthy vnode watch: EAGAIN through +9.999999s, +5s fallback, completes at +10s.
  seed_state(true, true);
  sandbox_present = true;
  handle_game_exit_for_sleep(122, NULL);
  assert(db_calls == 0 && pkg_calls == 1 && g_service.prepared.game_exited);
  assert(sm_shellcore_service_release_exited_titles() == EAGAIN &&
         shell_calls == 0);
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) ==
         now_us + 5000000ull);
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, false) ==
         now_us + 250000ull);
  now_us += 5000000ull;
  assert(sm_shellcore_service_release_exited_titles() == EAGAIN &&
         shell_calls == 0);
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) ==
         11000000ull);
  now_us += 4999999ull;
  assert(sm_shellcore_service_release_exited_titles() == EAGAIN &&
         shell_calls == 0);
  now_us += 1ull;
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) == now_us);
  assert(sm_shellcore_service_release_exited_titles() == 0 && shell_calls == 1 &&
         !mount_present_primary);

  // wait_for_shellcore_exit_cleanup_for_sleep with healthy watch waits full 10s (only 2 waits).
  seed_state(true, true);
  set_mount_owner(&g_service.outgoing, TID_SECONDARY);
  g_service.outgoing.pid = 999;
  g_service.outgoing.game_exited = true;
  g_service.outgoing.exit_time_us = now_us;
  mount_present_secondary = true;
  sandbox_present = true;
  int watch_fd = 55;
  sleep_lifecycle_state_t st = {0};
  assert(wait_for_shellcore_exit_cleanup_for_sleep(44, &watch_fd, false, &st));
  assert(now_us == 11000000ull && kevent_calls == 2 && !mount_present_secondary &&
         shell_calls == 1);

  // Revoked sandbox watch switches to 250ms fallback and catches early removal.
  seed_state(true, true);
  set_mount_owner(&g_service.outgoing, TID_SECONDARY);
  g_service.outgoing.pid = 999;
  g_service.outgoing.game_exited = true;
  g_service.outgoing.exit_time_us = now_us;
  mount_present_secondary = true;
  sandbox_present = true;
  reregister_sandbox_watch_ok = false;
  push_event((scheduled_event_t){
      .at_us = 1500000ull,
      .kev = {.ident = 55, .filter = EVFILT_VNODE, .fflags = NOTE_REVOKE},
  });
  push_event((scheduled_event_t){
      .at_us = 1700000ull,
      .kev = {.ident = 99, .filter = EVFILT_VNODE, .fflags = 0}, // unused fd
      .clear_sandbox = true,
  });
  watch_fd = 55;
  memset(&st, 0, sizeof(st));
  assert(wait_for_shellcore_exit_cleanup_for_sleep(44, &watch_fd, false, &st));
  assert(watch_fd == -1 && sandbox_reregister_calls == 1);
  assert(now_us == 1700000ull && !mount_present_secondary && shell_calls == 1);

  // Missing sandbox watch (-1) uses 250ms bounded steps up to 10s without infinite polling.
  seed_state(true, true);
  set_mount_owner(&g_service.outgoing, TID_SECONDARY);
  g_service.outgoing.pid = 999;
  g_service.outgoing.game_exited = true;
  g_service.outgoing.exit_time_us = now_us;
  mount_present_secondary = true;
  sandbox_present = true;
  watch_fd = -1;
  memset(&st, 0, sizeof(st));
  assert(wait_for_shellcore_exit_cleanup_for_sleep(44, &watch_fd, false, &st));
  assert(now_us == 11000000ull && kevent_calls == 40 && !mount_present_secondary);
}

// ShellCore transient & persistent EBUSY, no false success, ownership-checked resume retry
static void test_shellcore_busy_retries_and_no_false_success(void) {
  // Transient EBUSY (2 failures, succeeds on 3rd at +500ms, no blocking sleeps).
  seed_state(true, true);
  shell_fail_count = 2;
  handle_game_exit_for_sleep(122, NULL);
  assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
  assert(shell_calls == 1 && sleep_delays == 0 && mount_present_primary);
  assert(sm_shellcore_service_has_prepared_mount());
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) ==
         now_us + 250000ull);
  now_us += 100000ull; // Early re-check must not hammer unmount.
  assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
  assert(shell_calls == 1);
  now_us += 150000ull;
  assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
  assert(shell_calls == 2 && mount_present_primary);
  now_us += 250000ull;
  assert(sm_shellcore_service_release_exited_titles() == 0);
  assert(shell_calls == 3 && !mount_present_primary &&
         !sm_shellcore_service_has_prepared_mount());
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) == 0);

  // Persistent EBUSY during sleep -> 4 EAGAIN then EBUSY on 5th, owner cleared,
  // 6th call in sleep still returns EBUSY (no false success!), then resume retries & succeeds.
  seed_state(true, true);
  shell_fail_count = 100;
  handle_game_exit_for_sleep(122, NULL);
  for (int i = 0; i < 4; ++i) {
    assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
    assert(sm_shellcore_service_has_prepared_mount());
    assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) ==
           now_us + 250000ull);
    now_us += 250000ull;
  }
  assert(sm_shellcore_service_release_exited_titles() == EBUSY);
  assert(shell_calls == 5 && sleep_delays == 0 && mount_present_primary);
  assert(!sm_shellcore_service_has_prepared_mount());
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) == 0);
  // Subsequent call while still sleeping must not falsely report 0 or spin unmount.
  assert(sm_shellcore_service_release_exited_titles() == EBUSY);
  assert(shell_calls == 5 && mount_present_primary);
  // On resume (now free, unowned): retries safely and releases.
  sleeping = false;
  shell_fail_count = 0;
  assert(sm_shellcore_service_release_exited_titles() == 0);
  assert(shell_calls == 6 && !mount_present_primary);
  assert(sm_shellcore_service_release_exited_titles() == 0 && shell_calls == 6);

  // Resume ownership protection: if title was re-claimed or protected before
  // resume retry, unresolved cleanup must not unmount the new live game.
  seed_state(true, true);
  shell_fail_count = 100;
  handle_game_exit_for_sleep(122, NULL);
  for (int i = 0; i < 4; ++i) {
    assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
    now_us += 250000ull;
  }
  assert(sm_shellcore_service_release_exited_titles() == EBUSY);
  assert(shell_calls == 5);
  sleeping = false;
  shell_fail_count = 0;
  shell_protected_primary = true;
  assert(sm_shellcore_service_release_exited_titles() == 0);
  assert(shell_calls == 5 && mount_present_primary); // Protected.

  // Re-claiming and binding the same title after sleep exhaustion clears
  // its unresolved entry without unmounting the newly launched owner.
  seed_state(true, true);
  shell_fail_count = 100;
  handle_game_exit_for_sleep(122, NULL);
  for (int i = 0; i < 4; ++i) {
    assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
    now_us += 250000ull;
  }
  assert(sm_shellcore_service_release_exited_titles() == EBUSY);
  sleeping = false;
  shell_fail_count = 0;
  bool claimed = false;
  assert(claim_prepared_title(TID_PRIMARY, true, &claimed) == 0 && claimed);
  assert(sm_shellcore_service_bind_prepared_app(TID_PRIMARY, 44, 777));
  assert(sm_shellcore_service_release_exited_titles() == 0);
  assert(shell_calls == 5 && mount_present_primary);

  // Resume still busy -> hands off to scanner via sm_scanner_wake() and does not spin.
  seed_state(true, true);
  shell_fail_count = 100;
  handle_game_exit_for_sleep(122, NULL);
  for (int i = 0; i < 4; ++i) {
    assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
    now_us += 250000ull;
  }
  assert(sm_shellcore_service_release_exited_titles() == EBUSY);
  unsigned wakes_before = scanner_wakes;
  sleeping = false;
  assert(sm_shellcore_service_release_exited_titles() == EBUSY);
  assert(shell_calls == 6 && scanner_wakes > wakes_before);
  assert(sm_shellcore_service_release_exited_titles() == 0 && shell_calls == 6);

  // Stuck launch_pending at age 11s -> strictly positive backoff (> now),
  // finite deadline (-> EBUSY and next==0), and recovery once flag clears.
  seed_state(true, false);
  handle_game_exit_for_sleep(122, NULL);
  g_service.launch_pending = true;
  now_us += 11000000ull; // age 11s > 10s linger
  uint64_t due = sm_shellcore_service_next_exit_cleanup_us(now_us, true);
  assert(due > now_us);
  assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
  due = sm_shellcore_service_next_exit_cleanup_us(now_us, true);
  assert(due == now_us + 250000ull && shell_calls == 0);
  unsigned stuck_polls = 0;
  int st_rc = EAGAIN;
  while (st_rc == EAGAIN) {
    uint64_t next = sm_shellcore_service_next_exit_cleanup_us(now_us, true);
    assert(next > now_us);
    now_us = next;
    st_rc = sm_shellcore_service_release_exited_titles();
    ++stuck_polls;
    assert(stuck_polls <= 45);
  }
  assert(st_rc == EBUSY && shell_calls == 0);
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) == 0);
  // Once the stuck flag clears, owner recovers and unmounts cleanly.
  finish_prepared_title(TID_PRIMARY, true);
  assert(sm_shellcore_service_release_exited_titles() == 0 && shell_calls == 1 &&
         !mount_present_primary);

  // After 1st EBUSY, another owner's releasing_title_id is set at +250ms ->
  // strictly positive backoff (never due<=now hot loop), finite deadline, then recovers.
  seed_state(true, true);
  shell_fail_count = 1;
  handle_game_exit_for_sleep(122, NULL);
  assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
  assert(shell_calls == 1);
  now_us += 250000ull;
  strlcpy(g_service.releasing_title_id, TID_SECONDARY,
          sizeof(g_service.releasing_title_id));
  for (int i = 0; i < 3; ++i) {
    assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
    uint64_t next = sm_shellcore_service_next_exit_cleanup_us(now_us, true);
    assert(next > now_us && shell_calls == 1);
    now_us = next;
  }
  // Keep releasing_title_id stuck to deadline -> finite termination with EBUSY & due==0.
  int rel_rc = EAGAIN;
  unsigned blocked_polls = 0;
  while (rel_rc == EAGAIN) {
    uint64_t next = sm_shellcore_service_next_exit_cleanup_us(now_us, true);
    assert(next > now_us);
    now_us = next;
    rel_rc = sm_shellcore_service_release_exited_titles();
    ++blocked_polls;
    assert(blocked_polls <= 45);
  }
  assert(rel_rc == EBUSY && shell_calls == 1);
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) == 0);
  // Clearing releasing_title_id via end_runtime_release allows recovery.
  end_runtime_release(TID_SECONDARY);
  assert(sm_shellcore_service_release_exited_titles() == 0 && shell_calls == 2 &&
         !mount_present_primary);

  // Deferred sleep release runs automatically on resume with no other events,
  // re-checks sleep phase after runtime_mount_state_lock, and never evicts slot 0.
  seed_state(true, true);
  shell_fail_count = 5; // Exhausts all 5 sleep attempts, then succeeds on resume.
  push_event((scheduled_event_t){
      .at_us = 1500000ull,
      .kev = {.ident = 122, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
  });
  push_event((scheduled_event_t){
      .at_us = 5000000ull, // Only wake pipe on resume, no other events.
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  int watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(!sleeping && shell_calls == 6 && !mount_present_primary);

  // Re-entering sleep after runtime_mount_state_lock aborts resume release
  // and keeps the deferred entry intact for the next resume.
  seed_state(true, true);
  shell_fail_count = 5;
  handle_game_exit_for_sleep(122, NULL);
  for (int i = 0; i < 4; ++i) {
    assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
    now_us += 250000ull;
  }
  assert(sm_shellcore_service_release_exited_titles() == EBUSY && shell_calls == 5);
  sleeping = false;
  flip_sleep_on_on_lock = true; // Sleep re-enters under mount lock.
  assert(sm_shellcore_service_release_exited_titles() == EBUSY);
  assert(sleeping && shell_calls == 5 && mount_present_primary);
  // Entry must still be preserved and release cleanly on next real resume.
  sleeping = false;
  assert(sm_shellcore_service_release_exited_titles() == 0);
  assert(shell_calls == 6 && !mount_present_primary);

  // Overflow past 2 unresolved slots sets overflow flag instead of evicting slot 0,
  // while keeping slot 0's error visible (never masked as 0 or EAGAIN) and still
  // completing the new title's bounded retry sequence.
  seed_state(true, true);
  strlcpy(g_service.unresolved_releases[0], "PPSA11111", MAX_TITLE_ID);
  g_service.unresolved_release_errnos[0] = EIO;
  strlcpy(g_service.unresolved_releases[1], "PPSA22222", MAX_TITLE_ID);
  g_service.unresolved_release_errnos[1] = EBUSY;
  shell_fail_count = 5;
  handle_game_exit_for_sleep(122, NULL);
  for (int i = 0; i < 4; ++i) {
    assert(sm_shellcore_service_release_exited_titles() == EIO);
    assert(sm_shellcore_service_has_prepared_mount());
    assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) ==
           now_us + 250000ull);
    now_us += 250000ull;
  }
  assert(sm_shellcore_service_release_exited_titles() == EBUSY);
  assert(shell_calls == 5 && !sm_shellcore_service_has_prepared_mount());
  assert(strcmp(g_service.unresolved_releases[0], "PPSA11111") == 0);
  assert(g_service.unresolved_release_errnos[0] == EIO);
  assert(strcmp(g_service.unresolved_releases[1], "PPSA22222") == 0);
  assert(g_service.unresolved_release_overflow);
  unsigned wakes_ovf = scanner_wakes;
  sleeping = false;
  shell_fail_count = 0;
  assert(sm_shellcore_service_release_exited_titles() == EBUSY);
  assert(scanner_wakes > wakes_ovf && !g_service.unresolved_release_overflow);

  // Real shellcore_service_stopping() + real non-recursive g_service.mutex
  // under launch_pending and releasing_title_id conflicts (must never self-deadlock),
  // and g_service.stop_requested==true immediately exhausts blocked retries.
  seed_state(true, false);
  handle_game_exit_for_sleep(122, NULL);
  g_service.launch_pending = true;
  g_service.stop_requested = true;
  now_us += 11000000ull;
  assert(sm_shellcore_service_release_exited_titles() == EBUSY);
  assert(g_service.prepared.release_retry_exhausted && shell_calls == 0);
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) == 0);

  // Exited owner exhausted under launch_pending + pending_launch_title_id(same TID):
  // - unrelated/partial clears must not re-activate or wake lifecycle while another block remains;
  // - real handle_launch_failed_request(TID) in WORKING clears both flags, wakes lifecycle
  //   (outside g_service.mutex), and lets release_exited_titles() release the owner cleanly.
  seed_state(true, false);
  handle_game_exit_for_sleep(122, NULL);
  g_service.launch_pending = true;
  strlcpy(g_service.pending_launch_title_id, TID_PRIMARY,
          sizeof(g_service.pending_launch_title_id));
  int lf_rc = EAGAIN;
  unsigned lf_polls = 0;
  while (lf_rc == EAGAIN) {
    uint64_t next = sm_shellcore_service_next_exit_cleanup_us(now_us, true);
    assert(next > now_us);
    now_us = next;
    lf_rc = sm_shellcore_service_release_exited_titles();
    ++lf_polls;
    assert(lf_polls <= 50);
  }
  assert(lf_rc == EBUSY && g_service.prepared.release_retry_exhausted);
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) == 0 &&
         shell_calls == 0);

  // Unrelated / partial clears must not reactivate while launch_pending/pending_launch remain.
  unsigned wakes_before_noop = wake_count;
  assert(handle_launch_failed_request(TID_SECONDARY) == 0);
  assert(g_service.prepared.release_retry_exhausted &&
         wake_count == wakes_before_noop);
  g_service.prepare_in_progress = true;
  finish_prepared_title(TID_PRIMARY, false); // Clears prepare_in_progress only; launch_pending stays.
  assert(g_service.prepared.release_retry_exhausted &&
         wake_count == wakes_before_noop);
  strlcpy(g_service.releasing_title_id, TID_SECONDARY,
          sizeof(g_service.releasing_title_id));
  end_runtime_release(TID_SECONDARY); // Clears releasing_title_id, but launch_pending still blocks.
  assert(g_service.prepared.release_retry_exhausted &&
         wake_count == wakes_before_noop);
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) == 0);

  // Real handle_launch_failed_request(TID_PRIMARY) clears both launch flags -> resumes & wakes.
  unsigned wakes_before_unblock = wake_count;
  assert(handle_launch_failed_request(TID_PRIMARY) == 0);
  assert(!g_service.launch_pending &&
         g_service.pending_launch_title_id[0] == '\0');
  assert(!g_service.prepared.release_retry_exhausted);
  assert(wake_count == wakes_before_unblock + 1);
  assert(sm_shellcore_service_next_exit_cleanup_us(now_us, true) == now_us);
  assert(sm_shellcore_service_release_exited_titles() == 0);
  assert(shell_calls == 1 && !mount_present_primary &&
         !sm_shellcore_service_has_prepared_mount());
}

// Unmanaged stock game exit during sleep
static void test_unmanaged_game_exit_in_sleep(void) {
  seed_state(false, true);
  handle_game_exit_for_sleep(122, NULL);
  assert(sm_shellcore_service_release_exited_titles() == 0);
  assert(shell_calls == 0 && fake_calls == 3 && !fakelib_session_active());
  assert(pkg_calls == 1 && db_calls == 0);
}

// Bounded FakeLib & PKG sleep retries, finite deadline, stop check, live-session guard
static void test_fakelib_and_pkg_bounded_sleep_retries(void) {
  // Transient EBUSY during sleep schedules +250ms retry and succeeds during sleep.
  seed_state(true, true);
  fake_fail_count = 100;
  pkg_fail_count = 100;
  handle_game_exit_for_sleep(122, NULL);
  assert(fake_calls == 6 && pkg_calls == 1);
  assert(sm_fakelib_game_has_pending_cleanup() &&
         sm_pkg_backport_has_pending_cleanup());
  assert(sm_fakelib_game_next_cleanup_us() == now_us + 250000ull);
  assert(sm_pkg_backport_next_cleanup_us() == now_us + 250000ull);
  fake_fail_count = 0;
  pkg_fail_count = 0;
  now_us += 250000ull;
  sm_fakelib_game_poll_cleanup();
  sm_pkg_backport_poll_cleanup();
  assert(!fakelib_session_active() && !sm_fakelib_game_has_pending_cleanup());
  assert(!g_pkg_backport_sessions[0].installed &&
         !sm_pkg_backport_has_pending_cleanup());
  assert(sm_fakelib_game_next_cleanup_us() == 0 &&
         sm_pkg_backport_next_cleanup_us() == 0);

  // Persistent EBUSY during sleep stops at +10s deadline (no infinite polling).
  seed_state(true, true);
  fake_fail_count = 10000;
  pkg_fail_count = 10000;
  handle_game_exit_for_sleep(122, NULL);
  unsigned polls = 0;
  while (sm_fakelib_game_next_cleanup_us() != 0 ||
         sm_pkg_backport_next_cleanup_us() != 0) {
    uint64_t next = min_nonzero_u64(sm_fakelib_game_next_cleanup_us(),
                                    sm_pkg_backport_next_cleanup_us());
    assert(next > now_us);
    now_us = next;
    sm_fakelib_game_poll_cleanup();
    sm_pkg_backport_poll_cleanup();
    ++polls;
    assert(polls <= 45);
  }
  assert(now_us == 11000000ull);
  assert(sm_fakelib_game_has_pending_cleanup() &&
         sm_pkg_backport_has_pending_cleanup());
  assert(sm_fakelib_game_next_cleanup_us() == 0 &&
         sm_pkg_backport_next_cleanup_us() == 0);

  // Stop requested cancels scheduled cleanup retries immediately.
  seed_state(true, true);
  fake_fail_count = 100;
  pkg_fail_count = 100;
  handle_game_exit_for_sleep(122, NULL);
  assert(sm_fakelib_game_next_cleanup_us() != 0 &&
         sm_pkg_backport_next_cleanup_us() != 0);
  stop_requested_flag = true;
  sm_fakelib_game_poll_cleanup();
  sm_pkg_backport_poll_cleanup();
  assert(sm_fakelib_game_next_cleanup_us() == 0 &&
         sm_pkg_backport_next_cleanup_us() == 0);

  // Live internal game with busy USB alias -> never runs full cleanup_fakelib_mount,
  // retries only USB alias detach, preserves /data and font, then unmounts USB sources.
  seed_state(true, true);
  fake_fail_count = 2; // Fails /mnt/usb0 twice, succeeds on 3rd attempt (+500ms).
  push_event((scheduled_event_t){
      .at_us = 3000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  int watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(fake_calls == 3); // 2 busy attempts + 1 success only on /mnt/usb0.
  assert(g_fakelib_mount.mounts_ready && g_fakelib_mount.layer_count == 2);
  assert(strcmp(g_fakelib_mount.layers[0].source_path, "/data") == 0);
  assert(strcmp(g_fakelib_mount.layers[1].source_path,
                "/preinst/common/font") == 0);
  assert(usb_cleanup_calls == 1 && usb_cleanup_while_awake == 0);
  assert(infinite_kevent_waits == 1); // Settled to idle once USB cleanup finished.
}

// Real unmount_usb_sources_for_suspend result, stage gating, retry, and lock guard
static void test_usb_cleanup_result_retry_and_lock_guard(void) {
  // Real unmount_usb_sources_for_suspend skips image teardown when link cleanup
  // fails, aborts on WORKING/stop between stages, and returns true only on full success.
  seed_state(true, true);
  usb_links_fail = true;
  assert(!prod_unmount_usb_sources_for_suspend());
  assert(usb_image_stage_calls == 0 && usb_dir_cleanup_calls == 0);

  seed_state(true, true);
  usb_images_fail = true;
  assert(!prod_unmount_usb_sources_for_suspend());
  assert(usb_image_stage_calls == 1 && usb_dir_cleanup_calls == 1);

  seed_state(true, true);
  flip_sleep_off_after_links = true;
  assert(!prod_unmount_usb_sources_for_suspend());
  assert(!sleeping && usb_image_stage_calls == 0 && usb_dir_cleanup_calls == 0);

  seed_state(true, true);
  flip_sleep_off_after_images = true;
  assert(!prod_unmount_usb_sources_for_suspend());
  assert(!sleeping && usb_image_stage_calls == 1 && usb_dir_cleanup_calls == 0);

  seed_state(true, false); // Already awake at entry.
  assert(!prod_unmount_usb_sources_for_suspend());
  assert(usb_image_stage_calls == 0 && usb_dir_cleanup_calls == 0);

  seed_state(true, true);
  assert(prod_unmount_usb_sources_for_suspend());
  assert(usb_image_stage_calls == 1 && usb_dir_cleanup_calls == 1);

  // Transient busy USB image mount triggers bounded retry and recovers in sleep.
  seed_state(true, true);
  usb_images_fail_count = 2;
  push_event((scheduled_event_t){
      .at_us = 3000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  int watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(usb_cleanup_calls == 3 && usb_cleanup_while_awake == 0);
  assert(infinite_kevent_waits == 1);

  // Persistent busy USB image mount stops retrying at 10s deadline (no infinite polling).
  seed_state(true, true);
  usb_images_fail = true;
  break_on_infinite_wait = true;
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(now_us == 11000000ull && infinite_kevent_waits == 1);
  assert(usb_cleanup_calls == 41); // t=1s + 40 steps of 250ms through t=11s.

  // Sleep ends / stop requested / scanner resumes after runtime_mount_state_lock ->
  // locked re-check prevents calling unmount_usb_sources_for_suspend.
  seed_state(true, true);
  flip_sleep_off_on_lock = true;
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(usb_cleanup_calls == 0 && usb_cleanup_while_awake == 0);

  seed_state(true, true);
  flip_stop_on_lock = true;
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(stop_requested_flag && usb_cleanup_calls == 0 &&
         usb_cleanup_while_awake == 0);

  seed_state(true, true);
  flip_scanner_off_on_lock = true;
  break_on_infinite_wait = true;
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(!scanner_usb_suspended && usb_cleanup_calls == 0);
}

// NOTE_EXEC preservation, combined EV_CLEAR flags, deduplication, mid-drain re-sleep
static void test_note_exec_preservation_and_combined_flags(void) {
  // NOTE_EXEC during wait_for_shellcore_exit_cleanup_for_sleep reaches resume dispatcher.
  seed_state(true, true);
  set_mount_owner(&g_service.outgoing, TID_SECONDARY);
  g_service.outgoing.pid = 999;
  g_service.outgoing.game_exited = true;
  g_service.outgoing.exit_time_us = now_us;
  mount_present_secondary = true;
  sandbox_present = true;
  push_event((scheduled_event_t){
      .at_us = 1100000ull,
      .kev = {.ident = 456, .filter = EVFILT_PROC, .fflags = NOTE_EXEC},
      .clear_sandbox = true,
  });
  push_event((scheduled_event_t){
      .at_us = 1200000ull, // duplicate NOTE_EXEC in sleep
      .kev = {.ident = 456, .filter = EVFILT_PROC, .fflags = NOTE_EXEC},
  });
  push_event((scheduled_event_t){
      .at_us = 2000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  int watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(exec_while_sleeping == 0);
  assert(count_exec_pid(456) == 1); // Preserved and deduplicated.

  // NOTE_EXEC during terminate_game_for_sleep reaches resume dispatcher.
  seed_state(true, true);
  mount_link_is_usb = true;
  push_event((scheduled_event_t){
      .at_us = 1050000ull,
      .kev = {.ident = 457, .filter = EVFILT_PROC, .fflags = NOTE_EXEC},
  });
  push_event((scheduled_event_t){
      .at_us = 1100000ull,
      .kev = {.ident = 122, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
  });
  push_event((scheduled_event_t){
      .at_us = 2000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(exec_while_sleeping == 0 && count_exec_pid(457) == 1);
  assert(!mount_present_primary);

  // Combined EV_CLEAR NOTE_EXEC | NOTE_EXIT for active PID 122 and transient PID 458,
  // plus NOTE_TRACKERR | NOTE_EXIT must not drop NOTE_EXIT.
  seed_state(true, true);
  push_event((scheduled_event_t){
      .at_us = 1100000ull,
      .kev = {.ident = 458,
              .filter = EVFILT_PROC,
              .fflags = NOTE_EXEC | NOTE_EXIT},
  });
  push_event((scheduled_event_t){
      .at_us = 1200000ull,
      .kev = {.ident = 122,
              .filter = EVFILT_PROC,
              .fflags = NOTE_TRACKERR | NOTE_EXEC | NOTE_EXIT},
  });
  push_event((scheduled_event_t){
      .at_us = 2000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(atomic_load(&g_active_game_pid) == 0);
  assert(!mount_present_primary && shell_calls == 1);
  assert(!has_exec_pid(458) && !has_exec_pid(122));
  assert(exec_while_sleeping == 0);

  // NOTE_EXEC(459) followed later by NOTE_EXIT(459) in sleep removes 459 from replay.
  seed_state(true, true);
  push_event((scheduled_event_t){
      .at_us = 1100000ull,
      .kev = {.ident = 459, .filter = EVFILT_PROC, .fflags = NOTE_EXEC},
  });
  push_event((scheduled_event_t){
      .at_us = 1200000ull,
      .kev = {.ident = 459, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
  });
  push_event((scheduled_event_t){
      .at_us = 2000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(!has_exec_pid(459));

  // A second suspend during replay preserves the rest of a drained batch.
  seed_state(true, false);
  flip_sleep_on_mid_drain = true;
  push_event((scheduled_event_t){
      .at_us = now_us,
      .kev = {.ident = 501, .filter = EVFILT_PROC, .fflags = NOTE_EXEC},
  });
  push_event((scheduled_event_t){
      .at_us = now_us,
      .kev = {.ident = 502, .filter = EVFILT_PROC, .fflags = NOTE_EXEC},
  });
  push_event((scheduled_event_t){
      .at_us = now_us,
      .kev = {.ident = 122, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
  });
  watch_fd = 55;
  sleep_lifecycle_state_t st = {0};
  assert(drain_game_lifecycle_events_nowait(44, &watch_fd, &st));
  assert(!exec_log_count && g_deferred_sleep_exec_count == 2);
  assert(g_pending_game_exit.active && g_pending_game_exit.pid == 122);
  replay_deferred_sleep_execs(44);
  assert(sleeping && exec_while_sleeping == 0);
  assert(count_exec_pid(501) == 1 && !has_exec_pid(502));
  assert(g_deferred_sleep_exec_count == 1 && g_deferred_sleep_execs[0] == 502);
  assert(process_sleep_cleanup_work(&st));
  assert(atomic_load(&g_active_game_pid) == 0 && !g_pending_game_exit.active);
}

// NOTE_EXIT inside wait_for_shellcore_exit_cleanup_for_sleep finalizes immediately
static void test_exit_during_inner_shellcore_wait(void) {
  seed_state(true, true);
  set_mount_owner(&g_service.outgoing, TID_SECONDARY);
  g_service.outgoing.pid = 999;
  g_service.outgoing.game_exited = true;
  g_service.outgoing.exit_time_us = now_us;
  mount_present_secondary = true;
  sandbox_present = true;
  push_event((scheduled_event_t){
      .at_us = 1100000ull,
      .kev = {.ident = 122, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
      .clear_sandbox = true,
  });
  int watch_fd = 55;
  sleep_lifecycle_state_t st = {0};
  assert(wait_for_shellcore_exit_cleanup_for_sleep(44, &watch_fd, false, &st));
  assert(!g_pending_game_exit.active);
  assert(atomic_load(&g_active_game_pid) == 0);
  assert(pkg_calls == 1 && !g_pkg_backport_sessions[0].installed);
  assert(!mount_present_primary && !mount_present_secondary && shell_calls == 2);
  assert(db_calls == 0);
}

// Resume / stop consumed inside both inner waits -> no stale wait, no awake USB unmount
static void test_resume_and_stop_inside_inner_waits(void) {
  // Resume inside wait_for_shellcore_exit_cleanup_for_sleep.
  seed_state(true, true);
  set_mount_owner(&g_service.outgoing, TID_SECONDARY);
  g_service.outgoing.pid = 999;
  g_service.outgoing.game_exited = true;
  g_service.outgoing.exit_time_us = now_us;
  mount_present_secondary = true;
  sandbox_present = true;
  push_event((scheduled_event_t){
      .at_us = 1100000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
      .clear_sandbox = true,
  });
  int watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(!sleeping && drain_pipe_calls == 1);
  assert(infinite_kevent_waits == 0); // ZERO stale sleep waits.
  assert(usb_cleanup_calls == 0 && usb_cleanup_while_awake == 0);
  assert(count_exec_pid(122) == 1); // Live game refreshed on resume.

  // Resume inside terminate_game_for_sleep.
  seed_state(true, true);
  mount_link_is_usb = true;
  push_event((scheduled_event_t){
      .at_us = 1100000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(!sleeping && sigkill_calls == 1 && drain_pipe_calls == 1);
  assert(infinite_kevent_waits == 0 && usb_cleanup_calls == 0);

  // Stop requested inside wait_for_shellcore_exit_cleanup_for_sleep.
  seed_state(true, true);
  set_mount_owner(&g_service.outgoing, TID_SECONDARY);
  g_service.outgoing.pid = 999;
  g_service.outgoing.game_exited = true;
  g_service.outgoing.exit_time_us = now_us;
  sandbox_present = true;
  push_event((scheduled_event_t){
      .at_us = 1100000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_stop_on = true,
  });
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(stop_requested_flag && infinite_kevent_waits == 0 &&
         usb_cleanup_calls == 0);

  // Stop requested inside terminate_game_for_sleep.
  seed_state(true, true);
  mount_link_is_usb = true;
  push_event((scheduled_event_t){
      .at_us = 1100000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_stop_on = true,
  });
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(stop_requested_flag && sigkill_calls == 1 &&
         infinite_kevent_waits == 0 && usb_cleanup_calls == 0);
}

// Pending handoff, duplicates, outgoing/old/unrelated PIDs, PID reuse identity check
static void test_targeted_exits_and_pid_identity_on_resume(void) {
  // Unrelated PID (998) & outgoing PID (999) exit in sleep preserve live PID 122.
  seed_state(true, true);
  set_mount_owner(&g_service.outgoing, TID_SECONDARY);
  g_service.outgoing.pid = 999;
  mount_present_secondary = true;
  handle_game_exit_for_sleep(998, NULL);
  assert(atomic_load(&g_active_game_pid) == 122 && mount_present_primary &&
         mount_present_secondary && fake_calls == 0 && pkg_calls == 0);
  handle_game_exit_for_sleep(999, NULL);
  assert(atomic_load(&g_active_game_pid) == 122 && mount_present_primary);
  assert(g_service.outgoing.game_exited && !g_service.prepared.game_exited);
  assert(sm_shellcore_service_release_exited_titles() == 0);
  assert(!mount_present_secondary && mount_present_primary && shell_calls == 1);
  assert(g_fakelib_mount.mounts_ready && g_fakelib_mount.layer_count == 3);

  // Duplicate NOTE_EXIT (both while pending and after finalized) is idempotent.
  seed_state(true, true);
  handle_game_exit(122); // Moves 122 to pending.
  assert(g_pending_game_exit.active && g_pending_game_exit.pid == 122);
  sandbox_present = true;
  handle_game_exit_for_sleep(122, NULL); // Duplicate while pending -> finalizes.
  uint64_t recorded_exit_time = g_service.prepared.exit_time_us;
  assert(!g_pending_game_exit.active && g_service.prepared.game_exited);
  assert(db_calls == 0);
  now_us += 500000ull;
  handle_game_exit_for_sleep(122, NULL); // Duplicate after finalized -> no-op.
  assert(g_service.prepared.exit_time_us == recorded_exit_time);
  assert(db_calls == 0);

  // 12c (dead_at_transition): Game already ESRCH at sleep entry without NOTE_EXIT ->
  // released while still suspended.
  seed_state(true, true);
  clear_alive_pids(); // PID 122 already dead (ESRCH) at sleep transition
  break_on_infinite_wait = true;
  int watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(sleeping);
  assert(atomic_load(&g_active_game_pid) == 0);
  assert(!mount_present_primary && shell_calls == 1);
  assert(!fakelib_session_active() && fake_calls == 3);
  assert(!g_pkg_backport_sessions[0].installed && pkg_calls == 1);
  assert(usb_cleanup_calls == 1 && usb_cleanup_while_awake == 0);
  assert(exec_log_count == 0 && db_calls == 0);

  // Game alive at sleep entry, dies silently mid-sleep (no NOTE_EXIT) ->
  // restore_suspended_game_on_resume cleans it up on resume.
  seed_state(true, true);
  break_on_infinite_wait = true;
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(sleeping && atomic_load(&g_active_game_pid) == 122 &&
         mount_present_primary);
  clear_alive_pids(); // Died silently mid-sleep before resume.
  sleeping = false;
  restore_suspended_game_on_resume(44, 122, TID_PRIMARY, 33);
  assert(atomic_load(&g_active_game_pid) == 0);
  assert(sm_shellcore_service_release_exited_titles() == 0);
  assert(!mount_present_primary && shell_calls == 1);
  assert(exec_log_count == 0);

  // PID 122 reused by a different game (PPSA99999, app 99) while sleeping.
  seed_state(true, true);
  appinfo_valid = true;
  appinfo_pid = 122;
  appinfo_app_id = 99;
  strlcpy(appinfo_title_id, "PPSA99999", sizeof(appinfo_title_id));
  push_event((scheduled_event_t){
      .at_us = 2000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(!mount_present_primary && shell_calls == 1); // Old PPSA12345 released.
  assert(count_exec_pid(122) == 1); // New PPSA99999 dispatched.
  assert(db_calls == 1 && strcmp(last_db_title, TID_PRIMARY) == 0);

  // 12e (live_lookup_temporarily_missing): PID 122 alive on resume, but AppInfo
  // temporarily unavailable AND sandbox not yet visible -> conservatively preserve
  // the live session (do not mark exit or tear down FakeLib/PKG/ShellCore).
  seed_state(true, true);
  appinfo_valid = false;
  sandbox_present = false;
  push_event((scheduled_event_t){
      .at_us = 2000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(atomic_load(&g_active_game_pid) == 122);
  assert(mount_present_primary && shell_calls == 0);
  assert(g_fakelib_mount.mounts_ready && fake_calls == 1); // Only /mnt/usb0 alias
  assert(g_pkg_backport_sessions[0].installed && pkg_calls == 0);
  assert(count_exec_pid(122) == 1);
  assert(db_calls == 0);
}

// compute_sleep_wait_timeout selects minimum only from active cleanup tasks
static void test_sleep_timeout_minimum_from_active_tasks(void) {
  seed_state(true, true);
  sleep_lifecycle_state_t st = {.active = true, .entry_done = true};
  struct timespec ts;

  // Idle (even if pending launch existed, it must not cause sleep polling!).
  g_pending_game_launches[0] = (pending_game_launch_t){
      .active = true, .pid = 777, .exec_time_us = now_us,
      .deadline_us = now_us + 1000000ull};
  assert(compute_sleep_wait_timeout(&ts, true, &st) == NULL);

  // Only USB alias or source retry armed at +250ms.
  st.usb_alias.next_us = now_us + 250000ull;
  const struct timespec *p = compute_sleep_wait_timeout(&ts, true, &st);
  assert(p != NULL && p->tv_sec == 0 && p->tv_nsec == 250000000L);
  st.usb_alias.done = true;
  assert(compute_sleep_wait_timeout(&ts, true, &st) == NULL);

  st.usb_sources.next_us = now_us + 250000ull;
  p = compute_sleep_wait_timeout(&ts, true, &st);
  assert(p != NULL && p->tv_sec == 0 && p->tv_nsec == 250000000L);

  // Once usb_sources.done, stale usb_sources.next_us is ignored.
  st.usb_sources.done = true;
  assert(compute_sleep_wait_timeout(&ts, true, &st) == NULL);

  // Minimum across ShellCore (+5s) and FakeLib (+250ms) selects +250ms.
  st.usb_sources.done = false;
  st.usb_sources.next_us = 0;
  g_service.prepared.game_exited = true;
  g_service.prepared.exit_time_us = now_us;
  g_fakelib_mount.mounts_ready = false;
  g_fakelib_mount.cleanup_next_us = now_us + 250000ull;
  p = compute_sleep_wait_timeout(&ts, true, &st);
  assert(p != NULL && p->tv_sec == 0 && p->tv_nsec == 250000000L);

  // Live FakeLib session ignores cleanup_next_us and falls back to ShellCore (+5s).
  g_fakelib_mount.mounts_ready = true;
  p = compute_sleep_wait_timeout(&ts, true, &st);
  assert(p != NULL && p->tv_sec == 5 && p->tv_nsec == 0);
}

// PID handoff & reclaim across sleep, delayed scanner suspend, mid-replay re-sleep
static void test_pid_handoff_reclaim_and_scanner_coordination(void) {
  // PID 122 exits in sleep while replacement PID 456 keeps sandbox alive ->
  // on resume, dispatch_game_launch reclaims the exit-pending mounted owner.
  seed_state(true, true);
  sandbox_present = true;
  handle_game_exit_for_sleep(122, NULL);
  assert(g_service.prepared.game_exited && g_service.prepared.pid == 122);
  assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
  // Reclaim must be rejected while still sleeping.
  uint32_t reclaim_app = 33;
  assert(!sm_shellcore_service_reclaim_exited_app(TID_PRIMARY, &reclaim_app, 456));
  // Resume: mismatched app_id must not reclaim; matching (or 0) app_id reclaims cleanly.
  sleeping = false;
  uint32_t wrong_app = 99;
  assert(!sm_shellcore_service_reclaim_exited_app(TID_PRIMARY, &wrong_app, 456));
  assert(dispatch_game_launch(44, 456, now_us, TID_PRIMARY, 0));
  assert(atomic_load(&g_active_game_pid) == 456);
  assert(g_active_game_app_id == 33); // Inherited from previous owner.
  assert(g_service.prepared.pid == 456 && !g_service.prepared.game_exited);
  assert(ensure_runtime_calls == 0); // Reclaimed without tearing down.
  assert(sm_shellcore_service_release_exited_titles() == 0 && shell_calls == 0);
  assert(fakelib_exec_calls == 1 && pkg_exec_calls == 1);

  // Live PID 122 still active on resume -> replacement PID 456 hands off cleanly.
  seed_state(true, false);
  assert(dispatch_game_launch(44, 456, now_us, TID_PRIMARY, 33));
  assert(atomic_load(&g_active_game_pid) == 456);
  assert(g_service.prepared.pid == 456 && !g_service.prepared.game_exited);
  assert(mdbg_handoff_calls == 1);
  // Late NOTE_EXIT for old PID 122 after handoff preserves new owner PID 456.
  sleeping = true;
  handle_game_exit_for_sleep(122, NULL);
  assert(atomic_load(&g_active_game_pid) == 456);
  assert(g_service.prepared.pid == 456 && !g_service.prepared.game_exited);
  assert(sm_shellcore_service_release_exited_titles() == 0 && mount_present_primary);

  // Scanner USB watches not yet suspended on sleep entry -> USB cleanup waits
  // until scanner suspends and wakes watcher; late exit before scanner suspend still handled.
  seed_state(true, true);
  scanner_usb_suspended = false;
  push_event((scheduled_event_t){
      .at_us = 1200000ull,
      .kev = {.ident = 122, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
  });
  push_event((scheduled_event_t){
      .at_us = 1500000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .set_scanner_suspended = true,
  });
  push_event((scheduled_event_t){
      .at_us = 3000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  int watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(!mount_present_primary && shell_calls == 1);
  assert(usb_cleanup_calls == 1 && usb_cleanup_while_awake == 0);
  assert(db_calls == 0);

  // Mid-replay re-sleep stops replaying and preserves remaining deferred EXECs.
  seed_state(true, false);
  queue_deferred_sleep_exec(601);
  queue_deferred_sleep_exec(602);
  flip_sleep_on_mid_drain = true;
  replay_deferred_sleep_execs(44);
  assert(sleeping && count_exec_pid(601) == 1 && !has_exec_pid(602));
  assert(g_deferred_sleep_exec_count == 1 && g_deferred_sleep_execs[0] == 602);
  sleeping = false;
  replay_deferred_sleep_execs(44);
  assert(count_exec_pid(602) == 1 && g_deferred_sleep_exec_count == 0);
}

// Transition races (exec_at_sleep_transition, resume handoff, usb_timer_during_other_exit)
static void test_transition_races_and_usb_dependency_timer(void) {
  // 16a (exec_at_sleep_transition): Sleep activates while blocked in normal awake
  // kevent and NOTE_EXEC(456) returns first -> must not run handle_game_exec while
  // sleeping; queues 456, runs sleep cleanup, and replays 456 after resume.
  seed_state(true, false);
  push_event((scheduled_event_t){
      .at_us = 1100000ull,
      .kev = {.ident = 456, .filter = EVFILT_PROC, .fflags = NOTE_EXEC},
      .flip_sleep_on = true,
  });
  push_event((scheduled_event_t){
      .at_us = 3000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  push_event((scheduled_event_t){
      .at_us = 4000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_stop_on = true,
  });
  int watch_fd = 55;
  simulate_watcher_full_loop(&watch_fd);
  assert(!sleeping && stop_requested_flag && exec_while_sleeping == 0);
  assert(count_exec_pid(456) == 1);
  assert(usb_cleanup_calls == 1 && usb_cleanup_while_awake == 0);
  assert(mount_present_primary && shell_calls == 0);

  // 16b (resume-boundary NOTE_EXIT preserves awake handoff): Sleep flips off right
  // before NOTE_EXIT(122) is delivered in sleep kevent -> handle_sleep_kevent keeps
  // g_pending_game_exit active so replacement PID 456 hands off without ShellCore drop.
  seed_state(true, true);
  push_event((scheduled_event_t){
      .at_us = 2000000ull,
      .kev = {.ident = 122, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
      .flip_sleep_off = true,
  });
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(!sleeping && g_pending_game_exit.active &&
         g_pending_game_exit.pid == 122);
  assert(mount_present_primary && shell_calls == 0);
  assert(dispatch_game_launch(44, 456, now_us, TID_PRIMARY, 33));
  assert(atomic_load(&g_active_game_pid) == 456 && !g_pending_game_exit.active);
  assert(mdbg_handoff_calls == 1 && shell_calls == 0 && mount_present_primary);

  // 16c (usb_timer_during_other_exit): USB retry armed for +250ms, then before it
  // fires another owner exits into ShellCore EAGAIN (sandbox lingers to +2s) ->
  // try_sleep_usb_cleanup clears expired usb_retry_next_us (ZERO 0ms hot-loop!),
  // waits on ShellCore dependency, then immediately completes USB cleanup at +2s.
  seed_state(true, true);
  fake_fail_count = 1; // Initial /mnt/usb0 alias detach fails once -> arms +250ms retry.
  set_mount_owner(&g_service.outgoing, TID_SECONDARY);
  g_service.outgoing.pid = 999;
  mount_present_secondary = true;
  sandbox_present = true;
  push_event((scheduled_event_t){
      .at_us = 1100000ull, // Before 1.25s USB retry fires.
      .kev = {.ident = 999, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
  });
  push_event((scheduled_event_t){
      .at_us = 3000000ull, // Outgoing sandbox removed at +2s.
      .kev = {.ident = 55, .filter = EVFILT_VNODE, .fflags = NOTE_WRITE},
      .clear_sandbox = true,
  });
  push_event((scheduled_event_t){
      .at_us = 6000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  max_kevent_calls = 20; // Strict anti-spin cap.
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(!sleeping && kevent_calls <= 10);
  assert(!mount_present_secondary && mount_present_primary && shell_calls == 1);
  assert(usb_cleanup_calls == 1 && usb_cleanup_while_awake == 0);
  assert(infinite_kevent_waits == 1); // Quiescent after both completed.
  assert(atomic_load(&g_active_game_pid) == 122 && count_exec_pid(122) == 1);

  // 16d (usb_timer_during_other_exit preserves original deadline): Same setup,
  // but USB images stay permanently busy -> USB retry still terminates at the
  // original 11s deadline (not extended past 11s by the intervening dependency).
  seed_state(true, true);
  usb_images_fail = true;
  set_mount_owner(&g_service.outgoing, TID_SECONDARY);
  g_service.outgoing.pid = 999;
  mount_present_secondary = true;
  sandbox_present = true;
  push_event((scheduled_event_t){
      .at_us = 1100000ull,
      .kev = {.ident = 999, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
  });
  push_event((scheduled_event_t){
      .at_us = 3000000ull,
      .kev = {.ident = 55, .filter = EVFILT_VNODE, .fflags = NOTE_WRITE},
      .clear_sandbox = true,
  });
  break_on_infinite_wait = true;
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(sleeping && !mount_present_secondary && mount_present_primary);
  assert(now_us == 11000000ull); // Original 1s + 10s deadline preserved.
  assert(infinite_kevent_waits == 1);
  assert(kevent_calls <= 40); // No 0ms spinning while waiting on ShellCore.

  // 16e (alias_during_foreign_pkg): Live internal PID 122 + foreign app pending/retained
  // PKG backport cleanup -> live game's /mnt/usb0 alias must still be detached (leaving
  // /data and font intact), underlying USB sources stay protected (not unmounted), and
  // sleep settles quiescently without endless polling.
  seed_state(true, true);
  g_pkg_backport_sessions[1] = (pkg_backport_session_t){
      .installed = true,
      .ready = false,
      .pid = 999,
      .cleanup_next_us = now_us + 250000ull,
      .cleanup_deadline_us = now_us + GAME_SANDBOX_CLEANUP_TIMEOUT_US,
  };
  strlcpy(g_pkg_backport_sessions[1].title_id, TID_SECONDARY,
          sizeof(g_pkg_backport_sessions[1].title_id));
  pkg_fail_count = 10000; // Foreign PKG cleanup stays permanently busy -> retained at 10s.
  push_event((scheduled_event_t){
      .at_us = 15000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(!sleeping && atomic_load(&g_active_game_pid) == 122);
  assert(fake_calls == 1); // Live /mnt/usb0 detached despite foreign PKG cleanup.
  assert(g_fakelib_mount.mounts_ready && g_fakelib_mount.layer_count == 2);
  assert(strcmp(g_fakelib_mount.layers[0].source_path, "/data") == 0);
  assert(strcmp(g_fakelib_mount.layers[1].source_path,
                "/preinst/common/font") == 0);
  assert(usb_cleanup_calls == 0); // Underlying USB sources stayed protected.
  assert(infinite_kevent_waits == 1); // Quiescent after 10s PKG cap.
  assert(fakelib_usb_resume_calls == 1 && mount_present_primary && shell_calls == 0);

  // 16f (alias_during_foreign_error): Live internal PID 122 + foreign outgoing ShellCore
  // permanent release error -> live game's /mnt/usb0 alias must still be detached,
  // underlying USB sources stay protected, zero polling in sleep, live session intact.
  seed_state(true, true);
  set_mount_owner(&g_service.outgoing, TID_SECONDARY);
  g_service.outgoing.pid = 999;
  g_service.outgoing.game_exited = true;
  g_service.outgoing.exit_time_us = now_us;
  mount_present_secondary = true;
  shell_fail_count = 100;
  shell_fail_errno = EIO; // Permanent ShellCore error on foreign title.
  push_event((scheduled_event_t){
      .at_us = 5000000ull,
      .kev = {.ident = 8, .filter = EVFILT_READ, .fflags = 0},
      .flip_sleep_off = true,
  });
  watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(!sleeping && atomic_load(&g_active_game_pid) == 122);
  assert(fake_calls == 1); // Live /mnt/usb0 detached despite foreign ShellCore error.
  assert(g_fakelib_mount.mounts_ready && g_fakelib_mount.layer_count == 2);
  assert(usb_cleanup_calls == 0); // Underlying USB sources stayed protected.
  assert(infinite_kevent_waits == 1); // Quiescent with zero idle polling.
  assert(fakelib_usb_resume_calls == 1 && mount_present_primary);
}

// The wake byte for a queued signal can be consumed before WORKING.
static void test_pending_signals_on_resume(void) {
  seed_state(true, true);
  g_lifecycle_signal_head = MAX_LIFECYCLE_SIGNALS - 1;
  g_lifecycle_signals[g_lifecycle_signal_head] = (lifecycle_signal_t){456, false};
  g_lifecycle_signals[0] = (lifecycle_signal_t){456, true};
  g_lifecycle_signal_count = 2;
  push_event((scheduled_event_t){
      .at_us = 1100000,
      .kev = {.ident = 8, .filter = EVFILT_READ},
  });
  push_event((scheduled_event_t){
      .at_us = 2100000,
      .kev = {.ident = 8, .filter = EVFILT_READ},
      .flip_sleep_off = true,
  });
  int watch_fd = 55;
  simulate_watcher_loop(&watch_fd);
  assert(signal_count == 2 && !g_lifecycle_signal_count);
  assert(g_lifecycle_signal_head == 1 && !exec_while_sleeping);
}

// A repeated launch of A can block its exit until the retry window expires.
// Starting B then moves A out of the slot guarded by launch_pending.
static void test_exhausted_exit_during_switch(void) {
  for (int competing_release = 0; competing_release < 2; ++competing_release) {
    seed_state(true, false);
    bool claimed = false;
    assert(claim_prepared_title(TID_PRIMARY, true, &claimed) == 0 && !claimed);
    finish_prepared_title(TID_PRIMARY, false);
    assert(g_service.launch_pending);
    handle_game_exit(122);
    finalize_pending_game_exit();
    assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
    now_us += GAME_SANDBOX_CLEANUP_TIMEOUT_US;
    assert(sm_shellcore_service_release_exited_titles() == EBUSY);
    assert(g_service.prepared.release_retry_exhausted && shell_calls == 0);

    if (competing_release)
      strlcpy(g_service.releasing_title_id, "PPSA88888", MAX_TITLE_ID);
    unsigned wakes = wake_count;
    assert(claim_prepared_title(TID_SECONDARY, true, &claimed) == 0 && claimed);
    assert(mount_owner_matches(&g_service.outgoing, TID_PRIMARY));
    if (competing_release) {
      assert(wake_count == wakes && g_service.outgoing.release_retry_exhausted);
      assert(sm_shellcore_service_release_exited_titles() == EBUSY);
      end_runtime_release("PPSA88888");
    }
    assert(wake_count == wakes + 1);
    assert(!g_service.outgoing.release_retry_exhausted);
    assert(sm_shellcore_service_release_exited_titles() == 0);
    assert(shell_calls == 1 && !mount_present_primary);
    assert(!g_service.outgoing.title_id[0]);
    assert(mount_owner_matches(&g_service.prepared, TID_SECONDARY));
    finish_prepared_title(TID_SECONDARY, false);
    assert(sm_shellcore_service_bind_prepared_app(TID_SECONDARY, 44, 456));
    assert(claim_prepared_title("PPSA77777", true, &claimed) == 0 && claimed);
  }
}

static void test_blocker_clears_at_retry_deadline(void) {
  seed_state(true, false);
  handle_game_exit(122);
  finalize_pending_game_exit();
  bool claimed = false;
  assert(claim_prepared_title(TID_SECONDARY, true, &claimed) == 0 && claimed);
  finish_prepared_title(TID_SECONDARY, false);
  assert(sm_shellcore_service_bind_prepared_app(TID_SECONDARY, 44, 456));

  strlcpy(g_service.releasing_title_id, "PPSA88888", MAX_TITLE_ID);
  assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
  now_us += GAME_SANDBOX_CLEANUP_TIMEOUT_US;
  shellcore_mount_owner_t exited = g_service.outgoing;
  finish_on_unlock = true;
  assert(!release_title_runtime_expected(TID_PRIMARY, false, &exited));
  assert(!finish_on_unlock && !g_service.releasing_title_id[0]);
  assert(!g_service.outgoing.release_retry_exhausted);
  uint64_t due = sm_shellcore_service_next_exit_cleanup_us(now_us, true);
  assert(due >= now_us && due <= now_us + GAME_LIFECYCLE_POLL_INTERVAL_US);
  now_us = due;
  assert(sm_shellcore_service_release_exited_titles() == 0);
  assert(shell_calls == 1 && !g_service.outgoing.title_id[0]);
  assert(claim_prepared_title("PPSA77777", true, &claimed) == 0 && claimed);
}

static void test_reclaim_requires_untouched_stack(void) {
  seed_state(true, true);
  handle_game_exit_for_sleep(122, NULL);
  // A busy base may still expose the game metadata after its overlay is gone.
  shell_fail_count = 1;
  assert(sm_shellcore_service_release_exited_titles() == EAGAIN);
  sleeping = false;
  assert(is_data_mounted(TID_PRIMARY));
  uint32_t app = 33;
  assert(!sm_shellcore_service_reclaim_exited_app(TID_PRIMARY, &app, 456));
  bool claimed = false;
  assert(claim_prepared_title(TID_PRIMARY, true, &claimed) == EBUSY);
  assert(!dispatch_game_launch(44, 456, now_us, TID_PRIMARY, 33));
  assert(!atomic_load(&g_active_game_pid) && g_service.prepared.pid == 122);
  now_us += GAME_LIFECYCLE_POLL_INTERVAL_US;
  assert(sm_shellcore_service_release_exited_titles() == 0);
  assert(claim_prepared_title(TID_PRIMARY, true, &claimed) == 0 && claimed);

  seed_state(true, true);
  handle_game_exit_for_sleep(122, NULL);
  sleeping = false;
  verify_mount_lock = true;
  flip_sleep_on_on_lock = true;
  assert(!sm_shellcore_service_reclaim_exited_app(TID_PRIMARY, &app, 456));
  assert(g_service.prepared.game_exited && g_service.prepared.pid == 122);
  sleeping = false;
  assert(sm_shellcore_service_reclaim_exited_app(TID_PRIMARY, &app, 456));
  assert(g_service.prepared.pid == 456 && !mount_locked);
}

static void test_outgoing_and_reused_pid(void) {
  seed_state(true, true);
  handle_game_exit_for_sleep(122, NULL);
  sleeping = false;
  bool claimed = false;
  assert(claim_prepared_title(TID_SECONDARY, true, &claimed) == 0 && claimed);
  finish_prepared_title(TID_SECONDARY, false);
  assert(sm_shellcore_service_bind_prepared_app(TID_SECONDARY, 44, 122));
  uint32_t app = 33;
  assert(!sm_shellcore_service_reclaim_exited_app(TID_PRIMARY, &app, 456));
  assert(g_service.outgoing.game_exited && g_service.outgoing.pid == 122);
  char title[MAX_TITLE_ID];
  assert(sm_shellcore_service_note_game_exit(122, now_us, title));
  assert(!strcmp(title, TID_SECONDARY));
  assert(g_service.prepared.game_exited && g_service.outgoing.game_exited);
}

static void test_resume_reconciles_old_identity_first(void) {
  for (int reused = 0; reused < 2; ++reused) {
    seed_state(true, true);
    old_gone_on_resume = !reused;
    publish_replayed_pid = reused ? 122 : 456;
    appinfo_pid = publish_replayed_pid;
    appinfo_app_id = 44;
    strlcpy(appinfo_title_id, TID_SECONDARY, sizeof(appinfo_title_id));
    push_event((scheduled_event_t){
        .at_us = 1100000,
        .kev = {.ident = (uintptr_t)publish_replayed_pid,
                .filter = EVFILT_PROC, .fflags = NOTE_EXEC},
    });
    push_event((scheduled_event_t){
        .at_us = 2000000, .flip_sleep_off = true,
        .kev = {.ident = 8, .filter = EVFILT_READ},
    });
    int fd = 55;
    simulate_watcher_loop(&fd);
    assert(count_exec_pid(publish_replayed_pid) == 1);
    assert(atomic_load(&g_active_game_pid) == publish_replayed_pid);
    assert(!strcmp(g_active_game_title_id, TID_SECONDARY));
    assert(!mount_present_primary && shell_calls == 1);
    // A stale resume snapshot can never finalize the replacement.
    restore_suspended_game_on_resume(44, 122, TID_PRIMARY, 33);
    assert(count_exec_pid(publish_replayed_pid) == 1);
    assert(atomic_load(&g_active_game_pid) == publish_replayed_pid);
  }
}

static void test_deferred_release_across_resleep(void) {
  seed_state(false, false);
  strlcpy(g_service.unresolved_releases[0], TID_PRIMARY, MAX_TITLE_ID);
  g_service.unresolved_release_errnos[0] = EBUSY;
  g_service.external_mutation_in_progress = true;
  assert(sm_shellcore_service_release_exited_titles() == EBUSY);
  g_service.external_mutation_in_progress = false;
  sleeping = true;
  assert(sm_shellcore_service_release_exited_titles() == EBUSY && !shell_calls);
  sleeping = false;
  assert(!sm_shellcore_service_release_exited_titles() && shell_calls == 1);

  seed_state(false, false);
  strlcpy(g_service.unresolved_releases[0], TID_PRIMARY, MAX_TITLE_ID);
  strlcpy(g_service.unresolved_releases[1], TID_SECONDARY, MAX_TITLE_ID);
  shell_fail_count = 1;
  resleep_before_second_release = true;
  unsigned before = scanner_wakes;
  assert(sm_shellcore_service_release_exited_titles() == EBUSY);
  assert(sleeping && shell_calls == 1 && scanner_wakes > before);
  assert(!strcmp(g_service.unresolved_releases[1], TID_SECONDARY));
}

// The wake byte wins the first wait. An old process exit and an optional
// replacement exec are already queued for the first nonblocking drain.
static void test_resume_exit_before_replacement(void) {
  for (int mode = 0; mode < 3; ++mode) {
    seed_state(true, true);
    replay_handoff = mode == 0;
    reuse_live_pid = mode != 0;
    if (reuse_live_pid) {
      appinfo_app_id = 44;
      strlcpy(appinfo_title_id, TID_SECONDARY, sizeof(appinfo_title_id));
    }
    if (mode == 2)
      push_event((scheduled_event_t){
          .at_us = 1100000, .kev = {.ident = 122, .filter = EVFILT_PROC,
                                    .fflags = NOTE_EXEC},
      });
    push_event((scheduled_event_t){
        .at_us = 2000000, .flip_sleep_off = true,
        .kev = {.ident = 8, .filter = EVFILT_READ},
    });
    push_event((scheduled_event_t){
        .at_us = 2000000,
        .kev = {.ident = 122, .filter = EVFILT_PROC, .fflags = NOTE_EXIT},
    });
    if (replay_handoff)
      push_event((scheduled_event_t){
          .at_us = 2000000,
          .kev = {.ident = 456, .filter = EVFILT_PROC, .fflags = NOTE_EXEC},
      });
    int fd = 55;
    simulate_watcher_loop(&fd);
    assert(!sleeping && !g_pending_game_exit.active);
    if (replay_handoff) {
      assert(atomic_load(&g_active_game_pid) == 456);
      assert(mdbg_handoff_calls == 1 && mdbg_exit_calls == 0 && pkg_calls == 0);
      assert(mount_present_primary && !shell_calls);
    } else {
      assert(count_exec_pid(122) == 1 && atomic_load(&g_active_game_pid) == 122);
      assert(!strcmp(g_active_game_title_id, TID_SECONDARY));
      assert(g_service.prepared.pid == 122 && !g_service.prepared.game_exited);
      assert(mdbg_exit_calls == 1 && shell_calls == 1);
    }
  }
}

static void test_deferred_release_wakes_after_conflict(void) {
  for (int launch = 0; launch <= 1; ++launch) {
    seed_state(false, false);
    strlcpy(g_service.unresolved_releases[0], TID_PRIMARY, MAX_TITLE_ID);
    g_service.unresolved_release_errnos[0] = EBUSY;
    g_service.external_mutation_in_progress = true;
    if (launch)
      strlcpy(g_service.pending_launch_title_id, TID_SECONDARY, MAX_TITLE_ID);
    assert(sm_shellcore_service_release_exited_titles() == EBUSY);
    unsigned before = wake_count;
    sm_shellcore_end_external_mutation();
    if (launch) {
      assert(wake_count == before);
      assert(!handle_launch_failed_request(TID_SECONDARY));
    }
    assert(wake_count == before + 1);
    assert(!sm_shellcore_service_release_exited_titles() && shell_calls == 1);
    sleeping = true;
    assert(!sm_shellcore_service_release_exited_titles());
  }
}

int main(void) {
  test_resume_exit_before_replacement();
  test_deferred_release_wakes_after_conflict();
  test_reclaim_requires_untouched_stack();
  test_outgoing_and_reused_pid();
  test_resume_reconciles_old_identity_first();
  test_deferred_release_across_resleep();
  test_blocker_clears_at_retry_deadline();
  test_exhausted_exit_during_switch();
  test_pending_signals_on_resume();
  test_live_internal_and_m2_games();
  test_usb_game_policy_and_no_repeated_kill();
  test_late_exit_during_sleep_and_db_skip();
  test_sandbox_linger_and_watch_fallback();
  test_shellcore_busy_retries_and_no_false_success();
  test_unmanaged_game_exit_in_sleep();
  test_fakelib_and_pkg_bounded_sleep_retries();
  test_usb_cleanup_result_retry_and_lock_guard();
  test_note_exec_preservation_and_combined_flags();
  test_exit_during_inner_shellcore_wait();
  test_resume_and_stop_inside_inner_waits();
  test_targeted_exits_and_pid_identity_on_resume();
  test_sleep_timeout_minimum_from_active_tasks();
  test_pid_handoff_reclaim_and_scanner_coordination();
  test_transition_races_and_usb_dependency_timer();
  puts("Sleep lifecycle, exit ownership, handoff and bounded retries passed");
  return 0;
}
