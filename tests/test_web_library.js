// Run with node tests/test_web_library.js
"use strict";
const assert = require("node:assert/strict");
const vm = require("node:vm");
const path = require("node:path");
const html = require("node:fs").readFileSync(path.join(__dirname, "../web/index.html"), "utf8");
const source = html.split("<script>")[1].split("</script>")[0];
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
const fullTranslations = vm.runInNewContext(catalog + "\ntranslations");
for (const locale of ["en-US", "ru-RU"]) {
  for (const key of ["exitCard", "consoleDaemon", "shutdownDaemon", "shutdownDaemonHint", "shutdownDaemonConfirm", "shutdownDaemonAccepted", "apiAuthPrompt"]) {
    assert(fullTranslations[locale][key], `missing ${locale}.${key}`);
  }
}
assert(source.includes('api("/shutdown", { confirm: true })'));
assert(html.includes("pad-key square"));
assert(source.includes("requestDaemonShutdown"));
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

function testTabNavigation() {
  const entries = [null], tasks = [];
  let index = 0, onPop, time = 500, closedCount = 0, backCount = 0, shutdownCount = 0;
  const history = {
    get state() { return entries[index]; },
    replaceState(state) { entries[index] = state; },
    pushState(state) { entries.splice(++index, Infinity, state); },
    back() { ++backCount; },
    go(delta) {
      tasks.push(() => {
        assert(index + delta >= 0 && index + delta < entries.length);
        index += delta;
        onPop({ state: entries[index] });
      });
    }
  };
  const flush = () => {
    for (let n = 0; tasks.length; ++n) {
      assert(n < 5, "history must settle without cycling");
      tasks.shift()();
    }
  };
  const navigation = { view: "library", keyboardAt: 0 };
  const elements = {};
  const element = id => elements[id] ??= {
    hidden: true, dataset: {}, textContent: "",
    classList: { toggle() {} }, setAttribute() {}, querySelectorAll: () => []
  };
  const modal = element("modal");
  const pad = { connected: true, mapping: "standard", buttons: [] };
  const ui = {
    history, navigation, playStationBrowser: true, performance: { now: () => time },
    t: key => key,
    requestDaemonShutdown() { ++shutdownCount; },
    window: { addEventListener(type, cb) { if (type === "popstate") onPop = cb; }, scrollTo() {}, close() { ++closedCount; } },
    document: { activeElement: { tagName: "BUTTON" }, querySelector: element },
    navigator: { getGamepads: () => [pad] }, requestAnimationFrame: () => 1,
    $: element, activeDialog: () => modal.hidden ? null : modal,
    closeModal() { modal.hidden = true; }, state: {}, focusControl() {}, refreshPackages() {}, refreshStorage() {}
  };
  const program = section("function switchView(", "function navigate(") +
    section("function goBack(", "function syncDialogFocus(") +
    section("function handleNavigationKey(", "function startGamepad(") +
    section("function isNativeEditor(", "function activateNativeEditor(") +
    "const syncTabHistory = initializeTabHistory(); syncCircleHint();";
  vm.runInNewContext(program, ui);
  const key = value => {
    time += 250;
    let consumed = false;
    ui.handleNavigationKey({ key: value, preventDefault() { consumed = true; } });
    flush();
    return consumed;
  };
  const step = (direction, expected) => {
    time += 250;
    history.go(direction);
    flush();
    assert.equal(navigation.view, expected);
  };
  flush();
  assert.equal(index, 0);
  assert(!key("Escape") && !key("BrowserBack"));
  for (let cycle = 0; cycle < 3; ++cycle) {
    step(1, "packages");
    step(1, "console");
    step(-1, "packages");
    step(-1, "library");
    assert.equal(index, 0);
  }
  assert.equal(entries.length, 3);
  ui.switchView("console");
  flush();
  step(1, "library");
  assert.equal(index, 0);
  assert(key("L1"));
  assert.equal(navigation.view, "console");
  assert(key("R1"));
  assert.equal(navigation.view, "library");
  assert.equal(index, 0);
  modal.hidden = false;
  vm.runInNewContext("syncTabHistory()", ui);
  flush();
  step(-1, "library");
  assert(modal.hidden);
  assert.equal(index, 0);
  step(1, "packages");
  pad.buttons[5] = { pressed: true };
  ui.pollGamepad(time + 1);
  assert.equal(navigation.view, "packages", "one R1 press must move only once");
  assert(key("Escape"));
  assert.equal(index, 0);
  assert.equal(navigation.view, "library");
  assert.equal(element("circleActionLabel").dataset.i18n, "exitCard");
  pad.buttons[5] = { pressed: false };
  pad.buttons[1] = { pressed: true };
  ui.pollGamepad(time + 250);
  assert.equal(closedCount, 1);
  assert.equal(backCount, 1);
  ui.switchView("packages");
  flush();
  assert.equal(element("circleActionLabel").dataset.i18n, "back");
  pad.buttons[1] = { pressed: false };
  pad.buttons[2] = { pressed: true };
  ui.pollGamepad(time + 250);
  assert.equal(shutdownCount, 1);
  modal.hidden = false;
  pad.buttons[2] = { pressed: false };
  ui.pollGamepad(time + 300);
  pad.buttons[2] = { pressed: true };
  ui.pollGamepad(time + 350);
  assert.equal(shutdownCount, 1, "Square must not trigger shutdown while a dialog is open");
  assert(!key("Square"));
  assert.equal(shutdownCount, 1);
  modal.hidden = true;
  assert(key("Square"));
  assert.equal(shutdownCount, 2);
  vm.runInNewContext(program, { ...ui, playStationBrowser: false, history: null });
  console.log("PS5 tab history, shoulder buttons, Circle exit and dialog navigation passed");
}

testTabNavigation();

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
