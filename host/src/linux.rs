//! Foreground user-session host. Also used by the optional systemd user unit.
use super::*;
use anyhow::Context;
use evoparseq_core::{
    config::{Settings, Video, VideoCodec},
    host_status::HostStatus,
    identity,
    linux_host::{gpu, Desktop},
    media::{Meters, Source},
    session,
};
use std::{
    fs::OpenOptions,
    io::Write,
    os::unix::fs::OpenOptionsExt,
    path::Path,
    sync::Arc,
    time::{Duration, Instant},
};

const HELP: &str = "EvoParseq Linux host
  doctor
  probe [profile ...]
  init <host.id>
  init-service <host.id> <encrypted.cred>
  key <host.id>
  pair <host.id> <new-settings.json> <client-epq1-key> [other-client-keys...]
  serve <settings.json> [--view-only] [--no-audio] [--diagnostics]
  receive <client-settings.json> <new-recording>
  capture <new-file> <frames> [profile] [width height fps bitrate]
  --version

Profiles include h264, hevc, av1, evohevc, hevc-10, av1-10, hevc-444,
hevc-444-10, hevc-hdr, hevc-444-hdr and av1-hdr.
Run as the owner of your graphical desktop. Exchange public keys out of band.
Only the permitted clients may control this desktop. Ctrl+C ends hosting.";

