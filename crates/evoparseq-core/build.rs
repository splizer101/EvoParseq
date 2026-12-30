// Only the Linux host links the desktop development libraries.
use std::{env, path::PathBuf, process::Command};
fn main() {
    if env::var("CARGO_CFG_TARGET_OS").as_deref() != Ok("linux")
        || env::var_os("CARGO_FEATURE_HOST_CAPTURE").is_none()
    {
        return;
    }
    println!(
        "cargo:rustc-env=EVOPARSEQ_LINUX_TARGET={}",
        env::var("TARGET").unwrap()
    );
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    let mut libs = vec![
        "libsecret-1",
        "gio-unix-2.0",
        "libpipewire-0.3",
        "libdrm",
        "libva-drm",
        "gbm",
        "epoxy",
        "xcb",
        "xcb-dri3",
        "xcb-xtest",
        "xcb-randr",
        "xcb-xfixes",
        "libpulse",
    ];
    let aac = env::var_os("EVOPARSEQ_AAC_PREFIX").map(PathBuf::from);
    if aac.is_none()
        && Command::new("pkg-config")
            .args(["--exists", "vo-aacenc"])
            .status()
            .is_ok_and(|s| s.success())
    {
        libs.push("vo-aacenc");
    }
    let flags = |option: &str| {
        let result = Command::new("pkg-config")
            .arg(option)
            .args(&libs)
            .output()
            .expect("pkg-config is required");
        assert!(
            result.status.success(),
            "Linux host dependencies (see host/linux/README.md): {}",
            String::from_utf8_lossy(&result.stderr)
        );
        String::from_utf8(result.stdout).unwrap()
    };
    println!("cargo:rerun-if-changed=src/linux_host/native");
    for name in [
        "CXX",
        "AR",
        "PKG_CONFIG_PATH",
        "PKG_CONFIG_SYSROOT_DIR",
        "CPLUS_INCLUDE_PATH",
        "EVOPARSEQ_AAC_PREFIX",
    ] {
        println!("cargo:rerun-if-env-changed={name}");
    }
    let mut ar = Command::new(env::var("AR").unwrap_or_else(|_| "ar".into()));
    ar.arg("crs").arg(out.join("libepqlinux.a"));
    for file in ["desktop", "portal", "video", "va", "nv", "audio", "devices"] {
        let obj = out.join(format!("{file}.o"));
        let mut cc = Command::new(env::var("CXX").unwrap_or_else(|_| "c++".into()));
        cc.args([
            "-std=gnu++17",
            "-fPIC",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Wformat=2",
            "-fstack-protector-strong",
        ])
        .args(flags("--cflags").split_whitespace());
        if let Some(prefix) = &aac {
            cc.args(["-DEPQ_AAC", "-DEPQ_STATIC_AAC", "-I"])
                .arg(prefix.join("include"));
        } else if libs.contains(&"vo-aacenc") {
            cc.arg("-DEPQ_AAC");
        }
        assert!(
            cc.arg("-c")
                .arg(format!("src/linux_host/native/{file}.cpp"))
                .arg("-o")
                .arg(&obj)
                .status()
                .unwrap()
                .success(),
            "failed to compile {file}"
        );
        ar.arg(obj);
    }
    assert!(ar.status().unwrap().success());
    println!("cargo:rustc-link-search=native={}", out.display());
    println!("cargo:rustc-link-lib=static=epqlinux");
    if let Some(prefix) = &aac {
        let lib = prefix.join("lib");
        println!(
            "cargo:rerun-if-changed={}",
            lib.join("libvo-aacenc.a").display()
        );
        println!(
            "cargo:rerun-if-changed={}",
            prefix.join("include").display()
        );
        println!("cargo:rustc-link-search=native={}", lib.display());
        println!("cargo:rustc-link-lib=static=vo-aacenc");
    }
    for flag in flags("--libs").split_whitespace() {
        if let Some(path) = flag.strip_prefix("-L") {
            println!("cargo:rustc-link-search=native={path}");
        }
        if let Some(lib) = flag.strip_prefix("-l") {
            if !matches!(lib, "vo-aacenc" | "xcb-xtest") {
                println!("cargo:rustc-link-lib={lib}");
            }
        }
    }
    println!("cargo:rustc-link-lib=stdc++");
    println!("cargo:rustc-link-lib=dl");
}
