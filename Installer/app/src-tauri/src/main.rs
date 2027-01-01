#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod backdrop;
mod fetch;
mod gamepath;
mod gpu;
mod gpu_tables;
mod i18n;
mod ini;
mod install;
mod launch;
mod log;
mod logs;
mod manifest;
mod paths;
mod pkg;
mod renderscale;
mod settings;
mod shortcut;
mod srinput;
mod update;
mod verify;

use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;
use std::time::{Duration, Instant};

use serde_json::{json, Value};
use tauri::{AppHandle, Emitter, Manager, WebviewWindow};

pub struct AppState {
    settings: Mutex<settings::Settings>,
    busy: AtomicBool,
    cancel: AtomicBool,
    watch: AtomicBool,
    // 2027-01-01（issue #54）：在线更新替换 exe 后记录新 exe 路径，「立即重启」优先拉起它
    launch_exe: Mutex<Option<PathBuf>>,
}

fn send(app: &AppHandle, value: Value) {
    let _ = app.emit("msg", value.to_string());
}

fn snapshot(app: &AppHandle) -> settings::Settings {
    app.state::<AppState>()
        .settings
        .lock()
        .unwrap()
        .clone()
}

fn version_list(id: &str, settings: &settings::Settings) -> Vec<Value> {
    let current = pkg::chosen_dir(id, settings);
    pkg::versions_of(id)
        .iter()
        .map(|v| {
            json!({
                "dir": v.dir,
                "path": paths::to_display(&v.path),
                "componentDir": paths::to_display(&v.component_dir),
                "nested": v.nested,
                "current": v.dir.eq_ignore_ascii_case(&current),
            })
        })
        .collect()
}

fn post_state(app: &AppHandle) {
    let s = snapshot(app);
    let dlls = launch::dll_list();
    // 没选游戏目录就没有「已安装」可言：包内可能残留上次的 fps_config.json。
    let have_game = !s.game_dir.trim().is_empty()
        && gamepath::find_game_exe(std::path::Path::new(&s.game_dir)).is_some();
    let local_version = update::local_version();
    let installer_version = update::installer_version();
    let installer_outdated = update::installer_behind_package(&local_version, &installer_version);
    let components: Vec<Value> = pkg::CATALOG
        .iter()
        .map(|c| {
            json!({
                "id": c.id,
                "name": c.name,
                "note": c.note,
                "bytes": pkg::component_bytes(c.id, &s),
                "installed": have_game && pkg::is_enabled(&dlls, c.id, &s),
                "present": pkg::present(c.id, &s),
                "mandatory": c.mandatory,
            })
        })
        .collect();

    send(
        app,
        json!({
            "type": "state",
            "dir": s.game_dir,
            "fps": s.fps,
            "selected": pkg::with_mandatory(&s.selected),
            "components": components,
            "payloadAvailable": pkg::payload_available(),
            "payloadDir": paths::to_display(&paths::payload_dir()),
            "exeDir": paths::to_display(&paths::exe_dir()),
            "logPath": paths::to_display(&paths::log_file()),
            "unlocking": launch::running(),
            "build": env!("GFSR_BUILD_DATE"),
            "version": local_version,
            "installerVersion": installer_version,
            "installerOutdated": installer_outdated,
            "backdrop": s.backdrop,
            "opacity": s.opacity,
            "packageVersion": paths::package_version(),
            "bridgeDir": pkg::chosen_dir("bridge", &s),
            "optiDir": pkg::chosen_dir("opti", &s),
            "versions": {
                "bridge": version_list("bridge", &s),
                "opti": version_list("opti", &s),
            },
            "unlocker": launch::unlocker_settings(),
            "srInput": {
                "value": srinput::effective(&s),
                "available": srinput::ini_path(&s).is_some(),
            },
            "fgInput": {
                "value": srinput::effective_fg(&s),
                "available": srinput::ini_path(&s).is_some(),
            },
            "renderScale": renderscale::read(&s),
            "modsDir": s.mods_dir,
            "modsDefault": paths::to_display(&paths::payload_dir().join("TextureLoader\\Mods")),
            "textureIni": paths::to_display(&paths::payload_dir().join("TextureLoader\\TextureLoader.ini")),
            "custom": custom_entries(&s),
            "logs": logs::info(&s),
            "gpuVendor": gpu::vendor(),
            "suppressWarnings": s.suppress_warnings,
            "uiLang": s.ui_lang,
            "theme": s.theme,
            "desktopShortcut": s.desktop_shortcut,
            "unlockerDir": paths::to_display(&paths::unlocker_dir()),
            "shortcutName": shortcut::link_name(i18n::current() == "zh"),
        }),
    );
}

/// 自定义注入：只暴露路径、文件名、文件在不在与是否启用，注入链本身由 dll_list 负责。
fn custom_entries(s: &settings::Settings) -> Vec<Value> {
    s.custom_dlls
        .iter()
        .map(|raw| {
            let path = Path::new(raw);
            json!({
                "path": raw,
                "name": path.file_name().map(|n| n.to_string_lossy().to_string()).unwrap_or_else(|| raw.clone()),
                "present": path.is_file(),
                "on": s.custom_enabled(raw),
            })
        })
        .collect()
}

/// 把当前设置重新落到 ini 与 fps_config.json 上（加/删自定义注入后调用）。
fn reapply(app: &AppHandle) -> String {
    let s = snapshot(app);
    let Some(game_exe) = gamepath::find_game_exe(Path::new(&s.game_dir)) else {
        return "先选择游戏目录".to_string();
    };
    let selected = pkg::with_mandatory(&s.selected);
    let cancel = AtomicBool::new(false);
    install::apply(&game_exe, s.fps, &selected, &s, &cancel, |_| {}).error
}

/// DLSS 运行时的落点：桥和 OptiScaler 各自按自己的规则找文件，所以不止一处。
/// - 桥：`NgxBackend::resolve_feature_dirs()` 在 `<payload>/Bridge/../NVIDIA/DLSS` 里找
///   `nvngx_dlss.dll` —— 只装桥（`FbUpscaleBackend=ngx`，或 RTX 上的 `auto`）时这条就是唯一来源；
///   它同时也是「包内自带」的位置，所以排第一：先补齐它，后面的目标就能走「payload 里已有」。
/// - OptiScaler：`NvngxDlssPath = auto` 相对**组件目录**解析（放版本根层在嵌套布局下找不到）。
fn dlss_targets(s: &settings::Settings) -> Vec<PathBuf> {
    let mut targets = vec![paths::payload_dir()
        .join("NVIDIA")
        .join("DLSS")
        .join("nvngx_dlss.dll")];
    if s.selected.iter().any(|id| id == "opti") {
        // 2026-11-12：这里以前用版本目录（`dll_path_of(...).parent()`），而
        // `prepare_opti` 写的 `Libraries.OptiDllPath` 是 `component_dir` —— 嵌套布局
        // （0.10 起的 `OptiScaler_v0.10.0\OptiScaler\`）下两者差一层，放版本根层等于没放。
        if let Some(version) = pkg::resolve("opti", s) {
            let path = version.component_dir.join("nvngx_dlss.dll");
            if !targets.iter().any(|t| t == &path) {
                targets.push(path);
            }
        }
    }
    targets
}

/// 需要这份运行时的两种情况：勾了 OptiScaler（它自己的 DLSS 扩展），或只装桥但桥会走 NGX。
/// GTX 16 / A 卡（没被判定成 RTX）不部署 DLSS。
fn dlss_applicable(s: &settings::Settings) -> bool {
    gpu::has_rtx()
        && (s.selected.iter().any(|id| id == "opti")
            || s.selected.iter().any(|id| id == "bridge") && srinput::uses_ngx(s))
}

static XEFG_FETCHING: AtomicBool = AtomicBool::new(false);
static FG_FETCHING: AtomicBool = AtomicBool::new(false);