fn doctor() -> Result<()> {
    println!(
        "EvoParseq Host {} ({})",
        env!("CARGO_PKG_VERSION"),
        std::env::consts::ARCH
    );
    for name in [
        "XDG_SESSION_TYPE",
        "WAYLAND_DISPLAY",
        "DISPLAY",
        "DBUS_SESSION_BUS_ADDRESS",
    ] {
        println!(
            "{name} {}",
            if std::env::var_os(name).is_some() {
                "present"
            } else {
                "absent"
            }
        );
    }
    let (nv, aac, vpl) = evoparseq_core::linux_host::build_features();
    let nvidia = if nv == 0 {
        "absent".into()
    } else {
        format!("API {nv}")
    };
    println!("Video backends VA-API, NVENC {nvidia}, oneVPL dispatcher={vpl}. Audio stereo PCM, AAC available={aac}");
    for cmd in ["timeout", "wl-copy", "wl-paste", "xclip"] {
        let present = std::env::var_os("PATH").is_some_and(|path| {
            use std::os::unix::fs::PermissionsExt;
            std::env::split_paths(&path).any(|dir| {
                std::fs::metadata(dir.join(cmd))
                    .is_ok_and(|m| m.is_file() && m.permissions().mode() & 0o111 != 0)
            })
        });
        println!("Clipboard helper {cmd} available={present}");
    }
    let pads = OpenOptions::new()
        .read(true)
        .write(true)
        .open("/dev/uinput")
        .is_ok();
    println!("Gamepad device access {pads}");
    let cards = gpu::enumerate()?;
    let mut usable = false;
    for card in cards {
        let accessible = OpenOptions::new()
            .read(true)
            .write(true)
            .open(&card.path)
            .is_ok();
        usable |= accessible && (card.preference.vendor_id != 0x10de || nv > 0);
        println!("{} accessible={accessible}", card.preference.name);
    }
    ensure!(
        usable,
        "no accessible render node with a compiled encoder backend"
    );
    println!("Run capture to test the desktop and encoder together.");
    Ok(())
}
const PROFILES: &[&str] = &[
    "h264",
    "hevc",
    "av1",
    "evohevc",
    "hevc-10",
    "av1-10",
    "hevc-444",
    "hevc-444-10",
    "hevc-hdr",
    "hevc-444-hdr",
    "av1-hdr",
];
fn probe(profiles: &[String]) -> Result<()> {
    let defaults = PROFILES.iter().map(|p| p.to_string()).collect::<Vec<_>>();
    let profiles = if profiles.is_empty() {
        &defaults
    } else {
        profiles
    };
    let tests = profiles
        .iter()
        .map(|p| Ok((p, video(std::slice::from_ref(p))?)))
        .collect::<Result<Vec<_>>>()?;
    let mut opened = false;
    println!("Driver initialization only, 1920x1080 at 60 fps. No desktop capture.");
    for card in gpu::enumerate()? {
        println!("{}", card.preference.name);
        for (profile, format) in &tests {
            match Desktop::probe_encoder(&card, *format) {
                Ok(()) => {
                    println!("  {profile} initialized");
                    opened = true;
                }
                Err(error) => println!("  {profile} unavailable ({error:#})"),
            }
        }
    }
    ensure!(opened, "no requested encoder profile initialized");
    Ok(())
}
fn pair(id: &str, path: &str, peer: &str, others: &[String]) -> Result<()> {
    evoparseq_host::user_session::pair(Path::new(id), Path::new(path), peer, others)?;
    println!(
        "Authorized {} client(s). Restart the host after changing permissions.",
        others.len() + 1
    );
    Ok(())
}
fn video(args: &[String]) -> Result<Video> {
    let mut v = Video::default();
    if let Some((codec, tail)) = args.split_first() {
        ensure!(PROFILES.contains(&codec.as_str()), "unknown codec");
        v.codec = if codec == "h264" {
            VideoCodec::H264
        } else if codec.starts_with("av1") {
            VideoCodec::Av1
        } else {
            VideoCodec::Hevc
        };
        v.full_chroma = codec.contains("-444");
        v.hdr = codec.ends_with("-hdr");
        v.ten_bit = codec.ends_with("-10");
        v.evohevc = codec == "evohevc";
        match tail {
            [] => {}
            [w, h, fps, bps] => {
                v.width = w.parse()?;
                v.height = h.parse()?;
                v.fps = fps.parse()?;
                v.bitrate = bps.parse()?;
            }
            _ => bail!("expected width height fps bitrate"),
        }
    }
    v.validate()
}
fn capture(path: &str, frames: &str, args: &[String]) -> Result<()> {
    let count: u32 = frames.parse()?;
    ensure!((1..=600).contains(&count), "expected 1 to 600 frames");
    let v = video(args)?;
    let meters = Arc::new(Meters::default());
    let mut source = Desktop::open(v, meters.clone())?;
    let mut file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(0o600)
        .open(path)?;
    for i in 0..count {
        let start = Instant::now();
        loop {
            if let Some(bytes) = source.poll()? {
                let (key, _) = evoparseq_core::h264::video_layout(
                    &bytes,
                    evoparseq_core::protocol::MAX_PAYLOAD,
                    v.codec,
                )?;
                ensure!(i > 0 || key, "encoder did not emit a keyframe");
                file.write_all(&bytes)?;
                break;
            }
            ensure!(
                start.elapsed() < Duration::from_secs(15),
                "no desktop frame within 15 seconds"
            );
        }
    }
    println!("Recorded {count} {} frames", v.codec.label());
    Ok(())
}
fn serve(path: &str, flags: &[String]) -> Result<()> {
    let _lock = evoparseq_host::user_session::lock(Path::new(path))?;
    let mut settings = Settings::read_host(Path::new(path))?;
    if std::env::var("EVOPARSEQ_CAPTURE").as_deref() == Ok("screencast") {
        settings.permissions.input = false;
    }
    for f in flags {
        match f.as_str() {
            "--view-only" => {
                settings.permissions.input = false;
                settings.permissions.display = false;
            }
            "--no-audio" => settings.permissions.audio = false,
            "--diagnostics" => evoparseq_core::diagnostics::enable_console()?,
            _ => bail!("unknown option {f}"),
        }
    }
    let status = Arc::new(HostStatus::with_mapping_permission(
        Path::new(path).with_file_name("allow-port-mapping"),
    ));
    tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()?
        .block_on(async {
            let mut term =
                tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate())?;
            let stop = async {
                tokio::select! {
                    result=tokio::signal::ctrl_c()=>result?,
                    _=term.recv()=>{},
                }
                Ok(())
            };
            let task = session::serve_monitored(&settings, stop, status.clone());
            tokio::pin!(task);
            let mut prev = None;
            let mut timer = tokio::time::interval(Duration::from_secs(1));
            loop {
                tokio::select! {
                    r=&mut task=>return r,
                    _=timer.tick()=>{
                        let next=status.snapshot();
                        if prev!=Some(next){println!("{}",next.label());prev=Some(next);}
                    }
                }
            }
        })
}
pub(super) fn run() -> Result<()> {
    let args = std::env::args().skip(1).collect::<Vec<_>>();
    let Some((cmd, tail)) = args.split_first() else {
        println!("{HELP}");
        return Ok(());
    };
    match (cmd.as_str(), tail) {
        ("--version", []) => println!("EvoParseq Host {}", env!("CARGO_PKG_VERSION")),
        ("--help", []) => println!("{HELP}"),
        ("doctor", []) => doctor()?,
        ("probe", profiles) => probe(profiles)?,
        ("init", [path]) => {
            let path = Path::new(path);
            identity::create(path)?;
            println!("{}", identity::public_pairing_key(path)?);
        }
        ("init-service", [path, credential]) => {
            let path = Path::new(path);
            identity::create_service(path, Path::new(credential))?;
            println!("{}", identity::public_pairing_key(path)?);
        }
        ("key", [path]) => println!("{}", identity::load_secure(Path::new(path))?.public),
        ("pair", [id, path, peer, others @ ..]) => pair(id, path, peer, others)?,
        ("receive", [path, output]) => {
            let settings = Settings::read(Path::new(path))?;
            tokio::runtime::Builder::new_current_thread()
                .enable_all()
                .build()?
                .block_on(session::receive(&settings, Path::new(output)))?;
        }
        ("serve", [path, flags @ ..]) => serve(path, flags).context("serve Linux desktop")?,
        ("capture", [path, n, fmt @ ..]) => capture(path, n, fmt)?,
        _ => bail!("{HELP}"),
    }
    Ok(())
}
#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;
    use std::os::unix::fs::PermissionsExt;
    #[test]
    fn diagnostic_profiles_use_wire_limits() {
        let parse = |s: &str| video(&s.split_whitespace().map(str::to_string).collect::<Vec<_>>());
        assert_eq!(parse("").unwrap(), Video::default());
        assert!(parse("hevc 1280 720 60 4000000").is_ok());
        for profile in PROFILES {
            let v = parse(profile).unwrap();
            assert_eq!(v.full_chroma, profile.contains("444"));
            assert_eq!(
                v.is_10bit(),
                profile.ends_with("10") || profile.ends_with("hdr")
            );
            assert_eq!(v.hdr, profile.ends_with("hdr"));
        }
        assert!(probe(&["h264-444".into()]).is_err());
        assert!(parse("av1-hdr").unwrap().hdr);
        assert!(parse("hevc-hdr").unwrap().hdr);
        assert!(parse("h264-hdr").is_err());
        assert!(parse("evohevc").unwrap().evohevc);
        for invalid in [
            "other",
            "h264 1",
            "av1 1281 720 60 4000000",
            "h264 1920 1080 0 1",
            "evohevc 2560 1440 60 1000000",
        ] {
            assert!(parse(invalid).is_err());
        }
    }
    #[test]
    fn pairing_rejects_self_duplicates_and_overwrite() {
        let new_key = || {
            evoparseq_core::secure::Identity::generate()
                .public
                .to_string()
        };
        let dir = std::env::temp_dir().join(evoparseq_core::signaling::session_id().unwrap());
        fs::create_dir(&dir).unwrap();
        let identity = dir.join("host.id");
        let path = dir.join("settings.json");
        let host = new_key();
        let client = new_key();
        fs::write(&identity, &host).unwrap();
        let save = |key: &str, extra: &[String]| {
            pair(
                identity.to_str().unwrap(),
                path.to_str().unwrap(),
                key,
                extra,
            )
        };
        assert!(save(&host, &[]).is_err());
        assert!(save(&client, std::slice::from_ref(&client)).is_err());
        save(&client, &[new_key()]).unwrap();
        assert!(save(&new_key(), &[]).is_err());
        let settings = Settings::read_host(&path).unwrap();
        assert_eq!(settings.peer, client);
        assert_eq!(settings.peers.len(), 1);
        assert_eq!(
            fs::metadata(&path).unwrap().permissions().mode() & 0o777,
            0o600
        );
        let symlink = dir.join("settings-link");
        std::os::unix::fs::symlink(&path, &symlink).unwrap();
        assert!(Settings::read_host(&symlink).is_err());
        fs::set_permissions(&path, fs::Permissions::from_mode(0o620)).unwrap();
        assert!(Settings::read_host(&path).is_err());
        fs::remove_dir_all(dir).unwrap();
    }
}
