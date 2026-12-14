//! Gliff v1 wire framing and CBOR messages (derived from omacom/gliff, MIT).
//!
//! Layout on the wire, little-endian:
//! `u32 body_len | u32 payload_len | body_len bytes of CBOR | payload_len bytes`

use std::fmt;
use std::io::IoSlice;

use bytes::{Buf, Bytes, BytesMut};
use minicbor::data::Type;
use minicbor::decode::{Decoder, Error as DecodeError};
use minicbor::{Decode, Encode};
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};

pub const PROTOCOL_VERSION: u16 = 1;

pub const HEADER_LEN: usize = 8;
pub const MAX_FRAME_BODY: usize = 1 << 20;
pub const MAX_PAYLOAD: u32 = 64 * 1024 * 1024;
pub const MAX_FRAME_PAYLOAD: u32 = 2 * MAX_PAYLOAD;

pub fn version_mismatch(client: u16, server: u16) -> &'static str {
    if client < server {
        "Client version is too old"
    } else {
        "Server version is too old"
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Encode, Decode)]
#[cbor(index_only)]
pub enum Codec {
    #[n(0)]
    RawBgra,
    #[n(1)]
    H264,
    #[n(2)]
    H265,
    #[n(3)]
    Av1,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Encode, Decode)]
#[cbor(index_only)]
pub enum VideoPipeline {
    #[n(0)]
    Gpu,
    #[n(1)]
    Cpu,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Encode, Decode)]
#[cbor(index_only)]
pub enum ChromaMode {
    #[n(0)]
    Native444,
    #[n(1)]
    Dual420,
    #[n(2)]
    Single420,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Encode, Decode)]
#[cbor(index_only)]
pub enum Axis {
    #[n(0)]
    Vertical,
    #[n(1)]
    Horizontal,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Encode, Decode)]
pub struct Rect {
    #[n(0)]
    pub x: i32,
    #[n(1)]
    pub y: i32,
    #[n(2)]
    pub width: i32,
    #[n(3)]
    pub height: i32,
}

#[derive(Debug, Clone, PartialEq, Eq, Encode, Decode)]
pub struct ClientCaps {
    #[n(0)]
    #[cbor(decode_with = "cbor::known")]
    pub codecs: Vec<Codec>,
    #[n(1)]
    pub max_width: u32,
    #[n(2)]
    pub max_height: u32,
    #[n(3)]
    #[cbor(decode_with = "cbor::known")]
    pub chroma: Vec<ChromaMode>,
    #[n(4)]
    pub features: Vec<String>,
}

#[derive(Debug, Clone, PartialEq, Eq, Encode, Decode)]
pub struct OutputInfo {
    #[n(0)]
    pub name: String,
    #[n(1)]
    pub width: u32,
    #[n(2)]
    pub height: u32,
    #[n(3)]
    pub scale_milli: u32,
}

#[derive(Debug, Clone, PartialEq, Eq, Encode, Decode)]
pub struct SessionInfo {
    #[n(0)]
    pub headless: bool,
    #[n(1)]
    pub output: String,
}

#[derive(Debug, Clone, PartialEq, Eq, Encode, Decode)]
pub struct ClipboardFile {
    #[n(0)]
    pub path: String,
    #[n(1)]
    pub size: u64,
    #[n(2)]
    pub dir: bool,
}