struct AtomicFlagGuard(&'static AtomicBool);

impl Drop for AtomicFlagGuard {
    fn drop(&mut self) {
        self.0.store(false, Ordering::SeqCst);
    }
}

/// 补齐失败时**弹窗**（不再只是一条 toast）：把目标路径一起给界面，用户能直接打开目录手放。
fn report_dlss_error(app: &AppHandle, target: &Path, reason: &str) {
    log::write(&format!("[dlss] 补齐失败: {reason}"));
    send(
        app,
        json!({
            "type": "dlssError",
            "message": reason,
            "target": paths::to_display(target),
        }),
    );
}

/// XeFG 补齐失败时弹窗，把 `Bridge\XeFG` 目标目录一起传给界面以便用户手动放置。
fn report_xefg_error(app: &AppHandle, target_dir: &Path, reason: &str) {
    log::write(&format!("[xefg] 补齐失败: {reason}"));
    send(
        app,
        json!({
            "type": "xefgError",
            "message": reason,
            "target": paths::to_display(target_dir),
        }),
    );
}

/// 帧生成选择 `xefg` 时自动补齐 `Bridge\XeFG` 所需的 `libxess_fg.dll` 与 `dlssg_to_xefg_intel_is_better.dll`。
fn ensure_xefg_runtime(app: &AppHandle, s: &settings::Settings) {
    if !srinput::uses_xefg(s) {
        return;
    }
    let Some(bridge) = pkg::resolve("bridge", s) else {
        return;
    };
    if !fetch::xefg_runtime_missing(&bridge.path) {
        return;
    }
    if XEFG_FETCHING
        .compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst)
        .is_err()
    {
        return;
    }
    let guard = AtomicFlagGuard(&XEFG_FETCHING);

    let mut opti_dirs: Vec<PathBuf> = Vec::new();
    let mut push_unique = |p: PathBuf| {
        if !opti_dirs.iter().any(|existing| existing == &p) {
            opti_dirs.push(p);
        }
    };
    if let Some(cur) = pkg::resolve("opti", s) {
        push_unique(cur.component_dir);
        push_unique(cur.path);
    }
    for ver in pkg::versions_of("opti") {
        push_unique(ver.component_dir);
        push_unique(ver.path);
    }

    let bridge_path = bridge.path;
    let app_handle = app.clone();
    std::thread::spawn(move || {
        let _guard = guard;
        let reporter = app_handle.clone();
        let report = move |text: &str| {
            if !srinput::uses_xefg(&snapshot(&reporter)) {
                return;
            }
            send(
                &reporter,
                json!({"type": "fetch", "id": "xefg", "status": "working", "message": text}),
            );
        };
        match fetch::fetch_xefg_runtime(&bridge_path, &opti_dirs, &report) {
            Ok(source) => {
                log::write(&format!("[xefg] 已补齐 XeFG 运行时（{source}）"));
                if !srinput::uses_xefg(&snapshot(&app_handle)) {
                    return;
                }
                let message = if i18n::current() == "zh" {
                    format!("已补齐 XeFG 帧生成组件（{source}）")
                } else {
                    format!("XeFG frame gen runtime installed ({source})")
                };
                send(
                    &app_handle,
                    json!({"type": "fetch", "id": "xefg", "status": "done", "message": message}),
                );
            }
            Err(err) => {
                if !srinput::uses_xefg(&snapshot(&app_handle)) {
                    log::write(&format!("[xefg] 补齐失败（当前已切离 XeFG，忽略弹窗）: {err}"));
                    return;
                }
                send(
                    &app_handle,
                    json!({"type": "fetch", "id": "xefg", "status": "error", "message": err.clone()}),
                );
                report_xefg_error(&app_handle, &fetch::xefg_active_dir(&bridge_path), &err);
            }
        }
    });
}

/// 开启帧生成时按实际后端自动补全运行时：
/// - `xefg`：补齐 `Bridge\XeFG` 运行时；
/// - `ngx` 或 RTX 上的 `auto`：补齐 NVNGX + Streamline（勾选 OptiScaler 时同步放置到其目录）；
/// - 其余（`off` / `native` / 非 RTX 的 `auto`）：无需下载外部帧生成运行时。
fn ensure_fg_runtime(app: &AppHandle, s: &settings::Settings) {
    if srinput::uses_xefg(s) {
        ensure_xefg_runtime(app, s);
        return;
    }
    if !srinput::needs_streamline_fg(s) {
        return;
    }
    let opti_dir = if s.selected.iter().any(|id| id == "opti") {
        pkg::resolve("opti", s).map(|v| v.component_dir)
    } else {
        None
    };
    if !fetch::fg_runtime_missing(opti_dir.as_deref()) {
        return;
    }
    if FG_FETCHING
        .compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst)
        .is_err()
    {
        return;
    }
    let guard = AtomicFlagGuard(&FG_FETCHING);
    let app_handle = app.clone();
    std::thread::spawn(move || {
        let _guard = guard;
        let reporter = app_handle.clone();
        let report = move |text: &str| {
            if !srinput::needs_streamline_fg(&snapshot(&reporter)) {
                return;
            }
            send(
                &reporter,
                json!({"type": "fetch", "id": "fg", "status": "working", "message": text}),
            );
        };
        match fetch::fetch_fg_runtime(opti_dir.as_deref(), &report) {
            Ok(source) => {
                log::write(&format!("[fg] 已补齐帧生成运行时（{source}）"));
                if !srinput::needs_streamline_fg(&snapshot(&app_handle)) {
                    return;
                }
                let message = if i18n::current() == "zh" {
                    format!("已补齐帧生成组件（{source}）")
                } else {
                    format!("Frame gen runtime installed ({source})")
                };
                send(
                    &app_handle,
                    json!({"type": "fetch", "id": "fg", "status": "done", "message": message}),
                );
            }
            Err(err) => {
                log::write(&format!("[fg] 补齐帧生成运行时失败: {err}"));
                if !srinput::needs_streamline_fg(&snapshot(&app_handle)) {
                    return;
                }
                send(
                    &app_handle,
                    json!({"type": "fetch", "id": "fg", "status": "error", "message": err}),
                );
            }
        }
    });
}

/// 已存在即跳过、payload 有就同步复制、都没有才联网补；多个落点逐个处理（下载只下一次）。
///
/// 五个时机共用这一个入口：**启动 / 保存 / 安装成功 / 切换 OptiScaler 版本 / 改超分输入类型**。
fn ensure_dlss(app: &AppHandle, s: &settings::Settings) {
    if !dlss_applicable(s) {
        return;
    }
    let pending: Vec<PathBuf> = dlss_targets(s)
        .into_iter()
        .filter(|target| !target.is_file())
        .collect();
    if pending.is_empty() {
        return;
    }
    let count = pending.len();

    if paths::payload_dir()
        .join("NVIDIA")
        .join("DLSS")
        .join("nvngx_dlss.dll")
        .is_file()
    {
        for target in pending {
            match fetch::install_bundled(&target) {
                Ok(()) => log::write(&format!(
                    "[dlss] 已从 payload 补齐 nvngx_dlss.dll -> {}",
                    paths::to_display(&target)
                )),
                Err(err) => {
                    report_dlss_error(app, &target, &format!("复制失败：{err}"));
                    return;
                }
            }
        }
        let message = if i18n::current() == "zh" {
            "已补齐 NVIDIA DLSS 组件（payload 里已有）".to_string()
        } else {
            "NVIDIA DLSS runtime installed (bundled)".to_string()
        };
        send(
            app,
            json!({"type": "fetch", "id": "dlss", "status": "done", "message": message}),
        );
        return;
    }

    // 包内没有（GitHub 发布包常态）：后台联网补齐，失败必须让用户看见。
    let app_handle = app.clone();
    std::thread::spawn(move || {
        let reporter = app_handle.clone();
        let report = move |text: &str| {
            send(
                &reporter,
                json!({"type": "fetch", "id": "dlss", "status": "working", "message": text}),
            );
        };
        let mut source = String::new();
        for target in pending {
            match fetch::fetch_dlss(&target, &report) {
                Ok(from) => source = from,
                Err(err) => {
                    report_dlss_error(&app_handle, &target, &format!("下载失败：{err}"));
                    return;
                }
            }
        }
        log::write(&format!(
            "[dlss] 已补齐 nvngx_dlss.dll（{source}）到 {count} 个位置"
        ));
        let message = if i18n::current() == "zh" {
            format!("已补齐 NVIDIA DLSS 组件（{source}）")
        } else {
            format!("NVIDIA DLSS runtime installed ({source})")
        };
        send(
            &app_handle,
            json!({"type": "fetch", "id": "dlss", "status": "done", "message": message}),
        );
    });
}

