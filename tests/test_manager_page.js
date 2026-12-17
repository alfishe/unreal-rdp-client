// SPDX-License-Identifier: GPL-3.0-or-later
// The logic of the connection manager's page (src/app/ui/manager.html),
// without a browser: its script runs in node, where the DOM part is
// skipped. usage: node tests/test_manager_page.js src/app/ui/manager.html
"use strict";
const fs = require("fs");
const assert = require("assert");
const vm = require("vm");

const html = fs.readFileSync(process.argv[2], "utf8");
const m = /<script>([\s\S]*)<\/script>/.exec(html);
assert(m, "no script in the page");
const sandbox = { module: { exports: null } };
vm.runInNewContext(m[1], sandbox);
const L = sandbox.module.exports;
assert(L && typeof L.formToProfile === "function", "the logic is exported");

let failed = 0;
function check(name, fn) {
  try { fn(); } catch (e) { failed++; console.log("FAIL " + name + ": " + e.message); }
}
const plain = o => JSON.parse(JSON.stringify(o));

check("splitHost", () => {
  assert.deepStrictEqual(plain(L.splitHost(" h.example ")), { host: "h.example", port: null });
  assert.deepStrictEqual(plain(L.splitHost("h:3390")), { host: "h", port: 3390 });
  assert.deepStrictEqual(plain(L.splitHost("fe80::1")), { host: "fe80::1", port: null });
  assert.deepStrictEqual(plain(L.splitHost("h:123456")), { host: "h:123456", port: null });
});

check("status bar", () => {
  const p = { id: "a", name: "Lab", host: "h", port: 3390, user: "u" };
  assert.deepStrictEqual(plain(L.statusFor(p)), ["Lab \u2014 u @ h:3390", false]);
  assert.deepStrictEqual(plain(L.statusFor(Object.assign({}, p, { running: true, phase: "connected" }))),
                         ["Lab \u2014 connected to u @ h:3390", false]);
  assert.deepStrictEqual(plain(L.statusFor(Object.assign({}, p, { running: true, phase: "connecting" }))),
                         ["Lab \u2014 Connecting\u2026 (u @ h:3390)", false]);
  assert.deepStrictEqual(plain(L.statusFor(Object.assign({}, p, { error: "refused" }))), ["Lab \u2014 refused", true]);
  assert.strictEqual(L.statusCount([]), "");
  assert.strictEqual(L.statusCount([p]), "1 connection");
  assert.strictEqual(L.statusCount([p, Object.assign({}, p, { running: true, phase: "connected" })]),
                     "2 connections, 1 connected");
  assert.strictEqual(L.statusCount([p, Object.assign({}, p, { running: true, phase: "login" })]), "2 connections");
});

const form = over => Object.assign({ host: "h", port: "", name: "", user: "", domain: "", size: "default",
                                     width: "1280", height: "800", fullscreen: false, audio: true,
                                     clipboard: true, resize: true, cert: "default" }, over);

check("formToProfile defaults", () => {
  const r = L.formToProfile(form({}), null);
  assert.deepStrictEqual(plain(r.profile), { id: "", name: "", host: "h", port: 3389, user: "", domain: "",
                                             width: 0, height: 0, fullscreen: false, audio: true,
                                             clipboard: true, remote_resize: true, trust_any_cert: null, advanced: {} });
});

check("formToProfile everything", () => {
  const r = L.formToProfile(form({ host: " h ", port: "3390", name: " N ", user: " u ", domain: "D",
                                   size: "custom", width: "1920", height: "1080", fullscreen: true,
                                   audio: false, clipboard: false, resize: false, cert: "trust" }), { id: "p7" });
  assert.deepStrictEqual(plain(r.profile), { id: "p7", name: "N", host: "h", port: 3390, user: "u", domain: "D",
                                             width: 1920, height: 1080, fullscreen: true, audio: false,
                                             clipboard: false, remote_resize: false, trust_any_cert: true, advanced: {} });
  assert.strictEqual(L.formToProfile(form({ cert: "verify" })).profile.trust_any_cert, false);
});

check("formToProfile host:port wins over the port field", () => {
  assert.strictEqual(L.formToProfile(form({ host: "h:4000", port: "3390" })).profile.port, 4000);
  assert.strictEqual(L.formToProfile(form({ host: "h:4000" })).profile.host, "h");
});

check("formToProfile errors", () => {
  for (const bad of [{ host: "" }, { host: "   " }, { port: "0" }, { port: "65536" }, { port: "12a" },
                     { port: "-1" }, { host: "h:0" }, { host: "h:70000" },
                     { size: "custom", width: "99" }, { size: "custom", height: "16385" },
                     { size: "custom", width: "12.5" }, { size: "custom", width: "" }])
    assert(L.formToProfile(form(bad)).error, JSON.stringify(bad));
  // the size fields do not matter without a custom size
  assert(L.formToProfile(form({ width: "1", height: "x" })).profile);
});

