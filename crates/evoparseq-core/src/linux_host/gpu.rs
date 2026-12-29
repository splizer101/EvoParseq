//! Bind the negotiated GPU identity to a kernel render node, never an
//! enumeration index. Drivers without PCI IDs are identified by device path.
use crate::connection_settings::GpuPreference;
use anyhow::{ensure, Context, Result};
use sha2::{Digest, Sha256};
use std::{
    fs,
    path::{Path, PathBuf},
};

pub struct Adapter {
    pub preference: GpuPreference,
    pub path: PathBuf,
}
fn pci(path: &Path, key: &str) -> u32 {
    fs::read_to_string(path.join(key))
        .ok()
        .and_then(|s| u32::from_str_radix(s.trim().trim_start_matches("0x"), 16).ok())
        .unwrap_or(0)
}
pub(super) fn adapter(path: PathBuf, device: &Path) -> Adapter {
    let vendor_id = pci(device, "vendor");
    let device_id = pci(device, "device");
    let vendor = match vendor_id {
        0x10de => "NVIDIA",
        0x8086 => "Intel",
        0x1002 => "AMD",
        _ => "DRM",
    };
    let name = format!("{vendor} {device_id:04x} ({})", path.display());
    let digest = Sha256::digest(device.as_os_str().as_encoded_bytes());
    let preference = GpuPreference {
        name,
        vendor_id,
        device_id,
        revision: pci(device, "revision"),
        subsystem_id: (pci(device, "subsystem_device") << 16) | pci(device, "subsystem_vendor"),
        luid: u64::from_le_bytes(digest[..8].try_into().unwrap()),
    };
    Adapter { preference, path }
}
pub fn enumerate() -> Result<Vec<Adapter>> {
    let mut cards = Vec::new();
    for entry in fs::read_dir("/sys/class/drm")
        .context("no DRM subsystem mounted at /sys/class/drm")?
        .flatten()
    {
        let name = entry.file_name();
        if !name.to_string_lossy().starts_with("renderD") {
            continue;
        }
        let Ok(dev) = entry.path().join("device").canonicalize() else {
            continue;
        };
        let node = Path::new("/dev/dri").join(name);
        if node.exists() {
            cards.push(adapter(node, &dev));
        }
    }
    cards.sort_by(|a, b| a.path.cmp(&b.path));
    ensure!(!cards.is_empty(), "no DRM render node under /dev/dri");
    Ok(cards)
}
pub(super) fn candidates(
    mut cards: Vec<Adapter>,
    gpu: Option<&GpuPreference>,
) -> Result<Vec<Adapter>> {
    if let Some(explicit) = gpu {
        let index = explicit
            .match_index(
                &cards
                    .iter()
                    .map(|a| a.preference.clone())
                    .collect::<Vec<_>>(),
            )
            .ok_or_else(|| anyhow::anyhow!("selected encoder is unavailable or ambiguous"))?;
        return Ok(vec![cards.swap_remove(index)]);
    }
    Ok(cards)
}
#[test]
fn selection_is_stable_and_never_substitutes_an_explicit_device() {
    let devices = || {
        vec![
            adapter("a".into(), Path::new("/fixture/one")),
            adapter("b".into(), Path::new("/fixture/two")),
        ]
    };
    let mut requested = devices()[1].preference.clone();
    assert_eq!(
        candidates(devices(), Some(&requested)).unwrap()[0].path,
        Path::new("b")
    );
    requested.vendor_id = 123;
    assert!(candidates(devices(), Some(&requested)).is_err());
    assert_eq!(candidates(devices(), None).unwrap().len(), 2);
}
