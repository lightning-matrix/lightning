//! Admission and reduction of SDK-decrypted collaborative document events.
//!
//! Every live, fetched and late-decrypted event passes one reducer keyed by
//! room, root event id and account generation. The SDK supplies decryption and
//! the authenticated sender; this module derives the only actor id admitted for
//! that sender and refuses a redacted root, foreign relation, unknown schema
//! version or conflicting actor sequence before the helper sees a payload.

use std::{
    collections::{HashMap, HashSet},
    str::FromStr,
};

use automerge::{ActorId, ChangeHash};
use matrix_sdk::ruma::{EventId, RoomId, UserId};
use serde_json::Value;
use sha2::{Digest, Sha256};

use crate::document::worker::ApplyOutcome;
use crate::productevents::{admit_incoming, ProductEventKind, Refusal as ProductRefusal};

/// Domain label mixed into the sender-derived actor hash.
pub const ACTOR_PROTOCOL_LABEL: &[u8] = b"org.lightning.document.actor.v1";
const MAX_ROOTS: usize = 64;
const MAX_SEEN_EVENTS: usize = 20_000;
const MAX_CLAIMED_ACTORS: usize = 512;

/// Where an event reached the reducer from. All paths share the same reducer,
/// so the source only documents intent and never changes admission.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DeliveryPath {
    Live,
    Fetched,
    LateDecrypt,
}

/// One SDK-decrypted product event. For a redacted event `content` is the
/// remaining content (usually empty) and `event_id` is the redacted event's id.
pub struct IncomingEvent<'a> {
    pub event_id: &'a str,
    pub event_type: &'a str,
    pub sender: &'a str,
    pub room_id: &'a str,
    pub room_encrypted: bool,
    pub event_encrypted: bool,
    pub redacted: bool,
    pub content: &'a Value,
    pub path: DeliveryPath,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Refusal {
    Malformed,
    UnknownEventType,
    StateEvent,
    UnsupportedVersion,
    Oversized,
    PlaintextInEncryptedRoom,
    WrongRoom,
    UnknownRoot,
    DocUuidMismatch,
    Conflicted,
    Redacted,
    HistoryIncomplete,
    LimitExceeded,
}

