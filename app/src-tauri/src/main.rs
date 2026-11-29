#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use serde::{Deserialize, Serialize};
use serde_json::{json, Map, Value};
use std::fs::OpenOptions;
use std::process::{Child, Command, Stdio};
use std::sync::Mutex;

mod mlx;
mod p2p;
mod remote;
mod runtime;
mod servestats;
mod slotactivity;
mod slotstate;
mod storage;
mod sysstats;
mod teardown;
mod tray;

use tauri::{Manager, State};

/// Engine log (security review L1): `~/Library/Logs/Slipstream/engine.log`, the folder 0700,
/// the file opened 0600 with `O_NOFOLLOW` (it can contain parts of prompts in error
/// messages). Was `/tmp/peregrine-control-server.log` (world-readable, symlink-plantable).
pub fn log_path() -> std::path::PathBuf {
    let home = std::env::var_os("HOME").unwrap_or_else(|| "/var/empty".into());
    std::path::PathBuf::from(home).join("Library/Logs/Slipstream/engine.log")
}

/// Open (truncate) the engine log for a new engine run: 0700 folder, 0600 file, never
/// through a symlink; an existing file is tightened to 0600.
fn open_engine_log() -> std::io::Result<std::fs::File> {
    open_private_log(&log_path())
}

fn open_private_log(path: &std::path::Path) -> std::io::Result<std::fs::File> {
    use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt, PermissionsExt};
    if let Some(dir) = path.parent() {
        if !dir.exists() {
            std::fs::DirBuilder::new().recursive(true).mode(0o700).create(dir)?;
        }
    }
    let f = OpenOptions::new()
        .create(true)
        .write(true)
        .truncate(true)
        .mode(0o600)
        .custom_flags(libc::O_NOFOLLOW)
        .open(path)?;
    if !f.metadata()?.is_file() {
        return Err(std::io::Error::new(std::io::ErrorKind::InvalidInput, "engine log is not a regular file"));
    }
    f.set_permissions(std::fs::Permissions::from_mode(0o600))?;
    Ok(f)
}

#[cfg(test)]
mod engine_log_tests {
    use super::*;
    use std::os::unix::fs::PermissionsExt;

    /// L1: private folder + file, an existing loose file is tightened, symlinks are refused.
    #[test]
    fn engine_log_is_private_and_never_follows_a_symlink() {
        assert!(log_path().ends_with("Library/Logs/Slipstream/engine.log"));
        assert!(!log_path().starts_with("/tmp"));
        let tmp = tempfile::tempdir().unwrap();
        let p = tmp.path().join("Logs/Slipstream/engine.log");
        drop(open_private_log(&p).unwrap());
        assert_eq!(std::fs::metadata(&p).unwrap().permissions().mode() & 0o777, 0o600);
        assert_eq!(std::fs::metadata(p.parent().unwrap()).unwrap().permissions().mode() & 0o777, 0o700);
        std::fs::set_permissions(&p, std::fs::Permissions::from_mode(0o644)).unwrap();
        drop(open_private_log(&p).unwrap());
        assert_eq!(std::fs::metadata(&p).unwrap().permissions().mode() & 0o777, 0o600);
        // a planted symlink is not followed (the target stays untouched)
        let target = tmp.path().join("victim");
        std::fs::write(&target, "keep").unwrap();
        let link = tmp.path().join("Logs/Slipstream/link.log");
        std::os::unix::fs::symlink(&target, &link).unwrap();
        assert!(open_private_log(&link).is_err());
        assert_eq!(std::fs::read_to_string(&target).unwrap(), "keep");
    }
}
const DL_LOG: &str = "/tmp/peregrine-download.log";
const CONV_LOG: &str = "/tmp/peregrine-convert.log";
const EMB_LOG: &str = "/tmp/peregrine-embedder.log";
const QDRANT_LOG: &str = "/tmp/peregrine-qdrant.log";
const QSETUP_LOG: &str = "/tmp/peregrine-qdrant-setup.log";

const EMBED_URL: &str = "https://huggingface.co/nomic-ai/nomic-embed-text-v1.5-GGUF/resolve/main/nomic-embed-text-v1.5.Q5_K_M.gguf";
const QDRANT_URL: &str = "https://github.com/qdrant/qdrant/releases/download/v1.18.3/qdrant-aarch64-apple-darwin.tar.gz";

const SERVER_PORT: u16 = 8080;
const EMB_PORT: u16 = 8090;

#[derive(Default)]
struct AppState {
    server: Mutex<Option<Child>>,
    dl: Mutex<Option<Child>>,
    conv: Mutex<Option<Child>>,
    emb: Mutex<Option<Child>>,
    qdrant: Mutex<Option<Child>>,
    setup: Mutex<Option<Child>>,
    /// Prompt-state file key of the running llama-server (restart persistence, slotstate.rs).
    slot_key: Mutex<Option<(u16, String)>>,
    /// Last configuration a start used (a paired Mac's StartModel reuses it, remote.rs).
    last_cfg: Mutex<Option<ServerConfig>>,
}

/// The readings the menubar poller takes, held where the window can read them
/// too. One sampler for both means the menu and the Status panel cannot disagree,
/// and that opening a panel costs no extra `/metrics` request.
struct Live {
    serving: Mutex<servestats::Store>,
    system: Mutex<sysstats::SysSnapshot>,
    /// oMLX `/api/status` extras (PGRN hit-rate, RSS) — filled by the tray poller.
    api_extras: Mutex<servestats::ApiExtras>,
    /// Last `/slots` reading (phase + prompt progress) and when it was taken — tray poller.
    slots: Mutex<Option<(std::time::Instant, slotactivity::SlotActivity)>>,
}

/// A `/slots` reading older than this is not shown: the server did not answer (it does not
/// while a normal prompt batch runs), so the window falls back to the log lines.
const SLOTS_FRESH_MS: u128 = 7000;

/// Everything the Status panel draws, in one call.
#[tauri::command]
fn live_stats(live: State<Live>, state: State<AppState>) -> Value {
    // Hold Live mutexes only long enough to copy. Expert-cache parsing and any
    // other I/O stays outside — the tray poller used to nest HTTP under these
    // same locks and hang the window (main thread waiting on live_stats).
    let (system, session, alltime, serving_available, extras) = {
        let serving = live
            .serving
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        let system = live
            .system
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .clone();
        let extras = live
            .api_extras
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .clone();
        (
            system,
            serving.session(),
            serving.alltime(),
            serving.has_reading(),
            extras,
        )
    };
    let slot_activity = live
        .slots
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
        .as_ref()
        .filter(|(at, _)| at.elapsed().as_millis() < SLOTS_FRESH_MS)
        .map(|(at, a)| {
            let mut v = json!(a);
            v["age_ms"] = json!(at.elapsed().as_millis() as u64);
            v
        });
    // Metal: last decode line from the engine log. MLX: lifetime avg from /api/status
    // when the log has no eval-time / output= line.
    let last_tps = last_tps().or(extras.avg_generation_tps);
    let experts = tray::expert_cache(&state).or_else(|| {
        extras.has_pgrn().then(|| tray::ExpertCache {
            hits: extras.pgrn_hits.unwrap_or(0),
            misses: extras.pgrn_misses.unwrap_or(0),
            hit_rate: extras.pgrn_hit_rate.unwrap_or(0.0),
        })
    });
    // Prefer oMLX-reported RSS; else `ps` on the child we own (Metal path has no
    // /api/status). Never invent a number — UI shows "–" when both are absent.
    let process_rss = extras
        .process_rss_bytes
        .or_else(|| server_child_rss_bytes(&state));
    let (rss_bytes, rss_source) = match (process_rss, extras.model_memory_bytes) {
        (Some(b), _) => (Some(b), Some("process")),
        (None, Some(b)) => (Some(b), Some("model_memory")),
        _ => (None, None),
    };
    json!({
        "system": system,
        "session": session,
        "alltime": alltime,
        // False until a server answered /metrics: the panel then says so instead
        // of drawing a row of zeroes that look like a measurement.
        "serving_available": serving_available,
        // Hit rate and misses in one object: the window draws the rate and derives
        // SSD throughput from the miss delta, both off this single parse.
        "experts": experts,
        // Last completed decode (Metal/oMLX log) or oMLX avg_generation_tps fallback.
        "last_tps": last_tps,
        "model_memory_bytes": extras.model_memory_bytes,
        "process_rss_bytes": process_rss,
        // Unified RSS for the status strip: process preferred, model_memory fallback.
        "rss_bytes": rss_bytes,
        "rss_source": rss_source,
        "pgrn_high_water_bytes": extras.pgrn_high_water_bytes,
        "pgrn_mx_size": extras.pgrn_mx_size,
        // Engine phase + live prompt progress from /slots (None when stale or a stock server).
        "slot_activity": slot_activity,
    })
}

/// Current RSS of the server child this app spawned (`ps` KiB → bytes).
/// None when we do not own the process or `ps` fails — honest empty for UI.
fn server_child_rss_bytes(state: &AppState) -> Option<u64> {
    let pid = {
        let guard = state.server.lock().ok()?;
        guard.as_ref().map(|c| c.id())?
    };
    let out = Command::new("ps")
        .args(["-o", "rss=", "-p", &pid.to_string()])
        .output()
        .ok()?;
    if !out.status.success() {
        return None;
    }
    let kib: u64 = String::from_utf8_lossy(&out.stdout).trim().parse().ok()?;
    (kib > 0).then_some(kib.saturating_mul(1024))
}

/// Resets one scope. The session is ours to offset; the all-time total is ours to
/// delete. Neither touches the running server.
#[tauri::command]
fn clear_stats(scope: String, live: State<Live>) -> Result<(), String> {
    let mut serving = live
        .serving
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner());
    match scope.as_str() {
        "session" => serving.clear_session(),
        "alltime" => {
            serving.clear_alltime();
            serving.persist();
        }
        other => return Err(format!("unknown scope: {other}")),
    }
    Ok(())
}

#[tauri::command]
fn runtime_preflight(app: tauri::AppHandle) -> Result<runtime::RuntimeReport, String> {
    let root = app
        .path()
        .resource_dir()
        .map_err(|e| e.to_string())?
        .join("resources");
    runtime::preflight(&root)
}

#[tauri::command]
fn inspect_storage(
    path: String,
    role: String,
    planned_bytes: u64,
    reserve_bytes: u64,
) -> Result<storage::StorageReport, String> {
    storage::inspect_storage(
        std::path::Path::new(path.trim()),
        role.trim(),
        planned_bytes,
        reserve_bytes,
    )
}

/// HTTP status code of a GET (via curl), or 0 if the connection was refused.
/// Used to detect a live/ready server we may not own the child handle for.
fn http_status(url: &str) -> u16 {
    Command::new("curl")
        .args(["-s", "-m", "2", "-o", "/dev/null", "-w", "%{http_code}", url])
        .output()
        .ok()
        .and_then(|o| String::from_utf8_lossy(&o.stdout).trim().parse::<u16>().ok())
        .unwrap_or(0)
}

/// Body of a GET, or None if the request failed. Same curl route as
/// `http_status` so there is one HTTP mechanism in this app, not two.
fn http_body(url: &str) -> Option<String> {
    http_body_timeout(url, 2)
}

/// `http_body` with its own timeout in seconds (the /slots probe uses 1 s so a server busy
/// with a normal prompt batch does not hold up the menubar tick).
fn http_body_timeout(url: &str, secs: u32) -> Option<String> {
    let out = Command::new("curl")
        .args(["-s", "-m", &secs.to_string(), "--fail", url])
        .output()
        .ok()?;
    out.status
        .success()
        .then(|| String::from_utf8_lossy(&out.stdout).into_owned())
}

/// True if anything is listening on 127.0.0.1:port (llama.cpp answers /health
/// with 503 while loading, 200 when ready - both mean the port is taken).
fn port_alive(port: u16) -> bool {
    http_status(&format!("http://127.0.0.1:{port}/health")) != 0
}

fn num(v: f64) -> String {
    if v.fract() == 0.0 {
        format!("{}", v as i64)
    } else {
        format!("{v}")
    }
}

fn file_size(path: &str) -> u64 {
    std::fs::metadata(path).map(|m| m.len()).unwrap_or(0)
}

/// True while the child in `slot` is alive; reaps it and returns false if it exited.
fn alive(slot: &Mutex<Option<Child>>) -> bool {
    let mut g = match slot.lock() {
        Ok(g) => g,
        Err(_) => return false,
    };
    if let Some(c) = g.as_mut() {
        match c.try_wait() {
            Ok(Some(_)) => {
                *g = None;
                false
            }
            Ok(None) => true,
            Err(_) => true,
        }
    } else {
        false
    }
}

fn kill(slot: &Mutex<Option<Child>>) {
    // SIGTERM first so launcher EXIT traps (oMLX lock release) can run.
    let _ = teardown::kill_child_graceful(slot, 2000);
}

// ---------------------------------------------------------------- server ----