/// 首次装 OptiScaler 且显卡属于「官方 FSR4 要新驱动」的两类平台（RDNA2 独显 / RDNA3.5 核显）：
/// 提示把 Adrenalin 更新到 26.10.1+。每台机器只弹一次，记在 settings.json 的
/// `fsr4DriverNoticeShown`，不跟 N 卡的「不再提醒」混在一起。
fn maybe_notice_fsr4_driver(app: &AppHandle, selected: &[String]) {
    if !selected.iter().any(|id| id == "opti") || !gpu::needs_fsr4_driver_notice() {
        return;
    }
    let st = app.state::<AppState>();
    let (settings_now, name, platform) = {
        let mut guard = st.settings.lock().unwrap();
        if guard.fsr4_driver_notice_shown {
            return;
        }
        guard.fsr4_driver_notice_shown = true;
        let info = gpu::info();
        (guard.clone(), info.name.clone(), info.platform.id())
    };
    settings::save(&settings_now);
    log::write(&format!(
        "[notice] 首次安装 OptiScaler：提示升级驱动（platform={platform}, gpu={name}）"
    ));
    send(
        app,
        json!({
            "type": "fsr4DriverNotice",
            "gpu": name,
            "platform": platform,
            "minDriver": "26.10.1",
        }),
    );
}

fn take_selection(msg: &Value) -> Vec<String> {    let ids: Vec<String> = msg["selected"]
        .as_array()
        .map(|list| {
            list.iter()
                .filter_map(|v| v.as_str().map(str::to_string))
                .collect()
        })
        .unwrap_or_default();
    pkg::with_mandatory(&ids)
}

fn on_save(app: &AppHandle, msg: &Value) {
    let dir = msg["dir"].as_str().unwrap_or_default().to_string();
    let fps = msg["fps"].as_i64().unwrap_or(240) as i32;
    let selected = take_selection(msg);

    let st = app.state::<AppState>();
    let (previous_dlls, settings_now) = {
        let mut guard = st.settings.lock().unwrap();
        let previous = launch::dll_list();
        if !dir.is_empty() {
            guard.game_dir = dir;
        }
        guard.fps = fps.clamp(10, 1000);
        guard.selected = selected.clone();
        (previous, guard.clone())
    };
    let ok = settings::save(&settings_now);

    // 保存 = 重写注入链。取消勾选只是把它从 DllList 里去掉，文件全部留在 payload。
    let mut removed: Vec<String> = Vec::new();
    let mut failed: Vec<Value> = Vec::new();
    let game_dir = PathBuf::from(&settings_now.game_dir);
    match gamepath::find_game_exe(&game_dir) {
        Some(game_exe) => {
            st.cancel.store(false, Ordering::SeqCst);
            let outcome =
                install::apply(&game_exe, settings_now.fps, &selected, &settings_now, &st.cancel, |_| {});
            if outcome.ok {
                let now_dlls = launch::dll_list();
                for component in pkg::CATALOG {
                    if component.id == "fpsun" {
                        continue;
                    }
                    if pkg::is_enabled(&previous_dlls, component.id, &settings_now)
                        && !pkg::is_enabled(&now_dlls, component.id, &settings_now)
                    {
                        log::write(&format!("已从注入链移除: {}", component.id));
                        removed.push(component.id.to_string());
                    }
                }
            } else if !outcome.error.is_empty() {
                failed.push(json!({ "id": outcome.failed_component, "errors": [outcome.error] }));
            }
        }
        None if !settings_now.game_dir.is_empty() => {
            failed.push(json!({ "id": "fpsun", "errors": ["游戏目录里找不到 YuanShen.exe"] }));
        }
        None => {}
    }


    // 勾了 OptiScaler + RTX 卡：把 nvngx_dlss.dll 补进组件目录；帧生成开启时同步补齐对应运行时（后台线程，不挡界面）。
    ensure_dlss(app, &settings_now);
    ensure_fg_runtime(app, &settings_now);

    // 先刷新状态（行里的「已安装 / 未选择」跟着变），再发 saved，底栏提示才不会被覆盖。
    post_state(app);
    send(
        app,
        json!({ "type": "saved", "ok": ok, "removed": removed, "failed": failed }),
    );
}

/// 「插件恢复默认设置」：用 default_config 里的基线覆盖各组件的 ini，再把托管键与注入链写一遍。
fn on_restore_defaults(app: &AppHandle) {
    let st = app.state::<AppState>();
    if st.busy.load(Ordering::SeqCst) {
        send(
            app,
            json!({ "type": "restored", "ok": false, "error": "正在写入，稍后再试" }),
        );
        return;
    }
    let settings_now = {
        let guard = st.settings.lock().unwrap();
        guard.clone()
    };
    let selected = pkg::with_mandatory(&settings_now.selected);
    let game_dir = PathBuf::from(&settings_now.game_dir);
    let game_exe = gamepath::find_game_exe(&game_dir);

    let mut files: Vec<String> = Vec::new();
    let mut error = String::new();
    match install::restore_defaults(game_exe.as_deref(), &selected, &settings_now) {
        Ok(restored) => files = restored,
        Err(message) => error = message,
    }
    if error.is_empty() {
        // 基线里的 ini 不含本机路径，写完基线必须再补一遍托管键和注入链。
        if let Some(exe) = game_exe.as_deref() {
            st.cancel.store(false, Ordering::SeqCst);
            let outcome = install::apply(
                exe,
                settings_now.fps,
                &selected,
                &settings_now,
                &st.cancel,
                |_| {},
            );
            if !outcome.ok {
                error = outcome.error;
            }
        }
    }
    if error.is_empty() {
        let st = app.state::<AppState>();
        {
            let mut guard = st.settings.lock().unwrap();
            if !guard.mods_dir.is_empty() {
                guard.mods_dir.clear();
                let cleared = guard.clone();
                drop(guard);
                settings::save(&cleared);
            }
        }
    }

    post_state(app);
    send(
        app,
        json!({ "type": "restored", "ok": error.is_empty(), "files": files, "error": error }),
    );
    if error.is_empty() {
        // 先让前端同步恢复后的最新后端状态，再按最新配置补齐 DLSS / 帧生成运行时。
        let refreshed = snapshot(app);
        ensure_dlss(app, &refreshed);
        ensure_fg_runtime(app, &refreshed);
    }
}

fn on_install(app: &AppHandle, msg: &Value) {
    let st = app.state::<AppState>();
    if st.busy.swap(true, Ordering::SeqCst) {
        send(app, json!({ "type": "error", "message": "已有安装任务在进行" }));
        return;
    }

    let dir = msg["dir"].as_str().unwrap_or_default().to_string();
    let fps = msg["fps"].as_i64().unwrap_or(240) as i32;
    let selected = take_selection(msg);

    let settings_now = {
        let mut guard = st.settings.lock().unwrap();
        if !dir.is_empty() {
            guard.game_dir = dir;
        }
        guard.fps = fps.clamp(10, 1000);
        guard.selected = selected.clone();
        guard.clone()
    };
    settings::save(&settings_now);

    let game_dir = PathBuf::from(&settings_now.game_dir);
    let Some(game_exe) = gamepath::find_game_exe(&game_dir) else {
        st.busy.store(false, Ordering::SeqCst);
        send(
            app,
            json!({ "type": "installed", "ok": false, "error": "请先选择原神安装目录" }),
        );
        return;
    };
    if !pkg::payload_available() {
        st.busy.store(false, Ordering::SeqCst);
        send(
            app,
            json!({ "type": "installed", "ok": false, "error": "安装器缺少组件文件（payload 目录）" }),
        );
        return;
    }

    let missing = pkg::missing_files(&selected, &settings_now);
    if !missing.is_empty() {
        st.busy.store(false, Ordering::SeqCst);
        let mut ids: Vec<String> = Vec::new();
        for entry in &missing {
            let id = entry.split(':').next().unwrap_or(entry).trim().to_string();
            if !ids.contains(&id) {
                ids.push(id);
            }
        }
        send(
            app,
            json!({
                "type": "installed",
                "ok": false,
                "error": format!("缺少 {} 个组件文件，可在组件右侧点「下载」联网补齐", missing.len()),
                "missing": ids,
            }),
        );
        return;
    }

    let fps_now = settings_now.fps;
    let settings_for_thread = settings_now.clone();
    let app_handle = app.clone();
    std::thread::spawn(move || {
        let st = app_handle.state::<AppState>();
        st.cancel.store(false, Ordering::SeqCst);
        let mut last = Instant::now();
        let outcome = install::apply(
            &game_exe,
            fps_now,
            &selected,
            &settings_for_thread,
            &st.cancel,
            |p| {
            let is_final = p.index == p.total;
            if !is_final && last.elapsed() < Duration::from_millis(60) {
                return;
            }
            last = Instant::now();
            send(
                &app_handle,
                json!({
                    "type": "progress",
                    "index": p.index,
                    "total": p.total,
                    "component": p.component,
                    "label": p.label,
                }),
            );
        });

        send(
            &app_handle,
            json!({
                "type": "installed",
                "ok": outcome.ok,
                "cancelled": outcome.cancelled,
                "error": outcome.error,
                "failedComponent": outcome.failed_component,
                "installed": launch::enabled_flags(&launch::dll_list(), &settings_for_thread),
            }),
        );
        if outcome.ok && !outcome.cancelled {
            ensure_shortcut(&settings_for_thread);
            ensure_dlss(&app_handle, &settings_for_thread);
            ensure_fg_runtime(&app_handle, &settings_for_thread);
            // 提示放最后：先把「已安装」推给界面，弹窗再来。
            maybe_notice_fsr4_driver(&app_handle, &selected);
        }
        st.busy.store(false, Ordering::SeqCst);
    });
}

