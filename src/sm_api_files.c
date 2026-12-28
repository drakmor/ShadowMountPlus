#include "sm_api_internal.h"


static int64_t filesystem_size_bytes(uint64_t blocks, uint64_t block_size) {
  if (block_size == 0)
    return 0;
  if (blocks > (uint64_t)INT64_MAX / block_size)
    return INT64_MAX;
  return (int64_t)(blocks * block_size);
}


static bool filesystem_has_capacity(const struct statfs *mount) {
  if (mount->f_bsize <= 0 || mount->f_blocks == 0 ||
      mount->f_mntonname[0] != '/') {
    return false;
  }

  static const char *const virtual_types[] = {
      "devfs", "fdescfs", "linprocfs", "procfs", "tmpfs",
  };
  for (size_t i = 0; i < sizeof(virtual_types) / sizeof(virtual_types[0]);
       ++i) {
    if (strcmp(mount->f_fstypename, virtual_types[i]) == 0)
      return false;
  }
  return true;
}


static bool add_filesystem_capacity(struct json_object *item,
                                     uint64_t block_size, uint64_t total_blocks,
                                     uint64_t free_blocks, uint64_t available_blocks) {
  if (free_blocks > total_blocks)
    free_blocks = total_blocks;
  if (available_blocks > free_blocks)
    available_blocks = free_blocks;

  int64_t total_bytes = filesystem_size_bytes(total_blocks, block_size);
  int64_t free_bytes = filesystem_size_bytes(free_blocks, block_size);
  int64_t available_bytes =
      filesystem_size_bytes(available_blocks, block_size);
  int64_t used_bytes = total_bytes - available_bytes;

  return add_json_int(item, "total_bytes", total_bytes) &&
         add_json_int(item, "free_bytes", free_bytes) &&
         add_json_int(item, "available_bytes", available_bytes) &&
         add_json_int(item, "used_bytes", used_bytes);
}


static struct json_object *filesystem_to_json(const struct statfs *mount) {
  bool ejectable = sm_usb_mount_path(mount->f_mntonname);
  char mount_id[17];
  if (ejectable)
    snprintf(mount_id, sizeof(mount_id), "%016llx",
               (unsigned long long)sm_usb_filesystem_id(mount));
  struct json_object *item = json_object_new_object();
  if (!item)
    return NULL;
  if (!add_json_string(item, "source", mount->f_mntfromname) ||
      !add_json_string(item, "mount_point", mount->f_mntonname) ||
      !add_json_string(item, "filesystem", mount->f_fstypename) ||
      !add_filesystem_capacity(item, (uint64_t)mount->f_bsize,
                              (uint64_t)mount->f_blocks,
                              mount->f_bfree > 0 ? (uint64_t)mount->f_bfree : 0,
                              mount->f_bavail > 0 ? (uint64_t)mount->f_bavail : 0) ||
      !add_json_bool(item, "read_only", (mount->f_flags & MNT_RDONLY) != 0) ||
      !add_json_bool(item, "ejectable", ejectable) ||
      (ejectable && !add_json_string(item, "mount_id", mount_id))) {
    json_object_put(item);
    return NULL;
  }
  return item;
}


static struct json_object *smb_storage_to_json(const char *path) {
  struct statvfs filesystem;
  if (statvfs(path, &filesystem) != 0) return NULL;
  struct json_object *item = new_status_response(0);
  if (!item || !add_json_string(item, "path", path) ||
      !add_json_string(item, "filesystem", "smb") ||
      !add_json_bool(item, "remote", true) ||
      !add_filesystem_capacity(item,
                              filesystem.f_frsize ? filesystem.f_frsize : filesystem.f_bsize,
                              filesystem.f_blocks, filesystem.f_bfree, filesystem.f_bavail) ||
      !add_json_bool(item, "read_only", (filesystem.f_flag & ST_RDONLY) != 0)) {
    if (item) json_object_put(item);
    errno = ENOMEM;
    return NULL;
  }
  return item;
}


static bool append_smb_paths(struct json_object *items, bool destinations) {
  sm_smb_connection_t *connections=calloc(SM_SMB_CONNECTIONS_MAX,sizeof(*connections));
  if(!connections) return false;
  size_t count=sm_smb_snapshot(connections);
  bool ok=true;
  for(size_t i=0;ok && i<count;++i) {
    if(!connections[i].active) continue;
    char path[MAX_PATH]; snprintf(path,sizeof(path),"smb://%s",connections[i].name);
    if(!destinations) { ok=append_json_string(items,path); continue; }
    struct json_object *item=json_object_new_object();
    if(!item || !add_json_string(item,"path",path) || !add_json_string(item,"filesystem","smb") ||
        !add_json_string(item,"source",connections[i].path) ||
        !add_json_string(item,"name",connections[i].name) || !add_json_bool(item,"remote",true) ||
        !add_json_bool(item,"read_only",connections[i].read_only) ||
        json_object_array_add(items,item)) {
      if (item) json_object_put(item);
      ok = false;
    }
  }
  memset(connections,0,SM_SMB_CONNECTIONS_MAX*sizeof(*connections)); free(connections); return ok;
}


static int append_storage_destination(struct json_object *items,
                                      const char *path) {
  char resolved[MAX_PATH];
  struct stat st;
  struct statfs filesystem;
  bool missing_homebrew = false;
  if (!realpath(path, resolved)) {
    if (errno != ENOENT || strcmp(path, "/mnt/ext1/homebrew") != 0 ||
        !realpath("/mnt/ext1", resolved))
      return 0;
    missing_homebrew = true;
  }
  if (stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode) ||
      !destination_is_managed(missing_homebrew ? path : resolved) ||
      statfs(resolved, &filesystem) != 0 ||
      !filesystem_has_capacity(&filesystem) ||
      (filesystem.f_flags & MNT_RDONLY) != 0 ||
      (missing_homebrew &&
       strcmp(filesystem.f_mntonname, "/mnt/ext1") != 0)) {
    return 0;
  }

  struct json_object *item = filesystem_to_json(&filesystem);
  if (!item || !add_json_string(item, "path", path) ||
      json_object_array_add(items, item) != 0) {
    if (item)
      json_object_put(item);
    return -1;
  }
  return 1;
}


