// Shared by the platform Seat adapters. Drops held inputs on inactivity.
// 0 is reserved for an invalid position (focus loss or no pointer yet).
fn physical(rect: [i32; 4], x: u16, y: u16) -> Option<(i32, i32)> {
    let axis = |start: i32, end: i32, n: u16| {
        if start >= end || n == 0 {
            return None;
        }
        let span = i64::from(end) - i64::from(start) - 1;
        Some((i64::from(start) + (i64::from(n - 1) * span + 32767) / 65534) as i32)
    };
    Some((axis(rect[0], rect[2], x)?, axis(rect[1], rect[3], y)?))
}

// Each snapshot includes held keys/buttons and cumulative pointer counters.
// Under pressure prefer the latest state over replaying a stale backlog.
struct Pending {
    queue: Mutex<Option<std::collections::VecDeque<State>>>,
    wake: Condvar,
}
impl Pending {
    fn new() -> Self {
        Self {
            queue: Mutex::new(Some(Default::default())),
            wake: Condvar::new(),
        }
    }
    fn send(&self, state: State) {
        if let Some(q) = self.queue.lock().unwrap().as_mut() {
            if state.input == 0 || q.len() >= 64 {
                q.clear();
            }
            q.push_back(state);
            self.wake.notify_one();
        }
    }
    fn next(&self, timeout: Duration) -> Option<(State, bool)> {
        let (mut guard, _) = self
            .wake
            .wait_timeout_while(self.queue.lock().unwrap(), timeout, |queue| {
                queue.as_ref().is_some_and(|q| q.is_empty())
            })
            .unwrap();
        let state = guard.as_mut()?.pop_front();
        Some((state.unwrap_or_default(), state.is_none()))
    }
    fn close(&self) {
        *self.queue.lock().unwrap() = None;
        self.wake.notify_one();
    }
}

#[derive(Default)]
struct InputStatus {
    mode: AtomicU8,
    failures: AtomicU64,
    recoveries: AtomicU64,
}
#[derive(Default)]
struct WorkerTimings {
    since: Duration,
    peak_wait: Duration,
    peak_apply: Duration,
    samples: u64,
}

impl WorkerTimings {
    fn record(&mut self, wait: Duration, apply: Duration, now: Duration) {
        self.peak_wait = self.peak_wait.max(wait);
        self.peak_apply = self.peak_apply.max(apply);
        self.samples += 1;
        if now.saturating_sub(self.since) >= Duration::from_secs(2) {
            log::info!(target:crate::diagnostics::TARGET,"input_worker samples={} idle_wait_peak_us={} apply_peak_us={}",self.samples,self.peak_wait.as_micros(),self.peak_apply.as_micros());
            *self = Self {
                since: now,
                ..Self::default()
            };
        }
    }
}

#[test]
fn input_worker_peaks_reset_between_windows() {
    let mut stats = WorkerTimings::default();
    let ms = Duration::from_millis;
    stats.record(ms(150), ms(1), ms(150));
    stats.record(ms(5), ms(20), ms(175));
    assert_eq!((stats.peak_wait, stats.peak_apply), (ms(150), ms(20)));
    assert_eq!(stats.samples, 2);
    stats.record(ms(2), ms(1), ms(2000));
    assert_eq!(stats.samples, 0);
    stats.record(ms(3), ms(2), ms(2010));
    assert_eq!((stats.peak_wait, stats.peak_apply), (ms(3), ms(2)));
}

pub struct InputWorker {
    sender: Arc<Pending>,
    thread: Option<thread::JoinHandle<()>>,
    status: Arc<InputStatus>,
}
impl InputWorker {
    pub fn spawn(meters: Arc<Meters>) -> Self {
        let tx = Arc::new(Pending::new());
        let rx = tx.clone();
        let status = Arc::new(InputStatus::default());
        let active = status.clone();
        let thread = thread::spawn(move || {
            use crate::control::{InputEvent, InputSession};
            let mut session = InputSession::default();
            let start = Instant::now();
            let mut wait_start = start;
            let mut timings = WorkerTimings::default();
            while let Some((state, expired)) = rx.next(Duration::from_millis(750)) {
                let ready = Instant::now();
                let connected = session.device.is_some();
                if expired && connected {
                    log::warn!(target:crate::diagnostics::TARGET,"input_worker reason=heartbeat_timeout wait_us={}",ready.duration_since(wait_start).as_micros());
                }
                let event = session.apply(
                    state,
                    start.elapsed().as_micros().min(u64::MAX as u128) as u64,
                    Seat::open,
                    |device, s| device.sync(s, &meters),
                );
                let elapsed = ready.elapsed();
                if connected || session.device.is_some() || !expired {
                    timings.record(
                        ready.duration_since(wait_start),
                        elapsed,
                        ready.duration_since(start),
                    );
                }
                if connected != session.device.is_some() {
                    log::info!(target:crate::diagnostics::TARGET,"hid_seat connected={} expired={} apply_us={}",session.device.is_some(),expired,elapsed.as_micros());
                }
                match event {
                    InputEvent::OpenFailed | InputEvent::SyncFailed => {
                        active.failures.fetch_add(1, Ordering::Relaxed);
                        log::warn!(target:crate::diagnostics::TARGET,"input_device state=unavailable operation={} retry_ms=250",if event==InputEvent::OpenFailed{"open"}else{"sync"});
                    }
                    InputEvent::Recovered => {
                        active.recoveries.fetch_add(1, Ordering::Relaxed);
                        log::info!(target:crate::diagnostics::TARGET,"input_device state=recovered");
                    }
                    InputEvent::None => {}
                }
                active.mode.store(
                    if session.device.is_some() {
                        state.input
                    } else {
                        0
                    },
                    Ordering::Relaxed,
                );
                wait_start = Instant::now();
            }
            if session.device.is_some() {
                log::info!(target:crate::diagnostics::TARGET,"hid_seat connected=false reason=session_end");
            }
        });
        Self {
            sender: tx,
            thread: Some(thread),
            status,
        }
    }
    pub fn mode(&self) -> u8 {
        self.status.mode.load(Ordering::Relaxed)
    }
    pub fn health(&self) -> crate::control::InputHealth {
        crate::control::InputHealth {
            failures: self.status.failures.load(Ordering::Relaxed),
            recoveries: self.status.recoveries.load(Ordering::Relaxed),
        }
    }
    pub fn send(&self, s: State) {
        self.sender.send(s);
    }
}
impl Drop for InputWorker {
    fn drop(&mut self) {
        self.sender.close();
        if let Some(t) = self.thread.take() {
            let _ = t.join();
        }
    }
}
#[derive(Default)]
struct PointerGuard {
    output: Option<[i32; 4]>,
    blocked: u8,
}

impl PointerGuard {
    // An interrupted drag must not turn into a fresh press on another display.
    fn filter(&mut self, output: Option<[i32; 4]>, state: &mut State) -> bool {
        let changed = self.output != output;
        let ready = changed && output.is_some();
        self.blocked &= state.buttons;
        if output.is_none() || (self.output.is_some() && changed) {
            self.blocked |= state.buttons;
        }
        self.output = output;
        if output.is_none() || self.blocked != 0 {
            state.x = 0;
            state.y = 0;
            state.buttons = 0;
        }
        ready
    }
}
