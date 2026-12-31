#!/usr/bin/env python3
"""Host regression tests for Rest Mode lifecycle and cleanup."""

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
from test_storage_paths import functions


def extract_between(text, start_marker, end_marker):
    start = text.index(start_marker)
    end = text.index(end_marker, start)
    return text[start:end]


def extract_watcher_loops(lifecycle_text):
    start = lifecycle_text.index("  sleep_lifecycle_state_t sleep_state;")
    awake_marker = (
        "    struct kevent event;\n    struct timespec timeout;\n"
        "    const struct timespec *timeout_ptr = compute_game_wait_timeout("
    )
    end_sleep_resume = lifecycle_text.index(awake_marker, start)
    end_awake_dispatch = lifecycle_text.index("    poll_game_modules(kq);", end_sleep_resume)
    body_sleep_resume = lifecycle_text[start:end_sleep_resume]
    body_full = lifecycle_text[start:end_awake_dispatch]
    return (
        "static void simulate_watcher_loop(int *sandbox_watch_fd_ptr) {\n"
        "  int kq = 44;\n"
        "  int sandbox_watch_fd = *sandbox_watch_fd_ptr;\n"
        + body_sleep_resume
        + "    break;\n  }\n"
        "  *sandbox_watch_fd_ptr = sandbox_watch_fd;\n"
        "}\n\n"
        "static void simulate_watcher_full_loop(int *sandbox_watch_fd_ptr) {\n"
        "  int kq = 44;\n"
        "  int sandbox_watch_fd = *sandbox_watch_fd_ptr;\n"
        + body_full
        + "    break;\n  }\n"
        "  *sandbox_watch_fd_ptr = sandbox_watch_fd;\n"
        "}\n"
    )


