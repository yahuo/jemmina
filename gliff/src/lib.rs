//! C ABI static library wrapping the omacom/gliff v1 client protocol.

mod clipboard;
#[cfg(feature = "embedded-ssh")]
mod embedded_ssh;
mod proto;
#[cfg(feature = "process-ssh")]
mod ssh;

use std::collections::HashMap;
use std::ffi::{c_char, c_void, CStr, CString};
use std::net::SocketAddr;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::thread::JoinHandle;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use bytes::Bytes;
use tokio::io::{AsyncRead, AsyncWrite};
use tokio::net::TcpStream;
use tokio::sync::{mpsc, oneshot};

use crate::clipboard::{Clipboard, CHUNK};
#[cfg(feature = "embedded-ssh")]
use crate::embedded_ssh::{
    connect_embedded_ssh, generate_ed25519_keypair, validate_private_key, EmbeddedSshTarget,
    GliffEmbeddedSshConfig, HostKeyVerifier,
};
use crate::proto::{
    version_mismatch, Axis, ChromaMode, ClientCaps, ClientMsg, Codec, FrameError, Framed,
    ServerMsg, PROTOCOL_VERSION,
};
#[cfg(feature = "process-ssh")]
use crate::ssh::{spawn_ssh, SshTarget};

pub const GLIFF_STATE_CONNECTING: i32 = 1;
pub const GLIFF_STATE_CONNECTED: i32 = 2;
pub const GLIFF_STATE_DISCONNECTED: i32 = 3;

pub const GLIFF_CODEC_H264: i32 = 1;

pub const GLIFF_CHROMA_DUAL420: i32 = 1;
pub const GLIFF_CHROMA_SINGLE420: i32 = 2;

pub const GLIFF_AXIS_VERTICAL: i32 = 0;
pub const GLIFF_AXIS_HORIZONTAL: i32 = 1;

const MAX_STREAM: (u32, u32) = (3840, 2160);
const MAX_DECODE: (u32, u32) = (4096, 4096);
const LAST_NOTICE_WAIT: Duration = Duration::from_millis(200);
const BYE_WAIT: Duration = Duration::from_millis(200);

pub type StateCb = Option<unsafe extern "C" fn(*mut c_void, i32, i32, *const c_char)>;
pub type StreamConfigCb = Option<
    unsafe extern "C" fn(
        *mut c_void,
        i32,
        i32,
        u32,
        u32,
        u32,
        u32,
        u32,
        *const u8,
        i32,
        *const u8,
        i32,
    ),
>;
pub type VideoFrameCb = Option<
    unsafe extern "C" fn(*mut c_void, u64, i32, *const u8, i32, *const u8, i32),
>;
pub type ClipboardTextCb = Option<unsafe extern "C" fn(*mut c_void, *const c_char, i32)>;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct GliffCallbacks {
    pub userdata: *mut c_void,
    pub on_state: StateCb,
    pub on_stream_config: StreamConfigCb,
    pub on_video_frame: VideoFrameCb,
    pub on_clipboard_text: ClipboardTextCb,
}

// Callbacks and userdata are passed across the FFI boundary to the session's
// dedicated worker thread; the caller guarantees userdata outlives
// `gliff_session_destroy`.
unsafe impl Send for GliffCallbacks {}

