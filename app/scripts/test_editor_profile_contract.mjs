#!/usr/bin/env node
/**
 * Contract: editor profile hygiene for the one-click Kilo Code / OpenCode setup (2026-11-29).
 * - every patch_kilo_config call goes through editorPatchCfg (max_out 0 = derived in main.rs,
 *   ctx = the server's real context via editorCtx / the re-patch offers), never a fixed 4096
 * - local context change → re-patch offer in the Connect tab (editorLocalRepatchCtx), EN+DE
 * - main.rs merges (merge_editor_config): timeouts ≥ 600 s, limit from ctx, small_model local,
 *   no shell auto-approval, no invalid experimental.codebase_search
 * - copy snippets advertise ≥ 600 s timeouts
 * Review fixes (bench/RESULTS.md "editor config review fixes"):
 * - "Patch in" = mode full; re-patch offers + indexing setup = limits_only (never the model)
 * - patch result {path, backup, symlink} → backup path + symlink API-key warning in the toast
 * - a refused file (config_not_json / config_unreadable) → EN/DE message + copy snippet
 * - "Regenerate key" reports skipped files; agent.intro says 600 s
 * Schemas: https://opencode.ai/config.json, https://app.kilo.ai/config.json (bench/RESULTS.md E7).
 */
import assert from "node:assert/strict";
import fs from "node:fs";

const html = fs.readFileSync(new URL("../dist/index.html", import.meta.url), "utf8");
const js = fs.readFileSync(new URL("../dist/app.js", import.meta.url), "utf8");
const rust = fs.readFileSync(new URL("../src-tauri/src/main.rs", import.meta.url), "utf8");

const grab = (name) => {
  const i = js.indexOf(`function ${name}(`);
  assert.ok(i >= 0, `missing ${name}`);
  return js.slice(i, js.indexOf("\n}\n", i) + 2);
};

