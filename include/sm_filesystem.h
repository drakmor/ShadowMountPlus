#ifndef SM_FILESYSTEM_H
#define SM_FILESYSTEM_H

#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#include "sm_limits.h"
#include "sm_types.h"

struct statfs;

// Return a private mount-table snapshot; the caller frees *mounts_out.
// Returns the entry count, or -1 with *mounts_out == NULL on failure.
int sm_mount_table_snapshot(struct statfs **mounts_out);

// Check whether a title is present in the installed app set.
bool is_installed(const char *title_id);
// Check whether /user/appmeta/<TITLE_ID>/param.json or param.sfo exists.
bool has_appmeta_data(const char *title_id);
// Check for a regular eboot.bin or eboot2.bin in a game directory.
bool directory_has_game_executable(const char *dir_path);
// Check whether a title currently has mounted data.
bool is_data_mounted(const char *title_id);
// Read the mount.lnk source path for a title tracked under /user/app.
bool read_mount_link(const char *title_id, char *out, size_t out_size);
// Atomically persist the mount.lnk source path for a title.
bool write_mount_link(const char *title_id, const char *source_path);
// Read the optional backing image path retained for an image-backed title.
bool read_mount_image_link(const char *title_id, char *out, size_t out_size);
// Persist the outer backing-image path for an already staged title.
bool write_mount_image_link(const char *title_id, const char *image_path);
// Mount operations have many early exits and can nest. Each scope owns its
// own chain and preserves the operation's errno when releasing it.
typedef char (*sm_image_chain_t)[MAX_PATH];
static inline sm_image_chain_t sm_image_chain_alloc(void) {
  return malloc(MAX_IMAGE_CHAIN_DEPTH * sizeof(char[MAX_PATH]));
}
static inline void sm_image_chain_free(sm_image_chain_t *chain) {
  int saved_errno = errno;
  free(*chain);
  errno = saved_errno;
}
#define SM_SCOPED_IMAGE_CHAIN \
  sm_image_chain_t __attribute__((cleanup(sm_image_chain_free)))

bool read_mount_image_chain(
    const char *title_id,
    char paths[MAX_IMAGE_CHAIN_DEPTH][MAX_PATH], size_t *count_out);
bool write_mount_image_chain(
    const char *title_id,
    const char paths[MAX_IMAGE_CHAIN_DEPTH][MAX_PATH], size_t count);
// Validate a /user/app/<TITLE_ID> tracker entry and optionally build its path.
bool resolve_title_app_dir(const struct dirent *entry, char *app_dir,
                           size_t app_dir_size);
// Recover staged mount links and warm image source mappings on startup.
void cleanup_staged_mount_links(void);
// Remove duplicated managed mount layers left from previous runs.
void cleanup_duplicate_title_mounts(void);
// Remount /system_ex with the expected flags.
int remount_system_ex(void);
// Mount a title source into /system_ex/app/<title_id> via nullfs.
bool mount_title_nullfs(const char *title_id, const char *src_path);
// Roll back a just-mounted title nullfs layer when publication is aborted.
bool rollback_title_nullfs_mount(const char *title_id, const char *src_path);
// Drop runtime layers for a title while preserving its metadata/link files.
bool unmount_title_runtime_layers(const char *title_id);
// Same operation without expected EBUSY diagnostics during a bounded retry.
bool unmount_title_runtime_layers_quiet(const char *title_id);
// Release every managed title layer while preserving link metadata.
bool unmount_all_title_runtime_layers(void);
// Reconcile the title mount stack against the expected source/backport state.
bool reconcile_title_backport_mount(const char *title_id, const char *src_path,
                                    const char *expected_backport_path,
                                    bool *overlay_active_out);
// Mount a prepared backport overlay on top of an already mounted title.
// FAILED means nmount() failed; missing sources/preconditions are SKIPPED.
backport_overlay_result_t mount_backport_overlay(const char *mount_point,
                                                  const char *backport_path,
                                                  const char *title_id);
// Unmount all managed /system_ex/app/<title_id> mount stacks on shutdown.
bool shutdown_title_mounts(void);
// Remove stale mount links and optionally restore image-backed mounts.
void cleanup_mount_links(const char *removed_source_root,
                         bool unmount_system_ex_bind);
// Unmount and remove title links that point under a source root.
void cleanup_mount_links_for_source_unmount(const char *source_root);
// Unmount runtime stacks backed by USB sources or USB-backed images for sleep.
// Returns true only when every matching USB-backed mount stack was released.
bool cleanup_usb_mount_links_for_suspend(void);
// Recursively copy a directory tree.
int copy_dir(const char *src, const char *dst);
// Copy system metadata with lowercase file and directory names.
int copy_sce_sys_dir(const char *src, const char *dst);
void lowercase_sce_sys_name(char *name);
// Resolve each relative component without case.
bool resolve_sce_sys_file(const char *root, const char *relative,
                          char out[MAX_PATH]);
// Merge a directory tree and set mode as each destination entry is created.
int copy_dir_with_mode(const char *src, const char *dst, mode_t mode);
// Copy a single file.
int copy_file(const char *src, const char *dst);
// Copy a single file and set its mode immediately after creation.
int copy_file_with_mode(const char *src, const char *dst, mode_t mode);

#endif
