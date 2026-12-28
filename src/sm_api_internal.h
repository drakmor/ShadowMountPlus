#ifndef SM_API_INTERNAL_H
#define SM_API_INTERNAL_H

#include "sm_platform.h"
#include "sm_thread.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <json-c/json.h>
#include <microhttpd.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/socket.h>

#include "sm_api_protocol.h"
#include "sm_api_service.h"
#include "sm_appdb.h"
#include "sm_config_mount.h"
#include "sm_filesystem.h"
#include "sm_game_cache.h"
#include "sm_game_lifecycle.h"
#include "sm_gameinfo.h"
#include "sm_icon_thumb.h"
#include "sm_image.h"
#include "sm_image_cache.h"
#include "sm_image_index.h"
#include "sm_install_queue.h"
#include "sm_log.h"
#include "sm_manual.h"
#include "sm_mdbg.h"
#include "sm_mount_device.h"
#include "sm_path_utils.h"
#include "sm_paths.h"
#include "sm_pkg.h"
#include "sm_pkg_native.h"
#include "sm_pkg_server.h"
#include "sm_pkg_stream.h"
#include "sm_runtime.h"
#include "sm_scan.h"
#include "sm_scanner.h"
#include "sm_shellcore_service.h"
#include "sm_smb.h"
#include "sm_storage.h"
#include "sm_time.h"
#include "sm_title_state.h"
#include "sm_usb.h"
#include "sm_vfs.h"

#ifndef SHADOWMOUNT_VERSION
#define SHADOWMOUNT_VERSION "unknown"
#endif

#define SM_API_RETRY_INITIAL_MS 250u
#define SM_API_RETRY_MAX_MS 5000u
#define SM_API_LISTENER_CHECK_MS 10000u
#define SM_API_ROUTE_SIZE 128u
#define SM_API_WORKER_COUNT 8u
#define SM_API_CONNECTION_LIMIT 32u
#define SM_API_CONNECTION_TIMEOUT_SECONDS 15u
#define SM_API_LISTEN_BACKLOG 32u
#define SM_API_CONNECTION_MEMORY_LIMIT 16384u
#define SM_API_STORAGE_STOP_LOG_SECONDS 5
#define SM_API_LOG_DEFAULT_BYTES (128u * 1024u)
#define SM_API_LOG_MAX_BYTES (256u * 1024u)
#define SM_API_PKG_START_TIMEOUT_US (30ull * 1000000ull)


typedef struct {
  char body[SM_API_MAX_JSON_BODY_SIZE + 1u];
  size_t body_size;
  size_t expected_body_size;
  bool header_size_checked;
  bool headers_validated;
  bool response_queued;
  unsigned char *binary_body;
  bool trigger_shutdown;
} sm_http_request_t;


typedef enum {
  GAME_STORAGE_MOVE,
  GAME_STORAGE_COPY,
  GAME_STORAGE_DELETE,
  GAME_STORAGE_UNPACK,
  GAME_STORAGE_INSTALL,
  GAME_STORAGE_EJECT,
} game_storage_operation_t;


typedef enum {
  STORAGE_JOB_IDLE,
  STORAGE_JOB_PREPARING,
  STORAGE_JOB_MEASURING,
  STORAGE_JOB_TRANSFERRING,
  STORAGE_JOB_DELETING,
  STORAGE_JOB_FINALIZING,
  STORAGE_JOB_INSTALLING,
  STORAGE_JOB_INSTALLING_LOCAL_UPDATE,
  STORAGE_JOB_COMPLETED,
  STORAGE_JOB_FAILED,
  STORAGE_JOB_CANCELLED,
} storage_job_state_t;


typedef struct {
  char source[MAX_PATH];
  char target[MAX_PATH];
} usb_eject_blocker_t;


typedef struct {
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  bool accepting;
  bool cancel_requested;
  uint64_t next_id;
  uint64_t id;
  game_storage_operation_t operation;
  storage_job_state_t state;
  char title_id[MAX_TITLE_ID];
  char source_type[16];
  char source[MAX_PATH];
  char runtime_source[MAX_PATH];
  uint64_t usb_mount_id;
  char destination[MAX_PATH];
  bool delete_source;
  uint64_t total_bytes;
  uint64_t processed_bytes;
  uint64_t total_files;
  uint64_t processed_files;
  uint64_t started_us;
  uint64_t transfer_started_us;
  uint64_t transfer_finished_us;
  uint64_t finished_us;
  size_t affected_titles;
  int result_status;
  char result_error_reason[32];
  usb_eject_blocker_t usb_blocker;
  bool scan_queued;
  char title_name[MAX_TITLE_NAME];
  int32_t native_status;
  uint64_t pkg_speed, pkg_sample_us;
  sm_pkg_stream_t *pkg_stream;
  sm_pkg_server_t *pkg_server;
  uint16_t pkg_server_port;
  char stream_token[33];
  sm_pkg_info_t pkg_queue[SM_PKG_QUEUE_MAX];
  size_t pkg_queue_count, pkg_queue_completed, pkg_queue_total;
  bool pkg_queue_running;
  pkg_kind_t pkg_current_kind;
} storage_job_t;