impl Refusal {
    pub const fn label(self) -> &'static str {
        match self {
            Self::Malformed => "malformed",
            Self::UnknownEventType => "unknown_event_type",
            Self::StateEvent => "state_event",
            Self::UnsupportedVersion => "unsupported_version",
            Self::Oversized => "oversized",
            Self::PlaintextInEncryptedRoom => "plaintext_in_encrypted_room",
            Self::WrongRoom => "wrong_room",
            Self::UnknownRoot => "unknown_root",
            Self::DocUuidMismatch => "doc_uuid_mismatch",
            Self::Conflicted => "conflicted",
            Self::Redacted => "redacted",
            Self::HistoryIncomplete => "history_incomplete",
            Self::LimitExceeded => "limit_exceeded",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RootState {
    Open,
    Conflicted,
    Redacted,
    HistoryIncomplete,
}

/// The two competing event ids for one authenticated actor sequence. Sorted so
/// both delivery orders record the same tombstone.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ConflictTombstone {
    pub actor: ActorId,
    pub events: [String; 2],
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Accepted {
    Root,
    Change(ApplyOutcome),
    Version,
    Redacted,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Delivery {
    Accepted(Accepted),
    Duplicate,
    Conflicted,
    Rejected(Refusal),
    Unavailable(Refusal),
    StaleGeneration,
}

/// The hidden helper or worker that owns the CRDT state for one root.
pub trait DocumentSink {
    type Error;

    fn open_root(&mut self, init: &[u8], init_actor: &ActorId) -> Result<(), Self::Error>;
    fn apply_change(
        &mut self,
        change: &[u8],
        authenticated_actor: &ActorId,
    ) -> Result<ApplyOutcome, Self::Error>;
    /// Every head must resolve in this document; an unknown head is an error.
    fn save_version(&mut self, label: &str, heads: &[ChangeHash]) -> Result<(), Self::Error>;
    /// Drop materialized text and version views; the sink must not be reused
    /// for edits after this root became unavailable.
    fn invalidate(&mut self) {}
}

struct Root {
    state: RootState,
    doc_uuid: Option<String>,
    tombstone: Option<ConflictTombstone>,
    last_claim: HashMap<ActorId, String>,
}

impl Root {
    fn open(doc_uuid: String) -> Self {
        Self {
            state: RootState::Open,
            doc_uuid: Some(doc_uuid),
            tombstone: None,
            last_claim: HashMap::new(),
        }
    }

    fn redacted() -> Self {
        Self {
            state: RootState::Redacted,
            doc_uuid: None,
            tombstone: None,
            last_claim: HashMap::new(),
        }
    }
}

pub struct DocumentEventReducer<S> {
    sink: S,
    account_id: String,
    room_id: String,
    generation: u64,
    retired: bool,
    roots: HashMap<String, Root>,
    change_roots: HashMap<String, String>,
    seen: HashSet<String>,
    redacted: HashSet<String>,
}

impl<S: DocumentSink> DocumentEventReducer<S> {
    pub fn new(
        sink: S,
        account_id: impl Into<String>,
        room_id: impl Into<String>,
        generation: u64,
    ) -> Self {
        Self {
            sink,
            account_id: account_id.into(),
            room_id: room_id.into(),
            generation,
            retired: false,
            roots: HashMap::new(),
            change_roots: HashMap::new(),
            seen: HashSet::new(),
            redacted: HashSet::new(),
        }
    }

    pub fn generation(&self) -> u64 {
        self.generation
    }

    pub fn account_id(&self) -> &str {
        &self.account_id
    }

    pub fn is_retired(&self) -> bool {
        self.retired
    }

    /// Retire the account generation; later deliveries are stale and have no
    /// effect, even if they reach this reducer after a delayed decrypt.
    pub fn retire(&mut self) {
        self.retired = true;
    }

    pub fn sink(&self) -> &S {
        &self.sink
    }

    pub fn sink_mut(&mut self) -> &mut S {
        &mut self.sink
    }

    pub fn root_state(&self, root_event_id: &str) -> Option<RootState> {
        self.roots.get(root_event_id).map(|root| root.state)
    }

    pub fn conflict(&self, root_event_id: &str) -> Option<&ConflictTombstone> {
        self.roots
            .get(root_event_id)
            .and_then(|root| root.tombstone.as_ref())
    }

    /// True while this root accepts local submissions in its current scope.
    pub fn editable(&self, root_event_id: &str) -> bool {
        !self.retired
            && self
                .roots
                .get(root_event_id)
                .is_some_and(|root| root.state == RootState::Open)
    }

    pub fn ingest(&mut self, event: &IncomingEvent<'_>) -> Delivery {
        if self.retired {
            return Delivery::StaleGeneration;
        }
        if event.room_id != self.room_id
            || RoomId::parse(event.room_id).is_err()
            || EventId::parse(event.event_id).is_err()
            || UserId::parse(event.sender).is_err()
        {
            return Delivery::Rejected(Refusal::WrongRoom);
        }
        if event.redacted {
            return self.redact(event);
        }
        if self.redacted.contains(event.event_id) {
            return Delivery::Unavailable(Refusal::Redacted);
        }
        if self.seen.contains(event.event_id) {
            return Delivery::Duplicate;
        }
        let kind = match admit_incoming(
            event.event_type,
            event.room_encrypted,
            event.event_encrypted,
            event.content,
        ) {
            Ok(kind) => kind,
            Err(refusal) => return Delivery::Rejected(map_refusal(refusal)),
        };
        match kind {
            ProductEventKind::Document => self.root(event),
            ProductEventKind::DocumentChange => self.change(event),
            ProductEventKind::DocumentVersion => self.version(event),
            ProductEventKind::PlaybackSession | ProductEventKind::Playback => {
                Delivery::Rejected(Refusal::UnknownEventType)
            }
        }
    }

    fn root(&mut self, event: &IncomingEvent<'_>) -> Delivery {
        if let Some(root) = self.roots.get(event.event_id) {
            return if root.state == RootState::Redacted {
                Delivery::Unavailable(Refusal::Redacted)
            } else {
                Delivery::Duplicate
            };
        }
        if self.roots.len() >= MAX_ROOTS || self.seen.len() >= MAX_SEEN_EVENTS {
            return Delivery::Rejected(Refusal::LimitExceeded);
        }
        let Some(doc_uuid) = field(event.content, "doc_uuid") else {
            return Delivery::Rejected(Refusal::Malformed);
        };
        let Some(nonce) = field(event.content, "actor_nonce") else {
            return Delivery::Rejected(Refusal::Malformed);
        };
        let Some(init) = event
            .content
            .get("init")
            .and_then(Value::as_str)
            .and_then(decode_base64)
        else {
            return Delivery::Rejected(Refusal::Malformed);
        };
        let actor = match derive_actor(&self.room_id, doc_uuid, event.sender, nonce) {
            Ok(actor) => actor,
            Err(refusal) => return Delivery::Rejected(refusal),
        };
        if self.sink.open_root(&init, &actor).is_err() {
            return Delivery::Rejected(Refusal::Malformed);
        }
        self.roots
            .insert(event.event_id.to_owned(), Root::open(doc_uuid.to_owned()));
        if !self.remember(event.event_id) {
            return Delivery::Rejected(Refusal::LimitExceeded);
        }
        Delivery::Accepted(Accepted::Root)
    }

    fn change(&mut self, event: &IncomingEvent<'_>) -> Delivery {
        let Some(doc_uuid) = field(event.content, "doc_uuid") else {
            return Delivery::Rejected(Refusal::Malformed);
        };
        let Some(nonce) = field(event.content, "actor_nonce") else {
            return Delivery::Rejected(Refusal::Malformed);
        };
        let Some(root_id) = related_root(event.content) else {
            return Delivery::Rejected(Refusal::Malformed);
        };
        let Some(encoded) = event.content.get("changes").and_then(Value::as_array) else {
            return Delivery::Rejected(Refusal::Malformed);
        };
        let mut payloads = Vec::with_capacity(encoded.len());
        for change in encoded {
            let Some(bytes) = change.as_str().and_then(decode_base64) else {
                return Delivery::Rejected(Refusal::Malformed);
            };
            payloads.push(bytes);
        }
        let Some(root) = self.roots.get(root_id) else {
            return Delivery::Rejected(Refusal::UnknownRoot);
        };
        match root.state {
            RootState::Open => {}
            RootState::Conflicted => return Delivery::Unavailable(Refusal::Conflicted),
            RootState::Redacted => return Delivery::Unavailable(Refusal::Redacted),
            RootState::HistoryIncomplete => {
                return Delivery::Unavailable(Refusal::HistoryIncomplete)
            }
        }
        if root.doc_uuid.as_deref() != Some(doc_uuid) {
            return Delivery::Rejected(Refusal::DocUuidMismatch);
        }
        let actor = match derive_actor(&self.room_id, doc_uuid, event.sender, nonce) {
            Ok(actor) => actor,
            Err(refusal) => return Delivery::Rejected(refusal),
        };
        let mut claim = root.last_claim.get(&actor).cloned();
        if claim.is_none() && root.last_claim.len() >= MAX_CLAIMED_ACTORS {
            return Delivery::Rejected(Refusal::LimitExceeded);
        }
        if self.seen.len() >= MAX_SEEN_EVENTS || self.change_roots.len() >= MAX_SEEN_EVENTS {
            return Delivery::Rejected(Refusal::LimitExceeded);
        }

        let mut applied = false;
        let mut unresolved = false;
        let mut conflicted = false;
        for change in &payloads {
            match self.sink.apply_change(change, &actor) {
                Ok(ApplyOutcome::Applied) => {
                    applied = true;
                    claim = Some(event.event_id.to_owned());
                }
                Ok(ApplyOutcome::Unresolved) => {
                    unresolved = true;
                    claim = Some(event.event_id.to_owned());
                }
                Ok(ApplyOutcome::Duplicate) => {}
                Ok(ApplyOutcome::Conflicted) => {
                    conflicted = true;
                    break;
                }
                Err(_) => return Delivery::Rejected(Refusal::Malformed),
            }
        }

        if conflicted {
            let first = claim.unwrap_or_else(|| event.event_id.to_owned());
            self.enter_conflict(root_id, actor, &first, event.event_id);
            self.remember(event.event_id);
            return Delivery::Conflicted;
        }

        if let Some(root) = self.roots.get_mut(root_id) {
            if applied || unresolved {
                root.last_claim.insert(actor, event.event_id.to_owned());
                self.change_roots
                    .insert(event.event_id.to_owned(), root_id.to_owned());
            }
        }
        self.remember(event.event_id);
        if applied {
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
        } else if unresolved {
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Unresolved))
        } else {
            Delivery::Duplicate
        }
    }

    fn version(&mut self, event: &IncomingEvent<'_>) -> Delivery {
        let Some(root_id) = related_root(event.content) else {
            return Delivery::Rejected(Refusal::Malformed);
        };
        let Some(root) = self.roots.get(root_id) else {
            return Delivery::Rejected(Refusal::UnknownRoot);
        };
        match root.state {
            RootState::Open => {}
            RootState::Conflicted => return Delivery::Unavailable(Refusal::Conflicted),
            RootState::Redacted => return Delivery::Unavailable(Refusal::Redacted),
            RootState::HistoryIncomplete => {
                return Delivery::Unavailable(Refusal::HistoryIncomplete)
            }
        }
        let Some(label) = field(event.content, "label") else {
            return Delivery::Rejected(Refusal::Malformed);
        };
        let Some(heads) = event.content.get("heads").and_then(Value::as_array) else {
            return Delivery::Rejected(Refusal::Malformed);
        };
        let mut heights = Vec::with_capacity(heads.len());
        for head in heads {
            let Some(head) = head.as_str() else {
                return Delivery::Rejected(Refusal::Malformed);
            };
            match ChangeHash::from_str(head) {
                Ok(head) => heights.push(head),
                Err(_) => return Delivery::Rejected(Refusal::Malformed),
            }
        }
        if self.sink.save_version(label, &heights).is_err() {
            return Delivery::Rejected(Refusal::Malformed);
        }
        self.remember(event.event_id);
        Delivery::Accepted(Accepted::Version)
    }

    fn redact(&mut self, event: &IncomingEvent<'_>) -> Delivery {
        if self.redacted.contains(event.event_id) {
            return Delivery::Duplicate;
        }
        if self.redacted.len() >= MAX_SEEN_EVENTS {
            return Delivery::Rejected(Refusal::LimitExceeded);
        }
        if let Some(root) = self.roots.get_mut(event.event_id) {
            let was_redacted = root.state == RootState::Redacted;
            root.state = RootState::Redacted;
            root.tombstone = None;
            root.last_claim.clear();
            self.redacted.insert(event.event_id.to_owned());
            if was_redacted {
                return Delivery::Duplicate;
            }
            self.sink.invalidate();
            return Delivery::Accepted(Accepted::Redacted);
        }
        if let Some(root_id) = self.change_roots.get(event.event_id).cloned() {
            if let Some(root) = self.roots.get_mut(&root_id) {
                if root.state == RootState::Open {
                    root.state = RootState::HistoryIncomplete;
                    root.last_claim.clear();
                }
            }
            self.redacted.insert(event.event_id.to_owned());
            self.sink.invalidate();
            return Delivery::Accepted(Accepted::Redacted);
        }
        if event.event_type == ProductEventKind::Document.event_type() {
            if self.roots.len() >= MAX_ROOTS {
                return Delivery::Rejected(Refusal::LimitExceeded);
            }
            self.roots
                .insert(event.event_id.to_owned(), Root::redacted());
            self.redacted.insert(event.event_id.to_owned());
            self.sink.invalidate();
            return Delivery::Accepted(Accepted::Redacted);
        }
        self.redacted.insert(event.event_id.to_owned());
        Delivery::Accepted(Accepted::Redacted)
    }

    fn enter_conflict(&mut self, root_id: &str, actor: ActorId, first: &str, second: &str) {
        if let Some(root) = self.roots.get_mut(root_id) {
            let mut events = [first.to_owned(), second.to_owned()];
            events.sort();
            root.state = RootState::Conflicted;
            root.tombstone = Some(ConflictTombstone { actor, events });
            root.last_claim.clear();
        }
        self.sink.invalidate();
    }

    fn remember(&mut self, event_id: &str) -> bool {
        if self.seen.len() >= MAX_SEEN_EVENTS {
            return false;
        }
        self.seen.insert(event_id.to_owned());
        true
    }
}

/// Derives the only actor id admitted for a sender's editor session. The actor
/// nonce namespaces sessions; it never replaces Matrix authentication.
pub fn derive_actor(
    room_id: &str,
    doc_uuid: &str,
    sender: &str,
    actor_nonce: &str,
) -> Result<ActorId, Refusal> {
    if RoomId::parse(room_id).is_err()
        || UserId::parse(sender).is_err()
        || !is_lower_hex(doc_uuid, 32)
        || !is_lower_hex(actor_nonce, 32)
    {
        return Err(Refusal::Malformed);
    }
    let mut hasher = Sha256::new();
    for field in [
        ACTOR_PROTOCOL_LABEL,
        room_id.as_bytes(),
        doc_uuid.as_bytes(),
        sender.as_bytes(),
        actor_nonce.as_bytes(),
    ] {
        let length = u32::try_from(field.len()).map_err(|_| Refusal::Malformed)?;
        hasher.update(length.to_be_bytes());
        hasher.update(field);
    }
    let hex = format!("{:x}", hasher.finalize());
    ActorId::from_str(&hex).map_err(|_| Refusal::Malformed)
}

fn map_refusal(refusal: ProductRefusal) -> Refusal {
    match refusal {
        ProductRefusal::UnknownType => Refusal::UnknownEventType,
        ProductRefusal::StateEvent => Refusal::StateEvent,
        ProductRefusal::UnsupportedVersion => Refusal::UnsupportedVersion,
        ProductRefusal::Oversized => Refusal::Oversized,
        ProductRefusal::PlaintextInEncryptedRoom => Refusal::PlaintextInEncryptedRoom,
        ProductRefusal::InvalidRoomId => Refusal::WrongRoom,
        ProductRefusal::InvalidContent
        | ProductRefusal::InvalidEventId
        | ProductRefusal::NotJoined
        | ProductRefusal::MissingTransactionId
        | ProductRefusal::InvalidTransactionId => Refusal::Malformed,
    }
}

fn field<'a>(content: &'a Value, key: &str) -> Option<&'a str> {
    content.get(key).and_then(Value::as_str)
}

