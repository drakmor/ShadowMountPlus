#include "sm_api_internal.h"


bool add_scan_queue_fields(struct json_object *response, bool queued) {
  const char *reason = "";
  if (queued) {
    if (runtime_sleep_mode_active())
      reason = "rest_mode";
    else if (sm_shellcore_background_work_blocked())
      reason = sm_game_lifecycle_has_active_game() ? "game_active"
                                                  : "runtime_prepared";
  }
  return add_json_bool(response, "scan_queued", queued) &&
         add_json_bool(response, "scan_deferred", reason[0] != '\0') &&
         add_json_string(response, "scan_deferred_reason", reason);
}


void handle_scan(struct MHD_Connection *fd,
                        struct json_object *request) {
  if (runtime_sleep_mode_active()) {
    send_operation_error_response(fd, EBUSY, "rest_mode");
    return;
  }

  bool reset_attempts = false;
  if (!get_optional_bool(request, "reset_attempts", false,
                         &reset_attempts)) {
    send_error_response(fd, 400, EINVAL, "reset_attempts must be boolean");
    return;
  }

  if (!request_scan_now_with_options("HTTP API request", reset_attempts)) {
    send_operation_error_response(fd, EBUSY, "rest_mode");
    return;
  }

  struct json_object *response = new_status_response(0);
  if (!response) {
    send_out_of_memory_response(fd);
    return;
  }
  if (!add_json_bool(response, "queued", true) ||
      !add_scan_queue_fields(response, true) ||
      !add_json_bool(response, "reset_attempts", reset_attempts)) {
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  (void)send_json_object(fd, 200, response);
  json_object_put(response);
}


typedef struct {
  struct json_object *paths;
  size_t count;
  bool allocation_failed;
} manual_list_json_ctx_t;


static bool append_manual_list_path(const char *path, void *ctx_ptr) {
  manual_list_json_ctx_t *ctx = ctx_ptr;
  if (!append_json_string(ctx->paths, path)) {
    ctx->allocation_failed = true;
    return false;
  }
  ctx->count++;
  return true;
}


void handle_manual_list(struct MHD_Connection *fd) {
  struct json_object *response = new_status_response(0);
  struct json_object *paths = json_object_new_array();
  if (!response || !paths) {
    if (response)
      json_object_put(response);
    if (paths)
      json_object_put(paths);
    send_out_of_memory_response(fd);
    return;
  }

  manual_list_json_ctx_t ctx = {
      .paths = paths,
  };
  errno = 0;
  bool completed = sm_manual_for_each_path(append_manual_list_path, &ctx);
  if (ctx.allocation_failed) {
    json_object_put(paths);
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  if (!completed && errno != ENOENT) {
    int status = errno != 0 ? errno : EIO;
    json_object_put(paths);
    json_object_put(response);
    send_error_response(fd, operation_http_status(status), status,
                        strerror(status));
    return;
  }

  if (!add_json_int(response, "count", (int64_t)ctx.count)) {
    json_object_put(paths);
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  if (!add_json_value(response, "paths", paths)) {
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  (void)send_json_object(fd, 200, response);
  json_object_put(response);
}


void handle_manual_update(struct MHD_Connection *fd,
                                 struct json_object *request,
                                 bool add) {
  char path[MAX_PATH];
  if (!get_manual_path(request, path)) {
    send_error_response(fd, 400, EINVAL,
                        "path must be a non-root absolute path");
    return;
  }

  bool changed = false;
  bool updated = add ? sm_manual_add_path(path, &changed)
                     : sm_manual_remove_path(path, &changed);
  if (!updated) {
    int status = errno != 0 ? errno : EIO;
    send_error_response(fd, operation_http_status(status), status,
                        strerror(status));
    return;
  }
  if (changed)
    request_scan_now(add ? "HTTP API manual source added"
                         : "HTTP API manual source removed");

  struct json_object *response = new_status_response(0);
  if (!response) {
    send_out_of_memory_response(fd);
    return;
  }
  if (!add_json_string(response, "path", path) ||
      !add_json_bool(response, "present", add) ||
      !add_json_bool(response, "changed", changed)) {
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  (void)send_json_object(fd, 200, response);
  json_object_put(response);
}


bool get_required_bool(struct json_object *request, const char *key,
                              bool *value_out) {
  struct json_object *value = NULL;
  if (!json_object_object_get_ex(request, key, &value) ||
      !json_object_is_type(value, json_type_boolean)) {
    return false;
  }
  *value_out = json_object_get_boolean(value) != 0;
  return true;
}


static bool get_log_max_bytes(struct MHD_Connection *connection,
                              struct json_object *request,
                              size_t *max_bytes_out) {
  *max_bytes_out = SM_API_LOG_DEFAULT_BYTES;
  struct json_object *value = NULL;
  if (!json_object_object_get_ex(request, "max_bytes", &value))
    return true;
  if (!json_object_is_type(value, json_type_int)) {
    send_error_response(connection, 400, EINVAL,
                        "max_bytes must be an integer");
    return false;
  }
  int64_t requested = json_object_get_int64(value);
  if (requested < 4096 || requested > SM_API_LOG_MAX_BYTES) {
    send_error_response(connection, 400, EINVAL,
                        "max_bytes must be in range 4096..262144");
    return false;
  }
  *max_bytes_out = (size_t)requested;
  return true;
}


static void send_log_tail_response(struct MHD_Connection *connection,
                                   char *content, size_t returned_bytes,
                                   size_t total_bytes,
                                   const char *total_bytes_key) {
  struct json_object *response = new_status_response(0);
  struct json_object *content_value =
      json_object_new_string_len(content, (int)returned_bytes);
  free(content);
  if (!response || !content_value) {
    if (content_value)
      json_object_put(content_value);
    if (response)
      json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  if (!add_json_value(response, "content", content_value) ||
      !add_json_int(response, total_bytes_key, (int64_t)total_bytes) ||
      !add_json_int(response, "returned_bytes", (int64_t)returned_bytes) ||
      !add_json_bool(response, "truncated", total_bytes > returned_bytes)) {
    json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  (void)send_json_object(connection, 200, response);
  json_object_put(response);
}


bool smb_request_string(struct json_object *request, const char *key,
                                 char *out, size_t size, bool required) {
  struct json_object *value;
  if(!json_object_object_get_ex(request,key,&value)) return !required;
  if(!json_object_is_type(value,json_type_string)) return false;
  const char *text=json_object_get_string(value);
  if(strlen(text) != (size_t)json_object_get_string_len(value) || strlen(text) >= size) return false;
  strlcpy(out,text,size); return true;
}


void handle_smb(struct MHD_Connection *connection, struct json_object *request) {
  char action[16]="list", previous[64]="", name[64]="";
  if(!smb_request_string(request,"action",action,sizeof(action),false) ||
      !smb_request_string(request,"previous_name",previous,sizeof(previous),false) ||
      !smb_request_string(request,"name",name,sizeof(name),false)) {
    send_error_response(connection,400,EINVAL,"invalid SMB fields"); return;
  }
  int status=0;
  uint16_t dialect=0;
  if(strcmp(action,"list")) {
    if(strcmp(action,"save") && strcmp(action,"remove") && strcmp(action,"check")) {
      send_error_response(connection,400,EINVAL,"invalid SMB action"); return;
    }
    sm_smb_connection_t c={0};
    if(!strcmp(action,"remove")) {
      if(!name[0]) status=EINVAL;
    } else {
      struct json_object *value;
      if(previous[0]) status=sm_smb_get(previous,&c);
      if(!status && (!smb_request_string(request,"name",c.name,sizeof(c.name),true) ||
          !smb_request_string(request,"path",c.path,sizeof(c.path),true) ||
          !smb_request_string(request,"username",c.username,sizeof(c.username),false) ||
          !smb_request_string(request,"password",c.password,sizeof(c.password),false))) status=EINVAL;
      if(!previous[0]) c.active=true;
      if(!status && json_object_object_get_ex(request,"active",&value)) {
        if(!json_object_is_type(value,json_type_boolean)) status=EINVAL;
        else c.active=json_object_get_boolean(value);
      }
      if(!status && json_object_object_get_ex(request,"read_only",&value)) {
        if(!json_object_is_type(value,json_type_boolean)) status=EINVAL;
        else c.read_only=json_object_get_boolean(value);
      }
      if(!status) status=sm_smb_validate(&c);
    }
    if(!status && !strcmp(action,"check")) status=sm_smb_check(&c,&dialect);
    else if(!status) {
      pthread_mutex_lock(&g_storage_job.mutex);
      if(storage_job_is_active(g_storage_job.state) || g_storage_job.pkg_queue_running || g_storage_job.pkg_queue_count) status=EBUSY;
      else status=!strcmp(action,"remove") ? sm_smb_remove(name) : sm_smb_save(previous,&c);
      pthread_mutex_unlock(&g_storage_job.mutex);
    }
    memset(&c,0,sizeof(c));
    if(status) {
      if(status == EBUSY) send_operation_error_response(connection,status,"storage_busy");
      else send_error_response(connection,operation_http_status(status),status,strerror(status));
      return;
    }
  }
  struct json_object *response=new_status_response(0), *items=json_object_new_array();
  sm_smb_connection_t *connections=calloc(SM_SMB_CONNECTIONS_MAX,sizeof(*connections));
  if(!response || !items || !connections) goto oom;
  size_t count=sm_smb_snapshot(connections);
  for(size_t i=0;i<count;++i) {
    struct json_object *item=json_object_new_object();
    if(!item || !add_json_string(item,"name",connections[i].name) ||
        !add_json_string(item,"path",connections[i].path) || !add_json_string(item,"username",connections[i].username) ||
        !add_json_bool(item,"active",connections[i].active) ||
        !add_json_bool(item,"read_only",connections[i].read_only) ||
        !add_json_bool(item,"password_set",connections[i].password[0] != 0) || json_object_array_add(items,item)) {
      if (item) json_object_put(item);
      goto oom;
    }
  }
  memset(connections,0,SM_SMB_CONNECTIONS_MAX*sizeof(*connections)); free(connections); connections=NULL;
  if(!add_json_int(response,"dialect",dialect)) goto oom;
  if(!add_json_value(response,"connections",items)) { items=NULL; goto oom; }
  (void)send_json_object(connection,200,response); json_object_put(response); return;
oom:
  if(connections) { memset(connections,0,SM_SMB_CONNECTIONS_MAX*sizeof(*connections)); free(connections); }
  if(response) json_object_put(response);
  if(items) json_object_put(items);
  send_out_of_memory_response(connection);
}


void handle_settings(struct MHD_Connection *connection) {
  const sm_config_options_t cfg = sm_config_options();
  struct json_object *response = new_status_response(0);
  struct json_object *scan_paths = json_object_new_array();
  if (!response || !scan_paths) {
    if (response)
      json_object_put(response);
    if (scan_paths)
      json_object_put(scan_paths);
    send_out_of_memory_response(connection);
    return;
  }

  size_t count = 0;
  int custom_path_count = get_custom_scan_path_count();
  for (int i = 0; i < custom_path_count; ++i) {
    char path[MAX_PATH];
    if (!get_custom_scan_path(i, path))
      continue;
    if (!append_json_string(scan_paths, path)) {
      json_object_put(scan_paths);
      json_object_put(response);
      send_out_of_memory_response(connection);
      return;
    }
    count++;
  }

  if (!add_json_value(response, "scan_paths", scan_paths) ||
      !add_json_bool(response, "api_enabled", cfg.api_enabled) ||
      !add_json_bool(response, "allow_lan_access",
                     strncmp(cfg.api_bind_address, "127.", 4) != 0) ||
      !add_json_bool(response, "debug", cfg.debug_enabled) ||
      !add_json_bool(response, "quiet_mode", cfg.quiet_mode) ||
      !add_json_bool(response, "update_emulators",
                     cfg.update_emulators_enabled) ||
      !add_json_string(response, "fakelib_default_mode",
                       sm_config_fakelib_mode_name(cfg.fakelib_default_mode)) ||
      !add_json_bool(response, "auto_update_ampr",
                     cfg.auto_update_ampr_enabled) ||
      !add_json_bool(response, "auto_remove_missing_games",
                     cfg.auto_remove_missing_games) ||
      !add_json_int(response, "auto_remove_missing_delay_seconds",
                    cfg.auto_remove_missing_delay_seconds) ||
      !add_json_int(response, "fan_target_temperature",
                    cfg.fan_target_temperature_c) ||
      !add_json_int(response, "scan_path_count", (int64_t)count)) {
    json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  (void)send_json_object(connection, 200, response);
  json_object_put(response);
}


void handle_settings_update(struct MHD_Connection *connection,
                                   struct json_object *request) {
  const sm_config_options_t current_cfg = sm_config_options();
  bool debug_enabled = false;
  bool quiet_mode = false;
  bool update_emulators = false;
  bool auto_update_ampr = current_cfg.auto_update_ampr_enabled;
  bool auto_remove_missing_games = current_cfg.auto_remove_missing_games;
  bool allow_lan_access = false;
  sm_fakelib_mode_t fakelib_default_mode = current_cfg.fakelib_default_mode;
  struct json_object *mode_value = NULL;
  struct json_object *remove_delay_value = NULL;
  struct json_object *fan_value = NULL;
  struct json_object *paths_value = NULL;
  if (!get_required_bool(request, "debug", &debug_enabled) ||
      !get_required_bool(request, "quiet_mode", &quiet_mode) ||
      !get_required_bool(request, "update_emulators", &update_emulators) ||
      !get_optional_bool(request, "auto_update_ampr",
                         current_cfg.auto_update_ampr_enabled,
                         &auto_update_ampr) ||
      !get_optional_bool(request, "auto_remove_missing_games",
                         current_cfg.auto_remove_missing_games,
                         &auto_remove_missing_games) ||
      !get_required_bool(request, "allow_lan_access", &allow_lan_access) ||
      !json_object_object_get_ex(request, "fan_target_temperature",
                                 &fan_value) ||
      !json_object_is_type(fan_value, json_type_int) ||
      !json_object_object_get_ex(request, "scan_paths", &paths_value) ||
      !json_object_is_type(paths_value, json_type_array)) {
    send_error_response(connection, 400, EINVAL,
                        "settings fields have invalid types");
    return;
  }

  if (json_object_object_get_ex(request, "fakelib_default_mode", &mode_value) &&
      (!json_object_is_type(mode_value, json_type_string) ||
       !sm_config_parse_fakelib_mode(json_object_get_string(mode_value),
                                    &fakelib_default_mode) ||
       fakelib_default_mode == SM_FAKELIB_DEFAULT)) {
    send_error_response(connection, 400, EINVAL,
                        "fakelib_default_mode must be full, emulators or disabled");
    return;
  }

  int64_t remove_delay_int = current_cfg.auto_remove_missing_delay_seconds;
  if (json_object_object_get_ex(request,
                                "auto_remove_missing_delay_seconds",
                                &remove_delay_value)) {
    if (!json_object_is_type(remove_delay_value, json_type_int)) {
      send_error_response(connection, 400, EINVAL,
                          "settings fields have invalid types");
      return;
    }
    remove_delay_int = json_object_get_int64(remove_delay_value);
  }
  if (remove_delay_int < MIN_AUTO_REMOVE_MISSING_DELAY_SECONDS ||
      remove_delay_int > MAX_AUTO_REMOVE_MISSING_DELAY_SECONDS) {
    send_error_response(
        connection, 400, EINVAL,
        "auto_remove_missing_delay_seconds must be 1..86400");
    return;
  }

  int64_t fan_value_int = json_object_get_int64(fan_value);
  if (fan_value_int < 0 || fan_value_int > UINT32_MAX ||
      (fan_value_int != FAN_TARGET_TEMPERATURE_SYSTEM &&
       (fan_value_int < MIN_FAN_TARGET_TEMPERATURE_C ||
        fan_value_int > MAX_FAN_TARGET_TEMPERATURE_C))) {
    send_error_response(connection, 400, EINVAL,
                        "fan_target_temperature must be 0 or 50..91");
    return;
  }

  size_t path_count = json_object_array_length(paths_value);
  if (path_count > MAX_SCAN_PATHS) {
    send_error_response(connection, 400, EINVAL, "too many scan paths");
    return;
  }
  const char **paths = path_count > 0 ? calloc(path_count, sizeof(*paths))
                                      : NULL;
  if (path_count > 0 && !paths) {
    send_out_of_memory_response(connection);
    return;
  }
  bool valid = true;
  for (size_t i = 0; i < path_count; ++i) {
    struct json_object *item = json_object_array_get_idx(paths_value, i);
    if (!item || !json_object_is_type(item, json_type_string)) {
      valid = false;
      break;
    }
    paths[i] = json_object_get_string(item);
  }
  if (!valid || !sm_config_write_web_settings(
                    debug_enabled, quiet_mode, update_emulators,
                    auto_update_ampr, auto_remove_missing_games,
                    (uint32_t)remove_delay_int,
                    allow_lan_access,
                    (uint32_t)fan_value_int, paths, path_count,
                    fakelib_default_mode)) {
    int status = valid && errno != 0 ? errno : EINVAL;
    free(paths);
    send_error_response(connection, operation_http_status(status), status,
                        strerror(status));
    return;
  }
  free(paths);

  // The config vnode event reloads the new topology first and then schedules
  // its full scan. Queuing an immediate scan here would race that reload and
  // scan the previous (often default) roots once more.

  struct json_object *response = new_status_response(0);
  if (!response || !add_json_bool(response, "saved", true) ||
      !add_json_bool(response, "reload_queued", true)) {
    if (response)
      json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  (void)send_json_object(connection, 200, response);
  json_object_put(response);
}


void handle_debug_log(struct MHD_Connection *connection,
                             struct json_object *request) {
  size_t max_bytes;
  if (!get_log_max_bytes(connection, request, &max_bytes))
    return;

  int fd = open(LOG_FILE, O_RDONLY);
  struct stat st;
  if (fd < 0 && errno != ENOENT) {
    int status = errno != 0 ? errno : EIO;
    send_error_response(connection, operation_http_status(status), status,
                        strerror(status));
    return;
  }
  memset(&st, 0, sizeof(st));
  if (fd >= 0 && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))) {
    int status = errno != 0 ? errno : EIO;
    (void)close(fd);
    send_error_response(connection, operation_http_status(status), status,
                        strerror(status));
    return;
  }
  uint64_t file_size = st.st_size > 0 ? (uint64_t)st.st_size : 0;
  size_t read_size = file_size > max_bytes ? max_bytes : (size_t)file_size;
  char *content = malloc(read_size + 1u);
  if (!content) {
    if (fd >= 0)
      (void)close(fd);
    send_out_of_memory_response(connection);
    return;
  }
  size_t offset = 0;
  int read_status = 0;
  off_t file_offset = (off_t)(file_size - read_size);
  while (fd >= 0 && offset < read_size) {
    ssize_t count = pread(fd, content + offset, read_size - offset,
                          file_offset + (off_t)offset);
    if (count < 0 && errno == EINTR)
      continue;
    if (count < 0) {
      read_status = errno != 0 ? errno : EIO;
      break;
    }
    if (count == 0)
      break;
    offset += (size_t)count;
  }
  if (fd >= 0)
    (void)close(fd);
  if (read_status != 0) {
    free(content);
    send_error_response(connection, operation_http_status(read_status),
                        read_status, strerror(read_status));
    return;
  }
  if (file_size > read_size && offset > 0) {
    char *newline = memchr(content, '\n', offset);
    if (newline) {
      size_t discard = (size_t)(newline - content) + 1u;
      memmove(content, content + discard, offset - discard);
      offset -= discard;
    }
  }
  content[offset] = '\0';

  send_log_tail_response(connection, content, offset, (size_t)file_size,
                         "file_size");
}


void handle_kernel_log(struct MHD_Connection *connection,
                              struct json_object *request) {
  size_t max_bytes;
  if (!get_log_max_bytes(connection, request, &max_bytes))
    return;

  char *content = NULL;
  size_t returned_bytes = 0;
  size_t total_bytes = 0;
  int status = sm_mdbg_get_log_tail(max_bytes, &content, &returned_bytes,
                                    &total_bytes);
  if (status != 0) {
    send_error_response(connection, operation_http_status(status), status,
                        strerror(status));
    return;
  }

  send_log_tail_response(connection, content, returned_bytes, total_bytes,
                         "total_bytes");
}