impl GliffCallbacks {
    fn emit_state(&self, state: i32, error_code: i32, message: &str) {
        let Some(cb) = self.on_state else {
            return;
        };
        let sanitized = message.replace('\0', " ");
        let cmsg = CString::new(sanitized).unwrap_or_default();
        unsafe {
            cb(self.userdata, state, error_code, cmsg.as_ptr());
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn emit_stream_config(
        &self,
        codec: Codec,
        chroma: ChromaMode,
        width: u32,
        height: u32,
        scale_milli: u32,
        view_width: u32,
        view_height: u32,
        extradata: &[u8],
        aux_extradata: &[u8],
    ) {
        let Some(cb) = self.on_stream_config else {
            return;
        };
        let codec_id = match codec {
            Codec::H264 => GLIFF_CODEC_H264,
            _ => return,
        };
        let chroma_id = match chroma {
            ChromaMode::Dual420 => GLIFF_CHROMA_DUAL420,
            ChromaMode::Single420 => GLIFF_CHROMA_SINGLE420,
            _ => return,
        };
        let (extra_ptr, extra_len) = slice_to_ffi(extradata);
        let (aux_ptr, aux_len) = slice_to_ffi(aux_extradata);
        unsafe {
            cb(
                self.userdata,
                codec_id,
                chroma_id,
                width,
                height,
                scale_milli,
                view_width,
                view_height,
                extra_ptr,
                extra_len,
                aux_ptr,
                aux_len,
            );
        }
    }

    fn emit_video_frame(&self, frame_id: u64, keyframe: bool, main: &[u8], aux: &[u8]) {
        let Some(cb) = self.on_video_frame else {
            return;
        };
        let (main_ptr, main_len) = slice_to_ffi(main);
        let (aux_ptr, aux_len) = slice_to_ffi(aux);
        unsafe {
            cb(
                self.userdata,
                frame_id,
                i32::from(keyframe),
                main_ptr,
                main_len,
                aux_ptr,
                aux_len,
            );
        }
    }

    fn emit_clipboard_text(&self, text: &str) {
        let Some(cb) = self.on_clipboard_text else {
            return;
        };
        let len = i32::try_from(text.len()).unwrap_or(i32::MAX);
        unsafe {
            cb(self.userdata, text.as_ptr().cast(), len);
        }
    }
}

fn slice_to_ffi(slice: &[u8]) -> (*const u8, i32) {
    if slice.is_empty() {
        (std::ptr::null(), 0)
    } else {
        (slice.as_ptr(), i32::try_from(slice.len()).unwrap_or(i32::MAX))
    }
}

enum Endpoint {
    #[cfg(feature = "process-ssh")]
    Ssh(SshTarget),
    #[cfg(feature = "embedded-ssh")]
    EmbeddedSsh(EmbeddedSshTarget),
    Tcp { host: String, port: u16 },
}

/// What the C API hands the session's worker.
enum Command {
    Msg(ClientMsg),
    ClipboardText(String),
}

impl From<ClientMsg> for Command {
    fn from(msg: ClientMsg) -> Self {
        Self::Msg(msg)
    }
}

struct SessionEntry {
    cmd_tx: mpsc::UnboundedSender<Command>,
    stop_tx: Mutex<Option<oneshot::Sender<()>>>,
    thread: Mutex<Option<JoinHandle<()>>>,
}

static NEXT_HANDLE: AtomicU64 = AtomicU64::new(1);
static SESSIONS: OnceLock<Mutex<HashMap<u64, Arc<SessionEntry>>>> = OnceLock::new();

fn sessions() -> &'static Mutex<HashMap<u64, Arc<SessionEntry>>> {
    SESSIONS.get_or_init(|| Mutex::new(HashMap::new()))
}

fn write_error(err_buf: *mut c_char, err_buf_len: i32, msg: &str) {
    if err_buf.is_null() || err_buf_len <= 0 {
        return;
    }
    let cap = err_buf_len as usize;
    let clean = msg.replace('\0', " ");
    let bytes = clean.as_bytes();
    let copy_len = bytes.len().min(cap - 1);
    unsafe {
        std::ptr::copy_nonoverlapping(bytes.as_ptr(), err_buf.cast::<u8>(), copy_len);
        *err_buf.add(copy_len) = 0;
    }
}

unsafe fn read_c_str(ptr: *const c_char) -> Option<String> {
    if ptr.is_null() {
        return None;
    }
    Some(CStr::from_ptr(ptr).to_string_lossy().into_owned())
}

fn create_session(
    endpoint: Endpoint,
    keymap: String,
    single_420_only: bool,
    callbacks: GliffCallbacks,
    err_buf: *mut c_char,
    err_buf_len: i32,
) -> u64 {
    let (cmd_tx, cmd_rx) = mpsc::unbounded_channel();
    let (stop_tx, stop_rx) = oneshot::channel();
    let handle = NEXT_HANDLE.fetch_add(1, Ordering::Relaxed);

    let thread = match std::thread::Builder::new()
        .name(format!("gliff-{handle}"))
        .spawn(move || worker_main(endpoint, keymap, single_420_only, callbacks, cmd_rx, stop_rx))
    {
        Ok(t) => t,
        Err(e) => {
            write_error(err_buf, err_buf_len, &format!("failed to start worker thread: {e}"));
            return 0;
        }
    };

    let entry = Arc::new(SessionEntry {
        cmd_tx,
        stop_tx: Mutex::new(Some(stop_tx)),
        thread: Mutex::new(Some(thread)),
    });
    sessions()
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .insert(handle, entry);
    handle
}

fn send_cmd(handle: u64, cmd: impl Into<Command>) {
    if handle == 0 {
        return;
    }
    let tx = {
        let guard = sessions().lock().unwrap_or_else(|e| e.into_inner());
        guard.get(&handle).map(|entry| entry.cmd_tx.clone())
    };
    if let Some(tx) = tx {
        let _ = tx.send(cmd.into());
    }
}

pub(crate) struct SessionError {
    code: i32,
    message: String,
}

impl SessionError {
    pub(crate) fn new(code: i32, message: impl Into<String>) -> Self {
        Self {
            code,
            message: message.into(),
        }
    }
}

fn worker_main(
    endpoint: Endpoint,
    keymap: String,
    single_420_only: bool,
    callbacks: GliffCallbacks,
    cmd_rx: mpsc::UnboundedReceiver<Command>,
    stop_rx: oneshot::Receiver<()>,
) {
    callbacks.emit_state(GLIFF_STATE_CONNECTING, 0, "");
    let rt = match tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
    {
        Ok(rt) => rt,
        Err(e) => {
            callbacks.emit_state(GLIFF_STATE_DISCONNECTED, -1, &e.to_string());
            return;
        }
    };

    let local = tokio::task::LocalSet::new();
    let outcome = local.block_on(&rt, async move {
        run_endpoint(endpoint, keymap, single_420_only, callbacks, cmd_rx, stop_rx).await
    });

    match outcome {
        Ok(()) => callbacks.emit_state(GLIFF_STATE_DISCONNECTED, 0, ""),
        Err(err) => callbacks.emit_state(GLIFF_STATE_DISCONNECTED, err.code, &err.message),
    }
}

async fn run_endpoint(
    endpoint: Endpoint,
    keymap: String,
    single_420_only: bool,
    callbacks: GliffCallbacks,
    cmd_rx: mpsc::UnboundedReceiver<Command>,
    mut stop_rx: oneshot::Receiver<()>,
) -> Result<(), SessionError> {
    match endpoint {
        #[cfg(feature = "process-ssh")]
        Endpoint::Ssh(target) => {
            let ssh = tokio::select! {
                _ = &mut stop_rx => return Ok(()),
                res = spawn_ssh(&target) => res.map_err(|e| SessionError::new(-1, format!("Could not start ssh: {e}")))?,
            };
            let mut proc = ssh.process;
            let mut connected = false;
            let res = run_protocol(
                ssh.stdout,
                ssh.stdin,
                keymap,
                single_420_only,
                callbacks,
                cmd_rx,
                stop_rx,
                &mut connected,
            )
            .await;
            match res {
                Ok(stopped_by_user) => {
                    if stopped_by_user {
                        return Ok(());
                    }
                    let status = tokio::time::timeout(Duration::from_millis(500), proc.child.wait())
                        .await
                        .ok()
                        .and_then(Result::ok);
                    let stderr = proc.take_stderr().await;
                    let nonzero = status.is_some_and(|s| !s.success());
                    if !connected || nonzero {
                        let detail = if !stderr.is_empty() {
                            stderr
                        } else if let Some(st) = status {
                            format!("ssh exited ({st})")
                        } else {
                            "The connection was closed before the session started.".into()
                        };
                        return Err(SessionError::new(-1, detail));
                    }
                    Ok(())
                }
                Err(mut err) => {
                    let stderr = proc.take_stderr().await;
                    if err.code == -1 && !stderr.is_empty() {
                        err.message = stderr;
                    }
                    Err(err)
                }
            }
        }
        #[cfg(feature = "embedded-ssh")]
        Endpoint::EmbeddedSsh(target) => {
            let mut ssh = tokio::select! {
                _ = &mut stop_rx => return Ok(()),
                res = connect_embedded_ssh(&target) => res?,
            };
            let mut connected = false;
            let res = run_protocol(
                ssh.reader,
                ssh.writer,
                keymap,
                single_420_only,
                callbacks,
                cmd_rx,
                stop_rx,
                &mut connected,
            )
            .await;
            let stopped_by_user = matches!(res, Ok(true));
            if !stopped_by_user {
                ssh.session.drain_diagnostics().await;
            }
            let stderr = ssh.session.take_stderr();
            let abnormal = ssh.session.abnormal_reason();
            ssh.session.close().await;
            match res {
                Ok(true) => Ok(()),
                Ok(false) => {
                    if let Some(detail) = abnormal {
                        return Err(SessionError::new(-1, detail));
                    }
                    if !connected {
                        let detail = if !stderr.is_empty() {
                            stderr
                        } else {
                            "The connection was closed before the session started.".into()
                        };
                        return Err(SessionError::new(-1, detail));
                    }
                    Ok(())
                }
                Err(mut err) => {
                    if err.code == -1 {
                        if !stderr.is_empty() {
                            err.message = stderr;
                        } else if let Some(detail) = abnormal {
                            err.message = detail;
                        }
                    }
                    Err(err)
                }
            }
        }
        Endpoint::Tcp { host, port } => {
            let stream = tokio::select! {
                _ = &mut stop_rx => return Ok(()),
                res = connect_tcp(&host, port) => res?,
            };
            let (rd, wr) = tokio::io::split(stream);
            let mut connected = false;
            let res = run_protocol(
                rd,
                wr,
                keymap,
                single_420_only,
                callbacks,
                cmd_rx,
                stop_rx,
                &mut connected,
            )
            .await;
            match res {
                Ok(stopped_by_user) => {
                    if !stopped_by_user && !connected {
                        return Err(SessionError::new(
                            -1,
                            "The connection was closed before the session started.",
                        ));
                    }
                    Ok(())
                }
                Err(err) => Err(err),
            }
        }
    }
}

async fn connect_tcp(host: &str, port: u16) -> Result<TcpStream, SessionError> {
    let addr = if let Ok(ip) = host.parse::<std::net::IpAddr>() {
        SocketAddr::new(ip, port).to_string()
    } else {
        format!("{host}:{port}")
    };
    let stream = TcpStream::connect(&addr)
        .await
        .map_err(|e| SessionError::new(-1, e.to_string()))?;
    let _ = stream.set_nodelay(true);
    Ok(stream)
}

fn validate_stream_config(
    codec: Codec,
    chroma: ChromaMode,
    width: u32,
    height: u32,
    view_width: u32,
    view_height: u32,
) -> Result<(), SessionError> {
    if codec != Codec::H264 {
        return Err(SessionError::new(-1, format!("Unsupported video codec: {codec:?}")));
    }
    if !matches!(chroma, ChromaMode::Dual420 | ChromaMode::Single420) {
        return Err(SessionError::new(-1, format!("Unsupported chroma mode: {chroma:?}")));
    }
    if width == 0
        || height == 0
        || width > MAX_DECODE.0
        || height > MAX_DECODE.1
        || width % 2 != 0
        || height % 2 != 0
    {
        return Err(SessionError::new(
            -1,
            format!("Invalid stream size {width}x{height}"),
        ));
    }
    if view_width == 0
        || view_height == 0
        || view_width > MAX_DECODE.0
        || view_height > MAX_DECODE.1
    {
        return Err(SessionError::new(
            -1,
            format!("Invalid view size {view_width}x{view_height}"),
        ));
    }
    Ok(())
}

/// Runs the gliff v1 protocol over `(rd, wr)`.
/// Returns `Ok(true)` if stopped cleanly by local destroy, `Ok(false)` on peer EOF.
async fn run_protocol<R, W>(
    rd: R,
    wr: W,
    keymap: String,
    single_420_only: bool,
    callbacks: GliffCallbacks,
    mut cmd_rx: mpsc::UnboundedReceiver<Command>,
    mut stop_rx: oneshot::Receiver<()>,
    was_connected: &mut bool,
) -> Result<bool, SessionError>
where
    R: AsyncRead + Unpin + 'static,
    W: AsyncWrite + Unpin + 'static,
{
    let mut reader = Framed::new(rd);
    let mut writer = Framed::new(wr);

    let chroma = if single_420_only {
        vec![ChromaMode::Single420]
    } else {
        vec![ChromaMode::Dual420, ChromaMode::Single420]
    };
    let hello = ClientMsg::Hello {
        version: PROTOCOL_VERSION,
        keymap,
        caps: ClientCaps {
            codecs: vec![Codec::H264],
            max_width: MAX_STREAM.0,
            max_height: MAX_STREAM.1,
            chroma,
            features: Vec::new(),
        },
    };
    tokio::select! {
        _ = &mut stop_rx => return Ok(true),
        res = writer.write_msg(&hello) => {
            if let Err(e) = res {
                return Err(read_trailing_error_or(&mut reader, e).await);
            }
        }
    }

    let mut got_ack = false;
    loop {
        let msg = tokio::select! {
            _ = &mut stop_rx => {
                let _ = tokio::time::timeout(BYE_WAIT, writer.write_msg(&ClientMsg::Bye)).await;
                return Ok(true);
            }
            res = reader.read_msg::<ServerMsg>() => match res {
                Ok(m) => m,
                Err(FrameError::Closed) => return Ok(false),
                Err(e) => return Err(SessionError::new(-1, e.to_string())),
            },
        };
        match msg {
            ServerMsg::HelloAck { version, .. } => {
                if version != PROTOCOL_VERSION {
                    return Err(SessionError::new(
                        1,
                        version_mismatch(PROTOCOL_VERSION, version),
                    ));
                }
                got_ack = true;
            }
            ServerMsg::Ping { t } => {
                let pong = ClientMsg::Pong { t };
                tokio::select! {
                    _ = &mut stop_rx => return Ok(true),
                    res = writer.write_msg(&pong) => {
                        if let Err(e) = res {
                            return Err(read_trailing_error_or(&mut reader, e).await);
                        }
                    }
                }
            }
            ServerMsg::StreamConfig {
                codec,
                chroma,
                width,
                height,
                scale_milli,
                extradata,
                aux_extradata,
                view_width,
                view_height,
                ..
            } if got_ack => {
                validate_stream_config(codec, chroma, width, height, view_width, view_height)?;
                callbacks.emit_stream_config(
                    codec,
                    chroma,
                    width,
                    height,
                    scale_milli,
                    view_width,
                    view_height,
                    &extradata,
                    aux_extradata.as_deref().unwrap_or(&[]),
                );
                *was_connected = true;
                callbacks.emit_state(GLIFF_STATE_CONNECTED, 0, "");
                break;
            }
            ServerMsg::Error { code, message, .. } => {
                return Err(SessionError::new(i32::from(code), message));
            }
            other => {
                return Err(SessionError::new(
                    -1,
                    format!("Unexpected message before StreamConfig: {other:?}"),
                ));
            }
        }
    }

    // Separate writer task so reads (video frames) never block on writes.
    let (out_tx, mut out_rx) = mpsc::unbounded_channel::<(ClientMsg, Bytes)>();
    let mut writer_task = tokio::task::spawn_local(async move {
        while let Some((msg, payload)) = out_rx.recv().await {
            let is_bye = matches!(msg, ClientMsg::Bye);
            writer.write_msg_with_payloads(&msg, &[&payload]).await?;
            if is_bye {
                break;
            }
        }
        Ok::<(), FrameError>(())
    });

    let mut clipboard = Clipboard::default();
    let mut input_open = true;
    loop {
        tokio::select! {
            _ = &mut stop_rx => {
                let _ = out_tx.send((ClientMsg::Bye, Bytes::new()));
                drop(out_tx);
                let _ = tokio::time::timeout(BYE_WAIT, &mut writer_task).await;
                return Ok(true);
            }
            cmd = cmd_rx.recv(), if input_open => {
                match cmd {
                    Some(Command::Msg(msg)) => {
                        if out_tx.send((msg, Bytes::new())).is_err() {
                            input_open = false;
                        }
                    }
                    Some(Command::ClipboardText(text)) => {
                        clipboard.offer_local(text, &mut sender(&out_tx));
                    }
                    None => {
                        input_open = false;
                    }
                }
            }
            written = &mut writer_task => {
                match written {
                    Ok(Ok(())) => return Ok(false),
                    Ok(Err(e)) => return Err(read_trailing_error_or(&mut reader, e).await),
                    Err(e) => return Err(SessionError::new(-1, e.to_string())),
                }
            }
            read = reader.read_msg::<ServerMsg>() => {
                let msg = match read {
                    Ok(m) => m,
                    Err(FrameError::Closed) => return Ok(false),
                    Err(e) => return Err(SessionError::new(-1, e.to_string())),
                };
                match msg {
                    ServerMsg::VideoFrame {
                        frame_id,
                        keyframe,
                        data_len,
                        aux_len,
                        ..
                    } => {
                        let main = tokio::select! {
                            _ = &mut stop_rx => {
                                let _ = out_tx.send((ClientMsg::Bye, Bytes::new()));
                                drop(out_tx);
                                let _ = tokio::time::timeout(BYE_WAIT, &mut writer_task).await;
                                return Ok(true);
                            }
                            res = reader.read_payload(data_len) => match res {
                                Ok(b) => b,
                                Err(FrameError::Closed) => return Ok(false),
                                Err(e) => return Err(SessionError::new(-1, e.to_string())),
                            },
                        };
                        let aux = if aux_len > 0 {
                            tokio::select! {
                                _ = &mut stop_rx => {
                                    let _ = out_tx.send((ClientMsg::Bye, Bytes::new()));
                                    drop(out_tx);
                                    let _ = tokio::time::timeout(BYE_WAIT, &mut writer_task).await;
                                    return Ok(true);
                                }
                                res = reader.read_payload(aux_len) => match res {
                                    Ok(b) => b,
                                    Err(FrameError::Closed) => return Ok(false),
                                    Err(e) => return Err(SessionError::new(-1, e.to_string())),
                                },
                            }
                        } else {
                            bytes::Bytes::new()
                        };
                        callbacks.emit_video_frame(frame_id, keyframe, &main, &aux);
                        let _ = out_tx.send((
                            ClientMsg::FrameAck {
                                frame_id,
                                decoded_at_ms: now_ms(),
                            },
                            Bytes::new(),
                        ));
                    }
                    ServerMsg::StreamConfig {
                        codec,
                        chroma,
                        width,
                        height,
                        scale_milli,
                        extradata,
                        aux_extradata,
                        view_width,
                        view_height,
                        ..
                    } => {
                        validate_stream_config(codec, chroma, width, height, view_width, view_height)?;
                        callbacks.emit_stream_config(
                            codec,
                            chroma,
                            width,
                            height,
                            scale_milli,
                            view_width,
                            view_height,
                            &extradata,
                            aux_extradata.as_deref().unwrap_or(&[]),
                        );
                    }
                    ServerMsg::Ping { t } => {
                        let _ = out_tx.send((ClientMsg::Pong { t }, Bytes::new()));
                    }
                    ServerMsg::Error { code, message, .. } => {
                        return Err(SessionError::new(i32::from(code), message));
                    }
                    ServerMsg::ClipboardOffer { serial, mime_types, .. } => {
                        clipboard.on_server_offer(serial, &mime_types, &mut sender(&out_tx));
                    }
                    ServerMsg::ClipboardRequest { id, serial, item } => {
                        clipboard.on_request(id, serial, item, &mut sender(&out_tx));
                    }
                    ServerMsg::ClipboardData {
                        id,
                        offset,
                        data_len,
                        done,
                    } => {
                        if data_len as usize > CHUNK {
                            return Err(SessionError::new(
                                -1,
                                format!("Clipboard chunk of {data_len} bytes exceeds the limit"),
                            ));
                        }
                        let payload = tokio::select! {
                            _ = &mut stop_rx => {
                                let _ = out_tx.send((ClientMsg::Bye, Bytes::new()));
                                drop(out_tx);
                                let _ = tokio::time::timeout(BYE_WAIT, &mut writer_task).await;
                                return Ok(true);
                            }
                            res = reader.read_payload(data_len) => match res {
                                Ok(b) => b,
                                Err(FrameError::Closed) => return Ok(false),
                                Err(e) => return Err(SessionError::new(-1, e.to_string())),
                            },
                        };
                        if let Some(text) =
                            clipboard.on_data(id, offset, done, &payload, &mut sender(&out_tx))
                        {
                            callbacks.emit_clipboard_text(&text);
                        }
                    }
                    ServerMsg::ClipboardAck { id, received } => {
                        clipboard.on_ack(id, received, &mut sender(&out_tx));
                    }
                    ServerMsg::ClipboardAbort { id } => clipboard.on_abort(id),
                    ServerMsg::HelloAck { .. } | ServerMsg::Pong { .. } => {}
                }
            }
        }
    }
}

fn sender(
    out_tx: &mpsc::UnboundedSender<(ClientMsg, Bytes)>,
) -> impl FnMut(ClientMsg, Bytes) + '_ {
    move |msg, payload| {
        let _ = out_tx.send((msg, payload));
    }
}