fn on_fetch_component(app: &AppHandle, msg: &Value) {
    let id = msg["id"].as_str().unwrap_or_default().to_string();
    if pkg::find(&id).is_none() {
        return;
    }
    let st = app.state::<AppState>();
    if st.busy.swap(true, Ordering::SeqCst) {
        send(
            app,
            json!({ "type": "fetch", "id": id, "status": "error", "message": "正在写入组件，稍后再试" }),
        );
        return;
    }
    let settings_now = st
        .settings
        .lock()
        .map(|s| s.clone())
        .unwrap_or_else(|e| e.into_inner().clone());
    send(
        app,
        json!({ "type": "fetch", "id": id, "status": "start", "message": "准备下载…" }),
    );

    let app_handle = app.clone();
    let thread_id = id.clone();
    std::thread::spawn(move || {
        let report = |text: &str| {
            send(
                &app_handle,
                json!({ "type": "fetch", "id": thread_id, "status": "working", "message": text }),
            );
        };
        let result = fetch::fetch_component(&thread_id, &settings_now, &report);
        match result {
            Ok(copied) => {
                log::write(&format!("已补齐组件 {thread_id}: {} 个文件", copied.len()));
                post_state(&app_handle);
                send(
                    &app_handle,
                    json!({
                        "type": "fetch",
                        "id": thread_id,
                        "status": "done",
                        "count": copied.len(),
                    }),
                );
            }
            Err(error) => {
                log::write(&format!("[fetch] {thread_id} 失败: {error}"));
                send(
                    &app_handle,
                    json!({ "type": "fetch", "id": thread_id, "status": "error", "message": error }),
                );
            }
        }
        app_handle
            .state::<AppState>()
            .busy
            .store(false, Ordering::SeqCst);
    });
}

fn on_launch(app: &AppHandle, msg: &Value) {
    let dir = msg["dir"].as_str().unwrap_or_default().to_string();
    let fps = msg["fps"].as_i64().unwrap_or(240) as i32;
    let selected = take_selection(msg);

    let settings_now = {
        let st = app.state::<AppState>();
        let mut guard = st.settings.lock().unwrap();
        if !dir.is_empty() {
            guard.game_dir = dir;
        }
        guard.fps = fps.clamp(10, 1000);
        guard.selected = selected.clone();
        guard.clone()
    };
    settings::save(&settings_now);

    let game_dir = PathBuf::from(&settings_now.game_dir);
    let Some(game_exe) = gamepath::find_game_exe(&game_dir) else {
        send(
            app,
            json!({ "type": "unlock", "status": "error", "message": "请先选择原神安装目录" }),
        );
        return;
    };

    send(
        app,
        json!({ "type": "unlock", "status": "launching", "message": "正在启动解帧工具" }),
    );

    let dlls = pkg::dll_list(&selected, &settings_now);
    if let Err(error) =
        launch::ensure_tool().and_then(|_| launch::write_config(&game_exe, settings_now.fps, &dlls))
    {
        send(
            app,
            json!({ "type": "unlock", "status": "error", "message": error }),
        );
        return;
    }

    match launch::launch() {
        Ok(_) => send(
            app,
            json!({ "type": "unlock", "status": "started", "message": "解帧工具已启动 · 游戏马上打开" }),
        ),
        Err(error) => {
            send(
                app,
                json!({ "type": "unlock", "status": "error", "message": error }),
            );
            return;
        }
    }

    // 工具自己拉起游戏并随游戏退出；这里只把「退出」回报给界面。
    let st = app.state::<AppState>();
    st.watch.store(false, Ordering::SeqCst);
    let app_handle = app.clone();
    std::thread::spawn(move || {
        let st = app_handle.state::<AppState>();
        while !st.watch.load(Ordering::SeqCst) && launch::running() {
            std::thread::sleep(Duration::from_millis(400));
        }
        if st.watch.load(Ordering::SeqCst) {
            return;
        }
        launch::clear();
        send(
            &app_handle,
            json!({ "type": "unlock", "status": "exited", "message": "解帧工具已退出" }),
        );
        post_state(&app_handle);
    });
}

/// 切换 Bridge / OptiScaler 的版本目录：改设置 → 重写该版本的 ini →
/// 重写注入链（有游戏目录时）。
fn on_switch_version(app: &AppHandle, msg: &Value) {
    let component = msg["component"].as_str().unwrap_or_default().to_string();
    let dir = msg["dir"].as_str().unwrap_or_default().to_string();
    if !pkg::is_versioned(&component) || dir.is_empty() {
        send(
            app,
            json!({ "type": "switched", "ok": false, "error": "未知的组件" }),
        );
        return;
    }
    let available = pkg::versions_of(&component);
    let Some(version) = available.iter().find(|v| v.dir.eq_ignore_ascii_case(&dir)) else {
        send(
            app,
            json!({ "type": "switched", "ok": false, "error": format!("payload 里没有 {dir}") }),
        );
        return;
    };
    let chosen = version.dir.clone();

    let settings_now = {
        let st = app.state::<AppState>();
        let mut guard = st.settings.lock().unwrap();
        if component == "bridge" {
            guard.bridge_dir = chosen.clone();
        } else {
            guard.opti_dir = chosen.clone();
        }
        guard.clone()
    };
    settings::save(&settings_now);
    log::write(&format!("切换版本: {component} -> {chosen}"));

    // 第一次见到这版就把它的 ini 留一份当出厂基线（已存在则不动）。
    let _ = install::snapshot_baseline(&component, &settings_now);

    // 只写**被切换的那一个**组件：其他插件的 ini 一概不动。
    let selected = pkg::with_mandatory(&settings_now.selected);
    let mut error = String::new();
    if let Err(message) = install::prepare_component_ini(&component, &settings_now) {
        log::write(&format!("[switch] {component}: {message}"));
        error = message;
    }
    if error.is_empty() && pkg::payload_available() {
        // 注入链里的绝对路径跟着版本目录换了：只改 DllList（不动 FPSTarget / UseHDR）。
        let dlls = pkg::dll_list(&selected, &settings_now);
        if let Err(message) = launch::repair_paths(None, Some(&dlls)) {
            log::write(&format!("[switch] 注入链: {message}"));
            error = message;
        }
    }
    if error.is_empty() {
        // 换到新版本目录后，那个目录可能还没有 DLSS / 帧生成运行时。
        ensure_dlss(app, &settings_now);
        ensure_fg_runtime(app, &settings_now);
    }

    post_state(app);
    send(
        app,
        json!({
            "type": "switched",
            "component": component,
            "dir": chosen,
            "ok": error.is_empty(),
            "error": error,
        }),
    );
}

/// 主页「超分输入类型」：改**已安装那份** `Dx11FsrBridge.ini` 的 `FbUpscale` / `FbUpscaleBackend`。
/// 规则跟随桥（off / auto / native / ngx），写成功后再补一次 DLSS 与（`FG=auto` 联动的）帧生成运行时。
fn on_sr_input(app: &AppHandle, msg: &Value) {
    let value = msg["value"].as_str().unwrap_or_default().to_string();
    let s = snapshot(app);
    match srinput::write(&s, &value) {
        Ok(()) => {
            log::write(&format!("[bridge] 超分输入类型 -> {value}"));
            post_state(app);
            ensure_dlss(app, &s);
            ensure_fg_runtime(app, &s);
        }
        Err(err) => {
            log::write(&format!("[bridge] 写 FbUpscale/FbUpscaleBackend 失败: {err}"));
            post_state(app);
            send(app, json!({ "type": "error", "message": err }));
        }
    }
}

/// 主页「帧生成」：改**已安装那份** `Dx11FsrBridge.ini` 的 `FbFrameGen` / `FbFrameGenBackend`。
/// 规则跟随桥（off / auto / native / ngx / xefg），默认 off。
fn on_fg_input(app: &AppHandle, msg: &Value) {
    let value = msg["value"].as_str().unwrap_or_default().to_string();
    let s = snapshot(app);
    match srinput::write_fg(&s, &value) {
        Ok(()) => {
            log::write(&format!("[bridge] 帧生成输入类型 -> {value}"));
            post_state(app);
            ensure_dlss(app, &s);
            ensure_fg_runtime(app, &s);
        }
        Err(err) => {
            log::write(&format!("[bridge] 写 FbFrameGen/FbFrameGenBackend 失败: {err}"));
            post_state(app);
            send(app, json!({ "type": "error", "message": err }));
        }
    }
}

