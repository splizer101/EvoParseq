//! User-session controller for the GTK pairing form. The GTK main thread
//! owns all widgets. A single cancellable worker runs the common host.
use crate::{connection_log, event_log};
use anyhow::{ensure, Context, Result};
use evoparseq_core::{
    config::Settings, host_status::HostStatus, identity, pairing_qr, session, updates,
};
use evoparseq_host::{
    layout::{self, Item},
    user_session,
};
use std::{
    ffi::{c_char, c_void, CStr, CString},
    fs::{self, DirBuilder, OpenOptions},
    os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt},
    path::{Path, PathBuf},
    process::Command,
    ptr::NonNull,
    sync::Arc,
    thread,
};
use tokio::sync::oneshot;

unsafe extern "C" {
    fn epq_window(title: *const c_char, width: i32, height: i32, quit: u32) -> *mut c_void;
    fn epq_window_free(w: *mut c_void);
    fn epq_control(
        w: *mut c_void,
        id: u32,
        kind: u32,
        text: *const c_char,
        x: i32,
        y: i32,
        width: i32,
        height: i32,
    );
    fn epq_set(w: *mut c_void, id: u32, text: *const c_char, enabled: bool, checked: bool);
    fn epq_text(w: *mut c_void, id: u32) -> *const c_char;
    fn epq_checked(w: *mut c_void, id: u32) -> bool;
    fn epq_show(w: *mut c_void);
    fn epq_event(w: *mut c_void) -> u32;
    fn epq_copy(key: *const c_char);
    fn epq_dialog(w: *mut c_void, message: *const c_char);
    fn epq_qr(w: *mut c_void, hint: *const c_char, runs: *const u32, n: usize, side: u32);
}
const GUIDE: &str =
    "https://github.com/splizer101/EvoParseq/blob/codex/linux-host/host/linux/README.md";
const BUILDS: &str = "https://github.com/splizer101/EvoParseq/actions/workflows/linux-host.yml";
const PUBLIC: u32 = 1;
const PEERS: u32 = 2;
const COPY: u32 = 3;
const QR: u32 = 4;
const SAVE: u32 = 5;
const LOGS: u32 = 6;
const MAPPING: u32 = 7;
const QUIT: u32 = 8;
const STATUS: u32 = 9;
const CONNECT: u32 = 10;
const DISCONNECT: u32 = 11;
const RECONNECT: u32 = 12;
const STARTUP: u32 = 13;
const HELP: u32 = 14;
const DOWNLOAD: u32 = 15;
const NOTES: u32 = 16;
const CHECK: u32 = 17;

