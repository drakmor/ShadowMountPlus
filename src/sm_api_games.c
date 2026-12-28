#include "sm_api_internal.h"


static struct json_object *image_to_json(const void *entry) {
  const sm_image_index_snapshot_entry_t *source = entry;
  struct json_object *item = json_object_new_object();
  if (!item)
    return NULL;

  char mount_point[MAX_PATH];
  get_image_mount_point_for_source(source->path, mount_point);
  bool source_available = path_exists(source->path);
  bool mapped = false;
  bool mounted = false;
  int unit_id = -1;
  attach_backend_t backend = ATTACH_BACKEND_NONE;

  image_cache_entry_t cached;
  if (find_image_cache_entry(source->path, &cached, NULL)) {
    mapped = true;
    (void)strlcpy(mount_point, cached.mount_point, sizeof(mount_point));
    unit_id = cached.unit_id;
    backend = cached.backend;
    mounted = cached.unit_id >= 0 && cached.backend != ATTACH_BACKEND_NONE &&
              is_active_image_mount_point(cached.mount_point);
  }

  if (!add_json_string(item, "path", source->path) ||
      !add_json_string(item, "mount_point", mount_point) ||
      !add_json_int(item, "size", source->size) ||
      !add_json_int(item, "mtime_sec", source->mtime_sec) ||
      !add_json_int(item, "mtime_nsec", source->mtime_nsec) ||
      !add_json_int(item, "unit_id", unit_id) ||
      !add_json_string(item, "backend", attach_backend_name(backend)) ||
      !add_json_bool(item, "complete", source->complete) ||
      !add_json_bool(item, "source_available", source_available) ||
      !add_json_bool(item, "mapped", mapped) ||
      !add_json_bool(item, "mounted", mounted)) {
    json_object_put(item);
    return NULL;
  }
  return item;
}


bool resolve_game_source(const sm_game_cache_snapshot_entry_t *source,
                                game_source_info_t *info) {
  memset(info, 0, sizeof(*info));
  (void)strlcpy(info->runtime_path, source->path,
                sizeof(info->runtime_path));

  char image_path[MAX_PATH];
  if (read_mount_image_link(source->title_id, image_path,
                            sizeof(image_path))) {
    (void)strlcpy(info->physical_path, image_path,
                  sizeof(info->physical_path));
    info->source_type = "image";
    info->image_type = image_fs_type_name_for_path(image_path);
    info->image_backed = true;
    return true;
  }

  (void)strlcpy(info->physical_path, source->path,
                sizeof(info->physical_path));
  info->source_type = "folder";
  info->image_type = "";
  return info->physical_path[0] != '\0';
}


static const char *game_platform_name(const char *title_id,
                                      const sm_app_db_game_info_t *metadata) {
  if (strncmp(title_id, "CUSA", 4u) == 0)
    return "ps4";
  if (strncmp(title_id, "PPSA", 4u) == 0)
    return "ps5";
  if (!metadata)
    return "unknown";
  if (metadata->platform == 0)
    return "ps4";
  if (metadata->platform == 1)
    return "ps5";
  return "unknown";
}


static bool copy_regular_file_path(const char *path, char out[MAX_PATH]) {
  struct stat st;
  if (!path || path[0] == '\0' || stat(path, &st) != 0 ||
      !S_ISREG(st.st_mode) || st.st_size <= 0) {
    return false;
  }
  (void)strlcpy(out, path, MAX_PATH);
  return true;
}


static bool resolve_game_icon_path(const char *title_id,
                                   const char *recorded_path,
                                   char out[MAX_PATH]) {
  static const char *const storage_prefixes[] = {
      "", "/mnt/ext0", "/mnt/ext0/ps5", "/mnt/ext1", "/mnt/ext1/ps5"};
  static const struct {
    const char *base;
    const char *suffix;
  } icon_dirs[] = {
      {APP_BASE, ""}, {APPMETA_BASE, ""}, {APP_BASE, "/sce_sys"},
      {APPMETA_BASE "/external", ""}};
  char recorded_icon[MAX_PATH] = {0};
  if (recorded_path) {
    size_t length = strcspn(recorded_path, "?");
    if (length < sizeof(recorded_icon))
      memcpy(recorded_icon, recorded_path, length);
  }

  for (size_t i = 0;
       i < sizeof(storage_prefixes) / sizeof(storage_prefixes[0]); ++i) {
    for (size_t j = 0; j < sizeof(icon_dirs) / sizeof(icon_dirs[0]); ++j) {
      char root[MAX_PATH];
      int written = snprintf(root, sizeof(root), "%s%s/%s%s",
                             storage_prefixes[i], icon_dirs[j].base,
                             title_id, icon_dirs[j].suffix);
      if (written <= 0 || (size_t)written >= sizeof(root))
        continue;

      char candidate[MAX_PATH];
      written = snprintf(candidate, sizeof(candidate), "%s/icon0.png", root);
      if (written > 0 && (size_t)written < sizeof(candidate) &&
          copy_regular_file_path(candidate, out)) {
        return true;
      }
      // Recorded icons belong to appmeta or sce_sys, never the app root.
      if (j != 0 && path_matches_root_or_child(recorded_icon, root) &&
          copy_regular_file_path(recorded_icon, out)) {
        return true;
      }
    }
  }
  return false;
}


void resolve_game_icon_url(const char *title_id, const char *recorded_path,
                                   bool thumbnail, char *out, size_t size) {
  char path[MAX_PATH];
  struct stat st;
  out[0] = 0;
  if (!resolve_game_icon_path(title_id, recorded_path, path) || stat(path, &st) != 0)
    return;
  (void)snprintf(out, size, "%s?title_id=%s%s&v=%u-%016llx",
                 SM_API_ROUTE_GAME_ICON, title_id, thumbnail ? "&size=thumb" : "",
                 SM_ICON_CACHE_VERSION,
                 (unsigned long long)sm_icon_source_fingerprint(path, &st));
}


bool resolve_installed_pkg_game(
    const char *title_id, const sm_app_db_game_info_t *metadata,
    sm_game_cache_snapshot_entry_t *entry) {
  if (!title_id || !entry || !is_supported_game_title_id(title_id)) {
    errno = EINVAL;
    return false;
  }
  char managed_path[MAX_PATH];
  if (read_mount_link(title_id, managed_path, sizeof(managed_path)) ||
      read_mount_image_link(title_id, managed_path, sizeof(managed_path))) {
    errno = ENOENT;
    return false;
  }

  static const char *const roots[] = {
      APP_BASE, "/mnt/ext0/user/app", "/mnt/ext0/ps5/user/app",
      "/mnt/ext1/user/app", "/mnt/ext1/ps5/user/app"};
  char package_path[MAX_PATH];
  for (size_t i = 0; i <= sizeof(roots) / sizeof(roots[0]); ++i) {
    if (i == 0) {
      const char *path = metadata ? metadata->metadata_path : NULL;
      size_t length = path ? strlen(path) : 0;
      static const char suffix[] = "/sce_sys";
      if (length <= sizeof(suffix) - 1u ||
          strcmp(path + length - (sizeof(suffix) - 1u), suffix) != 0)
        continue;
      int written = snprintf(package_path, sizeof(package_path),
                              "%.*s/app.pkg",
                              (int)(length - (sizeof(suffix) - 1u)), path);
      if (written <= 0 || (size_t)written >= sizeof(package_path))
        continue;
    } else {
      int written = snprintf(package_path, sizeof(package_path),
                              "%s/%s/app.pkg", roots[i - 1u], title_id);
      if (written <= 0 || (size_t)written >= sizeof(package_path))
        continue;
    }
    struct stat st;
    if (stat(package_path, &st) != 0 || !S_ISREG(st.st_mode))
      continue;
    memset(entry, 0, sizeof(*entry));
    (void)strlcpy(entry->path, package_path, sizeof(entry->path));
    (void)strlcpy(entry->title_id, title_id, sizeof(entry->title_id));
    (void)strlcpy(entry->title_name,
                  metadata ? metadata->title_name : title_id,
                  sizeof(entry->title_name));
    return true;
  }
  errno = ENOENT;
  return false;
}