async fn read_trailing_error_or<R: AsyncRead + Unpin>(
    reader: &mut Framed<R>,
    fallback: FrameError,
) -> SessionError {
    let notice = async {
        loop {
            match reader.read_msg::<ServerMsg>().await {
                Ok(ServerMsg::Error { code, message, .. }) => {
                    return Some(SessionError::new(i32::from(code), message));
                }
                Ok(_) => continue,
                Err(_) => return None,
            }
        }
    };
    if let Ok(Some(err)) = tokio::time::timeout(LAST_NOTICE_WAIT, notice).await {
        return err;
    }
    SessionError::new(-1, fallback.to_string())
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_millis() as u64
}

#[cfg(feature = "process-ssh")]
#[no_mangle]
pub extern "C" fn gliff_session_create_ssh(
    destination: *const c_char,
    server_bin: *const c_char,
    keymap: *const c_char,
    callbacks: GliffCallbacks,
    err_buf: *mut c_char,
    err_buf_len: i32,
) -> u64 {
    let dest = unsafe { read_c_str(destination) }.unwrap_or_default();
    if dest.is_empty() {
        write_error(err_buf, err_buf_len, "SSH destination is empty");
        return 0;
    }
    let bin = unsafe { read_c_str(server_bin) }
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| "gliff-server".into());
    let keymap = unsafe { read_c_str(keymap) }.unwrap_or_default();
    create_session(
        Endpoint::Ssh(SshTarget {
            destination: dest,
            server_bin: bin,
        }),
        keymap,
        false,
        callbacks,
        err_buf,
        err_buf_len,
    )
}

