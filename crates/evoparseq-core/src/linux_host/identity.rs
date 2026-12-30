//! The file contains only the public pairing key. The private bundle stays in
//! Secret Service or a separate encrypted systemd user credential.
use crate::secure::{Identity, Peer};
use anyhow::{ensure, Result};
use base64::{engine::general_purpose::STANDARD, Engine};
use std::{
    ffi::{c_char, CStr, CString},
    fs::OpenOptions,
    io::{Read, Write},
    os::unix::fs::OpenOptionsExt,
    path::Path,
};
use zeroize::Zeroizing;
unsafe extern "C" {
    fn epq_store(id: *const c_char, text: *const c_char) -> bool;
    fn epq_lookup(id: *const c_char) -> *mut c_char;
    fn epq_forget(text: *mut c_char);
}
pub fn create(path: &Path) -> Result<()> {
    let identity = Identity::generate();
    let public = identity.public.to_string();
    let id = CString::new(public.as_str())?;
    let mut text = Zeroizing::new(STANDARD.encode(identity.encode_secret()));
    text.push('\0');
    let mut file = OpenOptions::new()
        .write(true)
        .mode(0o600)
        .create_new(true)
        .open(path)?;
    // SAFETY: both strings remain NUL terminated until the synchronous call returns.
    if !unsafe { epq_store(id.as_ptr(), text.as_ptr().cast()) } {
        std::fs::remove_file(path)?;
        anyhow::bail!("unlock a Secret Service keyring to create a host identity");
    }
    file.write_all(public.as_bytes())?;
    file.sync_all()?;
    Ok(())
}
pub fn public_pairing_key(path: &Path) -> Result<String> {
    let mut public = String::new();
    OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK)
        .open(path)?
        .take(4097)
        .read_to_string(&mut public)?;
    ensure!(
        public.len() <= 4096 && Peer::parse(&public)?.to_string() == public,
        "invalid host identity"
    );
    Ok(public)
}
/// Seal a new key for this user's service manager. Never pass a secret in argv,
/// the environment, or a plaintext staging file.
pub fn create_service(public_path: &Path, credential_path: &Path) -> Result<()> {
    use std::process::{Command, Stdio};
    let identity = Identity::generate();
    let mut child = Command::new("systemd-creds")
        .args(["encrypt", "--user", "--name=evoparseq-identity", "-", "-"])
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .spawn()?;
    let written = child
        .stdin
        .take()
        .expect("piped input")
        .write_all(&identity.encode_secret());
    let output = child.wait_with_output()?;
    written?;
    ensure!(
        output.status.success() && !output.stdout.is_empty(),
        "systemd-creds could not seal a user credential"
    );
    save_pair(
        public_path,
        credential_path,
        &identity.public.to_string(),
        &output.stdout,
    )
}

fn save_pair(id: &Path, credential: &Path, public: &str, encrypted: &[u8]) -> Result<()> {
    let save = |path: &Path, bytes: &[u8]| -> Result<()> {
        let mut file = OpenOptions::new()
            .write(true)
            .mode(0o600)
            .create_new(true)
            .open(path)?;
        if let Err(err) = file.write_all(bytes).and_then(|()| file.sync_all()) {
            let _ = std::fs::remove_file(path);
            return Err(err.into());
        }
        Ok(())
    };
    save(credential, encrypted)?;
    if let Err(err) = save(id, public.as_bytes()) {
        std::fs::remove_file(credential)?;
        return Err(err);
    }
    Ok(())
}

fn service_identity(directory: &Path, public: &str) -> Result<Identity> {
    use std::os::unix::fs::MetadataExt;
    ensure!(
        directory.is_absolute(),
        "expected a service credentials directory"
    );
    let file = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK)
        .open(directory.join("evoparseq-identity"))?;
    let meta = file.metadata()?;
    // SAFETY: geteuid has no preconditions and cannot fail.
    let uid = unsafe { libc::geteuid() };
    ensure!(
        meta.is_file() && meta.uid() == uid && meta.mode() & 0o077 == 0,
        "service credential must be a private file owned by this user"
    );
    let mut bytes = Zeroizing::new(Vec::with_capacity(4097));
    file.take(4097).read_to_end(&mut bytes)?;
    let identity = Identity::decode_secret(&bytes)?;
    ensure!(
        identity.public.to_string() == public,
        "service identity mismatch"
    );
    Ok(identity)
}