/// 「插件配置 → 渲染精度档位」：改**已安装那份** `Dx11FsrBridge.ini` 的
/// `RenderScaleMenu` / `RenderScaleCapUnlock` / `RenderScaleScales`。
fn on_render_scale(app: &AppHandle, msg: &Value) {
    let s = snapshot(app);
    let mut messages: Vec<String> = Vec::new();
    let mut result: Result<(), String> = Ok(());

    if msg["reset"].as_bool() == Some(true) {
        result = renderscale::write_scales(&s, &renderscale::DEFAULT_SCALES);
        messages.push("恢复默认渲染精度档位".to_string());
    } else {
        if let Some(v) = msg.get("menuEnabled").and_then(|v| v.as_bool()) {
            result = renderscale::write_menu_enabled(&s, v);
            messages.push(format!("RenderScaleMenu={}", if v { 1 } else { 0 }));
        }
        if result.is_ok() {
            if let Some(v) = msg.get("capUnlock").and_then(|v| v.as_bool()) {
                result = renderscale::write_cap_unlock(&s, v);
                messages.push(format!("RenderScaleCapUnlock={}", if v { 1 } else { 0 }));
            }
        }
        if result.is_ok() {
            if let Some(arr) = msg.get("scales").and_then(|v| v.as_array()) {
                if arr.len() != 9 {
                    result = Err(format!("需要恰好 9 档，实际 {} 档", arr.len()));
                } else {
                    let mut scales = [0.0f32; 9];
                    for (idx, item) in arr.iter().enumerate() {
                        let parsed = item
                            .as_f64()
                            .or_else(|| item.as_str().and_then(|t| t.trim().parse::<f64>().ok()))
                            .ok_or_else(|| format!("第 {} 档不是数字", idx + 1));
                        match parsed {
                            Ok(value) => {
                                let value = value as f32;
                                if !value.is_finite()
                                    || value < renderscale::MIN_SCALE
                                    || value > renderscale::MAX_SCALE
                                {
                                    result = Err(format!(
                                        "第 {} 档 {} 超出范围 {}–{}",
                                        idx + 1,
                                        value,
                                        renderscale::MIN_SCALE,
                                        renderscale::MAX_SCALE
                                    ));
                                    break;
                                }
                                scales[idx] = value;
                            }
                            Err(err) => {
                                result = Err(err);
                                break;
                            }
                        }
                    }
                    if result.is_ok() {
                        result = renderscale::write_scales(&s, &scales);
                        messages.push(format!("RenderScaleScales={}", renderscale::format_scales(&scales)));
                    }
                }
            }
        }
    }

    match &result {
        Ok(()) => {
            let summary = messages.join(" / ");
            log::write(&format!("[bridge] 渲染精度配置 -> {summary}"));
            post_state(app);
            send(
                app,
                json!({ "type": "renderScaleSaved", "ok": true }),
            );
        }
        Err(err) => {
            log::write(&format!("[bridge] 写渲染精度配置失败: {err}"));
            send(
                app,
                json!({ "type": "renderScaleSaved", "ok": false, "error": err }),
            );
        }
    }
}

/// 解帧工具选项（fps_config.json 里除 GamePath/FPSTarget/DllList/UseHDR 之外的键）。
fn on_unlocker_config(app: &AppHandle, msg: &Value) {
    let patch = msg.get("patch").cloned().unwrap_or_else(|| json!({}));
    match launch::patch_config(&patch) {
        Ok(config) => {
            send(app, json!({ "type": "unlocker", "ok": true, "config": config }));
        }
        Err(error) => {
            log::write(&format!("[unlocker] {error}"));
            send(
                app,
                json!({ "type": "unlocker", "ok": false, "error": error }),
            );
        }
    }
}

fn on_mods_dir(app: &AppHandle, dir: Option<String>) {
    let value = dir.unwrap_or_default().trim().to_string();
    if !value.is_empty() && !std::path::Path::new(&value).is_dir() {
        send(
            app,
            json!({ "type": "mods", "ok": false, "error": "这个目录不存在" }),
        );
        return;
    }
    match install::write_mods_dir(&value) {
        Ok(written) => {
            app.state::<AppState>().settings.lock().unwrap().mods_dir = written.clone();
            settings::save(&snapshot(app));
            // 先推状态再回消息：state 会重刷底栏，反过来的话提示会被立刻覆盖
            post_state(app);
            send(app, json!({ "type": "mods", "ok": true, "dir": written }));
        }
        Err(error) => {
            log::write(&format!("[mods] {error}"));
            send(app, json!({ "type": "mods", "ok": false, "error": error }));
        }
    }
}

fn on_pick_custom_dll(app: &AppHandle) {
    if snapshot(app).game_dir.trim().is_empty() {
        send(
            app,
            json!({ "type": "custom", "ok": false, "error": "先选择游戏目录" }),
        );
        return;
    }
    let picked = rfd::FileDialog::new()
        .set_title("选择要注入的 DLL")
        .add_filter("DLL", &["dll"])
        .pick_file();
    let Some(path) = picked else {
        send(app, json!({ "type": "custom", "ok": true, "cancelled": true }));
        return;
    };
    on_add_custom_dll(app, &paths::to_display(&path));
}

/// 把某个 DLL 加进注入链末尾（消息里带了 path 就跳过文件对话框）。
fn on_add_custom_dll(app: &AppHandle, raw: &str) {
    let text = raw.trim().to_string();
    if text.is_empty() || !Path::new(&text).is_file() {
        send(
            app,
            json!({ "type": "custom", "ok": false, "error": "这个文件不存在" }),
        );
        return;
    }
    let is_dll = Path::new(&text)
        .extension()
        .map(|e| e.eq_ignore_ascii_case("dll"))
        .unwrap_or(false);
    if !is_dll {
        send(
            app,
            json!({ "type": "custom", "ok": false, "error": "只能注入 .dll 文件" }),
        );
        return;
    }
    if snapshot(app).game_dir.trim().is_empty() {
        send(
            app,
            json!({ "type": "custom", "ok": false, "error": "先选择游戏目录" }),
        );
        return;
    }
    {
        let st = app.state::<AppState>();
        let mut guard = st.settings.lock().unwrap();
        if !guard
            .custom_dlls
            .iter()
            .any(|p| p.eq_ignore_ascii_case(&text))
        {
            guard.custom_dlls.push(text.clone());
        }
        guard.set_custom_enabled(&text, true);
    }
    settings::save(&snapshot(app));
    log::write(&format!("加入自定义注入: {text}"));
    let error = reapply(app);
    post_state(app);
    send(
        app,
        json!({ "type": "custom", "ok": error.is_empty(), "path": text, "error": error }),
    );
}

fn on_remove_custom_dll(app: &AppHandle, msg: &Value) {
    let path = msg["path"].as_str().unwrap_or_default().to_string();
    {
        let st = app.state::<AppState>();
        let mut guard = st.settings.lock().unwrap();
        guard
            .custom_dlls
            .retain(|p| !p.eq_ignore_ascii_case(&path));
        guard.set_custom_enabled(&path, false);
    }
    settings::save(&snapshot(app));
    log::write(&format!("移除自定义注入: {path}"));
    let error = reapply(app);
    post_state(app);
    send(
        app,
        json!({ "type": "custom", "ok": error.is_empty(), "removed": path, "error": error }),
    );
}

/// 勾选/取消勾选一个自定义注入：和自带插件一样改的是注入链，文件本身不动。
fn on_set_custom_on(app: &AppHandle, msg: &Value) {
    let path = msg["path"].as_str().unwrap_or_default().to_string();
    let on = msg["on"].as_bool().unwrap_or(true);
    if path.is_empty() {
        return;
    }
    {
        let st = app.state::<AppState>();
        let mut guard = st.settings.lock().unwrap();
        if !guard.custom_dlls.iter().any(|p| p.eq_ignore_ascii_case(&path)) {
            drop(guard);
            send(
                app,
                json!({ "type": "custom", "ok": false, "error": "这个自定义注入不在列表里" }),
            );
            return;
        }
        guard.set_custom_enabled(&path, on);
    }
    settings::save(&snapshot(app));
    log::write(&format!(
        "自定义注入 {}: {path}",
        if on { "启用" } else { "停用" }
    ));
    let error = reapply(app);
    post_state(app);
    send(
        app,
        json!({ "type": "custom", "ok": error.is_empty(), "path": path, "on": on, "error": error }),
    );
}

