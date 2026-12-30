#include "sm_api_internal.h"


storage_job_t g_storage_job = {
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .cond = PTHREAD_COND_INITIALIZER,
    .state = STORAGE_JOB_IDLE,
};

bool storage_job_is_active(storage_job_state_t state) {
  return state == STORAGE_JOB_PREPARING || state == STORAGE_JOB_MEASURING ||
         state == STORAGE_JOB_TRANSFERRING ||
         state == STORAGE_JOB_DELETING || state == STORAGE_JOB_FINALIZING ||
         state == STORAGE_JOB_INSTALLING || state == STORAGE_JOB_INSTALLING_LOCAL_UPDATE;
}


static const char *game_storage_operation_name(
    game_storage_operation_t operation) {
  switch (operation) {
  case GAME_STORAGE_MOVE:
    return "move";
  case GAME_STORAGE_COPY:
    return "copy";
  case GAME_STORAGE_DELETE:
    return "delete";
  case GAME_STORAGE_UNPACK:
    return "unpack";
  case GAME_STORAGE_INSTALL:
    return "install";
  case GAME_STORAGE_EJECT:
    return "eject";
  }
  return "unknown";
}


static int release_storage_source_runtime(const char *physical_path,
                                          const char *title_id,
                                          size_t *affected_out,
                                          const char **error_out) {
  *affected_out = 0;
  *error_out = runtime_mutation_block_reason();
  if (*error_out)
    return EBUSY;
  if (sm_shellcore_background_work_blocked()) {
    *error_out = "runtime_prepared";
    return EBUSY;
  }
  if (sm_shellcore_title_is_protected(title_id) ||
      sm_shellcore_source_is_protected(physical_path)) {
    *error_out = "game_active";
    return EBUSY;
  }

  SM_SCOPED_IMAGE_CHAIN image_chain = sm_image_chain_alloc();
  if (!image_chain)
    return ENOMEM;
  sm_game_cache_snapshot_entry_t *snapshot = NULL;
  size_t count = 0;
  if (!sm_game_cache_snapshot(&snapshot, &count))
    return ENOMEM;

  int status = 0;
  runtime_mount_state_lock();
  for (size_t i = 0; i < count; ++i) {
    game_source_info_t info;
    if (!resolve_game_source(&snapshot[i], &info) ||
        strcmp(info.physical_path, physical_path) != 0) {
      continue;
    }
    (*affected_out)++;
    if (is_data_mounted(snapshot[i].title_id) &&
        !unmount_title_runtime_layers(snapshot[i].title_id)) {
      status = errno == EBUSY ? EBUSY : EIO;
      if (status == EBUSY)
        *error_out = "title_unmount_busy";
      break;
    }
  }
  free(snapshot);
  if (status != 0) {
    runtime_mount_state_unlock();
    return status;
  }
  if (*affected_out == 0) {
    runtime_mount_state_unlock();
    return ENOENT;
  }

  size_t image_count = 0;
  if (read_mount_image_chain(title_id, image_chain, &image_count)) {
    for (size_t layer = image_count; layer > 0; --layer) {
      if (!release_runtime_image_mount(image_chain[layer - 1u])) {
        int status = errno == EBUSY ? EBUSY : EIO;
        if (status == EBUSY)
          *error_out = "image_unmount_busy";
        runtime_mount_state_unlock();
        return status;
      }
    }
  }
  runtime_mount_state_unlock();
  return 0;
}


static int release_browser_source_runtime(const char *path, size_t *affected_out,
                                           const char **error_out) {
  sm_game_cache_snapshot_entry_t *snapshot = NULL;
  size_t count = 0;
  *affected_out = 0;
  if (!sm_game_cache_snapshot(&snapshot, &count)) return ENOMEM;
  int status = 0;
  for (size_t i = 0; i < count; ++i) {
    game_source_info_t source;
    char canonical[PATH_MAX];
    if (!resolve_game_source(&snapshot[i], &source)) continue;
    const char *physical = realpath(source.physical_path, canonical) ? canonical : source.physical_path;
    if (!path_matches_root_or_child(physical, path)) continue;
    size_t affected = 0;
    status = release_storage_source_runtime(source.physical_path, snapshot[i].title_id, &affected, error_out);
    if (status == ENOENT && affected == 0) status = 0;
    if (status) break;
    ++*affected_out;
  }
  free(snapshot);
  return status;
}


static void update_moved_source_links(const char *source,
                                      const char *destination) {
  if (sm_smb_path(destination)) {
    cleanup_mount_links_for_source_unmount(source);
    return;
  }
  sm_game_cache_snapshot_entry_t *snapshot = NULL;
  size_t count = 0;
  if (!sm_game_cache_snapshot(&snapshot, &count))
    return;

  SM_SCOPED_IMAGE_CHAIN image_chain = sm_image_chain_alloc();
  if (!image_chain) {
    log_debug("  [API] insufficient memory for moved image links");
    free(snapshot);
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    size_t image_count = 0;
    if (read_mount_image_chain(snapshot[i].title_id, image_chain,
                               &image_count)) {
      bool changed = false;
      for (size_t layer = 0; layer < image_count; ++layer) {
        if (strcmp(image_chain[layer], source) == 0) {
          (void)strlcpy(image_chain[layer], destination,
                        sizeof(image_chain[layer]));
          changed = true;
        }
      }
      if (changed && !write_mount_image_chain(snapshot[i].title_id,
                                               image_chain, image_count)) {
        log_debug("  [API] failed to update moved image link: title=%s",
                  snapshot[i].title_id);
      }
      continue;
    }

    char tracked_path[MAX_PATH];
    if (read_mount_link(snapshot[i].title_id, tracked_path,
                        sizeof(tracked_path)) &&
        strcmp(tracked_path, source) == 0 &&
        !write_mount_link(snapshot[i].title_id, destination)) {
      log_debug("  [API] failed to update moved source link: title=%s",
                snapshot[i].title_id);
    }
  }
  free(snapshot);
}


const char *storage_job_state_name(storage_job_state_t state) {
  switch (state) {
  case STORAGE_JOB_IDLE:
    return "idle";
  case STORAGE_JOB_PREPARING:
    return "preparing";
  case STORAGE_JOB_MEASURING:
    return "measuring";
  case STORAGE_JOB_TRANSFERRING:
    return "transferring";
  case STORAGE_JOB_DELETING:
    return "deleting";
  case STORAGE_JOB_FINALIZING:
    return "finalizing";
  case STORAGE_JOB_INSTALLING:
  case STORAGE_JOB_INSTALLING_LOCAL_UPDATE:
    return "installing";
  case STORAGE_JOB_COMPLETED:
    return "completed";
  case STORAGE_JOB_FAILED:
    return "failed";
  case STORAGE_JOB_CANCELLED:
    return "cancelled";
  }
  return "unknown";
}


bool storage_job_is_cancellable(storage_job_state_t state) {
  return state == STORAGE_JOB_PREPARING || state == STORAGE_JOB_MEASURING ||
         state == STORAGE_JOB_TRANSFERRING || state == STORAGE_JOB_INSTALLING;
}

static void copy_storage_job_snapshot_locked(
    storage_job_snapshot_t *snapshot) {
  snapshot->active = storage_job_is_active(g_storage_job.state);
  snapshot->cancel_requested = g_storage_job.cancel_requested;
  snapshot->id = g_storage_job.id;
  snapshot->operation = g_storage_job.operation;
  snapshot->state = g_storage_job.state;
  (void)strlcpy(snapshot->title_id, g_storage_job.title_id,
                sizeof(snapshot->title_id));
  (void)strlcpy(snapshot->source_type, g_storage_job.source_type,
                sizeof(snapshot->source_type));
  (void)strlcpy(snapshot->source, g_storage_job.source,
                sizeof(snapshot->source));
  (void)strlcpy(snapshot->runtime_source, g_storage_job.runtime_source,
                sizeof(snapshot->runtime_source));
  (void)strlcpy(snapshot->destination, g_storage_job.destination,
                sizeof(snapshot->destination));
  snapshot->delete_source = g_storage_job.delete_source;
  snapshot->total_bytes = g_storage_job.total_bytes;
  snapshot->processed_bytes = g_storage_job.processed_bytes;
  snapshot->total_files = g_storage_job.total_files;
  snapshot->processed_files = g_storage_job.processed_files;
  snapshot->started_us = g_storage_job.started_us;
  snapshot->transfer_started_us = g_storage_job.transfer_started_us;
  snapshot->transfer_finished_us = g_storage_job.transfer_finished_us;
  snapshot->finished_us = g_storage_job.finished_us;
  snapshot->affected_titles = g_storage_job.affected_titles;
  snapshot->result_status = g_storage_job.result_status;
  (void)strlcpy(snapshot->result_error_reason, g_storage_job.result_error_reason,
                sizeof(snapshot->result_error_reason));
  snapshot->usb_blocker = g_storage_job.usb_blocker;
  snapshot->scan_queued = g_storage_job.scan_queued;
  strlcpy(snapshot->title_name, g_storage_job.title_name, sizeof(snapshot->title_name));
  snapshot->native_status = g_storage_job.native_status;
  snapshot->pkg_speed = g_storage_job.pkg_speed;
  snapshot->pkg_sample_us = g_storage_job.pkg_sample_us;
  snapshot->pkg_queue_count = g_storage_job.pkg_queue_count;
  snapshot->pkg_queue_completed = g_storage_job.pkg_queue_completed;
  snapshot->pkg_queue_total = g_storage_job.pkg_queue_total;
  snapshot->pkg_queue_running = g_storage_job.pkg_queue_running;
  snapshot->pkg_current_kind = g_storage_job.pkg_current_kind;
}


static bool get_storage_job_snapshot(uint64_t requested_id,
                                     storage_job_snapshot_t *snapshot) {
  pthread_mutex_lock(&g_storage_job.mutex);
  bool found = requested_id == 0 || requested_id == g_storage_job.id;
  if (found)
    copy_storage_job_snapshot_locked(snapshot);
  pthread_mutex_unlock(&g_storage_job.mutex);
  return found;
}


static double storage_job_progress_percent(
    const storage_job_snapshot_t *snapshot) {
  if (snapshot->state == STORAGE_JOB_COMPLETED)
    return 100.0;
  if (snapshot->total_bytes > 0) {
    double percent =
        (double)snapshot->processed_bytes * 100.0 /
        (double)snapshot->total_bytes;
    return percent > 100.0 ? 100.0 : percent;
  }
  if (snapshot->total_files > 0) {
    double percent =
        (double)snapshot->processed_files * 100.0 /
        (double)snapshot->total_files;
    return percent > 100.0 ? 100.0 : percent;
  }
  return 0.0;
}


static uint64_t storage_job_elapsed_ms(
    const storage_job_snapshot_t *snapshot, uint64_t now_us) {
  if (snapshot->started_us == 0)
    return 0;
  uint64_t end_us = snapshot->finished_us != 0 ? snapshot->finished_us : now_us;
  if (end_us < snapshot->started_us)
    return 0;
  return (end_us - snapshot->started_us) / 1000u;
}


static uint64_t storage_job_speed_bytes_per_second(
    const storage_job_snapshot_t *snapshot, uint64_t now_us) {
  if (snapshot->operation == GAME_STORAGE_INSTALL &&
      (!strcmp(snapshot->source_type, "pkg") || !strcmp(snapshot->source_type, "stream")))
    return snapshot->active && now_us >= snapshot->pkg_sample_us &&
                   now_us - snapshot->pkg_sample_us <= 3000000
               ? snapshot->pkg_speed : 0;
  if (snapshot->transfer_started_us == 0 || snapshot->processed_bytes == 0)
    return 0;
  uint64_t end_us = snapshot->transfer_finished_us != 0
                        ? snapshot->transfer_finished_us
                        : now_us;
  if (end_us <= snapshot->transfer_started_us)
    return 0;
  uint64_t elapsed_us = end_us - snapshot->transfer_started_us;
  double speed = (double)snapshot->processed_bytes * 1000000.0 /
                 (double)elapsed_us;
  return speed >= (double)INT64_MAX ? (uint64_t)INT64_MAX : (uint64_t)speed;
}


