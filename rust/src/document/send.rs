//! Durable publish path for document roots and edit batches.
//!
//! The SDK send queue owns persistence and retry. This module packs the
//! engine's immutable changes, keeps edits gated on a server-assigned root
//! event id, and translates queue updates into observable send states.

use std::sync::Arc;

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

pub(crate) const MAX_BATCH_CHANGES: usize = 8;
pub(crate) const MAX_BATCH_BYTES: usize = 32 * 1024;
pub(crate) const MAX_ENVELOPE_BYTES: usize = 60 * 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum SendRefusal {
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

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum LaggedOutcome<'a> {
    Queued,
    Gone,
    Wedged(&'a str),
}

/// Reconciles a lagged receiver from the queue's echo snapshot: a present
/// queued echo resumes on the fresh receiver, a wedged echo is terminal, and
/// a missing echo must not wait for a sent update that may have been dropped.
fn wedge_category(error: &matrix_sdk::QueueWedgeError) -> &'static str {
    // Only the variant name is exposed; its payload can carry ids or server text.
    let debug = format!("{error:?}");
    let variant: String = debug
        .chars()
        .take_while(|c| c.is_ascii_alphanumeric() || *c == '_')
        .collect();
    match variant.as_str() {
        "InvalidMimeType" => "unsupported_media",
        "MissingMediaContent" => "media_unavailable",
        "InsecureDevices" | "IdentityViolations" => "unverified_devices",
        "CrossVerificationRequired" => "verification_required",
        "GenericApiError" => "server_refused",
        _ => "action_needed",
    }
}