void handle_storage(struct MHD_Connection *connection, struct json_object *request) {
  struct json_object *path_value;
  if (json_object_object_get_ex(request, "path", &path_value)) {
    if (!json_object_is_type(path_value, json_type_string) ||
        !sm_smb_path(json_object_get_string(path_value)) ||
        strlen(json_object_get_string(path_value)) != (size_t)json_object_get_string_len(path_value)) {
      send_error_response(connection, 400, EINVAL, "invalid SMB storage path");
      return;
    }
    struct json_object *response = smb_storage_to_json(json_object_get_string(path_value));
    if (!response) {
      int status = errno != 0 ? errno : EIO;
      send_error_response(connection, operation_http_status(status), status, strerror(status));
      return;
    }
    (void)send_json_object(connection, 200, response);
    json_object_put(response);
    return;
  }
  struct statfs *mounts = NULL;
  int mount_count = sm_mount_table_snapshot(&mounts);
  if (mount_count < 0) {
    int status = errno != 0 ? errno : EIO;
    send_error_response(connection, operation_http_status(status), status,
                        strerror(status));
    return;
  }

  struct json_object *response = new_status_response(0);
  struct json_object *items = json_object_new_array_ext(mount_count);
  struct json_object *destinations = json_object_new_array();
  if (!response || !items || !destinations) {
    free(mounts);
    if (response)
      json_object_put(response);
    if (items)
      json_object_put(items);
    if (destinations)
      json_object_put(destinations);
    send_out_of_memory_response(connection);
    return;
  }

  size_t count = 0;
  for (int i = 0; i < mount_count; ++i) {
    if (!filesystem_has_capacity(&mounts[i]) ||
        strcmp(mounts[i].f_fstypename, "nullfs") == 0)
      continue;
    struct json_object *item = filesystem_to_json(&mounts[i]);
    if (!item || json_object_array_add(items, item) != 0) {
      free(mounts);
      if (item)
        json_object_put(item);
      json_object_put(items);
      json_object_put(destinations);
      json_object_put(response);
      send_out_of_memory_response(connection);
      return;
    }
    count++;
  }
  free(mounts);

  static const char *const destination_paths[] = {
      "/data/homebrew",
      "/mnt/ext0",          "/mnt/ext0/homebrew",
      "/mnt/ext1",          "/mnt/ext1/homebrew",
      "/mnt/usb0",          "/mnt/usb0/homebrew",
      "/mnt/usb1",          "/mnt/usb1/homebrew",
      "/mnt/usb2",          "/mnt/usb2/homebrew",
      "/mnt/usb3",          "/mnt/usb3/homebrew",
      "/mnt/usb4",          "/mnt/usb4/homebrew",
      "/mnt/usb5",          "/mnt/usb5/homebrew",
      "/mnt/usb6",          "/mnt/usb6/homebrew",
      "/mnt/usb7",          "/mnt/usb7/homebrew",
  };
  size_t destination_count = 0;
  for (size_t i = 0;
       i < sizeof(destination_paths) / sizeof(destination_paths[0]); ++i) {
    int result = append_storage_destination(destinations,
                                            destination_paths[i]);
    if (result < 0) {
      json_object_put(destinations);
      json_object_put(items);
      json_object_put(response);
      send_out_of_memory_response(connection);
      return;
    }
    destination_count += (size_t)result;
  }

  if (!append_smb_paths(destinations,true)) {
    json_object_put(destinations); json_object_put(items); json_object_put(response);
    send_out_of_memory_response(connection); return;
  }
  destination_count=json_object_array_length(destinations);
  if (!add_json_int(response, "count", (int64_t)count) ||
      !add_json_int(response, "destination_count",
                    (int64_t)destination_count)) {
    json_object_put(destinations);
    json_object_put(items);
    json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  if (!add_json_value(response, "mounts", items)) {
    json_object_put(destinations);
    json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  if (!add_json_value(response, "destinations", destinations)) {
    json_object_put(response);
    send_out_of_memory_response(connection);
    return;
  }
  (void)send_json_object(connection, 200, response);
  json_object_put(response);
}


bool destination_is_managed(const char *destination) {
  if (sm_smb_path(destination)) {
    char canonical[MAX_PATH];
    return sm_smb_normalize(destination,canonical) == 0;
  }
  if (is_under_image_mount_base(destination) ||
      path_matches_root_or_child(destination, APP_BASE) ||
      path_matches_root_or_child(destination, APPMETA_BASE) ||
      path_matches_root_or_child(destination, "/system_data")) {
    return false;
  }
  if (is_usb_storage_path(destination) &&
      !usb_storage_root_mounted(destination)) {
    return false;
  }
  if (path_matches_root_or_child(destination, "/mnt/ext1")) {
    struct statfs filesystem;
    if (statfs("/mnt/ext1", &filesystem) != 0 ||
        strcmp(filesystem.f_mntonname, "/mnt/ext1") != 0)
      return false;
  }
  for (int i = 0; i < get_scan_path_count(); ++i) {
    char scan_path[MAX_PATH];
    if (!get_scan_path(i, scan_path))
      continue;
    if (!is_under_image_mount_base(scan_path) &&
        path_matches_root_or_child(destination, scan_path)) {
      return true;
    }
  }
  return false;
}


static int resolve_storage_destination_dir(const char *requested_dir,
                                            char resolved_dir[MAX_PATH]) {
  if (sm_smb_path(requested_dir)) {
    sm_smb_address_t address;
    if (sm_smb_parse_address(requested_dir, &address)) return errno;
    if (address.read_only) return EROFS;
  }
  if (!realpath(requested_dir, resolved_dir)) {
    if (errno != ENOENT ||
        strcmp(requested_dir, "/mnt/ext1/homebrew") != 0)
      return errno != 0 ? errno : EINVAL;
    struct statfs filesystem;
    if (statfs("/mnt/ext1", &filesystem) != 0)
      return errno != 0 ? errno : EIO;
    if (strcmp(filesystem.f_mntonname, "/mnt/ext1") != 0)
      return ENODEV;
    if ((filesystem.f_flags & MNT_RDONLY) != 0)
      return EROFS;
    if (!destination_is_managed(requested_dir))
      return EINVAL;
    if (mkdir(requested_dir, 0755) != 0 && errno != EEXIST)
      return errno != 0 ? errno : EIO;
    if (!realpath(requested_dir, resolved_dir))
      return errno != 0 ? errno : EINVAL;
  }
  struct stat st;
  if (stat(resolved_dir, &st) != 0)
    return errno != 0 ? errno : EIO;
  if (!S_ISDIR(st.st_mode) || !destination_is_managed(resolved_dir))
    return EINVAL;
  return 0;
}


static int build_storage_destination_path(const char *resolved_dir,
                                          const char *source,
                                          char destination[MAX_PATH]) {
  struct stat st;

  const char *filename = get_filename_component(source);
  if (!filename || filename[0] == '\0' || strcmp(filename, ".") == 0 ||
      strcmp(filename, "..") == 0) {
    return EINVAL;
  }
  int written = snprintf(destination, MAX_PATH, "%s/%s", resolved_dir,
                         filename);
  if (written < 0 || (size_t)written >= MAX_PATH)
    return ENAMETOOLONG;
  if (strcmp(source, destination) == 0 ||
      path_matches_root_or_child(destination, source)) {
    return EINVAL;
  }
  if (lstat(destination, &st) == 0)
    return EEXIST;
  return errno == ENOENT ? 0 : (errno != 0 ? errno : EIO);
}


int build_storage_destination(const char *requested_dir,
                                     const char *source,
                                     char destination[MAX_PATH]) {
  char resolved_dir[MAX_PATH];
  int status = resolve_storage_destination_dir(requested_dir, resolved_dir);
  return status ? status : build_storage_destination_path(resolved_dir, source, destination);
}


int build_unpack_destination(const char *requested_dir,
                                    const char *title_id,
                                    char destination[MAX_PATH]) {
  char resolved_dir[MAX_PATH];
  int status = resolve_storage_destination_dir(requested_dir, resolved_dir);
  if (status != 0)
    return status;
  struct stat st;
  int written = snprintf(destination, MAX_PATH, "%s/%s", resolved_dir,
                         title_id);
  if (written < 0 || (size_t)written >= MAX_PATH)
    return ENAMETOOLONG;
  if (lstat(destination, &st) == 0)
    return EEXIST;
  return errno == ENOENT ? 0 : (errno != 0 ? errno : EIO);
}


bool resolve_backport_source(const char *path, char title_id[MAX_TITLE_ID]) {
  title_id[0] = 0;
  const char *name = path ? strrchr(path, '/') : NULL;
  if (!name || strlen(++name) < 9u) return false;
  if (strncmp(name, "PPSA", 4u) && strncmp(name, "CUSA", 4u)) return false;
  for (size_t i = 4u; i < 9u; ++i)
    if (!isdigit((unsigned char)name[i])) return false;
  struct stat st;
  if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
  char child[MAX_PATH];
  int written = snprintf(child, sizeof(child), "%s/fakelib", path);
  if (written < 0 || (size_t)written >= sizeof(child) ||
      lstat(child, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
  written = snprintf(child, sizeof(child), "%s/sce_sys/keystone", path);
  if (written < 0 || (size_t)written >= sizeof(child) ||
      lstat(child, &st) == 0 || errno != ENOENT) return false;
  memcpy(title_id, name, 9u);
  title_id[9] = 0;
  return true;
}


static int build_backport_destination(const char *source, char destination[MAX_PATH]) {
  const char *name = strrchr(source, '/');
  if (!name || !name[1]) return EINVAL;
  int written = snprintf(destination, MAX_PATH, "%s/%s", INSTALLED_BACKPORTS_PATH, name + 1);
  if (written < 0 || written >= MAX_PATH) return ENAMETOOLONG;
  struct stat st;
  if (lstat(destination, &st) == 0) return S_ISDIR(st.st_mode) ? EEXIST : ENOTDIR;
  if (path_matches_root_or_child(destination, source)) return EINVAL;
  return errno == ENOENT ? 0 : (errno ? errno : EIO);
}


bool read_install_source_info(const char *path, const struct stat *st,
                                      game_source_info_t *source,
                                      char title_id[MAX_TITLE_ID],
                                      char title_name[MAX_TITLE_NAME]) {
  title_id[0] = title_name[0] = 0;
  source->source_type = NULL;
  if (S_ISREG(st->st_mode) && st->st_size > 0 &&
      is_supported_image_file_path(path, get_filename_component(path))) {
    source->source_type = "image";
    strlcpy(title_name, get_filename_component(path), MAX_TITLE_NAME);
  } else if (S_ISDIR(st->st_mode)) {
    if (sm_smb_path(path)) {
      sm_pkg_info_t info;
      char executable[MAX_PATH];
      struct stat executable_stat;
      bool has_executable = false;
      const char *names[] = {"eboot.bin", "eboot2.bin"};
      for (size_t i=0;i<2 && !has_executable;++i) {
        int size=snprintf(executable,sizeof(executable),"%s/%s",path,names[i]);
        if (size > 0 && (size_t)size < sizeof(executable) &&
            lstat(executable,&executable_stat) == 0 && S_ISREG(executable_stat.st_mode)) has_executable=true;
      }
      if (!has_executable || !sm_pkg_read_directory_metadata(path,&info) || !is_supported_game_title_id(info.title_id)) return false;
      strlcpy(title_id,info.title_id,MAX_TITLE_ID);
      strlcpy(title_name,info.title_name[0] ? info.title_name : info.title_id,MAX_TITLE_NAME);
      source->source_type="folder";
      if(path != source->physical_path) strlcpy(source->physical_path,path,sizeof(source->physical_path));
      return true;
    }
    struct stat param;
    char backport_title[MAX_TITLE_ID];
    if (resolve_backport_source(path, backport_title) ||
        !directory_has_game_param(path, &param) || !directory_has_game_executable(path) ||
        !get_game_info(path, &param, title_id, title_name)) return false;
    source->source_type = "folder";
  } else return false;
  if (path != source->physical_path)
    strlcpy(source->physical_path, path, sizeof(source->physical_path));
  return true;
}


void handle_storage_eject(struct MHD_Connection *connection,
                                  struct json_object *request) {
  game_source_info_t source = {0};
  char mount_id[17];
  if (!smb_request_string(request, "path", source.physical_path,
                           sizeof(source.physical_path), true) ||
      !sm_usb_mount_path(source.physical_path) ||
      !smb_request_string(request, "source", source.runtime_path,
                           sizeof(source.runtime_path), true) ||
      !source.runtime_path[0] ||
      !smb_request_string(request, "mount_id", mount_id, sizeof(mount_id), true) ||
      strlen(mount_id) != 16 || strspn(mount_id, "0123456789abcdefABCDEF") != 16) {
    send_error_response(connection, 400, EINVAL, "invalid USB mount");
    return;
  }
  source.usb_mount_id = strtoull(mount_id, NULL, 16);
  int status = check_usb_eject_mount(source.physical_path, source.runtime_path,
                                     source.usb_mount_id, false, NULL);
  if (status) {
    send_operation_error_response(connection, status, usb_mount_error_reason(status, NULL));
    return;
  }
  source.source_type = "usb";
  storage_job_snapshot_t accepted;
  const char *error = NULL;
  status = launch_storage_job("", &source, "", GAME_STORAGE_EJECT, false,
                               &accepted, &error);
  if (status) {
    send_operation_error_response(connection, status, error);
    return;
  }
  send_storage_job_response(connection, 202, &accepted);
}


const char *package_string(struct json_object *request, const char *key) {
  struct json_object *value;
  if (!json_object_object_get_ex(request, key, &value) ||
      !json_object_is_type(value, json_type_string)) return NULL;
  const char *text = json_object_get_string(value);
  return strlen(text) == (size_t)json_object_get_string_len(value) ? text : NULL;
}


static bool package_root(const char *path, char root[MAX_PATH]) {
  if (sm_smb_path(path)) {
    char canonical[MAX_PATH];
    if (sm_smb_normalize(path,canonical)) return false;
    const char *slash=strchr(canonical+6,'/');
    size_t length=slash ? (size_t)(slash-canonical) : strlen(canonical);
    memcpy(root,canonical,length); root[length]=0; return true;
  }
  if (path_matches_root_or_child(path, "/data")) {
    strlcpy(root, "/data", MAX_PATH);
    return true;
  }
  for (int i = 0; i < 10; ++i) {
    snprintf(root, MAX_PATH, i < 8 ? "/mnt/usb%d" : "/mnt/ext%d", i < 8 ? i : i - 8);
    if (!path_matches_root_or_child(path, root)) continue;
    struct statfs fs;
    return statfs(root, &fs) == 0 && strcmp(fs.f_mntonname, root) == 0 && filesystem_has_capacity(&fs);
  }
  return false;
}


int resolve_package_path(const char *path, char resolved[MAX_PATH], bool directory) {
  if (!path || (path[0] != '/' && !sm_smb_path(path)) || strlen(path) >= MAX_PATH) return EINVAL;
  if (sm_smb_path(path)) {
    int status = sm_smb_normalize(path, resolved);
    if (status) return status;
  } else {
    char canonical[PATH_MAX];
    if (!realpath(path, canonical)) return errno ? errno : EINVAL;
    if (strlcpy(resolved, canonical, MAX_PATH) >= MAX_PATH) return ENAMETOOLONG;
  }
  char root[MAX_PATH];
  if (!package_root(resolved, root) || sm_pkg_is_installed_content_path(resolved)) return EPERM;
  struct stat st;
  if (lstat(resolved, &st) != 0) return errno;
  if (directory ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) return EINVAL;
  return 0;
}


void handle_source_install(struct MHD_Connection *connection, struct json_object *request) {
  const char *error = runtime_mutation_block_reason();
  if (error) { send_operation_error_response(connection, EBUSY, error); return; }
  const char *path = package_string(request, "path");
  const char *target = package_string(request, "destination_dir");
  struct stat st;
  int status = !path || (path[0] != '/' && !sm_smb_path(path)) || strlen(path) >= MAX_PATH ||
      !target || target[0] != '/' || strlen(target) >= MAX_PATH ? EINVAL : 0;
  if (!status && stat(path, &st) != 0) status = errno ? errno : EIO;
  game_source_info_t source = {0};
  char title_id[MAX_TITLE_ID] = "", title_name[MAX_TITLE_NAME] = "";
  char destination[MAX_PATH], resolved_dir[MAX_PATH];
  if (!status) status = resolve_package_path(path, source.physical_path, S_ISDIR(st.st_mode));
  if (!status && lstat(source.physical_path, &st) != 0) status = errno ? errno : EIO;
  if (!status && !read_install_source_info(source.physical_path, &st, &source, title_id, title_name)) status = EINVAL;
  if (!status) {
    status = resolve_package_path(target, resolved_dir, true);
    if (status == ENOENT && !strcmp(target, "/mnt/ext1/homebrew"))
      status = resolve_storage_destination_dir(target, resolved_dir);
  }
  if (!status && is_under_image_mount_base(resolved_dir)) status = EPERM;
  if (!status) status = build_storage_destination_path(resolved_dir, source.physical_path, destination);
  if (!status && (sm_shellcore_title_is_protected(title_id) ||
      sm_shellcore_source_is_protected(source.physical_path) || sm_shellcore_source_is_protected(destination))) {
    status = EBUSY; error = "game_active";
  }
  storage_job_snapshot_t accepted;
  if (!status) status = launch_storage_job(title_id, &source, destination, GAME_STORAGE_INSTALL, false, &accepted, &error);
  if (status) { send_operation_error_response(connection, status, error); return; }
  pthread_mutex_lock(&g_storage_job.mutex);
  if (g_storage_job.id == accepted.id) {
    strlcpy(g_storage_job.title_name, title_name, sizeof(g_storage_job.title_name));
    strlcpy(accepted.title_name, title_name, sizeof(accepted.title_name));
  }
  pthread_mutex_unlock(&g_storage_job.mutex);
  send_storage_job_response(connection, 202, &accepted);
}


static bool browser_source_writable(const char *path, const struct stat *st) {
  char parent[MAX_PATH];
  if (strlcpy(parent, path, sizeof(parent)) >= sizeof(parent)) return false;
  char *slash = strrchr(parent, '/');
  if (!slash) return false;
  if (slash == parent) slash[1] = 0;
  else *slash = 0;
  struct stat parent_stat;
  struct statvfs filesystem;
  return (!S_ISDIR(st->st_mode) || (st->st_mode & 0222) != 0) &&
         stat(parent, &parent_stat) == 0 && (parent_stat.st_mode & 0222) != 0 &&
         access(parent, W_OK | X_OK) == 0 &&
         (!S_ISDIR(st->st_mode) || access(path, W_OK | X_OK) == 0) &&
         statvfs(parent, &filesystem) == 0 && (filesystem.f_flag & ST_RDONLY) == 0;
}


static bool browser_path_is_system(const char *path, bool include_ancestors) {
  static const char *const system_paths[] = {
      "/system", "/system_ex", "/system_data", "/user", "/preinst", "/update",
      LOG_DIR, IMAGE_MOUNT_BASE, "/mnt/ext0/user", "/mnt/ext1/user",
      "/mnt/ext0/ps5", "/mnt/ext1/ps5", "/mnt/ext0/system_data", "/mnt/ext1/system_data",
  };
  for (size_t i = 0; i < sizeof(system_paths) / sizeof(system_paths[0]); ++i)
    if (path_matches_root_or_child(path, system_paths[i]) ||
        (include_ancestors && path_matches_root_or_child(system_paths[i], path))) return true;
  return sm_pkg_is_installed_content_path(path);
}


static bool browser_directory_creatable(const char *path) {
  if (sm_smb_path(path)) return sm_vfs_mkdir_access(path) == 0;
  char root[MAX_PATH];
  struct stat st;
  struct statvfs filesystem;
  return package_root(path, root) && !browser_path_is_system(path, false) &&
         stat(path, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 0222) != 0 &&
         access(path, W_OK | X_OK) == 0 && statvfs(path, &filesystem) == 0 &&
         (filesystem.f_flag & ST_RDONLY) == 0;
}


static bool browser_source_deletable(const char *path, const struct stat *st) {
  const char *name = get_filename_component(path);
  const char *extension = strrchr(name, '.');
  bool pkg = S_ISREG(st->st_mode) && extension && !strcasecmp(extension, ".pkg");
  bool directory = S_ISDIR(st->st_mode);
  if (!directory && !pkg && !(S_ISREG(st->st_mode) && is_supported_image_file_path(path, name))) return false;
  if (sm_smb_path(path)) return strchr(path + 6, '/') != NULL && sm_vfs_delete_access(path, directory) == 0;
  char root[MAX_PATH];
  if (!package_root(path, root) || !strcmp(path, root) || browser_path_is_system(path, directory)) return false;
  // PKGs may be removed from scan roots. Folders must not contain one either.
  if (pkg) return browser_source_writable(path, st);
  for (int i = 0; i < get_scan_path_count(); ++i) {
    char scan_path[MAX_PATH], canonical[PATH_MAX];
    if (!get_scan_path(i, scan_path)) return false;
    const char *scan = realpath(scan_path, canonical) ? canonical : scan_path;
    if (path_matches_root_or_child(path, scan) ||
        (directory && path_matches_root_or_child(scan, path))) return false;
  }
  return browser_source_writable(path, st);
}


int resolve_browser_delete_source(const char *path, game_source_info_t *source) {
  if (!path || (!sm_smb_path(path) && path[0] != '/') || strlen(path) >= MAX_PATH) return EINVAL;
  char resolved[PATH_MAX];
  if (!realpath(path, resolved)) return errno ? errno : EINVAL;
  if (strlcpy(source->physical_path, resolved, sizeof(source->physical_path)) >= sizeof(source->physical_path)) return ENAMETOOLONG;
  struct stat st;
  if (lstat(source->physical_path, &st) != 0) return errno ? errno : EIO;
  if (!browser_source_deletable(source->physical_path, &st)) return EPERM;
  if (S_ISDIR(st.st_mode)) source->source_type = "folder";
  else if (S_ISREG(st.st_mode)) {
    const char *name = get_filename_component(source->physical_path);
    const char *extension = strrchr(name, '.');
    if (is_supported_image_file_path(source->physical_path, name)) source->source_type = "image";
    else if (extension && !strcasecmp(extension, ".pkg")) source->source_type = "pkg";
    else return EINVAL;
  } else return EINVAL;
  return 0;
}


void handle_source_delete(struct MHD_Connection *connection, struct json_object *request) {
  struct json_object *confirm;
  if (!json_object_object_get_ex(request, "confirm", &confirm) ||
      !json_object_is_type(confirm, json_type_boolean) || !json_object_get_boolean(confirm)) {
    send_operation_error_response(connection, EINVAL, NULL);
    return;
  }
  const char *error = runtime_mutation_block_reason();
  if (error) { send_operation_error_response(connection, EBUSY, error); return; }
  game_source_info_t source = {0};
  int status = resolve_browser_delete_source(package_string(request, "path"), &source);
  storage_job_snapshot_t accepted;
  if (!status) status = launch_storage_job("", &source, "", GAME_STORAGE_DELETE, false, &accepted, &error);
  if (status) { send_operation_error_response(connection, status, error); return; }
  pthread_mutex_lock(&g_storage_job.mutex);
  if (g_storage_job.id == accepted.id) {
    strlcpy(g_storage_job.title_name, get_filename_component(source.physical_path), sizeof(g_storage_job.title_name));
    strlcpy(accepted.title_name, g_storage_job.title_name, sizeof(accepted.title_name));
  }
  pthread_mutex_unlock(&g_storage_job.mutex);
  send_storage_job_response(connection, 202, &accepted);
}


void handle_directory_create(struct MHD_Connection *connection, struct json_object *request) {
  const char *name = package_string(request, "name");
  if (!name || !name[0] || strlen(name) > 255 || !strcmp(name, ".") || !strcmp(name, "..") ||
      strpbrk(name, "/\\:*?\"<>|")) {
    send_operation_error_response(connection, EINVAL, NULL); return;
  }
  for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
    if (*p < 32 || *p == 127) { send_operation_error_response(connection, EINVAL, NULL); return; }
  const char *error = runtime_mutation_block_reason();
  int status = error ? EBUSY : 0;
  bool scanner_mutation = false, shellcore_mutation = false;
  char parent[MAX_PATH], child[MAX_PATH];
  if (!status) status = resolve_package_path(package_string(request, "path"), parent, true);
  if (!status && sm_smb_path(parent) && (name[strlen(name) - 1] == '.' || name[strlen(name) - 1] == ' ')) status = EINVAL;
  if (!status) {
    int length = snprintf(child, sizeof(child), "%s/%s", parent, name);
    if (length < 0 || (size_t)length >= sizeof(child)) status = ENAMETOOLONG;
  }
  if (!status) {
    pthread_mutex_lock(&g_storage_job.mutex);
    bool busy = !g_storage_job.accepting || storage_job_is_active(g_storage_job.state) || g_storage_job.pkg_queue_running;
    pthread_mutex_unlock(&g_storage_job.mutex);
    if (busy) { status = EBUSY; error = "storage_busy"; }
  }
  if (!status) {
    scanner_mutation = sm_scanner_try_begin_external_mutation();
    if (!scanner_mutation) { status = EBUSY; error = "scanner_busy"; }
  }
  if (!status) {
    shellcore_mutation = sm_shellcore_try_begin_external_mutation();
    if (!shellcore_mutation) { status = EBUSY; error = "runtime_busy"; }
  }
  // A launch may have completed between path resolution and taking the gate.
  if (!status) {
    error = runtime_mutation_block_reason();
    if (error) status = EBUSY;
    else if (sm_shellcore_source_is_protected(child)) {
      status = EBUSY; error = "game_active";
    }
  }
  if (!status && !browser_directory_creatable(parent))
    status = should_stop_requested() || runtime_sleep_mode_active() ? ECANCELED : EACCES;
  if (!status && (should_stop_requested() || runtime_sleep_mode_active())) status = ECANCELED;
  if (!status && mkdir(child, 0755) != 0) status = errno ? errno : EIO;
  if (shellcore_mutation) sm_shellcore_end_external_mutation();
  if (scanner_mutation) sm_scanner_end_external_mutation();
  if (status) { send_operation_error_response(connection, status, error); return; }
  struct json_object *response = new_status_response(0);
  if (!response || !add_json_string(response, "path", child)) {
    if (response) json_object_put(response);
    send_out_of_memory_response(connection); return;
  }
  (void)send_json_object(connection, 200, response);
  json_object_put(response);
}


void handle_backport_operation(struct MHD_Connection *connection, struct json_object *request,
                                      game_storage_operation_t operation) {
  const char *error = runtime_mutation_block_reason();
  if (error) { send_operation_error_response(connection, EBUSY, error); return; }
  game_source_info_t source = {.source_type = "backport"};
  int status = resolve_package_path(package_string(request, "path"), source.physical_path, true);
  char title_id[MAX_TITLE_ID], destination[MAX_PATH] = "";
  if (!status && !resolve_backport_source(source.physical_path, title_id)) status = EINVAL;
  if (!status && operation == GAME_STORAGE_COPY) {
    status = build_backport_destination(source.physical_path, destination);
    if (status == EEXIST) status = 0;
  }
  if (!status && operation == GAME_STORAGE_COPY &&
                (path_matches_root_or_child(destination, source.physical_path) ||
                 path_matches_root_or_child(source.physical_path, destination))) status = EINVAL;
  if (!status && (sm_shellcore_title_is_protected(title_id) ||
      sm_shellcore_source_is_protected(source.physical_path) || sm_shellcore_source_is_protected(destination))) {
    status = EBUSY; error = "game_active";
  }
  storage_job_snapshot_t accepted;
  if (!status) status = launch_storage_job(title_id, &source, destination, operation, false, &accepted, &error);
  if (status) { send_operation_error_response(connection, status, error); return; }
  struct json_object *response = new_status_response(0);
  if (!response || !add_storage_job_fields(response, &accepted)) {
    if (response) json_object_put(response);
    send_out_of_memory_response(connection); return;
  }
  send_json_object(connection, 202, response);
  json_object_put(response);
}


bool add_package_info(struct json_object *item, const sm_pkg_info_t *info) {
  return add_json_string(item, "title_id", info->title_id) &&
    add_json_string(item, "title_name", info->title_name) &&
    add_json_string(item, "content_id", info->content_id) &&
    add_json_string(item, "version", info->app_ver) &&
    add_json_int(item, "sdk_version", info->sdk_version) &&
    add_json_string(item, "kind", sm_pkg_kind_name(info->pkg_kind)) &&
    add_json_bool(item, "replaceable", info->pkg_kind == PKG_KIND_BASE && sm_pkg_is_media_remaster(info));
}


bool add_package_icon_info(struct json_object *item, const sm_pkg_info_t *info) {
  char revision[100];
  snprintf(revision, sizeof(revision), "%llx-%llx-%x-%llx", (unsigned long long)info->source_inode,
      (unsigned long long)info->source_mtime, info->source_mtime_ns, (unsigned long long)info->source_size);
  return add_json_bool(item, "has_icon", info->icon_size != 0) && add_json_string(item, "icon_revision", revision);
}


static bool add_package_state(struct json_object *item, const sm_pkg_info_t *info) {
  bool pkg_installed;
  bool base = package_base_installed(info->title_id, &pkg_installed);
  pthread_mutex_lock(&g_storage_job.mutex);
  bool queued_base = package_base_queued_locked(info->title_id);
  pthread_mutex_unlock(&g_storage_job.mutex);
  return add_json_bool(item, "installed", info->pkg_kind == PKG_KIND_BASE && pkg_installed) &&
    add_json_bool(item, "base_installed", base) && add_json_bool(item, "base_queued", queued_base) &&
    add_package_icon_info(item, info);
}


bool handle_package_icon(struct MHD_Connection *connection) {
  const char *path = MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, "path");
  const char *source_type = MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, "source_type");
  bool folder = source_type && !strcmp(source_type, "folder");
  char resolved[MAX_PATH];
  int status = source_type && !folder ? EINVAL : resolve_package_path(path, resolved, folder);
  unsigned char *bytes = NULL;
  size_t size = 0;
  if (!status) status = folder ? sm_pkg_read_directory_icon(resolved, &bytes, &size) : sm_pkg_read_icon(resolved, &bytes, &size);
  if (status) return send_error_response(connection, operation_http_status(status), status, "package icon is not available");
  struct MHD_Response *response = MHD_create_response_from_buffer(size, bytes, MHD_RESPMEM_MUST_FREE);
  if (!response) { free(bytes); return false; }
  bool ready = add_common_response_headers(response) &&
      MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE, "image/png") == MHD_YES &&
      MHD_add_response_header(response, MHD_HTTP_HEADER_CACHE_CONTROL, "public, max-age=3600") == MHD_YES;
  bool queued = ready && MHD_queue_response(connection, 200, response) == MHD_YES;
  MHD_destroy_response(response);
  return queued;
}


static bool add_backport_info(struct json_object *item, const char *path,
                              const char *title_id, bool installed,
                              const sm_app_db_game_info_t *game) {
  char icon_url[SM_API_ROUTE_SIZE + MAX_TITLE_ID + 32u] = "";
  if (game) resolve_game_icon_url(title_id, game->icon_path, true, icon_url, sizeof(icon_url));
  char executable[MAX_PATH];
  int length = snprintf(executable, sizeof(executable), "%s/eboot.bin", path);
  uint32_t sdk = length > 0 && (size_t)length < sizeof(executable)
                     ? sm_pkg_read_executable_sdk(executable) : 0;
  return add_json_bool(item, "backport", true) &&
    add_json_bool(item, "backport_installed", installed) &&
    add_json_string(item, "title_id", title_id) &&
    add_json_string(item, "title_name", game ? game->title_name : "") &&
    add_json_string(item, "version", game ? game->version : "") &&
    add_json_string(item, "icon_url", icon_url) &&
    add_json_int(item, "sdk_version", sdk);
}


static bool add_folder_install_info(struct json_object *item, const char *path, const char *title_id) {
  sm_pkg_info_t info = {0};
  if (!sm_pkg_read_directory_metadata(path, &info) ||
      (info.title_id[0] && strcmp(info.title_id, title_id))) memset(&info, 0, sizeof(info));
  char icon[MAX_PATH], revision[32] = "";
  struct stat st;
  int length = snprintf(icon, sizeof(icon), "%s/sce_sys/icon0.png", path);
  bool has_icon = length > 0 && (size_t)length < sizeof(icon) && lstat(icon, &st) == 0 &&
      S_ISREG(st.st_mode) && st.st_size >= 8 && st.st_size <= SM_PKG_ICON_MAX;
  if (has_icon) snprintf(revision, sizeof(revision), "%llx", (unsigned long long)sm_icon_source_fingerprint(icon, &st));
  return add_json_string(item, "version", info.app_ver) && add_json_int(item, "sdk_version", info.sdk_version) &&
      add_json_bool(item, "has_icon", has_icon) && add_json_string(item, "icon_revision", revision);
}


void handle_file_listing(struct MHD_Connection *connection, struct json_object *request, bool packages) {
  const char *path = package_string(request, "path");
  struct json_object *path_value;
  if (!path && json_object_object_get_ex(request, "path", &path_value)) {
    send_error_response(connection, 400, EINVAL, "path must be a string"); return;
  }
  size_t offset = 0;
  bool include_files = false;
  struct json_object *files_value;
  if (!packages && json_object_object_get_ex(request, "include_files", &files_value)) {
    if (!json_object_is_type(files_value, json_type_boolean)) {
      send_error_response(connection, 400, EINVAL, "include_files must be a boolean"); return;
    }
    include_files = json_object_get_boolean(files_value);
  }
  struct json_object *offset_value;
  if (json_object_object_get_ex(request, "offset", &offset_value)) {
    if (!json_object_is_type(offset_value, json_type_int) || json_object_get_int64(offset_value) < 0 ||
        json_object_get_int64(offset_value) > 1000000) {
      send_error_response(connection, 400, EINVAL, "invalid listing offset"); return;
    }
    offset = (size_t)json_object_get_int64(offset_value);
  }
  struct json_object *response = new_status_response(0), *roots = json_object_new_array(), *entries = json_object_new_array();
  sm_app_db_game_info_t *metadata = NULL;
  size_t metadata_count = 0;
  bool metadata_loaded = false;
  if (!response || !roots || !entries) goto oom;
  struct json_object *root_storage = json_object_new_array();
  if (!root_storage || !add_json_value(response, "root_storage", root_storage)) goto oom;
  for (int i = 0; i < 12; ++i) {
    char root[MAX_PATH], managed[MAX_PATH];
    if (i < 2) strlcpy(root, i == 0 ? "/data/pkgs" : "/data", sizeof(root));
    else snprintf(root, sizeof(root), i <= 9 ? "/mnt/usb%d" : "/mnt/ext%d", i <= 9 ? i - 2 : i - 10);
    struct stat st;
    if (package_root(root, managed) && stat(root, &st) == 0 && S_ISDIR(st.st_mode)) {
      if (!append_json_string(roots, root)) goto oom;
      struct statfs filesystem;
      if (statfs(root, &filesystem) == 0 && filesystem_has_capacity(&filesystem)) {
        struct json_object *item = filesystem_to_json(&filesystem);
        if (!item || !add_json_string(item, "path", root) || json_object_array_add(root_storage, item) != 0) {
          if (item) json_object_put(item);
          goto oom;
        }
      }
    }
  }
  size_t smb_root_offset = json_object_array_length(root_storage);
  if(!append_smb_paths(root_storage,true)) goto oom;
  for (size_t i = smb_root_offset; i < json_object_array_length(root_storage); ++i) {
    struct json_object *item = json_object_array_get_idx(root_storage, i);
    const char *root = json_object_get_string(json_object_object_get(item, "path"));
    if (!append_json_string(roots, root)) goto oom;
  }
  char resolved[MAX_PATH] = "", parent[MAX_PATH] = "";
  size_t page_limit = 256;
  bool truncated = false;
  bool can_create_directory = false;
  if (path && path[0]) {
    int status = resolve_package_path(path, resolved, true);
    if (status) {
      json_object_put(response); json_object_put(roots); json_object_put(entries);
      send_error_response(connection, operation_http_status(status), status, strerror(status)); return;
    }
    if(sm_smb_path(resolved)) page_limit=32;
    DIR *directory = opendir(resolved);
    if (!directory) {
      int error = errno;
      json_object_put(response); json_object_put(roots); json_object_put(entries);
      send_error_response(connection, operation_http_status(error), error, strerror(error)); return;
    }
    if (!packages) can_create_directory = browser_directory_creatable(resolved);
    struct dirent *entry;
    size_t count = 0;
    while (!api_listener_stop_requested(NULL) && (entry = readdir(directory))) {
      if (entry->d_name[0] == '.') continue;
      char child[MAX_PATH];
      int length = snprintf(child, sizeof(child), "%s/%s", resolved, entry->d_name);
      struct stat st;
      if (length < 0 || (size_t)length >= sizeof(child) || lstat(child, &st) != 0 ||
          sm_pkg_is_installed_content_path(child) || (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))) continue;
      bool folder = S_ISDIR(st.st_mode);
      size_t name_length = strlen(entry->d_name);
      bool image = packages && !folder && is_supported_image_file_path(child, entry->d_name);
      if (!folder && (packages ? (!image && (name_length < 4 || strcasecmp(entry->d_name + name_length - 4, ".pkg"))) : !include_files)) continue;
      if (count++ < offset) continue;
      if (count > offset + page_limit) { truncated = true; break; }
      sm_pkg_info_t info;
      bool valid = packages && !folder && sm_pkg_parse_file(child, &st, &info);
      char backport_title[MAX_TITLE_ID], backport_destination[MAX_PATH];
      bool backport = packages && folder && resolve_backport_source(child, backport_title);
      bool backport_installed = backport && build_backport_destination(child, backport_destination) == EEXIST;
      game_source_info_t game_source = {0};
      char game_title[MAX_TITLE_ID], game_name[MAX_TITLE_NAME];
      bool game = packages && !backport && (folder || image) &&
          read_install_source_info(child, &st, &game_source, game_title, game_name);
      if (backport && !metadata_loaded) {
        if (!app_db_game_info_snapshot(&metadata, &metadata_count)) {
          closedir(directory); goto oom;
        }
        metadata_loaded = true;
      }
      struct json_object *item = json_object_new_object();
      if (!item || !add_json_string(item, "name", entry->d_name) ||
          !add_json_string(item, "path", child) || !add_json_bool(item, "directory", folder) ||
          !add_json_bool(item, "can_delete", browser_source_deletable(child, &st)) ||
          !add_json_bool(item, "installable", valid || game) || !add_json_int(item, "size_bytes", folder ? 0 : st.st_size) ||
          (game && (!add_json_string(item, "source_type", game_source.source_type) ||
                    !add_json_string(item, "title_id", game_title) || !add_json_string(item, "title_name", game_name))) ||
          (game && folder && !add_folder_install_info(item, child, game_title)) ||
          (backport && !add_backport_info(item, child, backport_title, backport_installed,
                         app_db_find_game_info(metadata, metadata_count, backport_title))) ||
          (valid && (!add_package_info(item, &info) || !add_package_state(item, &info))) || json_object_array_add(entries, item) != 0) {
        if (item) json_object_put(item);
        closedir(directory); goto oom;
      }
    }
    #ifdef SM_VFS_ENABLED
    int directory_error=sm_vfs_dir_error(directory);
    #else
    int directory_error=0;
    #endif
    closedir(directory);
    if(directory_error) {
      json_object_put(response); json_object_put(roots); json_object_put(entries); free(metadata);
      send_error_response(connection,operation_http_status(directory_error),directory_error,strerror(directory_error)); return;
    }
    char root[MAX_PATH];
    if (package_root(resolved, root) && strcmp(root, resolved)) {
      strlcpy(parent, resolved, sizeof(parent));
      char *slash = strrchr(parent, '/');
      if (slash) *slash = 0;
    }
  }
  if (!add_json_string(response, "path", resolved) || !add_json_string(response, "parent", parent) ||
      !add_json_bool(response, "can_create_directory", can_create_directory) ||
      !add_json_bool(response, "truncated", truncated) || !add_json_int(response, "offset", offset) ||
      !add_json_int(response,"limit",page_limit)) goto oom;
  json_object_object_add(response, "roots", roots);
  json_object_object_add(response, "entries", entries);
  send_json_object(connection, 200, response);
  json_object_put(response);
  free(metadata);
  return;
oom:
  free(metadata);
  if (response) json_object_put(response);
  if (roots) json_object_put(roots);
  if (entries) json_object_put(entries);
  send_out_of_memory_response(connection);
}