// as advanced_settings_json() sends it (the kinds; the real table is checked in test_manager)
const TABLE = [
  { key: "quality", label: "Quality", kind: "choice", choices: [["ultimate", "U"], ["high", "H"]] },
  { key: "refresh", label: "Frame rate", kind: "number", min: 1, max: 999, auto: true },
  { key: "audio_latency", label: "Output delay", kind: "number", min: -500, max: 500, auto: false },
  { key: "vsync", label: "Vertical sync", kind: "switch", choices: ["on", "off"] },
  { key: "present_pace", label: "Pace", kind: "switch", choices: ["off"] },
  { key: "audio_codecs", label: "Sound formats", kind: "codecs", choices: ["pcm", "opus"] },
];

check("formToAdvanced", () => {
  const ok = v => plain(L.formToAdvanced(v, TABLE).advanced);
  assert.deepStrictEqual(ok({}), {});
  // empty: the default, left out
  assert.deepStrictEqual(ok({ quality: "", refresh: " ", audio_codecs: [] }), {});
  assert.deepStrictEqual(ok({ quality: "high", refresh: " 0144 ", audio_latency: "-20", vsync: "off",
                              audio_codecs: ["opus", "pcm"] }),
                         { quality: "high", refresh: "144", audio_latency: "-20", vsync: "off", audio_codecs: "opus,pcm" });
  assert.deepStrictEqual(ok({ refresh: "AUTO" }), { refresh: "auto" });
  // unknown keys are not sent
  assert.deepStrictEqual(ok({ nope: "1" }), {});
  for (const bad of [{ quality: "best" }, { refresh: "0" }, { refresh: "1000" }, { refresh: "6e1" }, { refresh: "1.5" },
                     { audio_latency: "auto" }, { audio_latency: "-501" }, { vsync: "maybe" }, { present_pace: "on" }])
    assert(L.formToAdvanced(bad, TABLE).error, JSON.stringify(bad));
  // the error names the setting, and stops the save
  assert(/Frame rate/.test(L.formToAdvanced({ refresh: "x" }, TABLE).error));
  assert(L.formToProfile(Object.assign(form({}), { advanced: { refresh: "x" } }), null, TABLE).error);
  assert.strictEqual(L.advancedCount({ advanced: { a: "1", b: "2" } }), 2);
  assert.strictEqual(L.advancedCount({}), 0);
});

check("profileToForm round trip", () => {
  const p = { id: "p1", name: "N", host: "h", port: 3390, user: "u", domain: "D", width: 1024, height: 768,
              fullscreen: true, audio: false, clipboard: true, remote_resize: false, trust_any_cert: false,
              advanced: { quality: "high", refresh: "120", vsync: "off", audio_codecs: "opus,pcm" } };
  const back = L.formToProfile(L.profileToForm(p), p, TABLE).profile;
  assert.deepStrictEqual(plain(back), p);
  const d = { id: "p2", name: "", host: "h", port: 3389, user: "", domain: "", width: 0, height: 0,
              fullscreen: false, audio: true, clipboard: true, remote_resize: true, trust_any_cert: null,
              advanced: {} };
  assert.deepStrictEqual(plain(L.formToProfile(L.profileToForm(d), d, TABLE).profile), d);
  assert.strictEqual(L.profileToForm(d).port, "");
  assert.strictEqual(L.profileToForm(null).host, "");
});

check("texts", () => {
  assert.strictEqual(L.title({ name: "", host: "h" }), "h");
  assert.strictEqual(L.title({ name: "N", host: "h" }), "N");
  assert.strictEqual(L.subtitle({ host: "h", port: 3389, user: "" }), "h");
  assert.strictEqual(L.subtitle({ host: "h", port: 3390, user: "u" }), "u @ h:3390");
  assert.strictEqual(L.subtitle({ host: "h", port: 3389, user: "u", temporary: true }), "u @ h \u00b7 not saved");
  // running: the phase the session wrote; connected only once the desktop shows
  assert.strictEqual(L.stateText({ running: true, phase: "connected", error: "x" }), "Connected");
  assert.strictEqual(L.stateText({ running: true, phase: "connecting" }), "Connecting\u2026");
  assert.strictEqual(L.stateText({ running: true, phase: "" }), "Connecting\u2026");
  assert.strictEqual(L.stateText({ running: true, phase: "certificate" }), "Waiting: the server's certificate changed");
  assert.strictEqual(L.stateText({ running: true, phase: "login" }), "Waiting for the login");
  assert.strictEqual(L.stateText({ running: false, error: "x" }), "x");
  assert.strictEqual(L.stateText({}), "");
});

check("menuAt keeps the menu inside", () => {
  assert.deepStrictEqual(plain(L.menuAt(10, 10, 100, 80, 600, 400)), { left: 10, top: 10 });
  assert.deepStrictEqual(plain(L.menuAt(580, 390, 100, 80, 600, 400)), { left: 496, top: 316 });
  assert.deepStrictEqual(plain(L.menuAt(-5, -5, 100, 80, 600, 400)), { left: 4, top: 4 });
  // a view smaller than the menu: top left
  assert.deepStrictEqual(plain(L.menuAt(50, 50, 300, 300, 200, 200)), { left: 4, top: 4 });
});

// no data reaches the page as markup: the page never uses innerHTML
check("no innerHTML", () => assert(!/innerHTML|outerHTML|insertAdjacentHTML|document\.write/.test(m[1])));

if (failed) { console.log(failed + " check(s) failed"); process.exit(1); }
console.log("ok");