fn lagged_outcome<'a>(
    echoes: impl IntoIterator<Item = (impl AsRef<str>, Option<&'a str>)>,
    transaction_id: &str,
) -> LaggedOutcome<'a> {
    for (id, category) in echoes {
        if id.as_ref() == transaction_id {
            return category.map_or(LaggedOutcome::Queued, LaggedOutcome::Wedged);
        }
    }
    LaggedOutcome::Gone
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
                Err(tokio::sync::broadcast::error::RecvError::Lagged(_)) => {
                    let Ok((echoes, fresh)) = room.send_queue().subscribe().await else {
                        return send_result(
                            op_id,
                            &room_id,
                            false,
                            false,
                            "failed",
                            "",
                            "queue_unavailable",
                            true,
                            Some(&transaction),
                        );
                    };
                    updates = fresh;
                    if !timelines.lifecycle_current(lifecycle) {
                        return Value::Null;
                    }
                    let snapshot: Vec<(String, Option<&'static str>)> = echoes
                        .iter()
                        .map(|echo| {
                            let category = match &echo.content {
                                matrix_sdk::send_queue::LocalEchoContent::Event {
                                    send_error: Some(error),
                                    ..
                                } => Some(wedge_category(error)),
                                _ => None,
                            };
                            (echo.transaction_id.as_str().to_owned(), category)
                        })
                        .collect();
                    match lagged_outcome(snapshot, &transaction) {
                        LaggedOutcome::Queued => continue,
                        LaggedOutcome::Wedged(category) => {
                            return send_result(
                                op_id,
                                &room_id,
                                false,
                                false,
                                "failed",
                                "",
                                category,
                                true,
                                Some(&transaction),
                            );
                        }
                        LaggedOutcome::Gone => {
                            return send_result(
                                op_id,
                                &room_id,
                                false,
                                false,
                                "indeterminate",
                                "",
                                "lagged",
                                true,
                                Some(&transaction),
                            );
                        }
                    }
                }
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
        assert_eq!(
            ServerRoot::parse("provisional-root"),
            Err(SendRefusal::InvalidRoot)
        );
        let root = ServerRoot::parse("$root:example.org").expect("server root");
        assert_eq!(root.as_str(), "$root:example.org");
        assert_eq!(
            encoded_change_content(&root, DOC_UUID, ACTOR_NONCE, &[b"change".to_vec()])
                .expect("encode")["m.relates_to"]["event_id"],
            "$root:example.org"
        );
    }

    #[test]
    fn production_encoding_refuses_oversized_and_malformed_batches() {
        let root = ServerRoot::parse("$root:example.org").unwrap();
        let many = vec![vec![1u8]; MAX_BATCH_CHANGES + 1];
        assert_eq!(
            encoded_change_content(&root, DOC_UUID, ACTOR_NONCE, &many),
            Err(SendRefusal::TooManyChanges)
        );
        let oversized = vec![vec![0u8; MAX_BATCH_BYTES + 1]];
        assert_eq!(
            encoded_change_content(&root, DOC_UUID, ACTOR_NONCE, &oversized),
            Err(SendRefusal::ChangeTooLarge)
        );
        assert_eq!(
            decode_changes(&["not base64!".to_owned()]),
            Err(SendRefusal::Malformed)
        );
    }

    #[test]
    fn lagged_snapshot_after_flooding_reconciles_one_send() {
        let mut echoes: Vec<(String, Option<&str>)> = (0..40)
            .map(|index| (format!("other-{index}"), None))
            .collect();
        echoes.push(("txn-ours".to_owned(), None));
        assert_eq!(
            lagged_outcome(echoes.clone(), "txn-ours"),
            LaggedOutcome::Queued
        );

        let mut wedged = echoes.clone();
        wedged.last_mut().expect("ours").1 = Some("network");
        assert_eq!(
            lagged_outcome(wedged, "txn-ours"),
            LaggedOutcome::Wedged("network")
        );
        assert_eq!(lagged_outcome(echoes, "txn-missing"), LaggedOutcome::Gone);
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
        let mut batches: Vec<Vec<Vec<u8>>> = Vec::new();
        let mut current: Vec<Vec<u8>> = Vec::new();
        let mut bytes = 0usize;
        for change in &changes {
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
    fn durable_root_emits_queued_then_one_sent_terminal() {
        use matrix_sdk::ruma::{api::client::sync::sync_events::v5, event_id, room_id};
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use matrix_sdk_base::RequestedRequiredStates;
        use std::time::{Duration, Instant};

        fn raw<T>(value: Value) -> Raw<T> {
            Raw::from_json_string(value.to_string()).unwrap()
        }

        let room = room_id!("!product:localhost");
        let rt = tokio::runtime::Runtime::new().expect("runtime");
        let (server, client) = rt.block_on(async {
            let server = MatrixMockServer::new().await;
            server.mock_room_state_encryption().plain().mount().await;
            server
                .mock_room_send()
                .ok(event_id!("$root:localhost"))
                .mount()
                .await;
            let client = server.client_builder().build().await;
            let me = client.user_id().unwrap().to_string();
            let mut response = v5::Response::new("pos-1".to_owned());
            let mut entry = v5::response::Room::default();
            entry.required_state = vec![
                raw(json!({
                    "type": "m.room.create", "state_key": "", "sender": me,
                    "event_id": "$create", "origin_server_ts": 1_700_000_000_000u64,
                    "content": { "creator": me, "room_version": "10" },
                })),
                raw(json!({
                    "type": "m.room.member", "state_key": &me, "sender": me,
                    "event_id": "$me", "origin_server_ts": 1_700_000_000_000u64,
                    "content": { "membership": "join" },
                })),
            ];
            response.rooms.insert(room.to_owned(), entry);
            client
                .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
                .await
                .expect("sync processed");
            (server, client)
        });
        let dir =
            std::env::temp_dir().join(format!("lightning-document-send-{}", std::process::id()));
        let bridge = crate::RustClient::new(dir).expect("bridge");
        *bridge.client.lock().unwrap() = Some(client);
        let content =
            crate::product_document_content(DOC_UUID, "Meeting notes", ACTOR_NONCE, "AAAA");
        crate::send_typed_product_event(
            &bridge,
            "org.lightning.document",
            room.to_string(),
            content,
            None,
            4242,
        )
        .expect("admitted");

        let started = Instant::now();
        let results = loop {
            let mut found = Vec::new();
            for queue in [&bridge.events, &bridge.command_events] {
                let guard = queue.lock().unwrap();
                for raw in guard.iter() {
                    if let Ok(value) = serde_json::from_str::<Value>(raw) {
                        if value["type"] == json!("product_event_result")
                            && value["op_id"] == json!(4242)
                        {
                            found.push(value);
                        }
                    }
                }
            }
            if found.iter().any(|value| value["terminal"] == json!(true)) {
                break found;
            }
            assert!(
                started.elapsed() < Duration::from_secs(30),
                "no terminal document result: {found:?}"
            );
            std::thread::sleep(Duration::from_millis(20));
        };

        let queued: Vec<_> = results
            .iter()
            .filter(|value| value["stage"] == json!("queued"))
            .collect();
        let terminal: Vec<_> = results
            .iter()
            .filter(|value| value["terminal"] == json!(true))
            .collect();
        assert_eq!(queued.len(), 1, "{results:?}");
        assert_eq!(queued[0]["shared"], json!(false));
        assert_eq!(queued[0]["terminal"], json!(false));
        assert_eq!(terminal.len(), 1, "{results:?}");
        assert_eq!(terminal[0]["stage"], json!("sent"));
        assert_eq!(terminal[0]["shared"], json!(true));
        assert_eq!(terminal[0]["event_id"], json!("$root:localhost"));
        drop(bridge);
        drop(server);
        drop(rt);
    }
}
