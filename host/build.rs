#[path = "../shared/build/windows_resources.rs"]
mod resources;
use std::{env, path::PathBuf, process::Command};

fn main() {
    resources::main();
    println!("cargo:rustc-check-cfg=cfg(linux_gtk)");
    if env::var("CARGO_CFG_TARGET_OS").as_deref() != Ok("linux") {
        return;
    }
    println!("cargo:rerun-if-changed=linux/window.cpp");
    for var in ["CXX", "PKG_CONFIG_PATH", "PKG_CONFIG_SYSROOT_DIR"] {
        println!("cargo:rerun-if-env-changed={var}");
    }
    let query = |key| {
        Command::new("pkg-config")
            .args([key, "gtk+-3.0"])
            .output()
            .expect("pkg-config required")
    };
    let flags = query("--cflags");
    if !flags.status.success() {
        println!("cargo:warning=Install GTK 3 development files to include the optional host tray");
        return;
    }
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap()).join("window.o");
    let mut cc = Command::new(env::var("CXX").unwrap_or_else(|_| "c++".into()));
    assert!(cc
        .args([
            "-std=gnu++17",
            "-fPIC",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Wformat=2",
            "-fstack-protector-strong"
        ])
        .args(String::from_utf8(flags.stdout).unwrap().split_whitespace())
        .args(["-c", "linux/window.cpp", "-o"])
        .arg(&out)
        .status()
        .unwrap()
        .success());
    let libs = query("--libs");
    assert!(libs.status.success());
    println!("cargo:rustc-cfg=linux_gtk");
    // Link GTK only into the graphical entry point. The foreground host stays independent.
    println!(
        "cargo:rustc-link-arg-bin=evoparseq-host-tray={}",
        out.display()
    );
    for arg in String::from_utf8(libs.stdout)
        .unwrap()
        .split_whitespace()
        .chain(["-lstdc++", "-ldl"])
    {
        println!("cargo:rustc-link-arg-bin=evoparseq-host-tray={arg}");
    }
}