#[derive(Deserialize, Serialize, Clone)]
struct ServerConfig {
    server: String,
    model: String,
    pgrn: String,
    cache_gb: f64,
    headroom_gb: f64,
    ctx: u32,
    io_threads: u32,
    port: u16,
    thinking: bool,
    spec_type: String,   // "draft-mtp" (Qwen), "draft-dflash" (Laguna), or "none"
    draft_model: String, // draft gguf path (DFlash); empty for MTP/none
    #[serde(default)]
    pgrn_mirror: String, // advanced: byte-identical PGRN copy on a 2nd SSD -> dual-SSD striping
    /// Legacy (<= 0.6.0): the Advanced "buffered reads" checkbox. No longer acted on: an old
    /// start config without `pgrn_page_cache` gets Auto (see page_cache_mode).
    #[serde(default)]
    pgrn_buffered: bool,
    /// "Use free memory to speed up the model": "auto" (default) | "on" | "off".
    /// -> PGRN_BUFFERED=auto|1 via page_cache_env. Empty = not sent (old UI / old config).
    #[serde(default)]
    pgrn_page_cache: String,
    #[serde(default)]
    pgrn_online: bool,   // advanced: online co-activation predictor -> speculative prefetch
    /// Lookahead gating (lossless, measured +29-33% decode at 4-8 GiB cache): the next
    /// layer's experts are predicted from this layer's hidden state and warmed during compute.
    /// 0 = off, n >= 1 = on with n-1 extra experts beyond top-k (1 = recommended).
    /// -> PGRN_LOOKAHEAD=<n-1>
    #[serde(default)]
    pgrn_lookahead: u32,
    /// Cache-steered routing / Turbo (lossy, opt-in): selection bonus for resident experts.
    /// 0 = off (exact routing). -> PGRN_STEER
    #[serde(default)]
    pgrn_steer: f64,
    /// Layer-major prefill ("Fast prompt reading", default on, lossless): each expert is read
    /// once per long prompt. Bit-identical output, cancellable, live progress; first agent turn
    /// 190 -> 137 s (RESULTS E4). Streamed runs only: --batch-size = ctx (<= 40960) +
    /// PGRN_LAYER_MAJOR=1, ubatch 2048.
    #[serde(default = "default_true")]
    pgrn_layer_major: bool,
    #[serde(default = "default_true")]
    pgrn_compact: bool,  // default-on: zero-copy compact slots -> +13-24% decode at moderate cache, swap-safe (measured)
    #[serde(default = "default_true")]
    grammar_draft: bool, // default-on: grammar-forced drafts for structured output (JSON/tool-calls); adaptive-guarded + lossless. Measured +45% tok/s fetch-bound on rigid schemas, neutral on easy JSON (guard stands down)
    #[serde(default = "default_kv_quant")]
    kv_quant: String, // per-model KV type: "q8_0" for full-attention models (KV-RAM becomes cache headroom), "f16" for hybrids (S1 measured q8-KV at -12..-28% decode on the resident hybrid 35B; its linear-attention KV is tiny, so q8 buys nothing there)
    /// Dense GGUF (no MoE experts): allow Metal start without a PGRN sidecar.
    #[serde(default)]
    dense: bool,
    /// "metal" | "mlx" | "auto" | "heuristic". Auto/heuristic resolved at start (see mlx::resolve_backend).
    #[serde(default = "default_backend")]
    backend: String,
    /// Parent directory of MLX model subdirs (`--model-dir`). Empty → default SSD path.
    #[serde(default)]
    mlx_dir: String,
    /// Optional absolute path to the `omlx` binary.
    #[serde(default)]
    omlx_bin: String,
    /// Estimated prompt size (chars) for Auto hybrid: long → Metal, short/warm → MLX.
    #[serde(default)]
    prompt_chars: usize,
    /// MLX-only: `SLIPSTREAM_PGRN_PROFILE` (`balanced` | `quality` | `fast`).
    #[serde(default = "default_pgrn_profile")]
    pgrn_profile: String,
    /// MLX-only: `SLIPSTREAM_PGRN_RESIDENCY` (`mlock` | `touch` | `off`).
    #[serde(default = "default_pgrn_residency")]
    pgrn_residency: String,
    /// MLX-only: `SLIPSTREAM_PGRN_KEEP_HOT` (default on).
    #[serde(default = "default_true")]
    pgrn_keep_hot: bool,
    /// MLX-only: `SLIPSTREAM_PGRN_WARMUP` (default on).
    #[serde(default = "default_true")]
    pgrn_warmup: bool,
    /// MLX-only: when set → `SLIPSTREAM_PGRN_L3=peer` + `PEER_BASE`. Metal ignores.
    #[serde(default)]
    pgrn_l3_peer_base: String,
    /// MLX-only: path to MCP JSON/YAML → `OMLX_MCP_CONFIG` + `--mcp-config`.
    /// Empty (default) → MCP OFF (no server-side tool merge).
    #[serde(default)]
    mcp_config: String,
    /// MLX-only: Settings opt-in → `--memory-guard off` (Metal wired ~28 GiB escape).
    /// Default false → `--memory-guard-gb` = total − headroom.
    #[serde(default)]
    memory_guard_off: bool,
}

fn annotate_auto_backend(preference: &str, effective: &str, msg: String) -> String {
    if matches!(preference, "auto" | "heuristic") {
        format!("Auto → {effective}: {msg}")
    } else {
        msg
    }
}

fn default_true() -> bool { true }
fn default_kv_quant() -> String { "q8_0".into() }
fn default_backend() -> String { "auto".into() }
fn default_pgrn_profile() -> String { "balanced".into() }
fn default_pgrn_residency() -> String { "touch".into() }

/// Error text for the window: `[code k=v ...] English message`. The code is stable and the
/// frontend maps it to EN/DE (`backendMsg` in app.js); the English text is what anything
/// that does not know the code (logs, older windows) shows.
fn ui_err(code: &str, vars: &[(&str, String)], msg: impl Into<String>) -> String {
    let mut head = code.to_string();
    for (k, v) in vars {
        head.push(' ');
        head.push_str(k);
        head.push('=');
        head.push_str(&v.replace([' ', ']'], "_"));
    }
    format!("[{head}] {}", msg.into())
}

const GIB_F: f64 = 1073741824.0;
/// Measurement noise allowed before refusing (free memory moves while the engine loads).
const ADMIT_TOLERANCE_GIB: f64 = 0.5;

/// Metal start pre-check against free + inactive memory (the engine's own admission basis,
/// peregrine_admission.c RESERVE_AT_RISK). `need` is a lower bound of what the engine plans:
/// non-expert weights (GGUF - PGRN) + the expert cache (capped at the PGRN size, like the
/// engine) + the reserve. It leaves out KV, compute buffers and staging, so it only refuses
/// starts the engine would refuse too.
fn metal_memory_check(free_gib: f64, gguf_bytes: u64, pgrn_bytes: u64, cache_gb: f64, headroom_gb: f64) -> Result<(), String> {
    if !(free_gib > 0.0) || pgrn_bytes == 0 {
        return Ok(()); // unknown reading: let the engine decide
    }
    let resident = gguf_bytes.saturating_sub(pgrn_bytes) as f64 / GIB_F;
    let cache = cache_gb.max(0.0).min(pgrn_bytes as f64 / GIB_F);
    let reserve = headroom_gb.max(0.0);
    let need = resident + cache + reserve;
    if free_gib + ADMIT_TOLERANCE_GIB >= need {
        return Ok(());
    }
    let fit = (free_gib - resident - reserve).floor();
    let mut vars = vec![("free", format!("{free_gib:.1}")), ("need", format!("{need:.1}"))];
    let hint = if fit >= 2.0 {
        vars.push(("fit", format!("{fit:.0}")));
        format!(" Close other apps, or lower the expert cache to {fit:.0} GiB or less.")
    } else {
        " Close other apps and try again.".to_string()
    };
    Err(ui_err("low_memory", &vars, format!(
        "Not enough free memory: {free_gib:.1} GiB free, {need:.1} GiB needed \
         (model {resident:.1} + expert cache {cache:.1} + reserve {reserve:.1} GiB).{hint}")))
}

/// Dense (fully resident) start pre-check (security review L3: a paired Mac's StartModel
/// goes through the same path, so a dense model must not push the big Mac into swap
/// either): the whole GGUF + the reserve must fit in free + inactive memory.
fn dense_memory_check(free_gib: f64, gguf_bytes: u64, headroom_gb: f64) -> Result<(), String> {
    if !(free_gib > 0.0) || gguf_bytes == 0 {
        return Ok(());
    }
    let model = gguf_bytes as f64 / GIB_F;
    let reserve = headroom_gb.max(0.0);
    let need = model + reserve;
    if free_gib + ADMIT_TOLERANCE_GIB >= need {
        return Ok(());
    }
    Err(ui_err(
        "low_memory",
        &[("free", format!("{free_gib:.1}")), ("need", format!("{need:.1}"))],
        format!(
            "Not enough free memory: {free_gib:.1} GiB free, {need:.1} GiB needed \
             (model {model:.1} + reserve {reserve:.1} GiB). Close other apps and try again."
        ),
    ))
}

/// Page-cache setting. Migration: no saved value (old UI, old `last_server.json`) -> Auto,
/// whatever the legacy `pgrn_buffered` boolean says. That checkbox was never persisted by the
/// window (it started unchecked every launch), so the only place a `true` survived is an old
/// start config a paired Mac's StartModel would reuse; mapping it to "on" would let a stale
/// file force the page cache on with the new semantics (fallback included). Auto is the
/// conservative default and only turns on when the whole expert file fits in free memory.
fn page_cache_mode(page_cache: &str, _legacy_buffered: bool) -> &'static str {
    match page_cache.trim().to_ascii_lowercase().as_str() {
        "on" => "on",
        "off" => "off",
        _ => "auto",
    }
}

/// How aggressive an engine `PGRN_BUFFERED` value is, as the engine parses it
/// (peregrine_pagecache.c): 0 = off (unset, "", 0, off, false, no), 1 = auto, 2 = on (anything else).
fn page_cache_rank(v: Option<&str>) -> u8 {
    match v.map(|s| s.trim().to_ascii_lowercase()) {
        None => 0,
        Some(s) if s.is_empty() || s == "0" || s == "off" || s == "false" || s == "no" => 0,
        Some(s) if s == "auto" => 1,
        Some(_) => 2,
    }
}

/// The `PGRN_BUFFERED` the engine gets, given an exported value in the app's environment
/// (`env`) and the setting's value (`ui`). Returns (value to set, None = leave unset; whether
/// the exported value overrides the setting).
/// - Window start: an exported value wins (developer override), and is logged + shown.
/// - A paired Mac's StartModel (`remote`): never more aggressive than the host's own setting —
///   the exported value only applies when it is the more conservative of the two.
fn page_cache_effective(env: Option<&str>, ui: Option<&'static str>, remote: bool) -> (Option<String>, bool) {
    let Some(env) = env else {
        return (ui.map(str::to_string), false);
    };
    if remote && page_cache_rank(Some(env)) > page_cache_rank(ui) {
        return (ui.map(str::to_string), false);
    }
    let differs = page_cache_rank(Some(env)) != page_cache_rank(ui);
    (Some(env.to_string()), differs)
}

/// Auto may enable the page cache for every streamed run (the engine's pressure fallback
/// hands the memory back). false: the gate (bench/RESULTS.md 2026-11-28 "Page cache auto
/// mode + pressure fallback") did not pass cleanly — with the fallback, "warn" came 2 GiB
/// later in 2 of 3 pressure runs but 2 GiB earlier in the one where the buffered arm ran
/// first, and swap at warn was larger in all 3 fallback arms (+120/+393/+225 MB vs
/// 0/+315/0 MB; the freed cache let the squeeze grow 2 GiB further before warn). So Auto
/// keeps the conservative full-fit rule below until a fixed-size squeeze test settles it.
const PAGE_CACHE_AUTO_BROAD: bool = false;
/// Conservative Auto rule (used when PAGE_CACHE_AUTO_BROAD is false): the free memory must
/// hold the engine's own need + this share of the expert file + PAGE_CACHE_MARGIN_GIB.
const PAGE_CACHE_FIT_SHARE: f64 = 1.0;
const PAGE_CACHE_MARGIN_GIB: f64 = 4.0;

/// "Use free memory to speed up the model" -> engine `PGRN_BUFFERED` value (None = unset,
/// F_NOCACHE as before). Lossless: only where expert bytes come from changes. Measured
/// (bench/RESULTS.md 2026-11-28, M3 Pro 36 GB, 4 GiB cache, cold sessions): Groot 13.2 ->
/// 23.2 tok/s (+75 %, ~80 % of its 10 GB sidecar cached), Qwen3.6 10.3 -> 15.3 (+48 % with
/// only ~37 % of its 19 GB sidecar cached), 0 MB swap. On -> "1" always. Auto -> "auto"
/// (engine starts buffered only if pressure is normal; it falls back to F_NOCACHE and drops
/// the cached pages on warn / swap-out / fast compressor growth) when:
/// - the run streams (PGRN present, not dense, cache smaller than the expert file), and
/// - broad: always; otherwise free + inactive >= the metal_memory_check need
///   (resident + cache + reserve) + PAGE_CACHE_FIT_SHARE x PGRN + PAGE_CACHE_MARGIN_GIB.
///   An unknown free reading is "no".
fn page_cache_env(mode: &str, broad: bool, free_gib: Option<f64>, gguf_bytes: u64, pgrn_bytes: u64,
                  cache_gb: f64, headroom_gb: f64, dense: bool) -> Option<&'static str> {
    if dense || pgrn_bytes == 0 {
        return None;
    }
    if mode != "on" && mode != "auto" {
        return None;
    }
    let pgrn = pgrn_bytes as f64 / GIB_F;
    let cache = cache_gb.max(0.0);
    if cache >= pgrn {
        return None; // every expert already lives in the engine's own cache: pointless, also for On
    }
    if mode == "on" {
        return Some("1");
    }
    if broad {
        return Some("auto");
    }
    let free = free_gib.filter(|f| f.is_finite() && *f > 0.0)?;
    let resident = gguf_bytes.saturating_sub(pgrn_bytes) as f64 / GIB_F;
    let need = resident + cache.min(pgrn) + headroom_gb.max(0.0)
        + PAGE_CACHE_FIT_SHARE * pgrn + PAGE_CACHE_MARGIN_GIB;
    if free >= need { Some("auto") } else { None }
}

/// "On" with the PGRN on an external disk (diskutil Internal = false): no pressure fallback
/// (`PGRN_BUFFERED_FALLBACK=0`), i.e. the pre-2026-11-28 meaning of PGRN_BUFFERED=1. Those
/// drives (often DRAM-less USB SSDs) were the reason the old switch existed, and falling back
/// to F_NOCACHE under pressure would make them crawl. Auto and unknown devices keep the fallback.
fn page_cache_fallback_off(value: &str, pgrn_internal: Option<bool>) -> bool {
    page_cache_rank(Some(value)) == 2 && pgrn_internal == Some(false)
}

/// Expert-cache eviction policy for streamed runs (engine `PGRN_EVICT`, lossless: only which
/// resident expert is dropped changes, output byte-identical). Decayed-count eviction +
/// lookahead-protect wins where the cache is small next to the expert file and is neutral
/// above. Measured on Qwen3.6-35B Q4 (PGRN 20.1 GB = 18.7 GiB), llama-server, lookahead on,
/// no MTP, identical output hashes, 0 MB swap (bench/RESULTS.md 2026-11-28, all reps pooled):
///   decode tok/s base -> decay: 4 GiB 9.72 -> 9.90 (+1.9 %, 6 of 6 pairs) · 6 GiB 12.14 ->
///   12.57 (+3.5 %) · 8 GiB 14.73 -> 14.88 (+1.0 %, 4 of 6 pairs) · 10 GiB 17.57 -> 17.40 (-1.0 %, mixed)
///   · 14 GiB neutral; SSD expert reads -4.7 % @4 GiB (engine trace).
/// So it is set only when cache < 0.45 x PGRN size (8 GiB of 18.7 GiB = 0.43 -> on,
/// 10 GiB = 0.53 -> off), only with lookahead (the protect half needs its kicks), and never
/// over a value the user already exported.
fn streamed_evict_policy(cache_gb: f64, pgrn_bytes: u64, lookahead: bool) -> Option<&'static str> {
    let pb = pgrn_bytes as f64;
    if !lookahead || pb <= 0.0 || !(cache_gb > 0.0) {
        return None;
    }
    if cache_gb * GIB_F < 0.45 * pb { Some("decay") } else { None }
}

#[cfg(test)]
mod ui_msg_tests {
    use super::*;
    const G: u64 = 1073741824;

