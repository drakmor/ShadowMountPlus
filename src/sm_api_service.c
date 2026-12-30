#include "sm_api_internal.h"

extern unsigned char web_index_html[];
extern unsigned int web_index_html_len;
extern unsigned char smp_icon_png[];
extern unsigned int smp_icon_png_len;

int sceKernelConvertUtcToLocaltime(time_t utc, time_t *local, void *timezone,
                                   int32_t *dst_seconds);



typedef struct {
  pthread_t thread;
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  bool started;
  bool stop_requested;
  bool restart_requested;
  struct MHD_Daemon *daemon;
  char bind_address[MAX_API_BIND_ADDRESS];
  uint16_t port;
} sm_api_service_state_t;


typedef struct {
  int fd;
} sm_file_response_t;


static sm_api_service_state_t g_api = {
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .cond = PTHREAD_COND_INITIALIZER,
};


static uint32_t next_retry_delay_ms(uint32_t current) {
  if (current >= SM_API_RETRY_MAX_MS)
    return SM_API_RETRY_MAX_MS;
  if (current > SM_API_RETRY_MAX_MS / 2u)
    return SM_API_RETRY_MAX_MS;
  return current * 2u;
}


static bool wait_until_runtime_awake(void) {
  pthread_mutex_lock(&g_api.mutex);
  while (!g_api.stop_requested && runtime_sleep_mode_active()) {
    int rc = pthread_cond_wait(&g_api.cond, &g_api.mutex);
    if (rc != 0) {
      log_debug("  [API] sleep wait failed: %s", strerror(rc));
      pthread_mutex_unlock(&g_api.mutex);
      return false;
    }
  }
  bool keep_running = !g_api.stop_requested;
  if (keep_running)
    g_api.restart_requested = false;
  pthread_mutex_unlock(&g_api.mutex);
  return keep_running;
}


static bool wait_for_listener_event(uint32_t delay_ms) {
  struct timespec deadline;
  if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
    sceKernelUsleep(SM_API_RETRY_INITIAL_MS * 1000u);
    pthread_mutex_lock(&g_api.mutex);
    bool keep_running = !g_api.stop_requested;
    pthread_mutex_unlock(&g_api.mutex);
    return keep_running;
  }

  deadline.tv_sec += (time_t)(delay_ms / 1000u);
  deadline.tv_nsec += (long)(delay_ms % 1000u) * 1000000l;
  if (deadline.tv_nsec >= 1000000000l) {
    deadline.tv_sec++;
    deadline.tv_nsec -= 1000000000l;
  }

  pthread_mutex_lock(&g_api.mutex);
  int wait_status = 0;
  while (!g_api.stop_requested && !g_api.restart_requested &&
         !runtime_sleep_mode_active()) {
    wait_status =
        pthread_cond_timedwait(&g_api.cond, &g_api.mutex, &deadline);
    if (wait_status != 0)
      break;
  }
  if (wait_status != 0 && wait_status != ETIMEDOUT) {
    log_debug("  [API] listener wait failed: %s", strerror(wait_status));
    g_api.stop_requested = true;
  }
  bool keep_running = !g_api.stop_requested;
  pthread_mutex_unlock(&g_api.mutex);
  return keep_running;
}


static bool add_security_headers(struct MHD_Response *response,
                                 bool deny_framing) {
  if (MHD_add_response_header(response, "X-Content-Type-Options", "nosniff") !=
      MHD_YES)
    return false;
  if (deny_framing &&
      MHD_add_response_header(response, "X-Frame-Options", "DENY") != MHD_YES)
    return false;
  return true;
}

static bool add_cors_header_if_enabled(struct MHD_Response *response) {
  if (!sm_config_options().api_allow_cors)
    return true;
  return MHD_add_response_header(response,
                                 MHD_HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN,
                                 "*") == MHD_YES;
}

bool add_common_response_headers(struct MHD_Response *response) {
  return add_cors_header_if_enabled(response) &&
         add_security_headers(response, true) &&
         MHD_add_response_header(response, MHD_HTTP_HEADER_CONNECTION,
                                 "close") == MHD_YES;
}


static bool send_json_text(struct MHD_Connection *connection, int http_status,
                           const char *body, size_t body_size, bool keep_alive) {
  struct MHD_Response *response = MHD_create_response_from_buffer(
      body_size, (void *)body, MHD_RESPMEM_MUST_COPY);
  if (!response)
    return false;
  time_t now = time(NULL);
  time_t local = now;
  char local_time[32];
  if (sceKernelConvertUtcToLocaltime(now, &local, NULL, NULL) == 0) {
    // Shifted Unix seconds encode the console's wall clock, including DST.
    snprintf(local_time, sizeof(local_time), "%lld", (long long)local);
    (void)MHD_add_response_header(response, "X-ShadowMount-Local-Time",
                                  local_time);
  }
  bool ready = (keep_alive
                    ? (add_cors_header_if_enabled(response) &&
                       add_security_headers(response, true))
                    : add_common_response_headers(response)) &&
               MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE,
                                       "application/json") == MHD_YES &&
               MHD_add_response_header(response, MHD_HTTP_HEADER_CACHE_CONTROL,
                                       "no-store") == MHD_YES;
  enum MHD_Result result =
      ready ? MHD_queue_response(connection, (unsigned int)http_status,
                                 response)
            : MHD_NO;
  MHD_destroy_response(response);
  return result == MHD_YES;
}


static bool send_preflight_response(struct MHD_Connection *connection) {
  struct MHD_Response *response =
      MHD_create_response_from_buffer(0, NULL, MHD_RESPMEM_PERSISTENT);
  if (!response)
    return false;
  bool allow_cors = sm_config_options().api_allow_cors;
  bool ready = add_security_headers(response, true) &&
               MHD_add_response_header(response, MHD_HTTP_HEADER_CONNECTION,
                                       "close") == MHD_YES;
  if (ready && allow_cors) {
    ready = MHD_add_response_header(
                response, MHD_HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN,
                "*") == MHD_YES &&
            MHD_add_response_header(
                response, MHD_HTTP_HEADER_ACCESS_CONTROL_ALLOW_METHODS,
                "GET, POST, OPTIONS") == MHD_YES &&
            MHD_add_response_header(
                response, MHD_HTTP_HEADER_ACCESS_CONTROL_ALLOW_HEADERS,
                "Content-Type, Authorization") == MHD_YES &&
            MHD_add_response_header(
                response, "Access-Control-Allow-Private-Network",
                "true") == MHD_YES &&
            MHD_add_response_header(response, "Access-Control-Max-Age",
                                    "86400") == MHD_YES;
  }
  enum MHD_Result result =
      ready ? MHD_queue_response(connection, MHD_HTTP_NO_CONTENT, response)
            : MHD_NO;
  MHD_destroy_response(response);
  return result == MHD_YES;
}