#[cfg(feature = "embedded-ssh")]
#[no_mangle]
pub extern "C" fn gliff_session_create_embedded_ssh(
    config: *const GliffEmbeddedSshConfig,
    callbacks: GliffCallbacks,
    err_buf: *mut c_char,
    err_buf_len: i32,
) -> u64 {
    let Some(cfg) = (unsafe { config.as_ref() }) else {
        write_error(err_buf, err_buf_len, "SSH config is null");
        return 0;
    };
    let host = unsafe { read_c_str(cfg.host) }.unwrap_or_default();
    if host.is_empty() {
        write_error(err_buf, err_buf_len, "SSH host is empty");
        return 0;
    }
    let username = unsafe { read_c_str(cfg.username) }.unwrap_or_default();
    if username.is_empty() {
        write_error(err_buf, err_buf_len, "SSH username is empty");
        return 0;
    }
    let Some(host_key_fn) = cfg.on_host_key else {
        write_error(err_buf, err_buf_len, "SSH host key callback is required");
        return 0;
    };
    let private_key_pem = unsafe { read_c_str(cfg.private_key_pem) }.filter(|s| !s.is_empty());
    let passphrase = unsafe { read_c_str(cfg.passphrase) }.filter(|s| !s.is_empty());
    let password = unsafe { read_c_str(cfg.password) }.filter(|s| !s.is_empty());
    if private_key_pem.is_none() && password.is_none() {
        write_error(
            err_buf,
            err_buf_len,
            "Either SSH private key or password must be provided",
        );
        return 0;
    }
    let server_bin = unsafe { read_c_str(cfg.server_bin) }
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| "gliff-server".into());
    let keymap = unsafe { read_c_str(cfg.keymap) }.unwrap_or_default();
    let port = if cfg.port == 0 { 22 } else { cfg.port };
    let target = EmbeddedSshTarget {
        host,
        port,
        username,
        private_key_pem,
        passphrase,
        password,
        server_bin,
        host_key_cb: HostKeyVerifier::new(callbacks.userdata, host_key_fn),
    };
    create_session(
        Endpoint::EmbeddedSsh(target),
        keymap,
        cfg.single_420_only != 0,
        callbacks,
        err_buf,
        err_buf_len,
    )
}