#[derive(Debug, Clone, PartialEq, Eq, Encode, Decode)]
pub enum ClipboardItem {
    #[n(0)]
    Mime(#[n(0)] String),
    /// Index into the offer's `files`.
    #[n(1)]
    File(#[n(0)] u32),
}

#[derive(Debug, Clone, PartialEq, Encode, Decode)]
pub enum ClientMsg {
    #[n(0)]
    Hello {
        #[n(0)]
        version: u16,
        #[n(1)]
        keymap: String,
        #[n(2)]
        caps: ClientCaps,
    },
    #[n(1)]
    Resize {
        #[n(0)]
        width: u32,
        #[n(1)]
        height: u32,
        #[n(2)]
        scale: f32,
    },
    #[n(2)]
    Key {
        #[n(0)]
        keycode: u32,
        #[n(1)]
        pressed: bool,
    },
    #[n(3)]
    PointerMotion {
        #[n(0)]
        x: f64,
        #[n(1)]
        y: f64,
    },
    #[n(4)]
    PointerButton {
        #[n(0)]
        button: u32,
        #[n(1)]
        pressed: bool,
    },
    #[n(5)]
    PointerAxis {
        #[n(0)]
        axis: Axis,
        #[n(1)]
        value: f64,
        #[n(2)]
        discrete: Option<i32>,
        #[n(3)]
        stop: bool,
    },
    #[n(6)]
    FrameAck {
        #[n(0)]
        frame_id: u64,
        #[n(1)]
        decoded_at_ms: u64,
    },
    #[n(7)]
    RequestKeyframe,
    #[n(8)]
    ClipboardOffer {
        #[n(0)]
        serial: u32,
        #[n(1)]
        mime_types: Vec<String>,
        #[n(2)]
        files: Vec<ClipboardFile>,
        #[n(3)]
        seen_server: Option<u32>,
    },
    #[n(9)]
    ClipboardRequest {
        #[n(0)]
        id: u32,
        #[n(1)]
        serial: u32,
        #[n(2)]
        item: ClipboardItem,
    },
    /// `data_len` payload bytes follow the header.
    #[n(10)]
    ClipboardData {
        #[n(0)]
        id: u32,
        #[n(1)]
        offset: u64,
        #[n(2)]
        data_len: u32,
        #[n(3)]
        done: bool,
    },
    #[n(12)]
    Bye,
    #[n(13)]
    ClipboardAck {
        #[n(0)]
        id: u32,
        #[n(1)]
        received: u64,
    },
    #[n(14)]
    ClipboardAbort {
        #[n(0)]
        id: u32,
    },
    #[n(16)]
    Pong {
        #[n(0)]
        t: u64,
    },
}

/// Subset of `ServerMsg` handled by this client. Any other server message
/// (such as cursor shapes) is skipped whole, payload and all, by
/// `Framed::read_msg`.
#[derive(Debug, Clone, PartialEq, Encode, Decode)]
pub enum ServerMsg {
    #[n(0)]
    HelloAck {
        #[n(0)]
        version: u16,
        #[n(1)]
        session: SessionInfo,
        #[n(2)]
        outputs: Vec<OutputInfo>,
        #[n(3)]
        features: Vec<String>,
    },
    #[n(1)]
    StreamConfig {
        #[n(0)]
        codec: Codec,
        #[n(1)]
        chroma: ChromaMode,
        #[n(2)]
        #[cbor(decode_with = "cbor::optional", nil = "cbor::none")]
        pipeline: Option<VideoPipeline>,
        #[n(3)]
        width: u32,
        #[n(4)]
        height: u32,
        #[n(5)]
        scale_milli: u32,
        #[n(6)]
        #[cbor(with = "minicbor::bytes")]
        extradata: Vec<u8>,
        #[n(7)]
        #[cbor(with = "minicbor::bytes")]
        aux_extradata: Option<Vec<u8>>,
        #[n(8)]
        view_width: u32,
        #[n(9)]
        view_height: u32,
        #[n(10)]
        fps_cap: u32,
    },
    #[n(2)]
    VideoFrame {
        #[n(0)]
        frame_id: u64,
        #[n(1)]
        pts_us: u64,
        #[n(2)]
        keyframe: bool,
        #[n(3)]
        damage: Vec<Rect>,
        #[n(4)]
        data_len: u32,
        #[n(5)]
        aux_len: u32,
    },
    #[n(5)]
    ClipboardOffer {
        #[n(0)]
        serial: u32,
        #[n(1)]
        mime_types: Vec<String>,
        #[n(2)]
        files: Vec<ClipboardFile>,
        #[n(3)]
        seen_server: Option<u32>,
    },
    #[n(6)]
    ClipboardRequest {
        #[n(0)]
        id: u32,
        #[n(1)]
        serial: u32,
        #[n(2)]
        item: ClipboardItem,
    },
    /// `data_len` payload bytes follow the header.
    #[n(7)]
    ClipboardData {
        #[n(0)]
        id: u32,
        #[n(1)]
        offset: u64,
        #[n(2)]
        data_len: u32,
        #[n(3)]
        done: bool,
    },
    #[n(8)]
    Pong {
        #[n(0)]
        t: u64,
        #[n(1)]
        server_now_ms: u64,
    },
    #[n(9)]
    Error {
        #[n(0)]
        code: u16,
        #[n(1)]
        message: String,
        #[n(2)]
        version: Option<u16>,
    },
    #[n(10)]
    ClipboardAck {
        #[n(0)]
        id: u32,
        #[n(1)]
        received: u64,
    },
    #[n(11)]
    ClipboardAbort {
        #[n(0)]
        id: u32,
    },
    #[n(12)]
    Ping {
        #[n(0)]
        t: u64,
    },
}

mod cbor {
    use super::*;

    pub fn optional<'b, Ctx, T: Decode<'b, Ctx>>(
        d: &mut Decoder<'b>,
        ctx: &mut Ctx,
    ) -> Result<Option<T>, DecodeError> {
        if d.datatype()? == Type::Null {
            d.skip()?;
            return Ok(None);
        }
        let start = d.position();
        match T::decode(d, ctx) {
            Ok(v) => Ok(Some(v)),
            Err(e) if e.is_unknown_variant() => {
                d.set_position(start);
                d.skip()?;
                Ok(None)
            }
            Err(e) => Err(e),
        }
    }

    pub fn none<T>() -> Option<Option<T>> {
        Some(None)
    }

    pub fn known<'b, Ctx, T: Decode<'b, Ctx>>(
        d: &mut Decoder<'b>,
        ctx: &mut Ctx,
    ) -> Result<Vec<T>, DecodeError> {
        let len = d.array()?;
        let mut out = Vec::new();
        let mut seen = 0u64;
        loop {
            match len {
                Some(n) if seen == n => break,
                None if d.datatype()? == Type::Break => {
                    d.skip()?;
                    break;
                }
                _ => {}
            }
            let start = d.position();
            match T::decode(d, ctx) {
                Ok(v) => out.push(v),
                Err(e) if e.is_unknown_variant() => {
                    d.set_position(start);
                    d.skip()?;
                }
                Err(e) => return Err(e),
            }
            seen += 1;
        }
        Ok(out)
    }
}

#[derive(Debug)]
pub enum FrameError {
    Io(std::io::Error),
    Encode(minicbor::encode::Error<std::convert::Infallible>),
    Decode(DecodeError),
    BodyTooLarge(u32),
    PayloadTooLarge(u32),
    PayloadOverrun { asked: u32, left: u32 },
    Closed,
}

impl fmt::Display for FrameError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Io(e) => write!(f, "{e}"),
            Self::Encode(e) => write!(f, "encode: {e}"),
            Self::Decode(e) => write!(f, "decode: {e}"),
            Self::BodyTooLarge(n) => write!(f, "frame body of {n} bytes exceeds the limit"),
            Self::PayloadTooLarge(n) => write!(f, "payload of {n} bytes exceeds the limit"),
            Self::PayloadOverrun { asked, left } => {
                write!(f, "read {asked} payload bytes, but the frame has {left} left")
            }
            Self::Closed => write!(f, "connection closed"),
        }
    }
}