bool add_storage_job_fields(struct json_object *response,
                                   const storage_job_snapshot_t *snapshot) {
  uint64_t now_us = monotonic_time_us();
  return add_json_int(response, "job_id", (int64_t)snapshot->id) &&
         add_json_string(response, "operation",
                         snapshot->id == 0
                             ? ""
                             : game_storage_operation_name(
                                   snapshot->operation)) &&
         add_json_string(response, "state",
                         storage_job_state_name(snapshot->state)) &&
         add_json_bool(response, "active", snapshot->active) &&
         add_json_bool(response, "cancellable",
                       snapshot->active &&
                           storage_job_is_cancellable(snapshot->state)) &&
         add_json_bool(response, "cancel_requested",
                       snapshot->cancel_requested) &&
         add_json_string(response, "title_id", snapshot->title_id) &&
         add_json_string(response, "title_name", snapshot->title_name) &&
         add_json_int(response, "native_status", snapshot->native_status) &&
         add_json_int(response, "queue_count", (int64_t)snapshot->pkg_queue_count) &&
         add_json_int(response, "queue_completed", (int64_t)snapshot->pkg_queue_completed) &&
         add_json_int(response, "queue_total", (int64_t)snapshot->pkg_queue_total) &&
         add_json_bool(response, "queue_running", snapshot->pkg_queue_running) &&
         add_json_string(response, "package_kind", sm_pkg_kind_name(snapshot->pkg_current_kind)) &&
         add_json_string(response, "source_type", snapshot->source_type) &&
         add_json_string(response, "source", snapshot->source) &&
         add_json_string(response, "runtime_source",
                         snapshot->runtime_source) &&
         add_json_string(response, "destination", snapshot->destination) &&
         add_json_bool(response, "delete_source", snapshot->delete_source) &&
         add_json_int(response, "total_bytes",
                      (int64_t)snapshot->total_bytes) &&
         add_json_int(response, "processed_bytes",
                      (int64_t)snapshot->processed_bytes) &&
         add_json_int(response, "total_files",
                      (int64_t)snapshot->total_files) &&
         add_json_int(response, "processed_files",
                      (int64_t)snapshot->processed_files) &&
         add_json_double(response, "progress_percent",
                         storage_job_progress_percent(snapshot)) &&
         add_json_int(response, "speed_bytes_per_second",
                      (int64_t)storage_job_speed_bytes_per_second(snapshot,
                                                                  now_us)) &&
         add_json_int(response, "elapsed_ms",
                      (int64_t)storage_job_elapsed_ms(snapshot, now_us)) &&
         add_json_int(response, "affected_titles",
                      (int64_t)snapshot->affected_titles) &&
         add_json_int(response, "result_status", snapshot->result_status) &&
         add_json_string(response, "result_error",
                         snapshot->result_status == 0
                             ? ""
                             : operation_error_message(snapshot->result_status,
                                                       snapshot->result_error_reason)) &&
         add_json_string(response, "result_error_reason",
                         snapshot->result_error_reason) &&
         add_json_string(response, "blocking_source", snapshot->usb_blocker.source) &&
         add_json_string(response, "blocking_target", snapshot->usb_blocker.target) &&
         add_json_bool(response, "scan_queued", snapshot->scan_queued);
}