fn on_window(window: &WebviewWindow, action: &str) {
    match action {
        "close" => {
            let _ = window.close();
        }
        "minimize" => {
            let _ = window.minimize();
        }
        "maximize" => {
            if window.is_maximized().unwrap_or(false) {
                let _ = window.unmaximize();
            } else {
                let _ = window.maximize();
            }
        }
        "drag" => {
            let _ = window.start_dragging();
        }
        _ => {}
    }
}

fn open_in_explorer(path: &std::path::Path) {
    if path.as_os_str().is_empty() {
        return;
    }
    let _ = std::process::Command::new("explorer").arg(path).spawn();
}

/// 插件包发布页：整包更新入口（不做单插件在线更新）。
const RELEASES_URL: &str = "https://github.com/AizawaHikaru233/genshin_fsr_brigde/releases";

fn on_open_path(app: &AppHandle, what: &str) {
    if what == "releases" {
        let _ = std::process::Command::new("rundll32")
            .args(["url.dll,FileProtocolHandler", RELEASES_URL])
            .spawn();
        return;
    }
    let s = snapshot(app);
    let target = match what {
        "folder" => PathBuf::from(&s.game_dir),
        "log" => paths::log_file(),
        "payload" => paths::payload_dir(),
        "opti" => pkg::dll_path_of("opti", &s)
            .parent()
            .map(Path::to_path_buf)
            .unwrap_or_else(|| paths::payload_dir()),
        "xefg" => {
            let bridge_dir = pkg::resolve("bridge", &s)
                .map(|v| v.path)
                .unwrap_or_else(|| paths::payload_dir().join("Bridge"));
            let dir = fetch::xefg_active_dir(&bridge_dir);
            let _ = std::fs::create_dir_all(&dir);
            dir
        }
        "config" => paths::config_dir(),
        _ => return,
    };
    if let Some(parent) = target.parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    open_in_explorer(&target);
}

/// 打开某个组件最新一份日志；还没有日志就退一步打开它所在的目录。
fn on_open_log(app: &AppHandle, id: &str) {
    let s = snapshot(app);
    if let Some(file) = logs::newest_file(id, &s) {
        let _ = std::process::Command::new("rundll32")
            .args(["url.dll,FileProtocolHandler", &paths::to_display(&file)])
            .spawn();
        return;
    }
    match logs::source_dir(id, &s) {
        Some(dir) if dir.is_dir() => open_in_explorer(&dir),
        _ => send(
            app,
            json!({ "type": "logs", "ok": false, "error": "这个组件还没有生成日志" }),
        ),
    }
}

/// 把五个来源的日志打成一个 zip；没给路径就弹保存对话框让用户选。
fn on_bundle_logs(app: &AppHandle, msg: &Value) {
    let s = snapshot(app);
    let mut dest = match msg["path"].as_str() {
        Some(p) if !p.trim().is_empty() => PathBuf::from(p),
        _ => {
            let home = std::env::var_os("USERPROFILE")
                .map(PathBuf::from)
                .unwrap_or_default();
            let desktop = home.join("Desktop");
            let start = if desktop.is_dir() {
                desktop
            } else {
                paths::config_dir()
            };
            match rfd::FileDialog::new()
                .set_title("保存日志压缩包")
                .set_file_name(logs::archive_name())
                .add_filter("ZIP 压缩包", &["zip"])
                .set_directory(start)
                .save_file()
            {
                Some(path) => path,
                None => {
                    send(app, json!({ "type": "logs", "cancelled": true }));
                    return;
                }
            }
        }
    };
    if dest.extension().is_none() {
        dest.set_extension("zip");
    }
    match logs::bundle(&dest, &s) {
        Ok((count, names)) => {
            log::write(&format!("日志已打包: {} ({} 个文件)", paths::to_display(&dest), count));
            send(
                app,
                json!({
                    "type": "logs",
                    "ok": true,
                    "path": paths::to_display(&dest),
                    "count": count,
                    "files": names,
                }),
            )
        }
        Err(error) => {
            log::write(&format!("日志打包失败: {error}"));
            send(app, json!({ "type": "logs", "ok": false, "error": error }));
        }
    }
}

fn on_appearance(window: &WebviewWindow, app: &AppHandle, msg: &Value) {
    let st = app.state::<AppState>();
    let (backdrop_want, opacity) = {
        let mut guard = st.settings.lock().unwrap();
        if let Some(mode) = msg["backdrop"].as_str() {
            guard.backdrop = mode.to_string();
        }
        if let Some(value) = msg["opacity"].as_i64() {
            guard.opacity = (value as i32).clamp(40, 100);
        }
        guard.clamp();
        let snapshot = guard.clone();
        (snapshot.backdrop.clone(), snapshot.opacity)
    };
    settings::save(&snapshot(app));
    let applied = backdrop::apply(window, &backdrop_want);
    send(
        app,
        json!({ "type": "appearance", "applied": applied, "opacity": opacity }),
    );
}

/// 关于页：单独更新上游组件（FPS Unlocker / OptiScaler 正式版 & 每夜版 / ReShade）。
fn on_update_component(app: &AppHandle, msg: &Value) {
    let id = msg["id"].as_str().unwrap_or_default().to_string();
    if !matches!(
        id.as_str(),
        "fpsun" | "opti_stable" | "opti_nightly" | "reshade"
    ) {
        return;
    }
    let st = app.state::<AppState>();
    if st.busy.swap(true, Ordering::SeqCst) {
        send(
            app,
            json!({ "type": "compUpdate", "id": id, "phase": "error", "message": "正在执行其他更新或写入任务，请稍后再试" }),
        );
        return;
    }
    send(
        app,
        json!({ "type": "compUpdate", "id": id, "phase": "working", "message": "正在查询最新版本…" }),
    );
    let handle = app.clone();
    std::thread::spawn(move || {
        let report = |text: &str| {
            send(
                &handle,
                json!({ "type": "compUpdate", "id": id, "phase": "working", "message": text }),
            );
        };
        let s = snapshot(&handle);
        let result: Result<fetch::ComponentUpdateOutcome, String> = match id.as_str() {
            "fpsun" => fetch::update_fps_unlocker(&report),
            "opti_stable" => fetch::update_optiscaler(false, &report),
            "opti_nightly" => fetch::update_optiscaler(true, &report),
            "reshade" => fetch::update_reshade_latest(&report),
            _ => Err("不支持的组件".to_string()),
        };
        match result {
            Ok(outcome) => {
                if outcome.skipped {
                    log::write(&format!(
                        "[update-component] {id} 已是最新版本 {}，跳过下载",
                        outcome.version
                    ));
                } else {
                    if let Some(dir_name) = outcome.dir.as_deref() {
                        // 若当前启用 Streamline DLSS-G，顺手把已有的帧生成组件同步到新更新的 OptiScaler 目录。
                        if srinput::needs_streamline_fg(&s) {
                            if let Some(ver_info) = pkg::versions_of("opti")
                                .into_iter()
                                .find(|v| v.dir.eq_ignore_ascii_case(dir_name))
                            {
                                let _ = fetch::sync_fg_to_opti(&ver_info.component_dir);
                            }
                        }
                        // 若当前正启用这个 OptiScaler 目录，刷新其托管 ini。
                        if pkg::chosen_dir("opti", &s).eq_ignore_ascii_case(dir_name) {
                            let _ = install::prepare_component_ini("opti", &s);
                        }
                    }
                    log::write(&format!("[update-component] {id} 已更新到 {}", outcome.version));
                    post_state(&handle);
                }
                send(
                    &handle,
                    json!({
                        "type": "compUpdate",
                        "id": id,
                        "phase": "done",
                        "version": outcome.version,
                        "dir": outcome.dir.unwrap_or_default(),
                        "skipped": outcome.skipped,
                    }),
                );
            }
            Err(err) => {
                log::write(&format!("[update-component] {id} 更新失败: {err}"));
                send(
                    &handle,
                    json!({ "type": "compUpdate", "id": id, "phase": "error", "message": err }),
                );
            }
        }
        handle.state::<AppState>().busy.store(false, Ordering::SeqCst);
    });
}

/// 查 GitHub 最新版本（走系统代理与加速线路，见 fetch 模块）。
fn on_check_update(app: &AppHandle) {
    send(
        app,
        json!({ "type": "update", "phase": "checking", "message": "正在查询 GitHub 最新版本…" }),
    );
    let handle = app.clone();
    std::thread::spawn(move || {
        let info = update::check();
        send(&handle, json!({ "type": "update", "phase": "checked", "info": info }));
    });
}