typedef struct {
  bool active;
  bool cancel_requested;
  uint64_t id;
  game_storage_operation_t operation;
  storage_job_state_t state;
  char title_id[MAX_TITLE_ID];
  char source_type[16];
  char source[MAX_PATH];
  char runtime_source[MAX_PATH];
  char destination[MAX_PATH];
  bool delete_source;
  uint64_t total_bytes;
  uint64_t processed_bytes;
  uint64_t total_files;
  uint64_t processed_files;
  uint64_t started_us;
  uint64_t transfer_started_us;
  uint64_t transfer_finished_us;
  uint64_t finished_us;
  size_t affected_titles;
  int result_status;
  char result_error_reason[32];
  usb_eject_blocker_t usb_blocker;
  bool scan_queued;
  char title_name[MAX_TITLE_NAME];
  int32_t native_status;
  uint64_t pkg_speed, pkg_sample_us;
  size_t pkg_queue_count, pkg_queue_completed, pkg_queue_total;
  bool pkg_queue_running;
  pkg_kind_t pkg_current_kind;
} storage_job_snapshot_t;


typedef struct {
  sm_pkg_info_t entries[SM_PKG_QUEUE_MAX];
  size_t count;
} package_batch_t;


typedef struct {
  char physical_path[MAX_PATH];
  char runtime_path[MAX_PATH];
  const char *source_type;
  const char *image_type;
  bool image_backed;
  uint64_t usb_mount_id;
} game_source_info_t;


