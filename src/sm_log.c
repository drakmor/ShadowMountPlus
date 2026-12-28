#include "sm_platform.h"
#include <pthread.h>

#include "sm_log.h"
#include "sm_config_mount.h"
#include "sm_types.h"
#include "sm_paths.h"

#ifndef SM_LOG_MAX_BYTES
#define SM_LOG_MAX_BYTES (5u * 1024u * 1024u)
#endif

static _Thread_local sm_error_t g_last_error;
static bool g_notifications_initialized = false;
static pthread_mutex_t g_notifications_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_log_file = NULL;
static uint64_t g_log_file_bytes = 0;

extern unsigned char smp_icon_png[];
extern unsigned int smp_icon_png_len;

#define SCE_NOTIFICATION_LOCAL_USER_ID_SYSTEM 0xFE

int sceNotificationSend(int userId, bool isLogged, const char *payload);
int sceNotificationSendById(int userid, bool logged_in, const char *useCaseId,
                            const char *message);

static void notify_system_plain_message(const char *message) {
  notify_request_t req;
  memset(&req, 0, sizeof(req));
  (void)strlcpy(req.message, message, sizeof(req.message));
  sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
  log_debug("NOTIFY: %s", req.message);
}

static bool ensure_notification_icon_present(void) {
  struct stat st;
  if (stat(NOTIFY_ICON_FILE, &st) == 0 && st.st_size > 0)
    return true;

  (void)mkdir("/user/data", 0755);
  (void)mkdir(NOTIFY_ICON_DIR, 0755);
  FILE *fp = fopen(NOTIFY_ICON_FILE, "wb");
  if (!fp) {
    log_debug("  [NOTIFY] icon create failed: %s (%s)", NOTIFY_ICON_FILE,
              strerror(errno));
    return false;
  }

  size_t written = fwrite(smp_icon_png, 1, smp_icon_png_len, fp);
  int saved_errno = 0;
  if (written != smp_icon_png_len)
    saved_errno = ferror(fp) ? errno : EIO;
  if (fflush(fp) != 0 && saved_errno == 0)
    saved_errno = errno;
  if (fclose(fp) != 0 && saved_errno == 0)
    saved_errno = errno;

  if (saved_errno != 0) {
    errno = saved_errno;
    log_debug("  [NOTIFY] icon write failed: %s (%s)", NOTIFY_ICON_FILE,
              strerror(errno));
    (void)unlink(NOTIFY_ICON_FILE);
    return false;
  }

  log_debug("  [NOTIFY] icon created: %s", NOTIFY_ICON_FILE);
  return true;
}

void sm_notifications_init(void) {
  pthread_mutex_lock(&g_notifications_mutex);
  if (!g_notifications_initialized)
    g_notifications_initialized = ensure_notification_icon_present();
  pthread_mutex_unlock(&g_notifications_mutex);
}

static void append_json_escaped(char *dst, size_t dst_size, const char *src) {
  size_t used = strlen(dst);
  if (used >= dst_size)
    return;

  for (; *src != '\0' && used + 1 < dst_size; ++src) {
    const char *escape = NULL;
    char single[2] = {0};

    switch (*src) {
    case '\\':
      escape = "\\\\";
      break;
    case '"':
      escape = "\\\"";
      break;
    case '\n':
      escape = "\\n";
      break;
    case '\r':
      escape = "\\r";
      break;
    case '\t':
      escape = "\\t";
      break;
    default:
      single[0] = *src;
      escape = single;
      break;
    }

    size_t escape_len = strlen(escape);
    if (used + escape_len >= dst_size)
      break;
    memcpy(dst + used, escape, escape_len);
    used += escape_len;
    dst[used] = '\0';
  }
}

static bool build_notification_timestamp(time_t timestamp, char out[32]) {
  struct tm tm_utc;
  if (gmtime_r(&timestamp, &tm_utc) == NULL)
    return false;
  return strftime(out, 32, "%Y-%m-%dT%H:%M:%S.000Z", &tm_utc) != 0;
}