/// 下载整包并覆盖组件。
fn on_apply_update(app: &AppHandle) {
    let st = app.state::<AppState>();
    if st.busy.swap(true, Ordering::SeqCst) {
        send(
            app,
            json!({ "type": "update", "phase": "error", "message": "正在写入组件，稍后再试" }),
        );
        return;
    }
    send(
        app,
        json!({ "type": "update", "phase": "working", "message": "正在查询最新版本…" }),
    );

    let handle = app.clone();
    std::thread::spawn(move || {
        let report = |text: &str| {
            send(&handle, json!({ "type": "update", "phase": "working", "message": text }));
        };
        let st = handle.state::<AppState>();
        let mut settings_now = st
            .settings
            .lock()
            .map(|s| s.clone())
            .unwrap_or_else(|e| e.into_inner().clone());
        match update::apply(&mut settings_now, &report) {
            Ok(info) => {
                // 2027-01-01（issue #54）：exe 已替换时记住新 exe 路径，供「立即重启」优先拉起它
                if let Some(raw) = info.get("launchExe").and_then(Value::as_str) {
                    let trimmed = raw.trim();
                    if !trimmed.is_empty() {
                        let path = PathBuf::from(trimmed);
                        if path.is_file() {
                            if let Ok(mut guard) = st.launch_exe.lock() {
                                *guard = Some(path);
                            }
                        }
                    }
                }
                if !settings::save(&settings_now) {
                    let message = "更新已完成，但写入 settings.json 失败；请检查配置目录权限或磁盘空间".to_string();
                    log::write(&format!("[update] {message}"));
                    // 配置保存失败时也要把 exe 已替换的信息透传给前端，切到「立即重启」
                    let mut payload = json!({ "type": "update", "phase": "error", "message": message });
                    if let Some(v) = info.get("exeUpdated") {
                        payload["exeUpdated"] = v.clone();
                    }
                    if let Some(v) = info.get("launchExe") {
                        payload["launchExe"] = v.clone();
                    }
                    send(&handle, payload);
                    st.busy.store(false, Ordering::SeqCst);
                    return;
                }
                if let Ok(mut guard) = st.settings.lock() {
                    *guard = settings_now.clone();
                }
                post_state(&handle);
                send(&handle, json!({ "type": "update", "phase": "done", "info": info }));
            }
            Err(message) => {
                log::write(&format!("[update] {message}"));
                send(
                    &handle,
                    json!({ "type": "update", "phase": "error", "message": message }),
                );
            }
        }
        st.busy.store(false, Ordering::SeqCst);
    });
}

/// 重启安装器以启用已替换的新 exe：拉起目标 exe 后退出当前进程。
fn on_relaunch(app: &AppHandle) {
    let st = app.state::<AppState>();
    if st.busy.swap(true, Ordering::SeqCst) {
        send(
            app,
            json!({
                "type": "update",
                "phase": "error",
                "message": "正在执行其他更新或写入任务，请稍后再试",
                "exeUpdated": true,
            }),
        );
        return;
    }
    // 优先用在线更新返回的新 exe 路径；缺失或文件不在时回退当前进程 exe
    let saved = st.launch_exe.lock().ok().and_then(|guard| guard.clone());
    let candidate = saved
        .filter(|p| p.is_file())
        .or_else(|| std::env::current_exe().ok().filter(|p| p.is_file()));
    let exe = match candidate {
        Some(path) if !update::is_staged_old_path(&path) => path,
        _ => {
            log::write("[update] 找不到可重启的安装器文件");
            st.busy.store(false, Ordering::SeqCst);
            send(
                app,
                json!({
                    "type": "update",
                    "phase": "error",
                    "message": "找不到可重启的安装器文件，请手动关闭并重新打开安装器",
                    "exeUpdated": true,
                }),
            );
            return;
        }
    };
    let work_dir = exe
        .parent()
        .filter(|p| !p.as_os_str().is_empty())
        .unwrap_or_else(|| Path::new("."));
    match std::process::Command::new(&exe).current_dir(work_dir).spawn() {
        Ok(_) => {
            log::write(&format!("安装器正在重启以应用新版: {}", exe.display()));
            app.exit(0);
        }
        Err(e) => {
            log::write(&format!("[update] 重启安装器失败: {e}"));
            st.busy.store(false, Ordering::SeqCst);
            send(
                app,
                json!({
                    "type": "update",
                    "phase": "error",
                    "message": "自动重启失败，请手动关闭并重新打开安装器",
                    "exeUpdated": true,
                }),
            );
        }
    }
}

/// 用默认浏览器打开 http(s) 链接（只放行 http/https）。
fn on_open_url(url: &str) {
    let text = url.trim();
    if !(text.starts_with("https://") || text.starts_with("http://")) {
        return;
    }
    let _ = std::process::Command::new("rundll32")
        .args(["url.dll,FileProtocolHandler", text])
        .spawn();
}

#[tauri::command]
fn bridge(window: WebviewWindow, app: AppHandle, msg: Value) {
    let kind = msg["type"].as_str().unwrap_or_default().to_string();
    match kind.as_str() {
        "init" => {
            if !launch::running() {
                launch::clear();
            }
            post_state(&app);
        }
        "scan" => {
            let s = snapshot(&app);
            let dirs: Vec<String> = gamepath::scan(&PathBuf::from(&s.game_dir))
                .iter()
                .map(|p| paths::to_display(p))
                .collect();
            send(
                &app,
                json!({ "type": "dirs", "dirs": dirs, "current": s.game_dir }),
            );
        }
        "pickFolder" => match gamepath::pick_folder() {
            None => {}
            Some(raw) => match gamepath::normalize(&raw) {
                Some(dir) => {
                    {
                        let st = app.state::<AppState>();
                        st.settings.lock().unwrap().game_dir = paths::to_display(&dir);
                    }
                    settings::save(&snapshot(&app));
                    send(
                        &app,
                        json!({ "type": "picked", "ok": true, "dir": paths::to_display(&dir) }),
                    );
                    post_state(&app);
                }
                None => send(
                    &app,
                    json!({
                        "type": "picked",
                        "ok": false,
                        "dir": paths::to_display(&raw),
                        "message": "这个目录里没有 YuanShen.exe",
                    }),
                ),
            },
        },
        "save" => on_save(&app, &msg),
        "install" => on_install(&app, &msg),
        "launch" => on_launch(&app, &msg),
        "stop" => {
            app.state::<AppState>().watch.store(true, Ordering::SeqCst);
            app.state::<AppState>().cancel.store(true, Ordering::SeqCst);
            send(
                &app,
                json!({ "type": "unlock", "status": "idle", "message": "" }),
            );
        }
        "window" => on_window(&window, msg["action"].as_str().unwrap_or_default()),
        "openPath" => on_open_path(&app, msg["what"].as_str().unwrap_or_default()),
        "switchVersion" => on_switch_version(&app, &msg),
        "unlockerConfig" => on_unlocker_config(&app, &msg),
        "srInput" => on_sr_input(&app, &msg),
        "fgInput" => on_fg_input(&app, &msg),
        "renderScale" => on_render_scale(&app, &msg),
        "modsDir" => on_mods_dir(&app, msg["dir"].as_str().map(str::to_string)),
        "pickMods" => {
            if let Some(dir) = gamepath::pick_folder() {
                on_mods_dir(&app, Some(paths::to_display(&dir)));
            }
        }
        "pickCustomDll" => match msg["path"].as_str() {
            Some(p) if !p.trim().is_empty() => on_add_custom_dll(&app, p),
            _ => on_pick_custom_dll(&app),
        },
        "removeCustomDll" => on_remove_custom_dll(&app, &msg),
        "restoreDefaults" => on_restore_defaults(&app),
        "openLog" => on_open_log(&app, msg["id"].as_str().unwrap_or_default()),
        "bundleLogs" => on_bundle_logs(&app, &msg),
        "fetchComponent" => on_fetch_component(&app, &msg),
        "checkUpdate" => on_check_update(&app),
        "applyUpdate" => on_apply_update(&app),
        "relaunch" => on_relaunch(&app),
        "updateComponent" => on_update_component(&app, &msg),
        "openUrl" => on_open_url(msg["url"].as_str().unwrap_or_default()),
        "prefs" => on_prefs(&window, &app, &msg),
        "suppressWarn" => on_suppress_warn(&app, &msg),
        "appearance" => on_appearance(&window, &app, &msg),
        "setShortcut" => on_set_shortcut(&app, &msg),
        "setCustomOn" => on_set_custom_on(&app, &msg),
        _ => {}
    }
}