void send_storage_job_response(
    struct MHD_Connection *connection, int http_status,
    const storage_job_snapshot_t *snapshot) {
  struct json_object *response = new_status_response(0);
  if (!response || !add_storage_job_fields(response, snapshot)) {
    if (response)
      json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  (void)send_json_object(connection, http_status, response);
  json_object_put(response);
}


static bool storage_job_cancelled(void *ctx) {
  uint64_t job_id = (uint64_t)(uintptr_t)ctx;
  pthread_mutex_lock(&g_storage_job.mutex);
  bool cancelled = g_storage_job.id != job_id ||
                   g_storage_job.cancel_requested;
  pthread_mutex_unlock(&g_storage_job.mutex);
  return cancelled;
}


static void update_storage_job_progress(uint64_t bytes_delta,
                                        uint64_t files_delta, void *ctx) {
  uint64_t job_id = (uint64_t)(uintptr_t)ctx;
  pthread_mutex_lock(&g_storage_job.mutex);
  if (storage_job_is_active(g_storage_job.state) &&
      g_storage_job.id == job_id) {
    if (UINT64_MAX - g_storage_job.processed_bytes < bytes_delta)
      g_storage_job.processed_bytes = UINT64_MAX;
    else
      g_storage_job.processed_bytes += bytes_delta;
    if (UINT64_MAX - g_storage_job.processed_files < files_delta)
      g_storage_job.processed_files = UINT64_MAX;
    else
      g_storage_job.processed_files += files_delta;
  }
  pthread_mutex_unlock(&g_storage_job.mutex);
}


static bool begin_storage_job_finalizing(void *ctx) {
  uint64_t job_id = (uint64_t)(uintptr_t)ctx;
  pthread_mutex_lock(&g_storage_job.mutex);
  bool allowed = storage_job_is_active(g_storage_job.state) &&
                 g_storage_job.id == job_id &&
                 !g_storage_job.cancel_requested;
  if (allowed) {
    g_storage_job.state = STORAGE_JOB_FINALIZING;
    g_storage_job.transfer_finished_us = monotonic_time_us();
  }
  pthread_mutex_unlock(&g_storage_job.mutex);
  return allowed;
}


static void finish_storage_job(uint64_t job_id, int status,
                               bool scan_queued, const char *error) {
  pthread_mutex_lock(&g_storage_job.mutex);
  if (g_storage_job.id == job_id) {
    if (status == 0) {
      g_storage_job.processed_bytes = g_storage_job.total_bytes;
      g_storage_job.processed_files = g_storage_job.total_files;
      g_storage_job.state = STORAGE_JOB_COMPLETED;
    } else if (status == ECANCELED) {
      g_storage_job.state = STORAGE_JOB_CANCELLED;
    } else {
      g_storage_job.state = STORAGE_JOB_FAILED;
    }
    g_storage_job.result_status = status;
    (void)strlcpy(g_storage_job.result_error_reason,
                  status == 0 || !error ? "" : error,
                  sizeof(g_storage_job.result_error_reason));
    g_storage_job.scan_queued = scan_queued;
    g_storage_job.finished_us = monotonic_time_us();
    pthread_cond_broadcast(&g_storage_job.cond);
  }
  pthread_mutex_unlock(&g_storage_job.mutex);
}


static int storage_operation_result_status(game_storage_operation_t operation,
                                            const char *source, int result) {
  if (result == 0)
    return 0;
  int status = errno != 0 ? errno : EIO;
  if (operation == GAME_STORAGE_DELETE &&
      (status == ENOENT || status == ENOTDIR)) {
    struct stat st;
    // FTP or disconnected storage may remove the root after preflight. Only
    // an absent root is harmless; a missing child in an existing tree is not.
    if (lstat(source, &st) != 0 && (errno == ENOENT || errno == ENOTDIR))
      return 0;
  }
  return status;
}


// Compare whole da units, not da1 against da10 or partition text prefixes.
static size_t usb_disk_source_length(const char *source) {
  if (strncmp(source, "/dev/da", 7) || !isdigit((unsigned char)source[7]))
    return 0;
  size_t size = 8;
  while (isdigit((unsigned char)source[size]))
    ++size;
  return source[size] == '\0' || source[size] == 'p' || source[size] == 's'
             ? size : 0;
}


static bool usb_shadowmount_title_mount(const struct statfs *mount) {
  static const char prefix[] = "/system_ex/app/";
  const char *target = mount->f_mntonname;
  size_t prefix_size = sizeof(prefix) - 1;
  if (strcmp(mount->f_fstypename, "nullfs") ||
      strncmp(target, prefix, prefix_size) ||
      !is_supported_game_title_id(target + prefix_size))
    return false;
  // Protect layers owned by ShadowMount using its persisted title registry.
  // AutoMounter/LncService own the application and child sandbox registries;
  // their USB mappings must reach the native eject request without guessing
  // ownership from NPXS/CUSA/PPSA names or sandbox directory layouts.
  char source[MAX_PATH];
  return read_mount_link(target + prefix_size, source, sizeof(source));
}


int check_usb_eject_mount(const char *path, const char *source,
                                  uint64_t mount_id, bool check_dependencies,
                                  usb_eject_blocker_t *blocker) {
  if (blocker)
    memset(blocker, 0, sizeof(*blocker));
  if (!check_dependencies)
    return sm_usb_check_mount(path, source, mount_id);
  struct statfs *mounts = NULL;
  int count = sm_mount_table_snapshot(&mounts);
  if (count < 0)
    return errno ? errno : EIO;
  bool found = false;
  int status = 0;
  size_t disk_size = usb_disk_source_length(source);
  for (int i = 0; i < count; ++i) {
    const struct statfs *mount = &mounts[i];
    if (!strcmp(mount->f_mntonname, path)) {
      found = true;
      if (!sm_usb_mount_matches(mount, path, source, mount_id))
        status = ESTALE;
      break;
    }
  }
  if (!found)
    status = ENOENT;
  for (int i = 0; i < count && !status; ++i) {
    const struct statfs *mount = &mounts[i];
    if (!strcmp(mount->f_mntonname, path))
      continue;
    if ((path_matches_root_or_child(mount->f_mntfromname, path) &&
         usb_shadowmount_title_mount(mount)) ||
        (disk_size && usb_disk_source_length(mount->f_mntfromname) == disk_size &&
         !strncmp(mount->f_mntfromname, source, disk_size))) {
      status = EBUSY;
      if (blocker) {
        strlcpy(blocker->source, mount->f_mntfromname, sizeof(blocker->source));
        strlcpy(blocker->target, mount->f_mntonname, sizeof(blocker->target));
      }
    }
  }
  free(mounts);
  if (status)
    return status;
  return 0;
}


static const char *usb_eject_block_reason(const char *path) {
  const char *reason = runtime_mutation_block_reason();
  if (reason)
    return reason;
  if (sm_shellcore_source_is_protected(path))
    return "game_active";
  if (sm_shellcore_background_work_blocked())
    return "runtime_prepared";
  char title_id[MAX_TITLE_ID], runtime_path[MAX_PATH];
  if (!sm_game_lifecycle_background_title(title_id))
    return "game_active";
  if (title_id[0] && !read_mount_link(title_id, runtime_path, sizeof(runtime_path))) {
    // Native PKGs have no mount.lnk. Resolve their installed storage before
    // allowing an unrelated volume to be ejected; unknown storage fails closed.
    sm_game_cache_snapshot_entry_t entry;
    if (!find_installed_pkg_game(title_id, &entry))
      return "game_active";
    if (paths_overlap(entry.path, path))
      return "game_active";
    // A native patch or DLC can live on a different volume from the base.
    static const char *const trees[] = {
        "user/app", "ps5/user/app", "user/patch", "ps5/user/patch",
        "user/addcont", "ps5/user/addcont"};
    for (size_t i = 0; i < sizeof(trees) / sizeof(trees[0]); ++i) {
      char content[MAX_PATH];
      int length = snprintf(content, sizeof(content), "%s/%s/%s", path,
                            trees[i], title_id);
      struct stat st;
      if (length < 0 || (size_t)length >= sizeof(content) ||
          stat(content, &st) == 0 || (errno != ENOENT && errno != ENOTDIR))
        return "game_active";
    }
  }
  return NULL;
}


const char *usb_mount_error_reason(int status,
                                            const usb_eject_blocker_t *blocker) {
  if (status == EBUSY) {
    if (!blocker || !blocker->source[0])
      return "usb_disk_busy";
    return usb_disk_source_length(blocker->source)
               ? "usb_partition_busy" : "usb_mount_busy";
  }
  if (status == ESTALE || status == ENOENT)
    return "usb_mount_changed";
  return NULL;
}


static void run_usb_eject_job(uint64_t job_id, const char *path,
                               const char *source, uint64_t mount_id) {
  void *ctx = (void *)(uintptr_t)job_id;
  int status = 0;
  const char *error = NULL;
  usb_eject_blocker_t blocker = {0};
  bool scanner = false, shellcore = false, paused = false;
  if (storage_job_cancelled(ctx))
    status = ECANCELED;
  else if (!(scanner = sm_scanner_try_begin_external_mutation())) {
    status = EBUSY;
    error = "scanner_busy";
  } else if (!(shellcore = sm_shellcore_try_begin_external_mutation())) {
    status = EBUSY;
    error = "runtime_busy";
  }
  if (!status) {
    error = usb_eject_block_reason(path);
    if (error)
      status = EBUSY;
  }
  if (!status) {
    status = check_usb_eject_mount(path, source, mount_id, true, &blocker);
    error = usb_mount_error_reason(status, &blocker);
  }
  if (!status && image_cache_find_active_source_under(path, blocker.source,
                                                       sizeof(blocker.source))) {
    status = EBUSY;
    error = "usb_image_busy";
  }
  if (!status && !begin_storage_job_finalizing(ctx))
    status = ECANCELED;
  if (!status && !(paused = sm_scanner_suspend_usb_for_eject())) {
    status = EBUSY;
    error = "scanner_busy";
  }
  if (!status && (should_stop_requested() || runtime_sleep_mode_active())) {
    status = ECANCELED;
  }
  if (!status && (error = usb_eject_block_reason(path)) != NULL)
    status = EBUSY;
  if (!status) {
    // Recheck after the watcher handshake, before resolving a live device ID.
    status = check_usb_eject_mount(path, source, mount_id, true, &blocker);
    error = usb_mount_error_reason(status, &blocker);
  }
  if (!status) {
    int32_t native_status = 0;
    status = sm_usb_request_eject(path, source, mount_id, &native_status);
    if (status)
      error = status == ESTALE || status == ENOENT
                  ? "usb_mount_changed" : "usb_eject_failed";
    // A successful request can enqueue an extended-storage operation. Only
    // publish completed after the kernel mount has actually disappeared.
    for (unsigned i = 0; !status && i < 50; ++i) {
      int mounted = check_usb_eject_mount(path, source, mount_id, false, NULL);
      if (mounted == ENOENT)
        break;
      if (mounted || i == 49 || sleep_with_stop_check(100000)) {
        status = mounted ? mounted : ETIMEDOUT;
        error = "usb_eject_unconfirmed";
      }
    }
  }
  if (paused)
    sm_scanner_resume_usb_after_eject();
  if (shellcore)
    sm_shellcore_end_external_mutation();
  if (scanner)
    sm_scanner_end_external_mutation();
  log_debug("  [API] USB eject path=%s status=%d reason=%s", path, status,
            status ? operation_error_message(status, error) : "complete");
  if (status && blocker.source[0]) {
    log_debug("  [API] USB eject blocked by source=%s target=%s",
              blocker.source, blocker.target);
    pthread_mutex_lock(&g_storage_job.mutex);
    if (g_storage_job.id == job_id)
      g_storage_job.usb_blocker = blocker;
    pthread_mutex_unlock(&g_storage_job.mutex);
  }
  finish_storage_job(job_id, status, false, error);
}


static void *storage_job_thread_main(void *arg) {
  uint64_t job_id = (uint64_t)(uintptr_t)arg;
  char title_id[MAX_TITLE_ID];
  char source[MAX_PATH];
  char runtime_source[MAX_PATH];
  char destination[MAX_PATH];
  bool delete_source;
  bool backport;
  bool browser_delete;
  game_storage_operation_t operation;
  uint64_t usb_mount_id;

  pthread_mutex_lock(&g_storage_job.mutex);
  (void)strlcpy(title_id, g_storage_job.title_id, sizeof(title_id));
  (void)strlcpy(source, g_storage_job.source, sizeof(source));
  (void)strlcpy(runtime_source, g_storage_job.runtime_source,
                sizeof(runtime_source));
  (void)strlcpy(destination, g_storage_job.destination,
                sizeof(destination));
  delete_source = g_storage_job.delete_source;
  operation = g_storage_job.operation;
  usb_mount_id = g_storage_job.usb_mount_id;
  backport = strcmp(g_storage_job.source_type, "backport") == 0;
  browser_delete = operation == GAME_STORAGE_DELETE && !title_id[0];
  pthread_mutex_unlock(&g_storage_job.mutex);

  if (operation == GAME_STORAGE_EJECT) {
    run_usb_eject_job(job_id, source, runtime_source, usb_mount_id);
    return NULL;
  }

  uint64_t total_bytes = 0;
  uint64_t total_files = 0;
  int status = 0;
  const char *error = NULL;
  bool scanner_mutation = false;
  bool shellcore_mutation = false;
  bool unpack_mounted = false;
  bool recovery_scan_needed = false;
  void *job_ctx = (void *)(uintptr_t)job_id;

  // pthread mutex ownership cannot be transferred from the HTTP request
  // thread. The storage worker owns both mutation gates for the whole job.
  if (storage_job_cancelled(job_ctx)) {
    status = ECANCELED;
  } else if (!sm_scanner_try_begin_external_mutation()) {
    status = EBUSY;
    error = "scanner_busy";
  } else {
    scanner_mutation = true;
  }
  if (status == 0 && operation == GAME_STORAGE_UNPACK) {
    const bool read_only = true;
    status = sm_shellcore_mount_title_runtime(title_id, &read_only);
    if (status == 0) {
      unpack_mounted = true;
      recovery_scan_needed = true;
    }
  }
  if (status == 0) {
    if (!sm_shellcore_try_begin_external_mutation()) {
      status = EBUSY;
      error = "runtime_busy";
    } else
      shellcore_mutation = true;
  }
  if (status == 0 && storage_job_cancelled(job_ctx))
    status = ECANCELED;

  if (status == 0 &&
      (sm_shellcore_title_is_protected(title_id) ||
       sm_shellcore_source_is_protected(source) ||
       sm_shellcore_source_is_protected(destination))) {
    status = EBUSY;
    error = "game_active";
  }

  if (status == 0) {
    pthread_mutex_lock(&g_storage_job.mutex);
    if (g_storage_job.id != job_id || g_storage_job.cancel_requested)
      status = ECANCELED;
    else
      g_storage_job.state = STORAGE_JOB_MEASURING;
    pthread_mutex_unlock(&g_storage_job.mutex);
  }

  if (status == 0 && backport) {
    char checked_title[MAX_TITLE_ID];
    if (!resolve_backport_source(source, checked_title) || strcmp(title_id, checked_title))
      status = EINVAL;
    const char *roots[] = {DEFAULT_BACKPORT_SCAN_PATH, INSTALLED_BACKPORTS_PATH};
    for (size_t i = 0; status == 0 && operation != GAME_STORAGE_DELETE &&
                       i < sizeof(roots) / sizeof(roots[0]); ++i) {
      struct stat st;
      if (mkdir(roots[i], 0755) != 0 && errno != EEXIST) status = errno ? errno : EIO;
      else if (lstat(roots[i], &st) != 0) status = errno ? errno : EIO;
      else if (!S_ISDIR(st.st_mode)) status = EINVAL;
    }
  }

  if (status == 0 && operation == GAME_STORAGE_INSTALL) {
    struct stat st;
    game_source_info_t checked = {0};
    char checked_title[MAX_TITLE_ID], checked_name[MAX_TITLE_NAME];
    if (lstat(source, &st) != 0) status = errno ? errno : EIO;
    else if (!read_install_source_info(source, &st, &checked, checked_title, checked_name) ||
             strcmp(title_id, checked_title)) status = EINVAL;
  }

  if (status == 0 && browser_delete) {
    game_source_info_t checked = {0};
    status = resolve_browser_delete_source(source, &checked);
    if (!status && !sm_smb_path(source)) {
      size_t affected = 0;
      status = release_browser_source_runtime(source, &affected, &error);
      recovery_scan_needed = affected > 0 || status != 0;
      pthread_mutex_lock(&g_storage_job.mutex);
      g_storage_job.affected_titles = affected;
      pthread_mutex_unlock(&g_storage_job.mutex);
    }
  }

  if (status == 0 && operation != GAME_STORAGE_UNPACK && operation != GAME_STORAGE_INSTALL && !backport && !browser_delete) {
    size_t affected = 0;
    recovery_scan_needed = true;
    status = release_storage_source_runtime(source, title_id, &affected,
                                             &error);
    pthread_mutex_lock(&g_storage_job.mutex);
    if (g_storage_job.id == job_id)
      g_storage_job.affected_titles = affected;
    pthread_mutex_unlock(&g_storage_job.mutex);
  }

  if (status == 0 && operation == GAME_STORAGE_UNPACK) {
    size_t affected = 0;
    status = count_titles_for_source(source, &affected);
    if (status == 0 && delete_source && affected > 1u)
      status = EBUSY;
    pthread_mutex_lock(&g_storage_job.mutex);
    if (g_storage_job.id == job_id)
      g_storage_job.affected_titles = affected;
    pthread_mutex_unlock(&g_storage_job.mutex);
    if (status == 0 && !path_exists(runtime_source))
      status = ENOENT;
  }

  if (status == 0) {
    const char *measure_source = operation == GAME_STORAGE_UNPACK
                                     ? runtime_source
                                     : source;
    int measure_result = operation == GAME_STORAGE_DELETE
                             ? sm_storage_measure_delete_path_progress(
                                   source, &total_bytes, &total_files,
                                   storage_job_cancelled, job_ctx)
                         : operation == GAME_STORAGE_MOVE
                             ? sm_storage_measure_move(
                                   source, destination, &total_bytes, &total_files,
                                   storage_job_cancelled, job_ctx)
                             : sm_storage_measure_path_progress(
                                   measure_source, &total_bytes, &total_files,
                                   storage_job_cancelled, job_ctx);
    status = storage_operation_result_status(operation, source, measure_result);
  }

  if (status == 0 && browser_delete) {
    game_source_info_t checked = {0};
    status = resolve_browser_delete_source(source, &checked);
  }

  if (status == 0) {
    bool runtime_cancelled =
        should_stop_requested() || runtime_sleep_mode_active();
    pthread_mutex_lock(&g_storage_job.mutex);
    if (operation == GAME_STORAGE_DELETE &&
        (runtime_cancelled || g_storage_job.cancel_requested)) {
      status = ECANCELED;
    } else {
      g_storage_job.total_bytes = total_bytes;
      g_storage_job.total_files = total_files;
      g_storage_job.transfer_started_us = monotonic_time_us();
      g_storage_job.state = operation == GAME_STORAGE_DELETE
                                ? STORAGE_JOB_DELETING
                                : STORAGE_JOB_TRANSFERRING;
    }
    pthread_mutex_unlock(&g_storage_job.mutex);
  }

  if (status == 0) {
    bool renamed = false;
    const char *copy_source = operation == GAME_STORAGE_UNPACK
                                  ? runtime_source
                                  : source;
    int result = operation == GAME_STORAGE_DELETE
                     ? sm_storage_delete_path_progress(
                           source, update_storage_job_progress, job_ctx)
                 : operation == GAME_STORAGE_MOVE
                     ? sm_storage_move_path_progress(
                           source, destination, update_storage_job_progress,
                           storage_job_cancelled,
                           begin_storage_job_finalizing, job_ctx, &renamed)
                 : backport
                     ? sm_storage_replace_directory_progress(
                           source, destination, update_storage_job_progress,
                           storage_job_cancelled, begin_storage_job_finalizing, job_ctx)
                     : sm_storage_copy_path_progress(
                           copy_source, destination,
                           update_storage_job_progress,
                           storage_job_cancelled, job_ctx);
    pthread_mutex_lock(&g_storage_job.mutex);
    if (g_storage_job.transfer_finished_us == 0)
      g_storage_job.transfer_finished_us = monotonic_time_us();
    pthread_mutex_unlock(&g_storage_job.mutex);
    status = storage_operation_result_status(operation, source, result);
    if (status == 0) {
      if (renamed) {
        pthread_mutex_lock(&g_storage_job.mutex);
        g_storage_job.processed_bytes = total_bytes;
        g_storage_job.processed_files = total_files;
        pthread_mutex_unlock(&g_storage_job.mutex);
      }
      if (operation == GAME_STORAGE_MOVE) {
        update_moved_source_links(source, destination);
        if (!sm_smb_path(source) &&
            !sm_manual_move_path(source, sm_smb_path(destination) ? NULL : destination)) {
          status = errno ? errno : EIO;
          log_debug("  [MANUAL] source moved but list update failed: %s -> %s (%s)",
                    source, destination, strerror(status));
        }
      }
    }
  }

  if (status == 0 && (operation == GAME_STORAGE_UNPACK || operation == GAME_STORAGE_INSTALL) &&
      !begin_storage_job_finalizing(job_ctx)) {
    status = ECANCELED;
    if (sm_storage_delete_path(destination) != 0 && errno != ENOENT)
      status = errno != 0 ? errno : EIO;
  }

  if (unpack_mounted) {
    if (!sm_shellcore_release_title_runtime(title_id) && status == 0)
      status = errno == EBUSY ? EBUSY : EIO;
  }
  if (status == 0 && operation == GAME_STORAGE_UNPACK && delete_source &&
      sm_storage_delete_path(source) != 0) {
    status = errno != 0 ? errno : EIO;
  }

  if (status == 0 && operation == GAME_STORAGE_INSTALL) {
    bool changed = false;
    recovery_scan_needed = true;
    if (!sm_manual_add_path(destination, &changed)) status = errno ? errno : EIO;
  }

  if (shellcore_mutation)
    sm_shellcore_end_external_mutation();
  if (scanner_mutation)
    sm_scanner_end_external_mutation();

  bool scan_queued = false;
  if (recovery_scan_needed) {
    scan_queued = request_scan_now(
        status != 0
            ? "HTTP API async storage operation recovery"
            : operation == GAME_STORAGE_INSTALL
                  ? "HTTP API game source installed"
            : operation == GAME_STORAGE_MOVE
                  ? "HTTP API async game source moved"
                  : operation == GAME_STORAGE_COPY
                        ? "HTTP API async game source copied"
                        : operation == GAME_STORAGE_UNPACK
                              ? "HTTP API game image unpacked"
                              : "HTTP API async game source deleted");
  }
  log_debug("  [API] async game source %s %s: job=%llu title=%s status=%d reason=%s",
            game_storage_operation_name(operation),
            status == 0 ? "complete" : "stopped",
            (unsigned long long)job_id, title_id, status,
            status == 0 ? "complete" : operation_error_message(status, error));
  finish_storage_job(job_id, status, scan_queued, error);
  return NULL;
}


int launch_storage_job(const char *title_id,
                              const game_source_info_t *source_info,
                              const char *destination,
                              game_storage_operation_t operation,
                              bool delete_source,
                              storage_job_snapshot_t *accepted_out,
                              const char **error_out) {
  pthread_mutex_lock(&g_storage_job.mutex);
  if (!g_storage_job.accepting || storage_job_is_active(g_storage_job.state) || g_storage_job.pkg_queue_running ||
      (operation == GAME_STORAGE_DELETE && !title_id[0] && g_storage_job.pkg_queue_count)) {
    *error_out = g_storage_job.accepting
                     ? "storage_busy"
                     : "storage_unavailable";
    pthread_mutex_unlock(&g_storage_job.mutex);
    return EBUSY;
  }
  uint64_t job_id = ++g_storage_job.next_id;
  if (job_id == 0)
    job_id = ++g_storage_job.next_id;
  g_storage_job.cancel_requested = false;
  g_storage_job.id = job_id;
  g_storage_job.title_name[0] = 0;
  g_storage_job.native_status = 0;
  g_storage_job.pkg_speed = g_storage_job.pkg_sample_us = 0;
  g_storage_job.pkg_current_kind = PKG_KIND_UNKNOWN;
  g_storage_job.operation = operation;
  g_storage_job.usb_mount_id = operation == GAME_STORAGE_EJECT
                                  ? source_info->usb_mount_id : 0;
  g_storage_job.state = STORAGE_JOB_PREPARING;
  (void)strlcpy(g_storage_job.title_id, title_id,
                sizeof(g_storage_job.title_id));
  (void)strlcpy(g_storage_job.source_type, source_info->source_type,
                sizeof(g_storage_job.source_type));
  (void)strlcpy(g_storage_job.source, source_info->physical_path,
                sizeof(g_storage_job.source));
  (void)strlcpy(g_storage_job.runtime_source, source_info->runtime_path,
                sizeof(g_storage_job.runtime_source));
  (void)strlcpy(g_storage_job.destination, destination,
                sizeof(g_storage_job.destination));
  g_storage_job.delete_source =
      operation == GAME_STORAGE_UNPACK && delete_source;
  g_storage_job.total_bytes = 0;
  g_storage_job.processed_bytes = 0;
  g_storage_job.total_files = 0;
  g_storage_job.processed_files = 0;
  g_storage_job.started_us = monotonic_time_us();
  g_storage_job.transfer_started_us = 0;
  g_storage_job.transfer_finished_us = 0;
  g_storage_job.finished_us = 0;
  g_storage_job.affected_titles = 0;
  g_storage_job.result_status = 0;
  g_storage_job.result_error_reason[0] = '\0';
  memset(&g_storage_job.usb_blocker, 0, sizeof(g_storage_job.usb_blocker));
  g_storage_job.scan_queued = false;
  copy_storage_job_snapshot_locked(accepted_out);
  pthread_mutex_unlock(&g_storage_job.mutex);

  pthread_t thread;
  int rc = sm_thread_create(&thread, true, storage_job_thread_main,
                            (void *)(uintptr_t)job_id);
  if (rc != 0) {
    finish_storage_job(job_id, rc, false, NULL);
    return rc;
  }
  return 0;
}


static int start_storage_job(const char *title_id,
                             const char *destination_dir,
                             game_storage_operation_t operation,
                             bool delete_source,
                             storage_job_snapshot_t *accepted_out,
                             const char **error_out) {
  game_source_info_t source_info;
  int status = resolve_storage_source(title_id, operation, &source_info,
                                      error_out);
  if (status != 0)
    return status;
  if (operation == GAME_STORAGE_UNPACK &&
      (!source_info.image_backed || is_data_mounted(title_id) ||
       sm_shellcore_service_title_is_prepared(title_id))) {
    if (source_info.image_backed)
      *error_out = "unpack_mounted";
    return source_info.image_backed ? EBUSY : ENOTSUP;
  }
  char destination[MAX_PATH];
  destination[0] = '\0';
  if (operation != GAME_STORAGE_DELETE) {
    int destination_status = operation == GAME_STORAGE_UNPACK
                                 ? build_unpack_destination(
                                       destination_dir, title_id, destination)
                                 : build_storage_destination(
                                       destination_dir,
                                       source_info.physical_path, destination);
    if (destination_status != 0)
      return destination_status;
  }
  if (sm_shellcore_title_is_protected(title_id) ||
      sm_shellcore_source_is_protected(source_info.physical_path) ||
      sm_shellcore_source_is_protected(destination)) {
    *error_out = "game_active";
    return EBUSY;
  }

  return launch_storage_job(title_id, &source_info, destination, operation,
                            delete_source, accepted_out, error_out);
}


bool package_base_installed(const char *title_id, bool *pkg_installed_out) {
  bool installed = is_installed(title_id);
  if (installed && !pkg_installed_out) return true;
  sm_game_cache_snapshot_entry_t entry;
  bool pkg_installed = resolve_installed_pkg_game(title_id, NULL, &entry);
  if (pkg_installed_out) *pkg_installed_out = pkg_installed;
  return installed || pkg_installed;
}


bool package_base_queued_locked(const char *title_id) {
  if (g_storage_job.operation == GAME_STORAGE_INSTALL &&
      (!strcmp(g_storage_job.source_type, "pkg") || !strcmp(g_storage_job.source_type, "stream")) &&
      storage_job_is_active(g_storage_job.state) &&
      g_storage_job.pkg_current_kind == PKG_KIND_BASE &&
      !strcmp(g_storage_job.title_id, title_id) && !g_storage_job.cancel_requested)
    return true;
  for (size_t i = 0; i < g_storage_job.pkg_queue_count; ++i)
    if (g_storage_job.pkg_queue[i].pkg_kind == PKG_KIND_BASE &&
        !strcmp(g_storage_job.pkg_queue[i].title_id, title_id)) return true;
  return false;
}


static bool same_package(const sm_pkg_info_t *a, const sm_pkg_info_t *b) {
  return !strcmp(a->path, b->path) ||
      (a->pkg_kind == b->pkg_kind && !strcmp(a->content_id, b->content_id) &&
       !strcmp(a->app_ver, b->app_ver));
}


static int enqueue_package_locked(const sm_pkg_info_t *info, bool installed) {
  if (info->pkg_kind == PKG_KIND_BASE && installed && !sm_pkg_is_media_remaster(info)) return EALREADY;
  if (info->pkg_kind != PKG_KIND_BASE && !installed &&
      !package_base_queued_locked(info->title_id)) return ENOENT;
  if (g_storage_job.operation == GAME_STORAGE_INSTALL && storage_job_is_active(g_storage_job.state) &&
      !strcmp(g_storage_job.source, info->path)) return EEXIST;
  for (size_t i = 0; i < g_storage_job.pkg_queue_count; ++i)
    if (same_package(&g_storage_job.pkg_queue[i], info)) return EEXIST;
  if (g_storage_job.pkg_queue_count == SM_PKG_QUEUE_MAX) return ENOSPC;
  g_storage_job.pkg_queue[g_storage_job.pkg_queue_count++] = *info;
  if (g_storage_job.pkg_queue_running) ++g_storage_job.pkg_queue_total;
  return 0;
}


static int compare_folder_packages(const void *left, const void *right) {
  const sm_pkg_info_t *a = left, *b = right;
  // PKG_KIND_BASE, PKG_KIND_PATCH, PKG_KIND_DLC in dependency order.
  if (a->pkg_kind != b->pkg_kind) return (int)a->pkg_kind - (int)b->pkg_kind;
  int result = strcmp(a->title_id, b->title_id);
  if (!result) result = strcmp(a->app_ver, b->app_ver);
  return result ? result : strcmp(a->path, b->path);
}


// Build the complete batch outside the storage lock. No browser pagination
// or partial queue changes if the directory is unreadable or over capacity.
static int collect_folder_packages(const char *folder, package_batch_t *batch) {
  DIR *directory = opendir(folder);
  if (!directory) return errno ? errno : EIO;
  int status = 0;
  bool installed = false;
  for (;;) {
    if (api_listener_stop_requested(NULL) || runtime_sleep_mode_active()) {
      status = ECANCELED;
      break;
    }
    errno = 0;
    struct dirent *entry = readdir(directory);
    if (!entry) {
#ifdef SM_VFS_ENABLED
      status = sm_vfs_dir_error(directory);
#else
      status = errno;
#endif
      break;
    }
    size_t n = strlen(entry->d_name);
    if (entry->d_name[0] == '.' || n < 5 || strcasecmp(entry->d_name + n - 4, ".pkg")) continue;
    char path[MAX_PATH];
    int length = snprintf(path, sizeof(path), "%s/%s", folder, entry->d_name);
    if (length < 0 || (size_t)length >= sizeof(path)) { status = ENAMETOOLONG; break; }
    struct stat st;
    if (lstat(path, &st) != 0) { status = errno ? errno : EIO; break; }
    sm_pkg_info_t info;
    if (!S_ISREG(st.st_mode) || sm_pkg_is_installed_content_path(path) ||
        !sm_pkg_parse_file(path, &st, &info)) continue;
    if (info.pkg_kind == PKG_KIND_BASE && package_base_installed(info.title_id, NULL)) {
      installed = true;
      continue;
    }
    size_t i = 0;
    while (i < batch->count && !same_package(&batch->entries[i], &info)) ++i;
    if (i < batch->count) continue;
    if (batch->count == SM_PKG_QUEUE_MAX) { status = ENOSPC; break; }
    batch->entries[batch->count++] = info;
  }
  closedir(directory);
  if (status) return status;
  if (!batch->count) return installed ? EALREADY : EINVAL;
  qsort(batch->entries, batch->count, sizeof(batch->entries[0]), compare_folder_packages);
  size_t bases = 0;
  while (bases < batch->count && batch->entries[bases].pkg_kind == PKG_KIND_BASE) {
    if (bases && !strcmp(batch->entries[bases - 1].title_id, batch->entries[bases].title_id))
      return EEXIST;
    ++bases;
  }
  for (size_t i = bases; i < batch->count; ++i) {
    const char *title = batch->entries[i].title_id;
    size_t j = 0;
    while (j < bases && strcmp(batch->entries[j].title_id, title)) ++j;
    if (j == bases && !package_base_installed(title, NULL)) return ENOENT;
  }
  return 0;
}


static int clear_package_queue_locked(bool only_if_idle) {
  if (only_if_idle && (!g_storage_job.accepting || storage_job_is_active(g_storage_job.state) || g_storage_job.pkg_queue_running))
    return EBUSY;
  size_t keep = g_storage_job.pkg_queue_running ? 1 : 0;
  if (g_storage_job.pkg_queue_running) g_storage_job.pkg_queue_total -= g_storage_job.pkg_queue_count - keep;
  g_storage_job.pkg_queue_count = keep;
  return 0;
}


static bool prepare_next_package_locked(void) {
  if (!g_storage_job.pkg_queue_count) return false;
  const sm_pkg_info_t *next = &g_storage_job.pkg_queue[0];
  strlcpy(g_storage_job.source, next->path, sizeof(g_storage_job.source));
  strlcpy(g_storage_job.title_id, next->title_id, sizeof(g_storage_job.title_id));
  strlcpy(g_storage_job.title_name, next->title_name, sizeof(g_storage_job.title_name));
  g_storage_job.pkg_current_kind = next->pkg_kind;
  g_storage_job.total_bytes = next->source_size;
  g_storage_job.processed_bytes = g_storage_job.processed_files = 0;
  g_storage_job.transfer_started_us = g_storage_job.transfer_finished_us = 0;
  g_storage_job.pkg_speed = g_storage_job.pkg_sample_us = 0;
  g_storage_job.native_status = 0;
  g_storage_job.state = STORAGE_JOB_PREPARING;
  return true;
}


typedef struct {
  uint64_t id, bytes, activity_us, source_check_us;
  uint64_t sample_us, sample_bytes, sample_total;
  bool native_progress;
  sm_pkg_server_t *server;
  sm_pkg_stream_t *stream;
  const sm_pkg_info_t *expected;
  int failure;
} pkg_job_context_t;


static void publish_package_progress(pkg_job_context_t *ctx, uint64_t total,
                                     uint64_t bytes, uint64_t now) {
  if (!total || total > INT64_MAX) return;
  if (bytes > total) bytes = total;
  // Native counters can briefly reset during delta promotion. Keep the last
  // usable display sample, not a false 0%.
  if (ctx->sample_bytes && (!bytes || (ctx->sample_total == total &&
                                      bytes < ctx->sample_bytes))) {
    pthread_mutex_lock(&g_storage_job.mutex);
    if (g_storage_job.id == ctx->id) {
      g_storage_job.pkg_speed = 0;
      g_storage_job.pkg_sample_us = now;
    }
    pthread_mutex_unlock(&g_storage_job.mutex);
    return;
  }
  uint64_t speed = 0;
  bool sample = ctx->sample_us && ctx->sample_total == total &&
                bytes >= ctx->sample_bytes && now > ctx->sample_us;
  if (sample && now - ctx->sample_us < 1000000) return;
  if (sample) {
    double rate = (double)(bytes - ctx->sample_bytes) * 1000000.0 / (double)(now - ctx->sample_us);
    speed = rate >= (double)INT64_MAX ? INT64_MAX : (uint64_t)rate;
  }
  if (sample && bytes > ctx->sample_bytes) ctx->activity_us = now;
  ctx->sample_us = now;
  ctx->sample_bytes = bytes;
  ctx->sample_total = total;
  pthread_mutex_lock(&g_storage_job.mutex);
  if (g_storage_job.id == ctx->id) {
    g_storage_job.total_bytes = total;
    g_storage_job.processed_bytes = bytes;
    g_storage_job.pkg_speed = speed;
    g_storage_job.pkg_sample_us = now;
  }
  pthread_mutex_unlock(&g_storage_job.mutex);
}


static bool package_install_cancelled(void *opaque) {
  pkg_job_context_t *ctx = opaque;
  uint64_t now = monotonic_time_us();
  if (ctx->stream) {
    int status = sm_pkg_stream_status(ctx->stream);
    if (status && status != ECANCELED) ctx->failure = status;
  }
  if (ctx->expected && now >= ctx->source_check_us) {
    ctx->source_check_us = now + 1000000;
    struct stat st;
    bool matches=ctx->server ? sm_pkg_server_source_matches(ctx->server,ctx->expected) :
        lstat(ctx->expected->path,&st) == 0 && sm_pkg_source_matches(ctx->expected,&st);
    if (!matches)
      ctx->failure = ESTALE;
  }
  if (ctx->server) {
    if (!sm_pkg_server_running(ctx->server) && !ctx->failure) ctx->failure = EIO;
    uint64_t bytes = sm_pkg_server_bytes_served(ctx->server);
    if (bytes > ctx->bytes) {
      ctx->bytes = bytes;
      ctx->activity_us = now;
    }
    uint64_t request_time = sm_pkg_server_last_request_us(ctx->server);
    if (request_time > ctx->activity_us) ctx->activity_us = request_time;
  }
  if (now > ctx->activity_us && now - ctx->activity_us > 900ull * 1000000ull) ctx->failure = ETIMEDOUT;
  bool cancelled = storage_job_cancelled((void *)(uintptr_t)ctx->id) || should_stop_requested() || runtime_sleep_mode_active();
  if ((cancelled || ctx->failure) && ctx->stream) sm_pkg_stream_stop(ctx->stream);
  return cancelled || ctx->failure;
}


static int wait_for_package_poll(pkg_job_context_t *ctx) {
  for (int i = 0; i < 10; ++i) {
    if (package_install_cancelled(ctx))
      return ctx->failure ? ctx->failure : ECANCELED;
    usleep(100000);
  }
  return 0;
}


typedef struct {
  atomic_bool done;
  int result;
  sm_pkg_native_metadata_t metadata;
  sm_pkg_native_info_t info;
  struct {
    sm_pkg_native_playgo_t playgo;
    char uri[3072];
  } *buffers;
} pkg_submit_t;


static void *submit_native_package(void *opaque) {
  pkg_submit_t *submission = opaque;
  submission->result = sceAppInstUtilInstallByPackage(
      &submission->metadata, &submission->info, &submission->buffers->playgo);
  atomic_store(&submission->done, true);
  return NULL;
}


typedef struct {
  struct stat file;
  int status;
} pkg_result_snapshot_t;


static void snapshot_package_result(const char *title_id,
                                    pkg_result_snapshot_t result[2], char paths[2][MAX_PATH]) {
  memset(result, 0, sizeof(*result) * 2);
  memset(paths, 0, MAX_PATH * 2);
  sm_game_cache_snapshot_entry_t base;
  if (resolve_installed_pkg_game(title_id, NULL, &base))
    strlcpy(paths[0], base.path, MAX_PATH);
  else
    result[0].status = errno ? errno : EIO;
  result[1].status = resolve_game_patch_file(title_id, paths[1]);
  for (size_t i = 0; i < 2; ++i) {
    if (result[i].status) continue;
    if (lstat(paths[i], &result[i].file) != 0) result[i].status = errno ? errno : EIO;
    else if (!S_ISREG(result[i].file.st_mode) || result[i].file.st_size <= 0) result[i].status = EINVAL;
  }
}


static bool package_patch_result_installed(const sm_pkg_info_t *source,
                                           const pkg_result_snapshot_t before[2]) {
  pkg_result_snapshot_t current[2];
  char paths[2][MAX_PATH];
  snapshot_package_result(source->title_id, current, paths);
  for (size_t i = 0; i < 2; ++i) {
    if (current[i].status || (before[i].status && before[i].status != ENOENT && before[i].status != ENOTDIR)) continue;
    // Skip unchanged files before opening/parsing their package metadata.
    const struct stat *old = &before[i].file;
    sm_pkg_info_t installed = {
      .source_size = (uint64_t)old->st_size, .source_device = (uint64_t)old->st_dev,
      .source_inode = (uint64_t)old->st_ino, .source_ctime = (uint64_t)old->st_ctime,
      .source_mtime = old->st_mtime, .source_mtime_ns = (uint32_t)old->st_mtim.tv_nsec,
      .source_ctime_ns = (uint32_t)old->st_ctim.tv_nsec,
    };
    if (!before[i].status && sm_pkg_source_matches(&installed, &current[i].file)) continue;
    if (!sm_pkg_parse_file(paths[i], NULL, &installed) ||
        !sm_pkg_source_matches(&installed, &current[i].file) ||
        (installed.pkg_kind != PKG_KIND_BASE && installed.pkg_kind != PKG_KIND_PATCH) ||
        strcmp(installed.title_id, source->title_id) || strcmp(installed.content_id, source->content_id) ||
        (source->app_ver[0] && strcmp(installed.app_ver, source->app_ver))) continue;
    struct stat stable;
    if (lstat(paths[i], &stable) == 0 && sm_pkg_source_matches(&installed, &stable)) return true;
  }
  return false;
}


static int prepare_package_uri(pkg_job_context_t *ctx, const char *source,
                               const char *resolved, uint64_t size, const char *token,
                               uint16_t port, char *uri, size_t capacity) {
  // AppInstUtil accepts local files directly for bases, patches and DLC.
  if (!ctx->stream && !sm_smb_path(resolved)) {
    const char *prefix = path_matches_root_or_child(resolved, "/data") ? "/user" : "";
    int length = snprintf(uri, capacity, "%s%s", prefix, resolved);
    return length < 0 || (size_t)length >= capacity ? ENAMETOOLONG : 0;
  }

  if (!ctx->server) {
    int status = ctx->stream
        ? sm_pkg_server_start_reader(&ctx->server, source, size, sm_pkg_stream_read,
                                     ctx->stream, token, &port)
        : sm_pkg_server_start(&ctx->server, resolved, token, &port);
    if (status) return status;
  }
  int length = snprintf(uri, capacity, "http://%s:%u/%s/",
                        sm_pkg_server_host(ctx->server), port, token);
  if (length < 0 || (size_t)length >= capacity)
    return ENAMETOOLONG;
  const char *name = strrchr(source, '/');
  name = name ? name + 1 : source;
  static const char hex[] = "0123456789ABCDEF";
  size_t used = (size_t)length;
  for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
    bool plain = isalnum(*p) || *p == '.' || *p == '-' || *p == '_';
    if (capacity - used <= (plain ? 1u : 3u))
      return ENAMETOOLONG;
    if (plain) {
      uri[used++] = *p;
    } else {
      uri[used++] = '%';
      uri[used++] = hex[*p >> 4];
      uri[used++] = hex[*p & 15];
    }
  }
  uri[used] = '\0';
  return 0;
}


