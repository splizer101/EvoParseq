use super::Target;
use crate::{
    control::{display_count, split_x, State, ABSOLUTE, RELATIVE},
    media::Meters,
};
use anyhow::{ensure, Context, Result};
use std::{
    ffi::{c_char, c_void},
    sync::{
        atomic::{AtomicU64, AtomicU8, Ordering},
        Arc, Condvar, Mutex,
    },
    thread,
    time::{Duration, Instant},
};
include!("../input_worker.rs");
unsafe extern "C" {
    fn epq_xopen() -> *mut c_void;
    fn epq_xclose(x: *mut c_void);
    fn epq_xtest(x: *mut c_void, event: i32, key: i32, dx: i32, dy: i32) -> bool;
    fn epq_notify(
        session: *const c_char,
        node: u32,
        event: i32,
        key: i32,
        dx: i32,
        dy: i32,
    ) -> bool;
}
// Wire keys are Set 1 with bit 7 for E0; evdev is layout independent.
fn evdev(sc: usize) -> Option<i32> {
    Some(match sc {
        1..=83 | 86..=88 => sc as i32,
        100..=110 => sc as i32 + 83,
        118 => 194,
        0x9c => 96,
        0x9d => 97,
        0xb5 => 98,
        0xb7 => 99,
        0xb8 => 100,
        0xc5 => 119,
        0xc7 => 102,
        0xc8 => 103,
        0xc9 => 104,
        0xcb => 105,
        0xcd => 106,
        0xcf => 107,
        0xd0 => 108,
        0xd1 => 109,
        0xd2 => 110,
        0xd3 => 111,
        0xdb => 125,
        0xdc => 126,
        0xdd => 127,
        0xa0 => 113,
        0xae => 114,
        0xb0 => 115,
        0x90 => 165,
        0x99 => 163,
        0xa2 => 164,
        0xa4 => 166,
        _ => return None,
    })
}
fn movement(old: State, new: State) -> (i32, i32) {
    if old.input != RELATIVE || new.input != RELATIVE {
        return (0, 0);
    }
    (
        new.x.wrapping_sub(old.x) as i16 as i32,
        new.y.wrapping_sub(old.y) as i16 as i32,
    )
}
#[derive(Default)]
struct Seat {
    previous: State,
    transition: crate::control::DesktopTransition,
    guard: PointerGuard,
    target: Option<Target>,
    x: *mut c_void,
}
impl Seat {
    fn open(s: State) -> Result<Self> {
        let mut previous = s;
        previous.release();
        Ok(Self {
            previous,
            transition: Default::default(),
            guard: PointerGuard::default(),
            target: None,
            x: std::ptr::null_mut(),
        })
    }
    fn event(&self, event: i32, key: i32, x: i32, y: i32) -> Result<()> {
        // SAFETY: the X connection is local to this seat. The portal session
        // object path lives through the synchronous D-Bus call.
        let ok = unsafe {
            match &self.target {
                Some(Target::X11) => {
                    let (t, detail) = match event {
                        2 | 3 => (event, key + 8),
                        4 | 5 => (
                            event,
                            match key {
                                272 => 1,
                                273 => 3,
                                274 => 2,
                                _ => anyhow::bail!("bad button"),
                            },
                        ),
                        7 => (6, 1),
                        8 => {
                            let button = if key > 0 { 4 } else { 5 };
                            for _ in 0..key.abs() {
                                ensure!(
                                    epq_xtest(self.x, 4, button, 0, 0)
                                        && epq_xtest(self.x, 5, button, 0, 0),
                                    "wheel failed"
                                );
                            }
                            return Ok(());
                        }
                        _ => (event, key),
                    };
                    epq_xtest(self.x, t, detail, x, y)
                }
                Some(Target::Portal(path, node)) => {
                    event == 0 || epq_notify(path.as_ptr(), *node, event, key, x, y)
                }
                _ => false,
            }
        };
        ensure!(ok, "input session unavailable");
        Ok(())
    }
    fn keys(&mut self, s: State) -> Result<()> {
        if self.previous.keys != s.keys {
            for i in 0..256 {
                let down = s.pressed(i);
                if down != self.previous.pressed(i) {
                    if let Some(key) = evdev(i) {
                        self.event(if down { 2 } else { 3 }, key, 0, 0)?;
                    }
                    self.previous.key(i, down);
                }
            }
        }
        Ok(())
    }
    fn buttons(&mut self, s: State) -> Result<()> {
        for i in 0..3 {
            let bit = 1 << i;
            if (self.previous.buttons ^ s.buttons) & bit != 0 {
                self.event(if s.buttons & bit != 0 { 4 } else { 5 }, 272 + i, 0, 0)?;
                self.previous.buttons ^= bit;
            }
        }
        Ok(())
    }
    fn release(&mut self) {
        let _ = self.keys(State::default());
        let _ = self.buttons(State::default());
        let _ = self.event(0, 0, 0, 0);
    }
    fn sync(&mut self, mut s: State, m: &Meters) -> Result<()> {
        let count = display_count(s.display);
        let (local_x, slot) = if s.input == ABSOLUTE && s.x != 0 {
            split_x(s.x, count)
        } else {
            (
                0,
                usize::from(m.pointer_output.load(Ordering::Acquire)).min(count - 1),
            )
        };
        let other = if slot == 0 {
            None
        } else {
            Some(
                m.companions
                    .lock()
                    .unwrap()
                    .get(slot - 1)
                    .context("output not ready")?
                    .clone(),
            )
        };
        let output = other.as_deref().unwrap_or(m);
        let target = output
            .linux
            .target
            .lock()
            .unwrap()
            .clone()
            .context("desktop not ready")?;
        ensure!(target != Target::ViewOnly, "view-only stream");
        let switched = self.target.is_some() && self.target.as_ref() != Some(&target);
        self.transition.filter(switched, &mut s);
        if self.target.as_ref() != Some(&target) {
            if self.target.is_some() {
                self.release();
            }
            if target == Target::X11 && self.x.is_null() {
                // SAFETY: paired with xclose on this thread.
                self.x = unsafe { epq_xopen() };
                ensure!(!self.x.is_null(), "XTEST unavailable");
            }
            self.target = Some(target);
        }
        self.keys(s)?;
        let mut steps = s.wheel.wrapping_sub(self.previous.wheel).clamp(-32, 32);
        if s.input == ABSOLUTE {
            let bounds = *output.output.lock().unwrap();
            let point = bounds.and_then(|r| physical(r, local_x, s.y));
            self.guard.filter(*m.output.lock().unwrap(), &mut s);
            if let Some((x, y)) = point.filter(|_| s.x != 0) {
                if self.previous.input != ABSOLUTE
                    || (s.x, s.y, s.display)
                        != (self.previous.x, self.previous.y, self.previous.display)
                    || s.buttons & !self.previous.buttons != 0
                    || steps != 0
                {
                    self.event(6, 0, x, y)?;
                    m.pointer_output.store(slot as u8, Ordering::Release);
                }
            } else {
                s.buttons = 0;
                steps = 0;
            }
        } else {
            let (x, y) = movement(self.previous, s);
            if (x, y) != (0, 0) {
                self.event(7, 0, x, y)?;
            }
        }
        self.buttons(s)?;
        if steps != 0 {
            self.event(8, steps.into(), 0, 0)?;
        }
        self.event(0, 0, 0, 0)?;
        self.previous = s;
        Ok(())
    }
}
impl Drop for Seat {
    fn drop(&mut self) {
        self.release();
        // SAFETY: xopen created this connection or it is null (delete nullptr).
        unsafe { epq_xclose(self.x) }
    }
}
#[test]
fn relative_wrap_and_desktop_transition() {
    let a = State {
        input: RELATIVE,
        x: 65534,
        y: 1,
        ..Default::default()
    };
    let b = State {
        x: 1,
        y: 65534,
        ..a
    };
    assert_eq!(movement(a, b), (3, -3));
    assert_eq!(
        movement(
            State {
                input: ABSOLUTE,
                ..a
            },
            b
        ),
        (0, 0)
    );
    assert_eq!(physical([-100, 12, 100, 64], 1, 65535), Some((-100, 63)));
    assert_eq!(physical([0, 0, 64, 64], 0, 1), None);
}
#[test]
fn make_codes_include_modifiers_keypad_and_media() {
    for (key, code) in [
        (30, 30),
        (0x9d, 97),
        (0xdb, 125),
        (0x9c, 96),
        (0xb0, 115),
        (0xd3, 111),
        (118, 194),
    ] {
        assert_eq!(evdev(key), Some(code));
    }
    assert_eq!(evdev(255), None);
}

