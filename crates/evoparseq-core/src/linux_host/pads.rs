use crate::gamepad::{Motors, Pad, Pads, IDLE};
use std::{
    ffi::c_void,
    ptr::NonNull,
    sync::{mpsc, Arc, Mutex},
    thread,
    time::{Duration, Instant},
};
unsafe extern "C" {
    fn epq_pad_open() -> *mut c_void;
    fn epq_pad_free(p: *mut c_void);
    fn epq_pad_feedback(p: *mut c_void) -> u16;
    fn epq_pad_send(p: *mut c_void, bits: u32, values: *const i32) -> bool;
}
fn axes(p: Pad) -> [i32; 8] {
    let [x, y, u, v] = p.axes;
    let bit = |n: u16| i32::from(p.buttons & n != 0);
    [
        x.into(),
        y.saturating_neg().into(),
        u.into(),
        v.saturating_neg().into(),
        p.triggers[0].into(),
        p.triggers[1].into(),
        bit(8) - bit(4),
        bit(2) - bit(1),
    ]
}
struct Device(NonNull<c_void>);
impl Drop for Device {
    fn drop(&mut self) {
        // SAFETY: each slot uniquely owns a device on this thread.
        unsafe { epq_pad_free(self.0.as_ptr()) }
    }
}
pub(crate) struct Worker {
    pub motors: Arc<Mutex<Motors>>,
    tx: Option<mpsc::SyncSender<Pads>>,
    thread: Option<thread::JoinHandle<()>>,
}
impl Worker {
    pub fn start() -> Option<Self> {
        std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .open("/dev/uinput")
            .ok()?;
        let (tx, rx) = mpsc::sync_channel::<Pads>(4);
        let motors = Arc::new(Mutex::new([0; 4]));
        let feedback = motors.clone();
        let thread = thread::Builder::new()
            .name("evoparseq-gamepads".into())
            .spawn(move || {
                let mut slots: [Option<Device>; 4] = Default::default();
                let mut last = Instant::now();
                loop {
                    let update = match rx.recv_timeout(Duration::from_millis(8)) {
                        Ok(s) => {
                            last = Instant::now();
                            Some(s)
                        }
                        Err(mpsc::RecvTimeoutError::Timeout) if last.elapsed() >= IDLE => {
                            Some([None; 4])
                        }
                        Err(mpsc::RecvTimeoutError::Timeout) => None,
                        Err(_) => break,
                    };
                    let mut levels = [0; 4];
                    for (i, d) in slots.iter_mut().enumerate() {
                        // SAFETY: devices never leave this thread. axes has eight
                        // signed values and is borrowed for the duration of send.
                        unsafe {
                            if let Some(pads) = update {
                                let Some(p) = pads[i] else {
                                    *d = None;
                                    continue;
                                };
                                if d.is_none() {
                                    *d = NonNull::new(epq_pad_open()).map(Device);
                                }
                                if d.as_ref().is_some_and(|dev| {
                                    !epq_pad_send(
                                        dev.0.as_ptr(),
                                        p.buttons.into(),
                                        axes(p).as_ptr(),
                                    )
                                }) {
                                    *d = None;
                                }
                            }
                            if let Some(dev) = d {
                                levels[i] = epq_pad_feedback(dev.0.as_ptr());
                            }
                        }
                    }
                    *feedback.lock().unwrap() = levels;
                }
            })
            .ok()?;
        Some(Self {
            tx: Some(tx),
            thread: Some(thread),
            motors,
        })
    }
    pub fn send(&self, pads: Pads) {
        if let Some(tx) = &self.tx {
            let _ = tx.try_send(pads);
        }
    }
}
impl Drop for Worker {
    fn drop(&mut self) {
        self.tx.take();
        if let Some(t) = self.thread.take() {
            let _ = t.join();
        }
    }
}
#[test]
fn translates_sticks_hats_and_triggers() {
    assert_eq!(
        axes(Pad {
            buttons: 9,
            triggers: [0, 255],
            axes: [4, i16::MIN, 3, 99]
        }),
        [4, 32767, 3, -99, 0, 255, 1, -1]
    );
    assert_eq!(axes(Pad::default()), [0; 8]);
}