static void *package_install_thread(void *opaque) {
  uint64_t id = (uint64_t)(uintptr_t)opaque;
  bool scanner = false, shellcore = false;
  bool installed_any = false;
  for (;;) {
    char source[MAX_PATH], resolved[MAX_PATH], token[33];
    uint64_t size;
    pkg_job_context_t ctx = {.id = id, .activity_us = monotonic_time_us()};
    pthread_mutex_lock(&g_storage_job.mutex);
    strlcpy(source, g_storage_job.source, sizeof(source));
    strlcpy(token, g_storage_job.stream_token, sizeof(token));
    size = g_storage_job.total_bytes;
    ctx.stream = g_storage_job.pkg_stream;
    ctx.server = g_storage_job.pkg_server;
    uint16_t port = g_storage_job.pkg_server_port;
    pthread_mutex_unlock(&g_storage_job.mutex);
    int status = 0;
    int native_result = 0;
    sm_pkg_native_status_t native_status = {0};
    sm_pkg_native_status_t previous_general = {0};
    bool general_snapshot = false, replacement_observed = false;
    uint64_t patch_completed_total = 0;
    pkg_result_snapshot_t previous_result[2] = {0};
    pkg_submit_t submission = {0};
    atomic_init(&submission.done, false);
    bool submitted = false;
    pthread_t submitter;
    const char *phase = "prepare";
    const char *error = runtime_mutation_block_reason();
    if (error) status = EBUSY;
    if (!status && package_install_cancelled(&ctx)) status = ECANCELED;
    if (!status && !scanner) {
      // Each browser file has its own job. Let the preceding file's requested
      // scan finish before submitting the next native install.
      uint64_t deadline = 0;
      while (!(scanner = sm_scanner_try_begin_external_mutation())) {
        uint64_t now = monotonic_time_us();
        if (!ctx.stream || (deadline && now >= deadline)) {
          status = EBUSY;
          error = "scanner_busy";
          break;
        }
        if (!now) { status = EIO; break; }
        if (!deadline) deadline = now + SM_API_PKG_START_TIMEOUT_US;
        status = wait_for_package_poll(&ctx);
        if (status) break;
      }
      if (!status) {
        error = runtime_mutation_block_reason();
        if (error) status = EBUSY;
      }
    }
    if (!status && !shellcore && !(shellcore = sm_shellcore_try_begin_external_mutation())) { status = EBUSY; error = "runtime_busy"; }
    sm_pkg_info_t info = {0};
    if (!status) {
      if (ctx.stream) {
        errno = 0;
        if (!sm_pkg_parse_stream(source, size, sm_pkg_stream_read, ctx.stream, &info)) status = errno ? errno : EINVAL;
      } else {
        status = resolve_package_path(source, resolved, false);
        if (!status && !sm_pkg_parse_file(resolved, NULL, &info)) status = EINVAL;
      }
    }
    if (!status) {
      bool pkg_installed;
      bool base = package_base_installed(info.title_id, &pkg_installed);
      if (info.pkg_kind == PKG_KIND_BASE && pkg_installed) {
        // Full media remasters install standalone, but ShellCore treats them
        // as patch tasks when a native base is already present.
        if (sm_pkg_is_media_remaster(&info)) info.pkg_kind = PKG_KIND_PATCH;
        else { status = EEXIST; error = "pkg_already_installed"; }
      }
      else if (info.pkg_kind != PKG_KIND_BASE && !base) status = ENOENT;
    }
    if (!status && sm_shellcore_title_is_protected(info.title_id)) { status = EBUSY; error = "game_active"; }
    if (!status) {
      pthread_mutex_lock(&g_storage_job.mutex);
      strlcpy(g_storage_job.title_id, info.title_id, sizeof(g_storage_job.title_id));
      strlcpy(g_storage_job.title_name, info.title_name, sizeof(g_storage_job.title_name));
      g_storage_job.pkg_current_kind = info.pkg_kind;
      g_storage_job.total_bytes = info.source_size;
      g_storage_job.total_files = 1;
      g_storage_job.state = STORAGE_JOB_INSTALLING;
      g_storage_job.transfer_started_us = monotonic_time_us();
      pthread_mutex_unlock(&g_storage_job.mutex);
      // Both buffers must remain live until the native submission has joined.
      submission.buffers = calloc(1, sizeof(*submission.buffers));
      status = submission.buffers
          ? prepare_package_uri(&ctx, source, resolved, size, token, port,
                                submission.buffers->uri, sizeof(submission.buffers->uri))
          : ENOMEM;
      if (!ctx.stream) ctx.expected = &info;
    }
    if (!status && package_install_cancelled(&ctx)) status = ctx.failure ? ctx.failure : ECANCELED;
    if (!status) {
      phase = "submit";
      if (info.pkg_kind != PKG_KIND_BASE) {
        int result = sceAppInstUtilGetInstallStatus(info.content_id, &previous_general);
        previous_general.status[sizeof(previous_general.status) - 1] = 0;
        general_snapshot = !result && !previous_general.error.code &&
            (!strcmp(previous_general.status, "playable") || !strcmp(previous_general.status, "completed"));
      }
      if (info.pkg_kind == PKG_KIND_PATCH) {
        char paths[2][MAX_PATH];
        snapshot_package_result(info.title_id, previous_result, paths);
      }
      // Local updates have no HTTP reader to interrupt. Close cancellation
      // atomically before submission, since CancelInstall can remove the base.
      if (!ctx.server && info.pkg_kind != PKG_KIND_BASE) {
        pthread_mutex_lock(&g_storage_job.mutex);
        if (g_storage_job.id != id || g_storage_job.cancel_requested || !g_storage_job.accepting)
          status = ECANCELED;
        else
          g_storage_job.state = STORAGE_JOB_INSTALLING_LOCAL_UPDATE;
        pthread_mutex_unlock(&g_storage_job.mutex);
      }
    }
    if (!status) {
      submission.metadata.uri = submission.buffers->uri;
      submission.metadata.ex_uri = submission.metadata.scenario = submission.metadata.content_id = submission.metadata.icon = "";
      submission.metadata.name = info.title_name;
      status = sm_thread_create(&submitter, false, submit_native_package,
                                &submission);
      submitted = status == 0;
    }
    while (!status && !atomic_load(&submission.done)) {
      if (package_install_cancelled(&ctx)) status = ctx.failure ? ctx.failure : ECANCELED;
      else usleep(100000);
    }
    if (!status) {
      native_result = submission.result;
      if (native_result) status = EIO;
      submission.info.content_id[sizeof(submission.info.content_id) - 1] = 0;
      if (!status && !submission.info.content_id[0]) status = EPROTO;
      if (!status && strcmp(submission.info.content_id, info.content_id)) status = EPROTO;
      if (!status && (submission.info.type < SM_PKG_NATIVE_BASE ||
                      submission.info.type > SM_PKG_NATIVE_PATCH)) status = EPROTO;
      if (!status)
        log_debug("  [PKG] native task accepted: job=%llu title=%s kind=%u type=%d platform=%d content_id=%s",
                  (unsigned long long)id, info.title_id, (unsigned)info.pkg_kind,
                  submission.info.type, submission.info.platform, submission.info.content_id);
    }
    uint64_t task_start_deadline_us = 0;
    if (!status) {
      phase = "poll";
      uint64_t now = monotonic_time_us();
      if (!now) status = EIO;
      else task_start_deadline_us = now + SM_API_PKG_START_TIMEOUT_US;
    }
    while (!status) {
      if (package_install_cancelled(&ctx)) { status = ctx.failure ? ctx.failure : ECANCELED; break; }
      phase = "poll";
      memset(&native_status, 0, sizeof(native_status));
      // Follow the task actually submitted by AppInstUtil, including delta-PKGs,
      // instead of assuming its type from the source parser's category.
      // True patch tasks must not read the already playable base's status.
      native_result = submission.info.type == SM_PKG_NATIVE_PATCH
          ? sceAppInstUtilGetPatchInstallStatus(submission.info.content_id, &native_status)
          : sceAppInstUtilGetInstallStatus(submission.info.content_id, &native_status);
      native_status.status[sizeof(native_status.status) - 1] = 0;
      if (native_result || native_status.error.code || !strcmp(native_status.status, "error")) { status = EIO; break; }
      if (!native_status.status[0]) { status = EPROTO; break; }
      int installed = 0;
      if (submission.info.type == SM_PKG_NATIVE_ADDCONT &&
          (!strcmp(native_status.status, "none") || !strcmp(native_status.status, "completed") ||
           !strcmp(native_status.status, "playable"))) {
        phase = "poll_addcont";
        native_result = sceAppInstUtilGetAddcontInstalledStatus(submission.info.content_id, &installed);
        // A new DLC need not have an installed-content record yet. Keep its
        // source alive and follow the install task until promotion is confirmed.
        if (native_result == SM_PKG_NATIVE_CONTENT_NOT_FOUND) {
          installed = 0;
          native_result = 0;
        }
        if (native_result) { status = EIO; break; }
        phase = "poll";
      }
      if (!strcmp(native_status.status, "none")) {
        // Entitlement-only DLC can have no general download record.
        if (submission.info.type == SM_PKG_NATIVE_ADDCONT && installed == SM_PKG_ADDCONT_INSTALLED) break;
        if (submission.info.type == SM_PKG_NATIVE_PATCH && patch_completed_total) {
          sm_pkg_native_status_t general = {0};
          native_result = sceAppInstUtilGetInstallStatus(submission.info.content_id, &general);
          general.status[sizeof(general.status) - 1] = 0;
          if (native_result || general.error.code || !strcmp(general.status, "error")) {
            native_status = general; status = EIO; break;
          }
          bool ready = !strcmp(general.status, "playable") || !strcmp(general.status, "completed");
          if (ready && (!general.copy_only || general.local_copy_percent >= 100) &&
              package_patch_result_installed(&info, previous_result)) {
            log_debug("  [PKG] patch completion verified after task retirement: job=%llu title=%s",
                      (unsigned long long)id, info.title_id);
            break;
          }
        }
        phase = "wait_task";
        // A missing record is not a native I/O failure. Keep the source alive
        // for one bounded visibility gap without resubmitting the package.
        uint64_t now = monotonic_time_us();
        if (!now) { status = EIO; break; }
        if (!task_start_deadline_us) task_start_deadline_us = now + SM_API_PKG_START_TIMEOUT_US;
        if (now >= task_start_deadline_us) { status = ETIMEDOUT; break; }
        status = wait_for_package_poll(&ctx);
        continue;
      }
      if (info.pkg_kind != PKG_KIND_BASE && submission.info.type == SM_PKG_NATIVE_BASE &&
          !replacement_observed) {
        // An unchanged terminal result can still describe the previous base.
        // Observe the replacement before allowing that shared record to finish it.
        bool terminal = !strcmp(native_status.status, "playable") || !strcmp(native_status.status, "completed");
        replacement_observed = !terminal || (general_snapshot &&
            (native_status.total != previous_general.total ||
             native_status.downloaded != previous_general.downloaded ||
             memcmp(native_status.patch_version, previous_general.patch_version, sizeof(native_status.patch_version))));
        if (!replacement_observed) {
          phase = "wait_task";
          uint64_t now = monotonic_time_us();
          if (!now) { status = EIO; break; }
          if (now >= task_start_deadline_us) { status = ETIMEDOUT; break; }
          status = wait_for_package_poll(&ctx);
          continue;
        }
      }
      if (submission.info.type == SM_PKG_NATIVE_PATCH && native_status.total > 0 &&
          native_status.total <= INT64_MAX) {
        if (native_status.downloaded >= native_status.total) patch_completed_total = native_status.total;
        else if (patch_completed_total != native_status.total) patch_completed_total = 0;
      }
      if (native_status.total > 0 && native_status.total <= INT64_MAX) {
        ctx.native_progress = true;
        publish_package_progress(&ctx, native_status.total, native_status.downloaded, monotonic_time_us());
      }
      // PlayGo can omit padding/unused ranges. HTTP coverage is not installed size.
      bool copied = !native_status.copy_only || native_status.local_copy_percent >= 100;
      bool downloaded = native_status.total > 0 && native_status.total <= INT64_MAX
          ? native_status.downloaded >= native_status.total
          : info.pkg_kind == PKG_KIND_BASE && !ctx.native_progress && ctx.server && sm_pkg_server_complete(ctx.server);
      bool completed = copied && (!strcmp(native_status.status, "completed") ||
          (!strcmp(native_status.status, "playable") && downloaded));
      // Completion can precede the installed DLC record. Reuse the bounded
      // visibility window, without limiting a transfer or local copy in progress.
      if (completed && submission.info.type == SM_PKG_NATIVE_ADDCONT && installed != SM_PKG_ADDCONT_INSTALLED) {
        phase = "wait_addcont";
        uint64_t now = monotonic_time_us();
        if (!now) { status = EIO; break; }
        if (!task_start_deadline_us) task_start_deadline_us = now + SM_API_PKG_START_TIMEOUT_US;
        if (now >= task_start_deadline_us) { status = ETIMEDOUT; break; }
      } else task_start_deadline_us = 0;
      // An installed DLC must not complete its replacement while transferring.
      if (submission.info.type == SM_PKG_NATIVE_ADDCONT) completed = completed && installed == SM_PKG_ADDCONT_INSTALLED;
      if (completed) break;
      status = wait_for_package_poll(&ctx);
    }
    // A confirmed native completion wins over a late stop/source disconnect.
    // Otherwise CancelInstall could remove the base that just finished.
    if (status && package_install_cancelled(&ctx)) status = ctx.failure ? ctx.failure : ECANCELED;
    if (status && !error) {
      if (status == EINVAL) error = "pkg_invalid";
      else if (status == ENOENT && info.title_id[0] && info.pkg_kind != PKG_KIND_BASE) error = "pkg_base_missing";
      else if (status == ESTALE) error = "pkg_source_changed";
      else if (ctx.stream && (ctx.failure == ETIMEDOUT || ctx.failure == ECONNRESET ||
                              ctx.failure == EPIPE || ctx.failure == EPROTO)) error = "pkg_stream_lost";
    }
    if (status && status != ECANCELED) {
      // The submission thread may still be filling its output during abort.
      int task_type = -1, task_platform = -1;
      if (atomic_load(&submission.done)) {
        task_type = submission.info.type;
        task_platform = submission.info.platform;
      }
      log_debug("  [PKG] install failure detail: job=%llu title=%s kind=%u phase=%s "
                "source=%s status=%d source_error=%d native=0x%08X "
                "state='%.16s' error=0x%08X type='%.9s' detail='%.160s' "
                "downloaded=%llu total=%llu served=%llu copy_only=%u copy_percent=%d task_type=%d platform=%d "
                "last_downloaded=%llu last_total=%llu source_size=%llu",
                (unsigned long long)id, info.title_id, (unsigned)info.pkg_kind, phase,
                source, status, ctx.failure, (unsigned)native_result,
                native_status.status, (unsigned)native_status.error.code,
                native_status.error.type, native_status.error.description,
                (unsigned long long)native_status.downloaded,
                (unsigned long long)native_status.total,
                (unsigned long long)ctx.bytes, (unsigned)native_status.copy_only,
                native_status.local_copy_percent, task_type, task_platform,
                (unsigned long long)ctx.sample_bytes, (unsigned long long)ctx.sample_total,
                (unsigned long long)info.source_size);
    }
    if (ctx.stream) sm_pkg_stream_stop(ctx.stream);
    // Close streamed sources and cancel native work before joining submission.
    sm_pkg_server_stop(ctx.server);
    // CancelInstall addresses the base application, not an individual patch or
    // DLC task sharing its content ID. Never use it to clean up an update.
    bool submission_done = atomic_load(&submission.done);
    bool cancel_base = !submission_done || (!submission.result && submission.info.type == SM_PKG_NATIVE_BASE &&
        submission.info.content_id[0] && !strcmp(submission.info.content_id, info.content_id));
    if (status && submitted && info.pkg_kind == PKG_KIND_BASE && cancel_base) {
      int cancelled = sceAppInstUtilCancelInstall(info.content_id);
      if (cancelled)
        log_debug("  [PKG] native cancel failed: job=%llu code=0x%08X", (unsigned long long)id, (unsigned)cancelled);
    }
    if (submitted) pthread_join(submitter, NULL);
    free(submission.buffers);
    if (!status) {
      installed_any = true;
      invalidate_app_db_title_cache();
    }
    pthread_mutex_lock(&g_storage_job.mutex);
    g_storage_job.native_status = native_status.error.code ? native_status.error.code : native_result;
    g_storage_job.pkg_stream = NULL;
    g_storage_job.pkg_server = NULL;
    g_storage_job.pkg_server_port = 0;
    // Keep the current entry at the head until native completion is confirmed.
    // Failed/cancelled entries remain available for an explicit restart.
    if (!status && g_storage_job.pkg_queue_running) {
      --g_storage_job.pkg_queue_count;
      memmove(g_storage_job.pkg_queue, g_storage_job.pkg_queue + 1,
          g_storage_job.pkg_queue_count * sizeof(g_storage_job.pkg_queue[0]));
      ++g_storage_job.pkg_queue_completed;
    }
    if (!status && g_storage_job.pkg_queue_running && g_storage_job.pkg_queue_count &&
        (g_storage_job.cancel_requested || !g_storage_job.accepting ||
         should_stop_requested() || runtime_sleep_mode_active())) status = ECANCELED;
    bool next = !status && g_storage_job.pkg_queue_running && prepare_next_package_locked();
    if (!next) {
      g_storage_job.stream_token[0] = 0;
      g_storage_job.pkg_queue_running = false;
    }
    pthread_mutex_unlock(&g_storage_job.mutex);
    sm_pkg_stream_release(ctx.stream);
    if (next) continue;
    if (shellcore) sm_shellcore_end_external_mutation();
    if (scanner) sm_scanner_end_external_mutation();
    bool queued = installed_any && request_scan_now("HTTP API PKG batch finished");
    log_debug("  [PKG] install finished: job=%llu title=%s status=%d native=0x%08X", (unsigned long long)id, info.title_id, status,
              (unsigned)(native_status.error.code ? native_status.error.code : native_result));
    finish_storage_job(id, status, queued, error);
    return NULL;
  }
}