static bool constant_time_equals(const char *a, const char *b) {
  size_t len_a = strlen(a);
  size_t len_b = strlen(b);
  unsigned char diff = (len_a == len_b) ? 0u : 1u;
  size_t max_len = len_a < len_b ? len_a : len_b;
  for (size_t i = 0; i < max_len; ++i)
    diff |= (unsigned char)(a[i] ^ b[i]);
  return diff == 0;
}

static bool origin_matches_host(struct MHD_Connection *connection) {
  const char *origin = MHD_lookup_connection_value(
      connection, MHD_HEADER_KIND, "Origin");
  if (!origin || origin[0] == '\0')
    return true;
  const char *host = MHD_lookup_connection_value(
      connection, MHD_HEADER_KIND, "Host");
  if (!host || host[0] == '\0')
    return false;
  const char *authority = origin;
  if (strncasecmp(authority, "http://", 7) == 0)
    authority += 7;
  else if (strncasecmp(authority, "https://", 8) == 0)
    authority += 8;
  else
    return false;
  size_t auth_len = strcspn(authority, "/?#");
  return auth_len > 0 && auth_len == strlen(host) &&
         strncasecmp(authority, host, auth_len) == 0;
}

static bool api_request_authorized(struct MHD_Connection *connection,
                                   const char *url, const char *method) {
  if (strcmp(method, MHD_HTTP_METHOD_OPTIONS) == 0 ||
      (strcmp(method, MHD_HTTP_METHOD_GET) == 0 &&
       (strcmp(url, SM_API_ROUTE_INDEX) == 0 ||
        strcmp(url, SM_API_ROUTE_FAVICON) == 0)))
    return true;

  char token[MAX_API_AUTH_TOKEN];
  bool required = sm_config_api_auth_token(token);
  if (!required) {
    memset(token, 0, sizeof(token));
    return true;
  }

  bool ok = false;
  const char *auth = MHD_lookup_connection_value(
      connection, MHD_HEADER_KIND, "Authorization");
  if (auth && strncasecmp(auth, "Bearer ", 7) == 0)
    ok = constant_time_equals(auth + 7, token);
  if (!ok && strcmp(method, MHD_HTTP_METHOD_GET) == 0 &&
      (strcmp(url, SM_API_ROUTE_GAME_ICON) == 0 ||
       strcmp(url, SM_API_ROUTE_PACKAGE_ICON) == 0)) {
    const char *query_token = MHD_lookup_connection_value(
        connection, MHD_GET_ARGUMENT_KIND, "auth");
    if (query_token)
      ok = constant_time_equals(query_token, token);
  }
  memset(token, 0, sizeof(token));
  return ok;
}

static bool send_auth_required_response(struct MHD_Connection *connection) {
  static const char body[] =
      "{\"status\":13,\"error\":\"authentication required\","
      "\"error_reason\":\"auth_required\"}";
  struct MHD_Response *response = MHD_create_response_from_buffer(
      sizeof(body) - 1u, (void *)body, MHD_RESPMEM_PERSISTENT);
  if (!response)
    return false;
  bool ready = add_common_response_headers(response) &&
               MHD_add_response_header(response,
                                       "WWW-Authenticate",
                                       "Bearer realm=\"ShadowMountPlus\"") == MHD_YES &&
               MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE,
                                       "application/json") == MHD_YES &&
               MHD_add_response_header(response, MHD_HTTP_HEADER_CACHE_CONTROL,
                                       "no-store") == MHD_YES;
  enum MHD_Result result =
      ready ? MHD_queue_response(connection, 401u, response)
            : MHD_NO;
  MHD_destroy_response(response);
  return result == MHD_YES;
}


bool send_json_object(struct MHD_Connection *connection,
                             int http_status,
                             struct json_object *response) {
  const char *body =
      json_object_to_json_string_ext(response, JSON_C_TO_STRING_PLAIN);
  if (!body)
    return false;
  return send_json_text(connection, http_status, body, strlen(body), false);
}


bool send_stream_json_object(struct MHD_Connection *connection,
                                    struct json_object *response) {
  const char *body = json_object_to_json_string_ext(response, JSON_C_TO_STRING_PLAIN);
  return body && send_json_text(connection, 200, body, strlen(body), true);
}


static ssize_t read_file_response(void *cls, uint64_t pos, char *buf,
                                  size_t max) {
  sm_file_response_t *file = cls;
  off_t offset = (off_t)pos;
  if (!file || file->fd < 0 || (uint64_t)offset != pos)
    return MHD_CONTENT_READER_END_WITH_ERROR;

  ssize_t read_size;
  do {
    read_size = pread(file->fd, buf, max, offset);
  } while (read_size < 0 && errno == EINTR);
  return read_size > 0 ? read_size : MHD_CONTENT_READER_END_WITH_ERROR;
}


static void free_file_response(void *cls) {
  sm_file_response_t *file = cls;
  if (!file)
    return;
  if (file->fd >= 0)
    (void)close(file->fd);
  free(file);
}


bool send_file_response(struct MHD_Connection *connection, int fd,
                               uint64_t size, const char *content_type,
                               const char *cache_control) {
  sm_file_response_t *file = malloc(sizeof(*file));
  if (!file) {
    (void)close(fd);
    return false;
  }
  file->fd = fd;
  struct MHD_Response *response = MHD_create_response_from_callback(
      size, 64u * 1024u, read_file_response, file, free_file_response);
  if (!response) {
    free_file_response(file);
    return false;
  }
  bool ready = add_common_response_headers(response) &&
               MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE,
                                       content_type) == MHD_YES &&
               MHD_add_response_header(response, MHD_HTTP_HEADER_CACHE_CONTROL,
                                       cache_control) == MHD_YES;
  enum MHD_Result result =
      ready ? MHD_queue_response(connection, MHD_HTTP_OK, response) : MHD_NO;
  MHD_destroy_response(response);
  return result == MHD_YES;
}


