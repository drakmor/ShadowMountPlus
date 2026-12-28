#!/usr/bin/env python3
"""Run host regression tests for sm_log.c (thread safety and rotation)."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="sm-log-") as directory:
        build = Path(directory)
        binary = build / "test_log"
        command = shlex.split(os.environ.get("CC", "cc")) + [
            "-std=gnu11", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-Werror",
            "-DSM_LOG_MAX_BYTES=512",
            "-I" + str(root / "include"),
            str(root / "tests/test_log.c"), "-o", str(binary),
        ]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        subprocess.run(command, check=True)
        subprocess.run([str(binary)], check=True, timeout=30, cwd=build)


if __name__ == "__main__":
    main()
