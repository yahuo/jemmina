//! Plain-text clipboard over the gliff v1 clipboard messages (derived from
//! omacom/gliff, MIT). Offers are lazy: a side announces mime types, and the
//! other side requests an item and receives it in acked chunks.
//!
//! Text only: a server offer with a text flavour is fetched at once and handed
//! to the local clipboard; local text is offered as every text flavour and
//! served on request. File items are refused.

use std::collections::{HashMap, VecDeque};

use bytes::Bytes;

use crate::proto::{ClientMsg, ClipboardItem};

/// Largest chunk either side sends.
pub const CHUNK: usize = 256 * 1024;
/// Chunks a sender may have outstanding before it waits for an `Ack`.
const WINDOW: usize = 4;
/// Cap on a single in-memory item.
const MAX_ITEM: usize = 32 * 1024 * 1024;
/// Mime type the pasting side asks for; the server resolves it to any text flavour.
const TEXT_MIME: &str = "text/plain;charset=utf-8";
/// Text flavours, best first.
const TEXT_MIMES: &[&str] = &[
    "text/plain;charset=utf-8",
    "text/plain",
    "UTF8_STRING",
    "STRING",
    "TEXT",
];

fn is_text_mime(mime: &str) -> bool {
    TEXT_MIMES.contains(&mime)
}

struct Fetch {
    id: u32,
    data: Vec<u8>,
}

struct Serve {
    data: Bytes,
    offset: usize,
    /// End offset of every chunk sent but not yet acked, in order.
    unacked: VecDeque<u64>,
    done: bool,
}

pub struct Clipboard {
    /// Serial of the last server offer, echoed in ours so the server can
    /// tell a copy that crossed its own.
    seen_server: u32,
    local_serial: u32,
    local_text: Bytes,
    /// Ids of our requests are odd; the server's are even.
    next_id: u32,
    fetch: Option<Fetch>,
    serving: HashMap<u32, Serve>,
}

impl Default for Clipboard {
    fn default() -> Self {
        Self {
            seen_server: 0,
            local_serial: 0,
            local_text: Bytes::new(),
            next_id: 1,
            fetch: None,
            serving: HashMap::new(),
        }
    }
}

impl Clipboard {
    /// The local clipboard now holds `text`; empty text withdraws the offer.
    pub fn offer_local(&mut self, text: String, send: &mut impl FnMut(ClientMsg, Bytes)) {
        self.local_serial = self.local_serial.wrapping_add(1);
        self.local_text = Bytes::from(text.into_bytes());
        // A server copy still arriving is older than this one.
        if let Some(old) = self.fetch.take() {
            send(ClientMsg::ClipboardAbort { id: old.id }, Bytes::new());
        }
        let mime_types = if self.local_text.is_empty() {
            Vec::new()
        } else {
            TEXT_MIMES.iter().map(|m| m.to_string()).collect()
        };
        send(
            ClientMsg::ClipboardOffer {
                serial: self.local_serial,
                mime_types,
                files: Vec::new(),
                seen_server: Some(self.seen_server),
            },
            Bytes::new(),
        );
    }

    /// The server's selection changed; fetch it if it holds text.
    pub fn on_server_offer(
        &mut self,
        serial: u32,
        mime_types: &[String],
        send: &mut impl FnMut(ClientMsg, Bytes),
    ) {
        self.seen_server = serial;
        if let Some(old) = self.fetch.take() {
            send(ClientMsg::ClipboardAbort { id: old.id }, Bytes::new());
        }
        if !mime_types.iter().any(|m| is_text_mime(m)) {
            return;
        }
        let id = self.next_id;
        self.next_id = self.next_id.wrapping_add(2);
        self.fetch = Some(Fetch {
            id,
            data: Vec::new(),
        });
        send(
            ClientMsg::ClipboardRequest {
                id,
                serial,
                item: ClipboardItem::Mime(TEXT_MIME.into()),
            },
            Bytes::new(),
        );
    }

    /// A chunk of a server answer. Returns the text once the last chunk is in.
    pub fn on_data(
        &mut self,
        id: u32,
        offset: u64,
        done: bool,
        payload: &[u8],
        send: &mut impl FnMut(ClientMsg, Bytes),
    ) -> Option<String> {
        let fetch = self.fetch.as_mut().filter(|f| f.id == id)?;
        if offset != fetch.data.len() as u64 || fetch.data.len() + payload.len() > MAX_ITEM {
            self.fetch = None;
            send(ClientMsg::ClipboardAbort { id }, Bytes::new());
            return None;
        }
        fetch.data.extend_from_slice(payload);
        if done {
            let fetch = self.fetch.take()?;
            return Some(String::from_utf8_lossy(&fetch.data).into_owned());
        }
        let received = fetch.data.len() as u64;
        send(ClientMsg::ClipboardAck { id, received }, Bytes::new());
        None
    }