    #[test]
    fn error_codes_have_a_stable_head_and_english_text() {
        assert_eq!(ui_err("server_running", &[], "Stop it first."), "[server_running] Stop it first.");
        assert_eq!(ui_err("low_memory", &[("free", "5.2".into()), ("need", "9.8".into())], "x"),
            "[low_memory free=5.2 need=9.8] x");
    }

    #[test]
    fn memory_check_refuses_only_clear_shortfalls() {
        // 35B Q4: GGUF ~21 GiB, PGRN ~19 GiB -> 2 GiB resident; 4 GiB cache + 3 reserve = 9.
        assert!(metal_memory_check(20.0, 21 * G, 19 * G, 4.0, 3.0).is_ok());
        assert!(metal_memory_check(8.6, 21 * G, 19 * G, 4.0, 3.0).is_ok(), "within tolerance");
        let e = metal_memory_check(5.0, 21 * G, 19 * G, 4.0, 3.0).unwrap_err();
        assert!(e.starts_with("[low_memory free=5.0 need=9.0]"), "{e}");
        assert!(e.contains("5.0 GiB free, 9.0 GiB needed"), "{e}");
        let e = metal_memory_check(10.0, 21 * G, 19 * G, 10.0, 3.0).unwrap_err();
        assert!(e.contains("fit=5") && e.contains("5 GiB or less"), "{e}");
    }

    /// L3: dense models get the RAM pre-check too (8B Q4 ≈ 5 GiB + 3 reserve).
    #[test]
    fn dense_memory_check_refuses_only_clear_shortfalls() {
        assert!(dense_memory_check(12.0, 5 * G, 3.0).is_ok());
        assert!(dense_memory_check(7.6, 5 * G, 3.0).is_ok(), "within tolerance");
        let e = dense_memory_check(4.0, 5 * G, 3.0).unwrap_err();
        assert!(e.starts_with("[low_memory free=4.0 need=8.0]"), "{e}");
        assert!(dense_memory_check(0.0, 5 * G, 3.0).is_ok(), "unknown reading");
    }

    #[test]
    fn evict_policy_only_for_small_streamed_caches() {
        // 35B Q4 PGRN: 20,128,754,176 bytes (18.75 GiB); 0.45 x = 8.44 GiB
        let pgrn: u64 = 20_128_754_176;
        for c in [2.0, 4.0, 6.0, 8.0, 8.4] {
            assert_eq!(streamed_evict_policy(c, pgrn, true), Some("decay"), "cache {c}");
        }
        for c in [8.5, 10.0, 14.0, 24.0] {
            assert_eq!(streamed_evict_policy(c, pgrn, true), None, "cache {c}");
        }
        assert_eq!(streamed_evict_policy(4.0, pgrn, false), None, "needs lookahead");
        assert_eq!(streamed_evict_policy(4.0, 0, true), None, "no PGRN");
        assert_eq!(streamed_evict_policy(0.0, pgrn, true), None);
        assert_eq!(streamed_evict_policy(f64::NAN, pgrn, true), None);
        // threshold scales with the expert file: 10 GiB cache on a 30 GiB sidecar is small
        assert_eq!(streamed_evict_policy(10.0, 30 * G, true), Some("decay"));
    }

    #[test]
    fn page_cache_mode_migrates_the_old_boolean() {
        assert_eq!(page_cache_mode("", false), "auto", "default");
        assert_eq!(page_cache_mode("", true), "auto", "no saved value keeps Auto, even with the old checkbox");
        assert_eq!(page_cache_mode("off", true), "off", "new setting wins");
        assert_eq!(page_cache_mode(" On ", false), "on");
        assert_eq!(page_cache_mode("AUTO", true), "auto");
        assert_eq!(page_cache_mode("bogus", false), "auto");
    }

    #[test]
    fn page_cache_env_override_and_remote_clamp() {
        // no export: the setting
        assert_eq!(page_cache_effective(None, Some("auto"), false), (Some("auto".into()), false));
        assert_eq!(page_cache_effective(None, None, true), (None, false));
        // window start: an export wins and is reported as an override when it changes the mode
        assert_eq!(page_cache_effective(Some("1"), None, false), (Some("1".into()), true));
        assert_eq!(page_cache_effective(Some("0"), Some("auto"), false), (Some("0".into()), true));
        assert_eq!(page_cache_effective(Some("on"), Some("1"), false), (Some("on".into()), false));
        // paired Mac: never beyond the host's own setting, a more conservative export applies
        assert_eq!(page_cache_effective(Some("1"), None, true), (None, false));
        assert_eq!(page_cache_effective(Some("1"), Some("auto"), true), (Some("auto".into()), false));
        assert_eq!(page_cache_effective(Some("auto"), Some("1"), true), (Some("auto".into()), true));
        assert_eq!(page_cache_effective(Some(""), Some("1"), true), (Some("".into()), true));
        assert_eq!(page_cache_rank(Some("yes")), 2);
        assert_eq!(page_cache_rank(Some("FALSE")), 0);
        assert_eq!(page_cache_fallback_off("1", Some(false)), true, "On + external disk: old PGRN_BUFFERED=1 semantics");
        assert_eq!(page_cache_fallback_off("1", Some(true)), false);
        assert_eq!(page_cache_fallback_off("1", None), false, "unknown device: keep the fallback");
        assert_eq!(page_cache_fallback_off("auto", Some(false)), false, "Auto keeps the fallback");
    }

    #[test]
    fn page_cache_env_policy() {
        // Groot: GGUF 11.66 GB, PGRN 10.04 GB (9.35 GiB); Qwen3.6: GGUF ~21 GiB, PGRN 20.13 GB (18.75 GiB)
        let (gg, gp) = (11_657_618_560u64, 10_035_025_152u64);
        let (qg, qp) = (21 * G + G / 2, 20_128_754_176u64);
        // off / dense / no PGRN / cache holds every expert -> unset
        assert_eq!(page_cache_env("off", true, Some(30.0), gg, gp, 4.0, 3.0, false), None);
        assert_eq!(page_cache_env("on", true, Some(30.0), gg, 0, 4.0, 3.0, false), None);
        assert_eq!(page_cache_env("on", true, Some(30.0), gg, gp, 4.0, 3.0, true), None);
        assert_eq!(page_cache_env("auto", true, Some(30.0), gg, gp, 10.0, 3.0, false), None);
        assert_eq!(page_cache_env("on", true, Some(30.0), gg, gp, 10.0, 3.0, false), None, "On: cache >= PGRN is pointless");
        assert_eq!(page_cache_env("on", false, Some(30.0), gg, gp, 9.3, 3.0, false), Some("1"), "just below the PGRN size (9.35 GiB)");
        // on -> always "1" (the engine still hands memory back), even with little free memory
        assert_eq!(page_cache_env("on", false, Some(2.0), gg, gp, 4.0, 3.0, false), Some("1"));
        assert_eq!(page_cache_env("on", false, None, qg, qp, 4.0, 3.0, false), Some("1"));
        // broad auto: every streamed run
        assert_eq!(page_cache_env("auto", true, None, qg, qp, 4.0, 3.0, false), Some("auto"));
        assert_eq!(page_cache_env("auto", true, Some(9.0), qg, qp, 4.0, 3.0, false), Some("auto"));
        // conservative auto: need + 1.0 x PGRN + 4 GiB must be free
        // Groot @4: resident 1.51 + 4 + 3 + 9.35 + 4 = 21.86 GiB
        assert_eq!(page_cache_env("auto", false, Some(22.0), gg, gp, 4.0, 3.0, false), Some("auto"));
        assert_eq!(page_cache_env("auto", false, Some(21.5), gg, gp, 4.0, 3.0, false), None);
        // Qwen @4: 2.75 + 4 + 3 + 18.75 + 4 = 32.5 GiB -> not on a busy 36 GB Mac
        assert_eq!(page_cache_env("auto", false, Some(20.0), qg, qp, 4.0, 3.0, false), None);
        assert_eq!(page_cache_env("auto", false, Some(33.0), qg, qp, 4.0, 3.0, false), Some("auto"));
        // unknown / nonsense free reading -> no
        assert_eq!(page_cache_env("auto", false, None, gg, gp, 4.0, 3.0, false), None);
        assert_eq!(page_cache_env("auto", false, Some(f64::NAN), gg, gp, 4.0, 3.0, false), None);
    }

    #[test]
    fn memory_check_skips_unknown_readings_and_caps_the_cache() {
        assert!(metal_memory_check(0.0, 21 * G, 19 * G, 4.0, 3.0).is_ok());
        assert!(metal_memory_check(5.0, 21 * G, 0, 4.0, 3.0).is_ok());
        // a cache request above the expert size counts only the experts (engine does the same)
        assert!(metal_memory_check(10.0, 6 * G, 5 * G, 24.0, 3.0).is_ok());
    }
}

/// Where the last start configuration is kept across app restarts (remote StartModel).
fn last_cfg_path() -> std::path::PathBuf {
    let home = std::env::var("HOME").unwrap_or_else(|_| "/tmp".into());
    std::path::PathBuf::from(home).join("Library/Application Support/Slipstream/last_server.json")
}

fn remember_cfg(state: &AppState, cfg: &ServerConfig) {
    if let Ok(mut g) = state.last_cfg.lock() {
        *g = Some(cfg.clone());
    }
    let path = last_cfg_path();
    if let Some(dir) = path.parent() {
        let _ = std::fs::create_dir_all(dir);
    }
    if let Ok(bytes) = serde_json::to_vec_pretty(cfg) {
        let _ = std::fs::write(&path, bytes);
    }
}

fn last_cfg(state: &AppState) -> Option<ServerConfig> {
    if let Some(c) = state.last_cfg.lock().ok().and_then(|g| g.clone()) {
        return Some(c);
    }
    serde_json::from_slice(&std::fs::read(last_cfg_path()).ok()?).ok()
}

#[tauri::command]
fn start_server(
    app: tauri::AppHandle,
    cfg: ServerConfig,
    state: State<AppState>,
    remote: State<remote::RemoteState>,
) -> Result<String, String> {
    // Port 8080 belongs to the forwarder while this Mac uses another Mac (plan §5).
    if remote::using() {
        return Err(ui_err(
            "remote_active",
            &[],
            "This Mac is using another Mac's model. Stop using it first (Your Macs).",
        ));
    }
    let out = start_server_impl(&app, cfg, &state, false)?;
    remote.local_lifecycle();
    Ok(out)
}

