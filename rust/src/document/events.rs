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
    sync::{Arc, Mutex, Weak},
};

use automerge::{ActorId, ChangeHash};
use futures_util::StreamExt;
use matrix_sdk::{
    deserialized_responses::TimelineEvent,
    event_cache::{EventsOrigin, RedecryptorReport, RoomEventCache, RoomEventCacheUpdate},
    ruma::{EventId, OwnedEventId, RoomId, UserId},
    Room,
};
use matrix_sdk_ui::eyeball_im::VectorDiff;
use serde_json::Value;
use sha2::{Digest, Sha256};

pub use crate::document::engine::ConflictTombstone;
use crate::document::versions::{NamedVersion, VersionRefusal, VersionRegistry};
use crate::document::worker::{ApplyOutcome, DocumentWorker, WorkerError};
use crate::productevents::{admit_incoming, ProductEventKind, Refusal as ProductRefusal};

/// Domain label mixed into the sender-derived actor hash.
pub const ACTOR_PROTOCOL_LABEL: &[u8] = b"org.lightning.document.actor.v1";
const MAX_SEEN_EVENTS: usize = 20_000;
const MAX_CLAIMED_ACTORS: usize = 512;

pub(crate) mod history;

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
struct IncomingEvent<'a> {
    pub event_id: &'a str,
    pub event_type: &'a str,
    pub sender: &'a str,
    pub room_id: &'a str,
    pub room_encrypted: bool,
    pub event_encrypted: bool,
    pub redacted: bool,
    pub origin_server_ts_ms: Option<i64>,
    pub content: &'a Value,
    #[cfg(test)]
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

    fn open_root(
        &mut self,
        doc_uuid: &str,
        init: &[u8],
        init_actor: &ActorId,
    ) -> Result<(), Self::Error>;
    fn apply_changes(
        &mut self,
        changes: &[Vec<u8>],
        authenticated_actor: &ActorId,
    ) -> Result<(ApplyOutcome, Option<ConflictTombstone>), Self::Error>;
    /// Every head must resolve in this document; an unknown head is an error.
    /// `sender` is the SDK-authenticated event sender, never content input.
    fn save_version(
        &mut self,
        event_id: &str,
        label: &str,
        sender: &str,
        origin_server_ts_ms: Option<i64>,
        heads: &[ChangeHash],
    ) -> Result<(), Self::Error>;
    fn splice(
        &mut self,
        index: usize,
        delete: usize,
        insert: &str,
    ) -> Result<Option<Vec<u8>>, Self::Error>;
    /// Drop materialized text and version views; the sink must not be reused
    /// for edits after this root became unavailable.
    fn invalidate(&mut self);
    /// Unresolved changes waiting for a dependency they have not seen yet.
    fn pending_changes(&mut self) -> Result<usize, Self::Error> {
        Ok(0)
    }
}

struct Root {
    state: RootState,
    doc_uuid: Option<String>,
    tombstone: Option<ConflictTombstone>,
    claimed_actors: HashSet<ActorId>,
}

impl Root {
    fn open(doc_uuid: String) -> Self {
        Self {
            state: RootState::Open,
            doc_uuid: Some(doc_uuid),
            tombstone: None,
            claimed_actors: HashSet::new(),
        }
    }

    fn redacted() -> Self {
        Self {
            state: RootState::Redacted,
            doc_uuid: None,
            tombstone: None,
            claimed_actors: HashSet::new(),
        }
    }
}

pub struct DocumentEventReducer<S> {
    sink: S,
    account_id: String,
    room_id: String,
    generation: u64,
    retired: bool,
    root_id: String,
    root: Option<Root>,
    changes: HashSet<String>,
    seen: HashSet<String>,
    redacted: HashSet<String>,
    history: history::Coverage,
}