impl std::error::Error for FrameError {}

impl From<std::io::Error> for FrameError {
    fn from(e: std::io::Error) -> Self {
        Self::Io(e)
    }
}

impl From<minicbor::encode::Error<std::convert::Infallible>> for FrameError {
    fn from(e: minicbor::encode::Error<std::convert::Infallible>) -> Self {
        Self::Encode(e)
    }
}

impl From<DecodeError> for FrameError {
    fn from(e: DecodeError) -> Self {
        Self::Decode(e)
    }
}

pub type FrameResult<T> = Result<T, FrameError>;

#[derive(Clone, Copy)]
struct Header {
    body_len: u32,
    payload_len: u32,
}

pub struct Framed<S> {
    stream: S,
    read_buf: BytesMut,
    pending: Option<Header>,
    payload_left: u32,
    skip_left: u64,
}

impl<S> Framed<S> {
    pub fn new(stream: S) -> Self {
        Self {
            stream,
            read_buf: BytesMut::with_capacity(64 * 1024),
            pending: None,
            payload_left: 0,
            skip_left: 0,
        }
    }
}

impl<S: AsyncWrite + Unpin> Framed<S> {
    pub async fn write_msg<M: Encode<()>>(&mut self, msg: &M) -> FrameResult<()> {
        self.write_msg_with_payloads(msg, &[]).await
    }