static bool send_embedded_response(struct MHD_Connection *connection,
                                    const void *data, size_t data_size,
                                    const char *content_type,
                                    const char *cache_control) {
  struct MHD_Response *response = MHD_create_response_from_buffer(
      data_size, (void *)data, MHD_RESPMEM_PERSISTENT);
  if (!response)
    return false;
  bool ready = add_common_response_headers(response) &&
               MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE,
                                       content_type) == MHD_YES &&
               MHD_add_response_header(response, MHD_HTTP_HEADER_CACHE_CONTROL,
                                       cache_control) == MHD_YES;
  enum MHD_Result result =
      ready ? MHD_queue_response(connection, MHD_HTTP_OK, response) : MHD_NO;
  MHD_destroy_response(response);
  return result == MHD_YES;
}


bool add_json_value(struct json_object *object, const char *key,
                           struct json_object *value) {
  if (!value)
    return false;
  if (json_object_object_add_ex(object, key, value,
                                JSON_C_OBJECT_ADD_CONSTANT_KEY) == 0) {
    return true;
  }
  json_object_put(value);
  return false;
}


bool add_json_int(struct json_object *object, const char *key,
                         int64_t value) {
  return add_json_value(object, key, json_object_new_int64(value));
}


bool add_json_double(struct json_object *object, const char *key,
                            double value) {
  return add_json_value(object, key, json_object_new_double(value));
}


bool add_json_bool(struct json_object *object, const char *key,
                          bool value) {
  return add_json_value(object, key, json_object_new_boolean(value));
}


bool add_json_string(struct json_object *object, const char *key,
                            const char *value) {
  return add_json_value(object, key, json_object_new_string(value));
}


bool append_json_string(struct json_object *array, const char *value) {
  struct json_object *item = json_object_new_string(value);
  if (!item)
    return false;
  if (json_object_array_add(array, item) == 0)
    return true;
  json_object_put(item);
  return false;
}


struct json_object *new_status_response(int status) {
  struct json_object *response = json_object_new_object();
  if (response && !add_json_int(response, "status", status)) {
    json_object_put(response);
    return NULL;
  }
  return response;
}


bool send_out_of_memory_response(struct MHD_Connection *connection) {
  static const char body[] =
      "{\"status\":12,\"error\":\"out of memory\"}";
  return send_json_text(connection, 500, body, sizeof(body) - 1u, false);
}


bool send_error_response(struct MHD_Connection *connection,
                                int http_status, int status,
                                const char *message) {
  struct json_object *response = new_status_response(status);
  if (!response)
    return send_out_of_memory_response(connection);
  if (!add_json_string(response, "error", message)) {
    json_object_put(response);
    return send_out_of_memory_response(connection);
  }
  bool sent = send_json_object(connection, http_status, response);
  json_object_put(response);
  return sent;
}


static bool is_json_content_type(const char *value) {
  static const char media_type[] = "application/json";
  size_t size = sizeof(media_type) - 1u;
  if (strncasecmp(value, media_type, size) != 0)
    return false;
  value += size;
  while (*value == ' ' || *value == '\t')
    value++;
  return *value == '\0' || *value == ';';
}


bool parse_content_length(const char *value, size_t *size_out) {
  if (!value || !size_out || value[0] == '\0' || value[0] == '-')
    return false;
  errno = 0;
  char *end = NULL;
  unsigned long long parsed = strtoull(value, &end, 10);
  if (errno != 0 || end == value || *end != '\0' || parsed > SIZE_MAX)
    return false;
  *size_out = (size_t)parsed;
  return true;
}


