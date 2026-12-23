// Run with node tests/test_web_library.js
"use strict";
const assert = require("node:assert/strict");
const vm = require("node:vm");
const path = require("node:path");
const source = require("node:fs").readFileSync(path.join(__dirname, "../web/index.html"), "utf8")
  .split("<script>")[1].split("</script>")[0];
new vm.Script(source);

function section(start, end) {
  const offset = source.indexOf(start);
  const limit = source.indexOf(end, offset);
  assert(offset >= 0 && limit > offset, start);
  return source.slice(offset, limit);
}

const controls = {
  search: { value: "" }, filter: { value: "all" },
  librarySort: { value: "default", addEventListener(event, callback) { this[event] = callback; } }
};
const games = [
  { title_name: "Game 10", title_id: "A", platform: "ps5" },
  { title_name: "game 2", title_id: "B", platform: "ps4" },
  { title_id: "C", platform: "ps5" }
];
const data = new Map();
const context = {
  $: id => controls[id], state: { games }, currentLanguage: "en-US",
  localStorage: { getItem: key => data.get(key), setItem: (key, value) => data.set(key, value) },
  renderGames() {}
};
const catalog = section("const translations =", "const byteUnits =");
const labels = vm.runInNewContext(catalog + "\nObject.values(translations)");
assert(labels.every(locale => locale.librarySort && locale.sortDefault));
const setup = section("const librarySort =", '$("language").addEventListener');
vm.runInNewContext(setup, context);
const filtered = vm.runInNewContext(section("function filteredGames()", "function renderGames()") + "\nfilteredGames", context);
const ids = () => filtered().map(game => game.title_id).join("");
assert.equal(ids(), "ABC");
controls.librarySort.value = "asc";
controls.librarySort.change();
assert.equal(ids(), "CBA");
controls.librarySort.value = "default";
vm.runInNewContext(setup, { ...context });
assert.equal(controls.librarySort.value, "asc");
controls.filter.value = "ps5";
assert.equal(ids(), "CA");
controls.librarySort.value = "desc";
assert.equal(ids(), "AC");
controls.search.value = "GAME";
assert.equal(ids(), "A");
assert.equal(games.map(game => game.title_id).join(""), "ABC");
console.log("Library sorting, filtering, translations and persistence passed");

async function testFolderInstallation() {
  assert(labels.every(locale => locale.packageInstallAll && locale.packageMultipleBases));
  const controls = {};
  const $ = id => controls[id] ??= { querySelectorAll: () => [] };
  const path = "smb://nas/games";
  const state = {
    packages: { path, entries: [], truncated: true },
    browserFiles: [], packageQueue: { entries: [] }
  };
  const calls = [];
  let confirmed = false, polls = 0;
  const ui = {
    $, state, playStationBrowser: true, document: {}, t: key => key,
    confirmAction: async message => {
      assert(message.includes(path));
      return confirmed;
    },
    api: async (route, payload) => {
      calls.push([route, payload.action, payload.path]);
      return { active: true };
    },
    renderStorageJob(job) { state.storageJob = job; },
    scheduleStorageJobPoll() { ++polls; },
    focusControl() {}, refreshPackageQueue() {}
  };
  vm.runInNewContext(section("function packageKind(", "function trashButton(") +
    section("async function installFolderPackages(", "function packageSdkVersion("), ui);
  const button = $("packageInstallAll");
  ui.updatePackageActions();
  assert(!button.disabled);
  await ui.installFolderPackages();
  assert.equal(calls.length, 0);
  confirmed = true;
  for (const queue of [state.browserFiles, state.packageQueue.entries]) {
    queue.push({});
    ui.updatePackageActions();
    assert(button.disabled);
    await ui.installFolderPackages();
    queue.pop();
  }
  state.packages.truncated = false;
  ui.updatePackageActions();
  assert(button.disabled);
  state.packages.entries.push({ kind: "patch", installable: true });
  ui.updatePackageActions();
  await ui.installFolderPackages();
  assert.deepEqual(calls, [["/packages/queue", "start_folder", path]]);
  assert(button.disabled && polls === 1);
  console.log("Folder installation confirmation, queue guards and polling passed");
}

testFolderInstallation().catch(error => { console.error(error); process.exitCode = 1; });