struct Window(NonNull<c_void>);
impl Drop for Window {
    fn drop(&mut self) {
        // SAFETY: the controller owns the GTK object on the creating thread.
        unsafe { epq_window_free(self.0.as_ptr()) };
    }
}
fn cstring(text: &str) -> CString {
    CString::new(text).unwrap_or_default()
}
impl Window {
    fn new() -> Result<Self> {
        use layout as l;
        // SAFETY: GTK copies the title. The returned main-thread handle has one owner.
        let w = Self(
            NonNull::new(unsafe {
                epq_window(cstring(&l::title()).as_ptr(), l::SIZE.0, l::SIZE.1, QUIT)
            })
            .context("run the tray in a graphical session")?,
        );
        for (id, kind, item) in [
            (18, 0, l::PUBLIC_LABEL),
            (PUBLIC, 1, l::PUBLIC),
            (COPY, 3, l::COPY),
            (QR, 3, l::QR),
            (19, 0, l::PEERS_LABEL),
            (PEERS, 2, l::PEERS),
            (SAVE, 3, l::SAVE),
            (LOGS, 4, l::LOGS),
            (STATUS, 0, l::STATUS),
            (20, 0, l::UPDATE),
            (CHECK, 3, l::CHECK),
            (DOWNLOAD, 3, l::DOWNLOAD),
            (NOTES, 3, l::NOTES),
            (21, 0, l::MANUAL),
            (STARTUP, 4, l::STARTUP),
            (HELP, 3, l::DISPLAY),
            (QUIT, 3, l::QUIT),
            (MAPPING, 4, l::MAPPING),
            // These menu actions must remain reachable on desktops without an indicator host.
            (CONNECT, 3, Item(l::CONNECT, 345, 117, 110, 28)),
            (DISCONNECT, 3, Item(l::DISCONNECT, 465, 117, 125, 28)),
            (RECONNECT, 3, Item(l::RECONNECT, 600, 117, 120, 28)),
            (0, 5, Item(l::SETTINGS, 0, 0, 0, 0)),
            (CONNECT, 5, Item(l::CONNECT, 0, 0, 0, 0)),
            (DISCONNECT, 5, Item(l::DISCONNECT, 0, 0, 0, 0)),
            (RECONNECT, 5, Item(l::RECONNECT, 0, 0, 0, 0)),
            (QUIT, 5, l::QUIT),
        ] {
            // SAFETY: the adapter copies each string during widget creation.
            unsafe {
                epq_control(
                    w.0.as_ptr(),
                    id,
                    kind,
                    cstring(item.0).as_ptr(),
                    item.1,
                    item.2,
                    item.3,
                    item.4,
                );
            }
        }
        Ok(w)
    }
    fn set(&self, id: u32, text: &str, enabled: bool, checked: bool) {
        // SAFETY: widgets and the transient UTF-8 text live throughout this call.
        unsafe {
            epq_set(
                self.0.as_ptr(),
                id,
                cstring(text).as_ptr(),
                enabled,
                checked,
            );
        }
    }
    fn peers(&self) -> Result<String> {
        // SAFETY: epq_text returns a string borrowed until the next epq_text call.
        unsafe {
            let value = epq_text(self.0.as_ptr(), PEERS);
            ensure!(!value.is_null(), "permitted client list too long");
            Ok(CStr::from_ptr(value).to_str()?.to_owned())
        }
    }
    fn checked(&self, id: u32) -> bool {
        // SAFETY: only called on the GTK thread while the form is live.
        unsafe { epq_checked(self.0.as_ptr(), id) }
    }
    fn message(&self, msg: &str) {
        // SAFETY: the dialog is synchronous and copies its message.
        unsafe {
            epq_dialog(self.0.as_ptr(), cstring(msg).as_ptr());
        }
    }
    fn show_qr(&self, key: &str) -> Result<()> {
        let image = pairing_qr::PairingQr::new(key)?;
        let runs: Vec<_> = image
            .runs
            .into_iter()
            .flat_map(|(x, y, len)| [x, y, len])
            .collect();
        // SAFETY: runs contains exactly three integers per run and remains live.
        unsafe {
            epq_qr(
                self.0.as_ptr(),
                cstring(pairing_qr::HINT).as_ptr(),
                runs.as_ptr(),
                runs.len() / 3,
                image.side,
            );
        }
        Ok(())
    }
}
struct Running {
    stop: Option<oneshot::Sender<()>>,
    worker: Option<thread::JoinHandle<Result<()>>>,
    status: Arc<HostStatus>,
}
impl Running {
    fn start(path: &Path) -> Result<Self> {
        let mut settings =
            Settings::read_host(path).context("save the permitted client keys first")?;
        if std::env::var("EVOPARSEQ_CAPTURE").as_deref() == Ok("screencast") {
            settings.permissions.input = false;
        }
        let status = Arc::new(HostStatus::with_mapping_permission(
            path.with_file_name("allow-port-mapping"),
        ));
        let watch = status.clone();
        let (stop, rx) = oneshot::channel();
        let worker = thread::Builder::new()
            .name("linux-host".into())
            .spawn(move || {
                tokio::runtime::Builder::new_current_thread()
                    .enable_all()
                    .build()?
                    .block_on(session::serve_monitored(
                        &settings,
                        async {
                            let _ = rx.await;
                            Ok(())
                        },
                        watch,
                    ))
            })?;
        Ok(Self {
            stop: Some(stop),
            worker: Some(worker),
            status,
        })
    }
    fn finish(&mut self) -> Result<()> {
        if let Some(stop) = self.stop.take() {
            let _ = stop.send(());
        }
        if let Some(worker) = self.worker.take() {
            worker
                .join()
                .map_err(|_| anyhow::anyhow!("host worker stopped"))??;
        }
        Ok(())
    }
}
impl Drop for Running {
    fn drop(&mut self) {
        let _ = self.finish();
    }
}
fn set_marker(path: &Path, yes: bool) -> Result<()> {
    if yes {
        if !path.try_exists()? {
            OpenOptions::new()
                .create_new(true)
                .write(true)
                .mode(0o600)
                .open(path)?;
        }
    } else if path.try_exists()? {
        fs::remove_file(path)?;
    }
    Ok(())
}
// Only public release metadata is fetched. Keep browser downloads separate and
// validate the component, version, size and both URLs with the shared policy.
fn check_linux_release() -> Result<updates::Outcome> {
    use std::io::Read;
    use std::process::Stdio;
    updates::check_with(updates::Component::LinuxHost, updates::version(), |page| {
        let mut child = Command::new("curl")
            .args([
                "--disable",
                "--silent",
                "--fail",
                "--proto",
                "=https",
                "--connect-timeout",
                "4",
                "--max-time",
                "12",
                "--max-filesize",
                &updates::MAX_METADATA.to_string(),
                "--user-agent",
                "EvoParseq",
                "--header",
                "Accept: application/vnd.github+json",
                "--write-out",
                "%{http_code}",
            ])
            .arg(format!(
                "https://api.github.com/repos/EvoParseq/EvoParseq/releases?per_page={}&page={page}",
                updates::PAGE_SIZE
            ))
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .spawn()?;
        let mut response = Vec::new();
        let result = child
            .stdout
            .take()
            .expect("piped output")
            .take(updates::MAX_METADATA as u64 + 4)
            .read_to_end(&mut response);
        let status = child.wait()?;
        result?;
        ensure!(
            status.success()
                && response.len() <= updates::MAX_METADATA + 3
                && response.ends_with(b"200"),
            "GitHub release query failed"
        );
        response.truncate(response.len() - 3);
        Ok(response)
    })
}
#[derive(Default)]
struct Releases {
    state: updates::State,
    job: Option<thread::JoinHandle<Result<updates::Outcome>>>,
}
impl Releases {
    fn start(&mut self, window: &Window, startup: bool) {
        if self.state.begin(startup) {
            match thread::Builder::new()
                .name("release-check".into())
                .spawn(check_linux_release)
            {
                Ok(job) => self.job = Some(job),
                Err(error) => self.state.finish(Err(error.into())),
            }
            self.show(window);
        }
    }
    fn poll(&mut self, window: &Window) {
        if self.job.as_ref().is_some_and(|task| task.is_finished()) {
            let job = self.job.take().expect("completed update job");
            self.state.finish(
                job.join()
                    .unwrap_or_else(|_| Err(anyhow::anyhow!("update job stopped"))),
            );
            self.show(window);
        }
    }
    fn show(&self, window: &Window) {
        let version = updates::version();
        window.set(
            20,
            &format!(
                "Host service {version} · Tray {version}\n{}",
                self.state.summary()
            ),
            true,
            false,
        );
        window.set(
            CHECK,
            "",
            self.state.phase != updates::Phase::Checking,
            false,
        );
    }
    fn link(&self, action: u32) -> &str {
        match (&self.state.release, action) {
            (Some(r), DOWNLOAD) => &r.download_url,
            (Some(r), NOTES) => &r.release_url,
            (None, NOTES) => updates::notes_url(),
            _ => BUILDS,
        }
    }
}
fn open_url(url: &str) -> Result<()> {
    ensure!(
        matches!(url, GUIDE | BUILDS) || updates::allowed_url(url),
        "untrusted release link"
    );
    Command::new("xdg-open")
        .arg(url)
        .spawn()
        .context("open desktop browser")?
        .wait()?;
    Ok(())
}
fn set_startup(entry: &Path, enable: bool) -> Result<()> {
    use std::io::Write;
    if !enable {
        return set_marker(entry, false);
    }
    let exe = std::env::current_exe()?;
    let exe = exe.to_str().context("invalid application path")?;
    ensure!(
        !exe.contains(['\n', '\r', '\\', '"', '$', '`', '%']),
        "unsupported desktop entry path"
    );
    let folder = entry.parent().context("autostart directory missing")?;
    if let Some(config) = folder.parent() {
        let unit =
            config.join("systemd/user/graphical-session.target.wants/evoparseq-host.service");
        ensure!(!unit.exists(), "disable the systemd user unit first");
    }
    fs::create_dir_all(folder)?;
    let mut file = OpenOptions::new()
        .create_new(true)
        .write(true)
        .mode(0o600)
        .open(entry)?;
    writeln!(file,"[Desktop Entry]\nType=Application\nName=EvoParseq Host\nExec=\"{exe}\" --connect\nTerminal=false")?;
    file.sync_all()?;
    Ok(())
}
fn profile() -> Result<PathBuf> {
    let home = PathBuf::from(std::env::var_os("HOME").context("HOME unavailable")?);
    let dir = home.join(".config/evoparseq-host");
    DirBuilder::new().mode(0o700).recursive(true).create(&dir)?;
    let meta = dir.symlink_metadata()?;
    ensure!(
        meta.is_dir() && meta.uid() == home.metadata()?.uid() && meta.mode() & 0o077 == 0,
        "use a private ~/.config/evoparseq-host directory (mode 0700)"
    );
    Ok(dir)
}
fn manage(w: &Window) -> Result<()> {
    let dir = profile()?;
    let settings = dir.join("host-settings.json");
    let _lock = user_session::lock(&settings)?;
    let id = dir.join("host.id");
    let mapping = dir.join("allow-port-mapping");
    let logs = dir.join("diagnostics.enabled");

    let entry = std::env::var_os("XDG_CONFIG_HOME")
        .map(PathBuf::from)
        .unwrap_or_else(|| dir.parent().unwrap().to_owned())
        .join("autostart/evoparseq-host.desktop");
    event_log::initialize(dir.join("host-connection.jsonl"), logs.is_file())?;
    let _log = event_log::Guard;
    connection_log::install()?;
    if !id.try_exists()? {
        ensure!(
            !settings.try_exists()?,
            "restore your host.id before opening the tray"
        );
        identity::create(&id)?;
    }
    let key = identity::public_pairing_key(&id)?;
    w.set(PUBLIC, &key, true, false);
    if settings.try_exists()? {
        let cfg = Settings::read_host(&settings)?;
        ensure!(
            cfg.identity.canonicalize()? == id.canonicalize()?,
            "settings refer to another identity"
        );
        let mut keys = vec![cfg.peer];
        keys.extend(cfg.peers);
        w.set(PEERS, &keys.join("\n"), true, false);
    }
    let mut running =
        if std::env::args().nth(1).as_deref() == Some("--connect") && settings.is_file() {
            Some(Running::start(&settings)?)
        } else {
            None
        };
    // SAFETY: the event loop below remains on this thread until the form is dropped.
    unsafe {
        epq_show(w.0.as_ptr());
    }
    let mut last = None;
    let mut releases = Releases::default();
    releases.start(w, true);
    loop {
        releases.poll(w);
        let status = running
            .as_ref()
            .map(|r| r.status.snapshot())
            .unwrap_or_else(|| HostStatus::default().snapshot());
        let state = (
            status,
            running.is_some(),
            settings.is_file(),
            logs.is_file(),
            mapping.is_file(),
            entry.is_file(),
        );
        if last != Some(state) {
            w.set(STATUS, status.label(), true, false);
            w.set(CONNECT, "", state.2 && !state.1, false);
            w.set(DISCONNECT, "", state.1, false);
            w.set(RECONNECT, "", state.1, false);
            w.set(LOGS, "", true, state.3);
            w.set(MAPPING, "", true, state.4);
            w.set(STARTUP, "", true, state.5);
            last = Some(state);
        }
        // SAFETY: epq_event returns a control id or zero on the periodic status tick.
        let id_event = unsafe { epq_event(w.0.as_ptr()) };
        if id_event == QUIT {
            break;
        }
        let mut action = || -> Result<()> {
            if running
                .as_ref()
                .and_then(|r| r.worker.as_ref())
                .is_some_and(|t| t.is_finished())
            {
                running.take().unwrap().finish()?;
            }
            match id_event {
                COPY => {
                    // SAFETY: GTK copies the public key while the CString lives.
                    unsafe {
                        epq_copy(cstring(&key).as_ptr());
                    }
                }
                QR => w.show_qr(&key)?,
                CONNECT if running.is_none() => running = Some(Running::start(&settings)?),
                DISCONNECT => drop(running.take()),
                RECONNECT if running.is_some() => {
                    drop(running.take());
                    running = Some(Running::start(&settings)?);
                }
                SAVE => {
                    let text = w.peers()?;
                    let restart = running.is_some();
                    let paired = user_session::replace(&id, &settings, &text)?;
                    drop(running.take());
                    if paired && restart {
                        running = Some(Running::start(&settings)?);
                    }
                    w.set(
                        20,
                        if paired {
                            "Client keys saved."
                        } else {
                            "All client keys removed."
                        },
                        true,
                        false,
                    );
                }
                MAPPING => set_marker(&mapping, w.checked(MAPPING))?,
                LOGS => {
                    event_log::configure(w.checked(LOGS))?;
                    set_marker(&logs, w.checked(LOGS))?;
                }
                STARTUP => set_startup(&entry, w.checked(STARTUP))?,
                HELP => open_url(GUIDE)?,
                CHECK => releases.start(w, false),
                DOWNLOAD | NOTES => open_url(releases.link(id_event))?,
                _ => {}
            }
            Ok(())
        };
        if let Err(e) = action() {
            last = None;
            w.message(&format!("{e:#}"));
        }
    }
    Ok(())
}
pub fn run() -> Result<()> {
    let w = Window::new()?;
    let r = manage(&w);
    if let Err(e) = &r {
        w.message(&format!("{e:#}"));
    }
    r
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn unavailable_release_uses_builds_and_rejects_untrusted_links() {
        let releases = Releases::default();
        assert_eq!(releases.link(DOWNLOAD), BUILDS);
        assert_eq!(releases.link(NOTES), updates::notes_url());
        assert!(open_url("https://example.invalid/install").is_err());
    }
    #[test]
    #[ignore = "requires an isolated GTK display"]
    fn form_round_trip_on_xvfb() {
        let w = Window::new().unwrap();
        w.set(PEERS, "one\ntwo", true, false);
        assert_eq!(w.peers().unwrap(), "one\ntwo");
        w.set(MAPPING, "", true, true);
        assert!(w.checked(MAPPING));
        w.set(MAPPING, "", true, false);
        assert!(!w.checked(MAPPING));
    }
}