/// The one start path: the window's Start and a paired Mac's StartModel (remote.rs) both go
/// through it, so both get the same RAM admission and refusals.
/// `remote` = a paired Mac's StartModel: the host's own settings apply (page cache clamp).
fn start_server_impl(app: &tauri::AppHandle, cfg: ServerConfig, state: &AppState, remote: bool) -> Result<String, String> {
    if remote::using() {
        return Err(ui_err("remote_active", &[], "This Mac is using another Mac's model."));
    }
    remember_cfg(state, &cfg);
    let mut guard = state.server.lock().map_err(|e| e.to_string())?;
    if guard.is_some() {
        return Err(ui_err("server_running", &[], "The model server is already running. Stop it first."));
    }
    let mlx_model_dir = {
        let trimmed = cfg.mlx_dir.trim();
        if trimmed.is_empty() {
            mlx::default_model_dir()
        } else {
            std::path::PathBuf::from(trimmed)
        }
    };
    let has_experts = mlx::any_experts_sidecar(&mlx_model_dir);
    let effective = mlx::resolve_backend(&cfg.backend, cfg.prompt_chars, has_experts);
    if effective == "mlx" {
        let msg = start_mlx_server(app, &cfg, &mut *guard)?;
        return Ok(annotate_auto_backend(&cfg.backend, effective, msg));
    }
    if file_size(&cfg.model) == 0 {
        return Err(ui_err("model_missing", &[], "The model file (.gguf) is missing. Download it first."));
    }
    let has_pgrn = file_size(&cfg.pgrn) > 0;
    if !has_pgrn && !cfg.dense {
        return Err(ui_err("pgrn_missing", &[], "The model is not prepared for SSD streaming yet (.pgrn missing). Prepare it first."));
    }
    // Same free-memory check the engine runs at load (free + inactive pages), done before it
    // starts so a refusal is a clear message instead of an engine that exits after a minute.
    if has_pgrn && !cfg.dense {
        if let Some(free) = vm_stat_free_inactive_gib() {
            metal_memory_check(free, gguf_total_bytes(&cfg.model), file_size(&cfg.pgrn),
                cfg.cache_gb, cfg.headroom_gb)?;
        }
    } else if cfg.dense {
        if let Some(free) = vm_stat_free_inactive_gib() {
            dense_memory_check(free, gguf_total_bytes(&cfg.model), cfg.headroom_gb)?;
        }
    }
    let log = open_engine_log()
        .map_err(|e| ui_err("log_error", &[], format!("Could not open the engine log: {e}")))?;
    let log_err = log.try_clone().map_err(|e| e.to_string())?;

    let mut cmd = Command::new(&cfg.server);
    if has_pgrn {
        // Advanced I/O levers (opt-in): dual-SSD striping + buffered reads. The engine
        // reads these env vars; both default-off, parity-safe (mirror is CRC-checked).
        if !cfg.pgrn_mirror.trim().is_empty() {
            cmd.env("PGRN_MIRROR", cfg.pgrn_mirror.trim());
        }
        // Page cache ("Use free memory to speed up the model"). An exported PGRN_BUFFERED wins
        // for a window start (logged here and shown under the setting); a paired Mac's
        // StartModel never goes beyond this Mac's own setting.
        {
            let mode = page_cache_mode(&cfg.pgrn_page_cache, cfg.pgrn_buffered);
            let ui = page_cache_env(mode, PAGE_CACHE_AUTO_BROAD, vm_stat_free_inactive_gib(),
                gguf_total_bytes(&cfg.model), file_size(&cfg.pgrn), cfg.cache_gb, cfg.headroom_gb, cfg.dense);
            let exported = std::env::var("PGRN_BUFFERED").ok();
            let (value, overridden) = page_cache_effective(exported.as_deref(), ui, remote);
            if overridden {
                use std::io::Write;
                let _ = writeln!(&log, "[app] page cache: PGRN_BUFFERED={:?} from the app's environment overrides \
                    the setting \"Use free memory to speed up the model\" ({mode} -> {})",
                    exported.as_deref().unwrap_or(""), ui.unwrap_or("unset"));
            }
            match value {
                Some(v) => {
                    cmd.env("PGRN_BUFFERED", &v);
                    // On + external PGRN disk: the old no-fallback semantics (see page_cache_fallback_off)
                    if std::env::var_os("PGRN_BUFFERED_FALLBACK").is_none() {
                        let internal = storage::inspect_storage(std::path::Path::new(&cfg.pgrn), "pgrn", 0, 0)
                            .ok().and_then(|r| r.internal);
                        if page_cache_fallback_off(&v, internal) {
                            cmd.env("PGRN_BUFFERED_FALLBACK", "0");
                        }
                    }
                }
                // an exported value that a remote start must not use: do not inherit it
                None => {
                    cmd.env_remove("PGRN_BUFFERED");
                }
            }
        }
        if cfg.pgrn_online {
            cmd.env("PGRN_ONLINE_PREDICT", "1");
        }
        // The engine enables lookahead by default with --pgrn; the toggle's "off" must say so.
        if cfg.pgrn_lookahead > 0 {
            cmd.env("PGRN_LOOKAHEAD", (cfg.pgrn_lookahead - 1).min(16).to_string());
        } else {
            cmd.env("PGRN_LOOKAHEAD", "-1");
        }
        if !cfg.dense && std::env::var_os("PGRN_EVICT").is_none() {
            if let Some(policy) = streamed_evict_policy(cfg.cache_gb, file_size(&cfg.pgrn), cfg.pgrn_lookahead > 0) {
                cmd.env("PGRN_EVICT", policy);
            }
        }
        if cfg.pgrn_steer.is_finite() && cfg.pgrn_steer > 0.0 {
            cmd.env("PGRN_STEER", format!("{:.3}", cfg.pgrn_steer.min(0.5)));
        }
        // Compact slots (zero-copy): GPU reads experts directly from arena slots — no re-upload
        // copy. Measured +13-24% decode across cache 4-8 GiB, neutral higher, swap-safe. Default-on.
        if cfg.pgrn_compact {
            cmd.arg("--pgrn-compact-slots");
        }
    }
    // Prefill batch. 2048 shares one SSD expert fetch across many tokens (~2.7x faster agent
    // prompts than 512). Streamed MoE runs use 4096: half the expert re-reads per prompt
    // (39.5k-token prompt TTFT 259 -> 207 s @4 GiB, 231 -> 182 s @10 GiB, identical output).
    // Dense / resident models have nothing to re-read and keep 2048 (smaller compute buffer).
    let ub_streamed = {
        let pb = file_size(&cfg.pgrn) as f64;
        pb > 0.0 && !cfg.dense && cfg.cache_gb * 1073741824.0 < 0.9 * pb
    };
    // Layer-major prefill needs the whole prompt in one decode call: logical batch = ctx,
    // capped at 40,960 tokens (its residual buffer is 8 KiB per token of batch). With it,
    // each expert is read once per prompt, so the 4096 ubatch no longer saves reads and
    // 2048 is faster (39.5k prompt @4 GiB: 134 s vs 138-154 s, RESULTS 2026-11-26).
    let layer_major = ub_streamed && cfg.pgrn_layer_major;
    let ubatch = if ub_streamed && !layer_major { "4096" } else { "2048" };
    let lbatch = if layer_major { cfg.ctx.min(40960).max(4096).to_string() } else { ubatch.to_string() };
    if layer_major {
        cmd.env("PGRN_LAYER_MAJOR", "1");
    }
    // Prompt-cache RAM (prompt_cache_mib): it must hold the agent context AND the short side
    // request (session title, commit message) that the editor sends between two turns, or the
    // side request evicts the context and the next turn reads the whole prompt again.
    let cache_ram = prompt_cache_mib(sysctl_total_gib()).to_string();
    let cache_ram = cache_ram.as_str();
    cmd.args([
        "--model", &cfg.model,
        "--gpu-layers", "99",
        "--ctx-size", &cfg.ctx.to_string(),
        "--parallel", "1",
        "--batch-size", &lbatch,
        "--ubatch-size", ubatch,
        "-fa", "on",
        "--jinja",
        "--alias", "slipstream",
        "--host", "127.0.0.1",
        "--port", &cfg.port.to_string(),
        "--no-warmup",
        // llama.cpp otherwise permits up to 8 GiB of extra prompt-cache state.
        // Real Qwen3.6 tool-schema A/B: add=260 MiB, multiply=197 MiB; 512 MiB
        // retained both warm prefixes (271 cached tokens, 3.7-3.9 s TTFT) while
        // bounding long-running multi-client growth and preserving the RAM gate.
        // 512 MiB cannot hold an agent context above ~22k tokens (Qwen3.6 ~20 KiB/token), so
        // any interleaved request (title, commit message, warm-up) threw the context away.
        // Scaled by RAM above (prompt_cache_mib: 2048 / 1536 / 1024 MiB); E1/E2 2026-11-26, E7 2026-11-29.
        "--cache-ram", cache_ram,
        // Serving counters for the menubar's Serving Stats submenu.
        "--metrics",
    ]);
    // Restart persistence: the agent context is written here before a stop and restored after
    // the next start (slotstate.rs, bench E5).
    let slot_dir = slotstate::slot_dir();
    let slot_key = if std::fs::create_dir_all(&slot_dir).is_ok() {
        cmd.arg("--slot-save-path").arg(&slot_dir);
        Some(slotstate::slot_key(&cfg.model, &cfg.pgrn, cfg.ctx, &cfg.kv_quant,
            &slotstate::file_stamp(&cfg.model), &slotstate::file_stamp(&cfg.server)))
    } else {
        None
    };
    if has_pgrn {
        cmd.args([
            "--pgrn", &cfg.pgrn,
            "--pgrn-cache-gb", &num(cfg.cache_gb),
            "--pgrn-headroom-gb", &num(cfg.headroom_gb),
        ]);
    }
    // KV type per model family: f16 = engine default (skip the flags entirely).
    if !cfg.kv_quant.is_empty() && cfg.kv_quant != "f16" {
        cmd.args(["-ctk", &cfg.kv_quant, "-ctv", &cfg.kv_quant]);
    }
    if has_pgrn {
        // Width-weighted cache partition: auto-enable when a weights sidecar sits next
        // to the PGRN (bench.m1.partition_weights). Engine is fail-soft (equal split on
        // any file problem). Measured 2026-07-27 on the streamed 35B: +11% warm decode,
        // output byte-identical.
        if let Some(weights) = std::path::Path::new(&cfg.pgrn)
            .parent()
            .map(|dir| dir.join("partition-weights.txt"))
            .filter(|p| p.exists())
        {
            cmd.arg("--pgrn-partition-weights").arg(weights);
        }
        if cfg.io_threads > 1 {
            cmd.arg("--pgrn-io-threads").arg(cfg.io_threads.to_string());
        }
        // Speculative decoding is model-specific: Qwen Q4 ships an MTP head (no draft
        // file); Laguna uses a separate DFlash draft. "none" disables it.
        // UD-Q5_K_XL / UD-Q6 have no MTP layers — draft-max=4 aborts load (MTP context).
        let model_lc = cfg.model.to_ascii_lowercase();
        let no_mtp_quant = model_lc.contains("ud-q5") || model_lc.contains("ud-q6")
            || model_lc.contains("q5_k_xl") || model_lc.contains("q6_k_xl");
        let mut spec_type = if no_mtp_quant { "none".to_string() } else { cfg.spec_type.clone() };
        // Streamed + lookahead: MTP costs speed. Each MTP verify step fetches the union of
        // ~4-5 tokens' experts from SSD, which lookahead cannot hide, and Turbo lowers the
        // draft acceptance (58 % -> 47-49 %). Measured on the same llama-server, Qwen3.6-35B
        // Q4, greedy, identical output (bench/RESULTS.md 2026-11-25):
        //   lookahead   4 GiB  9.23 (MTP) vs 10.04 (no MTP) · 10 GiB 15.21 vs 17.52 tok/s
        //   + Turbo     4 GiB  9.59 (MTP) vs 13.68 (no MTP) · 10 GiB 15.25 vs 19.61 tok/s
        // Cost: grammar-forced drafts ride the speculative verify path, so they are off too
        // in this mode (their measured win was mainly Laguna/DFlash, which is untouched).
        // When the cache holds (almost) every expert the model is effectively resident and
        // MTP wins again (README: 42 vs 29 tok/s), so only streamed runs drop it.
        let pgrn_bytes = file_size(&cfg.pgrn) as f64;
        let streamed = pgrn_bytes > 0.0 && cfg.cache_gb * 1073741824.0 < 0.9 * pgrn_bytes;
        if spec_type == "draft-mtp" && streamed && cfg.pgrn_lookahead > 0 {
            spec_type = "none".to_string();
        }
        if spec_type != "none" && !spec_type.is_empty() {
            cmd.args(["--spec-type", &spec_type, "--spec-draft-n-max", "4"]);
            if !cfg.draft_model.is_empty() && file_size(&cfg.draft_model) > 0 {
                cmd.args(["--model-draft", &cfg.draft_model, "--spec-draft-ngl", "99"]);
            }
            // Grammar-forced drafts ride the same verify path (needs a draft path, so gated here).
            // Engine defaults on + adaptive-guarded; pass 0 only when the user disables it.
            cmd.args(["--spec-grammar-draft", if cfg.grammar_draft { "1" } else { "0" }]);
        }
    }
    // Couple sampler to thinking mode. Thinking-on uses Qwen3's recommended
    // sampler AND a bounded reasoning budget, so the model can't over-think into
    // an endless-looking chain that never answers. Coding (thinking off) stays
    // deterministic and skips reasoning entirely.
    // Dense chat models (Dolphin/Llama-3.1): mild temp when thinking is off —
    // temp 0 is for agentic coding MoE, not conversational cyber assistants.
    if cfg.thinking {
        cmd.args([
            "--temp", "0.6", "--top-p", "0.95", "--top-k", "20",
            "--reasoning-budget", "2048",
        ]);
    } else if cfg.dense {
        cmd.args([
            "--reasoning", "off",
            "--temp", "0.7", "--top-p", "0.9", "--top-k", "40",
            "--repeat-penalty", "1.1",
        ]);
    } else {
        cmd.args(["--reasoning", "off", "--temp", "0"]);
    }
    cmd.stdout(Stdio::from(log)).stderr(Stdio::from(log_err));
    let child = cmd.spawn().map_err(|e| ui_err("start_failed", &[], format!("The engine could not be started: {e}")))?;
    *guard = Some(child);
    let generation = slotstate::bump_generation();
    if let Some(key) = &slot_key {
        slotstate::restore_in_background(cfg.port, key.clone(), generation);
    }
    if let Ok(mut k) = state.slot_key.lock() {
        *k = slot_key.map(|key| (cfg.port, key));
    }
    let load_msg = if has_pgrn {
        "Server started - loading the model (~60 s)..."
    } else {
        "Server started - loading the full model into memory (~15-30 s)..."
    };
    Ok(annotate_auto_backend(
        &cfg.backend,
        "metal",
        load_msg.into(),
    ))
}

fn resource_dir_of(app: &tauri::AppHandle) -> Option<std::path::PathBuf> {
    app.path().resource_dir().ok()
}

/// MLX via forked oMLX + PGRN when the launcher is present; else stock resident
/// `omlx serve`. Memory ceiling comes from Slipstream (`headroom_gb`).
fn start_mlx_server(
    app: &tauri::AppHandle,
    cfg: &ServerConfig,
    slot: &mut Option<Child>,
) -> Result<String, String> {
    let model_dir = {
        let trimmed = cfg.mlx_dir.trim();
        if trimmed.is_empty() {
            mlx::default_model_dir()
        } else {
            std::path::PathBuf::from(trimmed)
        }
    };
    let rd = resource_dir_of(app);
    let rd_ref = rd.as_deref();
    let streaming_launcher = mlx::pgrn_launcher(rd_ref).is_some();
    let has_sidecar = mlx::any_experts_sidecar(&model_dir);
    let need = mlx::largest_model_gib(&model_dir);
    let total_gib = sysctl_total_gib().unwrap_or(36.0);
    let free_gib = vm_stat_free_inactive_gib().unwrap_or(0.0);
    let ceiling = (total_gib - cfg.headroom_gb).max(1.0);
    if free_gib > 0.0 && free_gib < mlx::MLX_MIN_FREE_GIB {
        return Err(mlx::mlx_critical_free_refuse_msg(free_gib, mlx::MLX_MIN_FREE_GIB));
    }
    // Streaming: expert banks stay on SSD — do not refuse on full safetensors size.
    // Resident: refuse when the largest model cannot fit under the memory ceiling.
    if !(streaming_launcher && has_sidecar) {
        if need > 0.0 && need + 1.0 > ceiling {
            return Err(mlx::mlx_resident_refuse_msg(
                need,
                ceiling,
                cfg.headroom_gb,
                free_gib,
            ));
        }
    }
    // PGRN launcher uses Slipstream mlx-runtime (or legacy oMLX.app) — stock
    // `omlx` binary only needed for resident fallback without the launcher.
    let omlx = if streaming_launcher {
        std::path::PathBuf::from("omlx-unused")
    } else {
        mlx::resolve_omlx(&cfg.omlx_bin)?
    };
    let pgrn_env = mlx::PgrnMlxEnv::from_parts(
        &cfg.pgrn_profile,
        &cfg.pgrn_residency,
        cfg.pgrn_keep_hot,
        cfg.pgrn_warmup,
        cfg.pgrn_online,
        &cfg.pgrn_l3_peer_base,
        &cfg.mcp_config,
    );
    let (mut cmd, streaming) = mlx::serve_command(
        &omlx,
        &model_dir,
        cfg.port,
        ceiling,
        rd_ref,
        Some(&pgrn_env),
        cfg.memory_guard_off,
    )?;
    let log = open_engine_log()
        .map_err(|e| ui_err("log_error", &[], format!("Could not open the engine log: {e}")))?;
    let log_err = log.try_clone().map_err(|e| e.to_string())?;
    cmd.stdout(Stdio::from(log)).stderr(Stdio::from(log_err));
    if streaming && !mlx::python_runtime_available() {
        return Err(
            "MLX runtime missing — Settings → Install MLX runtime (one-time wheels), or install oMLX.app as fallback."
                .into(),
        );
    }
    let child = cmd.spawn().map_err(|e| format!("MLX start failed: {e}"))?;
    *slot = Some(child);
    let guard_note = if cfg.memory_guard_off {
        " · memory-guard off"
    } else {
        ""
    };
    let soft = mlx::mlx_low_free_soft_tip(free_gib, &pgrn_env.residency).unwrap_or_default();
    Ok(if streaming && has_sidecar {
        format!(
            "MLX+PGRN started (SSD expert streaming, ~{need:.0} GiB on disk; free ≈ {free:.0} GiB{guard}) — first chat loads…{soft}",
            free = free_gib,
            guard = guard_note,
            soft = soft,
        )
    } else if streaming {
        format!(
            "MLX started via PGRN launcher but experts.pgrn missing — resident fallback (~{need:.0} GiB, free ≈ {free:.0} GiB{guard}). Add experts.pgrn next to the model for SSD streaming.{soft}",
            free = free_gib,
            guard = guard_note,
            soft = soft,
        )
    } else {
        format!(
            "MLX server started (resident, ~{need:.0} GiB, free ≈ {free:.0} GiB{guard}) — first chat loads the model…{soft}",
            free = free_gib,
            guard = guard_note,
            soft = soft,
        )
    })
}

