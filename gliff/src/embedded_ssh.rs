//! Embedded SSH transport (`russh`) for sandboxed targets (e.g. iOS) where
//! spawning an external `ssh` binary is not possible.

use std::ffi::{c_char, c_void, CString};
use std::net::SocketAddr;
use std::pin::Pin;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use russh::keys::{decode_secret_key, HashAlg, PrivateKey, PrivateKeyWithHashAlg, PublicKeyOrCertificate};
use russh::{client, ChannelMsg, ChannelReadHalf, Disconnect};
use tokio::io::{AsyncRead, AsyncWrite, AsyncWriteExt};
use tokio::net::TcpStream;
use tokio::task::JoinHandle;

use crate::SessionError;

const MAX_STDERR_BYTES: usize = 4096;
const CONNECT_TIMEOUT: Duration = Duration::from_secs(15);
const DRAIN_TIMEOUT: Duration = Duration::from_millis(500);
const CHANNEL_WINDOW_SIZE: u32 = 4 * 1024 * 1024;
const MAX_PACKET_SIZE: u32 = 32768;

pub type HostKeyCb = Option<
    unsafe extern "C" fn(
        *mut c_void,
        *const c_char,
        u16,
        *const c_char,
        *const c_char,
    ) -> i32,
>;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct GliffEmbeddedSshConfig {
    pub host: *const c_char,
    pub port: u16,
    pub username: *const c_char,
    pub private_key_pem: *const c_char,
    pub passphrase: *const c_char,
    pub password: *const c_char,
    pub server_bin: *const c_char,
    pub keymap: *const c_char,
    pub single_420_only: i32,
    pub on_host_key: HostKeyCb,
}

#[derive(Clone)]
pub struct EmbeddedSshTarget {
    pub host: String,
    pub port: u16,
    pub username: String,
    pub private_key_pem: Option<String>,
    pub passphrase: Option<String>,
    pub password: Option<String>,
    pub server_bin: String,
    pub host_key_cb: HostKeyVerifier,
}

#[derive(Clone, Copy)]
pub struct HostKeyVerifier {
    userdata: *mut c_void,
    cb: unsafe extern "C" fn(*mut c_void, *const c_char, u16, *const c_char, *const c_char) -> i32,
}

// `userdata` follows the same lifetime contract as `GliffCallbacks`.
unsafe impl Send for HostKeyVerifier {}
unsafe impl Sync for HostKeyVerifier {}

impl HostKeyVerifier {
    pub fn new(
        userdata: *mut c_void,
        cb: unsafe extern "C" fn(*mut c_void, *const c_char, u16, *const c_char, *const c_char) -> i32,
    ) -> Self {
        Self { userdata, cb }
    }

    fn verify(&self, host: &str, port: u16, key_type: &str, fingerprint: &str) -> bool {
        let Ok(c_host) = CString::new(host.replace('\0', "")) else {
            return false;
        };
        let Ok(c_type) = CString::new(key_type.replace('\0', "")) else {
            return false;
        };
        let Ok(c_fp) = CString::new(fingerprint.replace('\0', "")) else {
            return false;
        };
        unsafe { (self.cb)(self.userdata, c_host.as_ptr(), port, c_type.as_ptr(), c_fp.as_ptr()) != 0 }
    }
}

struct ClientHandler {
    host: String,
    port: u16,
    verifier: HostKeyVerifier,
    rejected: Arc<Mutex<bool>>,
    status: Arc<Mutex<ChannelDiagnostics>>,
}

impl client::Handler for ClientHandler {
    type Error = russh::Error;

    async fn check_server_key(
        &mut self,
        server_public_key: &PublicKeyOrCertificate,
    ) -> Result<bool, Self::Error> {
        let pubkey = server_public_key.public_key();
        let algorithm = pubkey.algorithm();
        let key_type = algorithm.as_str();
        let fingerprint = pubkey.fingerprint(HashAlg::Sha256).to_string();
        let accepted = self
            .verifier
            .verify(&self.host, self.port, key_type, &fingerprint);
        if !accepted {
            *self.rejected.lock().unwrap_or_else(|e| e.into_inner()) = true;
        }
        Ok(accepted)
    }

    async fn disconnected(
        &mut self,
        reason: client::DisconnectReason<Self::Error>,
    ) -> Result<(), Self::Error> {
        match reason {
            client::DisconnectReason::ReceivedDisconnect(info) => {
                if !matches!(info.reason_code, Disconnect::ByApplication) {
                    let msg = if info.message.trim().is_empty() {
                        format!("SSH server disconnected ({:?})", info.reason_code)
                    } else {
                        info.message.trim().to_string()
                    };
                    self.status
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .set_disconnect_error(msg);
                }
                Ok(())
            }
            client::DisconnectReason::Error(err) => {
                self.status
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .set_disconnect_error(format!("SSH connection lost: {err}"));
                Err(err)
            }
        }
    }
}

pub struct EmbeddedSshChannel {
    pub reader: Pin<Box<dyn AsyncRead + Unpin + Send>>,
    pub writer: Pin<Box<dyn AsyncWrite + Unpin + Send>>,
    pub session: EmbeddedSshSession,
}

pub struct EmbeddedSshSession {
    status: Arc<Mutex<ChannelDiagnostics>>,
    handle: client::Handle<ClientHandler>,
    pump_task: Option<JoinHandle<()>>,
}

impl EmbeddedSshSession {
    /// Briefly wait for the channel reader task to drain trailing stderr,
    /// `ExitStatus`, `ExitSignal`, and `Close` after stdout EOF.
    pub async fn drain_diagnostics(&mut self) {
        if let Some(mut task) = self.pump_task.take() {
            if tokio::time::timeout(DRAIN_TIMEOUT, &mut task).await.is_err() {
                task.abort();
                self.status
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .drain_timed_out = true;
            }
        }
    }

    pub async fn close(mut self) {
        if let Some(task) = self.pump_task.take() {
            task.abort();
        }
        let _ = tokio::time::timeout(
            Duration::from_millis(300),
            self.handle.disconnect(Disconnect::ByApplication, "", "en"),
        )
        .await;
    }

    pub fn take_stderr(&self) -> String {
        let guard = self.status.lock().unwrap_or_else(|e| e.into_inner());
        format_stderr(&guard.stderr)
    }

    /// Returns a human-readable error if the remote command exited abnormally
    /// or the SSH channel/transport ended unexpectedly.
    pub fn abnormal_reason(&self) -> Option<String> {
        let guard = self.status.lock().unwrap_or_else(|e| e.into_inner());
        let stderr = format_stderr(&guard.stderr);
        if let Some(sig) = &guard.exit_signal {
            return Some(if !stderr.is_empty() {
                stderr
            } else {
                format!("Remote command terminated by signal {sig}")
            });
        }
        if let Some(code) = guard.exit_status {
            if code != 0 {
                return Some(if !stderr.is_empty() {
                    stderr
                } else {
                    format!("Remote command exited with status {code}")
                });
            }
            return None;
        }
        if let Some(err) = &guard.disconnect_error {
            return Some(if !stderr.is_empty() {
                stderr
            } else {
                err.clone()
            });
        }
        if guard.drain_timed_out {
            return Some(if !stderr.is_empty() {
                stderr
            } else {
                "Remote command did not report exit status before timeout".into()
            });
        }
        if !guard.saw_eof && !guard.saw_close {
            return Some(if !stderr.is_empty() {
                stderr
            } else {
                "SSH connection closed unexpectedly".into()
            });
        }
        None
    }
}

#[derive(Default)]
pub struct ChannelDiagnostics {
    stderr: Vec<u8>,
    exit_status: Option<u32>,
    exit_signal: Option<String>,
    disconnect_error: Option<String>,
    saw_eof: bool,
    saw_close: bool,
    drain_timed_out: bool,
}

impl ChannelDiagnostics {
    fn push_stderr(&mut self, chunk: &[u8]) {
        self.stderr.extend_from_slice(chunk);
        if self.stderr.len() > MAX_STDERR_BYTES {
            let excess = self.stderr.len() - MAX_STDERR_BYTES;
            self.stderr.drain(..excess);
        }
    }

    fn set_disconnect_error(&mut self, msg: String) {
        if self.disconnect_error.is_none() {
            self.disconnect_error = Some(msg);
        }
    }
}