// ---- every patch call uses the shared config builder ----
const calls = [...js.matchAll(/invoke\("patch_kilo_config",\s*([^)]*)\)/g)].map((m) => m[1]);
assert.ok(calls.length >= 4, `expected ≥ 4 patch calls, got ${calls.length}`);
for (const c of calls) assert.match(c, /^\{ cfg: editorPatchCfg\(/, `patch call bypasses editorPatchCfg: ${c}`);
assert.ok(!/max_out:\s*4096/.test(js), "fixed max_out 4096 is gone");

const env = new Function(`${grab("editorPatchCfg")}${grab("editorCtx")}${grab("editorLocalRepatchCtx")}
  const state = { def: { home: "/Users/x" }, apiKey: "k", running: false, runningCfg: null, remote: null };
  const BASE_URL = "http://127.0.0.1:8080/v1"; const agentModelId = () => "slipstream";
  const apiKeyForEditors = () => state.apiKey || "sk-local";
  let ctxInput = "32768"; const $ = (id) => ({ value: ctxInput });
  return { editorPatchCfg, editorCtx, editorLocalRepatchCtx, state, setCtxInput: (v) => { ctxInput = v; } };`)();
const c = env.editorPatchCfg("opencode", 40960);
assert.deepEqual(c, { home: "/Users/x", base_url: "http://127.0.0.1:8080/v1", model: "slipstream", api_key: "k",
  ctx: 40960, max_out: 0, target: "opencode", mode: "full" });
assert.equal(env.editorPatchCfg("kilo", 1, "limits_only").mode, "limits_only");
// editorCtx: Settings value when stopped, the started value while running, the used Mac's n_ctx when remote
assert.equal(env.editorCtx(), 32768);
env.state.running = true; env.state.runningCfg = { ctx: 40960 };
assert.equal(env.editorCtx(), 40960, "running engine's context wins over an edited Settings field");
env.state.remote = { mode: "using", use: { state: "connected", n_ctx: 65536 } };
assert.equal(env.editorCtx(), 65536);
env.state.remote = null;

// local re-patch offer
const saved = { targets: ["kilo"], ctx: 32768 };
assert.equal(env.editorLocalRepatchCtx(true, { ctx: 40960 }, null, saved), 40960);
assert.equal(env.editorLocalRepatchCtx(true, { ctx: 32768 }, null, saved), null, "same context: nothing to do");
assert.equal(env.editorLocalRepatchCtx(false, { ctx: 40960 }, null, saved), null, "not running: no offer");
assert.equal(env.editorLocalRepatchCtx(true, { ctx: 40960 }, null, null), null, "never patched: no offer");
assert.equal(env.editorLocalRepatchCtx(true, { ctx: 40960 }, null, { targets: [], ctx: 1 }), null);
assert.equal(env.editorLocalRepatchCtx(true, { ctx: 40960 }, { mode: "using" }, saved), null, "another Mac: its own offer");

// button in the Connect panel, hidden by default, wired, strings EN+DE with {ctx}
const panel = html.slice(html.indexOf('data-panel="connect"'), html.indexOf("</section>", html.indexOf('data-panel="connect"')));
assert.match(panel, /<button type="button" id="agentRepatch" class="btn btn-primary" hidden><\/button>/);
assert.match(js, /\$\("agentRepatch"\)\.onclick = agentRepatchLocal/);
assert.match(js, /renderAgentRepatch\(\);/);
for (const k of ["agent.repatchLocal", "agent.repatchedLocal"]) {
  const hits = [...js.matchAll(new RegExp(`"${k.replace(".", "\\.")}": "([^"]+)"`, "g"))].map((m) => m[1]);
  assert.equal(hits.length, 2, `${k}: one EN + one DE string`);
  for (const h of hits) assert.match(h, /\{ctx\}/, `${k} needs {ctx}`);
  assert.notEqual(hits[0], hits[1], `${k}: DE is translated`);
}

// ---- review D5: modes per call site ----
const modeOf = (fn) => [...grab(fn).matchAll(/invoke\("patch_kilo_config", \{ cfg: editorPatchCfg\([^)]*?"(\w+)"\) \}\)/g)].map((m) => m[1]);
assert.deepEqual(modeOf("doAgent"), ["full"], "Patch in = full setup");
for (const fn of ["agentRepatchLocal", "macsRepatch", "setupIndexing"]) {
  assert.deepEqual(modeOf(fn), ["limits_only"], `${fn} must not touch model/small_model`);
}
// ---- review D1/D2/D4/D10: refused files, backups, symlinks, skipped key updates ----
for (const fn of ["doAgent", "agentRepatchLocal", "macsRepatch", "setupIndexing"]) {
  assert.match(grab(fn), /editorPatchFailed\(e, /, `${fn}: refused patch shows the copy snippet`);
}
for (const fn of ["doAgent", "agentRepatchLocal", "macsRepatch"]) assert.match(grab(fn), /editorPatchExtras\(/, `${fn}: backup in the toast`);
assert.match(js, /config_not_json: "be\.cfgNotJson", config_unreadable: "be\.cfgUnreadable", write_error: "be\.writeError"/);
assert.match(grab("editorPatchFailed"), /invoke\("editor_config_snippet", \{ cfg: editorPatchCfg\(target, ctx, "full"\) \}\)/);
assert.match(rust, /patch_kilo_config, editor_config_snippet,/, "snippet command registered");
const strings = (k) => [...js.matchAll(new RegExp(`"${k.replace(".", "\\.")}": "([^"]+)"`, "g"))].map((m) => m[1]);
for (const [k, v] of [["be.cfgNotJson", "{file}"], ["be.cfgUnreadable", "{file}"], ["agent.backup", "{bak}"], ["agent.symlinkKey", "API"],
  ["macs.regenSkipped", "{files}"], ["agent.copySnippet", ""]]) {
  const hits = strings(k);
  assert.equal(hits.length, 2, `${k}: one EN + one DE string`);
  assert.notEqual(hits[0], hits[1], `${k}: DE is translated`);
  for (const h of hits) assert.ok(h.includes(v), `${k} needs ${v}`);
}
assert.equal(strings("be.cfgNotJson")[0], "{file} has comments or isn't plain JSON — Slipstream didn't change it. Copy these settings instead:");
assert.match(rust, /has comments or isn't plain JSON — Slipstream didn't change it\. Copy these settings instead:/, "Rust English text = EN string");
const env2 = new Function(`${grab("editorPatchExtras")}
  const t = (k) => ({ "agent.backup": "bak {bak}.", "agent.symlinkKey": "KEY" })[k];
  const fillVars = (s, v) => Object.keys(v).reduce((a, k) => a.split("{" + k + "}").join(v[k]), s);
  return editorPatchExtras;`)();
assert.equal(env2({ path: "/p", backup: "/p.slipstream-bak", symlink: true }), " bak /p.slipstream-bak. KEY");
assert.equal(env2({ path: "/p", backup: null, symlink: false }), "");
assert.match(js, /fillVars\(t\("macs\.regenSkipped"\), \{ files: skipped\.join\(", "\) \}\)/);
// D11: the intro advertises the 600 s timeout in both languages
const intro = strings("agent.intro");
for (const h of intro) assert.ok(!/300 ?s/.test(h), `stale 300 s timeout: ${h}`);
assert.ok(intro.filter((h) => /600 s/.test(h)).length >= 2, "JOURNEY agent.intro EN+DE say 600 s");
// D3: key order kept
assert.match(fs.readFileSync(new URL("../src-tauri/Cargo.toml", import.meta.url), "utf8"), /serde_json = \{ version = "1", features = \["preserve_order"\] \}/);

// ---- main.rs: merge, timeouts, limits ----
const tm = rust.match(/const EDITOR_TIMEOUTS_MS: \[\(&str, u64\); 3\] = \[([^\]]+)\]/);
assert.ok(tm, "EDITOR_TIMEOUTS_MS missing");
const tos = Object.fromEntries([...tm[1].matchAll(/\("(\w+)", ([\d_]+)\)/g)].map((m) => [m[1], Number(m[2].replace(/_/g, ""))]));
assert.deepEqual(Object.keys(tos).sort(), ["chunkTimeout", "headerTimeout", "timeout"]);
for (const [k, v] of Object.entries(tos)) assert.ok(v >= 600000, `${k} ${v} < 600 s`);
assert.match(rust, /opts\.entry\(k\)\.or_insert_with/, "timeouts only where the user has none");
assert.match(rust, /fn merge_editor_config\(/);
assert.match(rust, /limit\.insert\("context"\.into\(\), json!\(cfg\.ctx\)\)/);
assert.match(rust, /e\.shift_remove\("codebase_search"\)/, "removal keeps the key order (preserve_order)");
assert.ok(!/insert\("codebase_search"/.test(rust), "no invalid experimental key is written");
assert.ok(!/"bash":\s*"allow"/.test(rust.replace(/\/\/.*$/gm, "")), "no shell auto-approval");
assert.match(rust, /let providers = obj_entry\(obj, map_key\)/, "provider map is merged, not replaced");
assert.match(rust, /ProviderShape::Providers => \("providers", "package", "settings"\)/, "D7: new providers shape");

// ---- prompt cache holds the agent context + a side request (E7): Rust and the RAM reco agree ----
assert.match(rust, /Some\(g\) if g >= 32\.0 => 2048,\s*Some\(g\) if g >= 20\.0 => 1536,\s*_ => 1024,/);
assert.match(rust, /let cache_ram = prompt_cache_mib\(sysctl_total_gib\(\)\)/);
assert.match(js, /const promptCacheGb = s\.total_gib >= 32 \? 2 : s\.total_gib >= 20 \? 1\.5 : 1;/);

// ---- copy snippets ----
assert.match(grab("agentTimeoutNote"), /600s/);
assert.match(js, /timeoutMs: 600000/);
assert.ok(!/timeoutMs: 300000/.test(js));

console.log("editor profile contract: ok");
