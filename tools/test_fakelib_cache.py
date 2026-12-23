#!/usr/bin/env python3
"""Check split game and backport cache contents without a console."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

from test_storage_paths import functions


def main():
    root = Path(__file__).resolve().parents[1]
    src = "src/sm_fakelib.c"
    text = (root / src).read_text(encoding="utf-8")

    def section(start, end):
        begin = text.index(start)
        return text[begin:text.index(end, begin)]

    helpers = [
        section("#define FAKELIB_CACHE_VERSION", "typedef struct {"),
        section("typedef struct {\n  uint64_t xor_hash;", "static fakelib_session_t g_fakelib_mount;"),
        functions(root, "src/sm_path_utils.c", ["path_matches_root_or_child"]),
        functions(root, "src/sm_filesystem.c", [
            "open_copy_destination", "lowercase_sce_sys_name", "copy_file_buffered",
            "copy_file_impl", "remove_copy_path", "copy_dir_impl", "copy_dir_with_options",
            "copy_file_with_mode", "copy_dir_with_mode"]),
        section("static fakelib_source_kind_t resolve_game_fakelib_source_for_path",
                "static bool cache_root_is_mounted"),
        section("static bool read_cache_manifest", "static bool ensure_fakelib_cache_root"),
        section("static bool init_cache_context", "static bool remove_fakelib_kernel"),
        functions(root, src, ["copy_fakelib_source", "rebuild_fakelib_cache"]),
    ]
    with tempfile.TemporaryDirectory(prefix="sm-fakelib-") as directory:
        build = Path(directory)
        (build / "fakelib_cache.inc").write_text("\n".join(helpers), encoding="utf-8")
        binary = build / "cache_test"
        command = shlex.split(os.environ.get("CC", "cc")) + [
            "-std=gnu11", "-O1", "-g", "-Wall", "-Werror", "-Wno-unused-function",
            "-I" + str(root / "include"), "-I" + directory,
            str(root / "tests/test_fakelib_cache.c"), "-o", str(binary)]
        subprocess.run(command, check=True)
        subprocess.run([str(binary)], cwd=build, check=True, timeout=30)


if __name__ == "__main__":
    main()