pub fn load_secure(path: &Path) -> Result<Identity> {
    let public = public_pairing_key(path)?;
    if let Some(mode) = std::env::var_os("EVOPARSEQ_SERVICE_IDENTITY") {
        ensure!(mode == "1", "invalid service identity selection");
        let dir = std::env::var_os("CREDENTIALS_DIRECTORY")
            .ok_or_else(|| anyhow::anyhow!("missing service credentials directory"))?;
        return service_identity(Path::new(&dir), &public);
    }
    let id = CString::new(public.as_str())?;
    // SAFETY: libsecret returns an owned NUL-terminated password or null.
    let secret = unsafe {
        let value = epq_lookup(id.as_ptr());
        ensure!(
            !value.is_null(),
            "unlock the Secret Service keyring containing this host identity"
        );
        let decoded = STANDARD.decode(CStr::from_ptr(value).to_bytes());
        epq_forget(value);
        Zeroizing::new(decoded?)
    };
    let identity = Identity::decode_secret(&secret)?;
    ensure!(
        identity.public.to_string() == public,
        "keyring identity mismatch"
    );
    Ok(identity)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;
    use std::os::unix::fs::{symlink, DirBuilderExt, PermissionsExt};

    #[test]
    fn service_files_never_replace_existing_data() {
        let dir = std::env::temp_dir().join(crate::signaling::session_id().unwrap());
        fs::DirBuilder::new().mode(0o700).create(&dir).unwrap();
        let id = dir.join("test.id");
        let cred = dir.join("test.cred");
        save_pair(&id, &cred, "first", b"sealed").unwrap();
        for file in [&id, &cred] {
            assert_eq!(
                fs::metadata(file).unwrap().permissions().mode() & 0o777,
                0o600
            );
        }
        assert!(save_pair(&id, &cred, "second", b"changed").is_err());
        assert_eq!(fs::read(&cred).unwrap(), b"sealed");
        fs::remove_file(&cred).unwrap();
        assert!(save_pair(&id, &cred, "second", b"changed").is_err());
        assert_eq!(fs::read(&id).unwrap(), b"first");
        assert!(!cred.exists());
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn synthetic_service_identity_must_be_private_and_match() {
        let dir = std::env::temp_dir().join(crate::signaling::session_id().unwrap());
        fs::DirBuilder::new().mode(0o700).create(&dir).unwrap();
        let cred = dir.join("evoparseq-identity");
        let test = Identity::generate();
        let public = test.public.to_string();
        assert!(service_identity(&dir, &public).is_err());
        assert!(service_identity(Path::new("."), &public).is_err());
        let mut file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&cred)
            .unwrap();
        file.write_all(&test.encode_secret()).unwrap();
        assert_eq!(
            service_identity(&dir, &public).unwrap().public.to_string(),
            public
        );
        assert!(service_identity(&dir, &Identity::generate().public.to_string()).is_err());
        file.set_permissions(fs::Permissions::from_mode(0o640))
            .unwrap();
        assert!(service_identity(&dir, &public).is_err());
        file.set_permissions(fs::Permissions::from_mode(0o600))
            .unwrap();
        let target = dir.join("target");
        fs::rename(&cred, &target).unwrap();
        symlink(&target, &cred).unwrap();
        assert!(service_identity(&dir, &public).is_err());
        fs::remove_file(&cred).unwrap();
        fs::rename(&target, &cred).unwrap();
        file.set_len(8192).unwrap();
        assert!(service_identity(&dir, &public).is_err());
        fs::remove_dir_all(dir).unwrap();
    }
}