void handle_package_install(struct MHD_Connection *connection, struct json_object *request,
                                   bool streaming, bool from_queue, const package_batch_t *batch) {
  const sm_config_options_t cfg = sm_config_options();
  char source[MAX_PATH];
  const char *path = batch ? batch->entries[0].path : package_string(request, streaming ? "name" : "path");
  uint64_t size = 0;
  int status = 0;
  sm_pkg_info_t info = {0};
  const char *error = runtime_mutation_block_reason();
  if (error) { send_operation_error_response(connection, EBUSY, error); return; }
  if (streaming) {
    struct json_object *value;
    if (!path || strchr(path, '/') || strchr(path, '\\') || strlen(path) >= MAX_TITLE_NAME || strlen(path) < 5 ||
        strcasecmp(path + strlen(path) - 4, ".pkg") || !json_object_object_get_ex(request, "size", &value) ||
        !json_object_is_type(value, json_type_int) || json_object_get_int64(value) <= 0) status = EINVAL;
    else { size = (uint64_t)json_object_get_int64(value); strlcpy(source, path, sizeof(source)); }
  } else {
    status = resolve_package_path(path, source, false);
    if (!status && !sm_pkg_parse_file(source, NULL, &info)) status = EINVAL;
    size = info.source_size;
  }
  if (status) { send_error_response(connection, operation_http_status(status), status, strerror(status)); return; }
  bool pkg_installed = false;
  bool base = !streaming && package_base_installed(info.title_id, &pkg_installed);
  if (!streaming && !base && info.pkg_kind != PKG_KIND_BASE) {
    send_operation_error_response(connection, ENOENT, "pkg_base_missing"); return;
  }
  if (!streaming && pkg_installed && info.pkg_kind == PKG_KIND_BASE && !sm_pkg_is_media_remaster(&info)) {
    send_operation_error_response(connection, EEXIST, "pkg_already_installed"); return;
  }
  pthread_mutex_lock(&g_storage_job.mutex);
  if (!g_storage_job.accepting || storage_job_is_active(g_storage_job.state)) {
    pthread_mutex_unlock(&g_storage_job.mutex);
    send_operation_error_response(connection, EBUSY, "storage_busy"); return;
  }
  if (batch) {
    if (g_storage_job.pkg_queue_count || g_storage_job.pkg_queue_running) {
      pthread_mutex_unlock(&g_storage_job.mutex);
      send_operation_error_response(connection, EBUSY, "storage_busy"); return;
    }
    memcpy(g_storage_job.pkg_queue, batch->entries, batch->count * sizeof(batch->entries[0]));
    g_storage_job.pkg_queue_count = batch->count;
  } else if (from_queue && (!g_storage_job.pkg_queue_count || strcmp(g_storage_job.pkg_queue[0].path, source))) {
    pthread_mutex_unlock(&g_storage_job.mutex);
    send_operation_error_response(connection, EBUSY, "storage_busy"); return;
  }
  if (!streaming && !from_queue) {
    for (size_t i = 0; i < g_storage_job.pkg_queue_count; ++i) {
      if (strcmp(g_storage_job.pkg_queue[i].path, source)) continue;
      pthread_mutex_unlock(&g_storage_job.mutex);
      send_operation_error_response(connection, EEXIST, "pkg_queued"); return;
    }
  }
  sm_pkg_stream_t *stream = streaming ? sm_pkg_stream_create(size) : NULL;
  if (streaming && !stream) { pthread_mutex_unlock(&g_storage_job.mutex); send_out_of_memory_response(connection); return; }
  uint64_t id = ++g_storage_job.next_id;
  if (!id) id = ++g_storage_job.next_id;
  g_storage_job.id = id;
  g_storage_job.operation = GAME_STORAGE_INSTALL;
  g_storage_job.state = STORAGE_JOB_PREPARING;
  g_storage_job.cancel_requested = g_storage_job.delete_source = false;
  g_storage_job.total_bytes = size;
  g_storage_job.processed_bytes = g_storage_job.processed_files = 0;
  g_storage_job.total_files = 1;
  g_storage_job.started_us = monotonic_time_us();
  g_storage_job.transfer_started_us = g_storage_job.transfer_finished_us = g_storage_job.finished_us = 0;
  g_storage_job.affected_titles = 0;
  g_storage_job.result_status = g_storage_job.native_status = 0;
  g_storage_job.pkg_speed = g_storage_job.pkg_sample_us = 0;
  g_storage_job.result_error_reason[0] = 0;
  memset(&g_storage_job.usb_blocker, 0, sizeof(g_storage_job.usb_blocker));
  g_storage_job.scan_queued = false;
  strlcpy(g_storage_job.title_id, info.title_id, sizeof(g_storage_job.title_id));
  strlcpy(g_storage_job.title_name, streaming ? source : info.title_name, sizeof(g_storage_job.title_name));
  strlcpy(g_storage_job.source_type, streaming ? "stream" : "pkg", sizeof(g_storage_job.source_type));
  strlcpy(g_storage_job.source, source, sizeof(g_storage_job.source));
  g_storage_job.pkg_current_kind = info.pkg_kind;
  g_storage_job.pkg_queue_running = from_queue;
  if (from_queue) {
    g_storage_job.pkg_queue_completed = 0;
    g_storage_job.pkg_queue_total = g_storage_job.pkg_queue_count;
    (void)prepare_next_package_locked();
  }
  g_storage_job.runtime_source[0] = g_storage_job.destination[0] = 0;
  g_storage_job.pkg_stream = stream;
  g_storage_job.pkg_server = NULL;
  g_storage_job.pkg_server_port = 0;
  unsigned char random[16];
  arc4random_buf(random, sizeof(random));
  for (size_t i = 0; i < sizeof(random); ++i) snprintf(g_storage_job.stream_token + i * 2, 3, "%02x", random[i]);
  char token[33]; strlcpy(token, g_storage_job.stream_token, sizeof(token));
  uint16_t stream_port = 0;
  if (streaming) {
    status = sm_pkg_server_start_browser(&g_storage_job.pkg_server, source, size, stream,
        cfg.api_bind_address, token, &stream_port);
    g_storage_job.pkg_server_port = stream_port;
    if (status) {
      g_storage_job.pkg_stream = NULL;
      g_storage_job.stream_token[0] = 0;
      pthread_mutex_unlock(&g_storage_job.mutex);
      sm_pkg_stream_release(stream);
      finish_storage_job(id, status, false, NULL);
      send_error_response(connection, 500, status, strerror(status)); return;
    }
  }
  storage_job_snapshot_t accepted;
  copy_storage_job_snapshot_locked(&accepted);
  pthread_mutex_unlock(&g_storage_job.mutex);
  pthread_t thread;
  int rc = sm_thread_create(&thread, true, package_install_thread,
                            (void *)(uintptr_t)id);
  if (rc) {
    pthread_mutex_lock(&g_storage_job.mutex);
    sm_pkg_server_t *server = g_storage_job.pkg_server;
    g_storage_job.pkg_server = NULL;
    g_storage_job.pkg_server_port = 0;
    g_storage_job.pkg_stream = NULL;
    g_storage_job.stream_token[0] = 0;
    g_storage_job.pkg_queue_running = false;
    pthread_mutex_unlock(&g_storage_job.mutex);
    if (stream) sm_pkg_stream_stop(stream);
    sm_pkg_server_stop(server);
    sm_pkg_stream_release(stream);
    finish_storage_job(id, rc, false, NULL);
    send_error_response(connection, 500, rc, strerror(rc)); return;
  }
  struct json_object *response = new_status_response(0);
  if (!response || !add_storage_job_fields(response, &accepted) ||
      (streaming && (!add_json_string(response, "token", token) ||
                     !add_json_int(response, "stream_port", stream_port) ||
                     !add_json_int(response, "chunk_bytes", SM_PKG_STREAM_CHUNK)))) {
    if (response) json_object_put(response);
    send_out_of_memory_response(connection); return;
  }
  send_json_object(connection, 202, response); json_object_put(response);
}