static bool build_notification_metadata(char *created_at,
                                        char *notification_id,
                                        size_t notification_id_size) {
  time_t now;

  now = time(NULL);
  if (!build_notification_timestamp(now, created_at))
    return false;

  snprintf(notification_id, notification_id_size, "%u",
           (unsigned)((uint32_t)now ^ (uint32_t)getpid()));
  return true;
}

static bool send_rich_notification(const char *message) {
  char escaped_version[128];
  char escaped_action[256];
  char created_at[32];
  char notification_id[32];

  if (!message || message[0] == '\0')
    return false;

  sm_notifications_init();
  pthread_mutex_lock(&g_notifications_mutex);
  bool notifications_ready = g_notifications_initialized;
  pthread_mutex_unlock(&g_notifications_mutex);
  if (!notifications_ready)
    return false;

  struct {
    char escaped_message[4096];
    char payload[8192];
  } *buffers = malloc(sizeof(*buffers));
  if (!buffers)
    return false;
  buffers->escaped_message[0] = '\0';
  escaped_version[0] = '\0';
  escaped_action[0] = '\0';
  append_json_escaped(buffers->escaped_message,
                      sizeof(buffers->escaped_message), message);
  append_json_escaped(escaped_version, sizeof(escaped_version),
                      SHADOWMOUNT_VERSION);
  append_json_escaped(escaped_action, sizeof(escaped_action),
                      sm_l10n_get(SM_L10N_ACTION_DEBUG_SETTINGS));
  if (!build_notification_metadata(created_at, notification_id,
                                   sizeof(notification_id))) {
    free(buffers);
    return false;
  }

  int len = snprintf(
      buffers->payload, sizeof(buffers->payload),
      "{\n"
      "  \"rawData\": {\n"
      "    \"viewTemplateType\": \"InteractiveToastTemplateB\",\n"
      "    \"channelType\": \"ServiceFeedback\",\n"
      "    \"bundleName\": \"ShadowMountPlusWelcome\",\n"
      "    \"useCaseId\": \"IDC\",\n"
      "    \"soundEffect\": \"none\",\n"
      "    \"toastOverwriteType\": \"InQueue\",\n"
      "    \"isImmediate\": true,\n"
      "    \"priority\": 100,\n"
      "    \"viewData\": {\n"
      "      \"icon\": {\n"
      "        \"type\": \"Url\",\n"
      "        \"parameters\": {\n"
      "          \"url\": \"" NOTIFY_ICON_FILE "\"\n"
      "        }\n"
      "      },\n"
      "      \"message\": {\n"
      "        \"body\": \"%s\"\n"
      "      },\n"
      "      \"subMessage\": {\n"
      "        \"body\": \"ShadowMountPlus %s\"\n"
      "      },\n"
      "      \"actions\": [\n"
      "        {\n"
      "          \"actionName\": \"%s\",\n"
      "          \"actionType\": \"DeepLink\",\n"
      "          \"defaultFocus\": true,\n"
      "          \"parameters\": {\n"
      "            \"actionUrl\": \"pssettings:play?function=debug_settings\"\n"
      "          }\n"
      "        }\n"
      "      ]\n"
      "    },\n"
      "    \"platformViews\": {\n"
      "      \"previewDisabled\": {\n"
      "        \"viewData\": {\n"
      "          \"icon\": {\n"
      "            \"type\": \"Predefined\",\n"
      "            \"parameters\": {\n"
      "              \"icon\": \"community\"\n"
      "            }\n"
      "          },\n"
      "          \"message\": {\n"
      "            \"body\": \"%s\"\n"
      "          }\n"
      "        }\n"
      "      }\n"
      "    }\n"
      "  },\n"
      "  \"createdDateTime\": \"%s\",\n"
      "  \"localNotificationId\": \"%s\"\n"
      "}",
      buffers->escaped_message, escaped_version, escaped_action,
      buffers->escaped_message, created_at, notification_id);
  if (len < 0 || (size_t)len >= sizeof(buffers->payload)) {
    free(buffers);
    return false;
  }

  int rc = sceNotificationSend(SCE_NOTIFICATION_LOCAL_USER_ID_SYSTEM, true,
                               buffers->payload);
  free(buffers);
  return rc == 0;
}