#[tauri::command]
fn mlx_capability(app: tauri::AppHandle, mlx_dir: String) -> mlx::MlxCapability {
    let dir = {
        let trimmed = mlx_dir.trim();
        if trimmed.is_empty() {
            mlx::default_model_dir()
        } else {
            std::path::PathBuf::from(trimmed)
        }
    };
    mlx::capability(resource_dir_of(&app).as_deref(), &dir)
}

#[tauri::command]
fn mlx_runtime_status(app: tauri::AppHandle) -> Result<String, String> {
    mlx::runtime_status_json(resource_dir_of(&app).as_deref())
}

#[tauri::command]
fn install_mlx_runtime(app: tauri::AppHandle) -> Result<String, String> {
    mlx::start_runtime_install(resource_dir_of(&app).as_deref())
}

fn sysctl_total_gib() -> Option<f64> {
    let out = Command::new("sysctl")
        .args(["-n", "hw.memsize"])
        .output()
        .ok()?;
    let bytes: u64 = String::from_utf8_lossy(&out.stdout).trim().parse().ok()?;
    Some(bytes as f64 / (1024.0 * 1024.0 * 1024.0))
}

/// free + inactive pages (Mach-visible), same basis as Settings memory panel.
fn vm_stat_free_inactive_gib() -> Option<f64> {
    let out = Command::new("vm_stat").output().ok()?;
    let s = String::from_utf8_lossy(&out.stdout);
    let get = |k: &str| -> f64 {
        s.lines()
            .find(|l| l.contains(k))
            .and_then(|l| l.split_whitespace().last())
            .and_then(|v| v.trim_end_matches('.').parse::<f64>().ok())
            .unwrap_or(0.0)
    };
    Some((get("Pages free:") + get("Pages inactive:")) * 16384.0 / 1_073_741_824.0)
}

fn stop_server_impl(state: &AppState) {
    // A pending restore of this start must not fire into whatever runs next.
    slotstate::bump_generation();
    // Keep the agent context for the next start (best effort, ~1 s; skipped while loading or
    // generating so Stop never waits for an answer that is about to be killed anyway).
    if let Some((port, key)) = state.slot_key.lock().ok().and_then(|mut k| k.take()) {
        if state.server.lock().map(|g| g.is_some()).unwrap_or(false) {
            let _ = slotstate::save(port, &key);
        }
    }
    // Owned PID → lockfile holder → port-scoped llama → lsof listeners.
    // No broad `pkill -f omlx-server` (CRASH_AVOIDANCE).
    // While using another Mac, port 8080 is this app's own forwarder: never probe or kill it.
    let using = remote::using();
    teardown::stop_server(
        &state.server,
        SERVER_PORT,
        |p| !using && port_alive(p),
        &teardown::default_lock_path(),
        &teardown::default_hands_off_path(),
    );
}

#[tauri::command(async)]
fn stop_server(state: State<'_, AppState>, remote: State<'_, remote::RemoteState>) -> Result<String, String> {
    stop_server_impl(&state);
    remote.local_lifecycle();
    Ok("Server stopped.".into())
}

/// Last decode tok/s parsed from the server log tail (llama.cpp "eval time").
fn last_tps() -> Option<f64> {
    // Tail only — a multi-hour engine log must not be slurped on the menubar tick.
    let s = tray::log_tail(&log_path().to_string_lossy(), 256 * 1024)?;
    servestats::parse_last_tps(&s)
}

/// Compact menubar status line: state plus last decode speed when running.
/// An active `/slots` reading (prompt read / answer) takes precedence over the last speed.
fn tray_status_line(activity: Option<&slotactivity::SlotActivity>) -> String {
    match http_status(&format!("http://127.0.0.1:{SERVER_PORT}/health")) {
        200 => match (activity.and_then(slotactivity::status_text), last_tps()) {
            (Some(text), _) => text,
            (None, Some(v)) => format!("Slipstream · {v:.0} tok/s"),
            (None, None) => "Slipstream · bereit".into(),
        },
        0 => "Slipstream · gestoppt".into(),
        _ => "Slipstream · lädt…".into(),
    }
}

/// The local model runs (this app's child, or another llama-server on 8080). While this Mac
/// uses another Mac, 8080 is the forwarder, so only the own child counts.
#[tauri::command]
fn is_running(state: State<AppState>) -> bool {
    alive(&state.server) || (!remote::using() && port_alive(SERVER_PORT))
}

/// "down" | "loading" | "ready" - based on a real /health probe, so it is
/// correct even for a server this app instance did not spawn. "remote" while this Mac uses
/// another Mac (port 8080 is the forwarder; the window reads remote_status for details).
#[tauri::command]
fn server_state() -> String {
    if remote::using() {
        return "remote".into();
    }
    match http_status(&format!("http://127.0.0.1:{SERVER_PORT}/health")) {
        200 => "ready".into(),
        0 => "down".into(),
        _ => "loading".into(),
    }
}

#[tauri::command]
fn read_log(max_lines: usize) -> String {
    let s = std::fs::read_to_string(log_path()).unwrap_or_default();
    let lines: Vec<&str> = s.lines().collect();
    let start = lines.len().saturating_sub(max_lines);
    lines[start..].join("\n")
}

// ------------------------------------------------------------- sys stats ----

#[derive(Serialize)]
struct SysStats {
    free_gib: f64,
    swap_used_mb: f64,
    total_gib: f64,
    cores: f64,       // total physical cores
    perf_cores: f64,  // Apple Silicon performance (P-) cores -> good proxy for parallel I/O width
}

fn sysctl(key: &str) -> Option<String> {
    let out = Command::new("sysctl").arg("-n").arg(key).output().ok()?;
    Some(String::from_utf8_lossy(&out.stdout).trim().to_string())
}

#[tauri::command]
fn system_stats() -> SysStats {
    let free_gib = (|| {
        let out = Command::new("vm_stat").output().ok()?;
        let s = String::from_utf8_lossy(&out.stdout);
        let get = |k: &str| -> f64 {
            s.lines()
                .find(|l| l.contains(k))
                .and_then(|l| l.split_whitespace().last())
                .and_then(|v| v.trim_end_matches('.').parse::<f64>().ok())
                .unwrap_or(0.0)
        };
        Some((get("Pages free:") + get("Pages inactive:")) * 16384.0 / 1_073_741_824.0)
    })()
    .unwrap_or(0.0);
    let swap_used_mb = sysctl("vm.swapusage")
        .and_then(|s| s.split("used =").nth(1)?.trim().split('M').next()?.trim().parse::<f64>().ok())
        .unwrap_or(0.0);
    let total_gib = sysctl("hw.memsize")
        .and_then(|s| s.parse::<f64>().ok())
        .map(|b| b / 1_073_741_824.0)
        .unwrap_or(0.0);
    let cores = sysctl("hw.physicalcpu").and_then(|s| s.parse::<f64>().ok()).unwrap_or(8.0);
    let perf_cores = sysctl("hw.perflevel0.physicalcpu")
        .and_then(|s| s.parse::<f64>().ok())
        .unwrap_or(cores); // Intel Macs lack perflevel0 -> fall back to all physical cores
    SysStats { free_gib, swap_used_mb, total_gib, cores, perf_cores }
}

// --------------------------------------------------------- model manager ----

#[derive(Serialize)]
struct ModelStatus {
    gguf_bytes: u64,
    pgrn_bytes: u64,
    downloading: bool,
    converting: bool,
    disk_free_gib: f64,
    /// A `partition-weights.txt` sidecar next to the PGRN — the same file
    /// `start_server` auto-passes to the engine as `--pgrn-partition-weights`.
    weights: bool,
    /// An interrupted conversion that can be continued (R1.5).
    resume: ConvResume,
}

/// State of an interrupted conversion, read from the converter's journal
/// sidecar (`<pgrn>.partial.journal`). `records_*` count experts, so the UI can
/// say "angehalten bei 41 %" instead of just "da liegt eine Datei".
#[derive(Serialize, Default, Clone)]
struct ConvResume {
    resumable: bool,
    records_done: u64,
    records_total: u64,
    partial_bytes: u64,
    /// A `.partial` without a usable journal: only a fresh start can fix it.
    orphan_partial: bool,
}

const PGRNJ_MAGIC: &[u8; 8] = b"PGRNJRN1";
const PGRNJ_HEADER_BYTES: u64 = 120;
const PGRN_DIR_RECORD: u64 = 26;

fn conv_resume(pgrn: &str) -> ConvResume {
    let partial = format!("{pgrn}.partial");
    let partial_bytes = file_size(&partial);
    if partial_bytes == 0 {
        return ConvResume::default();
    }
    let journal = format!("{partial}.journal");
    let head = std::fs::read(&journal).unwrap_or_default();
    if head.len() < PGRNJ_HEADER_BYTES as usize || &head[..8] != PGRNJ_MAGIC {
        return ConvResume { orphan_partial: true, partial_bytes, ..Default::default() };
    }
    let u64_at = |off: usize| -> u64 {
        u64::from_le_bytes(head[off..off + 8].try_into().unwrap_or([0; 8]))
    };
    let records_done = (head.len() as u64 - PGRNJ_HEADER_BYTES) / PGRN_DIR_RECORD;
    ConvResume {
        resumable: true,
        records_done,
        records_total: u64_at(88).saturating_mul(u64_at(96)), // expert_count x layers
        partial_bytes,
        orphan_partial: false,
    }
}

fn disk_free_gib(dir: &str) -> f64 {
    // parse `df -k <dir>`: last row, 4th column = available KiB
    let probe = if std::path::Path::new(dir).exists() { dir } else { "/" };
    (|| {
        let out = Command::new("df").arg("-k").arg(probe).output().ok()?;
        let s = String::from_utf8_lossy(&out.stdout);
        let last = s.lines().last()?;
        let avail_kb: f64 = last.split_whitespace().nth(3)?.parse().ok()?;
        Some(avail_kb * 1024.0 / 1_073_741_824.0)
    })()
    .unwrap_or(0.0)
}

/// Expand a first-shard path/URL ("…-00001-of-00006.gguf") into all N shard
/// strings by substituting the running index. Returns `[s]` for non-sharded
/// inputs. Works on any string (file path or URL) since only the tail differs.
fn shard_expand(s: &str) -> Vec<String> {
    // find the "-NNNNN-of-MMMMM.gguf" tail
    let Some(pos) = s.rfind("-of-") else { return vec![s.to_string()] };
    if !s.ends_with(".gguf") || pos < 5 {
        return vec![s.to_string()];
    }
    let no_str = &s[pos - 5..pos];
    let of_str = &s[pos + 4..s.len() - 5];
    let (Ok(_no), Ok(of)) = (no_str.parse::<u32>(), of_str.parse::<u32>()) else {
        return vec![s.to_string()];
    };
    if !(2..=999).contains(&of) {
        return vec![s.to_string()];
    }
    let prefix = &s[..pos - 5];
    (1..=of)
        .map(|i| format!("{prefix}{i:05}-of-{of:05}.gguf"))
        .collect()
}

/// Sum file sizes across all shards of a (possibly sharded) gguf path.
fn gguf_total_bytes(first: &str) -> u64 {
    shard_expand(first).iter().map(|p| file_size(p)).sum()
}

#[tauri::command]
fn model_status(gguf: String, pgrn: String, dir: String, state: State<AppState>) -> ModelStatus {
    ModelStatus {
        gguf_bytes: gguf_total_bytes(&gguf),
        pgrn_bytes: file_size(&pgrn),
        downloading: alive(&state.dl),
        converting: alive(&state.conv),
        disk_free_gib: disk_free_gib(&dir),
        weights: std::path::Path::new(&pgrn)
            .parent()
            .map(|d| d.join("partition-weights.txt").exists())
            .unwrap_or(false),
        resume: conv_resume(&pgrn),
    }
}

/// True when `path` exists and is a directory (UI path defaults / pickers).
#[tauri::command]
fn path_is_dir(path: String) -> bool {
    std::path::Path::new(&path).is_dir()
}

/// Mounted volumes that already have a `Modelle/` tree — candidates for the
/// optional second-disk GGUF base (`extBase` in the UI).
#[tauri::command]
fn list_ext_model_bases() -> Vec<String> {
    let Ok(entries) = std::fs::read_dir("/Volumes") else {
        return Vec::new();
    };
    let mut out = Vec::new();
    for e in entries.flatten() {
        let p = e.path().join("Modelle");
        if p.is_dir() {
            out.push(p.to_string_lossy().into_owned());
        }
    }
    out.sort();
    out
}

/// Content-Length of the (redirect-followed) URL, summed across all shards for
/// a sharded first-shard URL, or 0.
#[tauri::command]
fn remote_size(url: String) -> u64 {
    let one = |u: &str| -> u64 {
        (|| {
            let out = Command::new("curl").args(["-sIL", u]).output().ok()?;
            let s = String::from_utf8_lossy(&out.stdout);
            s.lines()
                .filter(|l| l.to_lowercase().starts_with("content-length:"))
                .filter_map(|l| l.split(':').nth(1)?.trim().parse::<u64>().ok())
                .max()
        })()
        .unwrap_or(0)
    };
    shard_expand(&url).iter().map(|u| one(u)).sum()
}

#[tauri::command]
fn start_download(url: String, dest: String, dir: String, state: State<AppState>) -> Result<String, String> {
    if alive(&state.dl) {
        return Err(ui_err("download_running", &[], "A download is already running."));
    }
    std::fs::create_dir_all(&dir).map_err(|e| ui_err("folder_error", &[], format!("Could not create the folder: {e}")))?;
    let log = OpenOptions::new().create(true).write(true).truncate(true).open(DL_LOG)
        .map_err(|e| e.to_string())?;
    // Sharded XL models: one curl per shard, sequential, each resumable (-C -).
    // The shard index in dest and URL advance in lockstep (shard_expand).
    let dests = shard_expand(&dest);
    let urls = shard_expand(&url);
    let child = if dests.len() > 1 && dests.len() == urls.len() {
        let mut script = String::from("set -e\n");
        for (d, u) in dests.iter().zip(urls.iter()) {
            script += &format!(
                "curl -L -C - --fail --retry 5 -o {} {}\n",
                shell_quote(d), shell_quote(u)
            );
        }
        script += "echo ALL_SHARDS_DONE\n";
        Command::new("sh").arg("-c").arg(script)
            .stdout(Stdio::null())
            .stderr(Stdio::from(log))
            .spawn()
    } else {
        Command::new("curl")
            .args(["-L", "-C", "-", "--fail", "--retry", "5", "-o", &dest, &url])
            .stdout(Stdio::null())
            .stderr(Stdio::from(log))
            .spawn()
    }
    .map_err(|e| ui_err("download_failed", &[], format!("Could not start the download: {e}")))?;
    *state.dl.lock().map_err(|e| e.to_string())? = Some(child);
    Ok("Download started.".into())
}

/// Minimal POSIX single-quote escaping for a shell argument.
fn shell_quote(s: &str) -> String {
    format!("'{}'", s.replace('\'', "'\\''"))
}

