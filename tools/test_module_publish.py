#!/usr/bin/env python3
"""Check that a module gets its new name when link() fails, as on the PS5."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="sm-module-publish-") as directory:
        binary = Path(directory) / "module_publish"
        source = (root / "src/sm_scan.c").read_text(encoding="utf-8")
        function = re.search(
            r"^static int publish_module_name\([^;{]*\) \{.*?^\}",
            source, re.MULTILINE | re.DOTALL)
        if not function:
            raise RuntimeError("Cannot find publish_module_name")
        (Path(directory) / "module_publish.inc").write_text(
            function.group(0), encoding="utf-8")
        command = shlex.split(os.environ.get("CC", "cc")) + [
            "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-I" + str(root / "include"),
            "-I" + directory,
            str(root / "tests/test_module_publish.c"), "-o", str(binary)]
        subprocess.run(command, check=True)
        subprocess.run([str(binary)], check=True, timeout=30)


if __name__ == "__main__":
    main()