#[cfg(feature = "embedded-ssh")]
#[no_mangle]
pub extern "C" fn gliff_generate_ed25519_key(
    comment: *const c_char,
    private_key_buf: *mut c_char,
    private_key_buf_len: i32,
    public_key_buf: *mut c_char,
    public_key_buf_len: i32,
    err_buf: *mut c_char,
    err_buf_len: i32,
) -> i32 {
    if private_key_buf.is_null()
        || private_key_buf_len <= 1
        || public_key_buf.is_null()
        || public_key_buf_len <= 1
    {
        write_error(err_buf, err_buf_len, "Output key buffers are invalid");
        return -1;
    }
    let comment = unsafe { read_c_str(comment) }.unwrap_or_default();
    let (private_pem, public_line) = match generate_ed25519_keypair(&comment) {
        Ok(pair) => pair,
        Err(msg) => {
            write_error(err_buf, err_buf_len, &msg);
            return -1;
        }
    };
    if private_pem.len() >= private_key_buf_len as usize {
        write_error(err_buf, err_buf_len, "Private key buffer is too small");
        return -1;
    }
    if public_line.len() >= public_key_buf_len as usize {
        write_error(err_buf, err_buf_len, "Public key buffer is too small");
        return -1;
    }
    write_error(private_key_buf, private_key_buf_len, &private_pem);
    write_error(public_key_buf, public_key_buf_len, &public_line);
    0
}

