//! Shared host settings form. Native adapters choose the widget type and
//! supply platform-specific wording for startup and display management.
use evoparseq_core::{pairing_qr, updates};
pub const SIZE: (i32, i32) = (760, 608);
pub fn title() -> String {
    format!("EvoParseq Host {} — Settings", updates::version())
}
pub const CONNECT: &str = "Connect";
pub const DISCONNECT: &str = "Disconnect";
pub const RECONNECT: &str = "Reconnect";
pub const SETTINGS: &str = "Settings…";
#[derive(Clone, Copy)]
pub struct Item(pub &'static str, pub i32, pub i32, pub i32, pub i32);
pub const PUBLIC_LABEL: Item = Item(
    "Host public pairing key — copy this to your client",
    20,
    20,
    700,
    22,
);
pub const PUBLIC: Item = Item("", 20, 45, 700, 65);
pub const COPY: Item = Item("Copy host key", 20, 117, 140, 28);
pub const QR: Item = Item(pairing_qr::SHOW, 175, 117, 155, 28);
pub const PEERS_LABEL: Item = Item(
    "Permitted client public keys (one per line; one active session)",
    20,
    157,
    700,
    22,
);
pub const PEERS: Item = Item("", 20, 183, 700, 65);
pub const LOGS: Item = Item("Save service and connection logs", 20, 259, 440, 30);
pub const SAVE: Item = Item("Save client keys", 550, 259, 170, 30);
pub const STATUS: Item = Item("Connecting to host service…", 20, 299, 700, 22);
pub const UPDATE: Item = Item("", 20, 330, 700, 48);
pub const CHECK: Item = Item(updates::CHECK, 20, 390, 180, 30);
pub const DOWNLOAD: Item = Item(updates::DOWNLOAD, 215, 390, 220, 30);
pub const NOTES: Item = Item(updates::CHANGELOG, 450, 390, 160, 30);
pub const MANUAL: Item = Item(updates::MANUAL, 20, 435, 700, 22);
#[cfg(windows)]
const ON_LOGIN: &str = "Start with Windows (before sign-in)";
#[cfg(not(windows))]
const ON_LOGIN: &str = "Start with desktop session";
pub const STARTUP: Item = Item(ON_LOGIN, 20, 475, 320, 30);
#[cfg(windows)]
const HELP: &str = "Rubylight VDD help…";
#[cfg(not(windows))]
const HELP: &str = "Linux host help…";
pub const DISPLAY: Item = Item(HELP, 350, 475, 185, 30);
pub const QUIT: Item = Item("Close tray", 550, 475, 170, 30);
pub const MAPPING: Item = Item(
    "Allow paired clients to request temporary UDP ports on this router (PCP / NAT-PMP)",
    20,
    514,
    700,
    30,
);
