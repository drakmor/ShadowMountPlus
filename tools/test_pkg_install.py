#!/usr/bin/env python3
"""Exercise the PKG installation worker with a simulated native installer."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

from test_storage_paths import functions


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    internal = (root / "src/sm_api_internal.h").read_text(encoding="utf-8")
    api = "src/sm_api_jobs.c"
    source = (root / api).read_text(encoding="utf-8")

    def typedef(text, name):
        suffix = "} " + name + ";"
        end = text.index(suffix)
        return text[text.rindex("typedef ", 0, end):end + len(suffix)]

    types = "\n".join(
        [typedef(internal, name) for name in [
            "game_storage_operation_t", "storage_job_state_t", "usb_eject_blocker_t",
            "storage_job_t", "package_batch_t"]]
        + [typedef(source, name) for name in [
            "pkg_job_context_t", "pkg_result_snapshot_t", "pkg_submit_t"]]
    )
    worker = functions(root, "src/sm_path_utils.c", ["path_matches_root_or_child"])
    worker += "\n" + functions(root, api, [
        "storage_job_is_active", "storage_job_is_cancellable", "storage_job_state_name",
        "same_package", "compare_folder_packages", "collect_folder_packages",
        "submit_native_package", "publish_package_progress", "prepare_next_package_locked",
        "prepare_package_uri", "package_install_thread"])
    with tempfile.TemporaryDirectory(prefix="sm-pkg-install-") as directory:
        build = Path(directory)
        (build / "pkg_types.inc").write_text(types, encoding="utf-8")
        (build / "pkg_worker.inc").write_text(worker, encoding="utf-8")
        binary = build / "pkg_install"
        command = shlex.split(os.environ.get("CC", "cc")) + [
            "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-pthread",
            "-I" + str(root / "include"), "-I" + str(build),
            str(root / "tests/test_pkg_install.c"), "-o", str(binary)]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
            if sys.platform == "linux":
                # Avoid intermittent ASan startup failures with GCC 9 under WSL.
                command.append("-no-pie")
        subprocess.run(command, check=True)
        subprocess.run([str(binary)], check=True, timeout=30, cwd=build)


if __name__ == "__main__":
    main()