#[cfg(feature = "embedded-ssh")]
#[no_mangle]
pub extern "C" fn gliff_validate_private_key(
    private_key_pem: *const c_char,
    passphrase: *const c_char,
    err_buf: *mut c_char,
    err_buf_len: i32,
) -> i32 {
    let pem = unsafe { read_c_str(private_key_pem) }.unwrap_or_default();
    let pass = unsafe { read_c_str(passphrase) };
    match validate_private_key(&pem, pass.as_deref()) {
        Ok(()) => 0,
        Err(msg) => {
            write_error(err_buf, err_buf_len, &msg);
            -1
        }
    }
}

#[no_mangle]
pub extern "C" fn gliff_session_create_tcp(
    host: *const c_char,
    port: u16,
    keymap: *const c_char,
    callbacks: GliffCallbacks,
    err_buf: *mut c_char,
    err_buf_len: i32,
) -> u64 {
    let host = unsafe { read_c_str(host) }.unwrap_or_default();
    if host.is_empty() || port == 0 {
        write_error(err_buf, err_buf_len, "TCP host or port is invalid");
        return 0;
    }
    let keymap = unsafe { read_c_str(keymap) }.unwrap_or_default();
    create_session(
        Endpoint::Tcp { host, port },
        keymap,
        false,
        callbacks,
        err_buf,
        err_buf_len,
    )
}

#[no_mangle]
pub extern "C" fn gliff_session_destroy(handle: u64) {
    if handle == 0 {
        return;
    }
    let entry = sessions()
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .remove(&handle);
    let Some(entry) = entry else {
        return;
    };
    let stop_tx = entry.stop_tx.lock().unwrap_or_else(|e| e.into_inner()).take();
    if let Some(stop_tx) = stop_tx {
        let _ = stop_tx.send(());
    }
    let thread = entry.thread.lock().unwrap_or_else(|e| e.into_inner()).take();
    if let Some(thread) = thread {
        let _ = thread.join();
    }
}

#[no_mangle]
pub extern "C" fn gliff_send_key(handle: u64, evdev_keycode: u32, pressed: i32) {
    send_cmd(
        handle,
        ClientMsg::Key {
            keycode: evdev_keycode,
            pressed: pressed != 0,
        },
    );
}

#[no_mangle]
pub extern "C" fn gliff_send_pointer_motion(handle: u64, x: f64, y: f64) {
    send_cmd(handle, ClientMsg::PointerMotion { x, y });
}

#[no_mangle]
pub extern "C" fn gliff_send_pointer_button(handle: u64, evdev_button: u32, pressed: i32) {
    send_cmd(
        handle,
        ClientMsg::PointerButton {
            button: evdev_button,
            pressed: pressed != 0,
        },
    );
}

#[no_mangle]
pub extern "C" fn gliff_send_pointer_axis(
    handle: u64,
    axis: i32,
    value: f64,
    has_discrete: i32,
    discrete: i32,
    stop: i32,
) {
    let axis = if axis == GLIFF_AXIS_HORIZONTAL {
        Axis::Horizontal
    } else {
        Axis::Vertical
    };
    send_cmd(
        handle,
        ClientMsg::PointerAxis {
            axis,
            value,
            discrete: if has_discrete != 0 {
                Some(discrete)
            } else {
                None
            },
            stop: stop != 0,
        },
    );
}

#[no_mangle]
pub extern "C" fn gliff_send_resize(handle: u64, width: u32, height: u32, scale: f32) {
    send_cmd(handle, ClientMsg::Resize { width, height, scale });
}

#[no_mangle]
pub extern "C" fn gliff_request_keyframe(handle: u64) {
    send_cmd(handle, ClientMsg::RequestKeyframe);
}

