#![cfg_attr(windows, windows_subsystem = "windows")]
#[cfg(windows)]
fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args == ["--version"] {
        println!(
            "EvoParseq host tray {} channel=local-IPC",
            env!("CARGO_PKG_VERSION")
        );
        return;
    }
    let result = match &args[..] {
        [] => evoparseq_host::run_tray(None),
        [event] => evoparseq_host::run_tray(Some(event)),
        _ => Err(anyhow::anyhow!("Invalid tray arguments")),
    };
    if let Err(error) = result {
        unsafe {
            use windows_sys::Win32::UI::WindowsAndMessaging::*;
            let text: Vec<u16> = error.to_string().encode_utf16().chain(Some(0)).collect();
            let title: Vec<u16> = "EvoParseq Host".encode_utf16().chain(Some(0)).collect();
            MessageBoxW(
                std::ptr::null_mut(),
                text.as_ptr(),
                title.as_ptr(),
                MB_OK | MB_ICONERROR,
            );
        }
        std::process::exit(1);
    }
}
#[cfg(linux_gtk)]
#[path = "../../../shared/src/connection_log.rs"]
mod connection_log;
#[cfg(linux_gtk)]
#[path = "../../../shared/src/event_log.rs"]
mod event_log;
#[cfg(linux_gtk)]
#[path = "../linux_ui.rs"]
mod linux_ui;
#[cfg(linux_gtk)]
fn main() -> anyhow::Result<()> {
    if std::env::args().nth(1).as_deref() == Some("--version") {
        println!("EvoParseq host tray {} GTK 3", env!("CARGO_PKG_VERSION"));
        return Ok(());
    }
    linux_ui::run()
}
#[cfg(not(any(windows, linux_gtk)))]
fn main() -> anyhow::Result<()> {
    anyhow::bail!("Build with GTK 3 development files for the desktop tray, or run evoparseq-host")
}