    pub async fn write_msg_with_payloads<M: Encode<()>>(
        &mut self,
        msg: &M,
        payloads: &[&[u8]],
    ) -> FrameResult<()> {
        let body = minicbor::to_vec(msg)?;
        if body.len() > MAX_FRAME_BODY {
            return Err(FrameError::BodyTooLarge(saturating_u32(body.len())));
        }
        if let Some(p) = payloads.iter().find(|p| p.len() > MAX_PAYLOAD as usize) {
            return Err(FrameError::PayloadTooLarge(saturating_u32(p.len())));
        }
        let payload_len: usize = payloads.iter().map(|p| p.len()).sum();
        if payload_len > MAX_FRAME_PAYLOAD as usize {
            return Err(FrameError::PayloadTooLarge(saturating_u32(payload_len)));
        }
        let mut header = [0u8; HEADER_LEN];
        header[..4].copy_from_slice(&(body.len() as u32).to_le_bytes());
        header[4..].copy_from_slice(&(payload_len as u32).to_le_bytes());
        let mut parts: Vec<&[u8]> = Vec::with_capacity(2 + payloads.len());
        parts.push(&header);
        parts.push(&body);
        parts.extend_from_slice(payloads);
        write_all_vectored(&mut self.stream, &parts).await?;
        self.stream.flush().await?;
        Ok(())
    }
}

impl<S: AsyncRead + Unpin> Framed<S> {
    /// Cancel-safe message reader: skips unread payloads and unknown message variants.
    pub async fn read_msg<M: for<'b> Decode<'b, ()>>(&mut self) -> FrameResult<M> {
        loop {
            self.skip_left += u64::from(std::mem::take(&mut self.payload_left));
            self.discard_skipped().await?;
            let header = match self.pending {
                Some(h) => h,
                None => {
                    let b = self.read_exact_bytes(HEADER_LEN).await?;
                    let h = Header {
                        body_len: u32::from_le_bytes([b[0], b[1], b[2], b[3]]),
                        payload_len: u32::from_le_bytes([b[4], b[5], b[6], b[7]]),
                    };
                    if h.body_len as usize > MAX_FRAME_BODY {
                        return Err(FrameError::BodyTooLarge(h.body_len));
                    }
                    if h.payload_len > MAX_FRAME_PAYLOAD {
                        return Err(FrameError::PayloadTooLarge(h.payload_len));
                    }
                    self.pending = Some(h);
                    h
                }
            };
            let body = self.read_exact_bytes(header.body_len as usize).await?;
            self.pending = None;
            match minicbor::decode::<M>(&body) {
                Ok(msg) => {
                    self.payload_left = header.payload_len;
                    return Ok(msg);
                }
                Err(e) if is_unknown_message(&body, &e) => {
                    self.skip_left += u64::from(header.payload_len);
                }
                Err(e) => return Err(e.into()),
            }
        }
    }

    pub async fn read_payload(&mut self, len: u32) -> FrameResult<Bytes> {
        if len > MAX_PAYLOAD {
            return Err(FrameError::PayloadTooLarge(len));
        }
        if len > self.payload_left {
            return Err(FrameError::PayloadOverrun {
                asked: len,
                left: self.payload_left,
            });
        }
        let bytes = self.read_exact_bytes(len as usize).await?.freeze();
        self.payload_left -= len;
        Ok(bytes)
    }

    async fn discard_skipped(&mut self) -> FrameResult<()> {
        while self.skip_left > 0 {
            if self.read_buf.is_empty() && self.stream.read_buf(&mut self.read_buf).await? == 0 {
                return Err(FrameError::Closed);
            }
            let n = self.read_buf.len().min(self.skip_left as usize);
            self.read_buf.advance(n);
            self.skip_left -= n as u64;
        }
        Ok(())
    }

