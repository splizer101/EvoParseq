//! Commands run off the session runtime. Observe changes only while a paired
//! client holds the shared clipboard lease, never export the initial selection.
use super::{Output, Target};
use crate::clipboard::{Desktop, MAX_TEXT};
use crate::media::Meters;
use std::{
    io::{Read, Write},
    process::{Command, Stdio},
    sync::{Arc, Mutex},
    time::{Duration, Instant},
};
#[derive(Default)]
struct Cache {
    value: Option<String>,
    serial: u32,
    initialized: bool,
    busy: bool,
    next: Option<Instant>,
}
impl Cache {
    fn observe(&mut self, value: Option<String>) {
        if value.is_none() {
            self.initialized = false;
            self.value = None;
            return;
        }
        if self.initialized && self.value != value {
            self.serial = self.serial.wrapping_add(1);
        }
        self.initialized = true;
        self.value = value;
    }
}
#[derive(Clone)]
pub struct Clipboard {
    meters: Arc<Meters>,
    cache: Arc<Mutex<Cache>>,
}
impl Clipboard {
    pub fn new(meters: Arc<Meters>) -> Self {
        Self {
            meters,
            cache: Default::default(),
        }
    }
    fn selection(&self) -> Option<bool> {
        if self
            .meters
            .linux
            .stop
            .load(std::sync::atomic::Ordering::Acquire)
        {
            return None;
        }
        let output: &Output = &self.meters.linux;
        match output.target.lock().unwrap().as_ref()? {
            Target::X11 => Some(false),
            Target::Portal(..) => Some(true),
            Target::ViewOnly => None,
        }
    }
    fn command(wayland: bool, write: bool) -> Command {
        let mut c = Command::new("timeout");
        c.args(["--kill-after=0.2s", "0.7s"]);
        match (wayland, write) {
            (true, false) => c.args(["wl-paste", "--no-newline", "--type", "text"]),
            (true, true) => c.args(["wl-copy", "--type", "text/plain;charset=utf-8"]),
            (false, false) => c.args([
                "xclip",
                "-selection",
                "clipboard",
                "-out",
                "-target",
                "UTF8_STRING",
            ]),
            (false, true) => c.args(["xclip", "-selection", "clipboard", "-in"]),
        };
        c.stderr(Stdio::null());
        c
    }
    fn fetch(wayland: bool) -> Option<String> {
        let mut p = Self::command(wayland, false)
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .spawn()
            .ok()?;
        let mut text = String::new();
        let read = p
            .stdout
            .take()?
            .take(MAX_TEXT as u64 + 1)
            .read_to_string(&mut text);
        let ok = p.wait().ok()?.success();
        (ok && read.is_ok() && text.len() <= MAX_TEXT && !text.contains('\0')).then_some(text)
    }
}
impl Desktop for Clipboard {
    fn active(&self, _: usize) -> bool {
        let Some(w) = self.selection() else {
            return false;
        };
        let mut c = self.cache.lock().unwrap();
        let now = Instant::now();
        if !c.busy && c.next.is_none_or(|t| t <= now) {
            if c.next
                .is_some_and(|t| now.saturating_duration_since(t) > Duration::from_secs(1))
            {
                c.initialized = false;
            }
            c.busy = true;
            c.next = Some(now + Duration::from_millis(250));
            let cache = self.cache.clone();
            tokio::task::spawn_blocking(move || {
                let value = Self::fetch(w);
                let mut c = cache.lock().unwrap();
                c.observe(value);
                c.busy = false;
            });
        }
        c.initialized
    }
    fn sequence(&self) -> u32 {
        self.cache.lock().unwrap().serial
    }
    fn read(&self, _: usize) -> Option<String> {
        self.cache.lock().unwrap().value.clone()
    }
    fn write(&self, _: usize, text: &str, expected: u32) -> Option<u32> {
        let w = self.selection()?;
        {
            let mut c = self.cache.lock().unwrap();
            if c.serial != expected || c.busy || text.len() > MAX_TEXT || text.contains('\0') {
                return None;
            }
            c.busy = true;
        }
        let result = (|| {
            let current = Self::fetch(w);
            if current.is_none()
                || current != self.cache.lock().unwrap().value
                || self.selection() != Some(w)
            {
                return None;
            }
            let mut p = Self::command(w, true)
                .stdin(Stdio::piped())
                .stdout(Stdio::null())
                .spawn()
                .ok()?;
            let wrote = p.stdin.take()?.write_all(text.as_bytes());
            (p.wait().ok()?.success() && wrote.is_ok()).then_some(())
        })();
        let mut c = self.cache.lock().unwrap();
        c.busy = false;
        result?;
        c.observe(Some(text.to_owned()));
        Some(c.serial)
    }
}
#[test]
fn ignores_initial_selection_and_echoes() {
    let mut c = Cache::default();
    c.observe(None);
    assert!(!c.initialized);
    for (value, expected) in [("existing", 0), ("next", 1), ("next", 1), ("", 2)] {
        c.observe(Some(value.into()));
        assert_eq!(c.serial, expected);
    }
    c.observe(None);
    c.observe(Some("restored".into()));
    assert_eq!(c.serial, 2);
}

#[test]
#[ignore = "requires an isolated Xvfb session with xclip"]
fn isolated_x11_selection_respects_generation_and_revocation() {
    assert_eq!(std::env::var("EVOPARSEQ_ISOLATED_X11").as_deref(), Ok("1"));
    let meters = Arc::new(Meters::default());
    let clipboard = Clipboard::new(meters.clone());
    assert!(clipboard.write(0, "blocked", 0).is_none());
    *meters.linux.target.lock().unwrap() = Some(Target::X11);
    let mut child = Clipboard::command(false, true)
        .stdin(Stdio::piped())
        .stdout(Stdio::null())
        .spawn()
        .unwrap();
    child.stdin.take().unwrap().write_all(b"initial").unwrap();
    assert!(child.wait().unwrap().success());
    clipboard
        .cache
        .lock()
        .unwrap()
        .observe(Clipboard::fetch(false));
    assert_eq!(clipboard.read(0).as_deref(), Some("initial"));
    assert_eq!(clipboard.write(0, "paired", 0), Some(1));
    assert_eq!(Clipboard::fetch(false).as_deref(), Some("paired"));
    assert_eq!(clipboard.write(0, "stale", 0), None);
    meters
        .linux
        .stop
        .store(true, std::sync::atomic::Ordering::Release);
    assert_eq!(clipboard.write(0, "revoked", 1), None);
    assert_eq!(Clipboard::fetch(false).as_deref(), Some("paired"));
}