static bool send_game_installed_rich_notification(const char *title_id) {
  char escaped_title_id[128];
  char params[256];

  if (!title_id || title_id[0] == '\0')
    return false;

  escaped_title_id[0] = '\0';
  append_json_escaped(escaped_title_id, sizeof(escaped_title_id), title_id);
  int len = snprintf(params, sizeof(params),
                     "{\"npTitleId\":\"%s_00\"}", escaped_title_id);
  if (len < 0 || (size_t)len >= sizeof(params))
    return false;
  int rc = sceNotificationSendById(SCE_NOTIFICATION_LOCAL_USER_ID_SYSTEM, true,
                                   "NUC240", params);
  return rc == 0;
}

static void notify_system_plain_v(const char *fmt, va_list args) {
  char message[3075];
  vsnprintf(message, sizeof(message), fmt, args);
  notify_system_plain_message(message);
}

static void notify_system_plain_l10n_v(sm_l10n_key_t key, va_list args) {
  notify_system_plain_v(sm_l10n_get(key), args);
}

static void rotate_log_file_locked(void) {
  if (g_log_file) {
    (void)fflush(g_log_file);
    (void)fclose(g_log_file);
    g_log_file = NULL;
  }
  g_log_file_bytes = 0;
  (void)unlink(LOG_FILE_PREV);
  (void)rename(LOG_FILE, LOG_FILE_PREV);
}

static FILE *ensure_log_file_open_locked(void) {
  if (g_log_file)
    return g_log_file;

  (void)mkdir(LOG_DIR, 0755);
  g_log_file = fopen(LOG_FILE, "a");
  if (!g_log_file) {
    g_log_file_bytes = 0;
    return NULL;
  }

  struct stat st;
  if (fstat(fileno(g_log_file), &st) == 0 && st.st_size > 0)
    g_log_file_bytes = (uint64_t)st.st_size;
  else
    g_log_file_bytes = 0;

  return g_log_file;
}

static void log_to_file_locked(const char *fmt, va_list args) {
  FILE *fp = ensure_log_file_open_locked();
  if (!fp)
    return;

  if (g_log_file_bytes >= SM_LOG_MAX_BYTES) {
    rotate_log_file_locked();
    fp = ensure_log_file_open_locked();
    if (!fp)
      return;
  }

  va_list args_file;
  time_t rawtime;
  struct tm tm_local;
  char buffer[80];

  time(&rawtime);
  (void)localtime_r(&rawtime, &tm_local);
  (void)strftime(buffer, sizeof(buffer), "%H:%M:%S", &tm_local);

  va_copy(args_file, args);
  int prefix_bytes = fprintf(fp, "[%s] ", buffer);
  int msg_bytes = vfprintf(fp, fmt, args_file);
  int nl_bytes = fputc('\n', fp) == EOF ? 0 : 1;
  fflush(fp);
  va_end(args_file);

  if (prefix_bytes > 0)
    g_log_file_bytes += (uint64_t)prefix_bytes;
  if (msg_bytes > 0)
    g_log_file_bytes += (uint64_t)msg_bytes;
  g_log_file_bytes += (uint64_t)nl_bytes;
}

void log_debug(const char *fmt, ...) {
  if (!sm_config_debug_enabled())
    return;

  va_list args;
  va_list args_copy;
  va_start(args, fmt);
  va_copy(args_copy, args);

  pthread_mutex_lock(&g_log_mutex);
  vfprintf(stdout, fmt, args);
  fputc('\n', stdout);
  fflush(stdout);
  log_to_file_locked(fmt, args_copy);
  pthread_mutex_unlock(&g_log_mutex);

  va_end(args_copy);
  va_end(args);
}

