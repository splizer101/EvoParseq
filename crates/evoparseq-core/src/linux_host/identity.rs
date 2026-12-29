//! The file contains only the public pairing key. The private bundle stays in
//! the user's Secret Service keyring and is verified against that public key.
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
pub fn load_secure(path: &Path) -> Result<Identity> {
    let public = public_pairing_key(path)?;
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