void handle_package_queue(struct MHD_Connection *connection, struct json_object *request) {
  const char *action = package_string(request, "action");
  if (!action) action = "status";
  bool only_if_idle;
  if (!get_optional_bool(request, "only_if_idle", false, &only_if_idle)) {
    send_error_response(connection, 400, EINVAL, "only_if_idle must be a boolean"); return;
  }
  const char *path = package_string(request, "path");
  if (!strcmp(action, "start_folder")) {
    char folder[MAX_PATH];
    int status = resolve_package_path(path, folder, true);
    if (status) {
      send_error_response(connection, operation_http_status(status), status, strerror(status)); return;
    }
    package_batch_t *batch = calloc(1, sizeof(*batch));
    if (!batch) { send_out_of_memory_response(connection); return; }
    status = collect_folder_packages(folder, batch);
    if (!status) {
      handle_package_install(connection, request, false, true, batch);
    } else {
      const char *reason = status == ENOSPC ? "pkg_queue_full" : status == ENOENT ? "pkg_base_missing" :
          status == EALREADY ? "pkg_already_installed" : status == EEXIST ? "pkg_multiple_bases" :
          status == EINVAL ? "pkg_invalid" : NULL;
      if (reason) send_operation_error_response(connection, status, reason);
      else send_error_response(connection, operation_http_status(status), status, strerror(status));
    }
    free(batch);
    return;
  }
  sm_pkg_info_t info = {0};
  bool installed = false;
  if (!strcmp(action, "add")) {
    char resolved[MAX_PATH];
    int status = resolve_package_path(path, resolved, false);
    if (!status && !sm_pkg_parse_file(resolved, NULL, &info)) status = EINVAL;
    if (status) { send_operation_error_response(connection, status, "pkg_invalid"); return; }
    bool pkg_installed;
    bool base = package_base_installed(info.title_id, &pkg_installed);
    installed = info.pkg_kind == PKG_KIND_BASE ? pkg_installed : base;
  } else if (strcmp(action, "status") && strcmp(action, "start") &&
             strcmp(action, "remove") && strcmp(action, "clear")) {
    send_error_response(connection, 400, EINVAL, "unknown queue action"); return;
  }
  pthread_mutex_lock(&g_storage_job.mutex);
  if (!strcmp(action, "start")) {
    if (!g_storage_job.pkg_queue_count || storage_job_is_active(g_storage_job.state)) {
      pthread_mutex_unlock(&g_storage_job.mutex);
      send_operation_error_response(connection, EBUSY, "storage_busy"); return;
    }
    char first[MAX_PATH];
    strlcpy(first, g_storage_job.pkg_queue[0].path, sizeof(first));
    pthread_mutex_unlock(&g_storage_job.mutex);
    struct json_object *start = json_object_new_object();
    if (!start || !add_json_string(start, "path", first)) {
      if (start) json_object_put(start);
      send_out_of_memory_response(connection); return;
    }
    handle_package_install(connection, start, false, true, NULL);
    json_object_put(start);
    return;
  }
  int status = 0;
  const char *reason = NULL;
  if (!strcmp(action, "add")) {
    if (!g_storage_job.accepting || (storage_job_is_active(g_storage_job.state) &&
        (g_storage_job.cancel_requested || (g_storage_job.operation == GAME_STORAGE_DELETE && !g_storage_job.title_id[0])))) status = EBUSY;
    else status = enqueue_package_locked(&info, installed);
    reason = status == ENOENT ? "pkg_base_missing" : status == EALREADY ? "pkg_already_installed" :
             status == EEXIST ? "pkg_queued" : status == ENOSPC ? "pkg_queue_full" : "storage_busy";
  } else if (!strcmp(action, "clear")) {
    status = clear_package_queue_locked(only_if_idle);
    if (status) reason = "storage_busy";
  } else if (!strcmp(action, "remove")) {
    size_t index = 0;
    while (index < g_storage_job.pkg_queue_count && (!path || strcmp(path, g_storage_job.pkg_queue[index].path))) ++index;
    if (index == g_storage_job.pkg_queue_count) status = ENOENT;
    else if (index == 0 && g_storage_job.pkg_queue_running) { status = EBUSY; reason = "storage_busy"; }
    else {
      sm_pkg_info_t removed = g_storage_job.pkg_queue[index];
      bool remove_dependents = removed.pkg_kind == PKG_KIND_BASE && !package_base_installed(removed.title_id, NULL);
      size_t kept = 0, count = g_storage_job.pkg_queue_count;
      for (size_t i = 0; i < count; ++i) {
        if (i == index || (remove_dependents && !(i == 0 && g_storage_job.pkg_queue_running) &&
            !strcmp(g_storage_job.pkg_queue[i].title_id, removed.title_id))) continue;
        g_storage_job.pkg_queue[kept++] = g_storage_job.pkg_queue[i];
      }
      g_storage_job.pkg_queue_count = kept;
      if (g_storage_job.pkg_queue_running) g_storage_job.pkg_queue_total -= count - kept;
    }
  }
  struct json_object *response = status ? NULL : new_status_response(0);
  struct json_object *entries = status ? NULL : json_object_new_array();
  bool ready = response && entries && add_json_bool(response, "queue_running", g_storage_job.pkg_queue_running) &&
      add_json_int(response, "queue_completed", (int64_t)g_storage_job.pkg_queue_completed) &&
      add_json_int(response, "queue_total", (int64_t)g_storage_job.pkg_queue_total);
  for (size_t i = 0; ready && i < g_storage_job.pkg_queue_count; ++i) {
    struct json_object *item = json_object_new_object();
    ready = item && add_package_info(item, &g_storage_job.pkg_queue[i]) &&
        add_package_icon_info(item, &g_storage_job.pkg_queue[i]) &&
        add_json_int(item, "size_bytes", (int64_t)g_storage_job.pkg_queue[i].source_size) &&
        add_json_string(item, "path", g_storage_job.pkg_queue[i].path) && json_object_array_add(entries, item) == 0;
    if (!ready && item) json_object_put(item);
  }
  pthread_mutex_unlock(&g_storage_job.mutex);
  if (status) { send_operation_error_response(connection, status, reason); return; }
  if (!ready) {
    if (entries) json_object_put(entries);
    if (response) json_object_put(response);
    send_out_of_memory_response(connection); return;
  }
  json_object_object_add(response, "entries", entries);
  send_json_object(connection, 200, response);
  json_object_put(response);
}