fn spawn_stdout_pump(
    mut read_half: ChannelReadHalf,
    initial_data: Option<bytes::Bytes>,
    status: Arc<Mutex<ChannelDiagnostics>>,
) -> (Pin<Box<dyn AsyncRead + Unpin + Send>>, JoinHandle<()>) {
    let (pipe_wr, pipe_rd) = tokio::io::duplex(256 * 1024);
    let task = tokio::spawn(async move {
        let mut pipe_wr = Some(pipe_wr);
        if let Some(data) = initial_data {
            if !data.is_empty() {
                if let Some(wr) = pipe_wr.as_mut() {
                    if wr.write_all(&data).await.is_err() {
                        pipe_wr = None;
                    }
                }
            }
        }
        while let Some(msg) = read_half.wait().await {
            match msg {
                ChannelMsg::Data { data } => {
                    if !data.is_empty() {
                        if let Some(wr) = pipe_wr.as_mut() {
                            if wr.write_all(&data).await.is_err() {
                                pipe_wr = None;
                            }
                        }
                    }
                }
                ChannelMsg::ExtendedData { data, ext } if ext == 1 => {
                    status
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .push_stderr(&data);
                }
                ChannelMsg::ExitStatus { exit_status } => {
                    status
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .exit_status = Some(exit_status);
                }
                ChannelMsg::ExitSignal {
                    signal_name,
                    error_message,
                    ..
                } => {
                    let detail = if error_message.trim().is_empty() {
                        format!("{signal_name:?}")
                    } else {
                        format!("{signal_name:?} ({})", error_message.trim())
                    };
                    status
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .exit_signal = Some(detail);
                }
                ChannelMsg::Eof => {
                    status
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .saw_eof = true;
                    // Signal stdout EOF to the protocol loop, then keep draining
                    // so ExitStatus / ExitSignal / trailing stderr arrive before Close.
                    if let Some(mut wr) = pipe_wr.take() {
                        let _ = wr.shutdown().await;
                    }
                }
                ChannelMsg::Close => {
                    status
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .saw_close = true;
                    break;
                }
                ChannelMsg::Failure => break,
                _ => {}
            }
        }
        if let Some(mut wr) = pipe_wr.take() {
            let _ = wr.shutdown().await;
        }
    });
    (Box::pin(pipe_rd), task)
}

fn posix_shell_quote(arg: &str) -> String {
    let mut out = String::with_capacity(arg.len() + 2);
    out.push('\'');
    for ch in arg.chars() {
        if ch == '\'' {
            out.push_str("'\\''");
        } else {
            out.push(ch);
        }
    }
    out.push('\'');
    out
}

pub fn build_exec_command(server_bin: &str) -> String {
    format!("{} --stdio --headless", posix_shell_quote(server_bin))
}

fn format_stderr(bytes: &[u8]) -> String {
    let text = String::from_utf8_lossy(bytes);
    text.lines()
        .rev()
        .map(str::trim)
        .find(|line| !line.is_empty())
        .unwrap_or("")
        .to_string()
}

pub fn generate_ed25519_keypair(comment: &str) -> Result<(String, String), String> {
    let mut key = PrivateKey::random(&mut rand::rng(), russh::keys::Algorithm::Ed25519)
        .map_err(|e| format!("Failed to generate Ed25519 key: {e}"))?;
    if !comment.is_empty() {
        key.set_comment(comment);
    }
    let private_pem = key
        .to_openssh(russh::keys::ssh_key::LineEnding::LF)
        .map_err(|e| format!("Failed to encode private key: {e}"))?
        .to_string();
    let public_line = key
        .public_key()
        .to_openssh()
        .map_err(|e| format!("Failed to encode public key: {e}"))?;
    Ok((private_pem, public_line))
}

fn decode_base64_strict(input: &str) -> Result<Vec<u8>, String> {
    let bytes = input.as_bytes();
    if bytes.is_empty() || bytes.len() % 4 != 0 {
        return Err("Invalid SSH private key: invalid Base64 length".to_string());
    }
    let val = |b: u8| -> Option<u8> {
        match b {
            b'A'..=b'Z' => Some(b - b'A'),
            b'a'..=b'z' => Some(b - b'a' + 26),
            b'0'..=b'9' => Some(b - b'0' + 52),
            b'+' => Some(62),
            b'/' => Some(63),
            _ => None,
        }
    };
    let mut out = Vec::with_capacity(bytes.len() / 4 * 3);
    for (idx, chunk) in bytes.chunks_exact(4).enumerate() {
        let is_last = (idx + 1) * 4 == bytes.len();
        let a = val(chunk[0]).ok_or_else(|| "Invalid Base64 in PEM body".to_string())?;
        let b = val(chunk[1]).ok_or_else(|| "Invalid Base64 in PEM body".to_string())?;
        out.push((a << 2) | (b >> 4));
        if chunk[2] == b'=' {
            if !is_last || chunk[3] != b'=' {
                return Err("Invalid Base64 padding in PEM body".to_string());
            }
            break;
        }
        let c = val(chunk[2]).ok_or_else(|| "Invalid Base64 in PEM body".to_string())?;
        out.push((b << 4) | (c >> 2));
        if chunk[3] == b'=' {
            if !is_last {
                return Err("Invalid Base64 padding in PEM body".to_string());
            }
            break;
        }
        let d = val(chunk[3]).ok_or_else(|| "Invalid Base64 in PEM body".to_string())?;
        out.push((c << 6) | d);
    }
    Ok(out)
}

fn read_der_tlv(data: &[u8]) -> Option<(u8, &[u8], &[u8])> {
    let &tag = data.first()?;
    let &len_byte = data.get(1)?;
    let (len, header_len) = if len_byte & 0x80 == 0 {
        (len_byte as usize, 2usize)
    } else {
        let n = (len_byte & 0x7F) as usize;
        if n == 0 || n > 4 || data.len() < 2 + n {
            return None;
        }
        let mut len = 0usize;
        for &b in &data[2..2 + n] {
            len = (len << 8) | (b as usize);
        }
        (len, 2 + n)
    };
    if data.len() < header_len + len {
        return None;
    }
    Some((tag, &data[header_len..header_len + len], &data[header_len + len..]))
}

fn verify_pkcs8_v2_ed25519_public_key(der: &[u8], expected_pub: &[u8; 32]) -> Result<(), String> {
    let Some((0x30, mut inner, rest)) = read_der_tlv(der) else {
        return Err("Invalid PKCS#8 DER structure".to_string());
    };
    if !rest.is_empty() {
        return Err("Invalid PKCS#8 DER trailing bytes".to_string());
    }
    // version, algorithm, privateKey
    let Some((0x02, _, after_ver)) = read_der_tlv(inner) else {
        return Err("Invalid PKCS#8 version".to_string());
    };
    let Some((0x30, _, after_alg)) = read_der_tlv(after_ver) else {
        return Err("Invalid PKCS#8 algorithm".to_string());
    };
    let Some((0x04, _, after_priv)) = read_der_tlv(after_alg) else {
        return Err("Invalid PKCS#8 private key".to_string());
    };
    inner = after_priv;
    if let Some((0xA0, _, after_attrs)) = read_der_tlv(inner) {
        inner = after_attrs;
    }
    if let Some((0x81, pub_bits, after_pub)) = read_der_tlv(inner) {
        if !after_pub.is_empty()
            || pub_bits.len() != 33
            || pub_bits[0] != 0x00
            || &pub_bits[1..] != expected_pub.as_slice()
        {
            return Err("Invalid SSH private key: embedded PKCS#8 public key does not match private key".to_string());
        }
    }
    Ok(())
}

