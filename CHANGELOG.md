# ShadowMountPlus (popking159 fork) — Release Changelog

## Unreleased (1.7beta17)

- **Stop ShadowMount+ with Square (`□`):** Added a Square (`□`) controller shortcut and footer hint to trigger the stop-daemon confirmation dialog from the web UI (suppressed while a dialog or text editor is open). Shares `requestDaemonShutdown()` with the **Settings → System → Stop ShadowMount+** button.

## 1.7beta16

Changes included relative to upstream `1.7beta14a`:

### Web Interface & Controller UX
- **Exit card with Circle (`O`):** Pressing Circle (`O`) on the **Library** tab root in the PS5 browser closes the ShadowMount+ card (`window.close()` / `history.back()` fallback for gamepad, native back for keyboard). The footer hint dynamically switches between **Exit** and **Back**.
- **Stop ShadowMount+ button:** Added **Settings → System → Stop ShadowMount+** with a confirmation prompt backed by the new `POST /api/v1/shutdown` endpoint (`{"confirm": true}`; returns `409` / `storage_busy` if a storage job or PKG queue is active).
- **Optional API token prompt:** When `[api] auth_token` is configured, the web UI stores the token in `sessionStorage`, prompts on `401` (`auth_required`), sends `Authorization: Bearer <token>`, and appends `?auth=` to icon requests.
- Added `en-US` and `ru-RU` translations for the new exit, shutdown, and authentication UI strings.

### Security & Integrity
- **Same-origin API default & security headers:** All responses now include `X-Content-Type-Options: nosniff`, and HTML/JSON/error responses include `X-Frame-Options: DENY`. Wildcard CORS and Private Network Access headers are now disabled by default and opt-in via `[api] allow_cors = on`; when off, cross-origin `POST` requests are rejected with `403`.
- **Optional Bearer authentication:** Configure `[api] auth_token` in `config.ini` to require constant-time Bearer token auth on `/api/v1/*` endpoints.
- **WebSocket `Origin` validation:** Rejects cross-site WebSocket upgrade requests on the browser PKG streaming server with `403 Forbidden`.
- **HTTPS-only AMPR updater + optional SHA-256 pinning:** `[emulators] ampr_update_url` now requires `https://`, and optional `[emulators] ampr_sha256` (64-character hex digest) is verified before replacing `libSceAmpr.sprx`.
- **Tighter file permissions:** Narrowed internal daemon, config, log, cache, and homebrew `mkdir`/`open` modes from `0777`/`0666` to `0755`/`0644` while leaving PS5 game/sandbox mount permissions unchanged.

### Reliability, Architecture & Build
- **Thread-safe error tracking & log rotation:** Changed `g_last_error` in `sm_log.c` to `_Thread_local` and added automatic 5 MiB `debug.log` → `debug.log.1` rotation (covered by `tools/test_log.py`).
- **Nanosecond + WAL-aware `app.db` cache stamp:** Prevents stale title caches on same-second updates or WAL writes by tracking `st_mtim` (sec/nsec), `st_size`, and `app.db-wal`.
- **API modularization & cleanup:** Split `src/sm_api_service.c` into `src/sm_api_internal.h` plus 5 domain modules (`sm_api_service.c`, `sm_api_games.c`, `sm_api_settings.c`, `sm_api_files.c`, `sm_api_jobs.c`), removed orphaned `src/pkg_helper_asset.c`, and replaced the last 3 `strcpy()` calls with `strlcpy()`.
- **Versioned release assets & CI:** Release builds now publish **`shadowmountplus-popking-<version>.elf`** and **`ShadowMountPlus-popking-<version>.zip`**, verified by a parallel `host-tests` job and accelerated with `pacbrew-repo` package caching.

### New Optional `config.ini` Keys
```ini
[api]
# allow_cors = off
# auth_token =

[emulators]
# ampr_sha256 =
```