bool add_common_response_headers(struct MHD_Response *response);
bool add_json_bool(struct json_object *object, const char *key, bool value);
bool add_json_double(struct json_object *object, const char *key, double value);
bool add_json_int(struct json_object *object, const char *key, int64_t value);
bool add_json_string(struct json_object *object, const char *key, const char *value);
bool add_json_value(struct json_object *object, const char *key, struct json_object *value);
bool add_package_icon_info(struct json_object *item, const sm_pkg_info_t *info);
bool add_package_info(struct json_object *item, const sm_pkg_info_t *info);
bool add_scan_queue_fields(struct json_object *response, bool queued);
bool add_storage_job_fields(struct json_object *response, const storage_job_snapshot_t *snapshot);
bool api_listener_stop_requested(void *ctx);
bool append_json_string(struct json_object *array, const char *value);
bool destination_is_managed(const char *destination);
bool find_installed_pkg_game(const char *title_id, sm_game_cache_snapshot_entry_t *entry);
bool get_manual_path(struct json_object *request, char path_out[MAX_PATH]);
bool get_mount_mode(struct json_object *request, bool *present_out, bool *read_only_out);
bool get_optional_bool(struct json_object *request, const char *key, bool default_value, bool *value_out);
bool get_optional_job_id(struct json_object *request, bool required, uint64_t *job_id_out);
bool get_required_bool(struct json_object *request, const char *key, bool *value_out);
bool handle_game_icon(struct MHD_Connection *connection);
bool handle_package_icon(struct MHD_Connection *connection);
bool package_base_installed(const char *title_id, bool *pkg_installed_out);
bool package_base_queued_locked(const char *title_id);
bool parse_content_length(const char *value, size_t *size_out);
bool read_install_source_info(const char *path, const struct stat *st, game_source_info_t *source, char title_id[MAX_TITLE_ID], char title_name[MAX_TITLE_NAME]);
bool resolve_backport_source(const char *path, char title_id[MAX_TITLE_ID]);
bool resolve_game_source(const sm_game_cache_snapshot_entry_t *source, game_source_info_t *info);
bool resolve_installed_pkg_game( const char *title_id, const sm_app_db_game_info_t *metadata, sm_game_cache_snapshot_entry_t *entry);
bool send_error_response(struct MHD_Connection *connection, int http_status, int status, const char *message);
bool send_file_response(struct MHD_Connection *connection, int fd, uint64_t size, const char *content_type, const char *cache_control);
bool send_json_object(struct MHD_Connection *connection, int http_status, struct json_object *response);
bool send_out_of_memory_response(struct MHD_Connection *connection);
bool send_stream_json_object(struct MHD_Connection *connection, struct json_object *response);
bool smb_request_string(struct json_object *request, const char *key, char *out, size_t size, bool required);
bool storage_job_is_active(storage_job_state_t state);
bool storage_job_is_cancellable(storage_job_state_t state);
const char *get_destination_dir(struct json_object *request);
const char *get_title_id(struct json_object *request);
const char *operation_error_message(int status, const char *reason);
const char *package_string(struct json_object *request, const char *key);
const char *runtime_mutation_block_reason(void);
const char *storage_job_state_name(storage_job_state_t state);
const char *usb_mount_error_reason(int status, const usb_eject_blocker_t *blocker);
extern storage_job_t g_storage_job;
int build_storage_destination(const char *requested_dir, const char *source, char destination[MAX_PATH]);
int build_unpack_destination(const char *requested_dir, const char *title_id, char destination[MAX_PATH]);
int check_usb_eject_mount(const char *path, const char *source, uint64_t mount_id, bool check_dependencies, usb_eject_blocker_t *blocker);
int count_titles_for_source(const char *physical_path, size_t *count_out);
int launch_storage_job(const char *title_id, const game_source_info_t *source_info, const char *destination, game_storage_operation_t operation, bool delete_source, storage_job_snapshot_t *accepted_out, const char **error_out);
int operation_http_status(int status);
int resolve_browser_delete_source(const char *path, game_source_info_t *source);
int resolve_game_patch_file(const char *title_id, char path[MAX_PATH]);
int resolve_package_path(const char *path, char resolved[MAX_PATH], bool directory);
int resolve_storage_source(const char *title_id, game_storage_operation_t operation, game_source_info_t *source_info, const char **error_out);
struct json_object *new_status_response(int status);
void handle_backport_operation(struct MHD_Connection *connection, struct json_object *request, game_storage_operation_t operation);
void handle_content_uninstall(struct MHD_Connection *connection, struct json_object *request);
void handle_debug_log(struct MHD_Connection *connection, struct json_object *request);
void handle_directory_create(struct MHD_Connection *connection, struct json_object *request);
void handle_file_listing(struct MHD_Connection *connection, struct json_object *request, bool packages);
void handle_game_fakelib(struct MHD_Connection *connection, struct json_object *request);
void handle_game_info(struct MHD_Connection *connection, struct json_object *request);
void handle_game_storage_operation( struct MHD_Connection *connection, struct json_object *request, game_storage_operation_t operation);
void handle_games(struct MHD_Connection *fd, struct json_object *request);
void handle_images(struct MHD_Connection *fd);
void handle_kernel_log(struct MHD_Connection *connection, struct json_object *request);
void handle_manual_list(struct MHD_Connection *fd);
void handle_manual_update(struct MHD_Connection *fd, struct json_object *request, bool add);
void handle_mount_operation(struct MHD_Connection *fd, struct json_object *request, bool mount);
void handle_package_chunk(struct MHD_Connection *connection, const void *data, size_t size);
void handle_package_install(struct MHD_Connection *connection, struct json_object *request, bool streaming, bool from_queue, const package_batch_t *batch);
void handle_package_queue(struct MHD_Connection *connection, struct json_object *request);
void handle_package_range(struct MHD_Connection *connection, struct json_object *request);
void handle_scan(struct MHD_Connection *fd, struct json_object *request);
void handle_settings(struct MHD_Connection *connection);
void handle_settings_update(struct MHD_Connection *connection, struct json_object *request);
void handle_smb(struct MHD_Connection *connection, struct json_object *request);
void handle_source_delete(struct MHD_Connection *connection, struct json_object *request);
void handle_source_install(struct MHD_Connection *connection, struct json_object *request);
void handle_storage(struct MHD_Connection *connection, struct json_object *request);
void handle_storage_eject(struct MHD_Connection *connection, struct json_object *request);
void handle_storage_job_cancel(struct MHD_Connection *connection, struct json_object *request);
void handle_storage_job_status(struct MHD_Connection *connection, struct json_object *request);
void handle_uninstall(struct MHD_Connection *fd, struct json_object *request);
void resolve_game_icon_url(const char *title_id, const char *recorded_path, bool thumbnail, char *out, size_t size);
void send_operation_error_response(struct MHD_Connection *connection, int status, const char *reason);
void send_storage_job_response( struct MHD_Connection *connection, int http_status, const storage_job_snapshot_t *snapshot);
void stop_storage_job(void);

#endif