static sm_pkg_stream_t *find_package_stream(const char *token) {
  pthread_mutex_lock(&g_storage_job.mutex);
  sm_pkg_stream_t *stream = token && strlen(token) == 32 && !strcmp(token, g_storage_job.stream_token) ? g_storage_job.pkg_stream : NULL;
  if (stream) sm_pkg_stream_retain(stream);
  pthread_mutex_unlock(&g_storage_job.mutex);
  return stream;
}


void handle_package_range(struct MHD_Connection *connection, struct json_object *request) {
  unsigned client = 0;
  struct json_object *value;
  if (json_object_object_get_ex(request, "client", &value)) {
    int64_t requested = json_object_get_int64(value);
    if (!json_object_is_type(value, json_type_int) || requested < 1 || requested > SM_PKG_STREAM_CLIENTS) {
      send_error_response(connection, 400, EINVAL, "invalid stream client"); return;
    }
    client = (unsigned)requested;
  }
  sm_pkg_stream_t *stream = find_package_stream(package_string(request, "token"));
  if (!stream) { send_error_response(connection, 404, ENOENT, "stream session is unavailable"); return; }
  sm_pkg_range_t range = {0};
  int status = sm_pkg_stream_try_request(stream, client, &range);
  sm_pkg_stream_release(stream);
  if (status && status != EAGAIN) { send_error_response(connection, 410, status, "stream session ended"); return; }
  struct json_object *response = new_status_response(0);
  if (!response || !add_json_int(response, "id", (int64_t)range.id) || !add_json_int(response, "offset", (int64_t)range.offset) ||
      !add_json_int(response, "size", (int64_t)range.size)) {
    if (response) json_object_put(response);
    send_out_of_memory_response(connection); return;
  }
  send_stream_json_object(connection, response); json_object_put(response);
}