pub fn validate_private_key(private_key_pem: &str, passphrase: Option<&str>) -> Result<(), String> {
    let trimmed = private_key_pem.trim();
    if trimmed.is_empty() {
        return Err("SSH private key is empty".to_string());
    }
    let lines: Vec<&str> = trimmed
        .lines()
        .map(|l| l.trim_end_matches('\r'))
        .filter(|l| !l.is_empty())
        .collect();
    if lines.len() < 3 {
        return Err("Invalid SSH private key: incomplete PEM block".to_string());
    }
    let first = lines[0];
    let last = *lines.last().unwrap();
    let Some(label) = first
        .strip_prefix("-----BEGIN ")
        .and_then(|rest| rest.strip_suffix("-----"))
        .filter(|l| l.ends_with("PRIVATE KEY"))
    else {
        return Err("Invalid SSH private key: expected a PEM private key header".to_string());
    };
    if last != format!("-----END {label}-----") {
        return Err(format!(
            "Incomplete SSH private key: missing -----END {label}-----"
        ));
    }

    let allows_legacy_headers = matches!(label, "RSA PRIVATE KEY" | "EC PRIVATE KEY" | "DSA PRIVATE KEY");
    let mut saw_body = false;
    let mut b64_body = String::new();
    for &line in &lines[1..lines.len() - 1] {
        if line.starts_with("-----BEGIN ") || line.starts_with("-----END ") {
            return Err("Invalid SSH private key: expected a single PEM block".to_string());
        }
        if allows_legacy_headers && !saw_body {
            if let Some((k, _)) = line.split_once(':') {
                if matches!(k.trim().to_ascii_lowercase().as_str(), "proc-type" | "dek-info") {
                    continue;
                }
            }
        }
        saw_body = true;
        if !line
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'+' | b'/' | b'='))
        {
            return Err("Invalid SSH private key: unexpected characters in PEM body".to_string());
        }
        b64_body.push_str(line);
    }
    if !saw_body {
        return Err("Invalid SSH private key: empty PEM body".to_string());
    }
    let decoded_der = decode_base64_strict(&b64_body)?;

    let pass = passphrase.filter(|s| !s.is_empty());
    let key = match label {
        "ENCRYPTED PRIVATE KEY" => {
            if pass.is_none() {
                return Err("Invalid SSH private key: encrypted PKCS#8 key requires a passphrase".to_string());
            }
            if decode_secret_key(trimmed, None).is_ok() {
                return Err("Invalid SSH private key: PKCS#8 payload is not encrypted".to_string());
            }
            decode_secret_key(trimmed, pass)
                .map_err(|e| format!("Invalid SSH private key: {e}"))?
        }
        "PRIVATE KEY" => {
            if pass.is_some() {
                return Err(
                    "Invalid SSH private key: unencrypted PKCS#8 key must not have a passphrase"
                        .to_string(),
                );
            }
            decode_secret_key(trimmed, None)
                .map_err(|e| format!("Invalid SSH private key: {e}"))?
        }
        _ => decode_secret_key(trimmed, pass)
            .map_err(|e| format!("Invalid SSH private key: {e}"))?,
    };

    if label == "PRIVATE KEY" {
        if let Some(ed) = key.key_data().ed25519() {
            verify_pkcs8_v2_ed25519_public_key(&decoded_der, &ed.public.0)?;
        }
    }

    let sig = key
        .sign("jemmina-key-check", HashAlg::Sha256, b"verify")
        .map_err(|e| format!("Invalid SSH private key: {e}"))?;
    key.public_key()
        .verify("jemmina-key-check", b"verify", &sig)
        .map_err(|e| format!("SSH private key failed self-verification: {e}"))?;
    Ok(())
}