#[tauri::command]
fn cancel_download(state: State<AppState>) {
    kill(&state.dl);
}

/// Resolve the bundled native GGUF->PGRN converter (Reloaded R1). Prefers the
/// self-contained binary inside the .app; falls back to the dev build dir.
fn convert_bin(app: &tauri::AppHandle) -> String {
    app.path()
        .resource_dir()
        .ok()
        .and_then(|d| {
            ["resources/pgrn-convert", "pgrn-convert"]
                .iter()
                .map(|c| d.join(c))
                .find(|p| p.exists())
        })
        .map(|p| p.to_string_lossy().into_owned())
        .unwrap_or_else(|| {
            let repo = concat!(env!("CARGO_MANIFEST_DIR"), "/../../..");
            let repo = std::fs::canonicalize(repo)
                .map(|p| p.to_string_lossy().into_owned())
                .unwrap_or_default();
            format!("{repo}/vendor/llama.cpp/build-static/bin/llama-pgrn-convert")
        })
}

#[tauri::command]
fn start_convert(app: tauri::AppHandle, gguf: String, pgrn: String, io_threads: u32, resume: bool, state: State<AppState>) -> Result<String, String> {
    if alive(&state.conv) {
        return Err(ui_err("convert_running", &[], "The preparation for SSD streaming is already running."));
    }
    if file_size(&gguf) == 0 {
        return Err(ui_err("model_missing", &[], "The model file (.gguf) is missing. Download it first."));
    }
    if file_size(&pgrn) > 0 {
        return Err(ui_err("pgrn_exists", &[], "The model is already prepared (.pgrn exists). Delete it first to prepare it again."));
    }
    let partial = format!("{pgrn}.partial");
    let journal = format!("{partial}.journal");
    let state_before = conv_resume(&pgrn);
    if resume && !state_before.resumable {
        return Err(ui_err("no_resume", &[], "There is no interrupted preparation to continue. Start it again."));
    }
    if !resume {
        // Starting over: drop the interrupted work explicitly. Safe here because
        // no conversion we own is alive.
        let _ = std::fs::remove_file(&partial);
        let _ = std::fs::remove_file(&journal);
    }
    let bin = convert_bin(&app);
    if file_size(&bin) == 0 {
        return Err(ui_err("no_converter", &[], "The preparation tool (pgrn-convert) is missing from this app build."));
    }
    let threads = io_threads.clamp(1, 16).to_string();
    // Resuming appends to the log so the earlier attempt stays readable.
    let log = OpenOptions::new().create(true).write(true).append(resume).truncate(!resume)
        .open(CONV_LOG)
        .map_err(|e| e.to_string())?;
    let mut args = vec![
        "--input", &gguf,
        "--output", &pgrn,
        "--min-free-gb", "8",
        "--io-threads", &threads,
        "--progress", "jsonl",
    ];
    if resume {
        args.push("--resume");
    }
    let child = Command::new(&bin)
        .args(&args)
        .stdout(Stdio::from(log.try_clone().map_err(|e| e.to_string())?))
        .stderr(Stdio::from(log))
        .spawn()
        .map_err(|e| ui_err("convert_failed", &[], format!("Could not start the preparation tool: {e}")))?;
    *state.conv.lock().map_err(|e| e.to_string())? = Some(child);
    Ok(if resume {
        format!("Preparation resumed ({} of {} experts already done).",
                state_before.records_done, state_before.records_total)
    } else {
        "Preparation started.".into()
    })
}

/// Discard an interrupted conversion's `.partial` + journal (UI: "Neu beginnen").
#[tauri::command]
fn discard_convert(pgrn: String, state: State<AppState>) -> Result<String, String> {
    if alive(&state.conv) {
        return Err(ui_err("convert_busy", &[], "The preparation is running. Cancel it first."));
    }
    let partial = format!("{pgrn}.partial");
    let _ = std::fs::remove_file(format!("{partial}.journal"));
    let _ = std::fs::remove_file(&partial);
    Ok("Interrupted preparation discarded.".into())
}

/// Last JSONL progress line the converter wrote (phase/done/total/mb_s/eta).
/// The UI polls this while `model_status.converting` to render a real bar.
#[derive(Serialize, Default)]
struct ConvProgress {
    phase: String,
    done_bytes: u64,
    total_bytes: u64,
    mb_s: f64,
    eta_s: f64,
    expert: u64,
    expert_total: u64,
    message: String,
    /// Set on the converter's final `cancelled` line (R1.5).
    resumable: bool,
    records_done: u64,
    records_total: u64,
}

#[tauri::command]
fn convert_progress() -> ConvProgress {
    let s = std::fs::read_to_string(CONV_LOG).unwrap_or_default();
    let line = s
        .lines()
        .rev()
        .find(|l| l.trim_start().starts_with('{'))
        .unwrap_or("");
    let v: Value = serde_json::from_str(line).unwrap_or(Value::Null);
    ConvProgress {
        phase: v["phase"].as_str().unwrap_or("").into(),
        done_bytes: v["done_bytes"].as_u64().unwrap_or(0),
        total_bytes: v["total_bytes"].as_u64().unwrap_or(0),
        mb_s: v["mb_s"].as_f64().unwrap_or(0.0),
        eta_s: v["eta_s"].as_f64().unwrap_or(0.0),
        expert: v["expert"].as_u64().unwrap_or(0),
        expert_total: v["expert_total"].as_u64().unwrap_or(0),
        message: v["message"].as_str().unwrap_or("").into(),
        resumable: v["resumable"].as_bool().unwrap_or(false),
        records_done: v["records_done"].as_u64().unwrap_or(0),
        records_total: v["records_total"].as_u64().unwrap_or(0),
    }
}

#[tauri::command]
fn cancel_convert(state: State<AppState>) {
    // SIGTERM first: the converter traps it, flushes its journal, and keeps the
    // .partial so `start_convert(resume = true)` can continue it. Hard-kill only
    // if it doesn't exit within ~2s — the journal still describes a valid prefix
    // then, because it is only ever fsynced behind durable payload.
    if let Ok(mut g) = state.conv.lock() {
        if let Some(mut c) = g.take() {
            let _ = Command::new("kill").args(["-TERM", &c.id().to_string()]).status();
            for _ in 0..20 {
                if matches!(c.try_wait(), Ok(Some(_))) {
                    return;
                }
                std::thread::sleep(std::time::Duration::from_millis(100));
            }
            let _ = c.kill();
            let _ = c.wait();
        }
    }
}

#[tauri::command]
fn tail_file(path: String, max_lines: usize) -> String {
    let s = std::fs::read_to_string(&path).unwrap_or_default();
    let lines: Vec<&str> = s.lines().collect();
    let start = lines.len().saturating_sub(max_lines);
    lines[start..].join("\n")
}

/// MIME for chat attach data URLs (images → `image_url`; docs → oMLX `file` parts).
/// Matches oMLX MarkItDown attachment extensions (+ common image types).
fn chat_attach_mime(ext: &str) -> Option<&'static str> {
    match ext {
        "png" => Some("image/png"),
        "jpg" | "jpeg" => Some("image/jpeg"),
        "gif" => Some("image/gif"),
        "webp" => Some("image/webp"),
        "bmp" => Some("image/bmp"),
        "pdf" => Some("application/pdf"),
        "txt" => Some("text/plain"),
        "md" | "markdown" => Some("text/markdown"),
        "docx" => Some(
            "application/vnd.openxmlformats-officedocument.wordprocessingml.document",
        ),
        "pptx" => Some(
            "application/vnd.openxmlformats-officedocument.presentationml.presentation",
        ),
        _ => None,
    }
}

