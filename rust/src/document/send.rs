//! Durable publish path for document roots and edit batches.
//!
//! The SDK send queue owns persistence and retry. This module packs the
//! engine's immutable changes, keeps edits gated on a server-assigned root
//! event id, and translates queue updates into observable send states.

#![allow(dead_code)]

use std::{
    collections::BTreeMap,
    sync::Arc,
    time::{Duration, Instant},
};

use base64::Engine as _;
use matrix_sdk::{
    ruma::{events::AnyMessageLikeEventContent, serde::Raw, EventId},
    send_queue::RoomSendQueueUpdate,
};
use serde_json::{json, Value};

use crate::{
    opoutcome::Family,
    productevents::{plan, RoomFacts, SendMode},
    rooms::{classify_send_error, joined_room, require_client},
    RustClient,
};

/// Flush after this much time without another local edit.
pub(crate) const IDLE_FLUSH: Duration = Duration::from_millis(300);
/// Flush at least this long after the first buffered edit.
pub(crate) const MAX_FLUSH: Duration = Duration::from_secs(2);
pub(crate) const MAX_BATCH_CHANGES: usize = 8;
pub(crate) const MAX_BATCH_BYTES: usize = 32 * 1024;
pub(crate) const MAX_ENVELOPE_BYTES: usize = 60 * 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum SendRefusal {
    NoRoot,
    InvalidRoot,
    EmptyBatch,
    TooManyChanges,
    ChangeTooLarge,
    EnvelopeTooLarge,
    Malformed,
}

impl SendRefusal {
    pub(crate) const fn label(self) -> &'static str {
        match self {
            Self::NoRoot => "no_root",
            Self::InvalidRoot => "invalid_root",
            Self::EmptyBatch => "empty_batch",
            Self::TooManyChanges => "too_many_changes",
            Self::ChangeTooLarge => "change_too_large",
            Self::EnvelopeTooLarge => "envelope_too_large",
            Self::Malformed => "malformed",
        }
    }
}

/// A root known to be a real Matrix event id, never a provisional local name.
#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct ServerRoot(String);

impl ServerRoot {
    pub(crate) fn parse(value: &str) -> Result<Self, SendRefusal> {
        EventId::parse(value)
            .map_err(|_| SendRefusal::InvalidRoot)
            .map(|_| Self(value.to_owned()))
    }