bool find_installed_pkg_game(const char *title_id,
                                     sm_game_cache_snapshot_entry_t *entry) {
  char managed_path[MAX_PATH];
  if (read_mount_link(title_id, managed_path, sizeof(managed_path)) ||
      read_mount_image_link(title_id, managed_path, sizeof(managed_path))) {
    errno = ENOENT;
    return false;
  }
  if (resolve_installed_pkg_game(title_id, NULL, entry))
    return true;
  sm_app_db_game_info_t *metadata = NULL;
  size_t count = 0;
  if (!app_db_game_info_snapshot(&metadata, &count))
    return false;
  const sm_app_db_game_info_t *info = app_db_find_game_info(metadata, count,
                                                          title_id);
  bool found = info && resolve_installed_pkg_game(title_id, info, entry);
  free(metadata);
  if (!found)
    errno = ENOENT;
  return found;
}


static const char *const game_patch_roots[] = {
    "/user/patch", "/mnt/ext0/user/patch", "/mnt/ext0/ps5/user/patch",
    "/mnt/ext1/user/patch", "/mnt/ext1/ps5/user/patch"};


int resolve_game_patch_file(const char *title_id, char path[MAX_PATH]) {
  for (size_t i = 0; i < sizeof(game_patch_roots) / sizeof(game_patch_roots[0]); ++i) {
    int length = snprintf(path, MAX_PATH, "%s/%s/patch.pkg", game_patch_roots[i], title_id);
    if (length < 0 || length >= MAX_PATH) return ENAMETOOLONG;
    struct stat st;
    if (lstat(path, &st) != 0) {
      if (errno == ENOENT || errno == ENOTDIR) continue;
      return errno != 0 ? errno : EIO;
    }
    if (!S_ISREG(st.st_mode)) return S_ISLNK(st.st_mode) ? ELOOP : EINVAL;
    if (st.st_size > 0) return 0;
  }
  path[0] = 0;
  return ENOENT;
}


static int read_game_patch_status(const char *title_id, const char *content_id,
                                  sm_pkg_native_status_t *patch, bool *installed) {
  *installed = false;
  memset(patch, 0, sizeof(*patch));
  if (api_listener_stop_requested(NULL)) return ECANCELED;
  int status = content_id && content_id[0] ?
      sceAppInstUtilGetPatchInstallStatus(content_id, patch) : EINVAL;
  patch->status[sizeof(patch->status) - 1] = 0;
  patch->patch_version[sizeof(patch->patch_version) - 1] = 0;
  if (!status && patch->error.code) status = patch->error.code;
  if (!status && patch->total > INT64_MAX) status = EOVERFLOW;
  if (!status && !strcmp(patch->status, "error")) status = EIO;
  *installed = !status && (!strcmp(patch->status, "playable") || !strcmp(patch->status, "completed"));
  if (!*installed) {
    // Download task history can be empty for an installed patch, including on ext drives.
    char path[MAX_PATH];
    int file_status = resolve_game_patch_file(title_id, path);
    if (!file_status) {
      *installed = true;
      patch->total = 0;
      patch->patch_version[0] = 0;
      return 0;
    }
    if (!status && file_status != ENOENT) status = file_status;
  }
  return status;
}


static bool add_game_content_summary(struct json_object *item, const char *title_id,
                                      const char *content_id, bool installed_pkg) {
  sm_pkg_native_status_t patch;
  bool installed = false;
  int patch_status = installed_pkg ? read_game_patch_status(title_id, content_id, &patch, &installed) : 0;
  uint64_t dlc_count = 0;
  int dlc_status = api_listener_stop_requested(NULL) ? ECANCELED :
      sceAppInstUtilAppGetAddcontNum(title_id, &dlc_count);
  if (!dlc_status && dlc_count > INT64_MAX) dlc_status = EOVERFLOW;
  return add_json_int(item, "patch_info_status", patch_status) &&
      (patch_status || add_json_bool(item, "has_patch", installed)) &&
      add_json_int(item, "dlc_info_status", dlc_status) &&
      (dlc_status || add_json_int(item, "dlc_count", (int64_t)dlc_count));
}