void handle_package_chunk(struct MHD_Connection *connection, const void *data, size_t size) {
  const char *token = MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, "token");
  const char *id_text = MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, "id");
  size_t id = 0;
  sm_pkg_stream_t *stream = find_package_stream(token);
  int status = !id_text || !parse_content_length(id_text, &id) || !id ? EINVAL : !stream ? ENOENT : 0;
  if (!status) status = sm_pkg_stream_reply(stream, id, data, size);
  bool available = stream != NULL;
  sm_pkg_stream_release(stream);
  if (status) {
    // The range may have been consumed after a lost browser acknowledgement.
    unsigned http_status = available && status == ENOENT ? 409 : operation_http_status(status);
    send_error_response(connection, http_status, status, strerror(status)); return;
  }
  struct json_object *response = new_status_response(0);
  if (!response) { send_out_of_memory_response(connection); return; }
  send_stream_json_object(connection, response); json_object_put(response);
}


void handle_storage_job_status(struct MHD_Connection *connection,
                                      struct json_object *request) {
  uint64_t requested_id = 0;
  if (!get_optional_job_id(request, false, &requested_id)) {
    send_error_response(connection, 400, EINVAL,
                        "job_id must be a positive integer");
    return;
  }
  storage_job_snapshot_t snapshot;
  memset(&snapshot, 0, sizeof(snapshot));
  if (!get_storage_job_snapshot(requested_id, &snapshot)) {
    send_error_response(connection, 404, ENOENT, "storage job not found");
    return;
  }
  send_storage_job_response(connection, 200, &snapshot);
}


void handle_storage_job_cancel(struct MHD_Connection *connection,
                                      struct json_object *request) {
  uint64_t job_id = 0;
  if (!get_optional_job_id(request, true, &job_id)) {
    send_error_response(connection, 400, EINVAL,
                        "job_id must be a positive integer");
    return;
  }

  pthread_mutex_lock(&g_storage_job.mutex);
  if (g_storage_job.id != job_id) {
    pthread_mutex_unlock(&g_storage_job.mutex);
    send_error_response(connection, 404, ENOENT, "storage job not found");
    return;
  }
  if (!storage_job_is_active(g_storage_job.state) ||
      !storage_job_is_cancellable(g_storage_job.state)) {
    pthread_mutex_unlock(&g_storage_job.mutex);
    send_error_response(connection, 409, EBUSY,
                        "storage job can no longer be cancelled");
    return;
  }
  g_storage_job.cancel_requested = true;
  if (g_storage_job.pkg_stream) sm_pkg_stream_stop(g_storage_job.pkg_stream);
  storage_job_snapshot_t snapshot;
  copy_storage_job_snapshot_locked(&snapshot);
  pthread_mutex_unlock(&g_storage_job.mutex);
  send_storage_job_response(connection, 200, &snapshot);
}


void stop_storage_job(void) {
  pthread_mutex_lock(&g_storage_job.mutex);
  if (g_storage_job.pkg_stream) sm_pkg_stream_stop(g_storage_job.pkg_stream);
  g_storage_job.accepting = false;
  if (storage_job_is_active(g_storage_job.state) &&
      storage_job_is_cancellable(g_storage_job.state)) {
    g_storage_job.cancel_requested = true;
  }
  while (storage_job_is_active(g_storage_job.state)) {
    struct timespec deadline;
    int rc = clock_gettime(CLOCK_REALTIME, &deadline);
    if (rc == 0) {
      deadline.tv_sec += SM_API_STORAGE_STOP_LOG_SECONDS;
      rc = pthread_cond_timedwait(&g_storage_job.cond,
                                  &g_storage_job.mutex, &deadline);
    } else {
      rc = pthread_cond_wait(&g_storage_job.cond, &g_storage_job.mutex);
    }
    if (rc == ETIMEDOUT) {
      log_debug("  [API] waiting for storage job during shutdown: "
                "job=%llu state=%s bytes=%llu/%llu files=%llu/%llu",
                (unsigned long long)g_storage_job.id,
                storage_job_state_name(g_storage_job.state),
                (unsigned long long)g_storage_job.processed_bytes,
                (unsigned long long)g_storage_job.total_bytes,
                (unsigned long long)g_storage_job.processed_files,
                (unsigned long long)g_storage_job.total_files);
    } else if (rc != 0) {
      log_debug("  [API] storage job shutdown wait failed: %s",
                strerror(rc));
      pthread_mutex_unlock(&g_storage_job.mutex);
      sceKernelUsleep(100000u);
      pthread_mutex_lock(&g_storage_job.mutex);
    }
  }
  pthread_mutex_unlock(&g_storage_job.mutex);
}


static void send_missing_source_response(struct MHD_Connection *connection,
                                          const char *title_id) {
  // Absence can also mean disconnected storage. Reconcile through the scanner
  // when runtime is safe; do not unlink title state or uninstall here.
  if (!request_scan_now("HTTP API missing game source reconciliation")) {
    send_operation_error_response(connection, EBUSY, "rest_mode");
    return;
  }
  struct json_object *response = new_status_response(0);
  if (!response || !add_json_string(response, "title_id", title_id) ||
      !add_json_bool(response, "source_missing", true) ||
      !add_scan_queue_fields(response, true)) {
    if (response)
      json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  log_debug("  [API] source unavailable; reconciliation queued: title=%s",
            title_id);
  (void)send_json_object(connection, 200, response);
  json_object_put(response);
}


void handle_game_storage_operation(
    struct MHD_Connection *connection, struct json_object *request,
    game_storage_operation_t operation) {
  const char *title_id = get_title_id(request);
  if (!title_id) {
    send_error_response(connection, 400, EINVAL,
                        "title_id must be a valid PS4 or PS5 title ID");
    return;
  }

  sm_game_cache_snapshot_entry_t package;
  if (find_installed_pkg_game(title_id, &package)) {
    send_error_response(connection, 403, EPERM,
                        "installed PKG sources cannot be copied, moved or deleted");
    return;
  }
  if (errno != ENOENT) {
    int status = errno != 0 ? errno : EIO;
    send_error_response(connection, operation_http_status(status), status,
                        strerror(status));
    return;
  }

  const char *destination_dir = NULL;
  if (operation != GAME_STORAGE_DELETE) {
    destination_dir = get_destination_dir(request);
    if (!destination_dir) {
      send_error_response(connection, 400, EINVAL,
                          "destination_dir must be an absolute directory");
      return;
    }
  } else {
    bool confirmed = false;
    if (!get_optional_bool(request, "confirm", false, &confirmed) ||
        !confirmed) {
      send_error_response(connection, 400, EINVAL,
                          "delete requires confirm=true");
      return;
    }
  }

  bool delete_source = false;
  if (operation == GAME_STORAGE_UNPACK &&
      !get_optional_bool(request, "delete_source", false, &delete_source)) {
    send_error_response(connection, 400, EINVAL,
                        "delete_source must be a boolean");
    return;
  }

  storage_job_snapshot_t accepted;
  memset(&accepted, 0, sizeof(accepted));
  const char *error = NULL;
  int status = start_storage_job(title_id, destination_dir, operation,
                                 delete_source, &accepted, &error);
  if (status != 0) {
    if (operation == GAME_STORAGE_DELETE && error &&
        strcmp(error, "source_missing") == 0) {
      send_missing_source_response(connection, title_id);
      return;
    }
    log_debug("  [API] async game source %s start failed: title=%s "
              "status=%d reason=%s",
              game_storage_operation_name(operation), title_id, status,
              operation_error_message(status, error));
    send_operation_error_response(connection, status, error);
    return;
  }
  log_debug("  [API] async game source %s accepted: job=%llu title=%s",
            game_storage_operation_name(operation),
            (unsigned long long)accepted.id, title_id);
  send_storage_job_response(connection, 202, &accepted);
}