    pub(crate) fn as_str(&self) -> &str {
        &self.0
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum SendState {
    Saving,
    SavedLocally,
    Shared,
    Failed,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum QueueOutcome {
    Retry,
    Sent,
    Failed,
    Cancelled,
}

/// Changes are queued exactly as the engine produced them; only the wire form
/// is base64, so a round trip must reproduce the same bytes.
pub(crate) fn encoded_change_content(
    root: &ServerRoot,
    doc_uuid: &str,
    actor_nonce: &str,
    changes: &[Vec<u8>],
) -> Result<Value, SendRefusal> {
    validate_batch(changes)?;
    let encoded: Vec<String> = changes
        .iter()
        .map(|change| base64::engine::general_purpose::STANDARD.encode(change))
        .collect();
    let content = json!({
        "v": 1,
        "doc_uuid": doc_uuid,
        "actor_nonce": actor_nonce,
        "changes": encoded,
        "m.relates_to": { "rel_type": "m.reference", "event_id": root.as_str() },
    });
    if serde_json::to_vec(&content)
        .map_err(|_| SendRefusal::Malformed)?
        .len()
        > MAX_ENVELOPE_BYTES
    {
        return Err(SendRefusal::EnvelopeTooLarge);
    }
    Ok(content)
}

pub(crate) fn decode_changes(changes: &[String]) -> Result<Vec<Vec<u8>>, SendRefusal> {
    if changes.is_empty() {
        return Err(SendRefusal::EmptyBatch);
    }
    let mut decoded = Vec::with_capacity(changes.len());
    let mut total = 0usize;
    for change in changes {
        let bytes = base64::engine::general_purpose::STANDARD
            .decode(change)
            .map_err(|_| SendRefusal::Malformed)?;
        if bytes.is_empty() {
            return Err(SendRefusal::Malformed);
        }
        total = total.saturating_add(bytes.len());
        decoded.push(bytes);
    }
    if decoded.len() > MAX_BATCH_CHANGES {
        return Err(SendRefusal::TooManyChanges);
    }
    if total > MAX_BATCH_BYTES {
        return Err(SendRefusal::ChangeTooLarge);
    }
    Ok(decoded)
}

/// Splits a local paste into the 1-8 change, 32 KiB event batches the wire
/// contract allows. The flattened result preserves byte order and identity.
pub(crate) fn pack_changes(changes: &[Vec<u8>]) -> Result<Vec<Vec<Vec<u8>>>, SendRefusal> {
    if changes.is_empty() {
        return Err(SendRefusal::EmptyBatch);
    }
    let mut batches = Vec::new();
    let mut current = Vec::new();
    let mut bytes = 0usize;
    for change in changes {
        if change.is_empty() {
            return Err(SendRefusal::Malformed);
        }
        if change.len() > MAX_BATCH_BYTES {
            return Err(SendRefusal::ChangeTooLarge);
        }
        if !current.is_empty()
            && (current.len() == MAX_BATCH_CHANGES || bytes + change.len() > MAX_BATCH_BYTES)
        {
            batches.push(std::mem::take(&mut current));
            bytes = 0;
        }
        bytes += change.len();
        current.push(change.clone());
    }
    if !current.is_empty() {
        batches.push(current);
    }
    Ok(batches)
}

fn validate_batch(changes: &[Vec<u8>]) -> Result<(), SendRefusal> {
    if changes.is_empty() {
        return Err(SendRefusal::EmptyBatch);
    }
    if changes.len() > MAX_BATCH_CHANGES {
        return Err(SendRefusal::TooManyChanges);
    }
    let mut total = 0usize;
    for change in changes {
        if change.is_empty() {
            return Err(SendRefusal::Malformed);
        }
        total = total.saturating_add(change.len());
    }
    if total > MAX_BATCH_BYTES {
        return Err(SendRefusal::ChangeTooLarge);
    }
    Ok(())
}

#[derive(Debug, Default)]
pub(crate) struct EditBatcher {
    changes: Vec<Vec<u8>>,
    first_at: Option<Instant>,
    last_at: Option<Instant>,
}

impl EditBatcher {
    pub(crate) fn push(&mut self, change: Vec<u8>, now: Instant) -> Result<(), SendRefusal> {
        if change.is_empty() {
            return Err(SendRefusal::Malformed);
        }
        if change.len() > MAX_BATCH_BYTES {
            return Err(SendRefusal::ChangeTooLarge);
        }
        if self.changes.is_empty() {
            self.first_at = Some(now);
        }
        self.last_at = Some(now);
        self.changes.push(change);
        Ok(())
    }

    pub(crate) fn is_empty(&self) -> bool {
        self.changes.is_empty()
    }

    pub(crate) fn len(&self) -> usize {
        self.changes.len()
    }

    pub(crate) fn flush_due(&self, now: Instant) -> bool {
        if self.changes.is_empty() {
            return false;
        }
        let last = self.last_at.unwrap_or(now);
        let first = self.first_at.unwrap_or(now);
        now.saturating_duration_since(last) >= IDLE_FLUSH
            || now.saturating_duration_since(first) >= MAX_FLUSH
            || self.changes.len() >= MAX_BATCH_CHANGES
            || self.changes.iter().map(Vec::len).sum::<usize>() >= MAX_BATCH_BYTES
    }

    pub(crate) fn take(&mut self) -> Result<Vec<Vec<u8>>, SendRefusal> {
        if self.changes.is_empty() {
            return Err(SendRefusal::EmptyBatch);
        }
        self.first_at = None;
        self.last_at = None;
        Ok(std::mem::take(&mut self.changes))
    }
}

/// One editor session's sends. A failed queue write stays unsaved in memory;
/// a failed server send keeps the existing SDK job and never re-admits it.
#[derive(Debug, Default)]
pub(crate) struct DocumentSend {
    root: Option<ServerRoot>,
    batcher: EditBatcher,
    pending: BTreeMap<String, SendState>,
    unsaved: Vec<Vec<u8>>,
}

impl DocumentSend {
    pub(crate) fn set_root(&mut self, root: ServerRoot) {
        self.root = Some(root);
    }

    pub(crate) fn root(&self) -> Option<&ServerRoot> {
        self.root.as_ref()
    }

    pub(crate) fn queue_change(
        &mut self,
        change: Vec<u8>,
        now: Instant,
    ) -> Result<(), SendRefusal> {
        if self.root.is_none() {
            return Err(SendRefusal::NoRoot);
        }
        self.batcher.push(change, now)
    }

    pub(crate) fn take_ready(&mut self, now: Instant) -> Result<Option<Vec<Vec<u8>>>, SendRefusal> {
        if !self.batcher.flush_due(now) {
            return Ok(None);
        }
        if self.root.is_none() {
            return Err(SendRefusal::NoRoot);
        }
        self.batcher.take().map(Some)
    }

    pub(crate) fn admit(&mut self, transaction_id: String) -> SendState {
        self.pending.insert(transaction_id, SendState::SavedLocally);
        SendState::SavedLocally
    }

    pub(crate) fn write_failed(&mut self, changes: Vec<Vec<u8>>) -> SendState {
        self.unsaved.extend(changes);
        SendState::Failed
    }

    /// Returns the new state, or `None` for a duplicate sent callback.
    pub(crate) fn update(
        &mut self,
        transaction_id: &str,
        outcome: QueueOutcome,
    ) -> Option<SendState> {
        let state = match outcome {
            QueueOutcome::Retry => SendState::Saving,
            QueueOutcome::Sent => SendState::Shared,
            QueueOutcome::Failed | QueueOutcome::Cancelled => SendState::Failed,
        };
        match self.pending.get(transaction_id).copied() {
            Some(SendState::Shared) if outcome == QueueOutcome::Sent => None,
            Some(_) => {
                self.pending.insert(transaction_id.to_owned(), state);
                Some(state)
            }
            None => None,
        }
    }

    pub(crate) fn status(&self) -> Option<SendState> {
        if !self.unsaved.is_empty() {
            return Some(SendState::Failed);
        }
        let mut failed = false;
        let mut saving = false;
        let mut saved = false;
        let mut shared = false;
        for state in self.pending.values() {
            match state {
                SendState::Failed => failed = true,
                SendState::Saving => saving = true,
                SendState::SavedLocally => saved = true,
                SendState::Shared => shared = true,
            }
        }
        if failed {
            Some(SendState::Failed)
        } else if saving {
            Some(SendState::Saving)
        } else if saved {
            Some(SendState::SavedLocally)
        } else if shared {
            Some(SendState::Shared)
        } else {
            None
        }
    }

    pub(crate) fn pending_count(&self) -> usize {
        self.pending.len()
    }

    pub(crate) fn unsaved_count(&self) -> usize {
        self.unsaved.len()
    }
}

fn send_result(
    op_id: u64,
    room_id: &str,
    ok: bool,
    shared: bool,
    stage: &str,
    event_id: &str,
    category: &str,
    terminal: bool,
    transaction_id: Option<&str>,
) -> Value {
    let mut value = json!({
        "type": "product_event_result",
        "op_id": op_id,
        "room_id": room_id,
        "ok": ok,
        "shared": shared,
        "stage": stage,
        "event_id": event_id,
        "category": category,
        "terminal": terminal,
    });
    if let Some(transaction_id) = transaction_id {
        value["transaction_id"] = json!(transaction_id);
    }
    value
}

/// Queues one validated document event through the SDK durable queue and keeps
/// the operation open until admission, server acknowledgment or failure.
pub(crate) fn send_durable(
    bridge: &RustClient,
    event_type: String,
    room_id: String,
    content: Value,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room = joined_room(&client, &room_id)?;
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let events = Arc::clone(&bridge.events);
    let accepted = bridge.spawn_correlated_action(Family::Rooms, op_id, async move {
        let plan = match plan(
            &event_type,
            &room_id,
            RoomFacts { joined: true },
            &content,
            None,
        ) {
            Ok(plan) => plan,
            Err(refusal) => {
                return send_result(
                    op_id,
                    &room_id,
                    false,
                    false,
                    "refused",
                    "",
                    refusal.label(),
                    true,
                    None,
                );
            }
        };
        if plan.mode != SendMode::DurableQueue {
            return send_result(
                op_id,
                &room_id,
                false,
                false,
                "refused",
                "",
                "wrong_send_mode",
                true,
                None,
            );
        }
        let encrypted = match room.latest_encryption_state().await {
            Ok(state) => state.is_encrypted(),
            Err(_) => {
                return send_result(
                    op_id,
                    &room_id,
                    false,
                    false,
                    "refused",
                    "",
                    "encryption_unknown",
                    true,
                    None,
                );
            }
        };
        if !timelines.lifecycle_current(lifecycle) {
            return Value::Null;
        }
        // Subscribe before the write so the immediate local echo cannot race
        // the first status update.
        let (_echoes, mut updates) = match room.send_queue().subscribe().await {
            Ok(subscription) => subscription,
            Err(_) => {
                return send_result(
                    op_id,
                    &room_id,
                    false,
                    false,
                    "failed",
                    "",
                    "queue_unavailable",
                    true,
                    None,
                );
            }
        };
        let raw: Raw<AnyMessageLikeEventContent> = Raw::from_json(
            serde_json::value::to_raw_value(&content).expect("validated product content is JSON"),
        );
        let handle = match room
            .send_queue()
            .send_raw(raw, plan.kind.event_type().to_owned())
            .await
        {
            Ok(handle) => handle,
            Err(_) => {
                return send_result(
                    op_id, &room_id, false, false, "failed", "", "rejected", true, None,
                );
            }
        };
        let transaction_id = handle.transaction_id().clone();
        let transaction = transaction_id.to_string();
        crate::enqueue(
            &events,
            send_result(
                op_id,
                &room_id,
                true,
                false,
                "queued",
                "",
                "",
                false,
                Some(&transaction),
            ),
        );
        loop {
            let update = match updates.recv().await {
                Ok(update) => update,
                Err(tokio::sync::broadcast::error::RecvError::Lagged(_)) => continue,
                Err(tokio::sync::broadcast::error::RecvError::Closed) => {
                    return send_result(
                        op_id,
                        &room_id,
                        false,
                        false,
                        "failed",
                        "",
                        "queue_closed",
                        true,
                        Some(&transaction),
                    );
                }
            };
            if !timelines.lifecycle_current(lifecycle) {
                return Value::Null;
            }
            match update {
                RoomSendQueueUpdate::SentEvent {
                    transaction_id,
                    event_id,
                } if transaction_id.as_str() == transaction.as_str() => {
                    return send_result(
                        op_id,
                        &room_id,
                        true,
                        true,
                        "sent",
                        event_id.as_str(),
                        "",
                        true,
                        Some(&transaction),
                    );
                }
                RoomSendQueueUpdate::SendError {
                    transaction_id,
                    error,
                    is_recoverable,
                } if transaction_id.as_str() == transaction.as_str() => {
                    if is_recoverable {
                        crate::enqueue(
                            &events,
                            send_result(
                                op_id,
                                &room_id,
                                true,
                                false,
                                "retry",
                                "",
                                "",
                                false,
                                Some(&transaction),
                            ),
                        );
                        continue;
                    }
                    return send_result(
                        op_id,
                        &room_id,
                        false,
                        false,
                        "failed",
                        "",
                        classify_send_error(&error),
                        true,
                        Some(&transaction),
                    );
                }
                RoomSendQueueUpdate::RetryEvent { transaction_id }
                    if transaction_id.as_str() == transaction.as_str() =>
                {
                    crate::enqueue(
                        &events,
                        send_result(
                            op_id,
                            &room_id,
                            true,
                            false,
                            "saving",
                            "",
                            "",
                            false,
                            Some(&transaction),
                        ),
                    );
                }
                RoomSendQueueUpdate::CancelledLocalEvent { transaction_id }
                    if transaction_id.as_str() == transaction.as_str() =>
                {
                    return send_result(
                        op_id,
                        &room_id,
                        false,
                        false,
                        "failed",
                        "",
                        "cancelled",
                        true,
                        Some(&transaction),
                    );
                }
                _ => {}
            }
        }
    });
    if !accepted {
        return Err("Rust SDK operation already in flight.".to_owned());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use std::str::FromStr;

    use automerge::{transaction::Transactable, ActorId, AutoCommit, ObjType, ROOT};

    use super::*;
    use crate::document::engine::DocumentEngine;
    use crate::document::worker::in_memory;

    const DOC_UUID: &str = "0123456789abcdef0123456789abcdef";
    const ACTOR_NONCE: &str = "fedcba9876543210fedcba9876543210";

    fn actor(hex: &str) -> ActorId {
        ActorId::from_str(hex).expect("hex actor")
    }

    fn init_bytes(creator: &ActorId) -> Vec<u8> {
        let mut document = AutoCommit::new().with_actor(creator.clone());
        document.put_object(ROOT, "text", ObjType::Text).unwrap();
        let hash = document.commit().expect("init change");
        document
            .get_change_by_hash(&hash)
            .expect("init bytes")
            .raw_bytes()
            .to_vec()
    }

    #[test]
    fn root_gate_refuses_changes_before_a_server_event_id() {
        let now = Instant::now();
        let mut send = DocumentSend::default();
        assert_eq!(
            send.queue_change(b"change".to_vec(), now),
            Err(SendRefusal::NoRoot)
        );
        assert_eq!(
            ServerRoot::parse("provisional-root"),
            Err(SendRefusal::InvalidRoot)
        );
        let root = ServerRoot::parse("$root:example.org").expect("server root");
        send.set_root(root);
        assert_eq!(
            send.root().map(ServerRoot::as_str),
            Some("$root:example.org")
        );
        assert_eq!(send.queue_change(b"change".to_vec(), now), Ok(()));
    }

    #[test]
    fn idle_flush_is_300ms_and_maximum_is_2s() {
        let start = Instant::now();
        let mut batcher = EditBatcher::default();
        batcher.push(vec![1], start).unwrap();
        assert!(!batcher.flush_due(start + Duration::from_millis(299)));
        assert!(batcher.flush_due(start + Duration::from_millis(300)));

        let mut batcher = EditBatcher::default();
        for step in 0..10u64 {
            batcher
                .push(vec![step as u8], start + Duration::from_millis(step * 200))
                .unwrap();
        }
        assert!(!batcher.flush_due(start + Duration::from_millis(1_999)));
        assert!(batcher.flush_due(start + Duration::from_secs(2)));
    }

    #[test]
    fn packing_splits_on_eight_changes_or_32kib() {
        let changes: Vec<Vec<u8>> = (0..20).map(|n| vec![n as u8; 4 * 1024]).collect();
        let batches = pack_changes(&changes).expect("pack");
        assert!(batches.iter().all(|batch| {
            batch.len() <= MAX_BATCH_CHANGES
                && batch.iter().map(Vec::len).sum::<usize>() <= MAX_BATCH_BYTES
        }));
        let flat: Vec<Vec<u8>> = batches.into_iter().flatten().collect();
        assert_eq!(flat, changes);
    }

    #[test]
    fn encoded_batch_is_exactly_the_engine_change_bytes() {
        let changes = vec![vec![0, 1, 2, 3], b"automerge".to_vec()];
        let root = ServerRoot::parse("$root:example.org").unwrap();
        let content =
            encoded_change_content(&root, DOC_UUID, ACTOR_NONCE, &changes).expect("encode");
        let decoded: Vec<Vec<u8>> = content["changes"]
            .as_array()
            .expect("changes")
            .iter()
            .map(|value| {
                base64::engine::general_purpose::STANDARD
                    .decode(value.as_str().expect("base64"))
                    .expect("decode")
            })
            .collect();
        assert_eq!(decoded, changes);
        assert_eq!(content["m.relates_to"]["event_id"], "$root:example.org");
        assert!(serde_json::to_vec(&content).unwrap().len() <= MAX_ENVELOPE_BYTES);
    }

    #[test]
    fn large_unicode_paste_crosses_events_without_losing_text() {
        let creator = actor("0a");
        let author = actor("ab");
        let init = init_bytes(&creator);
        let mut writer = in_memory(1);
        writer
            .open_init(&init, &creator, &author)
            .expect("open init");

        let block = "Hello \u{1f600} \u{5d0}\u{5d1}\u{5d2} e\u{301} plain text ".repeat(4);
        let mut expected = String::new();
        let mut changes = Vec::new();
        for _ in 0..300 {
            let change = writer
                .splice_utf16(expected.encode_utf16().count(), 0, &block)
                .expect("splice")
                .expect("change");
            expected.push_str(&block);
            changes.push(change);
        }
        assert!(changes.len() > MAX_BATCH_CHANGES);

        let root = ServerRoot::parse("$root:example.org").unwrap();
        let mut batches = pack_changes(&changes).expect("pack");
        assert!(batches.len() > 1);
        for batch in &batches {
            let content =
                encoded_change_content(&root, DOC_UUID, ACTOR_NONCE, batch).expect("encode");
            assert!(serde_json::to_vec(&content).unwrap().len() <= MAX_ENVELOPE_BYTES);
            let decoded = decode_changes(
                &content["changes"]
                    .as_array()
                    .unwrap()
                    .iter()
                    .map(|value| value.as_str().unwrap().to_owned())
                    .collect::<Vec<_>>(),
            )
            .expect("decode");
            assert_eq!(&decoded, batch);
        }

        let mut reader = DocumentEngine::open(&init, &creator, actor("bc")).expect("reader");
        for batch in batches.drain(..) {
            for change in batch {
                assert!(matches!(
                    reader.ingest(&change, &author),
                    crate::document::engine::IngestOutcome::Applied { .. }
                ));
            }
        }
        assert_eq!(reader.current_text().expect("text"), expected);
    }

    #[test]
    fn queue_write_failure_leaves_edits_unsaved() {
        let now = Instant::now();
        let mut send = DocumentSend::default();
        send.set_root(ServerRoot::parse("$root:example.org").unwrap());
        send.queue_change(b"one".to_vec(), now).unwrap();
        let changes = send
            .take_ready(now + Duration::from_secs(2))
            .unwrap()
            .unwrap();
        assert_eq!(send.write_failed(changes), SendState::Failed);
        assert_eq!(send.unsaved_count(), 1);
        assert_eq!(send.status(), Some(SendState::Failed));
    }

    #[test]
    fn duplicate_sent_callback_does_not_requeue_or_change_state() {
        let mut send = DocumentSend::default();
        assert_eq!(send.admit("txn-1".to_owned()), SendState::SavedLocally);
        assert_eq!(
            send.update("txn-1", QueueOutcome::Sent),
            Some(SendState::Shared)
        );
        assert_eq!(send.update("txn-1", QueueOutcome::Sent), None);
        assert_eq!(send.pending_count(), 1);
        assert_eq!(send.status(), Some(SendState::Shared));
    }

    #[test]
    fn failed_server_send_keeps_one_existing_job() {
        let mut send = DocumentSend::default();
        send.admit("txn-1".to_owned());
        assert_eq!(
            send.update("txn-1", QueueOutcome::Failed),
            Some(SendState::Failed)
        );
        assert_eq!(send.pending_count(), 1);
        assert_eq!(
            send.update("txn-1", QueueOutcome::Retry),
            Some(SendState::Saving)
        );
        assert_eq!(send.pending_count(), 1);
    }
}
