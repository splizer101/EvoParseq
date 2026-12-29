use crate::audio::{CaptureBlocks, Codec, Packet, AAC_SAMPLES, MAX_ENCODED, RATE};
use anyhow::{ensure, Result};
use std::{
    ffi::c_void,
    sync::{
        atomic::{AtomicBool, Ordering},
        Arc,
    },
    thread,
    time::Duration,
};
use tokio::sync::mpsc::Sender;
unsafe extern "C" {
    fn epq_monitor() -> *mut c_void;
    fn epq_monitor_free(p: *mut c_void);
    fn epq_pcm(p: *mut c_void, data: *mut u8, n: usize) -> i32;
    fn epq_aac() -> *mut c_void;
    fn epq_encode_audio(p: *mut c_void, pcm: *const u8, out: *mut u8) -> i32;
    fn epq_aac_free(p: *mut c_void);
}
struct Audio(*mut c_void, *mut c_void);
impl Drop for Audio {
    fn drop(&mut self) {
        // SAFETY: each handle is uniquely owned, null is accepted at destruction.
        unsafe {
            epq_monitor_free(self.0);
            epq_aac_free(self.1);
        }
    }
}
impl Audio {
    fn encode(&self, pcm: &[u8]) -> Result<Vec<u8>> {
        if self.1.is_null() {
            return Ok(pcm.to_vec());
        }
        ensure!(pcm.len() == AAC_SAMPLES * 4, "bad AAC block");
        let mut output = vec![0; MAX_ENCODED];
        // SAFETY: both fixed-size buffers match the native encoder interface.
        let n = unsafe { epq_encode_audio(self.1, pcm.as_ptr(), output.as_mut_ptr()) };
        ensure!(n > 0 && n as usize <= output.len(), "AAC encoder error");
        output.truncate(n as usize);
        Ok(output)
    }
}
fn run(tx: &Sender<Packet>, codec: Codec, live: &AtomicBool, stop: &AtomicBool) -> Result<()> {
    // SAFETY: constructed and destroyed on the same audio thread.
    let a = unsafe {
        Audio(
            epq_monitor(),
            if codec == Codec::Aac {
                epq_aac()
            } else {
                std::ptr::null_mut()
            },
        )
    };
    ensure!(!a.0.is_null(), "no PulseAudio output monitor");
    ensure!(
        codec == Codec::Pcm || !a.1.is_null(),
        "AAC unavailable, install vo-aacenc at build time or select PCM"
    );
    let mut samples = [0; 32768];
    let mut blocks = CaptureBlocks::new(codec);
    while !stop.load(Ordering::Acquire) && !tx.is_closed() {
        // SAFETY: exclusive output slice, with byte capacity supplied to the adapter.
        let n = unsafe { epq_pcm(a.0, samples.as_mut_ptr(), samples.len()) };
        ensure!(
            n >= 0 && n as usize <= samples.len(),
            "output monitor disconnected"
        );
        if n == 0 {
            thread::sleep(Duration::from_millis(1));
            continue;
        }
        let stamp = super::clock::now_100ns()?.saturating_sub(n as u64 / 4 * 10_000_000 / RATE);
        blocks.feed(&samples[..n as usize], stamp, |pcm, t| {
            let packet = Packet {
                codec,
                timestamp_us: t / 10,
                bytes: a.encode(pcm)?,
            };
            packet.validate()?;
            if tx.try_send(packet).is_ok() {
                live.store(true, Ordering::Release);
            }
            Ok(())
        })?;
    }
    Ok(())
}
pub struct Task {
    pub live: Arc<AtomicBool>,
    stop: Arc<AtomicBool>,
    join: Option<thread::JoinHandle<()>>,
}
impl Task {
    pub fn capture(tx: Sender<Packet>, codec: Codec) -> Self {
        let stop = Arc::new(AtomicBool::new(false));
        let live = Arc::new(AtomicBool::new(false));
        let (done, state) = (stop.clone(), live.clone());
        let join = thread::spawn(move || {
            while !done.load(Ordering::Acquire) && !tx.is_closed() {
                if let Err(error) = run(&tx, codec, &state, &done) {
                    state.store(false, Ordering::Release);
                    log::warn!(target:crate::diagnostics::TARGET,"audio_capture={error}");
                    thread::park_timeout(Duration::from_secs(2));
                }
            }
        });
        Self {
            live,
            stop,
            join: Some(join),
        }
    }
}
impl Drop for Task {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Release);
        if let Some(j) = self.join.take() {
            j.thread().unpark();
            let _ = j.join();
        }
    }
}
#[test]
fn synthetic_audio_boundaries() {
    let pcm = Audio(std::ptr::null_mut(), std::ptr::null_mut());
    assert_eq!(pcm.encode(&[0; 480]).unwrap().len(), 480);
    // SAFETY: isolated in-memory codec instance, never opens an audio device.
    let a = Audio(std::ptr::null_mut(), unsafe { epq_aac() });
    if !a.1.is_null() {
        assert!(a.encode(&[0; 480]).is_err());
        let unit = a.encode(&[0; 4096]).unwrap();
        assert!(!unit.is_empty() && unit.len() < MAX_ENCODED);
        assert_ne!(unit[0], 0xff);
    }
}

#[test]
#[ignore = "requires a private PulseAudio server with the epq_ci null sink"]
fn isolated_audio_monitor() {
    assert_eq!(
        std::env::var("EVOPARSEQ_ISOLATED_AUDIO").as_deref(),
        Ok("1")
    );
    assert!(std::env::var("PULSE_SERVER").unwrap().starts_with("unix:/"));
    for codec in [Codec::Pcm, Codec::Aac] {
        let (tx, mut rx) = tokio::sync::mpsc::channel(4);
        let task = Task::capture(tx, codec);
        let start = std::time::Instant::now();
        let mut count = 0;
        while count < 3 {
            assert!(
                start.elapsed() < Duration::from_secs(10),
                "no {codec:?} audio"
            );
            if let Ok(packet) = rx.try_recv() {
                packet.validate().unwrap();
                assert_eq!(packet.codec, codec);
                if codec == Codec::Pcm {
                    assert!(packet.bytes.iter().all(|&sample| sample == 0));
                }
                count += 1;
            } else {
                thread::sleep(Duration::from_millis(1));
            }
        }
        drop(task);
        assert!(rx.is_closed());
    }
}
