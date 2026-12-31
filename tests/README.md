Host regression tests (Linux/WSL; no console connection):

```sh
python3 tools/test_runtime_config.py --sanitize
python3 tools/test_shellcore.py --sanitize
python3 tools/test_sleep_lifecycle.py --sanitize
python3 tools/test_scan_permissions.py
python3 tools/test_exec_permissions.py
python3 tools/test_shellcore_launch.py --sanitize
python3 tools/test_sandbox_cleanup.py
```

The config test compiles the production implementation with host stubs for
logging, localization and backend names. It checks concurrent initialization,
snapshot lifetime, coherent reads during repeated file reloads, path/rule
getters, unchanged settings and restoration of defaults after file removal.
The ShellCore tests cover actual ptrace results, credential restoration, hook
repair, partial writes, failed rollback, detach failures and shutdown ownership.
If ASan cannot initialize under WSL, prefix either Python command with
`setarch x86_64 -R` to disable ASLR for that process.

The scan permission test checks inaccessible roots and descendants in watcher
discovery while keeping content scans and real I/O failures strict.

The exec permission test checks that game executables gain only their missing
execute bits, and that directories and symlink targets are left unchanged.

The sleep lifecycle tests exercise the watcher and the resource owners with
a simulated clock, process events and mount failures. They cover late exits,
retained games, process handoff, wake and stop during cleanup, bounded retries
and USB teardown ordering. They run on the host without a console. Real
suspend and resume still require hardware testing.