fn related_root(content: &Value) -> Option<&str> {
    content
        .get("m.relates_to")
        .and_then(|relation| relation.get("event_id"))
        .and_then(Value::as_str)
}

fn decode_base64(value: &str) -> Option<Vec<u8>> {
    use base64::Engine as _;
    base64::engine::general_purpose::STANDARD.decode(value).ok()
}

fn is_lower_hex(value: &str, len: usize) -> bool {
    value.len() == len
        && value
            .bytes()
            .all(|byte| byte.is_ascii_digit() || (b'a'..=b'f').contains(&byte))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::document::engine::{DocumentEngine, IngestOutcome};
    use automerge::{transaction::Transactable, AutoCommit, ObjType, ROOT};
    use base64::Engine as _;
    use serde_json::json;
    use std::collections::HashSet;

    const ROOM: &str = "!docs:localhost";
    const ROOT_ID: &str = "$root:localhost";
    const DOC_UUID: &str = "0123456789abcdef0123456789abcdef";
    const ROOT_NONCE: &str = "11111111111111111111111111111111";
    const BOB_NONCE: &str = "22222222222222222222222222222222";
    const ALICE: &str = "@alice:localhost";
    const BOB: &str = "@bob:localhost";
    const DOCUMENT: &str = "org.lightning.document";
    const CHANGE: &str = "org.lightning.document.change";
    const VERSION: &str = "org.lightning.document.version";
    const OTHER_HEX: &str = "fedcba9876543210fedcba9876543210";
    const UNKNOWN_HEAD: &str = "0000000000000000000000000000000000000000000000000000000000000000";

    fn actor(hex: &str) -> ActorId {
        ActorId::from_str(hex).expect("hex actor")
    }

    fn encode(bytes: &[u8]) -> String {
        base64::engine::general_purpose::STANDARD.encode(bytes)
    }

    fn init_bytes(actor: &ActorId) -> Vec<u8> {
        let mut doc = AutoCommit::new().with_actor(actor.clone());
        doc.put_object(ROOT, "text", ObjType::Text).unwrap();
        let hash = doc.commit().expect("init change");
        doc.get_change_by_hash(&hash)
            .expect("init bytes")
            .raw_bytes()
            .to_vec()
    }

    fn wrong_root_init(actor: &ActorId) -> Vec<u8> {
        let mut doc = AutoCommit::new().with_actor(actor.clone());
        doc.put_object(ROOT, "evil", ObjType::Map).unwrap();
        let hash = doc.commit().expect("init change");
        doc.get_change_by_hash(&hash)
            .expect("init bytes")
            .raw_bytes()
            .to_vec()
    }

    fn root_content(_sender: &str, nonce: &str, init: &[u8]) -> Value {
        json!({
            "v": 1,
            "format": "automerge-text-v1",
            "doc_uuid": DOC_UUID,
            "title": "Meeting notes",
            "actor_nonce": nonce,
            "init": encode(init),
        })
    }

    fn change_content(nonce: &str, doc_uuid: &str, root_id: &str, changes: &[Vec<u8>]) -> Value {
        let changes: Vec<String> = changes.iter().map(|change| encode(change)).collect();
        json!({
            "v": 1,
            "doc_uuid": doc_uuid,
            "actor_nonce": nonce,
            "changes": changes,
            "m.relates_to": { "rel_type": "m.reference", "event_id": root_id },
        })
    }

    fn version_content(label: &str, root_id: &str, heads: &[ChangeHash]) -> Value {
        let heads: Vec<String> = heads.iter().map(|head| head.to_string()).collect();
        json!({
            "v": 1,
            "label": label,
            "heads": heads,
            "m.relates_to": { "rel_type": "m.reference", "event_id": root_id },
        })
    }

    fn event<'a>(
        event_id: &'a str,
        event_type: &'a str,
        sender: &'a str,
        content: &'a Value,
    ) -> IncomingEvent<'a> {
        IncomingEvent {
            event_id,
            event_type,
            sender,
            room_id: ROOM,
            room_encrypted: true,
            event_encrypted: true,
            redacted: false,
            content,
            path: DeliveryPath::Live,
        }
    }

    #[derive(Default)]
    struct TestSink {
        engine: Option<DocumentEngine>,
        opens: usize,
        applies: usize,
        versions: usize,
        invalidations: usize,
    }

    impl DocumentSink for TestSink {
        type Error = ();

        fn open_root(&mut self, init: &[u8], init_actor: &ActorId) -> Result<(), ()> {
            self.opens += 1;
            let engine = DocumentEngine::open(init, init_actor, actor("ff")).map_err(|_| ())?;
            self.engine = Some(engine);
            Ok(())
        }

        fn apply_change(
            &mut self,
            change: &[u8],
            authenticated_actor: &ActorId,
        ) -> Result<ApplyOutcome, ()> {
            self.applies += 1;
            let engine = self.engine.as_mut().ok_or(())?;
            match engine.ingest(change, authenticated_actor) {
                IngestOutcome::Applied { .. } => Ok(ApplyOutcome::Applied),
                IngestOutcome::Duplicate => Ok(ApplyOutcome::Duplicate),
                IngestOutcome::Unresolved { .. } => Ok(ApplyOutcome::Unresolved),
                IngestOutcome::Conflicted => Ok(ApplyOutcome::Conflicted),
                IngestOutcome::Rejected(_) => Err(()),
            }
        }

        fn save_version(&mut self, _label: &str, heads: &[ChangeHash]) -> Result<(), ()> {
            self.versions += 1;
            let engine = self.engine.as_mut().ok_or(())?;
            let known: HashSet<ChangeHash> = engine
                .changes()
                .into_iter()
                .filter_map(|bytes| automerge::Change::from_bytes(bytes).ok())
                .map(|change| change.hash())
                .collect();
            if heads.iter().all(|head| known.contains(head)) {
                Ok(())
            } else {
                Err(())
            }
        }

        fn invalidate(&mut self) {
            self.invalidations += 1;
        }
    }

    fn reducer() -> DocumentEventReducer<TestSink> {
        DocumentEventReducer::new(TestSink::default(), "@me:localhost", ROOM, 7)
    }

    fn current_text(reducer: &DocumentEventReducer<TestSink>) -> Option<String> {
        reducer
            .sink()
            .engine
            .as_ref()
            .and_then(|engine| engine.current_text().ok())
    }

    fn root_payload() -> (Value, ActorId, Vec<u8>) {
        let init_actor = derive_actor(ROOM, DOC_UUID, ALICE, ROOT_NONCE).unwrap();
        let init = init_bytes(&init_actor);
        (root_content(ALICE, ROOT_NONCE, &init), init_actor, init)
    }

    fn open_root(reducer: &mut DocumentEventReducer<TestSink>) -> (Value, ActorId, Vec<u8>) {
        let (content, actor, init) = root_payload();
        let ev = event(ROOT_ID, DOCUMENT, ALICE, &content);
        assert_eq!(reducer.ingest(&ev), Delivery::Accepted(Accepted::Root));
        (content, actor, init)
    }

    fn bob_change(init: &[u8], creator: &ActorId, text: &str) -> Vec<u8> {
        let author = derive_actor(ROOM, DOC_UUID, BOB, BOB_NONCE).unwrap();
        let mut engine = DocumentEngine::open(init, creator, author).unwrap();
        let change = engine.splice_utf16(0, 0, text).unwrap().unwrap();
        change.bytes
    }

    fn conflicting_pair() -> (Vec<u8>, Vec<u8>) {
        let (_content, creator, init) = root_payload();
        let author = derive_actor(ROOM, DOC_UUID, BOB, BOB_NONCE).unwrap();
        let mut left = DocumentEngine::open(&init, &creator, author.clone()).unwrap();
        let left_change = left.splice_utf16(0, 0, "left").unwrap().unwrap();
        let mut right = DocumentEngine::open(&init, &creator, author).unwrap();
        let right_change = right.splice_utf16(0, 0, "right").unwrap().unwrap();
        assert_ne!(left_change.hash, right_change.hash);
        (left_change.bytes, right_change.bytes)
    }

    fn conflicted_after(order: bool) -> (DocumentEventReducer<TestSink>, ConflictTombstone) {
        let mut reducer = reducer();
        let (root, _creator, _init) = root_payload();
        let root_event = event(ROOT_ID, DOCUMENT, ALICE, &root);
        assert_eq!(
            reducer.ingest(&root_event),
            Delivery::Accepted(Accepted::Root)
        );

        let (left, right) = conflicting_pair();
        let (first, second) = if order { (left, right) } else { (right, left) };
        let first_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[first]);
        let second_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[second]);
        let first_id = if order {
            "$a:localhost"
        } else {
            "$b:localhost"
        };
        let second_id = if order {
            "$b:localhost"
        } else {
            "$a:localhost"
        };
        assert_eq!(
            reducer.ingest(&event(first_id, CHANGE, BOB, &first_content)),
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
        );
        assert_eq!(
            reducer.ingest(&event(second_id, CHANGE, BOB, &second_content)),
            Delivery::Conflicted
        );
        let tombstone = reducer.conflict(ROOT_ID).expect("tombstone").clone();
        (reducer, tombstone)
    }

    #[test]
    fn document_events_root_derives_actor_from_matrix_sender() {
        let mut reducer = reducer();
        let (_content, _actor, _init) = open_root(&mut reducer);
        assert_eq!(reducer.sink().opens, 1);
        assert_eq!(reducer.root_state(ROOT_ID), Some(RootState::Open));
        assert!(reducer.editable(ROOT_ID));
        assert_eq!(current_text(&reducer).as_deref(), Some(""));
    }

    #[test]
    fn document_events_init_signed_by_another_actor_is_refused() {
        let mut reducer = reducer();
        let mallory = actor("99");
        let init = init_bytes(&mallory);
        let content = root_content(ALICE, ROOT_NONCE, &init);
        assert_eq!(
            reducer.ingest(&event(ROOT_ID, DOCUMENT, ALICE, &content)),
            Delivery::Rejected(Refusal::Malformed)
        );
        assert_eq!(reducer.sink().opens, 1);
        assert_eq!(reducer.root_state(ROOT_ID), None);
        assert!(!reducer.editable(ROOT_ID));
    }

    #[test]
    fn document_events_plaintext_injection_in_encrypted_room_is_refused() {
        let mut reducer = reducer();
        let (content, _actor, _init) = root_payload();
        let mut ev = event(ROOT_ID, DOCUMENT, ALICE, &content);
        ev.event_encrypted = false;
        assert_eq!(
            reducer.ingest(&ev),
            Delivery::Rejected(Refusal::PlaintextInEncryptedRoom)
        );
        assert_eq!(reducer.sink().opens, 0);
        assert_eq!(reducer.root_state(ROOT_ID), None);
    }

    #[test]
    fn document_events_content_author_field_cannot_impersonate_sender() {
        let mut reducer = reducer();
        let (content, _actor, init) = root_payload();
        let mut content = content;
        content["sender"] = json!("@mallory:localhost");
        content["init"] = json!(encode(&init));
        assert_eq!(
            reducer.ingest(&event(ROOT_ID, DOCUMENT, ALICE, &content)),
            Delivery::Rejected(Refusal::Malformed)
        );
        assert_eq!(reducer.sink().opens, 0);
    }

    #[test]
    fn document_events_unknown_schema_version_is_refused_before_helper() {
        let mut reducer = reducer();
        let (mut content, _actor, _init) = root_payload();
        content["v"] = json!(2);
        assert_eq!(
            reducer.ingest(&event(ROOT_ID, DOCUMENT, ALICE, &content)),
            Delivery::Rejected(Refusal::UnsupportedVersion)
        );
        assert_eq!(reducer.sink().opens, 0);
    }

    #[test]
    fn document_events_malformed_init_never_produces_editable_state() {
        let mut reducer = reducer();
        let init_actor = derive_actor(ROOM, DOC_UUID, ALICE, ROOT_NONCE).unwrap();
        let init = wrong_root_init(&init_actor);
        let content = root_content(ALICE, ROOT_NONCE, &init);
        assert_eq!(
            reducer.ingest(&event(ROOT_ID, DOCUMENT, ALICE, &content)),
            Delivery::Rejected(Refusal::Malformed)
        );
        assert_eq!(reducer.root_state(ROOT_ID), None);
        assert!(!reducer.editable(ROOT_ID));
    }

    #[test]
    fn document_events_root_must_match_the_reducer_room() {
        let mut reducer = reducer();
        let (content, _actor, _init) = root_payload();
        let mut ev = event(ROOT_ID, DOCUMENT, ALICE, &content);
        ev.room_id = "!other:localhost";
        assert_eq!(reducer.ingest(&ev), Delivery::Rejected(Refusal::WrongRoom));
        assert_eq!(reducer.sink().opens, 0);
    }

    #[test]
    fn document_events_foreign_relation_is_refused_before_helper() {
        let mut reducer = reducer();
        open_root(&mut reducer);
        let (_content, _actor, init) = root_payload();
        let change = bob_change(
            &init,
            &derive_actor(ROOM, DOC_UUID, ALICE, ROOT_NONCE).unwrap(),
            "x",
        );
        let content = change_content(BOB_NONCE, DOC_UUID, "$foreign:localhost", &[change]);
        assert_eq!(
            reducer.ingest(&event("$c:localhost", CHANGE, BOB, &content)),
            Delivery::Rejected(Refusal::UnknownRoot)
        );
        assert_eq!(reducer.sink().applies, 0);
    }

    #[test]
    fn document_events_change_before_root_is_rechecked_after_root() {
        let mut reducer = reducer();
        let (_root, creator, init) = root_payload();
        let change = bob_change(&init, &creator, "early");
        let content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[change]);
        let change_event = event("$c:localhost", CHANGE, BOB, &content);
        assert_eq!(
            reducer.ingest(&change_event),
            Delivery::Rejected(Refusal::UnknownRoot)
        );
        assert_eq!(reducer.sink().applies, 0);
        let root = root_content(ALICE, ROOT_NONCE, &init);
        assert_eq!(
            reducer.ingest(&event(ROOT_ID, DOCUMENT, ALICE, &root)),
            Delivery::Accepted(Accepted::Root)
        );
        assert_eq!(
            reducer.ingest(&change_event),
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
        );
        assert_eq!(reducer.sink().applies, 1);
    }

    #[test]
    fn document_events_change_doc_uuid_must_match_root() {
        let mut reducer = reducer();
        let (_root, creator, init) = open_root(&mut reducer);
        let change = bob_change(&init, &creator, "x");
        let content = change_content(BOB_NONCE, OTHER_HEX, ROOT_ID, &[change]);
        assert_eq!(
            reducer.ingest(&event("$c:localhost", CHANGE, BOB, &content)),
            Delivery::Rejected(Refusal::DocUuidMismatch)
        );
        assert_eq!(reducer.sink().applies, 0);
    }

    #[test]
    fn document_events_duplicate_across_paths_has_one_effect() {
        let mut reducer = reducer();
        let (_root, creator, init) = open_root(&mut reducer);
        let change = bob_change(&init, &creator, "hello");
        let content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[change]);
        for path in [
            DeliveryPath::Live,
            DeliveryPath::Fetched,
            DeliveryPath::LateDecrypt,
        ] {
            let mut ev = event("$c:localhost", CHANGE, BOB, &content);
            ev.path = path;
            let _ = reducer.ingest(&ev);
        }
        assert_eq!(reducer.sink().applies, 1);
        assert_eq!(current_text(&reducer).as_deref(), Some("hello"));
        assert_eq!(reducer.sink().opens, 1);
    }

    #[test]
    fn document_events_duplicate_root_delivery_opens_once() {
        let mut reducer = reducer();
        let (content, _actor, _init) = root_payload();
        let ev = event(ROOT_ID, DOCUMENT, ALICE, &content);
        assert_eq!(reducer.ingest(&ev), Delivery::Accepted(Accepted::Root));
        assert_eq!(reducer.ingest(&ev), Delivery::Duplicate);
        assert_eq!(reducer.sink().opens, 1);
    }

    #[test]
    fn document_events_retired_generation_has_no_effect() {
        let mut current = reducer();
        let mut stale = reducer();
        stale.retire();
        let (content, creator, init) = root_payload();
        let root_event = event(ROOT_ID, DOCUMENT, ALICE, &content);
        assert_eq!(stale.ingest(&root_event), Delivery::StaleGeneration);
        assert_eq!(
            current.ingest(&root_event),
            Delivery::Accepted(Accepted::Root)
        );
        let change = bob_change(&init, &creator, "x");
        let change_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[change]);
        let change_event = event("$c:localhost", CHANGE, BOB, &change_content);
        assert_eq!(stale.ingest(&change_event), Delivery::StaleGeneration);
        assert_eq!(stale.sink().opens, 0);
        assert_eq!(stale.sink().applies, 0);
        assert_eq!(
            current.ingest(&change_event),
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
        );
        assert_eq!(current.sink().applies, 1);
    }

    #[test]
    fn document_events_conflicting_hashes_converge_both_orders() {
        let (left, left_tombstone) = conflicted_after(true);
        let (right, right_tombstone) = conflicted_after(false);
        assert_eq!(left_tombstone, right_tombstone);
        assert_eq!(left_tombstone.events[0], "$a:localhost");
        assert_eq!(left_tombstone.events[1], "$b:localhost");
        for reducer in [&left, &right] {
            assert_eq!(reducer.root_state(ROOT_ID), Some(RootState::Conflicted));
            assert!(!reducer.editable(ROOT_ID));
            assert_eq!(reducer.sink().applies, 2);
            assert_eq!(reducer.sink().invalidations, 1);
            assert_eq!(
                reducer.sink().engine.as_ref().unwrap().current_text(),
                Err(crate::document::engine::RejectReason::Conflicted)
            );
        }
    }

    #[test]
    fn document_events_opposite_order_records_the_same_pair() {
        let (_, first) = conflicted_after(true);
        let (_, second) = conflicted_after(false);
        assert_eq!(first.events, second.events);
        assert_eq!(first.actor, second.actor);
    }

    #[test]
    fn document_events_late_echo_cannot_restore_a_winner() {
        let (mut reducer, _tombstone) = conflicted_after(true);
        let (content, _creator, _init) = root_payload();
        let root_event = event(ROOT_ID, DOCUMENT, ALICE, &content);
        let _ = reducer.ingest(&root_event);
        let (left, right) = conflicting_pair();
        let left_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[left]);
        let right_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[right]);
        let before = reducer.sink().applies;
        for (id, content) in [
            ("$a:localhost", &left_content),
            ("$b:localhost", &right_content),
        ] {
            let _ = reducer.ingest(&event(id, CHANGE, BOB, content));
        }
        assert_eq!(reducer.sink().applies, before);
        assert_eq!(reducer.root_state(ROOT_ID), Some(RootState::Conflicted));
        assert!(!reducer.editable(ROOT_ID));
        let third = bob_change(
            &root_payload().2,
            &derive_actor(ROOM, DOC_UUID, ALICE, ROOT_NONCE).unwrap(),
            "late",
        );
        let third_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[third]);
        assert_eq!(
            reducer.ingest(&event("$c:localhost", CHANGE, BOB, &third_content)),
            Delivery::Unavailable(Refusal::Conflicted)
        );
        assert_eq!(reducer.sink().applies, before);
    }

    #[test]
    fn document_events_restart_rebuild_keeps_the_conflict() {
        let (content, creator, init) = root_payload();
        let (left, right) = conflicting_pair();
        let left_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[left]);
        let right_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[right]);

        let mut forward = reducer();
        assert_eq!(
            forward.ingest(&event(ROOT_ID, DOCUMENT, ALICE, &content)),
            Delivery::Accepted(Accepted::Root)
        );
        assert_eq!(
            forward.ingest(&event("$a:localhost", CHANGE, BOB, &left_content)),
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
        );
        assert_eq!(
            forward.ingest(&event("$b:localhost", CHANGE, BOB, &right_content)),
            Delivery::Conflicted
        );

        let mut rebuilt = reducer();
        assert_eq!(
            rebuilt.ingest(&event(ROOT_ID, DOCUMENT, ALICE, &content)),
            Delivery::Accepted(Accepted::Root)
        );
        assert_eq!(
            rebuilt.ingest(&event("$b:localhost", CHANGE, BOB, &right_content)),
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
        );
        assert_eq!(
            rebuilt.ingest(&event("$a:localhost", CHANGE, BOB, &left_content)),
            Delivery::Conflicted
        );
        assert_eq!(forward.conflict(ROOT_ID), rebuilt.conflict(ROOT_ID));
        assert_eq!(rebuilt.root_state(ROOT_ID), Some(RootState::Conflicted));
        let _ = (creator, init);
    }

    #[test]
    fn document_events_redacted_root_removes_entry_and_resists_late_change() {
        let mut reducer = reducer();
        let (_root, _creator, init) = open_root(&mut reducer);
        let empty = json!({});
        let mut redaction = event(ROOT_ID, DOCUMENT, ALICE, &empty);
        redaction.redacted = true;
        assert_eq!(
            reducer.ingest(&redaction),
            Delivery::Accepted(Accepted::Redacted)
        );
        assert_eq!(reducer.root_state(ROOT_ID), Some(RootState::Redacted));
        assert!(!reducer.editable(ROOT_ID));
        assert_eq!(reducer.sink().invalidations, 1);

        let change = bob_change(
            &init,
            &derive_actor(ROOM, DOC_UUID, ALICE, ROOT_NONCE).unwrap(),
            "late",
        );
        let content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[change]);
        assert_eq!(
            reducer.ingest(&event("$c:localhost", CHANGE, BOB, &content)),
            Delivery::Unavailable(Refusal::Redacted)
        );
        assert_eq!(reducer.sink().applies, 0);
    }

    #[test]
    fn document_events_redacted_root_before_creation_never_opens() {
        let mut reducer = reducer();
        let empty = json!({});
        let mut redaction = event(ROOT_ID, DOCUMENT, ALICE, &empty);
        redaction.redacted = true;
        assert_eq!(
            reducer.ingest(&redaction),
            Delivery::Accepted(Accepted::Redacted)
        );
        let (content, _actor, _init) = root_payload();
        assert_eq!(
            reducer.ingest(&event(ROOT_ID, DOCUMENT, ALICE, &content)),
            Delivery::Unavailable(Refusal::Redacted)
        );
        assert_eq!(reducer.sink().opens, 0);
    }

    #[test]
    fn document_events_redacted_change_marks_history_incomplete() {
        let mut reducer = reducer();
        let (_root, creator, init) = open_root(&mut reducer);
        let change = bob_change(&init, &creator, "hello");
        let content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[change]);
        assert_eq!(
            reducer.ingest(&event("$c:localhost", CHANGE, BOB, &content)),
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
        );
        let empty = json!({});
        let mut redaction = event("$c:localhost", CHANGE, BOB, &empty);
        redaction.redacted = true;
        assert_eq!(
            reducer.ingest(&redaction),
            Delivery::Accepted(Accepted::Redacted)
        );
        assert_eq!(
            reducer.root_state(ROOT_ID),
            Some(RootState::HistoryIncomplete)
        );
        assert!(!reducer.editable(ROOT_ID));
        assert_eq!(reducer.sink().invalidations, 1);

        let next = bob_change(&init, &creator, "more");
        let next_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[next]);
        assert_eq!(
            reducer.ingest(&event("$d:localhost", CHANGE, BOB, &next_content)),
            Delivery::Unavailable(Refusal::HistoryIncomplete)
        );
        assert_eq!(reducer.sink().applies, 1);
    }

    #[test]
    fn document_events_version_requires_a_known_root_and_resolved_heads() {
        let mut reducer = reducer();
        let (_root, creator, init) = open_root(&mut reducer);
        let change = bob_change(&init, &creator, "hello");
        let content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[change]);
        assert_eq!(
            reducer.ingest(&event("$c:localhost", CHANGE, BOB, &content)),
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
        );
        let heads = reducer.sink().engine.as_ref().unwrap().heads().unwrap();
        let version = version_content("Before review", ROOT_ID, &heads);
        assert_eq!(
            reducer.ingest(&event("$v:localhost", VERSION, BOB, &version)),
            Delivery::Accepted(Accepted::Version)
        );
        assert_eq!(reducer.sink().versions, 1);

        let foreign = version_content("Before review", "$foreign:localhost", &heads);
        assert_eq!(
            reducer.ingest(&event("$v2:localhost", VERSION, BOB, &foreign)),
            Delivery::Rejected(Refusal::UnknownRoot)
        );
        assert_eq!(reducer.sink().versions, 1);

        let unknown = ChangeHash::from_str(UNKNOWN_HEAD).unwrap();
        let version = version_content("Missing", ROOT_ID, &[unknown]);
        assert_eq!(
            reducer.ingest(&event("$v3:localhost", VERSION, BOB, &version)),
            Delivery::Rejected(Refusal::Malformed)
        );
        assert_eq!(reducer.sink().versions, 2);
    }

    #[test]
    fn document_events_actor_derivation_is_sender_and_session_bound() {
        let alice = derive_actor(ROOM, DOC_UUID, ALICE, ROOT_NONCE).unwrap();
        let same = derive_actor(ROOM, DOC_UUID, ALICE, ROOT_NONCE).unwrap();
        let bob = derive_actor(ROOM, DOC_UUID, BOB, ROOT_NONCE).unwrap();
        let other_nonce = derive_actor(ROOM, DOC_UUID, ALICE, BOB_NONCE).unwrap();
        let other_doc = derive_actor(ROOM, OTHER_HEX, ALICE, ROOT_NONCE).unwrap();
        assert_eq!(alice, same);
        assert_ne!(alice, bob);
        assert_ne!(alice, other_nonce);
        assert_ne!(alice, other_doc);
        assert!(alice.to_bytes().len() <= 64);
    }
}