static struct json_object *parse_request_json(const sm_http_request_t *request) {
  struct json_tokener *tokener = json_tokener_new_ex(16);
  if (!tokener)
    return NULL;
  json_tokener_set_flags(tokener, JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
  struct json_object *root =
      json_tokener_parse_ex(tokener, request->body, (int)request->body_size);
  enum json_tokener_error error = json_tokener_get_error(tokener);
  size_t parsed_size = json_tokener_get_parse_end(tokener);
  while (parsed_size < request->body_size &&
         isspace((unsigned char)request->body[parsed_size])) {
    parsed_size++;
  }
  bool valid = error == json_tokener_success && root != NULL &&
               parsed_size == request->body_size &&
               json_object_is_type(root, json_type_object);
  json_tokener_free(tokener);
  if (!valid) {
    if (root)
      json_object_put(root);
    return NULL;
  }
  return root;
}


const char *get_title_id(struct json_object *request) {
  struct json_object *value = NULL;
  if (!json_object_object_get_ex(request, "title_id", &value) ||
      !json_object_is_type(value, json_type_string) ||
      json_object_get_string_len(value) != 9) {
    return NULL;
  }
  const char *title_id = json_object_get_string(value);
  return is_supported_game_title_id(title_id) ? title_id : NULL;
}


bool get_manual_path(struct json_object *request,
                            char path_out[MAX_PATH]) {
  struct json_object *value = NULL;
  if (!json_object_object_get_ex(request, "path", &value) ||
      !json_object_is_type(value, json_type_string)) {
    return false;
  }
  return sm_manual_normalize_path(json_object_get_string(value), path_out);
}


bool get_mount_mode(struct json_object *request, bool *present_out,
                           bool *read_only_out) {
  *present_out = false;
  struct json_object *value = NULL;
  if (!json_object_object_get_ex(request, "mode", &value))
    return true;
  if (!json_object_is_type(value, json_type_string))
    return false;

  const char *mode = json_object_get_string(value);
  if (strcmp(mode, "ro") == 0 || strcmp(mode, "r/o") == 0) {
    *read_only_out = true;
  } else if (strcmp(mode, "rw") == 0 || strcmp(mode, "r/w") == 0) {
    *read_only_out = false;
  } else {
    return false;
  }
  *present_out = true;
  return true;
}


bool get_optional_bool(struct json_object *request, const char *key,
                              bool default_value, bool *value_out) {
  struct json_object *value = NULL;
  if (!json_object_object_get_ex(request, key, &value)) {
    *value_out = default_value;
    return true;
  }
  if (!json_object_is_type(value, json_type_boolean))
    return false;
  *value_out = json_object_get_boolean(value) != 0;
  return true;
}


bool get_optional_job_id(struct json_object *request, bool required,
                                uint64_t *job_id_out) {
  struct json_object *value = NULL;
  if (!json_object_object_get_ex(request, "job_id", &value)) {
    *job_id_out = 0;
    return !required;
  }
  if (!json_object_is_type(value, json_type_int))
    return false;
  int64_t job_id = json_object_get_int64(value);
  if (job_id <= 0)
    return false;
  *job_id_out = (uint64_t)job_id;
  return true;
}


const char *get_destination_dir(struct json_object *request) {
  struct json_object *value = NULL;
  if (!json_object_object_get_ex(request, "destination_dir", &value) ||
      !json_object_is_type(value, json_type_string)) {
    return NULL;
  }
  const char *path = json_object_get_string(value);
  size_t size = strlen(path);
  return size > 1u && size < MAX_PATH && (path[0] == '/' || sm_smb_path(path)) ? path : NULL;
}


typedef struct {
  size_t size;
  bool too_large;
} http_header_size_ctx_t;


static enum MHD_Result count_http_header_size(void *ctx_ptr,
                                              enum MHD_ValueKind kind,
                                              const char *key,
                                              const char *value) {
  (void)kind;
  http_header_size_ctx_t *ctx = ctx_ptr;
  size_t key_size = key ? strlen(key) : 0;
  size_t value_size = value ? strlen(value) : 0;
  if (key_size > SM_API_MAX_HTTP_HEADER_SIZE - ctx->size ||
      value_size > SM_API_MAX_HTTP_HEADER_SIZE - ctx->size - key_size ||
      4u > SM_API_MAX_HTTP_HEADER_SIZE - ctx->size - key_size - value_size) {
    ctx->too_large = true;
    return MHD_NO;
  }
  ctx->size += key_size + value_size + 4u;
  return MHD_YES;
}


static bool http_headers_fit(struct MHD_Connection *connection,
                             const char *url, const char *method,
                             const char *version) {
  http_header_size_ctx_t ctx = {0};
  size_t request_line_size = strlen(method) + strlen(url) + strlen(version) + 4u;
  if (request_line_size > SM_API_MAX_HTTP_HEADER_SIZE - 2u)
    return false;
  ctx.size = request_line_size + 2u;
  (void)MHD_get_connection_values(connection, MHD_HEADER_KIND,
                                  count_http_header_size, &ctx);
  return !ctx.too_large && ctx.size <= SM_API_MAX_HTTP_HEADER_SIZE;
}


static void handle_version(struct MHD_Connection *fd) {
  struct json_object *response = new_status_response(0);
  struct json_object *capabilities = json_object_new_array();
  if (!response || !capabilities) {
    if (response)
      json_object_put(response);
    if (capabilities)
      json_object_put(capabilities);
    send_out_of_memory_response(fd);
    return;
  }
  if (!add_json_int(response, "api_version", SM_API_VERSION) ||
      !add_json_string(response, "shadowmount_version", SHADOWMOUNT_VERSION) ||
      !append_json_string(capabilities, "web_ui") ||
      !append_json_string(capabilities, "storage_space") ||
      !append_json_string(capabilities, "storage_eject") ||
      !append_json_string(capabilities, "list_images") ||
      !append_json_string(capabilities, "list_games") ||
      !append_json_string(capabilities, "installed_pkg_games") ||
      !append_json_string(capabilities, "game_fakelib_settings") ||
      !append_json_string(capabilities, "game_info") ||
      !append_json_string(capabilities, "game_data_sizes") ||
      !append_json_string(capabilities, "pkg_install") ||
      !append_json_string(capabilities, "pkg_browser_stream") ||
      !append_json_string(capabilities, "smb2_smb3") ||
      !append_json_string(capabilities, "game_icon") ||
      !append_json_string(capabilities, "mount_game") ||
      !append_json_string(capabilities, "unmount_game") ||
      !append_json_string(capabilities, "uninstall_game") ||
      !append_json_string(capabilities, "uninstall_game_content") ||
      !append_json_string(capabilities, "install_game_source") ||
      !append_json_string(capabilities, "move_game_source") ||
      !append_json_string(capabilities, "copy_game_source") ||
      !append_json_string(capabilities, "delete_game_source") ||
      !append_json_string(capabilities, "unpack_game_image") ||
      !append_json_string(capabilities, "storage_job_status") ||
      !append_json_string(capabilities, "storage_job_cancel") ||
      !append_json_string(capabilities, "list_manual_sources") ||
      !append_json_string(capabilities, "add_manual_source") ||
      !append_json_string(capabilities, "remove_manual_source") ||
      !append_json_string(capabilities, "manage_settings") ||
      !append_json_string(capabilities, "read_debug_log") ||
      !append_json_string(capabilities, "read_kernel_log") ||
      !append_json_string(capabilities, "rescan")) {
    json_object_put(capabilities);
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  if (!add_json_value(response, "capabilities", capabilities)) {
    json_object_put(response);
    send_out_of_memory_response(fd);
    return;
  }
  (void)send_json_object(fd, 200, response);
  json_object_put(response);
}


bool api_listener_stop_requested(void *ctx) {
  (void)ctx;
  pthread_mutex_lock(&g_api.mutex);
  bool stopping = g_api.stop_requested || g_api.restart_requested ||
                  runtime_sleep_mode_active();
  pthread_mutex_unlock(&g_api.mutex);
  return stopping;
}


typedef struct json_object *(*snapshot_to_json_fn)(const void *entry);


static bool handle_index_page(struct MHD_Connection *connection) {
  int fd = open(WEB_INDEX_FILE, O_RDONLY);
  if (fd < 0) {
    int status = errno != 0 ? errno : EIO;
    if (status == ENOENT || status == ENOTDIR)
      return send_embedded_response(connection, web_index_html,
                                     (size_t)web_index_html_len,
                                     "text/html; charset=utf-8", "no-cache");
    return send_error_response(connection, operation_http_status(status),
                               status, strerror(status));
  }

  struct stat st;
  if (fstat(fd, &st) != 0) {
    int status = errno != 0 ? errno : EIO;
    (void)close(fd);
    return send_error_response(connection, operation_http_status(status),
                               status, strerror(status));
  }
  if (!S_ISREG(st.st_mode) || st.st_size < 0) {
    (void)close(fd);
    return send_error_response(connection, 404, ENOENT,
                               "web UI is not a regular file");
  }
  return send_file_response(connection, fd, (uint64_t)st.st_size,
                            "text/html; charset=utf-8", "no-cache");
}


int operation_http_status(int status) {
  switch (status) {
  case 0:
    return 200;
  case EINVAL:
  case EISDIR:
  case ENOTDIR:
  case ENAMETOOLONG:
  case ELOOP:
    return 400;
  case ENOENT:
    return 404;
  case EACCES:
  case EPERM:
  case EROFS:
    return 403;
  case EBUSY:
  case ESTALE:
  case EEXIST:
  case EALREADY:
  case ECANCELED:
    return 409;
  case ENOSPC:
    return 507;
  case ENOTSUP:
    return 501;
  default:
    return 500;
  }
}


const char *operation_error_message(int status, const char *reason) {
  static const struct {
    const char *reason;
    const char *message;
  } messages[] = {
      {"rest_mode", "console is entering or in rest mode"},
      {"game_active", "a game is active or awaiting exit; close the game and try again"},
      {"install_pending", "game installation is pending; wait for it to finish"},
      {"runtime_prepared", "a title has a prepared runtime mount; close or unmount it first"},
      {"scanner_busy", "scanner or another storage operation is busy; try again when it finishes"},
      {"runtime_busy", "title runtime is being prepared or released; try again when it finishes"},
      {"title_unmount_busy", "title runtime could not be released; its mount or sandbox is still busy"},
      {"image_unmount_busy", "backing image could not be released; its mount is still busy"},
      {"unpack_mounted", "image runtime is already mounted or prepared; unmount it before unpacking"},
      {"storage_busy", "a storage operation is already running; wait for it to finish"},
      {"storage_unavailable", "storage service is stopping or unavailable"},
      {"usb_disk_busy", "the drive has other mounted partitions, game links or attached images; unmount them first"},
      {"usb_mount_busy", "a dependent mount uses this drive; unmount its game or application and retry"},
      {"usb_partition_busy", "another partition of this drive is mounted; unmount that partition and retry"},
      {"usb_image_busy", "an attached image uses this drive; unmount its game and retry"},
      {"usb_mount_changed", "the drive changed or was disconnected; refresh storage before trying again"},
      {"usb_eject_unconfirmed", "unmount completion was not confirmed; keep the drive connected and refresh storage"},
      {"usb_eject_failed", "the system could not safely unmount this drive"},
      {"pkg_invalid", "invalid or unsupported PKG"},
      {"pkg_base_missing", "install the base game before this patch or DLC"},
      {"pkg_stream_lost", "the browser streaming source stopped responding"},
      {"pkg_source_changed", "the PKG changed during installation"},
      {"pkg_already_installed", "the base game is already installed"},
      {"pkg_queued", "the package is already queued"},
      {"pkg_multiple_bases", "multiple base packages for the same title"},
      {"pkg_queue_full", "the installation queue is full (32 packages)"},
  };
  if (reason && reason[0] != '\0') {
    for (size_t i = 0; i < sizeof(messages) / sizeof(messages[0]); ++i) {
      if (strcmp(reason, messages[i].reason) == 0)
        return messages[i].message;
    }
  }
  return strerror(status);
}


void send_operation_error_response(struct MHD_Connection *connection,
                                           int status, const char *reason) {
  struct json_object *response = new_status_response(status);
  if (!response ||
      !add_json_string(response, "error", operation_error_message(status, reason)) ||
      !add_json_string(response, "error_reason", reason ? reason : "")) {
    if (response)
      json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  (void)send_json_object(connection, operation_http_status(status), response);
  json_object_put(response);
}


const char *runtime_mutation_block_reason(void) {
  if (runtime_sleep_mode_active())
    return "rest_mode";
  if (sm_game_lifecycle_has_active_game() &&
      sm_shellcore_background_work_blocked())
    return "game_active";
  if (sm_install_has_pending_work())
    return "install_pending";
  return NULL;
}


static void dispatch_request(struct MHD_Connection *connection,
                             const char *route,
                             struct json_object *json) {
  if (strcmp(route, SM_API_ROUTE_VERSION) == 0) {
    handle_version(connection);
  } else if (strcmp(route, SM_API_ROUTE_STORAGE) == 0) {
    handle_storage(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_STORAGE_EJECT) == 0) {
    handle_storage_eject(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_IMAGES) == 0) {
    handle_images(connection);
  } else if (strcmp(route, SM_API_ROUTE_GAMES) == 0) {
    handle_games(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_GAME_INFO) == 0) {
    handle_game_info(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_GAME_FAKELIB) == 0) {
    handle_game_fakelib(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_MOUNT) == 0) {
    handle_mount_operation(connection, json, true);
  } else if (strcmp(route, SM_API_ROUTE_UNMOUNT) == 0) {
    handle_mount_operation(connection, json, false);
  } else if (strcmp(route, SM_API_ROUTE_UNINSTALL) == 0) {
    handle_uninstall(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_CONTENT_UNINSTALL) == 0) {
    handle_content_uninstall(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_GAME_MOVE) == 0) {
    handle_game_storage_operation(connection, json, GAME_STORAGE_MOVE);
  } else if (strcmp(route, SM_API_ROUTE_GAME_COPY) == 0) {
    handle_game_storage_operation(connection, json, GAME_STORAGE_COPY);
  } else if (strcmp(route, SM_API_ROUTE_GAME_DELETE) == 0) {
    handle_game_storage_operation(connection, json, GAME_STORAGE_DELETE);
  } else if (strcmp(route, SM_API_ROUTE_GAME_UNPACK) == 0) {
    handle_game_storage_operation(connection, json, GAME_STORAGE_UNPACK);
  } else if (strcmp(route, SM_API_ROUTE_GAME_STORAGE_STATUS) == 0) {
    handle_storage_job_status(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_GAME_STORAGE_CANCEL) == 0) {
    handle_storage_job_cancel(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_MANUAL_LIST) == 0) {
    handle_manual_list(connection);
  } else if (strcmp(route, SM_API_ROUTE_MANUAL_ADD) == 0) {
    handle_manual_update(connection, json, true);
  } else if (strcmp(route, SM_API_ROUTE_MANUAL_REMOVE) == 0) {
    handle_manual_update(connection, json, false);
  } else if (strcmp(route, SM_API_ROUTE_SETTINGS) == 0) {
    handle_settings(connection);
  } else if (strcmp(route, SM_API_ROUTE_SETTINGS_UPDATE) == 0) {
    handle_settings_update(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_SMB) == 0) {
    handle_smb(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_DEBUG_LOG) == 0) {
    handle_debug_log(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_KERNEL_LOG) == 0) {
    handle_kernel_log(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_SCAN) == 0) {
    handle_scan(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_PACKAGES) == 0) {
    handle_file_listing(connection, json, true);
  } else if (strcmp(route, SM_API_ROUTE_FILES) == 0) {
    handle_file_listing(connection, json, false);
  } else if (strcmp(route, SM_API_ROUTE_DIRECTORY_CREATE) == 0) {
    handle_directory_create(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_SOURCE_INSTALL) == 0) {
    handle_source_install(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_SOURCE_DELETE) == 0) {
    handle_source_delete(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_BACKPORT_INSTALL) == 0) {
    handle_backport_operation(connection, json, GAME_STORAGE_COPY);
  } else if (strcmp(route, SM_API_ROUTE_BACKPORT_DELETE) == 0) {
    handle_backport_operation(connection, json, GAME_STORAGE_DELETE);
  } else if (strcmp(route, SM_API_ROUTE_PACKAGE_INSTALL) == 0) {
    handle_package_install(connection, json, false, false, NULL);
  } else if (strcmp(route, SM_API_ROUTE_PACKAGE_QUEUE) == 0) {
    handle_package_queue(connection, json);
  } else if (strcmp(route, SM_API_ROUTE_PACKAGE_STREAM) == 0) {
    handle_package_install(connection, json, true, false, NULL);
  } else if (strcmp(route, SM_API_ROUTE_PACKAGE_RANGE) == 0) {
    handle_package_range(connection, json);
  } else {
    send_error_response(connection, 404, ENOENT, "unknown API route");
  }
}


static enum MHD_Result finish_request_error(sm_http_request_t *request,
                                            struct MHD_Connection *connection,
                                            int http_status, int status,
                                            const char *error) {
  bool queued = send_error_response(connection, http_status, status, error);
  request->response_queued = queued;
  return queued ? MHD_YES : MHD_NO;
}


static enum MHD_Result handle_http_request(
    void *cls, struct MHD_Connection *connection, const char *url,
    const char *method, const char *version, const char *upload_data,
    size_t *upload_data_size, void **con_cls) {
  (void)cls;

  sm_http_request_t *request = *con_cls;
  if (!request) {
    request = calloc(1, sizeof(*request));
    if (!request)
      return MHD_NO;
    *con_cls = request;
    return MHD_YES;
  }
  if (request->response_queued)
    return MHD_YES;

  if (!request->header_size_checked) {
    request->header_size_checked = true;
    if (!http_headers_fit(connection, url, method, version)) {
      return finish_request_error(request, connection, 431, EPROTO,
                                  "HTTP headers are too large");
    }
    if (strlen(url) >= SM_API_ROUTE_SIZE) {
      return finish_request_error(request, connection, 400, EPROTO,
                                  "HTTP route is too long");
    }
  }

  if (strcmp(method, MHD_HTTP_METHOD_OPTIONS) == 0) {
    request->response_queued = true;
    return send_preflight_response(connection) ? MHD_YES : MHD_NO;
  }
  if (!api_request_authorized(connection, url, method)) {
    request->response_queued = send_auth_required_response(connection);
    return request->response_queued ? MHD_YES : MHD_NO;
  }
  if (strcmp(method, MHD_HTTP_METHOD_GET) == 0) {
    bool queued = false;
    if (strcmp(url, SM_API_ROUTE_INDEX) == 0)
      queued = handle_index_page(connection);
    else if (strcmp(url, SM_API_ROUTE_FAVICON) == 0)
      queued = send_embedded_response(connection, smp_icon_png,
                                       (size_t)smp_icon_png_len,
                                       "image/png", "public, max-age=86400");
    else if (strcmp(url, SM_API_ROUTE_GAME_ICON) == 0)
      queued = handle_game_icon(connection);
    else if (strcmp(url, SM_API_ROUTE_PACKAGE_ICON) == 0)
      queued = handle_package_icon(connection);
    else
      queued = send_error_response(connection, 404, ENOENT,
                                   "unknown API route");
    request->response_queued = queued;
    return queued ? MHD_YES : MHD_NO;
  }
  if (strcmp(method, MHD_HTTP_METHOD_POST) != 0) {
    return finish_request_error(
        request, connection, 405, EPROTO,
        "only GET, POST and OPTIONS requests are supported");
  }
  if (!sm_config_options().api_allow_cors && !origin_matches_host(connection)) {
    return finish_request_error(
        request, connection, 403, EACCES,
        "cross-origin request blocked; enable [api] allow_cors to permit");
  }

  bool package_chunk = strcmp(url, SM_API_ROUTE_PACKAGE_CHUNK) == 0;
  if (!request->headers_validated) {
    const char *transfer_encoding = MHD_lookup_connection_value(
        connection, MHD_HEADER_KIND, MHD_HTTP_HEADER_TRANSFER_ENCODING);
    if (transfer_encoding) {
      return finish_request_error(request, connection, 501, EPROTO,
                                  "Transfer-Encoding is not supported");
    }

    const char *content_length = MHD_lookup_connection_value(
        connection, MHD_HEADER_KIND, MHD_HTTP_HEADER_CONTENT_LENGTH);
    if (!content_length) {
      return finish_request_error(request, connection, 411, EPROTO,
                                  "Content-Length is required");
    }
    if (!parse_content_length(content_length,
                              &request->expected_body_size)) {
      return finish_request_error(request, connection, 400, EPROTO,
                                  "invalid Content-Length header");
    }
    size_t limit = package_chunk ? SM_PKG_STREAM_CHUNK : SM_API_MAX_JSON_BODY_SIZE;
    if (request->expected_body_size > limit) {
      return finish_request_error(request, connection, 413, EPROTO,
                                  "JSON request body is too large");
    }

    const char *content_type = MHD_lookup_connection_value(
        connection, MHD_HEADER_KIND, MHD_HTTP_HEADER_CONTENT_TYPE);
    if (!content_type || (package_chunk ? strcmp(content_type, "application/octet-stream") != 0 : !is_json_content_type(content_type))) {
      return finish_request_error(
          request, connection, 415, EPROTO,
          "Content-Type must be application/json");
    }
    if (package_chunk) {
      request->binary_body = malloc(request->expected_body_size ? request->expected_body_size : 1);
      if (!request->binary_body) return MHD_NO;
    }
    request->headers_validated = true;
  }

  if (*upload_data_size > 0) {
    if (*upload_data_size > request->expected_body_size - request->body_size) {
      *upload_data_size = 0;
      return finish_request_error(request, connection, 400, EPROTO,
                                  "request body exceeds Content-Length");
    }
    memcpy((package_chunk ? request->binary_body : (unsigned char *)request->body) + request->body_size, upload_data,
           *upload_data_size);
    request->body_size += *upload_data_size;
    *upload_data_size = 0;
    return MHD_YES;
  }

  if (request->body_size != request->expected_body_size) {
    return finish_request_error(request, connection, 400, EPROTO,
                                "incomplete JSON request body");
  }
  if (package_chunk) {
    handle_package_chunk(connection, request->binary_body, request->body_size);
    request->response_queued = true;
    return MHD_YES;
  }
  request->body[request->body_size] = '\0';
  struct json_object *json = parse_request_json(request);
  if (!json) {
    return finish_request_error(
        request, connection, 400, EINVAL,
        "request body must be one valid JSON object");
  }

  if (strcmp(url, SM_API_ROUTE_SHUTDOWN) == 0) {
    bool confirmed = false;
    if (!get_optional_bool(json, "confirm", false, &confirmed) || !confirmed) {
      json_object_put(json);
      return finish_request_error(request, connection, 400, EINVAL,
                                  "shutdown requires confirm=true");
    }
    json_object_put(json);
    pthread_mutex_lock(&g_storage_job.mutex);
    bool busy = storage_job_is_active(g_storage_job.state) ||
                g_storage_job.pkg_queue_running;
    pthread_mutex_unlock(&g_storage_job.mutex);
    if (busy) {
      send_operation_error_response(connection, EBUSY, "storage_busy");
      request->response_queued = true;
      return MHD_YES;
    }
    struct json_object *response = new_status_response(0);
    if (!response || !add_json_bool(response, "shutting_down", true)) {
      if (response)
        json_object_put(response);
      send_out_of_memory_response(connection);
      request->response_queued = true;
      return MHD_YES;
    }
    request->trigger_shutdown = send_json_object(connection, 200, response);
    json_object_put(response);
    request->response_queued = request->trigger_shutdown;
    return request->response_queued ? MHD_YES : MHD_NO;
  }

  dispatch_request(connection, url, json);
  json_object_put(json);
  request->response_queued = true;
  return MHD_YES;
}


static void request_completed(void *cls, struct MHD_Connection *connection,
                              void **con_cls,
                              enum MHD_RequestTerminationCode termination) {
  (void)cls;
  (void)connection;
  (void)termination;
  sm_http_request_t *request = *con_cls;
  bool shutdown = request && request->trigger_shutdown;
  if (request) free(request->binary_body);
  free(*con_cls);
  *con_cls = NULL;
  if (shutdown)
    request_shutdown_stop("HTTP API shutdown request");
}


static struct MHD_Daemon *start_http_daemon(const char *bind_address,
                                            uint16_t port) {
  struct sockaddr_in address;
  memset(&address, 0, sizeof(address));
  address.sin_len = sizeof(address);
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  if (inet_pton(AF_INET, bind_address, &address.sin_addr) != 1) {
    errno = EINVAL;
    return NULL;
  }

  errno = 0;
  struct MHD_Daemon *daemon = MHD_start_daemon(
      MHD_USE_POLL_INTERNAL_THREAD | MHD_USE_ITC, port, NULL, NULL,
      handle_http_request, NULL, MHD_OPTION_SOCK_ADDR_LEN,
      (socklen_t)sizeof(address), (const struct sockaddr *)&address,
      MHD_OPTION_THREAD_STACK_SIZE, (size_t)SM_THREAD_STACK_SIZE,
      MHD_OPTION_THREAD_POOL_SIZE, (unsigned int)SM_API_WORKER_COUNT,
      MHD_OPTION_CONNECTION_LIMIT, (unsigned int)SM_API_CONNECTION_LIMIT,
      MHD_OPTION_CONNECTION_TIMEOUT,
      (unsigned int)SM_API_CONNECTION_TIMEOUT_SECONDS,
      MHD_OPTION_CONNECTION_MEMORY_LIMIT,
      (size_t)SM_API_CONNECTION_MEMORY_LIMIT,
      MHD_OPTION_LISTEN_BACKLOG_SIZE, (unsigned int)SM_API_LISTEN_BACKLOG,
      MHD_OPTION_NOTIFY_COMPLETED, request_completed, NULL, MHD_OPTION_END);
  if (!daemon && errno == 0)
    errno = EIO;
  return daemon;
}


static int http_listener_status(struct MHD_Daemon *daemon) {
  const union MHD_DaemonInfo *info =
      MHD_get_daemon_info(daemon, MHD_DAEMON_INFO_LISTEN_FD);
  if (!info || info->listen_fd == MHD_INVALID_SOCKET)
    return EBADF;

  int accepting = 0;
  socklen_t size = sizeof(accepting);
  if (getsockopt(info->listen_fd, SOL_SOCKET, SO_ACCEPTCONN,
                 &accepting, &size) != 0) {
    // A periodic probe can defer an interrupted read until the next check.
    // Do not keep the service thread in a retry loop during shutdown.
    return errno == EINTR ? 0 : (errno != 0 ? errno : EIO);
  }
  return accepting ? 0 : ENOTCONN;
}


static void *service_thread_main(void *arg) {
  (void)arg;
  pthread_mutex_lock(&g_api.mutex);
  char bind_address[MAX_API_BIND_ADDRESS];
  (void)strlcpy(bind_address, g_api.bind_address, sizeof(bind_address));
  uint16_t port = g_api.port;
  pthread_mutex_unlock(&g_api.mutex);

  uint32_t retry_delay_ms = SM_API_RETRY_INITIAL_MS;
  bool outage_logged = false;
  while (wait_until_runtime_awake()) {
    struct MHD_Daemon *daemon = start_http_daemon(bind_address, port);
    if (!daemon) {
      int start_error = errno != 0 ? errno : EIO;
      if (!outage_logged) {
        log_debug("  [API] HTTP listener unavailable at %s:%u: %s; "
                  "recovery scheduled",
                  bind_address, (unsigned int)port, strerror(start_error));
        outage_logged = true;
      }
      if (!wait_for_listener_event(retry_delay_ms))
        break;
      retry_delay_ms = next_retry_delay_ms(retry_delay_ms);
      continue;
    }

    pthread_mutex_lock(&g_api.mutex);
    if (g_api.stop_requested || g_api.restart_requested ||
        runtime_sleep_mode_active()) {
      bool stopping = g_api.stop_requested;
      pthread_mutex_unlock(&g_api.mutex);
      MHD_stop_daemon(daemon);
      if (stopping)
        break;
      continue;
    }
    g_api.daemon = daemon;
    pthread_mutex_unlock(&g_api.mutex);

    if (outage_logged) {
      log_debug("  [API] HTTP listener recovered: http://%s:%u/api/v1",
                bind_address, (unsigned int)port);
    } else {
      log_debug("  [API] HTTP/JSON ready: http://%s:%u/api/v1 (v%u, "
                "workers=%u, limit=%u)",
                bind_address, (unsigned int)port, SM_API_VERSION,
                SM_API_WORKER_COUNT, SM_API_CONNECTION_LIMIT);
    }
    outage_logged = false;
    retry_delay_ms = SM_API_RETRY_INITIAL_MS;

    int listener_error = 0;
    while (wait_for_listener_event(SM_API_LISTENER_CHECK_MS)) {
      if (api_listener_stop_requested(NULL))
        break;
      listener_error = http_listener_status(daemon);
      if (listener_error != 0)
        break;
    }
    pthread_mutex_lock(&g_api.mutex);
    // Resume/stop may have arrived while the socket was being checked. Its
    // invalidation is then expected, rather than an independent API outage.
    if (g_api.stop_requested || g_api.restart_requested ||
        runtime_sleep_mode_active()) {
      listener_error = 0;
    }
    if (g_api.daemon == daemon)
      g_api.daemon = NULL;
    // Let long-running request handlers cancel before MHD_stop_daemon joins
    // its workers. Background storage jobs have their own cancellation state.
    g_api.restart_requested = true;
    bool stopping = g_api.stop_requested;
    pthread_mutex_unlock(&g_api.mutex);

    MHD_stop_daemon(daemon);
    if (stopping)
      break;
    if (listener_error != 0) {
      log_debug("  [API] HTTP listener lost at %s:%u: %s; recovery scheduled",
                bind_address, (unsigned int)port, strerror(listener_error));
      outage_logged = true;
    }
  }
  return NULL;
}


bool sm_api_service_start(void) {
  const sm_config_options_t cfg = sm_config_options();
  if (!cfg.api_enabled) {
    pthread_mutex_lock(&g_storage_job.mutex);
    g_storage_job.accepting = false;
    pthread_mutex_unlock(&g_storage_job.mutex);
    log_debug("  [API] HTTP API disabled by configuration");
    return true;
  }

  char bind_address[MAX_API_BIND_ADDRESS];
  (void)strlcpy(bind_address, cfg.api_bind_address, sizeof(bind_address));
  uint16_t port = (uint16_t)cfg.api_port;

  pthread_mutex_lock(&g_api.mutex);
  if (g_api.started) {
    pthread_mutex_unlock(&g_api.mutex);
    return true;
  }
  g_api.daemon = NULL;
  g_api.stop_requested = false;
  g_api.restart_requested = false;
  (void)strlcpy(g_api.bind_address, bind_address,
                sizeof(g_api.bind_address));
  g_api.port = port;
  pthread_mutex_lock(&g_storage_job.mutex);
  g_storage_job.accepting = true;
  pthread_mutex_unlock(&g_storage_job.mutex);
  int rc = sm_thread_create(&g_api.thread, false, service_thread_main, NULL);
  if (rc != 0) {
    pthread_mutex_lock(&g_storage_job.mutex);
    g_storage_job.accepting = false;
    pthread_mutex_unlock(&g_storage_job.mutex);
    pthread_mutex_unlock(&g_api.mutex);
    errno = rc;
    return false;
  }
  g_api.started = true;
  pthread_mutex_unlock(&g_api.mutex);
  return true;
}


static void stop_api_listener(void) {
  pthread_mutex_lock(&g_api.mutex);
  if (!g_api.started) {
    pthread_mutex_unlock(&g_api.mutex);
    return;
  }
  g_api.stop_requested = true;
  pthread_cond_broadcast(&g_api.cond);
  pthread_mutex_unlock(&g_api.mutex);

  pthread_join(g_api.thread, NULL);

  pthread_mutex_lock(&g_api.mutex);
  g_api.started = false;
  g_api.stop_requested = false;
  g_api.restart_requested = false;
  g_api.daemon = NULL;
  pthread_mutex_unlock(&g_api.mutex);
}


void sm_api_service_stop(void) {
  stop_storage_job();
  stop_api_listener();
}


bool sm_api_service_reconfigure(void) {
  // Storage jobs are independent from the listener. Waiting for a slow USB
  // operation here would make a bind/port config reload look hung.
  pthread_mutex_lock(&g_storage_job.mutex);
  g_storage_job.accepting = false;
  pthread_mutex_unlock(&g_storage_job.mutex);
  stop_api_listener();
  return sm_api_service_start();
}


void sm_api_service_on_sleep_change(bool active) {
  if (active) {
    pthread_mutex_lock(&g_storage_job.mutex);
    // Install listeners belong to one attempt and must not survive sleep.
    // Latch disk installs too: a coalesced sleep/resume can otherwise leave
    // their worker using pre-sleep sockets without observing the sleep flag.
    if (g_storage_job.operation == GAME_STORAGE_INSTALL &&
        storage_job_is_active(g_storage_job.state)) {
      g_storage_job.cancel_requested = true;
      if (g_storage_job.pkg_stream) sm_pkg_stream_stop(g_storage_job.pkg_stream);
    }
    pthread_mutex_unlock(&g_storage_job.mutex);
  }
  pthread_mutex_lock(&g_api.mutex);
  if (!g_api.started) {
    pthread_mutex_unlock(&g_api.mutex);
    return;
  }

  // Preserve resume across a coalesced sleep/wake notification: the service
  // may never have observed sleep=true, but its old socket still needs reset.
  if (!active)
    g_api.restart_requested = true;
  pthread_cond_broadcast(&g_api.cond);
  pthread_mutex_unlock(&g_api.mutex);
}