    /// The server pastes an item of our offer `serial`.
    pub fn on_request(
        &mut self,
        id: u32,
        serial: u32,
        item: ClipboardItem,
        send: &mut impl FnMut(ClientMsg, Bytes),
    ) {
        let text = matches!(&item, ClipboardItem::Mime(m) if is_text_mime(m));
        if id % 2 == 1 || serial != self.local_serial || self.local_text.is_empty() || !text {
            send(ClientMsg::ClipboardAbort { id }, Bytes::new());
            return;
        }
        let mut serve = Serve {
            data: self.local_text.clone(),
            offset: 0,
            unacked: VecDeque::new(),
            done: false,
        };
        pump(id, &mut serve, send);
        if !serve.done {
            self.serving.insert(id, serve);
        }
    }

    pub fn on_ack(&mut self, id: u32, received: u64, send: &mut impl FnMut(ClientMsg, Bytes)) {
        let Some(serve) = self.serving.get_mut(&id) else {
            return;
        };
        if received > serve.offset as u64 {
            self.serving.remove(&id);
            send(ClientMsg::ClipboardAbort { id }, Bytes::new());
            return;
        }
        while serve.unacked.front().is_some_and(|&end| end <= received) {
            serve.unacked.pop_front();
        }
        pump(id, serve, send);
        if serve.done {
            self.serving.remove(&id);
        }
    }

    pub fn on_abort(&mut self, id: u32) {
        self.serving.remove(&id);
        if self.fetch.as_ref().is_some_and(|f| f.id == id) {
            self.fetch = None;
        }
    }
}