/// Offer `len` bytes of UTF-8 `text` as the local clipboard; empty text
/// withdraws the offer.
#[no_mangle]
pub extern "C" fn gliff_send_clipboard_text(handle: u64, text: *const c_char, len: i32) {
    let bytes = if text.is_null() || len <= 0 {
        &[][..]
    } else {
        unsafe { std::slice::from_raw_parts(text.cast::<u8>(), len as usize) }
    };
    send_cmd(
        handle,
        Command::ClipboardText(String::from_utf8_lossy(bytes).into_owned()),
    );
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::proto::{OutputInfo, SessionInfo, VideoPipeline};
    use tokio::net::TcpListener;

    #[test]
    fn tcp_session_handshakes_streams_and_forwards_input() {
        let std_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        std_listener.set_nonblocking(true).unwrap();
        let addr = std_listener.local_addr().unwrap();
        let (tx, server_msgs_rx) = std::sync::mpsc::channel();
        std::thread::spawn(move || {
            let rt = tokio::runtime::Builder::new_current_thread()
                .enable_all()
                .build()
                .unwrap();
            rt.block_on(async move {
                let listener = TcpListener::from_std(std_listener).unwrap();
                let (socket, _) = listener.accept().await.unwrap();
                let (rd, wr) = tokio::io::split(socket);
                let mut reader = Framed::new(rd);
                let mut writer = Framed::new(wr);

                let hello: ClientMsg = reader.read_msg().await.unwrap();
                assert!(matches!(
                    hello,
                    ClientMsg::Hello {
                        version: 1,
                        ref keymap,
                        ..
                    } if keymap == "xkb_keymap { dk }"
                ));

                writer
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
                            scale_milli: 1000,
                        }],
                        features: vec![],
                    })
                    .await
                    .unwrap();
                writer.write_msg(&ServerMsg::Ping { t: 7 }).await.unwrap();
                let pong: ClientMsg = reader.read_msg().await.unwrap();
                assert_eq!(pong, ClientMsg::Pong { t: 7 });

                writer
                    .write_msg(&ServerMsg::StreamConfig {
                        codec: Codec::H264,
                        chroma: ChromaMode::Single420,
                        pipeline: Some(VideoPipeline::Cpu),
                        width: 64,
                        height: 48,
                        scale_milli: 1000,
                        extradata: vec![],
                        aux_extradata: None,
                        view_width: 64,
                        view_height: 48,
                        fps_cap: 60,
                    })
                    .await
                    .unwrap();

                let payload = b"\x00\x00\x00\x01demo";
                writer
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
                    .await
                    .unwrap();

                for _ in 0..5 {
                    match reader.read_msg::<ClientMsg>().await {
                        Ok(m) => {
                            let bye = matches!(m, ClientMsg::Bye);
                            let _ = tx.send(m);
                            if bye {
                                break;
                            }
                        }
                        Err(_) => break,
                    }
                }
            });
        });

        #[derive(Default)]
        struct Seen {
            states: Vec<(i32, i32, String)>,
            configs: Vec<(u32, u32, i32)>,
            frames: Vec<(u64, Vec<u8>)>,
        }

        let seen = Box::into_raw(Box::new(Mutex::new(Seen::default())));

        unsafe extern "C" fn on_state(ud: *mut c_void, state: i32, code: i32, msg: *const c_char) {
            let s = &*(ud as *const Mutex<Seen>);
            let text = CStr::from_ptr(msg).to_string_lossy().into_owned();
            s.lock().unwrap().states.push((state, code, text));
        }

        unsafe extern "C" fn on_config(
            ud: *mut c_void,
            _codec: i32,
            chroma: i32,
            w: u32,
            h: u32,
            _scale: u32,
            _vw: u32,
            _vh: u32,
            _ex: *const u8,
            _ex_len: i32,
            _aex: *const u8,
            _aex_len: i32,
        ) {
            let s = &*(ud as *const Mutex<Seen>);
            s.lock().unwrap().configs.push((w, h, chroma));
        }

        unsafe extern "C" fn on_frame(
            ud: *mut c_void,
            frame_id: u64,
            _key: i32,
            main: *const u8,
            main_len: i32,
            _aux: *const u8,
            _aux_len: i32,
        ) {
            let s = &*(ud as *const Mutex<Seen>);
            let data = std::slice::from_raw_parts(main, main_len as usize).to_vec();
            s.lock().unwrap().frames.push((frame_id, data));
        }

        let cbs = GliffCallbacks {
            userdata: seen.cast(),
            on_state: Some(on_state),
            on_stream_config: Some(on_config),
            on_video_frame: Some(on_frame),
            on_clipboard_text: None,
        };
        let host = CString::new("127.0.0.1").unwrap();
        let keymap = CString::new("xkb_keymap { dk }").unwrap();
        let mut err = [0 as c_char; 256];
        let handle = gliff_session_create_tcp(
            host.as_ptr(),
            addr.port(),
            keymap.as_ptr(),
            cbs,
            err.as_mut_ptr(),
            err.len() as i32,
        );
        assert_ne!(handle, 0);

        // Wait until first frame arrives.
        let deadline = std::time::Instant::now() + Duration::from_secs(5);
        loop {
            let got = unsafe { &*seen }.lock().unwrap().frames.len();
            if got > 0 || std::time::Instant::now() > deadline {
                break;
            }
            std::thread::sleep(Duration::from_millis(10));
        }

        gliff_send_key(handle, 30, 1);
        gliff_send_pointer_motion(handle, 12.5, 24.0);
        gliff_send_resize(handle, 1280, 720, 2.0);
        std::thread::sleep(Duration::from_millis(50));
        gliff_session_destroy(handle);

        let seen = unsafe { Box::from_raw(seen) }.into_inner().unwrap();
        assert!(seen
            .states
            .iter()
            .any(|(st, code, _)| *st == GLIFF_STATE_CONNECTED && *code == 0));
        assert_eq!(seen.configs, vec![(64, 48, GLIFF_CHROMA_SINGLE420)]);
        assert_eq!(seen.frames.len(), 1);
        assert_eq!(seen.frames[0].1, b"\x00\x00\x00\x01demo");

        let received: Vec<ClientMsg> = server_msgs_rx.try_iter().collect();
        assert!(received.iter().any(|m| matches!(m, ClientMsg::FrameAck { frame_id: 1, .. })));
        assert!(received.contains(&ClientMsg::Key {
            keycode: 30,
            pressed: true,
        }));
        assert!(received.contains(&ClientMsg::PointerMotion { x: 12.5, y: 24.0 }));
        assert!(received.contains(&ClientMsg::Resize {
            width: 1280,
            height: 720,
            scale: 2.0,
        }));
    }

    #[test]
    fn tcp_session_reports_server_error() {
        let std_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        std_listener.set_nonblocking(true).unwrap();
        let addr = std_listener.local_addr().unwrap();
        std::thread::spawn(move || {
            let rt = tokio::runtime::Builder::new_current_thread()
                .enable_all()
                .build()
                .unwrap();
            rt.block_on(async move {
                let listener = TcpListener::from_std(std_listener).unwrap();
                let (socket, _) = listener.accept().await.unwrap();
                let (rd, wr) = tokio::io::split(socket);
                let mut reader = Framed::new(rd);
                let mut writer = Framed::new(wr);
                let _: ClientMsg = reader.read_msg().await.unwrap();
                writer
                    .write_msg(&ServerMsg::Error {
                        code: 256,
                        message: "No Hyprland instance".into(),
                        version: Some(PROTOCOL_VERSION),
                    })
                    .await
                    .unwrap();
            });
        });

        let got = Box::into_raw(Box::new(Mutex::new(Vec::<(i32, i32, String)>::new())));
        unsafe extern "C" fn on_state(ud: *mut c_void, state: i32, code: i32, msg: *const c_char) {
            let list = &*(ud as *const Mutex<Vec<(i32, i32, String)>>);
            list.lock()
                .unwrap()
                .push((state, code, CStr::from_ptr(msg).to_string_lossy().into_owned()));
        }

        let cbs = GliffCallbacks {
            userdata: got.cast(),
            on_state: Some(on_state),
            on_stream_config: None,
            on_video_frame: None,
            on_clipboard_text: None,
        };
        let host = CString::new("127.0.0.1").unwrap();
        let handle = gliff_session_create_tcp(
            host.as_ptr(),
            addr.port(),
            std::ptr::null(),
            cbs,
            std::ptr::null_mut(),
            0,
        );
        assert_ne!(handle, 0);

        let deadline = std::time::Instant::now() + Duration::from_secs(5);
        loop {
            let done = unsafe { &*got }
                .lock()
                .unwrap()
                .iter()
                .any(|(st, _, _)| *st == GLIFF_STATE_DISCONNECTED);
            if done || std::time::Instant::now() > deadline {
                break;
            }
            std::thread::sleep(Duration::from_millis(10));
        }
        gliff_session_destroy(handle);

        let states = unsafe { Box::from_raw(got) }.into_inner().unwrap();
        assert!(states
            .iter()
            .any(|(st, code, msg)| *st == GLIFF_STATE_DISCONNECTED
                && *code == 256
                && msg == "No Hyprland instance"));
    }

    #[test]
    fn destroy_unblocks_when_stalled_mid_payload() {
        use tokio::io::AsyncWriteExt;

        for stall_aux in [false, true] {
            let std_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
            std_listener.set_nonblocking(true).unwrap();
            let addr = std_listener.local_addr().unwrap();
            let (hold_tx, hold_rx) = std::sync::mpsc::channel::<()>();
            let server = std::thread::spawn(move || {
                let rt = tokio::runtime::Builder::new_current_thread()
                    .enable_all()
                    .build()
                    .unwrap();
                rt.block_on(async move {
                    let listener = TcpListener::from_std(std_listener).unwrap();
                    let (mut socket, _) = listener.accept().await.unwrap();
                    let mut framed = Framed::new(&mut socket);
                    let _: ClientMsg = framed.read_msg().await.unwrap();
                    framed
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
                                scale_milli: 1000,
                            }],
                            features: vec![],
                        })
                        .await
                        .unwrap();
                    framed
                        .write_msg(&ServerMsg::StreamConfig {
                            codec: Codec::H264,
                            chroma: if stall_aux {
                                ChromaMode::Dual420
                            } else {
                                ChromaMode::Single420
                            },
                            pipeline: Some(VideoPipeline::Cpu),
                            width: 64,
                            height: 48,
                            scale_milli: 1000,
                            extradata: vec![],
                            aux_extradata: None,
                            view_width: 64,
                            view_height: 48,
                            fps_cap: 60,
                        })
                        .await
                        .unwrap();

                    // Send VideoFrame header + partial payload, then keep socket open.
                    let msg = ServerMsg::VideoFrame {
                        frame_id: 1,
                        pts_us: 1000,
                        keyframe: true,
                        damage: vec![],
                        data_len: 16,
                        aux_len: if stall_aux { 16 } else { 0 },
                    };
                    let body = minicbor::to_vec(&msg).unwrap();
                    let mut header = [0u8; 8];
                    header[..4].copy_from_slice(&(body.len() as u32).to_le_bytes());
                    let total_payload = if stall_aux { 32u32 } else { 16u32 };
                    header[4..].copy_from_slice(&total_payload.to_le_bytes());
                    socket.write_all(&header).await.unwrap();
                    socket.write_all(&body).await.unwrap();
                    if stall_aux {
                        // Full main payload (16 bytes), partial aux payload (4 of 16 bytes).
                        socket.write_all(&[0u8; 20]).await.unwrap();
                    } else {
                        // Partial main payload (4 of 16 bytes).
                        socket.write_all(&[0u8; 4]).await.unwrap();
                    }
                    socket.flush().await.unwrap();
                    let _ = hold_rx.recv_timeout(Duration::from_secs(5));
                });
            });

            let connected = Box::into_raw(Box::new(std::sync::atomic::AtomicBool::new(false)));
            unsafe extern "C" fn on_state(
                ud: *mut c_void,
                state: i32,
                _code: i32,
                _msg: *const c_char,
            ) {
                if state == GLIFF_STATE_CONNECTED {
                    (*(ud as *const std::sync::atomic::AtomicBool))
                        .store(true, Ordering::SeqCst);
                }
            }
            let cbs = GliffCallbacks {
                userdata: connected.cast(),
                on_state: Some(on_state),
                on_stream_config: None,
                on_video_frame: None,
                on_clipboard_text: None,
            };
            let host = CString::new("127.0.0.1").unwrap();
            let handle = gliff_session_create_tcp(
                host.as_ptr(),
                addr.port(),
                std::ptr::null(),
                cbs,
                std::ptr::null_mut(),
                0,
            );
            assert_ne!(handle, 0);

            let deadline = std::time::Instant::now() + Duration::from_secs(5);
            while !unsafe { &*connected }.load(Ordering::SeqCst)
                && std::time::Instant::now() < deadline
            {
                std::thread::sleep(Duration::from_millis(10));
            }
            assert!(unsafe { &*connected }.load(Ordering::SeqCst));
            // Give the worker a moment to enter `read_payload`.
            std::thread::sleep(Duration::from_millis(50));

            let t0 = std::time::Instant::now();
            gliff_session_destroy(handle);
            let elapsed = t0.elapsed();
            let _ = hold_tx.send(());
            let _ = server.join();
            let _ = unsafe { Box::from_raw(connected) };
            assert!(
                elapsed < Duration::from_secs(1),
                "destroy blocked for {elapsed:?} while stalled (stall_aux={stall_aux})"
            );
        }
    }
}