void sm_log_shutdown(void) {
  pthread_mutex_lock(&g_log_mutex);
  if (g_log_file) {
    fclose(g_log_file);
    g_log_file = NULL;
  }
  g_log_file_bytes = 0;
  pthread_mutex_unlock(&g_log_mutex);
}

void notify_system_rich_l10n(bool allow_in_quiet_mode, sm_l10n_key_t key, ...) {
  char message[3075];
  va_list args;

  if (sm_config_quiet_mode() && !allow_in_quiet_mode)
    return;

  va_start(args, key);
  vsnprintf(message, sizeof(message), sm_l10n_get(key), args);
  va_end(args);

  if (!send_rich_notification(message)) {
    notify_system_plain_message(message);
    return;
  }

  log_debug("NOTIFY: %s", message);
}

void notify_game_installed_rich(const char *title_id) {
  if (!send_game_installed_rich_notification(title_id)) {
    notify_system_info_l10n(
        SM_L10N_INSTALLED, (title_id && title_id[0] != '\0')
                               ? title_id
                               : sm_l10n_get(SM_L10N_UNKNOWN));
    return;
  }

  log_debug("NOTIFY: installed game %s", title_id ? title_id : "unknown");
}

void notify_system_info(const char *fmt, ...) {
  if (sm_config_quiet_mode())
    return;

  va_list args;
  va_start(args, fmt);
  notify_system_plain_v(fmt, args);
  va_end(args);
}

void notify_system_info_l10n(sm_l10n_key_t key, ...) {
  if (sm_config_quiet_mode())
    return;

  va_list args;
  va_start(args, key);
  notify_system_plain_l10n_v(key, args);
  va_end(args);
}

void sm_error_clear(void) {
  memset(&g_last_error, 0, sizeof(g_last_error));
}

static void sm_error_set_v(const char *subsystem, int code, const char *path,
                           const char *fmt, va_list args) {
  memset(&g_last_error, 0, sizeof(g_last_error));
  g_last_error.valid = true;
  g_last_error.code = code;
  if (subsystem && subsystem[0] != '\0')
    (void)strlcpy(g_last_error.subsystem, subsystem,
                  sizeof(g_last_error.subsystem));
  if (path && path[0] != '\0')
    (void)strlcpy(g_last_error.path, path, sizeof(g_last_error.path));
  if (fmt && fmt[0] != '\0')
    vsnprintf(g_last_error.message, sizeof(g_last_error.message), fmt, args);
}

void sm_error_set(const char *subsystem, int code, const char *path,
                  const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  sm_error_set_v(subsystem, code, path, fmt, args);
  va_end(args);
}

void sm_error_set_l10n(const char *subsystem, int code, const char *path,
                       sm_l10n_key_t key, ...) {
  va_list args;
  va_start(args, key);
  sm_error_set_v(subsystem, code, path, sm_l10n_get(key), args);
  va_end(args);
}

const sm_error_t *sm_last_error(void) {
  return &g_last_error;
}

bool sm_error_notified(void) {
  return g_last_error.notified;
}

void sm_error_mark_notified(void) {
  g_last_error.notified = true;
}

void notify_system(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  notify_system_plain_v(fmt, args);
  va_end(args);
}

void notify_system_l10n(sm_l10n_key_t key, ...) {
  va_list args;
  va_start(args, key);
  notify_system_plain_l10n_v(key, args);
  va_end(args);
}

void notify_image_mount_failed(const char *path, int mount_err) {
  if (g_last_error.valid && g_last_error.message[0] != '\0') {
    const char *error_path =
        (g_last_error.path[0] != '\0') ? g_last_error.path : path;
    notify_system("%s\n%s", g_last_error.message, error_path);
    g_last_error.notified = true;
    return;
  }

  notify_system_l10n(SM_L10N_IMAGE_MOUNT_FAILED, (uint32_t)mount_err,
                     strerror(mount_err), path);
}