/// Send chunks of `serve` while the window allows, ending with an empty
/// chunk marked done.
fn pump(id: u32, serve: &mut Serve, send: &mut impl FnMut(ClientMsg, Bytes)) {
    while !serve.done && serve.unacked.len() < WINDOW {
        let end = (serve.offset + CHUNK).min(serve.data.len());
        let chunk = serve.data.slice(serve.offset..end);
        serve.done = chunk.is_empty();
        send(
            ClientMsg::ClipboardData {
                id,
                offset: serve.offset as u64,
                data_len: chunk.len() as u32,
                done: serve.done,
            },
            chunk,
        );
        serve.offset = end;
        serve.unacked.push_back(end as u64);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn run<T>(
        f: impl FnOnce(&mut dyn FnMut(ClientMsg, Bytes)) -> T,
    ) -> (T, Vec<(ClientMsg, Bytes)>) {
        let mut sent = Vec::new();
        let out = f(&mut |m, p| sent.push((m, p)));
        (out, sent)
    }

    #[test]
    fn local_text_is_offered_as_every_text_flavour() {
        let mut c = Clipboard {
            seen_server: 4,
            ..Clipboard::default()
        };
        let (_, sent) = run(|s| c.offer_local("hi".into(), &mut |m, p| s(m, p)));
        assert_eq!(
            sent[0].0,
            ClientMsg::ClipboardOffer {
                serial: 1,
                mime_types: TEXT_MIMES.iter().map(|m| m.to_string()).collect(),
                files: vec![],
                seen_server: Some(4),
            }
        );
        let (_, sent) = run(|s| c.offer_local(String::new(), &mut |m, p| s(m, p)));
        assert!(
            matches!(&sent[0].0, ClientMsg::ClipboardOffer { serial: 2, mime_types, .. } if mime_types.is_empty())
        );
    }

    #[test]
    fn a_text_offer_is_fetched_and_acked() {
        let mut c = Clipboard::default();
        let (_, sent) = run(|s| c.on_server_offer(7, &["image/png".into()], &mut |m, p| s(m, p)));
        assert!(sent.is_empty());
        let (_, sent) = run(|s| {
            c.on_server_offer(
                8,
                &["image/png".into(), "UTF8_STRING".into()],
                &mut |m, p| s(m, p),
            )
        });
        assert_eq!(
            sent[0].0,
            ClientMsg::ClipboardRequest {
                id: 1,
                serial: 8,
                item: ClipboardItem::Mime(TEXT_MIME.into()),
            }
        );
        let (text, sent) =
            run(|s| c.on_data(1, 0, false, "caf\u{e9} ".as_bytes(), &mut |m, p| s(m, p)));
        assert_eq!(text, None);
        assert_eq!(sent[0].0, ClientMsg::ClipboardAck { id: 1, received: 6 });
        let (text, _) = run(|s| c.on_data(1, 6, false, "\u{2713}".as_bytes(), &mut |m, p| s(m, p)));
        assert_eq!(text, None);
        let (text, sent) = run(|s| c.on_data(1, 9, true, b"", &mut |m, p| s(m, p)));
        assert_eq!(text.as_deref(), Some("caf\u{e9} \u{2713}"));
        assert!(sent.is_empty());
    }

    #[test]
    fn a_newer_offer_or_a_bad_chunk_ends_the_fetch() {
        let mut c = Clipboard::default();
        run(|s| c.on_server_offer(1, &["text/plain".into()], &mut |m, p| s(m, p)));
        let (_, sent) = run(|s| c.on_server_offer(2, &["TEXT".into()], &mut |m, p| s(m, p)));
        assert_eq!(sent[0].0, ClientMsg::ClipboardAbort { id: 1 });
        assert!(matches!(
            sent[1].0,
            ClientMsg::ClipboardRequest {
                id: 3,
                serial: 2,
                ..
            }
        ));
        let (text, sent) = run(|s| c.on_data(1, 0, true, b"old", &mut |m, p| s(m, p)));
        assert_eq!((text, sent.len()), (None, 0));
        let (text, sent) = run(|s| c.on_data(3, 5, true, b"gap", &mut |m, p| s(m, p)));
        assert_eq!(text, None);
        assert_eq!(sent[0].0, ClientMsg::ClipboardAbort { id: 3 });
        let (text, _) = run(|s| c.on_data(3, 0, true, b"late", &mut |m, p| s(m, p)));
        assert_eq!(text, None);
    }

    #[test]
    fn a_local_copy_ends_an_older_fetch() {
        let mut c = Clipboard::default();
        run(|s| c.on_server_offer(1, &["text/plain".into()], &mut |m, p| s(m, p)));
        let (_, sent) = run(|s| c.offer_local("new".into(), &mut |m, p| s(m, p)));
        assert_eq!(sent[0].0, ClientMsg::ClipboardAbort { id: 1 });
        assert!(matches!(&sent[1].0, ClientMsg::ClipboardOffer { serial: 1, .. }));
        let (text, _) = run(|s| c.on_data(1, 0, true, b"old", &mut |m, p| s(m, p)));
        assert_eq!(text, None);
    }

    #[test]
    fn local_text_is_served_in_acked_chunks() {
        let mut c = Clipboard::default();
        let text = "x".repeat(CHUNK * 5 + 10);
        run(|s| c.offer_local(text.clone(), &mut |m, p| s(m, p)));
        let (_, sent) = run(|s| {
            c.on_request(
                2,
                1,
                ClipboardItem::Mime("text/plain".into()),
                &mut |m, p| s(m, p),
            )
        });
        assert_eq!(sent.len(), WINDOW);
        for (i, (msg, payload)) in sent.iter().enumerate() {
            assert_eq!(
                *msg,
                ClientMsg::ClipboardData {
                    id: 2,
                    offset: (i * CHUNK) as u64,
                    data_len: CHUNK as u32,
                    done: false,
                }
            );
            assert_eq!(payload.len(), CHUNK);
        }
        let (_, sent) = run(|s| c.on_ack(2, CHUNK as u64, &mut |m, p| s(m, p)));
        assert_eq!(sent.len(), 1);
        assert_eq!(
            sent[0].0,
            ClientMsg::ClipboardData {
                id: 2,
                offset: (4 * CHUNK) as u64,
                data_len: CHUNK as u32,
                done: false,
            }
        );
        let (_, sent) = run(|s| c.on_ack(2, (5 * CHUNK) as u64, &mut |m, p| s(m, p)));
        assert_eq!(sent.len(), 2);
        assert!(matches!(
            sent[0].0,
            ClientMsg::ClipboardData {
                data_len: 10,
                done: false,
                ..
            }
        ));
        assert!(matches!(
            sent[1].0,
            ClientMsg::ClipboardData {
                data_len: 0,
                done: true,
                ..
            }
        ));
        assert_eq!(&sent[0].1[..], b"xxxxxxxxxx");
        assert!(c.serving.is_empty());
    }

    #[test]
    fn requests_for_other_items_or_offers_are_refused() {
        let mut c = Clipboard::default();
        let refused = |c: &mut Clipboard, id, serial, item| {
            let (_, sent) = run(|s| c.on_request(id, serial, item, &mut |m, p| s(m, p)));
            sent == vec![(ClientMsg::ClipboardAbort { id }, Bytes::new())]
        };
        assert!(refused(
            &mut c,
            2,
            0,
            ClipboardItem::Mime("text/plain".into())
        ));
        run(|s| c.offer_local("hi".into(), &mut |m, p| s(m, p)));
        assert!(refused(
            &mut c,
            2,
            0,
            ClipboardItem::Mime("text/plain".into())
        ));
        assert!(refused(
            &mut c,
            3,
            1,
            ClipboardItem::Mime("text/plain".into())
        ));
        assert!(refused(
            &mut c,
            4,
            1,
            ClipboardItem::Mime("image/png".into())
        ));
        assert!(refused(&mut c, 6, 1, ClipboardItem::File(0)));
        let (_, sent) = run(|s| {
            c.on_request(8, 1, ClipboardItem::Mime("STRING".into()), &mut |m, p| {
                s(m, p)
            })
        });
        assert_eq!(sent.len(), 2);
        assert_eq!(&sent[0].1[..], b"hi");
    }
}