static struct json_object *game_to_json(
    const sm_game_cache_snapshot_entry_t *source,
    const sm_app_db_game_info_t *metadata, const runtime_config_t *cfg,
    bool installed_pkg, bool include_size,
    bool library_entry) {
  struct json_object *item = json_object_new_object();
  if (!item)
    return NULL;

  game_source_info_t source_info;
  if (installed_pkg) {
    memset(&source_info, 0, sizeof(source_info));
    (void)strlcpy(source_info.physical_path, source->path,
                  sizeof(source_info.physical_path));
    source_info.source_type = "pkg";
    source_info.image_type = "";
  } else if (!resolve_game_source(source, &source_info)) {
    json_object_put(item);
    return NULL;
  }

  char managed_path[MAX_PATH];
  bool installed = installed_pkg || is_installed(source->title_id);
  bool mounted = !installed_pkg && is_data_mounted(source->title_id);
  bool managed = !installed_pkg &&
      read_mount_link(source->title_id, managed_path, sizeof(managed_path));
  bool source_available = path_exists(source_info.physical_path);
  const char *title_name =
      metadata && metadata->title_name[0] != '\0' ? metadata->title_name
                                                  : source->title_name;
  const char *content_id = metadata ? metadata->content_id : "";
  const char *last_access_time = metadata ? metadata->last_access_time : "";
  const char *install_time = metadata ? metadata->install_time : "";
  const char *platform = game_platform_name(source->title_id, metadata);
  bool can_toggle_fakelib = strcmp(platform, "ps5") == 0;
  sm_fakelib_mode_t fakelib_mode =
      sm_config_title_fakelib_mode(cfg, source->title_id);
  bool fakelib_enabled = fakelib_mode != SM_FAKELIB_DISABLED;
  char icon_url[SM_API_ROUTE_SIZE + MAX_TITLE_ID + 32u];
  resolve_game_icon_url(source->title_id, metadata ? metadata->icon_path : NULL,
                         library_entry, icon_url, sizeof(icon_url));
  char backport_path[MAX_PATH];
  (void)resolve_backport_path_for_title(source->title_id, NULL, backport_path);

  if (!add_json_string(item, "path", source_info.physical_path) ||
      !add_json_string(item, "runtime_path", source_info.runtime_path) ||
      !add_json_string(item, "backport_path", backport_path) ||
      !add_json_string(item, "source_type", source_info.source_type) ||
      !add_json_string(item, "image_type", source_info.image_type) ||
      !add_json_string(item, "platform", platform) ||
      !add_json_string(item, "title_id", source->title_id) ||
      !add_json_string(item, "content_id", content_id) ||
      !add_json_string(item, "title_name", title_name) ||
      !add_json_string(item, "version", metadata ? metadata->version : "") ||
      !add_json_string(item, "last_access_time", last_access_time) ||
      !add_json_string(item, "install_time", install_time) ||
      !add_json_string(item, "icon_url", icon_url) ||
      !add_json_int(item, "app_db_size_bytes",
                    metadata ? (int64_t)metadata->installed_size : 0) ||
      !add_json_bool(item, "installed", installed) ||
      !add_json_bool(item, "managed", managed) ||
      !add_json_bool(item, "mounted", mounted) ||
      !add_json_bool(item, "image_backed", source_info.image_backed) ||
      !add_json_bool(item, "source_available", source_available)) {
    json_object_put(item);
    return NULL;
  }
  if (!add_json_bool(item, "installed_pkg", installed_pkg) ||
      !add_json_bool(item, "can_uninstall", installed) ||
      !add_json_bool(item, "can_manage_source", !installed_pkg) ||
      !add_json_bool(item, "can_toggle_fakelib", can_toggle_fakelib) ||
      !add_json_bool(item, "ignore_global_fakelib",
                     sm_config_title_global_fakelib_excluded(cfg, source->title_id)) ||
      !add_json_bool(item, "fakelib_enabled", fakelib_enabled) ||
      !add_json_string(item, "fakelib_mode",
                       sm_config_fakelib_mode_name(fakelib_mode)) ||
      !add_json_string(item, "fakelib_default_mode",
                       sm_config_fakelib_mode_name(cfg->fakelib_default_mode)) ||
      !add_json_string(item, "fakelib_mode_override",
                       sm_config_fakelib_mode_name(
                           sm_config_title_fakelib_override(cfg, source->title_id))) ||
      !add_json_bool(item, "fakelib_effective_enabled",
                     fakelib_enabled && cfg->backport_fakelib_enabled)) {
    json_object_put(item);
    return NULL;
  }

  if (library_entry && !add_game_content_summary(item, source->title_id, content_id, installed_pkg)) {
    json_object_put(item);
    return NULL;
  }
  if (include_size) {
    uint64_t size = 0;
    uint64_t file_count = 0;
    int size_status = 0;
    // The library uses the recorded total. Details measure the base package
    // separately so patch and DLC figures do not overlap this source size.
    if (library_entry && installed_pkg && metadata && metadata->installed_size > 0)
      size = metadata->installed_size;
    else
      size_status = sm_storage_measure_path_progress(
          source_info.physical_path, &size, &file_count,
          api_listener_stop_requested, NULL);
    int size_error = size_status == 0 ? 0 : (errno != 0 ? errno : EIO);
    if (!add_json_int(item, "size_status", size_error) ||
        (size_status == 0 &&
         !add_json_int(item, "size_bytes", (int64_t)size))) {
      json_object_put(item);
      return NULL;
    }
  }
  return item;
}


static bool game_snapshot_contains_title(
    const sm_game_cache_snapshot_entry_t *snapshot, size_t count,
    const char *title_id) {
  for (size_t i = 0; i < count; ++i) {
    if (strcmp(snapshot[i].title_id, title_id) == 0)
      return true;
  }
  return false;
}


typedef struct json_object *(*snapshot_to_json_fn)(const void *entry);