/// Read a local image or document as a `data:<mime>;base64,…` URL for
/// OpenAI-compatible chat parts (`image_url` / oMLX MarkItDown `file`).
#[tauri::command]
fn read_file_data_url(path: String) -> Result<String, String> {
    // Align with oMLX `markitdown_max_file_size_mb` default (25).
    const MAX_BYTES: u64 = 25 * 1024 * 1024;
    let p = std::path::Path::new(path.trim());
    if !p.is_file() {
        return Err(format!("Datei fehlt: {}", p.display()));
    }
    let meta = std::fs::metadata(p).map_err(|e| e.to_string())?;
    if meta.len() > MAX_BYTES {
        return Err(format!(
            "Datei zu groß ({:.1} MiB) — max. {} MiB.",
            meta.len() as f64 / (1024.0 * 1024.0),
            MAX_BYTES / (1024 * 1024)
        ));
    }
    let bytes = std::fs::read(p).map_err(|e| format!("Lesen: {e}"))?;
    let ext = p
        .extension()
        .and_then(|e| e.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    let mime = chat_attach_mime(&ext).ok_or_else(|| {
        format!(
            "Nicht unterstützter Typ: .{ext} (Bilder: png/jpg/gif/webp/bmp; \
             Docs: pdf/md/txt/docx/pptx)"
        )
    })?;
    use base64::Engine;
    let b64 = base64::engine::general_purpose::STANDARD.encode(&bytes);
    Ok(format!("data:{mime};base64,{b64}"))
}

#[cfg(test)]
mod chat_attach_mime_tests {
    use super::chat_attach_mime;

    #[test]
    fn images_and_docs() {
        assert_eq!(chat_attach_mime("png"), Some("image/png"));
        assert_eq!(chat_attach_mime("pdf"), Some("application/pdf"));
        assert_eq!(chat_attach_mime("md"), Some("text/markdown"));
        assert_eq!(chat_attach_mime("txt"), Some("text/plain"));
        assert!(chat_attach_mime("docx").unwrap().contains("wordprocessingml"));
        assert!(chat_attach_mime("pptx").unwrap().contains("presentationml"));
        assert_eq!(chat_attach_mime("xlsx"), None);
        assert_eq!(chat_attach_mime("exe"), None);
    }

    #[test]
    fn image_aliases_and_extra_docs() {
        assert_eq!(chat_attach_mime("jpg"), Some("image/jpeg"));
        assert_eq!(chat_attach_mime("jpeg"), Some("image/jpeg"));
        assert_eq!(chat_attach_mime("gif"), Some("image/gif"));
        assert_eq!(chat_attach_mime("webp"), Some("image/webp"));
        assert_eq!(chat_attach_mime("bmp"), Some("image/bmp"));
        assert_eq!(chat_attach_mime("markdown"), Some("text/markdown"));
        assert_eq!(chat_attach_mime(""), None);
        assert_eq!(chat_attach_mime("PNG"), None); // caller lowercases; map is lowercase-only
    }

    #[test]
    fn rejects_unsupported_office_web_and_archives() {
        for ext in ["html", "htm", "svg", "zip", "xlsx", "csv", "json", "rtf"] {
            assert_eq!(chat_attach_mime(ext), None, "ext={ext}");
        }
    }
}

// ------------------------------------------------------------- indexing ----
// Embedder = our llama-server in --embedding mode (nomic-embed). Qdrant = the
// upstream release binary. Both downloadable + startable from the app so Kilo
// codebase indexing works fully local.

#[derive(Deserialize)]
struct EmbConfig {
    server: String,
    model: String,
}

#[tauri::command]
fn start_embedder(cfg: EmbConfig, state: State<AppState>) -> Result<String, String> {
    if alive(&state.emb) || port_alive(EMB_PORT) {
        return Err("Embedder laeuft bereits.".into());
    }
    if file_size(&cfg.model) == 0 {
        return Err("Embed-Modell fehlt - erst herunterladen.".into());
    }
    let log = OpenOptions::new().create(true).write(true).truncate(true).open(EMB_LOG)
        .map_err(|e| e.to_string())?;
    let errlog = log.try_clone().map_err(|e| e.to_string())?;
    let child = Command::new(&cfg.server)
        .args([
            "--model", &cfg.model,
            "--embedding",
            "--pooling", "mean",
            "--ctx-size", "2048",
            "--batch-size", "2048",
            "--ubatch-size", "2048",
            "-ngl", "99",
            "--alias", "nomic-embed-text",
            "--host", "127.0.0.1",
            "--port", &EMB_PORT.to_string(),
        ])
        .stdout(Stdio::from(log)).stderr(Stdio::from(errlog))
        .spawn().map_err(|e| format!("Embedder-Start: {e}"))?;
    *state.emb.lock().map_err(|e| e.to_string())? = Some(child);
    Ok("Embedder gestartet (Port 8090).".into())
}

#[tauri::command]
fn stop_embedder(state: State<AppState>) {
    kill(&state.emb);
    if port_alive(EMB_PORT) {
        let _ = Command::new("pkill")
            .args(["-f", &format!("llama-server.*--port {EMB_PORT}")]).status();
    }
}

/// Download + extract the Qdrant release binary into `dir` (dir/qdrant).
#[tauri::command]
fn install_qdrant(dir: String, state: State<AppState>) -> Result<String, String> {
    if alive(&state.setup) {
        return Err("Installation laeuft bereits.".into());
    }
    std::fs::create_dir_all(&dir).map_err(|e| ui_err("folder_error", &[], format!("Could not create the folder: {e}")))?;
    let log = OpenOptions::new().create(true).write(true).truncate(true).open(QSETUP_LOG)
        .map_err(|e| e.to_string())?;
    let errlog = log.try_clone().map_err(|e| e.to_string())?;
    let script = format!(
        "set -e; cd '{dir}'; curl -L --fail --retry 5 -o qdrant.tar.gz '{QDRANT_URL}'; \
         tar xzf qdrant.tar.gz; rm -f qdrant.tar.gz; chmod +x qdrant; echo INSTALL_DONE"
    );
    let child = Command::new("sh").arg("-c").arg(script)
        .stdout(Stdio::from(log)).stderr(Stdio::from(errlog))
        .spawn().map_err(|e| format!("Setup-Start: {e}"))?;
    *state.setup.lock().map_err(|e| e.to_string())? = Some(child);
    Ok("Qdrant-Download gestartet.".into())
}

#[tauri::command]
fn start_qdrant(bin: String, storage: String, state: State<AppState>) -> Result<String, String> {
    if alive(&state.qdrant) || port_alive(6333) {
        return Err("Qdrant laeuft bereits.".into());
    }
    if file_size(&bin) == 0 {
        return Err("Qdrant-Binary fehlt - erst installieren.".into());
    }
    std::fs::create_dir_all(&storage).map_err(|e| format!("Storage: {e}"))?;
    let dir = std::path::Path::new(&bin).parent()
        .map(|p| p.to_string_lossy().into_owned()).unwrap_or_else(|| ".".into());
    let log = OpenOptions::new().create(true).write(true).truncate(true).open(QDRANT_LOG)
        .map_err(|e| e.to_string())?;
    let errlog = log.try_clone().map_err(|e| e.to_string())?;
    let child = Command::new(&bin)
        .current_dir(&dir)
        .env("QDRANT__STORAGE__STORAGE_PATH", &storage)
        .env("QDRANT__SERVICE__HOST", "127.0.0.1")
        .stdout(Stdio::from(log)).stderr(Stdio::from(errlog))
        .spawn().map_err(|e| format!("Qdrant-Start: {e}"))?;
    *state.qdrant.lock().map_err(|e| e.to_string())? = Some(child);
    Ok("Qdrant gestartet (Port 6333).".into())
}

#[tauri::command]
fn stop_qdrant(state: State<AppState>) {
    kill(&state.qdrant);
    if port_alive(6333) {
        let _ = Command::new("pkill").args(["-f", "/qdrant"]).status();
    }
}

#[derive(Serialize)]
struct IndexStatus {
    emb_bytes: u64,
    emb_state: String, // down | loading | ready
    qdrant_installed: bool,
    qdrant_running: bool,
    installing: bool,
}

#[tauri::command]
fn index_status(emb_model: String, qdrant_bin: String, state: State<AppState>) -> IndexStatus {
    let emb_state = match http_status(&format!("http://127.0.0.1:{EMB_PORT}/health")) {
        200 => "ready",
        0 => "down",
        _ => "loading",
    }
    .to_string();
    IndexStatus {
        emb_bytes: file_size(&emb_model),
        emb_state,
        qdrant_installed: file_size(&qdrant_bin) > 0,
        qdrant_running: alive(&state.qdrant) || port_alive(6333),
        installing: alive(&state.setup),
    }
}

// -------------------------------------------------------------- defaults ----

#[derive(Serialize)]
struct Defaults {
    home: String,
    repo: String,
    server_bin: String,
    model_dir: String,
    embed_url: String,
    embed_file: String,
    /// PGRN_BUFFERED exported in the app's environment (overrides the page-cache setting on
    /// window starts; the setting shows a note), None when not set.
    pgrn_buffered_env: Option<String>,
}

/// Sensible starting paths so the UI is pre-filled but everything stays
/// editable (and pickable) by the user.
#[tauri::command]
fn defaults(app: tauri::AppHandle) -> Defaults {
    let home = std::env::var("HOME").unwrap_or_else(|_| "/Users".into());
    // The repo that ships this app (dev layout); overridable in the UI.
    let repo = concat!(env!("CARGO_MANIFEST_DIR"), "/../../..");
    let repo = std::fs::canonicalize(repo)
        .map(|p| p.to_string_lossy().into_owned())
        .unwrap_or_else(|_| format!("{home}/LLM-BOOM"));
    // Prefer the self-contained engine bundled inside the .app (works on any Mac);
    // fall back to the dev build dir when running from the repo.
    let server_bin = app
        .path()
        .resource_dir()
        .ok()
        .and_then(|d| {
            ["resources/llama-server", "llama-server"]
                .iter()
                .map(|c| d.join(c))
                .find(|p| p.exists())
        })
        .map(|p| p.to_string_lossy().into_owned())
        .unwrap_or_else(|| format!("{repo}/vendor/llama.cpp/build/bin/llama-server"));
    let model_dir = format!("{home}/Modelle");
    Defaults {
        home,
        repo,
        server_bin,
        model_dir,
        embed_url: EMBED_URL.into(),
        embed_file: "nomic-embed-text-v1.5.Q5_K_M.gguf".into(),
        pgrn_buffered_env: std::env::var("PGRN_BUFFERED").ok(),
    }
}

/// `--cache-ram` in MiB by total RAM (tiers = the context ceilings in app.js computeReco).
/// Measured (bench/RESULTS.md E1/E2/E7, Groot f16 KV ≈ 28.6 KiB/token): a 37.4k-token agent state
/// is 1,046 MiB, a 28.4k one 869 MiB, and the side request's own state (a title, 77 tokens, plus
/// the recurrent state) needs > 155 MiB more. >= 32 GB: 2048 holds the 40k context + a title
/// (follow-up after a title 1.4 s). 20–32 GB (context ceiling 32k): 1024 lost the 28.4k context
/// to the title (next turn 87.7 s), 1536 kept it (1.4 s, +125 MB peak RSS). < 20 GB (ceiling 16k,
/// ~460 MiB state): 1024. app.js computeReco counts the same sizes (promptCacheGb).
fn prompt_cache_mib(total_gib: Option<f64>) -> u32 {
    match total_gib {
        Some(g) if g >= 32.0 => 2048,
        Some(g) if g >= 20.0 => 1536,
        _ => 1024,
    }
}

// ------------------------------------------------------------ kilo patch ----

#[derive(Deserialize)]
struct KiloConfig {
    home: String,
    base_url: String,
    model: String, // bare model id, e.g. "slipstream"
    api_key: String,
    /// The context size the server actually runs with (llama-server --ctx-size / remote n_ctx).
    ctx: u32,
    /// Output limit for the editor; 0 / missing = derived from `ctx` (editor_output_limit).
    #[serde(default)]
    max_out: u32,
    #[serde(default)]
    target: String, // "kilo" (default) or "opencode" - same provider schema, different path
}

/// Request timeouts for the editor's provider entry (ms). Schema: `provider.<id>.options`
/// `timeout` / `headerTimeout` / `chunkTimeout` in https://opencode.ai/config.json and
/// https://app.kilo.ai/config.json (checked 2026-11-29). llama-server sends the response headers
/// only with the first result, so `headerTimeout` (default 300 s) covers the whole prompt read:
/// a cold ~40k-token agent prompt takes ~2–2.5 min on a 36 GB M3 Pro and longer on 16 GB Macs.
/// `timeout` bounds the whole request (older OpenCode/Kilo builds default it to 300 s), so it
/// also has to cover the answer itself. bench/RESULTS.md "E7".
const EDITOR_TIMEOUTS_MS: [(&str, u64); 3] = [("timeout", 1_800_000), ("headerTimeout", 600_000), ("chunkTimeout", 600_000)];

/// Output tokens the editor may ask for. OpenCode/Kilo reserve `limit.output` out of
/// `limit.context` before they compact, so a large value compacts early and a small one cuts
/// file writes short: ctx / 5, 1024..=8192, in steps of 256 (40,960 → 8,192; 16,384 → 3,072).
/// An explicit request is kept but never more than half the context.
fn editor_output_limit(ctx: u32, requested: u32) -> u32 {
    if requested > 0 {
        return requested.min((ctx / 2).max(256));
    }
    ((ctx / 5).clamp(1024, 8192) / 256) * 256
}

/// The editor config file for `target` ("kilo" default, "opencode") under `home`.
fn editor_config_path(home: &str, target: &str) -> (String, String) {
    let (dir, fname) = match target {
        "opencode" => (format!("{home}/.config/opencode"), "opencode.json"),
        _ => (format!("{home}/.config/kilo"), "kilo.jsonc"),
    };
    let path = format!("{dir}/{fname}");
    (dir, path)
}

/// Write an editor config that carries this install's local token (security review M2):
/// a new temp file opened 0600 (`create_new`) in the same folder, fsync, rename over the old
/// file — never `fs::write` with the umask's 0644. A folder we create is 0700; an existing
/// folder keeps its mode (it is the editor's, not ours).
fn write_private_config(dir: &str, path: &str, contents: &str) -> std::io::Result<()> {
    use std::io::Write;
    use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
    if !std::path::Path::new(dir).exists() {
        std::fs::DirBuilder::new().recursive(true).mode(0o700).create(dir)?;
    }
    let tmp = format!("{path}.slipstream-tmp-{}", std::process::id());
    let _ = std::fs::remove_file(&tmp);
    let result = (|| {
        let mut f = OpenOptions::new().write(true).create_new(true).mode(0o600).open(&tmp)?;
        f.write_all(contents.as_bytes())?;
        f.sync_all()?;
        std::fs::rename(&tmp, path)
    })();
    if result.is_err() {
        let _ = std::fs::remove_file(&tmp);
    }
    result
}

/// Get `parent[key]` as a JSON object, replacing a non-object value (a broken entry) with {}.
fn obj_entry<'a>(parent: &'a mut Map<String, Value>, key: &str) -> &'a mut Map<String, Value> {
    let v = parent.entry(key.to_string()).or_insert_with(|| json!({}));
    if !v.is_object() {
        *v = json!({});
    }
    v.as_object_mut().unwrap()
}

/// Merge Slipstream's provider + model into an editor config (OpenCode / Kilo, same schema).
/// Only what the connection needs is set; every other key the user has stays as it is:
/// - `provider.peregrine`: npm package, base URL and this install's token (always — that is the
///   connection), timeouts only where the user has none, other providers untouched;
/// - `models.<id>.limit`: context = the server's real context, output = editor_output_limit
///   (always: a stale limit makes the editor overflow the server or compact too late);
/// - `model` = peregrine/<id> (the point of "Set up"); `small_model` (title, commit message) =
///   the same local model unless the user picked another one — Kilo otherwise sends titles to
///   its cloud gateway when signed in. A short side request does not evict the agent's context
///   (bench/RESULTS.md "E7"), so no second model or slot is needed.
/// - removes `experimental.codebase_search`, written by older Slipstream versions: neither
///   schema knows it and both forbid unknown `experimental` keys.
/// No `"permission"` is added (review M3: no shell auto-approval); the user's own stays.
fn merge_editor_config(root: &mut Value, cfg: &KiloConfig, api_key: &str) {
    if !root.is_object() {
        *root = json!({});
    }
    let obj = root.as_object_mut().unwrap();
    let schema = if cfg.target == "opencode" { "https://opencode.ai/config.json" } else { "https://app.kilo.ai/config.json" };
    // A `$schema` the user points elsewhere stays; ours (or a wrong one we wrote before) is set.
    let ours = |v: &Value| matches!(v.as_str(), None | Some("https://opencode.ai/config.json") | Some("https://app.kilo.ai/config.json"));
    if obj.get("$schema").map_or(true, ours) {
        obj.insert("$schema".into(), json!(schema));
    }
    let model_ref = format!("peregrine/{}", cfg.model);
    obj.insert("model".into(), json!(model_ref));
    let small_is_ours = match obj.get("small_model") {
        None | Some(Value::Null) => true,
        Some(v) => v.as_str().map_or(false, |s| s.starts_with("peregrine/")),
    };
    if small_is_ours {
        obj.insert("small_model".into(), json!(model_ref));
    }

    let entry = obj_entry(obj_entry(obj, "provider"), "peregrine");
    entry.insert("npm".into(), json!("@ai-sdk/openai-compatible"));
    entry.entry("name").or_insert_with(|| json!("Peregrine Local"));
    let opts = obj_entry(entry, "options");
    opts.insert("baseURL".into(), json!(cfg.base_url));
    opts.insert("apiKey".into(), json!(api_key));
    for (k, ms) in EDITOR_TIMEOUTS_MS {
        opts.entry(k).or_insert_with(|| json!(ms));
    }
    let model = obj_entry(obj_entry(entry, "models"), &cfg.model);
    model.entry("name").or_insert_with(|| json!("Slipstream (local SSD-streaming)"));
    model.insert("tool_call".into(), json!(true));
    let limit = obj_entry(model, "limit");
    limit.insert("context".into(), json!(cfg.ctx));
    limit.insert("output".into(), json!(editor_output_limit(cfg.ctx, cfg.max_out)));

    let drop_exp = match obj.get_mut("experimental").and_then(|e| e.as_object_mut()) {
        Some(e) => {
            e.remove("codebase_search");
            e.is_empty()
        }
        None => false,
    };
    if drop_exp {
        obj.remove("experimental");
    }
}

/// Patch an agent's global config in place (merge_editor_config). Kilo + OpenCode share this
/// schema; the user just restarts the editor afterwards - no export/import copy-paste.
/// A file that does not parse as a JSON object (e.g. a kilo.jsonc with // comments) is replaced
/// by a clean valid one.
#[tauri::command]
fn patch_kilo_config(cfg: KiloConfig) -> Result<String, String> {
    let (dir, path) = editor_config_path(&cfg.home, &cfg.target);
    let mut root: Value = std::fs::read_to_string(&path)
        .ok()
        .and_then(|s| serde_json::from_str::<Value>(&s).ok())
        .filter(|v| v.is_object())
        .unwrap_or_else(|| json!({}));
    // Always this install's local token (remote.rs "API key decision"): llama-server ignores
    // it, the forwarder requires it — the same config works locally and with another Mac.
    let api_key = remote::api_key().unwrap_or_else(|_| cfg.api_key.clone());
    merge_editor_config(&mut root, &cfg, &api_key);
    let out = serde_json::to_string_pretty(&root).map_err(|e| e.to_string())?;
    write_private_config(&dir, &path, &(out + "\n"))
        .map_err(|e| ui_err("write_error", &[], format!("Could not write {path}: {e}")))?;
    Ok(path)
}

/// After "Regenerate key": put the new key into every editor config Slipstream patched
/// before (provider `peregrine` present); other files and keys are left alone. Returns the
/// updated paths.
fn update_editor_keys(home: &str, key: &str) -> Vec<String> {
    let mut done = Vec::new();
    for target in ["kilo", "opencode"] {
        let (dir, path) = editor_config_path(home, target);
        let Some(mut root) = std::fs::read_to_string(&path).ok().and_then(|s| serde_json::from_str::<Value>(&s).ok())
        else {
            continue;
        };
        let Some(opts) = root.pointer_mut("/provider/peregrine/options").and_then(|o| o.as_object_mut()) else {
            continue;
        };
        opts.insert("apiKey".into(), json!(key));
        if let Ok(out) = serde_json::to_string_pretty(&root) {
            if write_private_config(&dir, &path, &(out + "\n")).is_ok() {
                done.push(path);
            }
        }
    }
    done
}

/// "Regenerate key" (Connect editor, review M2): a new local token, the forwarder restarted
/// with it (when this Mac uses another Mac), and the patched editor configs updated.
#[tauri::command]
async fn regenerate_api_key(home: String, rs: State<'_, remote::RemoteState>) -> Result<Value, String> {
    let key = rs.regenerate_key().await?;
    let patched = update_editor_keys(&home, &key);
    Ok(json!({ "key": key, "patched": patched }))
}

#[cfg(test)]
mod editor_patch_tests {
    use super::*;
    use std::os::unix::fs::PermissionsExt;

    fn cfg(home: &str, target: &str) -> KiloConfig {
        KiloConfig {
            home: home.into(),
            base_url: "http://127.0.0.1:8080/v1".into(),
            model: "slipstream".into(),
            api_key: "sk-local".into(),
            ctx: 40960,
            max_out: 4096,
            target: target.into(),
        }
    }