/// 按设置创建桌面快捷方式；失败只写日志，不影响安装结果。
fn ensure_shortcut(s: &settings::Settings) {
    if !s.desktop_shortcut {
        return;
    }
    let unlocker = paths::unlocker_dir().join("unlockfps_nc.exe");
    let game_exe = gamepath::find_game_exe(Path::new(&s.game_dir));
    match shortcut::create(&unlocker, game_exe.as_deref(), i18n::current() == "zh") {
        Ok(p) => log::write(&format!("已创建桌面快捷方式: {}", p.display())),
        Err(e) => log::write(&format!("[shortcut] 创建失败: {e}")),
    }
}

/// 设置页的「桌面快捷方式」开关：开=立刻建一个，关=把两种语言名字的都删掉。
fn on_set_shortcut(app: &AppHandle, msg: &Value) {
    let enabled = msg["enabled"].as_bool().unwrap_or(true);
    let mut s = snapshot(app);
    s.desktop_shortcut = enabled;
    settings::save(&s);
    if let Ok(mut guard) = app.state::<AppState>().settings.lock() {
        *guard = s.clone();
    }

    let (ok, path, error) = if enabled {
        let unlocker = paths::unlocker_dir().join("unlockfps_nc.exe");
        let game_exe = gamepath::find_game_exe(Path::new(&s.game_dir));
        match shortcut::create(&unlocker, game_exe.as_deref(), i18n::current() == "zh") {
            Ok(p) => {
                log::write(&format!("已创建桌面快捷方式: {}", p.display()));
                (true, paths::to_display(&p), String::new())
            }
            Err(e) => {
                log::write(&format!("[shortcut] 创建失败: {e}"));
                (false, String::new(), e)
            }
        }
    } else {
        let unlocker = paths::unlocker_dir().join("unlockfps_nc.exe");
        match shortcut::remove(&unlocker) {
            Ok(n) => {
                log::write(&format!("已删除 {n} 个桌面快捷方式"));
                (true, String::new(), String::new())
            }
            Err(e) => (false, String::new(), e),
        }
    };

    post_state(app);
    send(
        app,
        json!({ "type": "shortcut", "ok": ok, "path": path, "error": error }),
    );
}

/// 语言与明暗：写进设置，同时让窗口标题栏/材质跟着变深。
fn on_suppress_warn(app: &AppHandle, msg: &Value) {
    let id = msg["id"].as_str().unwrap_or_default().to_string();
    if id.is_empty() {
        return;
    }
    {
        let st = app.state::<AppState>();
        let mut s = st.settings.lock().unwrap();
        if !s.suppress_warnings.iter().any(|x| x == &id) {
            s.suppress_warnings.push(id.clone());
        }
        settings::save(&s);
    }
    log::write(&format!("[warn] 不再提醒: {id}"));
    post_state(app);
}

fn on_prefs(window: &WebviewWindow, app: &AppHandle, msg: &Value) {
    let mut s = snapshot(app);
    if let Some(v) = msg["uiLang"].as_str() {
        s.ui_lang = v.to_string();
    }
    if let Some(v) = msg["theme"].as_str() {
        s.theme = v.to_string();
    }
    s.clamp();
    i18n::set_lang(s.resolved_lang());
    settings::save(&s);
    if let Ok(mut guard) = app.state::<AppState>().settings.lock() {
        *guard = s.clone();
    }
    let dark = msg["dark"].as_bool().unwrap_or(false);
    backdrop::set_dark(window, dark);
    log::write(&format!(
        "界面偏好: 语言={} 主题={} 深色={dark}",
        s.ui_lang, s.theme
    ));

    // 桌面快捷方式已存在时跟着语言改名（原神 ⇄ Genshin Impact）。
    // 只动我们自己建的那个：目标不是解帧工具的快捷方式一律不碰。
    let zh = i18n::current() == "zh";
    let keep = shortcut::link_path(zh);
    let other = shortcut::link_path(!zh);
    let unlocker = paths::unlocker_dir().join("unlockfps_nc.exe");
    // 同名快捷方式不是我们建的（用户自己放的）就不改名，免得覆盖掉
    let foreign_keep = keep.is_file() && !shortcut::is_ours(&keep, &unlocker);
    if !foreign_keep && (shortcut::is_ours(&keep, &unlocker) || shortcut::is_ours(&other, &unlocker)) {
        let game_exe = gamepath::find_game_exe(Path::new(&s.game_dir));
        match shortcut::create(&unlocker, game_exe.as_deref(), zh) {
            Ok(_) => {
                if shortcut::is_ours(&other, &unlocker) {
                    let _ = std::fs::remove_file(&other);
                }
            }
            Err(e) => log::write(&format!("[shortcut] 改名失败: {e}")),
        }
    }

    send(
        app,
        json!({ "type": "prefs", "ok": true, "uiLang": s.ui_lang, "theme": s.theme }),
    );
}
fn main() {
    tauri::Builder::default()
        .manage(AppState {
            settings: Mutex::new(settings::load()),
            busy: AtomicBool::new(false),
            cancel: AtomicBool::new(false),
            watch: AtomicBool::new(false),
            launch_exe: Mutex::new(std::env::current_exe().ok()),
        })
        .invoke_handler(tauri::generate_handler![bridge])
        .setup(|app| {
            // 2027-01-01（issue #54）：启动日志同时记录 exe 与包版本，便于区分半更新态
            log::write(&format!(
                "安装器启动 (exe={}, pkg={})",
                update::display_version(&update::installer_version()),
                update::display_version(&update::local_version())
            ));
            let handle = app.handle().clone();
            if let Some(window) = app.get_webview_window("main") {
                let initial = snapshot(&handle);
                i18n::set_lang(initial.resolved_lang());
                let applied = backdrop::apply(&window, &initial.backdrop);
                log::write(&format!("背景效果: {applied}"));

                let handle_events = handle.clone();
                window.on_window_event(move |event| match event {
                    tauri::WindowEvent::Resized(_) => {
                        let maximized = handle_events
                            .get_webview_window("main")
                            .and_then(|w| w.is_maximized().ok())
                            .unwrap_or(false);
                        send(
                            &handle_events,
                            json!({ "type": "windowstate", "maximized": maximized }),
                        );
                    }
                    tauri::WindowEvent::CloseRequested { .. } => log::write("安装器退出"),
                    _ => {}
                });
            }

            // 启动时**只修路径**：OptiScaler 的 OptiDllPath、ReShade 的三个搜索路径、
            // fps_config.json 的 GamePath / DllList 按本机实际位置校正，
            // 顺手清掉已经不存在的条目。功能键（FSR4 策略、日志、帧生成、FPSTarget 等）
            // 一律不动 —— 那是「安装 / 保存」与「恢复默认设置」的事。
            let heal = handle.clone();
            std::thread::spawn(move || {
                // 2027-01-01（issue #54）：在线更新替换 exe 后会在同目录留下 `.old`，
                // 放到后台线程清理，不阻塞窗口显示；清理失败静默跳过。
                update::cleanup_old_installer_files();
                let s = snapshot(&heal);
                let selected = pkg::with_mandatory(&s.selected);
                let game_exe = gamepath::find_game_exe(Path::new(&s.game_dir));
                match install::repair_paths(&selected, &s, game_exe.as_deref()) {
                    Ok(changed) if changed.is_empty() => {
                        log::write("[startup] 配置路径无需修正");
                    }
                    Ok(changed) => log::write(&format!(
                        "[startup] 已修正 {} 个配置文件里的路径: {}",
                        changed.len(),
                        changed.join(" / ")
                    )),
                    Err(err) => log::write(&format!("[startup] 路径修正失败: {err}")),
                }
                // 与路径修正同一批次：校验/补齐 DLSS 与帧生成运行时
                // （缺且补不上会发 dlssError / xefgError 弹窗）。
                ensure_dlss(&heal, &s);
                ensure_fg_runtime(&heal, &s);
                // 下载校验只认包内清单：启动时把"用的是哪份清单"记一行，便于排查。
                match manifest::manifest_path() {
                    Some(path) => log::write(&format!(
                        "[verify] 版本清单: {}",
                        paths::to_display(&path)
                    )),
                    None => log::write("[verify] 未找到 upstream-versions.json：联网下载将失败关闭"),
                }
                post_state(&heal);
            });

            Ok(())
        })
        .run(tauri::generate_context!())
        .expect("failed to run installer");
}