static void send_snapshot_response(struct MHD_Connection *fd, void *snapshot,
                                   size_t count,
                                   size_t entry_size, const char *array_key,
                                   snapshot_to_json_fn to_json) {
  struct json_object *response = new_status_response(0);
  struct json_object *items = json_object_new_array_ext((int)count);
  if (!response || !items) {
    if (response)
      json_object_put(response);
    if (items)
      json_object_put(items);
    free(snapshot);
    send_out_of_memory_response(fd);
    return;
  }

  const unsigned char *entries = snapshot;
  for (size_t i = 0; i < count; ++i) {
    struct json_object *item = to_json(entries + i * entry_size);
    if (!item || json_object_array_add(items, item) != 0) {
      if (item)
        json_object_put(item);
      json_object_put(items);
      json_object_put(response);
      free(snapshot);
      send_out_of_memory_response(fd);
      return;
    }
  }
  free(snapshot);

  if (!add_json_int(response, "count", (int64_t)count)) {
    json_object_put(items);
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  if (!add_json_value(response, array_key, items)) {
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  (void)send_json_object(fd, 200, response);
  json_object_put(response);
}


void handle_images(struct MHD_Connection *fd) {
  sm_image_index_snapshot_entry_t *snapshot = NULL;
  size_t count = 0;
  if (!sm_image_index_snapshot(&snapshot, &count)) {
    send_out_of_memory_response(fd);
    return;
  }
  send_snapshot_response(fd, snapshot, count, sizeof(*snapshot), "images",
                         image_to_json);
}


void handle_games(struct MHD_Connection *fd,
                         struct json_object *request) {
  bool include_size = false;
  if (!get_optional_bool(request, "include_size", false, &include_size)) {
    send_error_response(fd, 400, EINVAL, "include_size must be boolean");
    return;
  }
  if (include_size) {
    (void)MHD_set_connection_option(fd, MHD_CONNECTION_OPTION_TIMEOUT, 0u);
  }

  sm_game_cache_snapshot_entry_t *snapshot = NULL;
  size_t count = 0;
  if (!sm_game_cache_snapshot(&snapshot, &count)) {
    send_out_of_memory_response(fd);
    return;
  }

  sm_app_db_game_info_t *metadata = NULL;
  size_t metadata_count = 0;
  if (!app_db_game_info_snapshot(&metadata, &metadata_count)) {
    int status = errno != 0 ? errno : EIO;
    free(snapshot);
    send_error_response(fd, operation_http_status(status), status,
                        strerror(status));
    return;
  }

  struct json_object *response = new_status_response(0);
  struct json_object *games = json_object_new_array_ext((int)count);
  if (!response || !games) {
    if (response)
      json_object_put(response);
    if (games)
      json_object_put(games);
    free(metadata);
    free(snapshot);
    send_out_of_memory_response(fd);
    return;
  }

  runtime_config_t *cfg = sm_config_snapshot_new();
  bool built = cfg != NULL;
  bool cancelled = false;
  for (size_t i = 0; built && i < count; ++i) {
    if (api_listener_stop_requested(NULL)) {
      cancelled = true;
      break;
    }
    const sm_app_db_game_info_t *game_metadata = app_db_find_game_info(
        metadata, metadata_count, snapshot[i].title_id);
    sm_game_cache_snapshot_entry_t package;
    bool installed_pkg = resolve_installed_pkg_game(snapshot[i].title_id,
                                                    game_metadata, &package);
    struct json_object *game = game_to_json(
        installed_pkg ? &package : &snapshot[i], game_metadata, cfg,
        installed_pkg, include_size, true);
    if (!game || json_object_array_add(games, game) != 0) {
      if (game)
        json_object_put(game);
      built = false;
      break;
    }
  }
  for (size_t i = 0; built && !cancelled && i < metadata_count; ++i) {
    if (api_listener_stop_requested(NULL)) {
      cancelled = true;
      break;
    }
    if (game_snapshot_contains_title(snapshot, count, metadata[i].title_id) ||
        (i > 0 && strcmp(metadata[i - 1u].title_id, metadata[i].title_id) == 0))
      continue;
    sm_game_cache_snapshot_entry_t package;
    if (!resolve_installed_pkg_game(metadata[i].title_id, &metadata[i], &package))
      continue;
    struct json_object *game = game_to_json(&package, &metadata[i], cfg, true,
                                           include_size, true);
    if (!game || json_object_array_add(games, game) != 0) {
      if (game)
        json_object_put(game);
      built = false;
    }
  }
  free(cfg);
  free(metadata);
  free(snapshot);
  if (cancelled) {
    json_object_put(games);
    json_object_put(response);
    send_error_response(fd, 409, ECANCELED, strerror(ECANCELED));
    return;
  }
  if (!built) {
    json_object_put(games);
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  if (!add_json_int(response, "count", (int64_t)json_object_array_length(games)) ||
      !add_json_bool(response, "size_included", include_size)) {
    json_object_put(games);
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  if (!add_json_value(response, "games", games)) {
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  (void)send_json_object(fd, 200, response);
  json_object_put(response);
}


static bool find_game_snapshot_by_title(
    const char *title_id, sm_game_cache_snapshot_entry_t *entry_out) {
  sm_game_cache_snapshot_entry_t *snapshot = NULL;
  size_t count = 0;
  if (!sm_game_cache_snapshot(&snapshot, &count)) {
    errno = ENOMEM;
    return false;
  }
  bool found = false;
  for (size_t i = 0; i < count; ++i) {
    if (strcmp(snapshot[i].title_id, title_id) != 0)
      continue;
    *entry_out = snapshot[i];
    found = true;
    break;
  }
  free(snapshot);
  if (!found)
    errno = ENOENT;
  return found;
}


static int measure_optional_title_directory(const char *parent,
                                            const char *title_id,
                                           uint64_t *size_out) {
  *size_out = 0;
  if (api_listener_stop_requested(NULL))
    return ECANCELED;
  struct stat st;
  if (lstat(parent, &st) != 0)
    return errno == ENOENT ? 0 : (errno != 0 ? errno : EIO);
  if (!S_ISDIR(st.st_mode))
    return S_ISLNK(st.st_mode) ? ELOOP : ENOTDIR;
  char path[MAX_PATH];
  int length = snprintf(path, sizeof(path), "%s/%s", parent, title_id);
  if (length < 0 || (size_t)length >= sizeof(path))
    return ENAMETOOLONG;
  if (lstat(path, &st) != 0)
    return errno == ENOENT ? 0 : (errno != 0 ? errno : EIO);
  if (!S_ISDIR(st.st_mode))
    return S_ISLNK(st.st_mode) ? ELOOP : ENOTDIR;
  uint64_t size = 0, files = 0;
  if (sm_storage_measure_path_progress(path, &size, &files,
                                      api_listener_stop_requested, NULL) != 0)
    return errno != 0 ? errno : EIO;
  if (size > INT64_MAX)
    return EOVERFLOW;
  *size_out = size;
  return 0;
}


static int measure_title_savedata(const char *home_root, const char *title_id,
                                 uint64_t *size_out) {
  *size_out = 0;
  if (api_listener_stop_requested(NULL))
    return ECANCELED;
  struct stat st;
  if (lstat(home_root, &st) != 0)
    return errno == ENOENT ? 0 : (errno != 0 ? errno : EIO);
  if (!S_ISDIR(st.st_mode))
    return S_ISLNK(st.st_mode) ? ELOOP : ENOTDIR;
  DIR *homes = opendir(home_root);
  if (!homes)
    return errno != 0 ? errno : EIO;
  const char *family = strncmp(title_id, "PPSA", 4) == 0
                           ? "savedata_prospero" : "savedata";
  uint64_t total = 0;
  int status = 0;
  for (;;) {
    if (api_listener_stop_requested(NULL)) {
      status = ECANCELED;
      break;
    }
    errno = 0;
    struct dirent *entry = readdir(homes);
    if (!entry) {
      status = errno;
      break;
    }
    if (strlen(entry->d_name) != 8 ||
        strspn(entry->d_name, "0123456789abcdefABCDEF") != 8)
      continue;
    char parent[MAX_PATH];
    int length = snprintf(parent, sizeof(parent), "%s/%s", home_root,
                            entry->d_name);
    if (length < 0 || (size_t)length >= sizeof(parent)) {
      status = ENAMETOOLONG;
      break;
    }
    if (lstat(parent, &st) != 0) {
      if (errno == ENOENT)
        continue;
      status = errno != 0 ? errno : EIO;
      break;
    }
    if (!S_ISDIR(st.st_mode))
      continue;
    length = snprintf(parent, sizeof(parent), "%s/%s/%s", home_root,
                        entry->d_name, family);
    if (length < 0 || (size_t)length >= sizeof(parent)) {
      status = ENAMETOOLONG;
      break;
    }
    uint64_t size = 0;
    status = measure_optional_title_directory(parent, title_id, &size);
    if (status != 0)
      break;
    if (total > (uint64_t)INT64_MAX - size) {
      status = EOVERFLOW;
      break;
    }
    total += size;
  }
  if (closedir(homes) != 0 && status == 0)
    status = errno != 0 ? errno : EIO;
  if (status == 0)
    *size_out = total;
  return status;
}


static int measure_title_content(const char *const *roots, size_t root_count,
                                  const char *title_id, uint64_t *size_out) {
  *size_out = 0;
  if (root_count == 0)
    return 0;
  // Callers provide small, fixed root lists; identity tracking stays local.
  struct {
    dev_t device;
    ino_t inode;
  } seen[root_count];
  size_t seen_count = 0;
  uint64_t total = 0;
  for (size_t i = 0; i < root_count; ++i) {
    if (api_listener_stop_requested(NULL))
      return ECANCELED;
    struct stat st;
    if (lstat(roots[i], &st) != 0) {
      if (errno == ENOENT)
        continue;
      return errno != 0 ? errno : EIO;
    }
    if (!S_ISDIR(st.st_mode))
      return S_ISLNK(st.st_mode) ? ELOOP : ENOTDIR;
    char path[MAX_PATH];
    int length = snprintf(path, sizeof(path), "%s/%s", roots[i], title_id);
    if (length < 0 || (size_t)length >= sizeof(path))
      return ENAMETOOLONG;
    if (lstat(path, &st) != 0) {
      if (errno == ENOENT)
        continue;
      return errno != 0 ? errno : EIO;
    }
    if (!S_ISDIR(st.st_mode))
      return S_ISLNK(st.st_mode) ? ELOOP : ENOTDIR;
    bool duplicate = false;
    for (size_t j = 0; j < seen_count; ++j) {
      if (seen[j].device == st.st_dev && seen[j].inode == st.st_ino) {
        duplicate = true;
        break;
      }
    }
    if (duplicate)
      continue;
    seen[seen_count].device = st.st_dev;
    seen[seen_count++].inode = st.st_ino;
    uint64_t size = 0;
    int status = measure_optional_title_directory(roots[i], title_id, &size);
    if (status != 0)
      return status;
    if (total > (uint64_t)INT64_MAX - size)
      return EOVERFLOW;
    total += size;
  }
  *size_out = total;
  return 0;
}


static bool add_game_data_sizes(struct json_object *item,
                               const char *title_id) {
  static const char *const dlc_roots[] = {
      "/user/addcont", "/mnt/ext0/user/addcont", "/mnt/ext0/ps5/user/addcont",
      "/mnt/ext1/user/addcont", "/mnt/ext1/ps5/user/addcont"};
  uint64_t saves = 0, downloads = 0, patches = 0, dlc = 0;
  int save_status = measure_title_savedata("/user/home", title_id, &saves);
  int download_status = measure_optional_title_directory(
      "/user/download", title_id, &downloads);
  int patch_status = measure_title_content(game_patch_roots,
      sizeof(game_patch_roots) / sizeof(game_patch_roots[0]), title_id, &patches);
  int dlc_status = measure_title_content(dlc_roots,
      sizeof(dlc_roots) / sizeof(dlc_roots[0]), title_id, &dlc);
  return add_json_int(item, "save_data_size_status", save_status) &&
         (save_status != 0 ||
          add_json_int(item, "save_data_size_bytes", (int64_t)saves)) &&
         add_json_int(item, "download_size_status", download_status) &&
         (download_status != 0 ||
          add_json_int(item, "download_size_bytes", (int64_t)downloads)) &&
         add_json_int(item, "patch_size_status", patch_status) &&
         (patch_status != 0 ||
          add_json_int(item, "patch_size_bytes", (int64_t)patches)) &&
         add_json_int(item, "dlc_size_status", dlc_status) &&
         (dlc_status != 0 ||
          add_json_int(item, "dlc_size_bytes", (int64_t)dlc));
}


static bool valid_game_dlc_content_id(const char *content_id, const char *title_id) {
  if (!content_id || !title_id) return false;
  size_t length = strnlen(content_id, 48);
  if (length < 21 || length >= 48 || content_id[6] != '-' ||
      strncmp(content_id + 7, title_id, 9) || content_id[16] != '_' ||
      content_id[17] < '0' || content_id[17] > '9' ||
      content_id[18] < '0' || content_id[18] > '9' || content_id[19] != '-')
    return false;
  for (size_t i = 0; i < length; ++i) {
    unsigned char c = (unsigned char)content_id[i];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
          (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
  }
  return true;
}


static bool add_game_content_info(struct json_object *item, const char *title_id,
                                  const char *content_id, bool installed_pkg) {
  uint64_t system_size = 0;
  int system_status = api_listener_stop_requested(NULL) ? ECANCELED :
      sceAppInstUtilAppGetSize(title_id, &system_size);
  if (!system_status && system_size > INT64_MAX) system_status = EOVERFLOW;
  if (!add_json_int(item, "system_content_size_status", system_status) ||
      (!system_status && !add_json_int(item, "system_content_size_bytes", (int64_t)system_size)))
    return false;

  sm_pkg_native_status_t native_patch = {0};
  bool installed = false;
  int patch_status = installed_pkg ? read_game_patch_status(title_id, content_id, &native_patch, &installed) : 0;
  const char *patch_version = native_patch.patch_version[0] ? native_patch.patch_version :
      json_object_get_string(json_object_object_get(item, "version"));
  int64_t patch_size = native_patch.total ? (int64_t)native_patch.total :
      json_object_get_int64(json_object_object_get(item, "patch_size_bytes"));
  struct json_object *patch = json_object_new_object();
  if (!add_json_value(item, "patch", patch) ||
      !add_json_int(item, "patch_info_status", patch_status) ||
      !add_json_bool(patch, "installed", installed) ||
      !add_json_string(patch, "version", installed && patch_version ? patch_version : "") ||
      !add_json_int(patch, "size_bytes", installed ? patch_size : 0))
    return false;
  char base_version[MAX_GAME_VERSION] = {0};
  if (installed && !api_listener_stop_requested(NULL)) {
    const char *path = json_object_get_string(json_object_object_get(item, "path"));
    sm_pkg_info_t base;
    if (path && path[0] && sm_pkg_parse_file(path, NULL, &base) &&
        base.pkg_kind == PKG_KIND_BASE && !strcmp(base.title_id, title_id))
      (void)strlcpy(base_version, base.app_ver, sizeof(base_version));
  }
  if (!add_json_string(item, "base_version", base_version)) return false;

  struct json_object *dlc = json_object_new_array();
  if (!add_json_value(item, "dlc", dlc)) return false;
  enum { PAGE = 16, LIMIT = 256 };
  sm_pkg_native_addcont_t page[PAGE];
  uint64_t total = 0;
  size_t offset = 0;
  int dlc_status = 0;
  while (offset < LIMIT) {
    if (api_listener_stop_requested(NULL)) { dlc_status = ECANCELED; break; }
    memset(page, 0, sizeof(page));
    dlc_status = sceAppInstUtilGetAddcontInfoList2(title_id, 0, (int)offset, PAGE, page, &total);
    if (dlc_status) break;
    if (total > INT64_MAX) { dlc_status = EOVERFLOW; break; }
    size_t count = total > offset ? (size_t)(total - offset) : 0;
    if (count > PAGE) count = PAGE;
    for (size_t i = 0; i < count; ++i) {
      sm_pkg_native_addcont_t *entry = &page[i];
      // Validate the parent title and all string boundaries before publishing.
      if (!valid_game_dlc_content_id(entry->content_id, title_id)) {
        dlc_status = EPROTO;
        break;
      }
      entry->title_name[sizeof(entry->title_name) - 1] = 0;
      entry->version[sizeof(entry->version) - 1] = 0;
      bool duplicate = false;
      for (size_t j = 0; j < json_object_array_length(dlc); ++j) {
        struct json_object *old = json_object_array_get_idx(dlc, j);
        if (!strcmp(json_object_get_string(json_object_object_get(old, "content_id")), entry->content_id)) {
          duplicate = true;
          break;
        }
      }
      if (duplicate) continue;
      struct json_object *record = json_object_new_object();
      if (!record) return false;
      bool built = add_json_string(record, "content_id", entry->content_id) &&
          add_json_string(record, "title_name", entry->title_name) &&
          add_json_string(record, "version", entry->version) &&
          add_json_int(record, "size_status", entry->size > INT64_MAX ? EOVERFLOW : 0) &&
          (entry->size > INT64_MAX || add_json_int(record, "size_bytes", (int64_t)entry->size));
      if (!built || json_object_array_add(dlc, record) != 0) {
        json_object_put(record);
        return false;
      }
    }
    if (dlc_status) break;
    offset += count;
    if (offset >= total) break;
  }
  return add_json_int(item, "dlc_info_status", dlc_status) &&
      add_json_bool(item, "dlc_info_truncated", !dlc_status && offset < total);
}


void handle_game_info(struct MHD_Connection *connection,
                             struct json_object *request) {
  const char *title_id = get_title_id(request);
  if (!title_id) {
    send_error_response(connection, 400, EINVAL,
                        "title_id must be a valid PS4 or PS5 title ID");
    return;
  }
  (void)MHD_set_connection_option(connection, MHD_CONNECTION_OPTION_TIMEOUT,
                                  0u);

  sm_app_db_game_info_t *metadata = NULL;
  size_t metadata_count = 0;
  if (!app_db_game_info_snapshot(&metadata, &metadata_count)) {
    int status = errno != 0 ? errno : EIO;
    send_error_response(connection, operation_http_status(status), status,
                        strerror(status));
    return;
  }
  const sm_app_db_game_info_t *game_metadata =
      app_db_find_game_info(metadata, metadata_count, title_id);
  sm_game_cache_snapshot_entry_t game_entry;
  bool installed_pkg = game_metadata &&
                       resolve_installed_pkg_game(title_id, game_metadata,
                                                   &game_entry);
  if (!installed_pkg && !find_game_snapshot_by_title(title_id, &game_entry)) {
    int status = errno != 0 ? errno : ENOENT;
    free(metadata);
    send_error_response(connection, operation_http_status(status), status,
                        strerror(status));
    return;
  }
  runtime_config_t *cfg = sm_config_snapshot_new();
  struct json_object *response = cfg
      ? game_to_json(&game_entry, game_metadata, cfg, installed_pkg, true, false)
      : NULL;
  free(cfg);
  free(metadata);
  if (!response) {
    send_out_of_memory_response(connection);
    return;
  }
  if (!add_game_data_sizes(response, title_id) ||
      !add_game_content_info(response, title_id, json_object_get_string(
          json_object_object_get(response, "content_id")), installed_pkg) ||
      !add_json_int(response, "status", 0)) {
    json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  (void)send_json_object(connection, 200, response);
  json_object_put(response);
}


bool handle_game_icon(struct MHD_Connection *connection) {
  const char *title_id = MHD_lookup_connection_value(
      connection, MHD_GET_ARGUMENT_KIND, "title_id");
  if (!title_id || !is_supported_game_title_id(title_id)) {
    return send_error_response(
        connection, 400, EINVAL,
        "title_id query parameter must be a valid PS4 or PS5 title ID");
  }
  const char *size = MHD_lookup_connection_value(
      connection, MHD_GET_ARGUMENT_KIND, "size");
  uint32_t edge = 0;
  if (size && size[0] != '\0') {
    if (strcmp(size, "thumb") == 0)
      edge = SM_ICON_THUMB_SIZE;
    else if (strcmp(size, "card") == 0)
      edge = SM_ICON_CARD_SIZE;
    else if (strcmp(size, "cover") == 0)
      edge = SM_ICON_COVER_SIZE;
    else {
      return send_error_response(connection, 400, EINVAL,
                                 "size query parameter must be thumb, card or cover");
    }
  }

  char icon_path[MAX_PATH];
  if (!resolve_game_icon_path(title_id, NULL, icon_path)) {
    sm_app_db_game_info_t *metadata = NULL;
    size_t metadata_count = 0;
    if (!app_db_game_info_snapshot(&metadata, &metadata_count)) {
      int status = errno != 0 ? errno : EIO;
      return send_error_response(connection, operation_http_status(status),
                                 status, strerror(status));
    }
    const sm_app_db_game_info_t *game_metadata =
        app_db_find_game_info(metadata, metadata_count, title_id);
    char recorded_path[MAX_PATH];
    (void)strlcpy(recorded_path,
                  game_metadata ? game_metadata->icon_path : "",
                  sizeof(recorded_path));
    free(metadata);
    if (!resolve_game_icon_path(title_id, recorded_path, icon_path)) {
      return send_error_response(connection, 404, ENOENT,
                                 "game icon is not available");
    }
  }
  int fd = open(icon_path, O_RDONLY);
  if (fd < 0) {
    int status = errno != 0 ? errno : EIO;
    return send_error_response(connection, operation_http_status(status),
                               status, strerror(status));
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
    (void)close(fd);
    return send_error_response(connection, 404, ENOENT,
                               "game icon is not available");
  }
  const char *content_type = "image/png";
  if (edge != 0) {
    char thumbnail_path[MAX_PATH];
    if (sm_icon_thumbnail_path(title_id, icon_path, &st, edge, thumbnail_path)) {
      int thumbnail_fd = open(thumbnail_path, O_RDONLY);
      struct stat thumbnail_st;
      if (thumbnail_fd >= 0 && fstat(thumbnail_fd, &thumbnail_st) == 0 &&
          S_ISREG(thumbnail_st.st_mode) && thumbnail_st.st_size > 0) {
        (void)close(fd);
        fd = thumbnail_fd;
        st = thumbnail_st;
        const char *extension = strrchr(thumbnail_path, '.');
        if (extension && strcmp(extension, ".jpg") == 0)
          content_type = "image/jpeg";
      } else if (thumbnail_fd >= 0) {
        (void)close(thumbnail_fd);
      }
    }
  }
  return send_file_response(connection, fd, (uint64_t)st.st_size, content_type,
                            "public, max-age=86400, immutable");
}


void handle_mount_operation(struct MHD_Connection *fd,
                                   struct json_object *request,
                                   bool mount) {
  const char *title_id = get_title_id(request);
  if (!title_id) {
    send_error_response(fd, 400, EINVAL,
                        "title_id must be a valid PS4 or PS5 title ID");
    return;
  }

  sm_game_cache_snapshot_entry_t package;
  if (find_installed_pkg_game(title_id, &package)) {
    send_error_response(fd, 403, EPERM,
                        "installed PKGs only support information and uninstall");
    return;
  }
  if (errno != ENOENT) {
    int status = errno != 0 ? errno : EIO;
    send_error_response(fd, operation_http_status(status), status,
                        strerror(status));
    return;
  }

  bool mode_present = false;
  bool mount_read_only = false;
  if (mount &&
      !get_mount_mode(request, &mode_present, &mount_read_only)) {
    send_error_response(fd, 400, EINVAL,
                        "mode must be ro, rw, r/o or r/w");
    return;
  }

  const bool *mount_mode = mode_present ? &mount_read_only : NULL;
  if (!sm_scanner_try_begin_external_mutation()) {
    send_error_response(fd, 409, EBUSY, "scanner or storage operation is busy");
    return;
  }
  int status = mount ? sm_shellcore_mount_title_runtime(title_id, mount_mode)
                     : sm_shellcore_unmount_title_runtime(title_id);
  sm_scanner_end_external_mutation();
  log_debug("  [API] HTTP %s game: title=%s mode=%s status=%d",
            mount ? "mount" : "unmount", title_id,
            !mount ? "n/a" : mode_present
                                 ? (mount_read_only ? "ro" : "rw")
                                 : "default",
            status);
  if (status != 0) {
    send_error_response(fd, operation_http_status(status), status,
                        strerror(status));
    return;
  }

  struct json_object *response = new_status_response(0);
  if (!response) {
    send_out_of_memory_response(fd);
    return;
  }
  if (!add_json_string(response, "title_id", title_id) ||
      !add_json_bool(response, "mounted", mount) ||
      (mount &&
       !add_json_string(response, "mode",
                        mode_present ? (mount_read_only ? "ro" : "rw")
                                     : "default"))) {
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  (void)send_json_object(fd, 200, response);
  json_object_put(response);
}


int resolve_storage_source(const char *title_id,
                                   game_storage_operation_t operation,
                                   game_source_info_t *source_info,
                                   const char **error_out) {
  *error_out = NULL;
  sm_game_cache_snapshot_entry_t entry;
  if (!find_game_snapshot_by_title(title_id, &entry))
    return errno != 0 ? errno : ENOENT;
  if (!resolve_game_source(&entry, source_info))
    return ENOENT;

  struct stat st;
  if (lstat(source_info->physical_path, &st) == 0)
    return 0;
  int status = errno != 0 ? errno : EIO;
  if (operation == GAME_STORAGE_DELETE &&
      (status == ENOENT || status == ENOTDIR))
    *error_out = "source_missing";
  return status;
}


static int request_game_uninstall(const char *title_id,
                                  const char **error_out,
                                  bool *scan_queued_out) {
  *scan_queued_out = false;
  *error_out = runtime_mutation_block_reason();
  if (*error_out)
    return EBUSY;
  if (sm_shellcore_title_is_protected(title_id)) {
    *error_out = "game_active";
    return EBUSY;
  }
  sm_game_cache_snapshot_entry_t package;
  bool installed_pkg = find_installed_pkg_game(title_id, &package);
  if (!installed_pkg && errno != ENOENT)
    return errno != 0 ? errno : EIO;
  if (!installed_pkg && !is_installed(title_id))
    return ENOENT;

  bool title_prepared = sm_shellcore_service_title_is_prepared(title_id);
  if (sm_shellcore_service_has_prepared_mount() && !title_prepared &&
      sm_shellcore_background_work_blocked()) {
    *error_out = "runtime_prepared";
    return EBUSY;
  }
  if (!installed_pkg && (title_prepared || is_data_mounted(title_id))) {
    int release_status;
    if (!title_prepared && sm_game_lifecycle_has_active_game()) {
      runtime_mount_state_lock();
      bool released = unmount_title_runtime_layers(title_id);
      release_status = released ? 0 : (errno != 0 ? errno : EIO);
      runtime_mount_state_unlock();
    } else {
      release_status = sm_shellcore_unmount_title_runtime(title_id);
    }
    if (release_status != 0) {
      if (release_status == EBUSY)
        *error_out = "title_unmount_busy";
      return release_status;
    }
  }

  bool source_missing = false;
  if (!installed_pkg) {
    game_source_info_t info;
    const char *source_error = NULL;
    (void)resolve_storage_source(title_id, GAME_STORAGE_DELETE, &info,
                                 &source_error);
    source_missing = source_error && strcmp(source_error, "source_missing") == 0;
  }

  int platform_status = sceAppInstUtilAppUnInstall(title_id);
  if (platform_status != 0) {
    log_debug("  [API] uninstall request failed: title=%s code=0x%08X",
              title_id, (uint32_t)platform_status);
    return EIO;
  }

  invalidate_app_db_title_cache();
  reset_title_attempts(title_id, NULL, NULL);
  if (source_missing)
    *scan_queued_out = request_scan_now("HTTP API missing source uninstall requested");
  log_debug("  [API] uninstall requested: title=%s", title_id);
  return 0;
}


void handle_uninstall(struct MHD_Connection *fd,
                             struct json_object *request) {
  const char *title_id = get_title_id(request);
  if (!title_id) {
    send_error_response(fd, 400, EINVAL,
                        "title_id must be a valid PS4 or PS5 title ID");
    return;
  }

  if (!sm_scanner_try_begin_external_mutation()) {
    send_operation_error_response(fd, EBUSY, "scanner_busy");
    return;
  }
  if (!sm_shellcore_try_begin_external_mutation()) {
    sm_scanner_end_external_mutation();
    send_operation_error_response(fd, EBUSY, "runtime_busy");
    return;
  }
  const char *error = NULL;
  bool scan_queued = false;
  int status = request_game_uninstall(title_id, &error, &scan_queued);
  sm_shellcore_end_external_mutation();
  sm_scanner_end_external_mutation();
  if (status != 0) {
    log_debug("  [API] uninstall blocked or failed: title=%s status=%d reason=%s",
              title_id, status, operation_error_message(status, error));
    send_operation_error_response(fd, status, error);
    return;
  }

  struct json_object *response = new_status_response(0);
  if (!response) {
    send_out_of_memory_response(fd);
    return;
  }
  if (!add_json_string(response, "title_id", title_id) ||
      !add_scan_queue_fields(response, scan_queued) ||
      !add_json_bool(response, "uninstall_requested", true)) {
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  (void)send_json_object(fd, 200, response);
  json_object_put(response);
}


void handle_content_uninstall(struct MHD_Connection *connection,
                                      struct json_object *request) {
  const char *title_id = get_title_id(request);
  struct json_object *kind_value = NULL, *cid_value = NULL;
  const char *kind = NULL, *cid = NULL;
  if (json_object_object_get_ex(request, "kind", &kind_value) &&
      json_object_is_type(kind_value, json_type_string))
    kind = json_object_get_string(kind_value);
  bool patch = kind && json_object_get_string_len(kind_value) == 5 && !strcmp(kind, "patch");
  bool dlc = kind && json_object_get_string_len(kind_value) == 3 && !strcmp(kind, "dlc");
  char dir_name[32] = {0};
  if (dlc && json_object_object_get_ex(request, "content_id", &cid_value) &&
      json_object_is_type(cid_value, json_type_string)) {
    cid = json_object_get_string(cid_value);
    size_t length = strlen(cid);
    if ((size_t)json_object_get_string_len(cid_value) != length ||
        !valid_game_dlc_content_id(cid, title_id)) {
      cid = NULL;
    }
    if (cid) strlcpy(dir_name, cid + 20, sizeof(dir_name));
  }
  if (!title_id || (!patch && !dlc) || (dlc && !cid)) {
    send_error_response(connection, 400, EINVAL,
                        "valid title_id, kind (patch/dlc), and matching DLC content_id required");
    return;
  }
  if (!sm_scanner_try_begin_external_mutation()) {
    send_operation_error_response(connection, EBUSY, "scanner_busy");
    return;
  }
  if (!sm_shellcore_try_begin_external_mutation()) {
    sm_scanner_end_external_mutation();
    send_operation_error_response(connection, EBUSY, "runtime_busy");
    return;
  }
  const char *error = runtime_mutation_block_reason();
  int status = error ? EBUSY : 0;
  int native_status = 0;
  // Serialize with storage submissions, including the PKG installation queue.
  pthread_mutex_lock(&g_storage_job.mutex);
  if (!status && (!g_storage_job.accepting ||
      storage_job_is_active(g_storage_job.state) || g_storage_job.pkg_queue_running)) {
    status = EBUSY; error = "storage_busy";
  }
  if (!status && sm_shellcore_title_is_protected(title_id)) {
    status = EBUSY; error = "game_active";
  }
  if (!status && (sm_shellcore_service_title_is_prepared(title_id) ||
      sm_shellcore_background_work_blocked() || is_data_mounted(title_id))) {
    status = EBUSY; error = "runtime_prepared";
  }
  if (!status && !is_installed(title_id)) status = ENOENT;
  if (!status && patch) {
    sm_game_cache_snapshot_entry_t package;
    if (!find_installed_pkg_game(title_id, &package))
      status = errno != 0 ? errno : ENOENT;
  }
  if (!status && dlc) {
    int installed = 0;
    native_status = sceAppInstUtilGetAddcontInstalledStatus(cid, &installed);
    if (native_status) status = EIO;
    else if (installed != SM_PKG_ADDCONT_INSTALLED) status = ENOENT;
  }
  if (!status) {
    native_status = patch ? sceAppInstUtilAppUnInstallPat(title_id) :
        sceAppInstUtilAppUnInstallAddcont(title_id, dir_name);
    if (native_status) status = EIO;
    else invalidate_app_db_title_cache();
  }
  pthread_mutex_unlock(&g_storage_job.mutex);
  sm_shellcore_end_external_mutation();
  sm_scanner_end_external_mutation();
  log_debug("  [API] content uninstall: title=%s kind=%s content=%s status=%d native=0x%08X",
            title_id, kind, cid ? cid : "", status, (uint32_t)native_status);
  if (status) {
    send_operation_error_response(connection, status, error);
    return;
  }
  struct json_object *response = new_status_response(0);
  if (!response || !add_json_string(response, "title_id", title_id) ||
      !add_json_string(response, "kind", kind) ||
      !add_json_bool(response, "uninstall_requested", true) ||
      (dlc && !add_json_string(response, "content_id", cid))) {
    if (response) json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  (void)send_json_object(connection, 200, response);
  json_object_put(response);
}


void handle_game_fakelib(struct MHD_Connection *connection,
                                 struct json_object *request) {
  const char *title_id = get_title_id(request);
  sm_fakelib_mode_t mode = SM_FAKELIB_DEFAULT;
  struct json_object *mode_value = NULL;
  struct json_object *global_value = NULL;
  bool update_global = json_object_object_get_ex(request, "ignore_global_fakelib",
                                                 &global_value);
  bool global_excluded = false;
  bool valid_policy;
  if (update_global) {
    valid_policy = json_object_is_type(global_value, json_type_boolean) &&
                   !json_object_object_get_ex(request, "mode", &mode_value) &&
                   !json_object_object_get_ex(request, "enabled", &mode_value);
    global_excluded = json_object_get_boolean(global_value);
  } else if (json_object_object_get_ex(request, "mode", &mode_value)) {
    valid_policy = json_object_is_type(mode_value, json_type_string) &&
                   sm_config_parse_fakelib_mode(
                       json_object_get_string(mode_value), &mode);
  } else {
    bool enabled = false;
    valid_policy = get_required_bool(request, "enabled", &enabled);
    mode = enabled ? SM_FAKELIB_FULL : SM_FAKELIB_DISABLED;
  }
  if (!title_id || !valid_policy) {
    send_error_response(connection, 400, EINVAL,
                        "title_id and a valid fakelib setting are required; "
                        "ignore_global_fakelib cannot be combined with mode or enabled");
    return;
  }
  if (strncmp(title_id, "PPSA", 4u) != 0) {
    sm_app_db_game_info_t *metadata = NULL;
    size_t count = 0;
    if (!app_db_game_info_snapshot(&metadata, &count)) {
      int status = errno != 0 ? errno : EIO;
      send_error_response(connection, operation_http_status(status), status,
                          strerror(status));
      return;
    }
    const sm_app_db_game_info_t *info = app_db_find_game_info(metadata, count,
                                                            title_id);
    bool ps5 = strcmp(game_platform_name(title_id, info), "ps5") == 0;
    free(metadata);
    if (!ps5) {
      send_error_response(connection, 400, EINVAL,
                          "fakelib settings are only available for PS5 games");
      return;
    }
  }
  sm_game_cache_snapshot_entry_t entry;
  if (!find_game_snapshot_by_title(title_id, &entry) &&
      (errno != ENOENT || !find_installed_pkg_game(title_id, &entry))) {
    int status = errno != 0 ? errno : ENOENT;
    send_error_response(connection, operation_http_status(status), status,
                        strerror(status));
    return;
  }
  bool saved = update_global
                   ? sm_config_set_title_global_fakelib_excluded(title_id, global_excluded)
                   : sm_config_set_title_fakelib_mode(title_id, mode);
  if (!saved) {
    int status = errno != 0 ? errno : EIO;
    send_error_response(connection, operation_http_status(status), status,
                        strerror(status));
    return;
  }
  runtime_config_t *cfg = sm_config_snapshot_new();
  if (!cfg) {
    send_out_of_memory_response(connection);
    return;
  }
  sm_fakelib_mode_t effective_mode = sm_config_title_fakelib_mode(cfg, title_id);
  bool enabled = effective_mode != SM_FAKELIB_DISABLED;
  struct json_object *response = new_status_response(0);
  if (!response || !add_json_string(response, "title_id", title_id) ||
      !add_json_bool(response, "fakelib_enabled", enabled) ||
      !add_json_bool(response, "ignore_global_fakelib",
                     sm_config_title_global_fakelib_excluded(cfg, title_id)) ||
      !add_json_string(response, "fakelib_mode",
                       sm_config_fakelib_mode_name(effective_mode)) ||
      !add_json_string(response, "fakelib_default_mode",
                       sm_config_fakelib_mode_name(cfg->fakelib_default_mode)) ||
      !add_json_string(response, "fakelib_mode_override",
                       sm_config_fakelib_mode_name(
                           sm_config_title_fakelib_override(cfg, title_id))) ||
      !add_json_bool(response, "fakelib_effective_enabled",
                     enabled && cfg->backport_fakelib_enabled) ||
      !add_json_bool(response, "saved", true) ||
      !add_json_bool(response, "applies_on_next_launch", true)) {
    free(cfg);
    if (response)
      json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  free(cfg);
  (void)send_json_object(connection, 200, response);
  json_object_put(response);
}


int count_titles_for_source(const char *physical_path,
                                   size_t *count_out) {
  *count_out = 0;
  sm_game_cache_snapshot_entry_t *snapshot = NULL;
  size_t count = 0;
  if (!sm_game_cache_snapshot(&snapshot, &count))
    return ENOMEM;
  for (size_t i = 0; i < count; ++i) {
    game_source_info_t info;
    if (resolve_game_source(&snapshot[i], &info) &&
        strcmp(info.physical_path, physical_path) == 0) {
      (*count_out)++;
    }
  }
  free(snapshot);
  return *count_out > 0 ? 0 : ENOENT;
}