    /// Review M2/M3: the token-bearing configs are 0600 (also an existing 0644 file), no
    /// shell auto-approval is added, a user's own permission block survives, and a new key
    /// reaches every patched config.
    #[test]
    fn editor_configs_are_private_and_grant_no_shell() {
        let tmp = tempfile::tempdir().unwrap();
        let home = tmp.path().to_str().unwrap().to_string();
        std::env::set_var("SLIPSTREAM_P2P_DIR", tmp.path().join("p2p"));
        let mode = |p: &str| std::fs::metadata(p).unwrap().permissions().mode() & 0o777;
        // kilo: fresh file
        let k = patch_kilo_config(cfg(&home, "kilo")).unwrap();
        assert_eq!(mode(&k), 0o600);
        assert_eq!(mode(&format!("{home}/.config/kilo")), 0o700);
        let v: Value = serde_json::from_str(&std::fs::read_to_string(&k).unwrap()).unwrap();
        assert!(v.get("permission").is_none(), "no shell auto-approval by default: {v}");
        // opencode: existing 0644 file with the user's own permission block
        std::fs::create_dir_all(format!("{home}/.config/opencode")).unwrap();
        let o = format!("{home}/.config/opencode/opencode.json");
        std::fs::write(&o, r#"{"permission":{"bash":"ask","edit":"allow"},"mcp":{"x":1}}"#).unwrap();
        std::fs::set_permissions(&o, std::fs::Permissions::from_mode(0o644)).unwrap();
        patch_kilo_config(cfg(&home, "opencode")).unwrap();
        assert_eq!(mode(&o), 0o600);
        let v: Value = serde_json::from_str(&std::fs::read_to_string(&o).unwrap()).unwrap();
        assert_eq!(v["permission"], json!({"bash":"ask","edit":"allow"}));
        assert_eq!(v["mcp"], json!({"x":1}));
        let old = v["provider"]["peregrine"]["options"]["apiKey"].as_str().unwrap().to_string();
        assert_eq!(old.len(), 64);
        // regenerate → both configs carry the new key, still 0600
        let new = p2p_forward::regenerate_token(&tmp.path().join("p2p/local.token")).unwrap();
        let patched = update_editor_keys(&home, &new);
        assert_eq!(patched.len(), 2);
        for p in [&k, &o] {
            assert_eq!(mode(p), 0o600);
            let v: Value = serde_json::from_str(&std::fs::read_to_string(p).unwrap()).unwrap();
            assert_eq!(v["provider"]["peregrine"]["options"]["apiKey"], json!(new));
        }
        // no temp files left
        let names: Vec<_> = std::fs::read_dir(format!("{home}/.config/opencode")).unwrap().map(|e| e.unwrap().file_name()).collect();
        assert_eq!(names.len(), 1, "{names:?}");
        std::env::remove_var("SLIPSTREAM_P2P_DIR");
    }

    #[test]
    fn prompt_cache_holds_context_plus_side_request() {
        assert_eq!(prompt_cache_mib(Some(36.0)), 2048);
        assert_eq!(prompt_cache_mib(Some(24.0)), 1536, "E7: 1024 lost a 28.4k context to a title request");
        assert_eq!(prompt_cache_mib(Some(16.0)), 1024);
        assert_eq!(prompt_cache_mib(None), 1024);
    }

    #[test]
    fn output_limit_follows_the_context() {
        assert_eq!(editor_output_limit(40960, 0), 8192);
        assert_eq!(editor_output_limit(65536, 0), 8192);
        assert_eq!(editor_output_limit(32768, 0), 6400);
        assert_eq!(editor_output_limit(16384, 0), 3072);
        assert_eq!(editor_output_limit(4096, 0), 1024);
        assert_eq!(editor_output_limit(40960, 4096), 4096, "explicit request kept");
        assert_eq!(editor_output_limit(8192, 8192), 4096, "never more than half the context");
    }

    /// Profile hygiene: a fresh config gets timeouts >= 600 s, the server's context, a derived
    /// output limit and the local model as small_model; the schema matches the editor.
    #[test]
    fn fresh_config_has_timeouts_limits_and_local_small_model() {
        for target in ["kilo", "opencode"] {
            let mut v = json!({});
            merge_editor_config(&mut v, &cfg("/h", target), "tok");
            let o = &v["provider"]["peregrine"]["options"];
            assert_eq!(o["baseURL"], json!("http://127.0.0.1:8080/v1"));
            assert_eq!(o["apiKey"], json!("tok"));
            assert!(o["headerTimeout"].as_u64().unwrap() >= 600_000, "{v}");
            assert!(o["chunkTimeout"].as_u64().unwrap() >= 600_000, "{v}");
            assert!(o["timeout"].as_u64().unwrap() >= 600_000, "{v}");
            let m = &v["provider"]["peregrine"]["models"]["slipstream"];
            assert_eq!(m["limit"], json!({"context": 40960, "output": 4096}), "explicit max_out 4096 from cfg()");
            assert_eq!(m["tool_call"], json!(true));
            assert_eq!(v["model"], json!("peregrine/slipstream"));
            assert_eq!(v["small_model"], json!("peregrine/slipstream"));
            assert!(v.get("permission").is_none() && v.get("experimental").is_none(), "{v}");
            let schema = if target == "opencode" { "https://opencode.ai/config.json" } else { "https://app.kilo.ai/config.json" };
            assert_eq!(v["$schema"], json!(schema));
        }
        let mut auto = cfg("/h", "kilo");
        auto.max_out = 0;
        let mut v = json!({});
        merge_editor_config(&mut v, &auto, "tok");
        assert_eq!(v["provider"]["peregrine"]["models"]["slipstream"]["limit"]["output"], json!(8192));
    }

    /// Merge, don't overwrite: the user's other providers, own timeouts, own small_model,
    /// extra model entries/fields, permission, MCP and other experimental flags survive; a
    /// context change updates the limit; the invalid `experimental.codebase_search` that older
    /// Slipstream versions wrote is removed.
    #[test]
    fn merge_keeps_user_settings_and_updates_the_context() {
        let mut v = json!({
            "$schema": "https://example.com/my-schema.json",
            "model": "anthropic/claude",
            "small_model": "anthropic/haiku",
            "permission": {"bash": "ask"},
            "mcp": {"x": {"type": "local"}},
            "experimental": {"codebase_search": true, "todo": true},
            "provider": {
                "anthropic": {"options": {"apiKey": "user-key"}},
                "peregrine": {
                    "name": "My local Mac",
                    "options": {"baseURL": "http://old/v1", "apiKey": "old", "headerTimeout": 900000, "setCacheKey": true},
                    "models": {
                        "slipstream": {"name": "Mine", "limit": {"context": 1, "output": 1}, "temperature": true},
                        "other": {"name": "keep me"}
                    }
                }
            }
        });
        let mut c = cfg("/h", "opencode");
        c.ctx = 16384;
        c.max_out = 0;
        merge_editor_config(&mut v, &c, "tok");
        assert_eq!(v["$schema"], json!("https://example.com/my-schema.json"));
        assert_eq!(v["model"], json!("peregrine/slipstream"));
        assert_eq!(v["small_model"], json!("anthropic/haiku"), "user's small model kept");
        assert_eq!(v["permission"], json!({"bash": "ask"}));
        assert_eq!(v["mcp"], json!({"x": {"type": "local"}}));
        assert_eq!(v["experimental"], json!({"todo": true}));
        assert_eq!(v["provider"]["anthropic"], json!({"options": {"apiKey": "user-key"}}));
        let p = &v["provider"]["peregrine"];
        assert_eq!(p["name"], json!("My local Mac"));
        assert_eq!(p["options"]["baseURL"], json!("http://127.0.0.1:8080/v1"));
        assert_eq!(p["options"]["apiKey"], json!("tok"));
        assert_eq!(p["options"]["headerTimeout"], json!(900000), "user timeout kept");
        assert_eq!(p["options"]["chunkTimeout"], json!(600000));
        assert_eq!(p["options"]["setCacheKey"], json!(true));
        assert_eq!(p["models"]["other"], json!({"name": "keep me"}));
        let m = &p["models"]["slipstream"];
        assert_eq!(m["name"], json!("Mine"));
        assert_eq!(m["temperature"], json!(true));
        assert_eq!(m["limit"], json!({"context": 16384, "output": 3072}));
        // re-patch for a larger context (local ctx change / another Mac): only the limit moves
        c.ctx = 65536;
        merge_editor_config(&mut v, &c, "tok");
        assert_eq!(v["provider"]["peregrine"]["models"]["slipstream"]["limit"], json!({"context": 65536, "output": 8192}));
        assert_eq!(v["provider"]["peregrine"]["options"]["headerTimeout"], json!(900000));
        // only codebase_search in experimental -> the empty object goes too; a small_model that
        // points at an older peregrine id follows the new id
        let mut w = json!({"experimental": {"codebase_search": true}, "small_model": "peregrine/old"});
        merge_editor_config(&mut w, &cfg("/h", "kilo"), "tok");
        assert!(w.get("experimental").is_none(), "{w}");
        assert_eq!(w["small_model"], json!("peregrine/slipstream"));
    }
}

#[cfg(test)]
mod editor_patch_qualification {
    /// v0.6 single-Mac qualification helper (bench/forward/run_v06_qual.sh), ignored by default:
    /// runs the real Connect-editor patch into `$SLIPSTREAM_QUAL_HOME` with the data dir from
    /// `SLIPSTREAM_P2P_DIR` (the MacBook role) and the base URL from `SLIPSTREAM_QUAL_BASE_URL`.
    /// The harness then checks that the written apiKey equals `<p2p dir>/local.token` and runs
    /// qualify_openai_stream.py through the forwarder with that key.
    #[test]
    #[ignore]
    fn qual_patch_writes_the_local_token() {
        let home = std::env::var("SLIPSTREAM_QUAL_HOME").expect("SLIPSTREAM_QUAL_HOME");
        let base_url = std::env::var("SLIPSTREAM_QUAL_BASE_URL").expect("SLIPSTREAM_QUAL_BASE_URL");
        assert!(std::env::var_os("SLIPSTREAM_P2P_DIR").is_some(), "SLIPSTREAM_P2P_DIR must point at the MacBook data dir");
        for target in ["kilo", "opencode"] {
            let path = super::patch_kilo_config(super::KiloConfig {
                home: home.clone(),
                base_url: base_url.clone(),
                model: "slipstream".into(),
                api_key: "not-the-token".into(),
                ctx: 40960,
                max_out: 8192,
                target: target.into(),
            })
            .unwrap();
            let v: serde_json::Value = serde_json::from_str(&std::fs::read_to_string(&path).unwrap()).unwrap();
            let key = v["provider"]["peregrine"]["options"]["apiKey"].as_str().unwrap().to_string();
            assert_eq!(key, crate::remote::api_key().unwrap(), "{target}: the patch must write this install's local token");
            println!("patched {path}");
        }
    }
}

/// "Your Macs" is experimental (v0.6): the tab's "Report on GitHub" button opens the issues
/// page in the default browser. Fixed URL, no argument from the window.
const FEEDBACK_URL: &str = "https://github.com/Schero94/slipstream/issues";

#[tauri::command]
fn open_feedback_page() -> Result<(), String> {
    // `open` hands the URL to the browser and returns at once; waiting reaps the child.
    Command::new("/usr/bin/open").arg(FEEDBACK_URL).status().map(|_| ()).map_err(|e| e.to_string())
}

/// Show + focus the main window (used by the tray "open" item and left-click).
fn show_main(app: &tauri::AppHandle) {
    if let Some(win) = app.get_webview_window("main") {
        let _ = win.show();
        let _ = win.unminimize();
        let _ = win.set_focus();
    }
}

/// The big Mac's model lifecycle for paired Macs (remote.rs `AppModel`).
struct TauriModel(tauri::AppHandle);

impl remote::AppModel for TauriModel {
    fn server_pid(&self) -> Option<u32> {
        let state = self.0.state::<AppState>();
        if !alive(&state.server) {
            return None;
        }
        let guard = state.server.lock().ok()?;
        guard.as_ref().map(|c| c.id())
    }
    fn running(&self) -> bool {
        let state = self.0.state::<AppState>();
        alive(&state.server) || (!remote::using() && port_alive(SERVER_PORT))
    }
    fn start(&self) -> Result<String, String> {
        let state = self.0.state::<AppState>();
        let cfg = last_cfg(&state).ok_or_else(|| {
            ui_err("no_last_config", &[], "The model was never started on this Mac; start it here once first.")
        })?;
        start_server_impl(&self.0, cfg, &state, true)
    }
    fn stop(&self) {
        stop_server_impl(&self.0.state::<AppState>());
    }
}

fn main() {
    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .manage(AppState::default())
        .manage(p2p::P2pState::default())
        .manage(remote::RemoteState::from_env())
        .invoke_handler(tauri::generate_handler![
            start_server, stop_server, is_running, server_state, read_log, system_stats,
            model_status, path_is_dir, list_ext_model_bases, remote_size, start_download, cancel_download,
            start_convert, cancel_convert, discard_convert, convert_progress, tail_file, patch_kilo_config, defaults,
            start_embedder, stop_embedder, install_qdrant, start_qdrant, stop_qdrant, index_status,
            live_stats, clear_stats, runtime_preflight, inspect_storage, mlx_capability, mlx_runtime_status, install_mlx_runtime,
            read_file_data_url,
            // Slipstream P2P (UI gate: localStorage `slipstream.p2p`; Cluster tab)
            p2p::p2p_status, p2p::p2p_start, p2p::p2p_stop, p2p::p2p_send_test_job,
            p2p::p2p_chat, p2p::p2p_peers, p2p::p2p_recent_peers, p2p::p2p_credits,
            // Your Macs (v0.6): use another Mac / share this one (remote.rs)
            remote::remote_status, remote::remote_share_start, remote::remote_share_stop,
            remote::remote_pair_code, remote::remote_pair_cancel, remote::remote_discover, remote::remote_pair,
            remote::remote_use, remote::remote_stop_using, remote::remote_trusted, remote::remote_revoke,
            remote::remote_start_model, remote::remote_stop_model, remote::remote_set_model_control,
            remote::remote_dismiss_removed, remote::remote_api_key, regenerate_api_key,
            remote::remote_set_battery_start,
            open_feedback_page
        ])
        .setup(|app| {
            app.manage(Live {
                serving: Mutex::new(servestats::Store::load()),
                system: Mutex::new(sysstats::SysSnapshot::default()),
                api_extras: Mutex::new(servestats::ApiExtras::default()),
                slots: Mutex::new(None),
            });
            tray::install(app)?;
            let rs = app.state::<remote::RemoteState>();
            rs.set_model(std::sync::Arc::new(TauriModel(app.handle().clone())));
            // Daily reuse: what the user turned on last time comes back without a click
            // (off the main thread: resuming may wait for the share to bind).
            let handle = app.handle().clone();
            std::thread::spawn(move || handle.state::<remote::RemoteState>().resume());
            Ok(())
        })
        .on_window_event(|window, event| {
            // Close = hide to tray (menubar app stays resident), not quit.
            if let tauri::WindowEvent::CloseRequested { api, .. } = event {
                let _ = window.hide();
                api.prevent_close();
            }
        })
        .run(tauri::generate_context!())
        .expect("error while running Peregrine Control");
}