def build_and_run(root, sanitize, opt_level):
    fakelib = (root / "src/sm_fakelib.c").read_text(encoding="utf-8")
    pkg = (root / "src/sm_pkg_backport.c").read_text(encoding="utf-8")
    shellcore = (root / "src/sm_shellcore_service.c").read_text(encoding="utf-8")
    lifecycle = (root / "src/sm_game_lifecycle.c").read_text(encoding="utf-8")

    fakelib_types = "\n".join([
        extract_between(fakelib, "#define SANDBOX_USB_ROOT_COUNT",
                        "#define FAKELIB_CACHE_HAS_GLOBAL"),
        extract_between(fakelib, "typedef struct {\n  // An empty source",
                        "typedef struct {\n  uint64_t xor_hash;"),
        "static fakelib_session_t g_fakelib_mount;",
        "static pthread_mutex_t g_fakelib_mutex = PTHREAD_MUTEX_INITIALIZER;",
    ])
    pkg_types = "\n".join([
        extract_between(pkg, "#define PKG_BACKPORT_MAX_SESSIONS",
                        "#define PKG_BACKPORT_MAX_DIRECTORY_DEPTH"),
        extract_between(pkg, "typedef struct {\n  uint32_t destination_offset;",
                        "_Static_assert(sizeof(nsfs_redirect_desc_t)"),
        "static pthread_mutex_t g_pkg_backport_mutex = PTHREAD_MUTEX_INITIALIZER;",
        "static pkg_backport_session_t g_pkg_backport_sessions[PKG_BACKPORT_MAX_SESSIONS];",
    ])
    shellcore_types = (
        extract_between(shellcore, "typedef struct {",
                        "#define SHELLCORE_RELEASE_MAX_ATTEMPTS")
        + "\n"
        + "\n".join(re.findall(r"^#define SHELLCORE_RELEASE_.*$", shellcore, re.M))
    )
    lifecycle_types = (
        extract_between(lifecycle, "#define MAX_PENDING_GAME_EXEC_CANDIDATES",
                        "static pthread_t g_game_lifecycle_thread;")
        + "\nstatic atomic_bool g_game_lifecycle_stop_requested = false;\n"
        + "static int g_game_lifecycle_wake_pipe[2] = {8, 9};\n"
        + extract_between(lifecycle, "static _Atomic pid_t g_active_game_pid = 0;",
                          "static _Atomic uint64_t g_app_focus_state;")
        + "\nstatic char g_active_game_title_id[MAX_TITLE_ID];\n"
        + "static void handle_game_exec(int kq, pid_t pid);\n"
        + "static void handle_game_exit(pid_t pid);\n"
        + "static void finalize_pending_game_exit(void);\n"
    )

    helpers = "\n\n".join([
        functions(root, "src/sm_path_utils.c", [
            "is_under_image_mount_base", "path_matches_root_or_child", "find_usb_storage_root",
            "is_usb_storage_path",
        ]),
        functions(root, "src/sm_fakelib.c", [
            "fakelib_session_active", "is_sandbox_usb_root",
            "cleanup_fakelib_mount", "schedule_fakelib_cleanup",
            "sm_fakelib_game_next_cleanup_us",
            "sm_fakelib_game_has_pending_cleanup",
            "sm_fakelib_game_poll_cleanup",
            "sm_fakelib_game_set_usb_suspended",
            "sm_fakelib_game_on_exit",
        ]),
        functions(root, "src/sm_pkg_backport.c", [
            "schedule_pkg_cleanup", "sm_pkg_backport_next_cleanup_us",
            "sm_pkg_backport_has_pending_cleanup",
            "sm_pkg_backport_poll_cleanup", "sm_pkg_backport_on_exit",
        ]),
        functions(root, "src/sm_shellcore_service.c", [
            "launch_preparation_pending_locked", "owner_release_blocked_locked",
            "blocked_exit_owners_locked", "resume_unblocked_exit_locked",
            "take_deferred_release_wake_locked", "resume_unblocked_exited_owners_locked", "mount_owner_matches",
            "find_mount_owner_locked", "clear_mount_owner", "set_mount_owner",
            "reset_exit_retry_locked", "clear_unresolved_release_locked",
            "remember_unresolved_release_locked", "claim_prepared_title", "clear_owned_title",
            "finish_prepared_title",
            "schedule_exit_retry_locked", "begin_runtime_release", "end_runtime_release",
            "shellcore_service_stopping",
            "release_title_runtime_expected", "release_title_runtime",
            "sm_shellcore_release_title_runtime",
            "sm_shellcore_service_bind_prepared_app",
            "can_reclaim_owner_locked", "sm_shellcore_service_reclaim_exited_app",
            "sm_shellcore_service_note_game_exit",
            "sm_shellcore_service_next_exit_cleanup_us",
            "handle_unresolved_releases",
            "sm_shellcore_service_release_exited_titles",
            "sm_shellcore_service_has_prepared_mount",
            "sm_shellcore_service_usb_suspend_blocked",
            "sm_shellcore_service_title_is_prepared",
            "reset_switch_title_mount",
            "handle_launch_failed_request", "sm_shellcore_end_external_mutation",
        ]),
        functions(root, "src/sm_game_lifecycle.c", [
            "published_game_active", "publish_background_game_state",
            "publish_active_game_pid", "publish_game_exit_handoff_pending",
            "publish_active_game", "consume_active_game",
            "game_lifecycle_stop_requested", "snapshot_active_game_with_app",
            "snapshot_active_game", "clear_deferred_sleep_execs",
            "queue_deferred_sleep_exec", "remove_deferred_sleep_exec",
            "replay_deferred_sleep_execs", "title_is_usb_backed",
            "active_game_is_usb_backed", "min_nonzero_u64",
            "is_process_alive", "clear_pending_game_exit",
            "queue_pending_game_exit", "same_application_identity",
            "try_game_process_handoff", "dispatch_game_launch",
            "clear_pending_game_launch", "clear_all_pending_game_launches",
            "handle_sandbox_watch_event", "clear_suspended_game_snapshot",
            "handle_game_exit_for_sleep", "handle_sleep_kevent",
            "dispatch_awake_kevent",
            "drain_game_lifecycle_events_nowait", "find_pending_game_launch",
            "next_pending_game_wake_us", "next_pending_exit_wake_us",
            "compute_game_wait_timeout",
            "finalize_game_exit", "finalize_pending_game_exit",
            "handle_game_exit", "terminate_game_for_sleep",
            "next_sleep_cleanup_wake_us",
            "wait_for_shellcore_exit_cleanup_for_sleep",
            "compute_sleep_wait_timeout", "update_sleep_retry",
            "try_sleep_usb_cleanup",
            "process_sleep_cleanup_work", "restore_suspended_game_on_resume",
            "sm_game_lifecycle_has_active_game",
        ]),
        extract_watcher_loops(lifecycle),
    ])

    scan_inc = functions(root, "src/sm_scan.c", ["unmount_usb_sources_for_suspend"])

    with tempfile.TemporaryDirectory(prefix="sm-sleep-lifecycle-") as directory:
        build = Path(directory)
        (build / "sleep_types.inc").write_text(
            "\n\n".join([fakelib_types, pkg_types, shellcore_types, lifecycle_types]),
            encoding="utf-8",
        )
        (build / "sleep_scan.inc").write_text(scan_inc, encoding="utf-8")
        (build / "sleep_helpers.inc").write_text(helpers, encoding="utf-8")
        fs_c = (root / "src/sm_filesystem.c").read_text(encoding="utf-8")
        fs_types = "\n\n".join([
            '#include "sm_paths.h"',
            extract_between(fs_c, "typedef struct {\n  char mount_link",
                            "static void build_title_link_paths"),
            extract_between(fs_c, "typedef enum {\n  TITLE_STACK_TOP_NONE",
                            "static bool path_is_managed_backport_for_title"),
            extract_between(fs_c, "typedef struct {\n  const char *removed_source_root;",
                            "static bool cleanup_mount_links_entry"),
        ])
        fs_helpers = "\n\n".join([
            functions(root, "src/sm_path_utils.c", [
                "is_under_image_mount_base", "path_matches_root_or_child",
                "find_usb_storage_root", "is_usb_storage_path",
            ]),
            functions(root, "src/sm_filesystem.c", [
                "title_stack_top_is_managed",
                "cleanup_mount_links_entry",
                "cleanup_usb_mount_links_for_suspend",
            ]),
            functions(root, "src/sm_image.c", [
                "unmount_usb_image_mounts_for_suspend",
            ]),
            functions(root, "src/sm_scan.c", [
                "unmount_usb_sources_for_suspend",
            ]),
        ])
        (build / "fs_types.inc").write_text(fs_types, encoding="utf-8")
        (build / "fs_helpers.inc").write_text(fs_helpers, encoding="utf-8")
        flags = [
            "-std=gnu11", f"-O{opt_level}", "-g", "-pthread", "-Wall", "-Wextra",
            "-Werror", "-I" + str(root / "include"), "-I" + str(build),
        ]
        if sanitize:
            flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        cc = shlex.split(os.environ.get("CC", "cc"))
        for name in ("test_sleep_lifecycle", "test_sleep_usb"):
            binary = build / name
            source = root / "tests" / (name + ".c")
            subprocess.run(cc + flags + [str(source), "-o", str(binary)], check=True)
            # Fail on a lost wakeup or recursive service lock.
            subprocess.run([str(binary)], check=True, timeout=10)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--opt", default="2", choices=["1", "2"])
    args = parser.parse_args()
    build_and_run(Path(__file__).resolve().parents[1], args.sanitize, args.opt)


if __name__ == "__main__":
    main()
