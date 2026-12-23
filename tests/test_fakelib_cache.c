#include "host_platform.h"

#include "sm_limits.h"
#include <sys/time.h>
static char cache[MAX_PATH], game[MAX_PATH], backport[MAX_PATH],
    global[MAX_PATH], emus[MAX_PATH];
#define FAKELIB_CACHE_PATH cache
#define cache_root_is_mounted(path) false
#define copy_param_json_rewrite(...) (-1)
#define log_debug(...) ((void)0)
#define sm_config_title_global_fakelib_excluded(...) false
#define sm_config_title_fakelib_mode(cfg, id) ((cfg)->mode)
#define SM_FAKELIB_EMULATORS 2
#define resolve_backport_path_for_title(t, r, out) (strcpy(out, backport), true)
typedef struct {
  int mode;
  bool global_fakelib_enabled, global_fakelib_game_priority,
      update_emulators_enabled;
  char *global_fakelib_path, *emulators_path;
} runtime_config_t;

#include "fakelib_cache.inc"

static void put(const char *dir, const char *name, const char *s) {
  char path[2048];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  FILE *f = fopen(path, "w");
  assert(f);
  fputs(s, f);
  assert(fclose(f) == 0);
}
static void expect(const char *name, const char *s) {
  char buf[64] = {0}, path[2048];
  snprintf(path, sizeof(path), "%s/ID/fakelib/%s", cache, name);
  FILE *f = fopen(path, "r");
  if (!s) {
    assert(!f && errno == ENOENT);
    return;
  }
  assert(f);
  assert(fread(buf, 1, sizeof(buf) - 1, f) == strlen(s));
  fclose(f);
  assert(!strcmp(buf, s));
}
int main(void) {
  char temp[] = "fixture-XXXXXX";
  assert(mkdtemp(temp) && chdir(temp) == 0);
  char dir[MAX_PATH - 32];
  assert(getcwd(dir, sizeof(dir)));
  sprintf(cache, "%s/cache", dir);
  sprintf(game, "%s/game", dir);
  sprintf(backport, "%s/bp", dir);
  sprintf(global, "%s/global", dir);
  sprintf(emus, "%s/emus", dir);
  mkdir(cache, 0755);
  mkdir(game, 0755);
  mkdir(backport, 0755);
  mkdir(global, 0755);
  mkdir(emus, 0755);
  mkdir("game/fakelib", 0755);
  mkdir("bp/fakelib", 0755);
  // Sibling names must survive a deep traversal with one shared path buffer.
  assert(!mkdir("tree", 0755));
  char nested[MAX_PATH] = "tree";
  for (int i = 0; i < 80; ++i) {
    strcat(nested, "/a");
    assert(!mkdir(nested, 0755));
  }
  put(nested, "file", "content");
  put("tree", "sibling", "other");
  fakelib_cache_signature_t before, after;
  assert(compute_source_signature("tree", &before) && before.entry_count == 82);
  put(nested, "file", "changed content");
  assert(compute_source_signature("tree", &after) && after.entry_count == 82);
  assert(!cache_signatures_equal(&before, &after));
  put(game, "fakelib/onlyGame", "g");
  put(game, "fakelib/same", "a");
  put(backport, "fakelib/bp", "b");
  put(backport, "fakelib/same", "b");
  put(game, "fakelib/libkernel.sprx", "excluded");
  put(game, "fakelib/libSceAmpr.sprx", "orig");
  put(global, "same", "global");
  put(emus, "libSceAmpr.sprx", "updated");
  runtime_config_t cfg = {.global_fakelib_path = global,
                          .emulators_path = emus};
  fakelib_cache_context_t ctx;
  char source[MAX_PATH];
  bool separate;
  assert(resolve_game_fakelib_source_for_path("ID", game, true, source,
                                              &separate) ==
             FAKELIB_SOURCE_COMPOSABLE &&
         separate);
  // Test no global directory, game priority, global priority and emulators
  // only.
  for (int i = 0; i < 4; i++) {
    cfg.global_fakelib_enabled = i > 0;
    cfg.global_fakelib_game_priority = i == 1;
    cfg.update_emulators_enabled = i > 0;
    cfg.mode = i == 3 ? 2 : 1;
    assert(init_cache_context("ID", source, game, true, false, &ctx, &cfg));
    assert(compute_cache_context_signatures(&ctx) &&
           cache_context_requires_cache(&ctx));
    assert(rebuild_fakelib_cache("ID", &ctx));
    expect("onlyGame", i == 3 ? NULL : i ? "changed" : "g");
    expect("bp", i == 3 ? NULL : "b");
    expect("libkernel.sprx", NULL);
    expect("same", i == 3 ? NULL : i == 2 ? "global" : "b");
    expect("libSceAmpr.sprx", i ? "updated" : "orig");
    char cr[2048];
    snprintf(cr, sizeof(cr), "%s/ID", cache);
    fakelib_cache_manifest_t m;
    assert(read_cache_manifest(cr, &m, NULL));
    assert(cache_manifest_is_current(&m, &ctx));
    if (i == 0) {
      put(game, "fakelib/onlyGame", "changed");
      assert(compute_cache_context_signatures(&ctx));
      assert(!cache_manifest_is_current(&m, &ctx));
    }
  }
  mkdir("bp/fakelib2", 0755);
  assert(resolve_game_fakelib_source_for_path(
             "ID", game, true, source, &separate) == FAKELIB_SOURCE_FAKELIB2);
  assert(init_cache_context("ID", source, game, true, true, &ctx, &cfg) &&
         !ctx.base_path[0]);
  puts("FakeLib: split sources, overrides, filtering, cache refresh and "
       "exclusive mode passed");
}