impl<S: DocumentSink> DocumentEventReducer<S> {
    pub fn new(
        sink: S,
        account_id: impl Into<String>,
        room_id: impl Into<String>,
        generation: u64,
        root_id: impl Into<String>,
    ) -> Self {
        Self {
            sink,
            account_id: account_id.into(),
            room_id: room_id.into(),
            generation,
            retired: false,
            root_id: root_id.into(),
            root: None,
            changes: HashSet::new(),
            seen: HashSet::new(),
            redacted: HashSet::new(),
            history: history::Coverage::Pending,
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
        self.sink.invalidate();
    }

    pub fn sink(&self) -> &S {
        &self.sink
    }

    pub fn root_state(&self, root_event_id: &str) -> Option<RootState> {
        self.root_for(root_event_id).map(|root| root.state)
    }

    pub fn conflict(&self, root_event_id: &str) -> Option<&ConflictTombstone> {
        self.root_for(root_event_id)
            .and_then(|root| root.tombstone.as_ref())
    }

    fn root_for(&self, root_event_id: &str) -> Option<&Root> {
        self.root.as_ref().filter(|_| self.root_id == root_event_id)
    }

    pub fn editable(&self, root_event_id: &str) -> bool {
        !self.retired
            && self.history.is_complete()
            && self.root_state(root_event_id) == Some(RootState::Open)
    }

    pub fn submit(
        &mut self,
        root_event_id: &str,
        index: usize,
        delete: usize,
        insert: &str,
    ) -> Result<Option<Vec<u8>>, Refusal> {
        if self.retired {
            return Err(Refusal::UnknownRoot);
        }
        if !self.history.is_complete() {
            return Err(Refusal::HistoryIncomplete);
        }
        self.require_open(root_event_id)?;
        self.sink
            .splice(index, delete, insert)
            .map_err(|_| Refusal::Malformed)
    }

    fn require_open(&self, root_id: &str) -> Result<&Root, Refusal> {
        let root = self.root_for(root_id).ok_or(Refusal::UnknownRoot)?;
        match root.state {
            RootState::Open => Ok(root),
            RootState::Conflicted => Err(Refusal::Conflicted),
            RootState::Redacted => Err(Refusal::Redacted),
            RootState::HistoryIncomplete => Err(Refusal::HistoryIncomplete),
        }
    }

    fn ingest(&mut self, event: &IncomingEvent<'_>) -> Delivery {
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
        if event.event_id != self.root_id {
            return Delivery::Rejected(Refusal::UnknownRoot);
        }
        if let Some(root) = &self.root {
            return if root.state == RootState::Redacted {
                Delivery::Unavailable(Refusal::Redacted)
            } else {
                Delivery::Duplicate
            };
        }
        if self.seen.len() >= MAX_SEEN_EVENTS {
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
        if self.sink.open_root(doc_uuid, &init, &actor).is_err() {
            return Delivery::Rejected(Refusal::Malformed);
        }
        self.root = Some(Root::open(doc_uuid.to_owned()));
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
        let root = match self.require_open(root_id) {
            Ok(root) => root,
            Err(Refusal::UnknownRoot) => return Delivery::Rejected(Refusal::UnknownRoot),
            Err(refusal) => return Delivery::Unavailable(refusal),
        };
        if root.doc_uuid.as_deref() != Some(doc_uuid) {
            return Delivery::Rejected(Refusal::DocUuidMismatch);
        }
        let actor = match derive_actor(&self.room_id, doc_uuid, event.sender, nonce) {
            Ok(actor) => actor,
            Err(refusal) => return Delivery::Rejected(refusal),
        };
        if !root.claimed_actors.contains(&actor) && root.claimed_actors.len() >= MAX_CLAIMED_ACTORS {
            return Delivery::Rejected(Refusal::LimitExceeded);
        }
        if self.seen.len() >= MAX_SEEN_EVENTS {
            return Delivery::Rejected(Refusal::LimitExceeded);
        }
        let (outcome, conflict) = match self.sink.apply_changes(&payloads, &actor) {
            Ok(outcome) => outcome,
            Err(_) => return Delivery::Rejected(Refusal::Malformed),
        };
        self.remember(event.event_id);
        match outcome {
            ApplyOutcome::Conflicted => {
                let root = self.root.as_mut().expect("open root");
                root.state = RootState::Conflicted;
                root.tombstone = conflict;
                root.claimed_actors.clear();
                self.sink.invalidate();
                Delivery::Conflicted
            }
            ApplyOutcome::Applied | ApplyOutcome::Unresolved => {
                self.root
                    .as_mut()
                    .expect("open root")
                    .claimed_actors
                    .insert(actor);
                self.changes.insert(event.event_id.to_owned());
                Delivery::Accepted(Accepted::Change(outcome))
            }
            ApplyOutcome::Duplicate => {
                self.changes.insert(event.event_id.to_owned());
                Delivery::Duplicate
            }
        }
    }

    fn version(&mut self, event: &IncomingEvent<'_>) -> Delivery {
        let Some(root_id) = related_root(event.content) else {
            return Delivery::Rejected(Refusal::Malformed);
        };
        match self.require_open(root_id) {
            Ok(_) => {}
            Err(Refusal::UnknownRoot) => return Delivery::Rejected(Refusal::UnknownRoot),
            Err(refusal) => return Delivery::Unavailable(refusal),
        }
        if self.seen.len() >= MAX_SEEN_EVENTS {
            return Delivery::Rejected(Refusal::LimitExceeded);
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
        if self
            .sink
            .save_version(
                event.event_id,
                label,
                event.sender,
                event.origin_server_ts_ms,
                &heights,
            )
            .is_err()
        {
            return Delivery::Rejected(Refusal::Malformed);
        }
        self.remember(event.event_id);
        Delivery::Accepted(Accepted::Version)
    }

    fn redact(&mut self, event: &IncomingEvent<'_>) -> Delivery {
        if self.redacted.contains(event.event_id) {
            return Delivery::Duplicate;
        }
        if self.redacted.len() >= MAX_SEEN_EVENTS
            && event.event_id != self.root_id
            && !self.seen.contains(event.event_id)
        {
            return Delivery::Rejected(Refusal::LimitExceeded);
        }
        if event.event_id == self.root_id {
            if let Some(root) = &mut self.root {
                if root.state != RootState::Open && root.state != RootState::HistoryIncomplete {
                    return Delivery::Unavailable(Refusal::Conflicted);
                }
                self.sink.invalidate();
            }
            self.root = Some(Root::redacted());
        } else if event.event_type == ProductEventKind::Document.event_type() {
            return Delivery::Rejected(Refusal::UnknownRoot);
        } else if self.changes.contains(event.event_id) {
            self.mark_incomplete();
        }
        self.redacted.insert(event.event_id.to_owned());
        Delivery::Accepted(Accepted::Redacted)
    }

    fn mark_incomplete(&mut self) {
        self.history = history::Coverage::Incomplete(history::Stop::Unavailable);
        if let Some(root) = &mut self.root {
            if root.state == RootState::Open {
                root.state = RootState::HistoryIncomplete;
                root.claimed_actors.clear();
                self.sink.invalidate();
            }
        }
    }

    fn remember(&mut self, event_id: &str) -> bool {
        if self.seen.len() >= MAX_SEEN_EVENTS {
            return false;
        }
        self.seen.insert(event_id.to_owned());
        true
    }
}

/// The identity captured before starting an SDK subscription or fetch.
struct ScopeIdentity {
    root_id: OwnedEventId,
}

struct ActiveScope<S> {
    identity: Arc<ScopeIdentity>,
    reducer: DocumentEventReducer<S>,
    watch: Option<tokio::task::AbortHandle>,
}

impl<S> Drop for ActiveScope<S> {
    fn drop(&mut self) {
        if let Some(watch) = &self.watch {
            watch.abort();
        }
    }
}

pub(crate) struct DocumentEvents<S>(Arc<Mutex<Option<ActiveScope<S>>>>);

impl<S> Clone for DocumentEvents<S> {
    fn clone(&self) -> Self {
        Self(self.0.clone())
    }
}

impl<S> Default for DocumentEvents<S> {
    fn default() -> Self {
        Self(Arc::new(Mutex::new(None)))
    }
}

pub(crate) struct DocumentInput<S> {
    active: Weak<Mutex<Option<ActiveScope<S>>>>,
    identity: Arc<ScopeIdentity>,
    generation: u64,
}

impl<S> Clone for DocumentInput<S> {
    fn clone(&self) -> Self {
        Self {
            active: self.active.clone(),
            identity: self.identity.clone(),
            generation: self.generation,
        }
    }
}

#[derive(Clone, Copy)]
pub(crate) enum SdkSource<'a> {
    Live,
    Fetched(&'a EventId),
    LateDecrypt,
}

impl<S: DocumentSink> DocumentEvents<S> {
    pub(crate) fn activate(
        &self,
        room: &Room,
        root_id: OwnedEventId,
        generation: u64,
        sink: S,
    ) -> DocumentInput<S> {
        let identity = Arc::new(ScopeIdentity { root_id });
        let replacement = ActiveScope {
            identity: identity.clone(),
            reducer: DocumentEventReducer::new(
                sink,
                room.own_user_id().as_str(),
                room.room_id().as_str(),
                generation,
                identity.root_id.as_str(),
            ),
            watch: None,
        };
        let previous = self
            .0
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .replace(replacement);
        drop(previous);
        DocumentInput {
            active: Arc::downgrade(&self.0),
            identity,
            generation,
        }
    }

    pub(crate) fn clear(&self) {
        let previous = self.0.lock().unwrap_or_else(|e| e.into_inner()).take();
        drop(previous);
    }
}

impl<S: DocumentSink> DocumentInput<S> {
    fn with_scope<T>(&self, f: impl FnOnce(&mut ActiveScope<S>) -> T) -> Option<T> {
        let active = self.active.upgrade()?;
        let mut active = active.lock().ok()?;
        let scope = active.as_mut()?;
        if !Arc::ptr_eq(&self.identity, &scope.identity)
            || scope.reducer.generation() != self.generation
        {
            return None;
        }
        Some(f(scope))
    }

    pub(crate) fn admit(
        &self,
        room: &Room,
        source: SdkSource<'_>,
        event: &TimelineEvent,
    ) -> Delivery {
        self.with_scope(|scope| {
            let reducer = &mut scope.reducer;
            if room.own_user_id().as_str() != reducer.account_id()
                || room.room_id().as_str() != reducer.room_id
            {
                return Delivery::StaleGeneration;
            }
            let raw = event.raw();
            if raw
                .get_field::<matrix_sdk::ruma::OwnedRoomId>("room_id")
                .ok()
                .flatten()
                .is_some_and(|id| id.as_str() != room.room_id().as_str())
            {
                return Delivery::Rejected(Refusal::WrongRoom);
            }
            let (Some(id), Some(sender)) = (event.event_id(), event.sender()) else {
                return Delivery::Rejected(Refusal::Malformed);
            };
            if matches!(source, SdkSource::Fetched(expected) if expected.as_str() != id.as_str()) {
                return Delivery::StaleGeneration;
            }
            let Some(event_type) = raw.get_field::<String>("type").ok().flatten() else {
                return Delivery::Rejected(Refusal::Malformed);
            };
            if raw.get_field::<Value>("state_key").ok().flatten().is_some() {
                return Delivery::Rejected(Refusal::StateEvent);
            }
            let redacted = crate::timeline::is_redacted(raw);
            if !is_document_delivery(&event_type, redacted) {
                return Delivery::Rejected(Refusal::UnknownEventType);
            }
            if event.encryption_info().is_some_and(|info| {
                use matrix_sdk::deserialized_responses::{VerificationLevel, VerificationState};
                info.sender != sender
                    || matches!(
                        info.verification_state,
                        VerificationState::Unverified(VerificationLevel::MismatchedSender)
                    )
            }) {
                return Delivery::Rejected(Refusal::Malformed);
            }
            if event_type == "m.room.encrypted"
                && redacted
                && id.as_str() != reducer.root_id
                && !reducer.seen.contains(id.as_str())
            {
                return Delivery::Rejected(Refusal::UnknownEventType);
            }
            let Some(content) = raw.get_field::<Value>("content").ok().flatten() else {
                return Delivery::Rejected(Refusal::Malformed);
            };
            let encryption = room.encryption_state();
            reducer.ingest(&IncomingEvent {
                event_id: id.as_str(),
                event_type: &event_type,
                sender: sender.as_str(),
                room_id: room.room_id().as_str(),
                room_encrypted: encryption.is_encrypted() || encryption.is_unknown(),
                event_encrypted: event.encryption_info().is_some(),
                redacted,
                origin_server_ts_ms: raw
                    .get_field::<u64>("origin_server_ts")
                    .ok()
                    .flatten()
                    .and_then(|value| i64::try_from(value).ok()),
                content: &content,
                #[cfg(test)]
                path: match source {
                    SdkSource::Live => DeliveryPath::Live,
                    SdkSource::Fetched(_) => DeliveryPath::Fetched,
                    SdkSource::LateDecrypt => DeliveryPath::LateDecrypt,
                },
            })
        })
        .unwrap_or(Delivery::StaleGeneration)
    }

    pub(crate) fn attach(&self, watch: tokio::task::AbortHandle) {
        if self
            .with_scope(|scope| scope.watch = Some(watch.clone()))
            .is_none()
        {
            watch.abort();
        }
    }
}

fn is_document_delivery(event_type: &str, redacted: bool) -> bool {
    matches!(
        ProductEventKind::from_event_type(event_type),
        Ok(ProductEventKind::Document
            | ProductEventKind::DocumentChange
            | ProductEventKind::DocumentVersion)
    ) || (redacted && event_type == "m.room.encrypted")
}

impl<S: DocumentSink + Send + 'static> DocumentInput<S> {
    async fn admit_cached_event(
        &self,
        room: &Room,
        cache: &RoomEventCache,
        id: OwnedEventId,
        redaction_only: bool,
    ) {
        if redaction_only
            && !self.with_scope(|scope| {
                id.as_str() == scope.reducer.root_id || scope.reducer.seen.contains(id.as_str())
            }).unwrap_or(false)
        {
            return;
        }
        let Ok(Some(event)) = cache.find_event(&id).await else { return };
        if !event.event_id().is_some_and(|event_id| event_id.as_str() == id.as_str())
            || (redaction_only && !crate::timeline::is_redacted(event.raw()))
        {
            return;
        }
        let input = self.clone();
        let room = room.clone();
        let _ = tokio::task::spawn_blocking(move || {
            let source = if redaction_only { SdkSource::Live } else { SdkSource::LateDecrypt };
            input.admit(&room, source, &event);
        }).await;
    }

    pub(crate) async fn watch_room(self, room: Room) {
        let client = room.client();
        if client.event_cache().subscribe().is_err() {
            return;
        }
        let Ok((cache, _handles)) = room.event_cache().await else {
            return;
        };
        let Ok((_, mut updates)) = cache.subscribe().await else {
            return;
        };
        let mut redecryption = Box::pin(client.event_cache().subscribe_to_decryption_reports());
        let _ = room.request_encryption_state().await;
        let root = self.identity.root_id.clone();
        if let Ok(event) = room.load_or_fetch_event(&root, None).await {
            let input = self.clone();
            let room = room.clone();
            let _ = tokio::task::spawn_blocking(move || {
                input.admit(&room, SdkSource::Fetched(&root), &event)
            })
            .await;
        }
        loop {
            let update = tokio::select! {
                update = updates.recv() => match update {
                    Ok(RoomEventCacheUpdate::UpdateTimelineEvents(update)) => update,
                    Ok(_) => continue,
                    Err(_) => {
                        let _ = tokio::task::spawn_blocking(move || {
                            self.with_scope(|scope| scope.reducer.mark_incomplete());
                        }).await;
                        return;
                    }
                },
                report = redecryption.next() => {
                    match report {
                        Some(Ok(RedecryptorReport::ResolvedUtds { room_id, events })) if room_id.as_str() == room.room_id().as_str() => {
                            for id in events {
                                self.admit_cached_event(&room, &cache, id, false).await;
                            }
                        }
                        Some(Err(_)) | None => {
                            let _ = tokio::task::spawn_blocking(move || {
                                self.with_scope(|scope| scope.reducer.mark_incomplete());
                            }).await;
                            return;
                        }
                        _ => {}
                    }
                    continue;
                }
            };
            for diff in update.diffs {
                let late = matches!(
                    (&update.origin, &diff),
                    (EventsOrigin::Cache, VectorDiff::Set { .. })
                );
                let source = if late {
                    SdkSource::LateDecrypt
                } else {
                    SdkSource::Live
                };
                let values: Vec<_> = match diff {
                    VectorDiff::Append { values } | VectorDiff::Reset { values } => {
                        values.into_iter().collect()
                    }
                    VectorDiff::PushFront { value }
                    | VectorDiff::PushBack { value }
                    | VectorDiff::Insert { value, .. }
                    | VectorDiff::Set { value, .. } => vec![value],
                    _ => continue,
                };
                let mut redactions = HashSet::new();
                for event in &values {
                    let raw = event.raw();
                    if raw.get_field::<String>("type").ok().flatten().as_deref() == Some("m.room.redaction") {
                        // Both room-version layouts are lookup hints; only the SDK-redacted target is admitted.
                        if let Some(id) = raw.get_field::<String>("redacts").ok().flatten().and_then(|id| EventId::parse(id).ok()) {
                            redactions.insert(id);
                        }
                        if let Some(id) = raw.get_field::<Value>("content").ok().flatten()
                            .and_then(|content| content.get("redacts").and_then(Value::as_str).and_then(|id| EventId::parse(id).ok())) {
                            redactions.insert(id);
                        }
                    }
                }
                let input = self.clone();
                let delivery_room = room.clone();
                let _ = tokio::task::spawn_blocking(move || {
                    for event in values {
                        let raw = event.raw();
                        let is_document = raw
                            .get_field::<String>("type")
                            .ok()
                            .flatten()
                            .is_some_and(|ty| {
                                is_document_delivery(&ty, crate::timeline::is_redacted(raw))
                            });
                        if is_document {
                            input.admit(&delivery_room, source, &event);
                        }
                    }
                })
                .await;
                for id in redactions {
                    self.admit_cached_event(&room, &cache, id, true).await;
                }
            }
        }
    }
}

pub(crate) struct WorkerSink {
    worker: Option<DocumentWorker>,
    account_id: String,
    room_id: String,
    actor_nonce: String,
    versions: VersionRegistry,
}

impl WorkerSink {
    pub(crate) fn new(worker: DocumentWorker, room: &Room, actor_nonce: String) -> Self {
        Self {
            worker: Some(worker),
            account_id: room.own_user_id().to_string(),
            room_id: room.room_id().to_string(),
            actor_nonce,
            versions: VersionRegistry::default(),
        }
    }

    fn worker(&mut self) -> Result<&mut DocumentWorker, WorkerError> {
        self.worker.as_mut().ok_or(WorkerError::NoDocument)
    }
}

impl DocumentInput<WorkerSink> {
    pub(crate) fn current_text(&self) -> Option<String> {
        self.with_scope(|scope| {
            if !scope.reducer.history.is_complete() {
                return None;
            }
            scope
                .reducer
                .require_open(self.identity.root_id.as_str())
                .ok()?;
            let worker = scope.reducer.sink.worker().ok()?;
            let heads = worker.view_heads().ok()?.heads;
            worker.restore_text(&heads).ok()
        })
        .flatten()
    }

    pub(crate) fn version_text(&self, version_id: &EventId) -> Option<String> {
        self.with_scope(|scope| {
            if !scope.reducer.history.is_complete() {
                return None;
            }
            scope
                .reducer
                .require_open(self.identity.root_id.as_str())
                .ok()?;
            if scope.reducer.redacted.contains(version_id.as_str()) {
                return None;
            }
            let sink = &mut scope.reducer.sink;
            let heads = sink.versions.get(version_id.as_str())?.heads.clone();
            sink.worker().ok()?.restore_text(&heads).ok()
        })
        .flatten()
    }
}

impl DocumentEvents<WorkerSink> {
    fn with_active<T>(
        &self,
        room_id: &str,
        root_id: &EventId,
        f: impl FnOnce(&mut DocumentEventReducer<WorkerSink>) -> T,
    ) -> Option<T> {
        let mut active = self.0.lock().ok()?;
        let scope = active.as_mut()?;
        if scope.identity.root_id.as_str() != root_id.as_str()
            || scope.reducer.room_id != room_id
            || scope.reducer.is_retired()
        {
            return None;
        }
        Some(f(&mut scope.reducer))
    }

    // `None` when no document with this identity is active and open; the
    // caller must not treat that as an authoritative empty snapshot.
    pub(crate) fn named_versions_for(
        &self,
        room_id: &str,
        root_id: &EventId,
    ) -> Option<Vec<NamedVersion>> {
        self.with_active(room_id, root_id, |reducer| {
            if reducer.require_open(root_id.as_str()).is_err() {
                return None;
            }
            Some(
                reducer
                    .sink
                    .versions
                    .list()
                    .iter()
                    .filter(|version| !reducer.redacted.contains(version.event_id.as_str()))
                    .cloned()
                    .collect(),
            )
        })
        .flatten()
    }

    pub(crate) fn named_version_text(
        &self,
        room_id: &str,
        root_id: &EventId,
        version_id: &EventId,
    ) -> Result<String, VersionRefusal> {
        self.with_active(room_id, root_id, |reducer| {
            reducer
                .require_open(root_id.as_str())
                .map_err(|_| VersionRefusal::Unavailable)?;
            if reducer.redacted.contains(version_id.as_str()) {
                return Err(VersionRefusal::UnknownVersion);
            }
            let sink = &mut reducer.sink;
            let mut worker = sink.worker.take().ok_or(VersionRefusal::Unavailable)?;
            let resolved = sink.versions.resolve_text(version_id.as_str(), &mut |heads| {
                worker
                    .restore_text(heads)
                    .map_err(|_| VersionRefusal::UnknownHead)
            });
            sink.worker = Some(worker);
            resolved
        })
        .ok_or(VersionRefusal::Unavailable)?
    }
}

impl DocumentSink for WorkerSink {
    type Error = WorkerError;

    fn open_root(
        &mut self,
        doc_uuid: &str,
        init: &[u8],
        init_actor: &ActorId,
    ) -> Result<(), WorkerError> {
        let local = derive_actor(&self.room_id, doc_uuid, &self.account_id, &self.actor_nonce)
            .map_err(|_| WorkerError::BadHeader)?;
        self.worker()?.open_init(init, init_actor, &local)
    }

    fn apply_changes(
        &mut self,
        changes: &[Vec<u8>],
        actor: &ActorId,
    ) -> Result<(ApplyOutcome, Option<ConflictTombstone>), WorkerError> {
        let result = self.worker()?.apply_changes(changes, actor)?;
        Ok((result.outcome, result.conflict))
    }

    fn pending_changes(&mut self) -> Result<usize, WorkerError> {
        self.worker()
            .and_then(|worker| worker.view_heads())
            .map(|heads| heads.pending_changes)
    }

    fn save_version(
        &mut self,
        event_id: &str,
        label: &str,
        sender: &str,
        origin_server_ts_ms: Option<i64>,
        heads: &[ChangeHash],
    ) -> Result<(), WorkerError> {
        let mut worker = self.worker.take().ok_or(WorkerError::NoDocument)?;
        let saved = match worker.restore_text(heads) {
            Ok(_) => self
                .versions
                .save(event_id, label, sender, origin_server_ts_ms, heads, &|_| Ok(()))
                .map(|_| ())
                .map_err(|_| WorkerError::BadHeader),
            Err(error) => Err(error),
        };
        self.worker = Some(worker);
        saved
    }

    fn splice(
        &mut self,
        index: usize,
        delete: usize,
        insert: &str,
    ) -> Result<Option<Vec<u8>>, WorkerError> {
        self.worker()?.splice_utf16(index, delete, insert)
    }

    fn invalidate(&mut self) {
        self.versions.clear();
        self.worker.take();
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
    use std::sync::atomic::{AtomicUsize, Ordering};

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
            origin_server_ts_ms: None,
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
        submissions: usize,
        version_views: HashMap<String, String>,
    }

    impl DocumentSink for TestSink {
        type Error = ();

        fn open_root(
            &mut self,
            _doc_uuid: &str,
            init: &[u8],
            init_actor: &ActorId,
        ) -> Result<(), ()> {
            self.opens += 1;
            let engine = DocumentEngine::open(init, init_actor, actor("ff")).map_err(|_| ())?;
            self.engine = Some(engine);
            Ok(())
        }

        fn apply_changes(
            &mut self,
            changes: &[Vec<u8>],
            authenticated_actor: &ActorId,
        ) -> Result<(ApplyOutcome, Option<ConflictTombstone>), ()> {
            self.applies += 1;
            let engine = self.engine.as_mut().ok_or(())?;
            let outcome = match engine.ingest_batch(changes.iter().map(Vec::as_slice), authenticated_actor) {
                IngestOutcome::Applied { .. } => ApplyOutcome::Applied,
                IngestOutcome::Duplicate => ApplyOutcome::Duplicate,
                IngestOutcome::Unresolved { .. } => ApplyOutcome::Unresolved,
                IngestOutcome::Conflicted => ApplyOutcome::Conflicted,
                IngestOutcome::Rejected(_) => return Err(()),
            };
            Ok((outcome, engine.conflict().cloned()))
        }

        fn save_version(
            &mut self,
            event_id: &str,
            _label: &str,
            _sender: &str,
            _origin_server_ts_ms: Option<i64>,
            heads: &[ChangeHash],
        ) -> Result<(), ()> {
            self.versions += 1;
            let engine = self.engine.as_mut().ok_or(())?;
            let known: HashSet<ChangeHash> = engine
                .changes()
                .into_iter()
                .filter_map(|bytes| automerge::Change::from_bytes(bytes).ok())
                .map(|change| change.hash())
                .collect();
            if heads.iter().all(|head| known.contains(head)) {
                self.version_views
                    .insert(event_id.to_owned(), engine.text_at(heads).map_err(|_| ())?);
                Ok(())
            } else {
                Err(())
            }
        }

        fn splice(
            &mut self,
            index: usize,
            delete: usize,
            insert: &str,
        ) -> Result<Option<Vec<u8>>, ()> {
            self.submissions += 1;
            self.engine
                .as_mut()
                .ok_or(())?
                .splice_utf16(index, delete, insert)
                .map(|change| change.map(|change| change.bytes))
                .map_err(|_| ())
        }

        fn invalidate(&mut self) {
            self.invalidations += 1;
            self.version_views.clear();
        }
    }

    struct ProbeSink {
        opens: Arc<AtomicUsize>,
        applies: Arc<AtomicUsize>,
    }

    impl DocumentSink for ProbeSink {
        type Error = ();

        fn open_root(
            &mut self,
            _doc_uuid: &str,
            _init: &[u8],
            _init_actor: &ActorId,
        ) -> Result<(), ()> {
            self.opens.fetch_add(1, Ordering::SeqCst);
            Err(())
        }

        fn apply_changes(
            &mut self,
            _changes: &[Vec<u8>],
            _authenticated_actor: &ActorId,
        ) -> Result<(ApplyOutcome, Option<ConflictTombstone>), ()> {
            self.applies.fetch_add(1, Ordering::SeqCst);
            Err(())
        }

        fn save_version(
            &mut self,
            _event_id: &str,
            _label: &str,
            _sender: &str,
            _origin_server_ts_ms: Option<i64>,
            _heads: &[ChangeHash],
        ) -> Result<(), ()> {
            Ok(())
        }

        fn splice(
            &mut self,
            _index: usize,
            _delete: usize,
            _insert: &str,
        ) -> Result<Option<Vec<u8>>, ()> {
            Ok(None)
        }

        fn invalidate(&mut self) {}
    }

    fn reducer() -> DocumentEventReducer<TestSink> {
        let mut reducer =
            DocumentEventReducer::new(TestSink::default(), "@me:localhost", ROOM, 7, ROOT_ID);
        reducer.history = super::history::Coverage::Complete;
        reducer
    }

    fn current_text(reducer: &DocumentEventReducer<TestSink>) -> Option<String> {
        reducer
            .sink()
            .engine
            .as_ref()
            .filter(|_| reducer.editable(ROOT_ID))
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

    fn conflicted_after(order: bool, pair: &(Vec<u8>, Vec<u8>)) -> (DocumentEventReducer<TestSink>, ConflictTombstone) {
        let mut reducer = reducer();
        let (root, _creator, _init) = root_payload();
        let root_event = event(ROOT_ID, DOCUMENT, ALICE, &root);
        assert_eq!(
            reducer.ingest(&root_event),
            Delivery::Accepted(Accepted::Root)
        );

        let (left, right) = pair.clone();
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
        let heads = reducer.sink().engine.as_ref().unwrap().heads().unwrap();
        let version = version_content("First delivery", ROOT_ID, &heads);
        assert_eq!(
            reducer.ingest(&event("$version:localhost", VERSION, BOB, &version)),
            Delivery::Accepted(Accepted::Version)
        );
        assert!(!reducer.sink().version_views["$version:localhost"].is_empty());
        assert_eq!(
            reducer.ingest(&event(second_id, CHANGE, BOB, &second_content)),
            Delivery::Conflicted
        );
        assert_eq!(
            reducer.submit(ROOT_ID, 0, 0, "blocked"),
            Err(Refusal::Conflicted)
        );
        for (id, body) in [(first_id, &first_content), (second_id, &second_content)] {
            assert_eq!(
                reducer.ingest(&event(id, CHANGE, BOB, body)),
                Delivery::Duplicate
            );
            assert!(current_text(&reducer).is_none());
            assert!(reducer.sink().version_views.is_empty());
            assert_eq!(reducer.sink().submissions, 0);
        }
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
        let pair = conflicting_pair();
        let (left, left_tombstone) = conflicted_after(true, &pair);
        let (right, right_tombstone) = conflicted_after(false, &pair);
        assert_eq!(left_tombstone, right_tombstone);
        let mut hashes = [pair.0, pair.1].map(|bytes| automerge::Change::from_bytes(bytes).unwrap().hash());
        hashes.sort_unstable();
        assert_eq!(left_tombstone.hashes, hashes);
        assert_eq!(left_tombstone.sequence, 1);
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
        let pair = conflicting_pair();
        let (_, first) = conflicted_after(true, &pair);
        let (_, second) = conflicted_after(false, &pair);
        assert_eq!(first.hashes, second.hashes);
        assert_eq!(first.sequence, second.sequence);
        assert_eq!(first.actor, second.actor);
    }

    #[test]
    fn document_events_conflict_records_sequence_not_last_actor_event() {
        let mut reducer = reducer();
        let (_, creator, init) = open_root(&mut reducer);
        let author = derive_actor(ROOM, DOC_UUID, BOB, BOB_NONCE).unwrap();
        let mut left = DocumentEngine::open(&init, &creator, author.clone()).unwrap();
        let mut right = DocumentEngine::open(&init, &creator, author.clone()).unwrap();
        let first = left.splice_utf16(0, 0, "left").unwrap().unwrap();
        let later = left.splice_utf16(4, 0, "later").unwrap().unwrap();
        let competing = right.splice_utf16(0, 0, "right").unwrap().unwrap();
        let mut hashes = [first.hash, competing.hash];
        hashes.sort_unstable();
        for (id, bytes) in [("$first:localhost", first.bytes), ("$later:localhost", later.bytes)] {
            let content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[bytes]);
            assert_eq!(reducer.ingest(&event(id, CHANGE, BOB, &content)),
                Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied)));
        }
        let content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[competing.bytes]);
        assert_eq!(reducer.ingest(&event("$competing:localhost", CHANGE, BOB, &content)), Delivery::Conflicted);
        assert_eq!(reducer.conflict(ROOT_ID), Some(&ConflictTombstone { actor: author, sequence: 1, hashes }));
        assert!(!reducer.editable(ROOT_ID));
    }

    #[test]
    fn document_events_late_echo_cannot_restore_a_winner() {
        let pair = conflicting_pair();
        let (mut reducer, _tombstone) = conflicted_after(true, &pair);
        let (content, _creator, _init) = root_payload();
        let root_event = event(ROOT_ID, DOCUMENT, ALICE, &content);
        let _ = reducer.ingest(&root_event);
        let (left, right) = pair;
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
    fn document_events_redacted_duplicate_change_invalidates_at_capacity() {
        let mut reducer = reducer();
        let (_, creator, init) = open_root(&mut reducer);
        let change = bob_change(&init, &creator, "hello");
        let content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[change]);
        assert_eq!(reducer.ingest(&event("$first:localhost", CHANGE, BOB, &content)),
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied)));
        assert_eq!(reducer.ingest(&event("$echo:localhost", CHANGE, BOB, &content)), Delivery::Duplicate);
        reducer.redacted.extend((0..MAX_SEEN_EVENTS).map(|i| format!("$unrelated{i}:localhost")));
        let empty = json!({});
        let mut redaction = event("$echo:localhost", CHANGE, BOB, &empty);
        redaction.redacted = true;
        assert_eq!(reducer.ingest(&redaction), Delivery::Accepted(Accepted::Redacted));
        assert_eq!(reducer.root_state(ROOT_ID), Some(RootState::HistoryIncomplete));
        assert_eq!(reducer.sink().invalidations, 1);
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

    #[tokio::test]
    async fn document_events_redacted_version_cannot_be_restored_by_a_worker() {
        use matrix_sdk::test_utils::mocks::MatrixMockServer;

        for encrypted in [false, true] {
            let server = MatrixMockServer::new().await;
            if encrypted {
                server
                    .mock_room_state_encryption()
                    .encrypted()
                    .mount()
                    .await;
            } else {
                server.mock_room_state_encryption().plain().mount().await;
            }
            let client = server.client_builder().build().await;
            let room_id = RoomId::parse(ROOM).unwrap();
            let room = server.sync_joined_room(&client, &room_id).await;
            assert_eq!(
                room.latest_encryption_state().await.unwrap().is_encrypted(),
                encrypted
            );

            let worker = crate::document::worker::in_memory(7);
            let sink = WorkerSink::new(worker, &room, ROOT_NONCE.to_owned());
            let scopes = DocumentEvents::default();
            let root_id = EventId::parse(ROOT_ID).unwrap();
            let input = scopes.activate(&room, root_id, 7, sink);
            input.with_scope(|scope| scope.reducer.history = super::history::Coverage::Complete);
            let (root, creator, init) = root_payload();
            assert_eq!(
                input.admit(
                    &room,
                    SdkSource::Live,
                    &sdk_event(ROOT_ID, DOCUMENT, ALICE, &root, encrypted),
                ),
                Delivery::Accepted(Accepted::Root)
            );

            let author = derive_actor(ROOM, DOC_UUID, BOB, BOB_NONCE).unwrap();
            let mut writer = DocumentEngine::open(&init, &creator, author).unwrap();
            let first = writer.splice_utf16(0, 0, "hello").unwrap().unwrap();
            let later = writer.splice_utf16(5, 0, " later").unwrap().unwrap();
            let first_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[first.bytes]);
            assert_eq!(
                input.admit(
                    &room,
                    SdkSource::Live,
                    &sdk_event("$first:localhost", CHANGE, BOB, &first_content, encrypted),
                ),
                Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
            );
            assert_eq!(input.current_text().as_deref(), Some("hello"));

            let version_id = "$version:localhost";
            let heads = input
                .with_scope(|scope| {
                    scope
                        .reducer
                        .sink
                        .worker()
                        .ok()?
                        .view_heads()
                        .ok()
                        .map(|view| view.heads)
                })
                .flatten()
                .expect("version heads");
            let version = version_content("Named", ROOT_ID, &heads);
            assert_eq!(
                input.admit(
                    &room,
                    SdkSource::Live,
                    &sdk_event(version_id, VERSION, BOB, &version, encrypted),
                ),
                Delivery::Accepted(Accepted::Version)
            );
            let version_event_id = EventId::parse(version_id).unwrap();
            assert_eq!(input.version_text(&version_event_id).as_deref(), Some("hello"));

            let later_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[later.bytes]);
            assert_eq!(
                input.admit(
                    &room,
                    SdkSource::Live,
                    &sdk_event("$later:localhost", CHANGE, BOB, &later_content, encrypted),
                ),
                Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
            );
            assert_eq!(input.current_text().as_deref(), Some("hello later"));
            assert_eq!(input.version_text(&version_event_id).as_deref(), Some("hello"));

            input.with_scope(|scope| {
                scope
                    .reducer
                    .redacted
                    .extend((0..MAX_SEEN_EVENTS).map(|i| format!("$unrelated{i}:localhost")));
            });

            let redacted_type = if encrypted { "m.room.encrypted" } else { VERSION };
            let redacted = sdk_redacted_event(version_id, redacted_type, BOB);
            assert_eq!(
                input.admit(&room, SdkSource::Live, &redacted),
                Delivery::Accepted(Accepted::Redacted)
            );
            assert!(input.version_text(&version_event_id).is_none());
            assert_eq!(input.current_text().as_deref(), Some("hello later"));

            assert_eq!(
                input.admit(&room, SdkSource::Live, &redacted),
                Delivery::Duplicate
            );
            let original = sdk_event(version_id, VERSION, BOB, &version, encrypted);
            assert_eq!(
                input.admit(&room, SdkSource::Live, &original),
                Delivery::Unavailable(Refusal::Redacted)
            );
            assert!(input.version_text(&version_event_id).is_none());
            assert_eq!(input.current_text().as_deref(), Some("hello later"));
        }
    }

    #[tokio::test]
    async fn document_versions_snapshot_carries_sdk_provenance_and_honours_redaction() {
        use matrix_sdk::test_utils::mocks::MatrixMockServer;

        for encrypted in [false, true] {
            let server = MatrixMockServer::new().await;
            if encrypted {
                server
                    .mock_room_state_encryption()
                    .encrypted()
                    .mount()
                    .await;
            } else {
                server.mock_room_state_encryption().plain().mount().await;
            }
            let client = server.client_builder().build().await;
            let room_id = RoomId::parse(ROOM).unwrap();
            let room = server.sync_joined_room(&client, &room_id).await;
            assert_eq!(
                room.latest_encryption_state().await.unwrap().is_encrypted(),
                encrypted
            );

            let worker = crate::document::worker::in_memory(7);
            let sink = WorkerSink::new(worker, &room, ROOT_NONCE.to_owned());
            let scopes = DocumentEvents::default();
            let root_id = EventId::parse(ROOT_ID).unwrap();
            let input = scopes.activate(&room, root_id.clone(), 7, sink);
            input.with_scope(|scope| scope.reducer.history = super::history::Coverage::Complete);
            let (root, creator, init) = root_payload();
            assert_eq!(
                input.admit(
                    &room,
                    SdkSource::Live,
                    &sdk_event(ROOT_ID, DOCUMENT, ALICE, &root, encrypted),
                ),
                Delivery::Accepted(Accepted::Root)
            );

            let author = derive_actor(ROOM, DOC_UUID, BOB, BOB_NONCE).unwrap();
            let mut writer = DocumentEngine::open(&init, &creator, author).unwrap();
            let first = writer.splice_utf16(0, 0, "hello").unwrap().unwrap();
            let later = writer.splice_utf16(5, 0, " later").unwrap().unwrap();
            let first_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[first.bytes]);
            assert_eq!(
                input.admit(
                    &room,
                    SdkSource::Live,
                    &sdk_event("$first:localhost", CHANGE, BOB, &first_content, encrypted),
                ),
                Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
            );
            let heads = input
                .with_scope(|scope| {
                    scope
                        .reducer
                        .sink
                        .worker()
                        .ok()?
                        .view_heads()
                        .ok()
                        .map(|view| view.heads)
                })
                .flatten()
                .expect("version heads");
            let version_id = "$version:localhost";
            let version_event_id = EventId::parse(version_id).unwrap();
            let version = version_content("Named", ROOT_ID, &heads);
            const VERSION_TS: u64 = 1_700_000_000_123;
            assert_eq!(
                input.admit(
                    &room,
                    SdkSource::Live,
                    &sdk_event_at(version_id, VERSION, BOB, &version, encrypted, VERSION_TS),
                ),
                Delivery::Accepted(Accepted::Version)
            );

            let snapshot = scopes.named_versions_for(ROOM, &root_id).expect("authoritative snapshot");
            assert_eq!(snapshot.len(), 1);
            assert_eq!(snapshot[0].event_id, version_id);
            assert_eq!(snapshot[0].label, "Named");
            assert_eq!(snapshot[0].sender, BOB);
            assert_eq!(
                snapshot[0].origin_server_ts_ms,
                Some(i64::try_from(VERSION_TS).unwrap())
            );
            assert_eq!(snapshot[0].heads, heads);
            assert_eq!(
                scopes.named_version_text(ROOM, &root_id, &version_event_id),
                Ok("hello".to_owned())
            );
            assert!(scopes.named_versions_for("!other:localhost", &root_id).is_none());
            let foreign_root = EventId::parse("$foreign:localhost").unwrap();
            assert!(scopes.named_versions_for(ROOM, &foreign_root).is_none());
            assert_eq!(
                scopes.named_version_text("!other:localhost", &root_id, &version_event_id),
                Err(VersionRefusal::Unavailable)
            );
            assert_eq!(
                scopes.named_version_text(ROOM, &foreign_root, &version_event_id),
                Err(VersionRefusal::Unavailable)
            );

            let later_content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[later.bytes]);
            assert_eq!(
                input.admit(
                    &room,
                    SdkSource::Live,
                    &sdk_event("$later:localhost", CHANGE, BOB, &later_content, encrypted),
                ),
                Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
            );
            assert_eq!(input.current_text().as_deref(), Some("hello later"));
            assert_eq!(
                scopes.named_version_text(ROOM, &root_id, &version_event_id),
                Ok("hello".to_owned())
            );

            let redacted_type = if encrypted { "m.room.encrypted" } else { VERSION };
            let redacted = sdk_redacted_event(version_id, redacted_type, BOB);
            assert_eq!(
                input.admit(&room, SdkSource::Live, &redacted),
                Delivery::Accepted(Accepted::Redacted)
            );
            assert_eq!(
                scopes.named_version_text(ROOM, &root_id, &version_event_id),
                Err(VersionRefusal::UnknownVersion)
            );
            assert!(scopes
                .named_versions_for(ROOM, &root_id)
                .expect("authoritative snapshot")
                .is_empty());
            assert_eq!(input.current_text().as_deref(), Some("hello later"));
        }
    }

    fn sdk_event(
        id: &str,
        ty: &str,
        sender: &str,
        content: &Value,
        encrypted: bool,
    ) -> TimelineEvent {
        sdk_event_at(id, ty, sender, content, encrypted, 1)
    }

    fn sdk_event_at(
        id: &str,
        ty: &str,
        sender: &str,
        content: &Value,
        encrypted: bool,
        origin_server_ts: u64,
    ) -> TimelineEvent {
        use matrix_sdk::{
            deserialized_responses::{
                AlgorithmInfo, DecryptedRoomEvent, EncryptionInfo, VerificationState,
            },
            ruma::serde::Raw,
        };
        let raw = serde_json::value::to_raw_value(&json!({
            "event_id": id, "type": ty, "sender": sender, "room_id": ROOM,
            "origin_server_ts": origin_server_ts, "content": content,
        }))
        .unwrap();
        if encrypted {
            TimelineEvent::from_decrypted(
                DecryptedRoomEvent {
                    event: Raw::from_json(raw),
                    encryption_info: Arc::new(EncryptionInfo {
                        sender: UserId::parse(sender).unwrap(),
                        sender_device: None,
                        forwarder: None,
                        algorithm_info: AlgorithmInfo::MegolmV1AesSha2 {
                            curve25519_key: "fixture".into(),
                            sender_claimed_keys: Default::default(),
                            session_id: Some("fixture".into()),
                        },
                        verification_state: VerificationState::Verified,
                    }),
                    unsigned_encryption_info: None,
                },
                None,
            )
        } else {
            TimelineEvent::from_plaintext(Raw::from_json(raw))
        }
    }

    fn sdk_redacted_event(id: &str, ty: &str, sender: &str) -> TimelineEvent {
        use matrix_sdk::ruma::serde::Raw;
        let raw = serde_json::value::to_raw_value(&json!({
            "event_id": id, "type": ty, "sender": sender, "room_id": ROOM,
            "origin_server_ts": 2, "content": {},
            "unsigned": {
                "redacted_because": {
                    "type": "m.room.redaction", "sender": sender, "content": {},
                },
            },
        }))
        .unwrap();
        TimelineEvent::from_plaintext(Raw::from_json(raw))
    }

    #[tokio::test]
    async fn document_events_sdk_admission_binds_room_provenance_and_source() {
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        for encrypted in [false, true] {
            let server = MatrixMockServer::new().await;
            if encrypted {
                server
                    .mock_room_state_encryption()
                    .encrypted()
                    .mount()
                    .await;
            } else {
                server.mock_room_state_encryption().plain().mount().await;
            }
            let client = server.client_builder().build().await;
            let room = server
                .sync_joined_room(&client, &RoomId::parse(ROOM).unwrap())
                .await;
            assert_eq!(
                room.latest_encryption_state().await.unwrap().is_encrypted(),
                encrypted
            );
            let scopes = DocumentEvents::default();
            let root_id = EventId::parse(ROOT_ID).unwrap();
            let old = scopes.activate(&room, root_id.clone(), 7, TestSink::default());
            let replaced = scopes.activate(&room, root_id.clone(), 8, TestSink::default());
            let current = scopes.activate(&room, root_id.clone(), 8, TestSink::default());
            let (root, creator, init) = root_payload();
            let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root, encrypted);
            assert_eq!(
                old.admit(&room, SdkSource::LateDecrypt, &root_event),
                Delivery::StaleGeneration
            );
            assert_eq!(
                replaced.admit(&room, SdkSource::Fetched(&root_id), &root_event),
                Delivery::StaleGeneration
            );
            assert_eq!(current.with_scope(|s| s.reducer.sink().opens), Some(0));
            if encrypted {
                let injected = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root, false);
                assert_eq!(
                    current.admit(&room, SdkSource::Live, &injected),
                    Delivery::Rejected(Refusal::PlaintextInEncryptedRoom)
                );
                assert_eq!(current.with_scope(|s| s.reducer.sink().opens), Some(0));
            }
            assert_eq!(
                current.admit(&room, SdkSource::Fetched(&root_id), &root_event),
                Delivery::Accepted(Accepted::Root)
            );
            let change_id = EventId::parse("$change:localhost").unwrap();
            let content = change_content(
                BOB_NONCE,
                DOC_UUID,
                ROOT_ID,
                &[bob_change(&init, &creator, "SDK")],
            );
            let change_event = sdk_event(change_id.as_str(), CHANGE, BOB, &content, encrypted);
            assert_eq!(
                old.admit(&room, SdkSource::Fetched(&change_id), &change_event),
                Delivery::StaleGeneration
            );
            assert_eq!(
                current.admit(&room, SdkSource::Fetched(&root_id), &change_event),
                Delivery::StaleGeneration
            );
            assert_eq!(current.with_scope(|s| s.reducer.sink().applies), Some(0));
            assert_eq!(
                current.admit(&room, SdkSource::Live, &change_event),
                Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
            );
            assert_eq!(
                current.admit(&room, SdkSource::Fetched(&change_id), &change_event),
                Delivery::Duplicate
            );
            assert_eq!(
                current.admit(&room, SdkSource::LateDecrypt, &change_event),
                Delivery::Duplicate
            );
            assert_eq!(
                current.with_scope(|s| (s.reducer.sink().opens, s.reducer.sink().applies)),
                Some((1, 1))
            );
        }
    }

    #[tokio::test]
    async fn document_events_sdk_redacted_root_never_reopens() {
        use matrix_sdk::{ruma::serde::Raw, test_utils::mocks::MatrixMockServer};

        let server = MatrixMockServer::new().await;
        server.mock_room_state_encryption().plain().mount().await;
        let client = server.client_builder().build().await;
        let room_id = RoomId::parse(ROOM).unwrap();
        let room = server.sync_joined_room(&client, &room_id).await;
        assert!(!room.latest_encryption_state().await.unwrap().is_encrypted());
        let root_id = EventId::parse(ROOT_ID).unwrap();
        let (root, _creator, _init) = root_payload();
        let scopes = DocumentEvents::default();
        let input = scopes.activate(&room, root_id.clone(), 8, TestSink::default());
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root, false);
        assert_eq!(
            input.admit(&room, SdkSource::Live, &root_event),
            Delivery::Accepted(Accepted::Root)
        );

        let raw = serde_json::value::to_raw_value(&json!({
            "event_id": ROOT_ID,
            "type": DOCUMENT,
            "sender": ALICE,
            "room_id": ROOM,
            "origin_server_ts": 2,
            "content": {},
            "unsigned": {
                "redacted_because": {
                    "type": "m.room.redaction",
                    "sender": ALICE,
                    "content": {},
                },
            },
        }))
        .unwrap();
        let redaction = TimelineEvent::from_plaintext(Raw::from_json(raw));
        assert_eq!(
            input.admit(&room, SdkSource::Live, &redaction),
            Delivery::Accepted(Accepted::Redacted)
        );
        assert_eq!(
            input.with_scope(|s| s.reducer.root_state(ROOT_ID)),
            Some(Some(RootState::Redacted))
        );
        assert_eq!(
            input.with_scope(|s| (s.reducer.sink().opens, s.reducer.sink().invalidations)),
            Some((1, 1))
        );
        assert_eq!(
            input.admit(&room, SdkSource::Fetched(&root_id), &root_event),
            Delivery::Unavailable(Refusal::Redacted)
        );
        assert_eq!(input.with_scope(|s| s.reducer.sink().opens), Some(1));
    }

    #[tokio::test]
    async fn document_events_sdk_stale_delivery_never_reaches_a_helper() {
        use matrix_sdk::test_utils::mocks::MatrixMockServer;

        let server = MatrixMockServer::new().await;
        server.mock_room_state_encryption().plain().mount().await;
        let client = server.client_builder().build().await;
        let room_id = RoomId::parse(ROOM).unwrap();
        let room = server.sync_joined_room(&client, &room_id).await;
        assert!(!room.latest_encryption_state().await.unwrap().is_encrypted());
        let root_id = EventId::parse(ROOT_ID).unwrap();
        let (root, _creator, _init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root, false);
        let opens = Arc::new(AtomicUsize::new(0));
        let applies = Arc::new(AtomicUsize::new(0));
        let sink = |opens: &Arc<AtomicUsize>, applies: &Arc<AtomicUsize>| ProbeSink {
            opens: Arc::clone(opens),
            applies: Arc::clone(applies),
        };

        let scopes = DocumentEvents::default();
        let old = scopes.activate(&room, root_id.clone(), 7, sink(&opens, &applies));
        let current = scopes.activate(&room, root_id.clone(), 8, sink(&opens, &applies));
        assert_eq!(
            old.admit(&room, SdkSource::LateDecrypt, &root_event),
            Delivery::StaleGeneration
        );
        assert_eq!(opens.load(Ordering::SeqCst), 0);
        assert_eq!(applies.load(Ordering::SeqCst), 0);

        let replacement = scopes.activate(&room, root_id, 8, sink(&opens, &applies));
        assert_eq!(
            current.admit(&room, SdkSource::Live, &root_event),
            Delivery::StaleGeneration
        );
        assert_eq!(
            replacement.admit(
                &room,
                SdkSource::Fetched(&EventId::parse(ROOT_ID).unwrap()),
                &root_event,
            ),
            Delivery::Rejected(Refusal::Malformed)
        );
        assert_eq!(opens.load(Ordering::SeqCst), 1);
        assert_eq!(applies.load(Ordering::SeqCst), 0);
    }

    #[tokio::test]
    async fn document_events_watcher_fetches_and_receives_sdk_sync_events() {
        use matrix_sdk::{
            ruma::{api::client::sync::sync_events::v5, serde::Raw},
            test_utils::mocks::MatrixMockServer,
        };
        use matrix_sdk_base::RequestedRequiredStates;
        use std::time::Duration;

        let server = MatrixMockServer::new().await;
        server.mock_room_state_encryption().plain().mount().await;
        let client = server.client_builder().build().await;
        let room_id = RoomId::parse(ROOM).unwrap();
        let room = server.sync_joined_room(&client, &room_id).await;
        let root_id = EventId::parse(ROOT_ID).unwrap();
        let (root, creator, init) = root_payload();
        server
            .mock_room_event()
            .room(room_id.clone())
            .match_event_id()
            .ok(sdk_event(ROOT_ID, DOCUMENT, ALICE, &root, false))
            .mock_once()
            .mount()
            .await;
        let scopes = DocumentEvents::default();
        let input = scopes.activate(&room, root_id, 7, TestSink::default());
        input.with_scope(|scope| scope.reducer.history = super::history::Coverage::Complete);
        input.attach(tokio::spawn(input.clone().watch_room(room)).abort_handle());

        tokio::time::timeout(Duration::from_secs(5), async {
            while input.with_scope(|s| s.reducer.sink().opens) != Some(1) {
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .expect("the watcher must fetch the root");

        let change = bob_change(&init, &creator, "from sync");
        let content = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[change]);
        let mut response = v5::Response::new("document-pos".to_owned());
        let mut entry = v5::response::Room::default();
        let event = sdk_event("$sync:localhost", CHANGE, BOB, &content, false);
        entry.timeline = vec![Raw::from_json(event.raw().json().to_owned())];
        response.rooms.insert(room_id.clone(), entry);
        client
            .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
            .await
            .unwrap();
        tokio::time::timeout(Duration::from_secs(5), async {
            loop {
                if input
                    .with_scope(|s| current_text(&s.reducer))
                    .flatten()
                    .as_deref()
                    == Some("from sync")
                {
                    break;
                }
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .expect("the watcher must admit the live SDK event");
        assert_eq!(input.with_scope(|s| s.reducer.sink().applies), Some(1));

        let mut response = v5::Response::new("document-redacted".to_owned());
        let mut entry = v5::response::Room::default();
        let redaction = json!({
            "event_id": "$redact:localhost", "type": "m.room.redaction", "sender": ALICE,
            "origin_server_ts": 2, "redacts": ROOT_ID, "content": {"redacts": ROOT_ID},
        });
        entry.timeline = vec![Raw::from_json(serde_json::value::to_raw_value(&redaction).unwrap())];
        response.rooms.insert(room_id, entry);
        client.process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default()).await.unwrap();
        tokio::time::timeout(Duration::from_secs(5), async {
            while input.with_scope(|s| s.reducer.root_state(ROOT_ID)) != Some(Some(RootState::Redacted)) {
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        }).await.expect("redacting the fetched root must invalidate the document");
        assert_eq!(input.with_scope(|s| s.reducer.sink().invalidations), Some(1));
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn document_events_late_megolm_key_opens_fetched_root_once() {
        use matrix_sdk::{
            ruma::{device_id, serde::Raw},
            test_utils::mocks::MatrixMockServer,
        };
        use matrix_sdk_base::crypto::{olm::EncryptionSettings, OlmMachine};
        use std::time::Duration;

        let server = MatrixMockServer::new().await;
        server.mock_room_state_encryption().encrypted().mount().await;
        let client = server.client_builder().build().await;
        client.encryption().wait_for_e2ee_initialization_tasks().await;
        client.event_cache().subscribe().unwrap();
        let room_id = RoomId::parse(ROOM).unwrap();
        let room = server.sync_joined_room(&client, &room_id).await;
        let root_id = EventId::parse(ROOT_ID).unwrap();
        let (root, _creator, _init) = root_payload();

        let sender = OlmMachine::new(&UserId::parse(ALICE).unwrap(), device_id!("SENDER")).await;
        sender
            .share_room_key(&room_id, std::iter::empty(), EncryptionSettings::default())
            .await
            .unwrap();
        let content = Raw::from_json_string(root.to_string()).unwrap();
        let encrypted = sender
            .encrypt_room_event_raw(&room_id, DOCUMENT, &content)
            .await
            .unwrap();
        let encrypted_root = json!({
            "event_id": ROOT_ID, "type": "m.room.encrypted", "sender": ALICE,
            "room_id": ROOM, "origin_server_ts": 1,
            "content": serde_json::from_str::<Value>(encrypted.content.json().get()).unwrap(),
        });
        server
            .mock_room_event()
            .room(room_id.clone())
            .match_event_id()
            .ok(matrix_sdk::deserialized_responses::TimelineEvent::from_plaintext(
                Raw::from_json_string(encrypted_root.to_string()).unwrap(),
            ))
            .mount()
            .await;

        let scopes = DocumentEvents::default();
        let stale_scopes = DocumentEvents::default();
        let input = scopes.activate(&room, root_id.clone(), 9, TestSink::default());
        input.with_scope(|scope| scope.reducer.history = super::history::Coverage::Complete);
        input.attach(tokio::spawn(input.clone().watch_room(room.clone())).abort_handle());
        let (cache, _handles) = room.event_cache().await.unwrap();
        tokio::time::timeout(Duration::from_secs(5), async {
            while cache.find_event(&root_id).await.unwrap().is_none() {
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .expect("the undecryptable root must reach the SDK store");
        assert_eq!(input.with_scope(|s| s.reducer.sink().opens), Some(0));

        let receiver = client.olm_machine_for_testing().await;
        let receiver = receiver.as_ref().unwrap();
        let keys = sender.store().export_room_keys(|_| true).await.unwrap();
        receiver
            .store()
            .import_exported_room_keys(keys, |_, _| {})
            .await
            .unwrap();
        tokio::time::timeout(Duration::from_secs(10), async {
            while input.with_scope(|s| s.reducer.sink().opens) != Some(1) {
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .expect("the late Megolm key must open the fetched root through the SDK report");
        assert_eq!(
            input.with_scope(|s| current_text(&s.reducer)).flatten().as_deref(),
            Some("")
        );

        let decrypted = room.load_or_fetch_event(&root_id, None).await.unwrap();
        assert!(decrypted.encryption_info().is_some());
        for source in [SdkSource::Fetched(&root_id), SdkSource::LateDecrypt] {
            assert_eq!(input.admit(&room, source, &decrypted), Delivery::Duplicate);
        }
        assert_eq!(input.with_scope(|s| s.reducer.sink().opens), Some(1));

        // A second room's fetched root stays store-only while its key is missing.
        let other_room_id = RoomId::parse("!other-docs:localhost").unwrap();
        let other_room = server.sync_joined_room(&client, &other_room_id).await;
        let other_nonce = "33333333333333333333333333333333";
        let other_actor =
            derive_actor(other_room_id.as_str(), DOC_UUID, ALICE, other_nonce).unwrap();
        let other_init = init_bytes(&other_actor);
        let other_root = root_content(ALICE, other_nonce, &other_init);
        let other_root_id = EventId::parse("$other-root:localhost").unwrap();
        sender
            .share_room_key(
                &other_room_id,
                std::iter::empty(),
                EncryptionSettings::default(),
            )
            .await
            .unwrap();
        let other_content = Raw::from_json_string(other_root.to_string()).unwrap();
        let other_encrypted = sender
            .encrypt_room_event_raw(&other_room_id, DOCUMENT, &other_content)
            .await
            .unwrap();
        let other_encrypted_root = json!({
            "event_id": "$other-root:localhost", "type": "m.room.encrypted", "sender": ALICE,
            "room_id": "!other-docs:localhost", "origin_server_ts": 1,
            "content": serde_json::from_str::<Value>(other_encrypted.content.json().get()).unwrap(),
        });
        server
            .mock_room_event()
            .room(other_room_id.clone())
            .match_event_id()
            .ok(matrix_sdk::deserialized_responses::TimelineEvent::from_plaintext(
                Raw::from_json_string(other_encrypted_root.to_string()).unwrap(),
            ))
            .mount()
            .await;
        let stale_opens = Arc::new(AtomicUsize::new(0));
        let stale_applies = Arc::new(AtomicUsize::new(0));
        let stale = stale_scopes.activate(
            &other_room,
            other_root_id.clone(),
            10,
            ProbeSink {
                opens: Arc::clone(&stale_opens),
                applies: Arc::clone(&stale_applies),
            },
        );
        stale.attach(tokio::spawn(stale.clone().watch_room(other_room.clone())).abort_handle());
        let (other_cache, _other_handles) = other_room.event_cache().await.unwrap();
        tokio::time::timeout(Duration::from_secs(5), async {
            while other_cache.find_event(&other_root_id).await.unwrap().is_none() {
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .expect("the second undecryptable root must reach the SDK store");
        assert_eq!(stale_opens.load(Ordering::SeqCst), 0);

        // Retire the UTD-only scope before importing its key; the stale watcher
        // and any queued decryption result must not reach a helper.
        let replacement = stale_scopes.activate(
            &other_room,
            other_root_id.clone(),
            11,
            ProbeSink {
                opens: Arc::clone(&stale_opens),
                applies: Arc::clone(&stale_applies),
            },
        );
        let keys = sender.store().export_room_keys(|_| true).await.unwrap();
        receiver
            .store()
            .import_exported_room_keys(keys, |_, _| {})
            .await
            .unwrap();
        let other_decrypted = tokio::time::timeout(Duration::from_secs(10), async {
            loop {
                if let Some(event) = other_cache.find_event(&other_root_id).await.unwrap() {
                    if event.encryption_info().is_some() {
                        break event;
                    }
                }
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .expect("the second root must decrypt after its key import");
        assert_eq!(
            stale.admit(&other_room, SdkSource::LateDecrypt, &other_decrypted),
            Delivery::StaleGeneration
        );
        assert_eq!(stale_opens.load(Ordering::SeqCst), 0);
        assert_eq!(stale_applies.load(Ordering::SeqCst), 0);
        assert_eq!(
            replacement.admit(&room, SdkSource::LateDecrypt, &decrypted),
            Delivery::StaleGeneration
        );
        assert_eq!(stale_opens.load(Ordering::SeqCst), 0);

        let exact = stale_scopes.activate(
            &room,
            root_id.clone(),
            12,
            ProbeSink {
                opens: Arc::new(AtomicUsize::new(0)),
                applies: Arc::new(AtomicUsize::new(0)),
            },
        );
        assert_eq!(
            exact.admit(&other_room, SdkSource::Fetched(&root_id), &other_decrypted),
            Delivery::StaleGeneration
        );
    }

    #[test]
    fn document_events_another_root_cannot_replace_or_invalidate_the_helper() {
        let mut reducer = reducer();
        let (root, creator, init) = open_root(&mut reducer);
        let heads = reducer.sink().engine.as_ref().unwrap().heads().unwrap();
        let version = version_content("Before review", ROOT_ID, &heads);
        let version_id = "$version:localhost";
        assert_eq!(
            reducer.ingest(&event(version_id, VERSION, ALICE, &version)),
            Delivery::Accepted(Accepted::Version)
        );
        let other_id = "$another-root:localhost";
        let mut other = event(other_id, DOCUMENT, ALICE, &root);
        assert_eq!(
            reducer.ingest(&other),
            Delivery::Rejected(Refusal::UnknownRoot)
        );
        let change = change_content(
            BOB_NONCE,
            DOC_UUID,
            other_id,
            &[bob_change(&init, &creator, "foreign")],
        );
        assert_eq!(
            reducer.ingest(&event("$foreign-change:localhost", CHANGE, BOB, &change)),
            Delivery::Rejected(Refusal::UnknownRoot)
        );
        other.redacted = true;
        assert_eq!(
            reducer.ingest(&other),
            Delivery::Rejected(Refusal::UnknownRoot)
        );
        assert_eq!(reducer.sink().opens, 1);
        assert_eq!(reducer.sink().applies, 0);
        assert_eq!(reducer.sink().invalidations, 0);
        assert_eq!(current_text(&reducer).as_deref(), Some(""));
        assert_eq!(reducer.sink().version_views[version_id], "");
    }

    #[test]
    fn document_events_malformed_batch_leaves_document_and_pending_unchanged() {
        let mut reducer = reducer();
        let (_, creator, init) = open_root(&mut reducer);
        let bob = derive_actor(ROOM, DOC_UUID, BOB, BOB_NONCE).unwrap();
        let mut writer = DocumentEngine::open(&init, &creator, bob).unwrap();
        let first = writer.splice_utf16(0, 0, "first").unwrap().unwrap().bytes;
        let second = writer.splice_utf16(5, 0, "second").unwrap().unwrap().bytes;
        let heads = reducer.sink().engine.as_ref().unwrap().heads().unwrap();
        let third = writer.splice_utf16(11, 0, "third").unwrap().unwrap().bytes;
        let pending = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[third]);
        assert_eq!(
            reducer.ingest(&event("$pending:localhost", CHANGE, BOB, &pending)),
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Unresolved))
        );
        for candidate in [first.clone(), second] {
            let invalid = change_content(
                BOB_NONCE,
                DOC_UUID,
                ROOT_ID,
                &[candidate, b"invalid automerge".to_vec()],
            );
            assert_eq!(
                reducer.ingest(&event("$invalid:localhost", CHANGE, BOB, &invalid)),
                Delivery::Rejected(Refusal::Malformed)
            );
            let engine = reducer.sink().engine.as_ref().unwrap();
            assert_eq!(engine.heads().unwrap(), heads);
            assert_eq!(engine.current_text().unwrap(), "");
            assert_eq!(engine.pending_changes(), 1);
            assert!(!reducer.changes.contains("$invalid:localhost"));
        }
        let retry = change_content(BOB_NONCE, DOC_UUID, ROOT_ID, &[first]);
        assert_eq!(
            reducer.ingest(&event("$invalid:localhost", CHANGE, BOB, &retry)),
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
        );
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
