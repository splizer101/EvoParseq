//! Linux user session. Both front ends honor the same authorization file and lock.
use anyhow::{ensure, Context, Result};
use evoparseq_core::{config::validate_peers, identity};
use std::{
    fs::{self, File, OpenOptions},
    os::unix::fs::OpenOptionsExt,
    path::Path,
};
pub fn lock(settings: &Path) -> Result<File> {
    let lock = OpenOptions::new()
        .create(true)
        .append(true)
        .mode(0o600)
        .open(settings.with_extension("lock"))?;
    ensure!(lock.metadata()?.is_file(), "invalid host lock");
    lock.try_lock()
        .context("another host is running for these settings")?;
    Ok(lock)
}
pub fn pair(id: &Path, path: &Path, peer: &str, others: &[String]) -> Result<()> {
    evoparseq_core::secure::Peer::parse(peer)?;
    validate_peers(peer, others)?;
    let public = identity::public_pairing_key(id)?;
    ensure!(
        peer != public && !others.contains(&public),
        "use the client's public key, not this host key"
    );
    let settings = serde_json::json!({"identity":fs::canonicalize(id)?,"peer":peer,"peers":others});
    let mut f = OpenOptions::new()
        .write(true)
        .mode(0o600)
        .create_new(true)
        .open(path)?;
    serde_json::to_writer_pretty(&mut f, &settings)?;
    f.sync_all()?;
    Ok(())
}

/// Validate all new keys before replacing a working allowlist. An empty list
/// revokes the last client. The caller holds the host lock and disconnects any active session on success.
pub fn replace(id: &Path, target: &Path, lines: &str) -> Result<bool> {
    use evoparseq_core::pairing_qr::pairing_text;
    ensure!(lines.len() <= 4096, "permitted client list is too large");
    let clients: Vec<_> = lines
        .lines()
        .map(pairing_text)
        .filter(|s| !s.is_empty())
        .map(String::from)
        .collect();
    let Some((first, others)) = clients.split_first() else {
        if target.try_exists()? {
            fs::remove_file(target)?;
        }
        return Ok(false);
    };
    let next = target.with_extension(format!("{}.tmp", evoparseq_core::signaling::session_id()?));
    pair(id, &next, first, others)?;
    if let Err(e) = fs::rename(&next, target) {
        let _ = fs::remove_file(next);
        return Err(e.into());
    }
    Ok(true)
}

#[test]
fn invalid_edit_preserves_existing_authorization_and_revoke_clears_it() {
    use evoparseq_core::{config::Settings, secure::Identity, signaling::session_id};
    let dir = std::env::temp_dir().join(session_id().unwrap());
    fs::create_dir(&dir).unwrap();
    let id = dir.join("host.id");
    let settings = dir.join("host-settings.json");
    let _lock = lock(&settings).unwrap();
    assert!(lock(&settings).is_err());
    let key = || Identity::generate().public.to_string();
    fs::write(&id, key()).unwrap();
    let peer = key();
    assert!(replace(
        &id,
        &settings,
        &format!("EvoParseq public key: {peer}\n{}", key())
    )
    .unwrap());
    assert!(replace(&id, &settings, "invalid").is_err());
    assert_eq!(Settings::read_host(&settings).unwrap().peer, peer);
    assert!(!replace(&id, &settings, "\n").unwrap());
    assert!(!settings.exists());
    fs::remove_dir_all(dir).unwrap();
}
