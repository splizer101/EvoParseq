//! Only the Linux desktop and driver boundary lives here. Media scheduling,
//! permissions, wire formats and connection recovery use the common host.
pub(crate) mod clipboard;
pub mod gpu;
pub mod identity;
#[cfg(feature = "devices")]
mod input;
pub(crate) mod sound;
#[cfg(feature = "devices")]
pub(crate) use input::InputWorker;
#[cfg(feature = "devices")]
pub(crate) mod pads;
use crate::{
    config::{EncoderIssue, Video, VideoCodec},
    control::LiveVideo,
    cursor::Sample,
    cursor_image::Image,
    media::{Meters, Source},
};
use anyhow::{bail, ensure, Context, Result};
use std::{
    cell::Cell,
    ffi::{c_char, c_void, CStr, CString},
    ptr::NonNull,
    sync::{
        atomic::{AtomicBool, Ordering},
        Arc, Mutex,
    },
    time::{Duration, Instant},
};

pub(crate) mod clock {
    pub fn now_100ns() -> anyhow::Result<u64> {
        let mut t = std::mem::MaybeUninit::uninit();
        // SAFETY: clock_gettime initializes t on success.
        let t = unsafe {
            if libc::clock_gettime(libc::CLOCK_MONOTONIC, t.as_mut_ptr()) != 0 {
                return Err(std::io::Error::last_os_error().into());
            }
            t.assume_init()
        };
        Ok(t.tv_sec as u64 * 10_000_000 + t.tv_nsec as u64 / 100)
    }
}
pub(crate) struct Observation(std::sync::mpsc::Sender<()>);
impl Drop for Observation {
    fn drop(&mut self) {
        let _ = self.0.send(());
    }
}
pub(crate) fn observe_load(latest: crate::load::Latest) -> Observation {
    let (stop, rx) = std::sync::mpsc::channel();
    std::thread::spawn(move || {
        let mut sampler = crate::load_linux::Sampler::default();
        loop {
            sampler.sample(Instant::now(), &latest);
            if !matches!(
                rx.recv_timeout(Duration::from_secs(1)),
                Err(std::sync::mpsc::RecvTimeoutError::Timeout)
            ) {
                break;
            }
        }
    });
    Observation(stop)
}
type Pointer = (Sample, Option<Arc<Image>>);
#[derive(Clone, Debug, PartialEq, Eq)]
pub(super) enum Target {
    X11,
    Portal(CString, u32),
    ViewOnly,
}
#[derive(Default)]
pub(crate) struct Output {
    slot: usize,
    input: bool,
    display: bool,
    gated: bool,
    pub stop: AtomicBool,
    target: Mutex<Option<Target>>,
    pointer: Mutex<Option<Pointer>>,
}
impl Output {
    pub fn new(slot: usize, input: bool, display: bool) -> Self {
        Self {
            slot,
            input,
            display,
            gated: true,
            ..Default::default()
        }
    }
    pub fn ready(&self) -> bool {
        !self.stop.load(Ordering::Acquire) && (!self.gated || self.target.lock().unwrap().is_some())
    }
    pub fn cursor(&self) -> Option<Pointer> {
        self.pointer.lock().unwrap().clone()
    }
}
#[no_mangle]
unsafe extern "C" fn epq_cancelled(p: *const AtomicBool) -> bool {
    // SAFETY: epq_source calls only during synchronous setup, with a live Arc<Meters>.
    unsafe { (*p).load(Ordering::Acquire) }
}
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
#[repr(u32)]
enum Backend {
    X11,
    Remote,
    Screen,
}
fn backend(choice: &str, wayland: bool, x11: bool) -> Result<Backend> {
    match choice {
        "auto" if wayland => Ok(Backend::Remote),
        "auto" | "x11" if x11 && !wayland => Ok(Backend::X11),
        "portal" => Ok(Backend::Remote),
        "screencast" => Ok(Backend::Screen),
        _ => bail!("no compatible desktop session; run on Xorg or use the Wayland portal"),
    }
}
// A remote request for a private or grouped output must never implicitly
// select the physical desktop. Only the local owner can assign RandR names.
fn monitor(choice: Option<&str>, slot: usize, virtual_output: bool) -> Result<Option<CString>> {
    let Some(value) = choice else {
        ensure!(
            !virtual_output && slot == 0,
            "set EVOPARSEQ_X11_VIRTUAL_OUTPUTS to approved RandR monitors"
        );
        return Ok(None);
    };
    let names: Vec<_> = value.split(',').map(str::trim).collect();
    ensure!(
        names.len() <= if virtual_output { 3 } else { 1 },
        "invalid X11 monitor count"
    );
    for (index, name) in names.iter().enumerate() {
        ensure!(
            !name.is_empty() && name.len() <= 255 && !names[..index].contains(name),
            "invalid or duplicate X11 monitor"
        );
    }
    ensure!(
        !virtual_output || !names.contains(&"auto") || names.len() == 1,
        "an automatic Xorg monitor must be the only virtual assignment"
    );
    let name = names
        .get(slot)
        .context("no X11 monitor assigned to this display slot")?;
    Ok(Some(CString::new(*name)?))
}
fn environment() -> Result<Backend> {
    let wayland = std::env::var_os("WAYLAND_DISPLAY").is_some()
        || std::env::var("XDG_SESSION_TYPE").as_deref() == Ok("wayland");
    backend(
        &std::env::var("EVOPARSEQ_CAPTURE").unwrap_or_else(|_| "auto".into()),
        wayland,
        std::env::var_os("DISPLAY").is_some(),
    )
}
#[repr(C)]
struct Config {
    width: u32,
    height: u32,
    fps: u32,
    bitrate: u32,
    codec: u32,
    ten: u32,
    hdr: u32,
    chroma: u32,
    rows: u32,
    evo: u32,
    vendor: u32,
}
impl Config {
    fn new(request: LiveVideo, vendor: u32) -> Result<Self> {
        let v = request.validate()?.video;
        ensure!(!v.full_chroma || vendor == 0x10de, EncoderIssue::Chroma);
        ensure!(
            (!v.evohevc || vendor == 0x10de)
                && (v.codec != VideoCodec::Av1 || matches!(vendor, 0x8086 | 0x10de | 0x1002)),
            EncoderIssue::Unsupported(v.codec)
        );
        Ok(Self {
            width: v.width,
            height: v.height,
            fps: v.fps,
            bitrate: v.bitrate,
            codec: v.codec as u32,
            ten: v.is_10bit().into(),
            hdr: v.hdr.into(),
            chroma: v.full_chroma.into(),
            rows: if v.codec == VideoCodec::H264 {
                request.slice_rows
            } else {
                0
            },
            evo: v.evohevc.into(),
            vendor,
        })
    }
}
#[repr(C)]
#[derive(Default)]
struct Cursor {
    x: i32,
    y: i32,
    width: u32,
    height: u32,
    hot_x: u32,
    hot_y: u32,
    serial: u32,
    argb: *const u32,
}
#[repr(C)]
#[derive(Default)]
struct Picture {
    data: *const u8,
    size: usize,
    session: *const c_char,
    node: u32,
    embedded: u32,
    acquire_us: u32,
    encode_us: u32,
    left: i32,
    top: i32,
    width: i32,
    height: i32,
    cursor: Cursor,
}
/// NVENC header version and AAC runtime presence. Actual encoding needs a compatible driver.
pub fn build_features() -> (u32, bool, bool) {
    // SAFETY: nullary native probes return values without opening a device.
    unsafe { (epq_nv_api(), epq_has_aac(), epq_vpl_available()) }
}
unsafe extern "C" {
    fn epq_vpl_available() -> bool;
    fn epq_nv_api() -> u32;
    fn epq_has_aac() -> bool;
    fn epq_new() -> *mut c_void;
    fn epq_free(p: *mut c_void);
    fn epq_error(p: *mut c_void) -> *const c_char;
    fn epq_config(p: *mut c_void, cfg: *const Config, path: *const c_char) -> i32;
    fn epq_source(
        p: *mut c_void,
        backend: Backend,
        slot: u32,
        fps: u32,
        mode: u32,
        stop: *const AtomicBool,
        monitor: *const c_char,
        expand: bool,
        timing: bool,
    ) -> i32;
    fn epq_poll(p: *mut c_void, out: *mut Picture, force: bool, rate: u32) -> i32;
}
struct Handle(NonNull<c_void>);
impl Handle {
    fn allocate() -> Result<Self> {
        // SAFETY: the constructor returns a unique owned handle or null.
        Ok(Self(
            NonNull::new(unsafe { epq_new() }).context("allocate capture")?,
        ))
    }
    fn check(&self, status: i32) -> Result<bool> {
        if status < 0 {
            // SAFETY: capture owns this error string until its next call.
            let error = unsafe { CStr::from_ptr(epq_error(self.0.as_ptr())) }.to_string_lossy();
            bail!("Linux desktop: {error}");
        }
        Ok(status > 0)
    }
    fn configure(&self, v: LiveVideo, card: &gpu::Adapter) -> Result<u32> {
        let cfg = Config::new(v, card.preference.vendor_id)?;
        let path = CString::new(card.path.as_os_str().as_encoded_bytes())?;
        // SAFETY: all inputs are borrowed only for this synchronous call.
        self.check(unsafe { epq_config(self.0.as_ptr(), &cfg, path.as_ptr()) })?;
        Ok(cfg.rows)
    }
}
impl Drop for Handle {
    fn drop(&mut self) {
        // SAFETY: unique native owner, dropped on the capture thread.
        unsafe { epq_free(self.0.as_ptr()) }
    }
}
pub struct Desktop {
    handle: Handle,
    meters: Arc<Meters>,
    card: gpu::Adapter,
    video: Video,
    backend: Backend,
    force: Cell<bool>,
    rate: u32,
    epoch: u32,
    started: Instant,
    stamp: Option<u64>,
    next: Instant,
    mode: u8,
    match_size: bool,
    reopen: bool,
    cursor_serial: Option<u32>,
}
impl Desktop {
    /// Open and release an encoder on one exact adapter without a desktop,
    /// pairing, a listener or a capture prompt. Import and frame submission
    /// still need a real capture session.
    pub fn probe_encoder(card: &gpu::Adapter, video: Video) -> Result<()> {
        let request = LiveVideo {
            video: video.validate()?,
            slice_rows: 0,
        };
        Handle::allocate()?.configure(request, card)?;
        Ok(())
    }
    pub fn open(video: Video, meters: Arc<Meters>) -> Result<Self> {
        video.validate()?;
        let mut backend = environment()?;
        ensure!(
            !video.hdr || backend != Backend::X11,
            EncoderIssue::HdrFormat
        );
        if backend == Backend::Remote && !meters.linux.input {
            backend = Backend::Screen;
        }
        let handle = Handle::allocate()?;
        let request = LiveVideo {
            video,
            slice_rows: meters.slice_rows.load(Ordering::Relaxed),
        };
        let mut selected = Err(anyhow::anyhow!("no compatible hardware encoder"));
        for card in gpu::candidates(gpu::enumerate()?, meters.encoder.as_ref())? {
            match handle.configure(request, &card) {
                Ok(rows) => {
                    meters.slice_rows.store(rows, Ordering::Release);
                    selected = Ok(card);
                    break;
                }
                Err(err) => selected = Err(err),
            }
        }
        let card = selected.map_err(|err| {
            if err.is::<EncoderIssue>() {
                err
            } else {
                err.context(EncoderIssue::startup(video, true))
            }
        })?;
        *meters.active_gpu.lock().unwrap() = Some(card.preference.luid);
        let mut this = Self {
            handle,
            meters,
            card,
            video,
            backend,
            force: Cell::new(true),
            rate: video.bitrate,
            epoch: 0,
            started: Instant::now(),
            stamp: None,
            next: Instant::now(),
            mode: 0,
            match_size: false,
            reopen: false,
            cursor_serial: None,
        };
        this.switch(this.meters.desired.load(Ordering::Acquire))?;
        Ok(this)
    }
    fn switch(&mut self, mode: u8) -> Result<()> {
        let m = &self.meters;
        m.capture_progress.preparing();
        *m.linux.target.lock().unwrap() = None;
        *m.output.lock().unwrap() = None;
        *m.linux.pointer.lock().unwrap() = None;
        self.cursor_serial = None;
        let name = if self.backend == Backend::X11 {
            let key = if mode == 2 {
                "EVOPARSEQ_X11_VIRTUAL_OUTPUTS"
            } else {
                "EVOPARSEQ_X11_MONITOR"
            };
            let configured = std::env::var_os(key)
                .map(|v| {
                    v.into_string()
                        .map_err(|_| anyhow::anyhow!("invalid monitor name"))
                })
                .transpose()?;
            monitor(configured.as_deref(), m.linux.slot, mode == 2)?
        } else {
            None
        };
        let expand = mode == 2 && name.as_ref().is_some_and(|n| n.as_bytes() == b"auto");
        ensure!(!expand || m.linux.display, "display changes are disabled");
        let timing = self.backend == Backend::X11
            && m.linux.display
            && mode == 3
            && std::env::var("EVOPARSEQ_X11_MATCH_MODE").as_deref() == Ok("1");
        // SAFETY: both the monitor name and cancellation flag remain valid during setup.
        self.handle.check(unsafe {
            epq_source(
                self.handle.0.as_ptr(),
                self.backend,
                m.linux.slot as u32,
                self.video.fps,
                u32::from(mode),
                &m.linux.stop,
                name.as_ref().map_or(std::ptr::null(), |v| v.as_ptr()),
                expand,
                timing,
            )
        })?;
        self.started = Instant::now();
        self.mode = mode;
        self.match_size = expand || timing;
        self.reopen = false;
        self.next = Instant::now();
        self.stamp = None;
        self.force.set(true);
        self.epoch = self.epoch.wrapping_add(1);
        m.capture_progress.waiting();
        Ok(())
    }
    fn pointer(&mut self, c: &Cursor) {
        if c.argb.is_null() || !(1..=256).contains(&c.width) || !(1..=256).contains(&c.height) {
            return;
        }
        let mut state = self.meters.linux.pointer.lock().unwrap();
        if self.cursor_serial != Some(c.serial) {
            // SAFETY: the XFixes reply and validated width x height plane are
            // owned by the adapter until the next poll.
            let pixels =
                unsafe { std::slice::from_raw_parts(c.argb, (c.width * c.height) as usize) };
            let visible = pixels.iter().any(|p| p >> 24 != 0);
            let image = Image {
                width: c.width as u16,
                height: c.height as u16,
                hotspot: (c.hot_x as u16, c.hot_y as u16),
                color: pixels.iter().flat_map(|p| p.to_le_bytes()).collect(),
                mask: vec![0; (c.width.div_ceil(32) * 4 * c.height) as usize],
            };
            *state = Some((
                Sample::new(visible, None),
                (visible && image.validate().is_ok()).then(|| Arc::new(image)),
            ));
            self.cursor_serial = Some(c.serial);
        }
        if let Some((sample, _)) = &mut *state {
            sample.position = Some((c.x, c.y));
        }
    }
}
impl Drop for Desktop {
    fn drop(&mut self) {
        // Withdraw device access immediately on a portal close or encoder error,
        // even when the sender is still draining a final compressed packet.
        *self.meters.linux.target.lock().unwrap() = None;
        *self.meters.linux.pointer.lock().unwrap() = None;
        *self.meters.output.lock().unwrap() = None;
    }
}
impl Source for Desktop {
    fn epoch(&self) -> u32 {
        self.epoch
    }
    fn timestamp_us(&self) -> Option<u64> {
        self.stamp
    }
    fn request_keyframe(&self) -> Result<()> {
        self.force.set(true);
        Ok(())
    }
    fn set_bitrate(&mut self, rate: u32) -> Result<()> {
        self.rate = rate.min(self.video.bitrate);
        Ok(())
    }
    fn slice_rows(&self) -> u32 {
        self.meters.slice_rows.load(Ordering::Acquire)
    }
    fn configure(&mut self, v: LiveVideo) -> Result<()> {
        ensure!(
            v.video.hdr == self.video.hdr,
            "reconnect to renegotiate desktop color"
        );
        // Congestion control and client rate changes share the in-place driver update.
        if v.slice_rows == self.slice_rows()
            && (Video {
                bitrate: v.video.bitrate,
                ..self.video
            }) == v.video
        {
            v.validate()?;
            self.video = v.video;
            return self.set_bitrate(v.video.bitrate);
        }
        let rows = self.handle.configure(v, &self.card)?;
        self.meters.slice_rows.store(rows, Ordering::Release);
        self.reopen |= self.match_size
            && (self.video.width, self.video.height, self.video.fps)
                != (v.video.width, v.video.height, v.video.fps);
        self.video = v.video;
        self.rate = self.video.bitrate;
        self.force.set(true);
        self.epoch = self.epoch.wrapping_add(1);
        Ok(())
    }
    fn poll(&mut self) -> Result<Option<Vec<u8>>> {
        let mode = self.meters.desired.load(Ordering::Acquire);
        if self.mode != mode || self.reopen {
            self.switch(mode)?;
            return Ok(None);
        }
        let wait = self.next.saturating_duration_since(Instant::now());
        if !wait.is_zero() {
            std::thread::sleep(wait.min(Duration::from_millis(16)));
            if Instant::now() < self.next {
                return Ok(None);
            }
        }
        let start = Instant::now();
        let mut frame = Picture::default();
        // SAFETY: no concurrent access. All returned buffers are borrowed
        // until the next poll and copied before returning to the media worker.
        if !self.handle.check(unsafe {
            epq_poll(
                self.handle.0.as_ptr(),
                &mut frame,
                self.force.get(),
                self.rate,
            )
        })? {
            if self.stamp.is_some() {
                self.pointer(&frame.cursor);
            } else {
                self.meters.capture_progress.timeout();
                ensure!(
                    self.started.elapsed() < Duration::from_secs(12),
                    "no PipeWire DMA-BUF received"
                );
            }
            return Ok(None);
        }
        ensure!(
            !frame.data.is_null() && (1..=crate::protocol::MAX_FRAME).contains(&frame.size),
            "invalid hardware access unit"
        );
        self.force.set(false);
        self.stamp = Some((clock::now_100ns()? / 10).saturating_sub(u64::from(frame.encode_us)));
        self.pointer(&frame.cursor);
        let m = &self.meters;
        self.next = crate::deadline::next_capture(
            self.next,
            start,
            Duration::from_nanos(1_000_000_000 / u64::from(self.video.fps)),
        ) + Duration::from_micros(m.take_spacing().into());
        m.capture_progress.captured();
        m.capture.store(frame.acquire_us, Ordering::Relaxed);
        m.acquire_peak
            .fetch_max(frame.acquire_us, Ordering::Relaxed);
        m.record_encode(frame.encode_us);
        m.set_cursor_composition(if frame.embedded != 0 { 1 } else { 2 });
        ensure!(frame.width > 0 && frame.height > 0, "invalid desktop size");
        *m.output.lock().unwrap() = Some([
            frame.left,
            frame.top,
            frame
                .left
                .checked_add(frame.width)
                .context("output bounds")?,
            frame
                .top
                .checked_add(frame.height)
                .context("output bounds")?,
        ]);
        let mut target = m.linux.target.lock().unwrap();
        if target.is_none() {
            *target = Some(match self.backend {
                Backend::X11 => Target::X11,
                Backend::Screen => Target::ViewOnly,
                // SAFETY: session is a NUL-terminated portal handle owned by the source.
                Backend::Remote => Target::Portal(
                    unsafe { CStr::from_ptr(frame.session) }.to_owned(),
                    frame.node,
                ),
            });
        }
        m.active
            .store(if self.mode == 2 { 2 } else { 0 }, Ordering::Release);
        // SAFETY: the nonempty compressed bitstream is owned by Capture.
        Ok(Some(
            unsafe { std::slice::from_raw_parts(frame.data, frame.size) }.to_vec(),
        ))
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn private_and_grouped_displays_require_distinct_explicit_randr_names() {
        assert_eq!(monitor(None, 0, false).unwrap(), None);
        assert!(monitor(None, 0, true).is_err());
        assert!(monitor(Some("a"), 1, true).is_err());
        for bad in ["", "a,", "a,a", "a,b,c,d"] {
            assert!(monitor(Some(bad), 0, true).is_err());
        }
        assert!(monitor(Some("a,b"), 0, false).is_err());
        assert!(monitor(Some("auto"), 0, true).is_ok());
        assert!(monitor(Some("auto"), 1, true).is_err());
        assert!(monitor(Some("auto,b"), 0, true).is_err());
        assert_eq!(
            monitor(Some("a, b"), 1, true).unwrap().unwrap().as_bytes(),
            b"b"
        );
    }
    #[test]
    fn no_device_access_before_consent_or_after_shutdown() {
        let output = Output::new(1, true, false);
        assert!(!output.ready());
        *output.target.lock().unwrap() = Some(Target::X11);
        assert!(output.ready());
        output.stop.store(true, Ordering::Release);
        assert!(!output.ready());
    }
    #[test]
    fn unavailable_encoder_returns_a_driver_error_across_the_native_boundary() {
        let handle = Handle::allocate().unwrap();
        let card = gpu::adapter(
            "/nonexistent-evoparseq-test/renderD128".into(),
            std::path::Path::new("/fixture/one"),
        );
        let error = Desktop::probe_encoder(&card, Video::default()).unwrap_err();
        assert!(error.to_string().contains("cannot open DRM render node"));
        assert!(
            Desktop::probe_encoder(
                &card,
                Video {
                    width: 0,
                    ..Video::default()
                }
            )
            .unwrap_err()
            .to_string()
                != error.to_string()
        );
        assert!(handle
            .configure(LiveVideo::default(), &card)
            .unwrap_err()
            .to_string()
            .contains("cannot open DRM render node"));
    }
    #[test]
    fn never_capture_xwayland_as_the_desktop() {
        assert_eq!(backend("auto", true, true).unwrap(), Backend::Remote);
        assert!(backend("x11", true, true).is_err());
        assert_eq!(backend("auto", false, true).unwrap(), Backend::X11);
        assert_eq!(backend("screencast", true, false).unwrap(), Backend::Screen);
        assert!(backend("auto", false, false).is_err());
        assert!(backend("other", true, true).is_err());
    }
    #[test]
    fn profiles_are_not_silently_downgraded() {
        let mut v = LiveVideo {
            slice_rows: 3,
            ..Default::default()
        };
        assert_eq!(Config::new(v, 0x8086).unwrap().rows, 3);
        v.video.codec = VideoCodec::Hevc;
        v.video.ten_bit = true;
        v.video.full_chroma = true;
        assert!(Config::new(v, 0x1002).is_err());
        let c = Config::new(v, 0x10de).unwrap();
        assert_eq!((c.rows, c.ten, c.chroma), (0, 1, 1));
        v.video.hdr = true;
        let hdr = Config::new(v, 0x10de).unwrap();
        assert_eq!((hdr.ten, hdr.hdr, hdr.codec), (1, 1, 2));
        v.video.hdr = false;
        v.video.full_chroma = false;
        v.video.codec = VideoCodec::Av1;
        assert!(Config::new(v, 0xabcd).is_err());
        assert_eq!(Config::new(v, 0x1002).unwrap().codec, 3);
        assert_eq!(Config::new(v, 0x8086).unwrap().codec, 3);
        assert_eq!(Config::new(v, 0x10de).unwrap().codec, 3);
    }
}