pub async fn connect_embedded_ssh(
    target: &EmbeddedSshTarget,
) -> Result<EmbeddedSshChannel, SessionError> {
    let mut key_parse_error: Option<String> = None;
    let parsed_key = match target.private_key_pem.as_deref() {
        Some(pem) if !pem.is_empty() => {
            let pass = target.passphrase.as_deref().filter(|s| !s.is_empty());
            match decode_secret_key(pem, pass) {
                Ok(key) => Some(Arc::new(key)),
                Err(e) => {
                    let msg = format!("Invalid SSH private key: {e}");
                    if target.password.as_deref().is_none_or(str::is_empty) {
                        return Err(SessionError::new(-1, msg));
                    }
                    key_parse_error = Some(msg);
                    None
                }
            }
        }
        _ => None,
    };

    let addr = if let Ok(ip) = target.host.parse::<std::net::IpAddr>() {
        SocketAddr::new(ip, target.port).to_string()
    } else {
        format!("{}:{}", target.host, target.port)
    };

    let tcp = tokio::time::timeout(CONNECT_TIMEOUT, TcpStream::connect(&addr))
        .await
        .map_err(|_| SessionError::new(-1, format!("SSH connection to {addr} timed out")))?
        .map_err(|e| SessionError::new(-1, format!("SSH connect failed: {e}")))?;
    let _ = tcp.set_nodelay(true);

    let mut cfg = client::Config::default();
    cfg.nodelay = true;
    cfg.window_size = CHANNEL_WINDOW_SIZE;
    cfg.maximum_packet_size = MAX_PACKET_SIZE;
    cfg.keepalive_interval = Some(Duration::from_secs(15));
    cfg.keepalive_max = 3;

    let rejected = Arc::new(Mutex::new(false));
    let status = Arc::new(Mutex::new(ChannelDiagnostics::default()));
    let handler = ClientHandler {
        host: target.host.clone(),
        port: target.port,
        verifier: target.host_key_cb,
        rejected: Arc::clone(&rejected),
        status: Arc::clone(&status),
    };

    let mut session = tokio::time::timeout(
        CONNECT_TIMEOUT,
        client::connect_stream(Arc::new(cfg), tcp, handler),
    )
    .await
    .map_err(|_| SessionError::new(-1, "SSH handshake timed out"))?
    .map_err(|e| {
        if *rejected.lock().unwrap_or_else(|e| e.into_inner()) {
            SessionError::new(-1, "SSH host key verification rejected")
        } else {
            SessionError::new(-1, format!("SSH handshake failed: {e}"))
        }
    })?;

    let mut authed = false;
    if let Some(key) = parsed_key {
        let hash_alg = tokio::time::timeout(CONNECT_TIMEOUT, session.best_supported_rsa_hash())
            .await
            .map_err(|_| SessionError::new(-1, "SSH authentication timed out"))?
            .map_err(|e| SessionError::new(-1, format!("SSH auth negotiation failed: {e}")))?
            .flatten();
        let res = tokio::time::timeout(
            CONNECT_TIMEOUT,
            session.authenticate_publickey(
                &target.username,
                PrivateKeyWithHashAlg::new(key, hash_alg),
            ),
        )
        .await
        .map_err(|_| SessionError::new(-1, "SSH authentication timed out"))?
        .map_err(|e| SessionError::new(-1, format!("SSH public key auth failed: {e}")))?;
        authed = res.success();
    }

    if !authed {
        if let Some(password) = target.password.as_deref().filter(|s| !s.is_empty()) {
            let res = tokio::time::timeout(
                CONNECT_TIMEOUT,
                session.authenticate_password(&target.username, password),
            )
            .await
            .map_err(|_| SessionError::new(-1, "SSH authentication timed out"))?
            .map_err(|e| SessionError::new(-1, format!("SSH password auth failed: {e}")))?;
            authed = res.success();
        }
    }

    if !authed {
        let _ = session
            .disconnect(Disconnect::ByApplication, "", "en")
            .await;
        let msg = key_parse_error.unwrap_or_else(|| "SSH authentication failed".into());
        return Err(SessionError::new(-1, msg));
    }

    let channel = tokio::time::timeout(CONNECT_TIMEOUT, session.channel_open_session())
        .await
        .map_err(|_| SessionError::new(-1, "Timed out opening SSH session channel"))?
        .map_err(|e| SessionError::new(-1, format!("Failed to open SSH session channel: {e}")))?;
    let cmd = build_exec_command(&target.server_bin);
    tokio::time::timeout(CONNECT_TIMEOUT, channel.exec(true, cmd))
        .await
        .map_err(|_| SessionError::new(-1, "Timed out starting remote gliff-server"))?
        .map_err(|e| SessionError::new(-1, format!("Failed to start remote gliff-server: {e}")))?;

    let (mut read_half, write_half) = channel.split();
    let mut initial_data: Option<bytes::Bytes> = None;

    // Wait for the SSH server's exec reply while preserving any early data/stderr.
    loop {
        match tokio::time::timeout(CONNECT_TIMEOUT, read_half.wait()).await {
            Ok(Some(ChannelMsg::Success)) => break,
            Ok(Some(ChannelMsg::Failure)) => {
                let _ = session
                    .disconnect(Disconnect::ByApplication, "", "en")
                    .await;
                return Err(SessionError::new(
                    -1,
                    "Remote SSH server rejected the exec request",
                ));
            }
            Ok(Some(ChannelMsg::Data { data })) => {
                if !data.is_empty() {
                    initial_data = Some(data);
                    break;
                }
            }
            Ok(Some(ChannelMsg::ExtendedData { data, ext })) if ext == 1 => {
                status
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .push_stderr(&data);
            }
            Ok(Some(ChannelMsg::ExitStatus { exit_status })) => {
                status
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .exit_status = Some(exit_status);
            }
            Ok(Some(ChannelMsg::Eof | ChannelMsg::Close)) | Ok(None) => {
                let stderr = format_stderr(&status.lock().unwrap_or_else(|e| e.into_inner()).stderr);
                let _ = session
                    .disconnect(Disconnect::ByApplication, "", "en")
                    .await;
                let msg = if !stderr.is_empty() {
                    stderr
                } else {
                    "SSH channel closed before remote command started".into()
                };
                return Err(SessionError::new(-1, msg));
            }
            Ok(Some(_)) => {}
            Err(_) => {
                let _ = session
                    .disconnect(Disconnect::ByApplication, "", "en")
                    .await;
                return Err(SessionError::new(-1, "Timed out waiting for remote gliff-server"));
            }
        }
    }

    let writer = Box::pin(write_half.make_writer());
    let (reader, pump_task) = spawn_stdout_pump(read_half, initial_data, Arc::clone(&status));

    Ok(EmbeddedSshChannel {
        reader,
        writer,
        session: EmbeddedSshSession {
            status,
            handle: session,
            pump_task: Some(pump_task),
        },
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::borrow::Cow;
    use std::ffi::CStr;

    use russh::server::{self, Response, Server as _, Session, VerifiedPublicKey};
    use russh::{Channel, ChannelId, Sig};
    use tokio::net::TcpListener;

    use crate::proto::{
        ChromaMode, ClientMsg, Codec, Framed, OutputInfo, ServerMsg, SessionInfo, VideoPipeline,
        PROTOCOL_VERSION,
    };
    use crate::{
        gliff_generate_ed25519_key, gliff_send_key, gliff_session_create_embedded_ssh,
        gliff_session_destroy, gliff_validate_private_key, GliffCallbacks, GLIFF_CHROMA_SINGLE420,
        GLIFF_STATE_CONNECTED, GLIFF_STATE_DISCONNECTED,
    };

    #[test]
    fn shell_quote_escapes_single_quotes() {
        assert_eq!(
            build_exec_command("gliff-server"),
            "'gliff-server' --stdio --headless"
        );
        assert_eq!(
            build_exec_command("/tmp/a'b/gliff-server"),
            "'/tmp/a'\\''b/gliff-server' --stdio --headless"
        );
    }

    #[derive(Clone, Copy)]
    enum PostFrameAction {
        WaitForBye,
        EofThenExitStatus(u32),
        EofThenDelayedExitStatus(u32, u64),
        EofThenKillSignal,
    }

    #[derive(Clone)]
    struct TestSshServer {
        expected_user: String,
        accepted_pubkey: Option<russh::keys::PublicKey>,
        accepted_password: Option<String>,
        accept_kbi_only: bool,
        kbi_called: Arc<Mutex<bool>>,
        fail_stderr: Option<String>,
        post_frame: PostFrameAction,
        received_exec: Arc<Mutex<Option<String>>>,
        received_msgs: Arc<Mutex<Vec<ClientMsg>>>,
    }

    impl Default for TestSshServer {
        fn default() -> Self {
            Self {
                expected_user: "jinxin".into(),
                accepted_pubkey: None,
                accepted_password: None,
                accept_kbi_only: false,
                kbi_called: Arc::new(Mutex::new(false)),
                fail_stderr: None,
                post_frame: PostFrameAction::WaitForBye,
                received_exec: Arc::new(Mutex::new(None)),
                received_msgs: Arc::new(Mutex::new(Vec::new())),
            }
        }
    }

    impl server::Server for TestSshServer {
        type Handler = Self;

        fn new_client(&mut self, _: Option<SocketAddr>) -> Self {
            self.clone()
        }
    }

    impl server::Handler for TestSshServer {
        type Error = russh::Error;

        async fn auth_publickey(
            &mut self,
            user: &str,
            key: VerifiedPublicKey<'_>,
        ) -> Result<server::Auth, Self::Error> {
            if user == self.expected_user {
                if let Some(expected) = &self.accepted_pubkey {
                    if expected.key_data() == key.public_key.key_data() {
                        return Ok(server::Auth::Accept);
                    }
                }
            }
            Ok(server::Auth::Reject {
                proceed_with_methods: None,
                partial_success: false,
            })
        }

        async fn auth_password(
            &mut self,
            user: &str,
            password: &str,
        ) -> Result<server::Auth, Self::Error> {
            if user == self.expected_user
                && self.accepted_password.as_deref() == Some(password)
            {
                return Ok(server::Auth::Accept);
            }
            Ok(server::Auth::Reject {
                proceed_with_methods: None,
                partial_success: false,
            })
        }

        async fn auth_keyboard_interactive<'a>(
            &'a mut self,
            user: &str,
            _submethods: &str,
            _response: Option<Response<'a>>,
        ) -> Result<server::Auth, Self::Error> {
            *self.kbi_called.lock().unwrap() = true;
            if self.accept_kbi_only && user == self.expected_user {
                return Ok(server::Auth::Partial {
                    name: Cow::Borrowed(""),
                    instructions: Cow::Borrowed(""),
                    prompts: Cow::Borrowed(&[(Cow::Borrowed("Password: "), false)]),
                });
            }
            Ok(server::Auth::reject())
        }

        async fn channel_open_session(
            &mut self,
            channel: Channel<server::Msg>,
            reply: server::ChannelOpenHandle,
            session: &mut Session,
        ) -> Result<(), Self::Error> {
            let received_exec = Arc::clone(&self.received_exec);
            let received_msgs = Arc::clone(&self.received_msgs);
            let fail_stderr = self.fail_stderr.clone();
            let post_frame = self.post_frame;
            let handle = session.handle();
            reply.accept().await;
            tokio::spawn(async move {
                let mut channel = channel;
                while let Some(msg) = channel.wait().await {
                    if let ChannelMsg::Exec { command, .. } = msg {
                        *received_exec.lock().unwrap() =
                            Some(String::from_utf8_lossy(&command).into_owned());
                        let _ = handle.channel_success(channel.id()).await;
                        if let Some(err_msg) = fail_stderr {
                            let _ = channel
                                .extended_data_bytes(1, bytes::Bytes::from(err_msg.into_bytes()))
                                .await;
                            let _ = channel.exit_status(127).await;
                            let _ = channel.eof().await;
                            let _ = channel.close().await;
                            return;
                        }

                        let chan_id = channel.id();
                        let (mut ch_rd, ch_wr) = channel.split();
                        let mut writer = Framed::new(ch_wr.make_writer());
                        let (mut reader_pipe_wr, reader_pipe_rd) = tokio::io::duplex(64 * 1024);
                        let rd_pump = tokio::spawn(async move {
                            while let Some(msg) = ch_rd.wait().await {
                                match msg {
                                    ChannelMsg::Data { data } => {
                                        if reader_pipe_wr.write_all(&data).await.is_err() {
                                            break;
                                        }
                                    }
                                    ChannelMsg::Eof | ChannelMsg::Close => break,
                                    _ => {}
                                }
                            }
                        });
                        let mut reader = Framed::new(reader_pipe_rd);

                        let hello: ClientMsg = match reader.read_msg().await {
                            Ok(m) => m,
                            Err(_) => {
                                rd_pump.abort();
                                return;
                            }
                        };
                        received_msgs.lock().unwrap().push(hello);

                        let _ = writer
                            .write_msg(&ServerMsg::HelloAck {
                                version: PROTOCOL_VERSION,
                                session: SessionInfo {
                                    headless: true,
                                    output: "HEADLESS-1".into(),
                                },
                                outputs: vec![OutputInfo {
                                    name: "HEADLESS-1".into(),
                                    width: 64,
                                    height: 48,
                                    scale_milli: 2000,
                                }],
                                features: vec![],
                            })
                            .await;
                        let _ = writer
                            .write_msg(&ServerMsg::StreamConfig {
                                codec: Codec::H264,
                                chroma: ChromaMode::Single420,
                                pipeline: Some(VideoPipeline::Cpu),
                                width: 64,
                                height: 48,
                                scale_milli: 2000,
                                extradata: vec![],
                                aux_extradata: None,
                                view_width: 64,
                                view_height: 48,
                                fps_cap: 60,
                            })
                            .await;
                        let payload = b"\x00\x00\x00\x01ios";
                        let _ = writer
                            .write_msg_with_payloads(
                                &ServerMsg::VideoFrame {
                                    frame_id: 1,
                                    pts_us: 1000,
                                    keyframe: true,
                                    damage: vec![],
                                    data_len: payload.len() as u32,
                                    aux_len: 0,
                                },
                                &[payload],
                            )
                            .await;

                        match post_frame {
                            PostFrameAction::WaitForBye => {
                                for _ in 0..4 {
                                    match reader.read_msg::<ClientMsg>().await {
                                        Ok(m) => {
                                            let bye = matches!(m, ClientMsg::Bye);
                                            received_msgs.lock().unwrap().push(m);
                                            if bye {
                                                break;
                                            }
                                        }
                                        Err(_) => break,
                                    }
                                }
                            }
                            PostFrameAction::EofThenExitStatus(code) => {
                                // Wait for FrameAck so the client is definitely connected.
                                let _ = reader.read_msg::<ClientMsg>().await;
                                let _ = ch_wr.eof().await;
                                let _ = ch_wr.exit_status(code).await;
                                let _ = ch_wr.close().await;
                            }
                            PostFrameAction::EofThenDelayedExitStatus(code, delay_ms) => {
                                let _ = reader.read_msg::<ClientMsg>().await;
                                let _ = ch_wr.eof().await;
                                tokio::time::sleep(Duration::from_millis(delay_ms)).await;
                                let _ = ch_wr.exit_status(code).await;
                                let _ = ch_wr.close().await;
                            }
                            PostFrameAction::EofThenKillSignal => {
                                let _ = reader.read_msg::<ClientMsg>().await;
                                let _ = ch_wr.eof().await;
                                let _ = handle
                                    .exit_signal_request(
                                        chan_id,
                                        Sig::KILL,
                                        false,
                                        String::new(),
                                        String::new(),
                                    )
                                    .await;
                                let _ = ch_wr.close().await;
                            }
                        }
                        rd_pump.abort();
                        return;
                    }
                }
            });
            Ok(())
        }

        async fn exec_request(
            &mut self,
            _channel: ChannelId,
            _data: &[u8],
            _session: &mut Session,
        ) -> Result<(), Self::Error> {
            Ok(())
        }
    }

    fn start_test_ssh_server(
        server: TestSshServer,
    ) -> (u16, String, std::thread::JoinHandle<()>) {
        let host_key =
            PrivateKey::random(&mut rand::rng(), russh::keys::Algorithm::Ed25519).unwrap();
        let expected_fp = host_key.public_key().fingerprint(HashAlg::Sha256).to_string();

        let std_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        std_listener.set_nonblocking(true).unwrap();
        let port = std_listener.local_addr().unwrap().port();

        let handle = std::thread::spawn(move || {
            let rt = tokio::runtime::Builder::new_current_thread()
                .enable_all()
                .build()
                .unwrap();
            rt.block_on(async move {
                let mut cfg = server::Config::default();
                cfg.keys.push(host_key);
                cfg.inactivity_timeout = Some(Duration::from_secs(10));
                cfg.auth_rejection_time = Duration::from_millis(50);
                cfg.auth_rejection_time_initial = Some(Duration::from_millis(0));
                let listener = TcpListener::from_std(std_listener).unwrap();
                let mut srv = server;
                let run = srv.run_on_socket(Arc::new(cfg), &listener);
                let _ = tokio::time::timeout(Duration::from_secs(5), run).await;
            });
        });
        (port, expected_fp, handle)
    }

    #[test]
    fn embedded_ssh_pubkey_session_streams_and_verifies_host_key() {
        let comment = CString::new("jemmina-ios-test").unwrap();
        let mut priv_buf = [0 as c_char; 4096];
        let mut pub_buf = [0 as c_char; 1024];
        let mut err_buf = [0 as c_char; 256];
        let rc = gliff_generate_ed25519_key(
            comment.as_ptr(),
            priv_buf.as_mut_ptr(),
            priv_buf.len() as i32,
            pub_buf.as_mut_ptr(),
            pub_buf.len() as i32,
            err_buf.as_mut_ptr(),
            err_buf.len() as i32,
        );
        assert_eq!(rc, 0);
        let pub_str = unsafe { CStr::from_ptr(pub_buf.as_ptr()) }
            .to_string_lossy()
            .into_owned();
        assert!(pub_str.starts_with("ssh-ed25519 "));
        assert!(pub_str.contains("jemmina-ios-test"));
        let pubkey = russh::keys::PublicKey::from_openssh(&pub_str).unwrap();

        let received_exec = Arc::new(Mutex::new(None));
        let received_msgs = Arc::new(Mutex::new(Vec::new()));
        let (port, expected_fp, _srv_thread) = start_test_ssh_server(TestSshServer {
            accepted_pubkey: Some(pubkey),
            received_exec: Arc::clone(&received_exec),
            received_msgs: Arc::clone(&received_msgs),
            ..Default::default()
        });

        #[derive(Default)]
        struct Seen {
            host_keys: Vec<(String, u16, String, String)>,
            states: Vec<(i32, i32, String)>,
            chromas: Vec<i32>,
            frames: Vec<Vec<u8>>,
        }
        let seen = Box::into_raw(Box::new(Mutex::new(Seen::default())));

        unsafe extern "C" fn on_host_key(
            ud: *mut c_void,
            host: *const c_char,
            port: u16,
            key_type: *const c_char,
            fp: *const c_char,
        ) -> i32 {
            let s = &*(ud as *const Mutex<Seen>);
            s.lock().unwrap().host_keys.push((
                CStr::from_ptr(host).to_string_lossy().into_owned(),
                port,
                CStr::from_ptr(key_type).to_string_lossy().into_owned(),
                CStr::from_ptr(fp).to_string_lossy().into_owned(),
            ));
            1
        }

        unsafe extern "C" fn on_state(ud: *mut c_void, state: i32, code: i32, msg: *const c_char) {
            let s = &*(ud as *const Mutex<Seen>);
            s.lock().unwrap().states.push((
                state,
                code,
                CStr::from_ptr(msg).to_string_lossy().into_owned(),
            ));
        }

        unsafe extern "C" fn on_config(
            ud: *mut c_void,
            _codec: i32,
            chroma: i32,
            _w: u32,
            _h: u32,
            _scale: u32,
            _vw: u32,
            _vh: u32,
            _ex: *const u8,
            _ex_len: i32,
            _aex: *const u8,
            _aex_len: i32,
        ) {
            let s = &*(ud as *const Mutex<Seen>);
            s.lock().unwrap().chromas.push(chroma);
        }

        unsafe extern "C" fn on_frame(
            ud: *mut c_void,
            _frame_id: u64,
            _key: i32,
            main: *const u8,
            main_len: i32,
            _aux: *const u8,
            _aux_len: i32,
        ) {
            let s = &*(ud as *const Mutex<Seen>);
            let data = std::slice::from_raw_parts(main, main_len as usize).to_vec();
            s.lock().unwrap().frames.push(data);
        }

        let host = CString::new("127.0.0.1").unwrap();
        let user = CString::new("jinxin").unwrap();
        let cfg = GliffEmbeddedSshConfig {
            host: host.as_ptr(),
            port,
            username: user.as_ptr(),
            private_key_pem: priv_buf.as_ptr(),
            passphrase: std::ptr::null(),
            password: std::ptr::null(),
            server_bin: std::ptr::null(),
            keymap: std::ptr::null(),
            single_420_only: 1,
            on_host_key: Some(on_host_key),
        };
        let cbs = GliffCallbacks {
            userdata: seen.cast(),
            on_state: Some(on_state),
            on_stream_config: Some(on_config),
            on_video_frame: Some(on_frame),
            on_clipboard_text: None,
        };

        let handle = gliff_session_create_embedded_ssh(
            &cfg,
            cbs,
            err_buf.as_mut_ptr(),
            err_buf.len() as i32,
        );
        assert_ne!(handle, 0);

        let deadline = std::time::Instant::now() + Duration::from_secs(5);
        while unsafe { &*seen }.lock().unwrap().frames.is_empty()
            && std::time::Instant::now() < deadline
        {
            std::thread::sleep(Duration::from_millis(10));
        }

        gliff_send_key(handle, 30, 1);
        std::thread::sleep(Duration::from_millis(50));
        gliff_session_destroy(handle);

        let seen = unsafe { Box::from_raw(seen) }.into_inner().unwrap();
        assert_eq!(seen.host_keys.len(), 1);
        assert_eq!(seen.host_keys[0].0, "127.0.0.1");
        assert_eq!(seen.host_keys[0].1, port);
        assert_eq!(seen.host_keys[0].2, "ssh-ed25519");
        assert_eq!(seen.host_keys[0].3, expected_fp);
        assert!(seen
            .states
            .iter()
            .any(|(st, code, _)| *st == GLIFF_STATE_CONNECTED && *code == 0));
        assert_eq!(seen.chromas, vec![GLIFF_CHROMA_SINGLE420]);
        assert_eq!(seen.frames, vec![b"\x00\x00\x00\x01ios".to_vec()]);

        assert_eq!(
            received_exec.lock().unwrap().as_deref(),
            Some("'gliff-server' --stdio --headless")
        );
        let msgs = received_msgs.lock().unwrap();
        assert!(matches!(
            msgs.first(),
            Some(ClientMsg::Hello { caps, .. }) if caps.chroma == vec![ChromaMode::Single420]
        ));
        assert!(msgs.contains(&ClientMsg::Key {
            keycode: 30,
            pressed: true,
        }));
    }

    #[test]
    fn embedded_ssh_rejects_untrusted_host_key() {
        let (port, _fp, _srv_thread) = start_test_ssh_server(TestSshServer {
            accepted_password: Some("secret".into()),
            ..Default::default()
        });

        let states = Box::into_raw(Box::new(Mutex::new(Vec::<(i32, i32, String)>::new())));

        unsafe extern "C" fn reject_host_key(
            _ud: *mut c_void,
            _host: *const c_char,
            _port: u16,
            _key_type: *const c_char,
            _fp: *const c_char,
        ) -> i32 {
            0
        }

        unsafe extern "C" fn on_state(ud: *mut c_void, state: i32, code: i32, msg: *const c_char) {
            let s = &*(ud as *const Mutex<Vec<(i32, i32, String)>>);
            s.lock().unwrap().push((
                state,
                code,
                CStr::from_ptr(msg).to_string_lossy().into_owned(),
            ));
        }

        let host = CString::new("127.0.0.1").unwrap();
        let user = CString::new("jinxin").unwrap();
        let pass = CString::new("secret").unwrap();
        let cfg = GliffEmbeddedSshConfig {
            host: host.as_ptr(),
            port,
            username: user.as_ptr(),
            private_key_pem: std::ptr::null(),
            passphrase: std::ptr::null(),
            password: pass.as_ptr(),
            server_bin: std::ptr::null(),
            keymap: std::ptr::null(),
            single_420_only: 1,
            on_host_key: Some(reject_host_key),
        };
        let cbs = GliffCallbacks {
            userdata: states.cast(),
            on_state: Some(on_state),
            on_stream_config: None,
            on_video_frame: None,
            on_clipboard_text: None,
        };

        let handle = gliff_session_create_embedded_ssh(&cfg, cbs, std::ptr::null_mut(), 0);
        assert_ne!(handle, 0);

        let deadline = std::time::Instant::now() + Duration::from_secs(5);
        while !unsafe { &*states }
            .lock()
            .unwrap()
            .iter()
            .any(|(st, _, _)| *st == GLIFF_STATE_DISCONNECTED)
            && std::time::Instant::now() < deadline
        {
            std::thread::sleep(Duration::from_millis(10));
        }
        gliff_session_destroy(handle);

        let states = unsafe { Box::from_raw(states) }.into_inner().unwrap();
        assert!(states.iter().any(|(st, code, msg)| {
            *st == GLIFF_STATE_DISCONNECTED && *code != 0 && msg.contains("host key")
        }));
    }

    #[test]
    fn embedded_ssh_password_auth_reports_remote_stderr() {
        let (port, _fp, _srv_thread) = start_test_ssh_server(TestSshServer {
            accepted_password: Some("secret".into()),
            fail_stderr: Some("bash: gliff-server: command not found\n".into()),
            ..Default::default()
        });

        let states = Box::into_raw(Box::new(Mutex::new(Vec::<(i32, i32, String)>::new())));

        unsafe extern "C" fn accept_host_key(
            _ud: *mut c_void,
            _host: *const c_char,
            _port: u16,
            _key_type: *const c_char,
            _fp: *const c_char,
        ) -> i32 {
            1
        }

        unsafe extern "C" fn on_state(ud: *mut c_void, state: i32, code: i32, msg: *const c_char) {
            let s = &*(ud as *const Mutex<Vec<(i32, i32, String)>>);
            s.lock().unwrap().push((
                state,
                code,
                CStr::from_ptr(msg).to_string_lossy().into_owned(),
            ));
        }

        let host = CString::new("127.0.0.1").unwrap();
        let user = CString::new("jinxin").unwrap();
        let pass = CString::new("secret").unwrap();
        let cfg = GliffEmbeddedSshConfig {
            host: host.as_ptr(),
            port,
            username: user.as_ptr(),
            private_key_pem: std::ptr::null(),
            passphrase: std::ptr::null(),
            password: pass.as_ptr(),
            server_bin: std::ptr::null(),
            keymap: std::ptr::null(),
            single_420_only: 1,
            on_host_key: Some(accept_host_key),
        };
        let cbs = GliffCallbacks {
            userdata: states.cast(),
            on_state: Some(on_state),
            on_stream_config: None,
            on_video_frame: None,
            on_clipboard_text: None,
        };

        let handle = gliff_session_create_embedded_ssh(&cfg, cbs, std::ptr::null_mut(), 0);
        assert_ne!(handle, 0);

        let deadline = std::time::Instant::now() + Duration::from_secs(5);
        while !unsafe { &*states }
            .lock()
            .unwrap()
            .iter()
            .any(|(st, _, _)| *st == GLIFF_STATE_DISCONNECTED)
            && std::time::Instant::now() < deadline
        {
            std::thread::sleep(Duration::from_millis(10));
        }
        gliff_session_destroy(handle);

        let states = unsafe { Box::from_raw(states) }.into_inner().unwrap();
        assert!(states.iter().any(|(st, code, msg)| {
            *st == GLIFF_STATE_DISCONNECTED
                && *code != 0
                && msg.contains("gliff-server: command not found")
        }));
    }

    fn run_password_session_until_disconnected(
        server: TestSshServer,
        password: &str,
    ) -> Vec<(i32, i32, String)> {
        let (port, _fp, _srv_thread) = start_test_ssh_server(server);
        let states = Box::into_raw(Box::new(Mutex::new(Vec::<(i32, i32, String)>::new())));

        unsafe extern "C" fn accept_host_key(
            _ud: *mut c_void,
            _host: *const c_char,
            _port: u16,
            _key_type: *const c_char,
            _fp: *const c_char,
        ) -> i32 {
            1
        }

        unsafe extern "C" fn on_state(ud: *mut c_void, state: i32, code: i32, msg: *const c_char) {
            let s = &*(ud as *const Mutex<Vec<(i32, i32, String)>>);
            s.lock().unwrap().push((
                state,
                code,
                CStr::from_ptr(msg).to_string_lossy().into_owned(),
            ));
        }

        let host = CString::new("127.0.0.1").unwrap();
        let user = CString::new("jinxin").unwrap();
        let pass = CString::new(password).unwrap();
        let cfg = GliffEmbeddedSshConfig {
            host: host.as_ptr(),
            port,
            username: user.as_ptr(),
            private_key_pem: std::ptr::null(),
            passphrase: std::ptr::null(),
            password: pass.as_ptr(),
            server_bin: std::ptr::null(),
            keymap: std::ptr::null(),
            single_420_only: 1,
            on_host_key: Some(accept_host_key),
        };
        let cbs = GliffCallbacks {
            userdata: states.cast(),
            on_state: Some(on_state),
            on_stream_config: None,
            on_video_frame: None,
            on_clipboard_text: None,
        };

        let handle = gliff_session_create_embedded_ssh(&cfg, cbs, std::ptr::null_mut(), 0);
        assert_ne!(handle, 0);

        let deadline = std::time::Instant::now() + Duration::from_secs(5);
        while !unsafe { &*states }
            .lock()
            .unwrap()
            .iter()
            .any(|(st, _, _)| *st == GLIFF_STATE_DISCONNECTED)
            && std::time::Instant::now() < deadline
        {
            std::thread::sleep(Duration::from_millis(10));
        }
        gliff_session_destroy(handle);
        unsafe { Box::from_raw(states) }.into_inner().unwrap()
    }

    #[test]
    fn embedded_ssh_does_not_attempt_keyboard_interactive() {
        let kbi_called = Arc::new(Mutex::new(false));
        let states = run_password_session_until_disconnected(
            TestSshServer {
                accept_kbi_only: true,
                kbi_called: Arc::clone(&kbi_called),
                ..Default::default()
            },
            "secret",
        );
        assert!(!*kbi_called.lock().unwrap());
        assert!(states.iter().any(|(st, code, msg)| {
            *st == GLIFF_STATE_DISCONNECTED && *code != 0 && msg == "SSH authentication failed"
        }));
    }

    #[test]
    fn embedded_ssh_reports_nonzero_exit_status_after_eof() {
        let states = run_password_session_until_disconnected(
            TestSshServer {
                accepted_password: Some("secret".into()),
                post_frame: PostFrameAction::EofThenExitStatus(15),
                ..Default::default()
            },
            "secret",
        );
        assert!(states
            .iter()
            .any(|(st, code, _)| *st == GLIFF_STATE_CONNECTED && *code == 0));
        assert!(states.iter().any(|(st, code, msg)| {
            *st == GLIFF_STATE_DISCONNECTED && *code != 0 && msg.contains("15")
        }));
    }

    #[test]
    fn embedded_ssh_reports_error_when_exit_status_after_eof_times_out() {
        let states = run_password_session_until_disconnected(
            TestSshServer {
                accepted_password: Some("secret".into()),
                post_frame: PostFrameAction::EofThenDelayedExitStatus(15, 700),
                ..Default::default()
            },
            "secret",
        );
        assert!(states
            .iter()
            .any(|(st, code, _)| *st == GLIFF_STATE_CONNECTED && *code == 0));
        assert!(states
            .iter()
            .any(|(st, code, _)| *st == GLIFF_STATE_DISCONNECTED && *code != 0));
    }

    #[test]
    fn embedded_ssh_falls_back_to_password_when_private_key_cannot_decrypt() {
        let (port, _fp, _srv_thread) = start_test_ssh_server(TestSshServer {
            accepted_password: Some("fallback-pass".into()),
            ..Default::default()
        });
        let states = Box::into_raw(Box::new(Mutex::new(Vec::<(i32, i32, String)>::new())));

        unsafe extern "C" fn accept_host_key(
            _ud: *mut c_void,
            _host: *const c_char,
            _port: u16,
            _key_type: *const c_char,
            _fp: *const c_char,
        ) -> i32 {
            1
        }
        unsafe extern "C" fn on_state(ud: *mut c_void, state: i32, code: i32, msg: *const c_char) {
            let s = &*(ud as *const Mutex<Vec<(i32, i32, String)>>);
            s.lock().unwrap().push((
                state,
                code,
                CStr::from_ptr(msg).to_string_lossy().into_owned(),
            ));
        }

        let host = CString::new("127.0.0.1").unwrap();
        let user = CString::new("jinxin").unwrap();
        let bad_key = CString::new("not-a-valid-pem").unwrap();
        let pass = CString::new("fallback-pass").unwrap();
        let cfg = GliffEmbeddedSshConfig {
            host: host.as_ptr(),
            port,
            username: user.as_ptr(),
            private_key_pem: bad_key.as_ptr(),
            passphrase: std::ptr::null(),
            password: pass.as_ptr(),
            server_bin: std::ptr::null(),
            keymap: std::ptr::null(),
            single_420_only: 1,
            on_host_key: Some(accept_host_key),
        };
        let cbs = GliffCallbacks {
            userdata: states.cast(),
            on_state: Some(on_state),
            on_stream_config: None,
            on_video_frame: None,
            on_clipboard_text: None,
        };
        let handle = gliff_session_create_embedded_ssh(&cfg, cbs, std::ptr::null_mut(), 0);
        assert_ne!(handle, 0);

        let deadline = std::time::Instant::now() + Duration::from_secs(5);
        while !unsafe { &*states }
            .lock()
            .unwrap()
            .iter()
            .any(|(st, _, _)| *st == GLIFF_STATE_CONNECTED)
            && std::time::Instant::now() < deadline
        {
            std::thread::sleep(Duration::from_millis(10));
        }
        gliff_session_destroy(handle);

        let states = unsafe { Box::from_raw(states) }.into_inner().unwrap();
        assert!(states
            .iter()
            .any(|(st, code, _)| *st == GLIFF_STATE_CONNECTED && *code == 0));
    }

    #[test]
    fn embedded_ssh_reports_exit_signal_after_connect() {
        let states = run_password_session_until_disconnected(
            TestSshServer {
                accepted_password: Some("secret".into()),
                post_frame: PostFrameAction::EofThenKillSignal,
                ..Default::default()
            },
            "secret",
        );
        assert!(states
            .iter()
            .any(|(st, code, _)| *st == GLIFF_STATE_CONNECTED && *code == 0));
        assert!(states.iter().any(|(st, code, msg)| {
            *st == GLIFF_STATE_DISCONNECTED && *code != 0 && msg.contains("KILL")
        }));
    }

    #[test]
    fn validate_private_key_checks_unencrypted_encrypted_and_invalid_keys() {
        let mut err_buf = [0 as c_char; 256];

        // 1. Unencrypted Ed25519 key succeeds.
        let key = PrivateKey::random(&mut rand::rng(), russh::keys::Algorithm::Ed25519).unwrap();
        let plain_pem = key
            .to_openssh(russh::keys::ssh_key::LineEnding::LF)
            .unwrap()
            .to_string();
        let c_plain = CString::new(plain_pem.clone()).unwrap();
        assert_eq!(
            gliff_validate_private_key(
                c_plain.as_ptr(),
                std::ptr::null(),
                err_buf.as_mut_ptr(),
                err_buf.len() as i32
            ),
            0
        );

        // 2. Encrypted Ed25519 key succeeds only with matching passphrase.
        let encrypted_pem = key
            .encrypt(&mut rand::rng(), "correct-passphrase")
            .unwrap()
            .to_openssh(russh::keys::ssh_key::LineEnding::LF)
            .unwrap()
            .to_string();
        let c_enc = CString::new(encrypted_pem).unwrap();
        let c_good = CString::new("correct-passphrase").unwrap();
        let c_bad = CString::new("wrong-passphrase").unwrap();
        assert_eq!(
            gliff_validate_private_key(
                c_enc.as_ptr(),
                c_good.as_ptr(),
                err_buf.as_mut_ptr(),
                err_buf.len() as i32
            ),
            0
        );
        assert_ne!(
            gliff_validate_private_key(
                c_enc.as_ptr(),
                c_bad.as_ptr(),
                err_buf.as_mut_ptr(),
                err_buf.len() as i32
            ),
            0
        );
        assert_ne!(
            gliff_validate_private_key(
                c_enc.as_ptr(),
                std::ptr::null(),
                err_buf.as_mut_ptr(),
                err_buf.len() as i32
            ),
            0
        );

        // 3. Public key, missing footer, extra garbage line, concatenated keys, and malformed PEM are rejected.
        let truncated = CString::new(plain_pem.replace("-----END OPENSSH PRIVATE KEY-----", "")).unwrap();
        assert_ne!(
            gliff_validate_private_key(
                truncated.as_ptr(),
                std::ptr::null(),
                err_buf.as_mut_ptr(),
                err_buf.len() as i32
            ),
            0
        );
        let with_dots = CString::new(plain_pem.replace(
            "-----END OPENSSH PRIVATE KEY-----",
            "...\n-----END OPENSSH PRIVATE KEY-----",
        ))
        .unwrap();
        assert_ne!(
            gliff_validate_private_key(
                with_dots.as_ptr(),
                std::ptr::null(),
                err_buf.as_mut_ptr(),
                err_buf.len() as i32
            ),
            0
        );
        let two_keys = CString::new(format!("{plain_pem}\n{plain_pem}")).unwrap();
        assert_ne!(
            gliff_validate_private_key(
                two_keys.as_ptr(),
                std::ptr::null(),
                err_buf.as_mut_ptr(),
                err_buf.len() as i32
            ),
            0
        );
        // Indented body line must be rejected (cannot be silently ignored by parser).
        let indented_lines: Vec<String> = plain_pem
            .lines()
            .enumerate()
            .map(|(i, l)| if i == 1 { format!(" {l}") } else { l.to_string() })
            .collect();
        let indented_pem = CString::new(indented_lines.join("\n")).unwrap();
        assert_ne!(
            gliff_validate_private_key(
                indented_pem.as_ptr(),
                std::ptr::null(),
                err_buf.as_mut_ptr(),
                err_buf.len() as i32
            ),
            0
        );
        // Ed25519 PKCS#8 v2: valid matches, corrupted seed with original embedded pubkey is rejected,
        // and mislabeled ENCRYPTED PRIVATE KEY is rejected.
        if let Some(ed) = key.key_data().ed25519() {
            let b64_encode = |data: &[u8]| -> String {
                const TABLE: &[u8; 64] =
                    b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                let mut out = String::new();
                for chunk in data.chunks(3) {
                    let b0 = chunk[0] as u32;
                    let b1 = if chunk.len() > 1 { chunk[1] as u32 } else { 0 };
                    let b2 = if chunk.len() > 2 { chunk[2] as u32 } else { 0 };
                    let n = (b0 << 16) | (b1 << 8) | b2;
                    out.push(TABLE[((n >> 18) & 63) as usize] as char);
                    out.push(TABLE[((n >> 12) & 63) as usize] as char);
                    out.push(if chunk.len() > 1 { TABLE[((n >> 6) & 63) as usize] as char } else { '=' });
                    out.push(if chunk.len() > 2 { TABLE[(n & 63) as usize] as char } else { '=' });
                }
                out
            };
            let mut v2_der = vec![
                0x30, 0x51, // SEQUENCE (81 bytes)
                0x02, 0x01, 0x01, // version = 1 (v2)
                0x30, 0x05, 0x06, 0x03, 0x2B, 0x65, 0x70, // Ed25519 OID
                0x04, 0x22, 0x04, 0x20, // privateKey OCTET STRING
            ];
            v2_der.extend_from_slice(&ed.private.to_bytes());
            v2_der.extend_from_slice(&[0x81, 0x21, 0x00]); // [1] BIT STRING publicKey
            v2_der.extend_from_slice(&ed.public.0);

            let valid_v2 = CString::new(format!(
                "-----BEGIN PRIVATE KEY-----\n{}\n-----END PRIVATE KEY-----\n",
                b64_encode(&v2_der)
            ))
            .unwrap();
            assert_eq!(
                gliff_validate_private_key(
                    valid_v2.as_ptr(),
                    std::ptr::null(),
                    err_buf.as_mut_ptr(),
                    err_buf.len() as i32
                ),
                0
            );
            // Unencrypted PKCS#8 with non-empty passphrase must be rejected so connect_embedded_ssh never fails.
            assert_ne!(
                gliff_validate_private_key(
                    valid_v2.as_ptr(),
                    c_good.as_ptr(),
                    err_buf.as_mut_ptr(),
                    err_buf.len() as i32
                ),
                0
            );
            // Mislabeled unencrypted PKCS#8 as ENCRYPTED PRIVATE KEY must fail.
            let mislabeled = CString::new(format!(
                "-----BEGIN ENCRYPTED PRIVATE KEY-----\n{}\n-----END ENCRYPTED PRIVATE KEY-----\n",
                b64_encode(&v2_der)
            ))
            .unwrap();
            assert_ne!(
                gliff_validate_private_key(
                    mislabeled.as_ptr(),
                    c_good.as_ptr(),
                    err_buf.as_mut_ptr(),
                    err_buf.len() as i32
                ),
                0
            );
            // Flip 1 bit in seed while leaving embedded public key intact -> must fail.
            let mut bad_v2_der = v2_der;
            bad_v2_der[16] ^= 0x01;
            let bad_v2 = CString::new(format!(
                "-----BEGIN PRIVATE KEY-----\n{}\n-----END PRIVATE KEY-----\n",
                b64_encode(&bad_v2_der)
            ))
            .unwrap();
            assert_ne!(
                gliff_validate_private_key(
                    bad_v2.as_ptr(),
                    std::ptr::null(),
                    err_buf.as_mut_ptr(),
                    err_buf.len() as i32
                ),
                0
            );
        }
        // 4. Corrupted ECDSA P-256 private scalar with intact public key is rejected via self-verification.
        let ec_key = PrivateKey::random(
            &mut rand::rng(),
            russh::keys::Algorithm::Ecdsa {
                curve: russh::keys::EcdsaCurve::NistP256,
            },
        )
        .unwrap();
        let ec_valid = CString::new(
            ec_key
                .to_openssh(russh::keys::ssh_key::LineEnding::LF)
                .unwrap()
                .to_string(),
        )
        .unwrap();
        assert_eq!(
            gliff_validate_private_key(
                ec_valid.as_ptr(),
                std::ptr::null(),
                err_buf.as_mut_ptr(),
                err_buf.len() as i32
            ),
            0
        );
        let ec_key2 = PrivateKey::random(
            &mut rand::rng(),
            russh::keys::Algorithm::Ecdsa {
                curve: russh::keys::EcdsaCurve::NistP256,
            },
        )
        .unwrap();
        if let (
            russh::keys::ssh_key::private::KeypairData::Ecdsa(
                russh::keys::ssh_key::private::EcdsaKeypair::NistP256 { public, .. },
            ),
            russh::keys::ssh_key::private::KeypairData::Ecdsa(
                russh::keys::ssh_key::private::EcdsaKeypair::NistP256 { private, .. },
            ),
        ) = (ec_key.key_data().clone(), ec_key2.key_data().clone())
        {
            let bad_ec = PrivateKey::new(
                russh::keys::ssh_key::private::KeypairData::Ecdsa(
                    russh::keys::ssh_key::private::EcdsaKeypair::NistP256 { public, private },
                ),
                "",
            )
            .unwrap();
            let c_bad_ec = CString::new(
                bad_ec
                    .to_openssh(russh::keys::ssh_key::LineEnding::LF)
                    .unwrap()
                    .to_string(),
            )
            .unwrap();
            assert_ne!(
                gliff_validate_private_key(
                    c_bad_ec.as_ptr(),
                    std::ptr::null(),
                    err_buf.as_mut_ptr(),
                    err_buf.len() as i32
                ),
                0
            );
        } else {
            panic!("expected NistP256 keypair");
        }
        let pub_line = CString::new(key.public_key().to_openssh().unwrap()).unwrap();
        assert_ne!(
            gliff_validate_private_key(
                pub_line.as_ptr(),
                std::ptr::null(),
                err_buf.as_mut_ptr(),
                err_buf.len() as i32
            ),
            0
        );
        let garbage = CString::new("-----BEGIN PRIVATE KEY-----\nMC4RERERERERERERERERERERERERERERERERERERERERERERERERERERERERERER\n-----END PRIVATE KEY-----\n").unwrap();
        assert_ne!(
            gliff_validate_private_key(
                garbage.as_ptr(),
                std::ptr::null(),
                err_buf.as_mut_ptr(),
                err_buf.len() as i32
            ),
            0
        );
    }
}