#[test]
#[ignore = "requires an isolated Xvfb session with XTEST and xdotool"]
fn isolated_x11_pointer_tracks_the_selected_output() {
    assert_eq!(std::env::var("EVOPARSEQ_ISOLATED_X11").as_deref(), Ok("1"));
    let meters = Meters::default();
    *meters.output.lock().unwrap() = Some([100, 100, 301, 401]);
    let sample = State {
        input: ABSOLUTE,
        x: u16::MAX,
        y: u16::MAX,
        ..Default::default()
    };
    let mut seat = Seat::open(State::default()).unwrap();
    assert!(seat.sync(sample, &meters).is_err());
    *meters.linux.target.lock().unwrap() = Some(Target::ViewOnly);
    assert!(seat.sync(sample, &meters).is_err());
    *meters.linux.target.lock().unwrap() = Some(Target::X11);
    seat.sync(sample, &meters).unwrap();
    let read = |a: &str| {
        let output = std::process::Command::new("xdotool")
            .args(["getmouselocation", "--shell"])
            .output()
            .unwrap();
        assert!(output.status.success());
        String::from_utf8(output.stdout)
            .unwrap()
            .lines()
            .any(|line| line == a)
    };
    assert!(read("X=300") && read("Y=400"));
    let relative = State {
        input: RELATIVE,
        x: 0,
        y: 0,
        ..sample
    };
    seat.sync(relative, &meters).unwrap();
    seat.sync(
        State {
            x: 6,
            y: u16::MAX,
            ..relative
        },
        &meters,
    )
    .unwrap();
    assert!(read("X=306") && read("Y=399"));
}