    async fn read_exact_bytes(&mut self, n: usize) -> FrameResult<BytesMut> {
        while self.read_buf.len() < n {
            self.read_buf
                .reserve((n - self.read_buf.len()).max(32 * 1024));
            if self.stream.read_buf(&mut self.read_buf).await? == 0 {
                return Err(FrameError::Closed);
            }
        }
        Ok(self.read_buf.split_to(n))
    }
}

fn saturating_u32(n: usize) -> u32 {
    u32::try_from(n).unwrap_or(u32::MAX)
}

fn is_unknown_message(body: &[u8], e: &DecodeError) -> bool {
    let mut d = Decoder::new(body);
    e.is_unknown_variant() && d.array().is_ok() && e.position() == Some(d.position())
}

async fn write_all_vectored<S: AsyncWrite + Unpin>(
    stream: &mut S,
    parts: &[&[u8]],
) -> FrameResult<()> {
    let total: usize = parts.iter().map(|p| p.len()).sum();
    let mut done = 0usize;
    while done < total {
        let mut slices: Vec<IoSlice> = Vec::with_capacity(parts.len());
        let mut skip = done;
        for p in parts {
            if skip >= p.len() {
                skip -= p.len();
                continue;
            }
            slices.push(IoSlice::new(&p[skip..]));
            skip = 0;
        }
        let n = stream.write_vectored(&slices).await?;
        if n == 0 {
            return Err(FrameError::Closed);
        }
        done += n;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn hex(bytes: &[u8]) -> String {
        bytes.iter().map(|b| format!("{b:02x}")).collect()
    }

    /// Exact wire-compatibility test vectors from omacom/gliff v0.5.1.
    #[test]
    fn encodings_match_upstream_gliff() {
        let client = [
            (
                ClientMsg::Hello {
                    version: 1,
                    keymap: "k".into(),
                    caps: ClientCaps {
                        codecs: vec![Codec::H264],
                        max_width: 3840,
                        max_height: 2160,
                        chroma: vec![ChromaMode::Dual420, ChromaMode::Single420],
                        features: vec!["f".into()],
                    },
                },
                "82008301616b858101190f00190870820102816166",
            ),
            (
                ClientMsg::Key {
                    keycode: 30,
                    pressed: true,
                },
                "820282181ef5",
            ),
            (
                ClientMsg::PointerMotion { x: 12.5, y: 7.25 },
                "820382fb4029000000000000fb401d000000000000",
            ),
            (
                ClientMsg::FrameAck {
                    frame_id: 42,
                    decoded_at_ms: 1000,
                },
                "820682182a1903e8",
            ),
            (ClientMsg::RequestKeyframe, "820780"),
        ];
        for (msg, expected) in client {
            assert_eq!(hex(&minicbor::to_vec(&msg).unwrap()), expected, "{msg:?}");
        }

        let server = [
            (
                ServerMsg::HelloAck {
                    version: 1,
                    session: SessionInfo {
                        headless: true,
                        output: "o".into(),
                    },
                    outputs: vec![OutputInfo {
                        name: "o".into(),
                        width: 1920,
                        height: 1080,
                        scale_milli: 1000,
                    }],
                    features: vec![],
                },
                "8200840182f5616f8184616f1907801904381903e880",
            ),
            (
                ServerMsg::StreamConfig {
                    codec: Codec::H264,
                    chroma: ChromaMode::Dual420,
                    pipeline: Some(VideoPipeline::Gpu),
                    width: 1920,
                    height: 1080,
                    scale_milli: 1000,
                    extradata: vec![],
                    aux_extradata: None,
                    view_width: 1920,
                    view_height: 1080,
                    fps_cap: 60,
                },
                "82018b0101001907801904381903e840f6190780190438183c",
            ),
        ];
        for (msg, expected) in server {
            assert_eq!(hex(&minicbor::to_vec(&msg).unwrap()), expected, "{msg:?}");
        }
    }

    /// Clipboard messages as omacom/gliff-proto v0.5.1 encodes them.
    #[test]
    fn clipboard_encodings_match_upstream_gliff() {
        let text = || "text/plain".to_string();
        let client = [
            (
                ClientMsg::ClipboardOffer {
                    serial: 3,
                    mime_types: vec![text()],
                    files: vec![],
                    seen_server: Some(2),
                },
                "82088403816a746578742f706c61696e8002",
            ),
            (
                ClientMsg::ClipboardRequest {
                    id: 5,
                    serial: 7,
                    item: ClipboardItem::Mime(text()),
                },
                "82098305078200816a746578742f706c61696e",
            ),
            (
                ClientMsg::ClipboardData {
                    id: 6,
                    offset: 300,
                    data_len: 4,
                    done: true,
                },
                "820a840619012c04f5",
            ),
            (ClientMsg::ClipboardAck { id: 5, received: 1000 }, "820d82051903e8"),
            (ClientMsg::ClipboardAbort { id: 5 }, "820e8105"),
        ];
        for (msg, expected) in client {
            assert_eq!(hex(&minicbor::to_vec(&msg).unwrap()), expected, "{msg:?}");
        }

        let server = [
            (
                ServerMsg::ClipboardOffer {
                    serial: 3,
                    mime_types: vec![text()],
                    files: vec![ClipboardFile {
                        path: "a".into(),
                        size: 1,
                        dir: false,
                    }],
                    seen_server: None,
                },
                "82058303816a746578742f706c61696e8183616101f4",
            ),
            (
                ServerMsg::ClipboardRequest {
                    id: 6,
                    serial: 3,
                    item: ClipboardItem::File(0),
                },
                "820683060382018100",
            ),
            (
                ServerMsg::ClipboardData {
                    id: 5,
                    offset: 0,
                    data_len: 4,
                    done: false,
                },
                "820784050004f4",
            ),
            (ServerMsg::ClipboardAck { id: 6, received: 4 }, "820a820604"),
            (ServerMsg::ClipboardAbort { id: 6 }, "820b8106"),
        ];
        for (msg, expected) in server {
            let bytes = minicbor::to_vec(&msg).unwrap();
            assert_eq!(hex(&bytes), expected, "{msg:?}");
            assert_eq!(minicbor::decode::<ServerMsg>(&bytes).unwrap(), msg);
        }
    }

    #[derive(Encode)]
    enum ExtraServerMsg {
        #[n(3)]
        CursorShape {
            #[n(0)]
            id: u32,
            #[n(1)]
            width: u32,
            #[n(2)]
            height: u32,
            #[n(3)]
            hot_x: i32,
            #[n(4)]
            hot_y: i32,
            #[n(5)]
            argb_len: u32,
        },
        #[n(4)]
        CursorPos {
            #[n(0)]
            x: f64,
            #[n(1)]
            y: f64,
            #[n(2)]
            shape_id: u32,
            #[n(3)]
            visible: bool,
        },
    }

    #[tokio::test]
    async fn skips_unhandled_cursor_messages_and_payloads() {
        let (a, b) = tokio::io::duplex(64 * 1024);
        let mut wr = Framed::new(a);
        let mut rd = Framed::new(b);
        let argb = vec![0xaa; 16 * 16 * 4];
        let writer = tokio::spawn(async move {
            wr.write_msg_with_payloads(
                &ExtraServerMsg::CursorShape {
                    id: 1,
                    width: 16,
                    height: 16,
                    hot_x: 0,
                    hot_y: 0,
                    argb_len: argb.len() as u32,
                },
                &[&argb],
            )
            .await
            .unwrap();
            wr.write_msg(&ExtraServerMsg::CursorPos {
                x: 10.0,
                y: 20.0,
                shape_id: 1,
                visible: true,
            })
            .await
            .unwrap();
            wr.write_msg(&ServerMsg::Ping { t: 99 }).await.unwrap();
        });
        let got: ServerMsg = rd.read_msg().await.unwrap();
        assert_eq!(got, ServerMsg::Ping { t: 99 });
        writer.await.unwrap();
    }
}
