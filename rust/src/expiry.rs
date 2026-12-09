//! Correlated redaction of the account's own already-sent events.
//!
//! Unlike the interactive path this needs no open timeline: the event is
//! fetched through the SDK, its outer sender is checked against the session,
//! and only then is `Room::redact` sent.

use matrix_sdk::{Client, RoomState};
use serde_json::json;
use std::sync::Arc;

use crate::timeline::TimelineRegistry;
use crate::EventQueueRef;

pub(crate) const LOOKUP_TIMEOUT: std::time::Duration =
    std::time::Duration::from_secs(15);

fn redaction_failure(err: &matrix_sdk::HttpError) -> (&'static str, Option<u64>) {
    (
        crate::timeline::redaction_error_category(
            err.client_api_error_kind(),
            &err.to_string(),
        ),
        crate::timeline::redaction_retry_after_ms(err),
    )
}

fn fetch_failure(err: &matrix_sdk::Error) -> &'static str {
    crate::rooms::classify_room_error(&err.to_string())
}

#[allow(clippy::too_many_arguments)]
fn finish(
    events: &EventQueueRef,
    timelines: &TimelineRegistry,
    lifecycle: u64,
    op_id: u64,
    room_id: &str,
    event_id: &str,
    ok: bool,
    category: &str,
    retry_after_ms: Option<u64>,
) {
    if !timelines.lifecycle_current(lifecycle) {
        return;
    }
    let mut payload = json!({
        "type": "scheduled_redaction_finished",
        "op_id": op_id,
        "lifecycle": lifecycle,
        "room_id": room_id,
        "event_id": event_id,
        "ok": ok,
        "category": category,
    });
    if let Some(ms) = retry_after_ms {
        payload["retry_after_ms"] = ms.into();
    }
    crate::enqueue(events, payload);
}

#[allow(clippy::too_many_arguments)]
pub(crate) async fn redact_own_scheduled(
    client: Client,
    events: EventQueueRef,
    timelines: Arc<TimelineRegistry>,
    room_id: String,
    event_id: String,
    op_id: u64,
    lifecycle: u64,
) {
    if !timelines.lifecycle_current(lifecycle) {
        return;
    }
    {
        let Some(room) = matrix_sdk::ruma::RoomId::parse(&room_id)
            .ok()
            .and_then(|id| client.get_room(&id))
            .filter(|room| room.state() == RoomState::Joined)
        else {
            finish(&events, &timelines, lifecycle, op_id, &room_id, &event_id,
                   false, "not_joined", None);
            return;
        };
        let Ok(target) = matrix_sdk::ruma::EventId::parse(&event_id) else {
            finish(&events, &timelines, lifecycle, op_id, &room_id, &event_id,
                   false, "rejected", None);
            return;
        };
        let loaded = tokio::time::timeout(
            LOOKUP_TIMEOUT,
            room.load_or_fetch_event(&target, None),
        )
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let event = match loaded {
            Err(_) => {
                finish(&events, &timelines, lifecycle, op_id, &room_id,
                       &event_id, false, "timeout", None);
                return;
            }
            Ok(Err(err)) => {
                finish(&events, &timelines, lifecycle, op_id, &room_id,
                       &event_id, false, fetch_failure(&err), None);
                return;
            }
            Ok(Ok(event)) => event,
        };
        let Ok(raw) = event.raw().deserialize_as::<serde_json::Value>() else {
            finish(&events, &timelines, lifecycle, op_id, &room_id, &event_id,
                   false, "rejected", None);
            return;
        };
        if raw.get("event_id").and_then(|v| v.as_str()) != Some(target.as_str()) {
            finish(&events, &timelines, lifecycle, op_id, &room_id, &event_id,
                   false, "rejected", None);
            return;
        }
        if raw.get("state_key").is_some() {
            finish(&events, &timelines, lifecycle, op_id, &room_id, &event_id,
                   false, "rejected", None);
            return;
        }
        if let Some(event_room) = raw.get("room_id").and_then(|v| v.as_str()) {
            if event_room != room.room_id().as_str() {
                finish(&events, &timelines, lifecycle, op_id, &room_id,
                       &event_id, false, "rejected", None);
                return;
            }
        }
        let sender = raw.get("sender").and_then(|v| v.as_str()).unwrap_or("");
        if sender != room.own_user_id().as_str() {
            finish(&events, &timelines, lifecycle, op_id, &room_id, &event_id,
                   false, "not_own", None);
            return;
        }
        if raw
            .get("unsigned")
            .and_then(|u| u.get("redacted_because"))
            .is_some()
        {
            finish(&events, &timelines, lifecycle, op_id, &room_id, &event_id,
                   true, "already_redacted", None);
            return;
        }
        let result = room.redact(&target, None, None).await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        match result {
            Ok(_) => finish(&events, &timelines, lifecycle, op_id, &room_id,
                            &event_id, true, "", None),
            Err(err) => {
                let (category, retry) = redaction_failure(&err);
                finish(&events, &timelines, lifecycle, op_id, &room_id,
                       &event_id, false, category, retry);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use matrix_sdk::config::RequestConfig;
    use matrix_sdk::deserialized_responses::TimelineEvent;
    use matrix_sdk::ruma::{
        api::client::sync::sync_events::v5, api::MatrixVersion,
        event_id, room_id, serde::Raw,
    };
    use matrix_sdk::test_utils::mocks::MatrixMockServer;
    use matrix_sdk_base::RequestedRequiredStates;
    use serde_json::{json, Value};
    use std::collections::VecDeque;
    use std::io::{Read, Write};
    use std::net::{SocketAddr, TcpListener, TcpStream};
    use std::sync::atomic::{AtomicBool, Ordering};
    use std::sync::{Arc, Condvar, Mutex};
    use std::time::{Duration, Instant};

    const ROOM: &str = "!scheduled:localhost";
    const EVENT: &str = "$mine:scheduled";
    const OWN: &str = "@example:localhost";

    fn runtime() -> tokio::runtime::Runtime {
        tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("test runtime")
    }

    fn queue() -> EventQueueRef {
        Arc::new(Mutex::new(VecDeque::new()))
    }

    fn message(id: &str, sender: &str) -> Value {
        json!({
            "type": "m.room.message",
            "event_id": id,
            "sender": sender,
            "origin_server_ts": 1_700_000_000_000u64,
            "content": {"msgtype": "m.text", "body": "scheduled"},
        })
    }

    fn encrypted(id: &str, sender: &str) -> Value {
        json!({
            "type": "m.room.encrypted",
            "event_id": id,
            "sender": sender,
            "origin_server_ts": 1_700_000_000_000u64,
            "content": {
                "algorithm": "m.megolm.v1.aes-sha2",
                "ciphertext": "AA",
                "sender_key": "sender-key",
                "session_id": "session-id",
                "device_id": "DEVICEID",
            },
        })
    }

    fn redacted(redactor: &str) -> Value {
        json!({
            "type": "m.room.redaction",
            "event_id": "$old-redaction:scheduled",
            "sender": redactor,
            "origin_server_ts": 1_700_000_000_001u64,
            "content": {"redacts": "$mine:scheduled"},
        })
    }

    fn served(value: &Value) -> TimelineEvent {
        TimelineEvent::from_plaintext(
            Raw::from_json_string(value.to_string()).expect("raw event"),
        )
    }

    fn take(events: &EventQueueRef) -> Option<Value> {
        events.lock().ok()?.iter().find_map(|raw| {
            let value: Value = serde_json::from_str(raw).ok()?;
            (value["type"] == "scheduled_redaction_finished").then_some(value)
        })
    }

    async fn wait_for(events: &EventQueueRef) -> Value {
        let deadline = Instant::now() + Duration::from_secs(5);
        loop {
            if let Some(value) = take(events) {
                return value;
            }
            assert!(Instant::now() < deadline, "no scheduled_redaction_finished");
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    }

    fn event_json(value: &Value) -> String {
        value.to_string()
    }

    fn json_error(status: u16, body: Value) -> (u16, String) {
        (status, body.to_string())
    }

    type Handler = dyn Fn(&str) -> (u16, String) + Send + Sync + 'static;

    struct Loopback {
        addr: SocketAddr,
        requests: Arc<Mutex<Vec<String>>>,
        stop: Arc<AtomicBool>,
        thread: Option<std::thread::JoinHandle<()>>,
    }

    impl Drop for Loopback {
        fn drop(&mut self) {
            self.stop.store(true, Ordering::SeqCst);
            let _ = TcpStream::connect(self.addr);
            if let Some(thread) = self.thread.take() {
                let _ = thread.join();
            }
        }
    }

    fn loopback<F>(handler: F) -> Loopback
    where
        F: Fn(&str) -> (u16, String) + Send + Sync + 'static,
    {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind loopback");
        let addr = listener.local_addr().expect("loopback addr");
        let requests = Arc::new(Mutex::new(Vec::new()));
        let stop = Arc::new(AtomicBool::new(false));
        let handler: Arc<Handler> = Arc::new(handler);
        let seen = Arc::clone(&requests);
        let halt = Arc::clone(&stop);
        let thread = std::thread::spawn(move || {
            while !halt.load(Ordering::SeqCst) {
                let Ok((mut stream, _)) = listener.accept() else { break };
                let handler = Arc::clone(&handler);
                let seen = Arc::clone(&seen);
                std::thread::spawn(move || {
                    let Some(head) = read_head(&mut stream) else { return };
                    let line = head.lines().next().unwrap_or("").to_owned();
                    seen.lock().expect("requests").push(line.clone());
                    let (status, body) = handler(&line);
                    write_response(&mut stream, status, &body);
                });
            }
        });
        Loopback { addr, requests, stop, thread: Some(thread) }
    }

    fn read_head(stream: &mut TcpStream) -> Option<String> {
        let mut buf = Vec::new();
        let mut chunk = [0u8; 1024];
        loop {
            let read = stream.read(&mut chunk).ok()?;
            if read == 0 {
                break;
            }
            buf.extend_from_slice(&chunk[..read]);
            if buf.windows(4).any(|w| w == b"\r\n\r\n") {
                break;
            }
        }
        Some(String::from_utf8_lossy(&buf).into_owned())
    }

    fn write_response(stream: &mut TcpStream, status: u16, body: &str) {
        let reason = match status {
            200 => "OK",
            403 => "Forbidden",
            429 => "Too Many Requests",
            _ => "Not Found",
        };
        let head = format!(
            "HTTP/1.1 {status} {reason}\r\nContent-Type: application/json\r\n\
             Content-Length: {}\r\nConnection: close\r\n\r\n",
            body.len(),
        );
        let _ = stream.write_all(head.as_bytes());
        let _ = stream.write_all(body.as_bytes());
    }

    async fn client_for(server: &Loopback) -> Client {
        let client = Client::builder()
            .homeserver_url(format!("http://{}", server.addr))
            .server_versions([MatrixVersion::V1_12])
            .request_config(RequestConfig::new().disable_retry())
            .build()
            .await
            .expect("test client");
        matrix_sdk::test_utils::set_client_session(&client).await;
        client.event_cache().subscribe().expect("event cache");
        let mut response = v5::Response::new("s".to_owned());
        response
            .rooms
            .insert(room_id!("!scheduled:localhost").to_owned(),
                    v5::response::Room::default());
        client
            .process_sliding_sync_test_helper(
                &response,
                &RequestedRequiredStates::default(),
            )
            .await
            .expect("joined room");
        client
    }

    fn harness(events: &EventQueueRef) -> Arc<TimelineRegistry> {
        Arc::new(TimelineRegistry::new(Arc::clone(events)))
    }

    #[test]
    fn scheduled_redact_an_own_event_sends_one_redaction() {
        let rt = runtime();
        rt.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server
                .sync_joined_room(&client, room_id!("!scheduled:localhost"))
                .await;
            server
                .mock_room_event()
                .ok(served(&message(EVENT, OWN)))
                .expect(1)
                .mount()
                .await;
            server
                .mock_room_redact()
                .ok(event_id!("$redaction:scheduled"))
                .expect(1)
                .mount()
                .await;
            let events = queue();
            let timelines = harness(&events);
            let lifecycle = timelines.lifecycle();
            tokio::spawn(redact_own_scheduled(
                client,
                Arc::clone(&events),
                timelines,
                ROOM.to_owned(),
                EVENT.to_owned(),
                7,
                lifecycle,
            ));
            let payload = wait_for(&events).await;
            assert_eq!(payload["op_id"], json!(7));
            assert_eq!(payload["lifecycle"], json!(lifecycle));
            assert_eq!(payload["room_id"], json!(ROOM));
            assert_eq!(payload["event_id"], json!(EVENT));
            assert_eq!(payload["ok"], json!(true));
            assert_eq!(payload["category"], json!(""));
            assert!(payload.get("retry_after_ms").is_none());
        });
    }

    #[test]
    fn scheduled_redact_another_senders_event_is_not_own() {
        let rt = runtime();
        rt.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server
                .sync_joined_room(&client, room_id!("!scheduled:localhost"))
                .await;
            server
                .mock_room_event()
                .ok(served(&message("$theirs:scheduled", "@mallory:localhost")))
                .expect(1)
                .mount()
                .await;
            server
                .mock_room_redact()
                .ok(event_id!("$redaction:scheduled"))
                .expect(0)
                .mount()
                .await;
            let events = queue();
            let timelines = harness(&events);
            let lifecycle = timelines.lifecycle();
            tokio::spawn(redact_own_scheduled(
                client,
                Arc::clone(&events),
                timelines,
                ROOM.to_owned(),
                "$theirs:scheduled".to_owned(),
                8,
                lifecycle,
            ));
            let payload = wait_for(&events).await;
            assert_eq!(payload["ok"], json!(false));
            assert_eq!(payload["category"], json!("not_own"));
        });
    }

    #[test]
    fn scheduled_redact_an_already_redacted_event_sends_nothing() {
        let rt = runtime();
        rt.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server
                .sync_joined_room(&client, room_id!("!scheduled:localhost"))
                .await;
            let mut event = message(EVENT, OWN);
            event["unsigned"] = json!({
                "redacted_because": redacted(OWN),
            });
            server
                .mock_room_event()
                .ok(served(&event))
                .expect(1)
                .mount()
                .await;
            server
                .mock_room_redact()
                .ok(event_id!("$redaction:scheduled"))
                .expect(0)
                .mount()
                .await;
            let events = queue();
            let timelines = harness(&events);
            let lifecycle = timelines.lifecycle();
            tokio::spawn(redact_own_scheduled(
                client,
                Arc::clone(&events),
                timelines,
                ROOM.to_owned(),
                EVENT.to_owned(),
                9,
                lifecycle,
            ));
            let payload = wait_for(&events).await;
            assert_eq!(payload["ok"], json!(true));
            assert_eq!(payload["category"], json!("already_redacted"));
        });
    }

    #[test]
    fn scheduled_redact_a_mismatched_response_is_refused() {
        let rt = runtime();
        rt.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server
                .sync_joined_room(&client, room_id!("!scheduled:localhost"))
                .await;
            server
                .mock_room_event()
                .ok(served(&message("$other:scheduled", OWN)))
                .expect(1)
                .mount()
                .await;
            server
                .mock_room_redact()
                .ok(event_id!("$redaction:scheduled"))
                .expect(0)
                .mount()
                .await;
            let events = queue();
            let timelines = harness(&events);
            let lifecycle = timelines.lifecycle();
            tokio::spawn(redact_own_scheduled(
                client,
                Arc::clone(&events),
                timelines,
                ROOM.to_owned(),
                EVENT.to_owned(),
                10,
                lifecycle,
            ));
            let payload = wait_for(&events).await;
            assert_eq!(payload["ok"], json!(false));
            assert_eq!(payload["category"], json!("rejected"));
        });
    }

    #[test]
    fn scheduled_redact_an_owned_state_event_is_refused() {
        let rt = runtime();
        rt.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server
                .sync_joined_room(&client, room_id!("!scheduled:localhost"))
                .await;
            let mut event = message(EVENT, OWN);
            event["type"] = json!("m.room.topic");
            event["state_key"] = json!("");
            server
                .mock_room_event()
                .ok(served(&event))
                .expect(1)
                .mount()
                .await;
            server
                .mock_room_redact()
                .ok(event_id!("$redaction:scheduled"))
                .expect(0)
                .mount()
                .await;
            let events = queue();
            let timelines = harness(&events);
            let lifecycle = timelines.lifecycle();
            tokio::spawn(redact_own_scheduled(
                client,
                Arc::clone(&events),
                timelines,
                ROOM.to_owned(),
                EVENT.to_owned(),
                11,
                lifecycle,
            ));
            let payload = wait_for(&events).await;
            assert_eq!(payload["ok"], json!(false));
            assert_eq!(payload["category"], json!("rejected"));
        });
    }

    #[test]
    fn scheduled_redact_a_response_for_another_room_is_refused() {
        let rt = runtime();
        rt.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server
                .sync_joined_room(&client, room_id!("!scheduled:localhost"))
                .await;
            let mut event = message(EVENT, OWN);
            event["room_id"] = json!("!elsewhere:localhost");
            server
                .mock_room_event()
                .ok(served(&event))
                .expect(1)
                .mount()
                .await;
            server
                .mock_room_redact()
                .ok(event_id!("$redaction:scheduled"))
                .expect(0)
                .mount()
                .await;
            let events = queue();
            let timelines = harness(&events);
            let lifecycle = timelines.lifecycle();
            tokio::spawn(redact_own_scheduled(
                client,
                Arc::clone(&events),
                timelines,
                ROOM.to_owned(),
                EVENT.to_owned(),
                12,
                lifecycle,
            ));
            let payload = wait_for(&events).await;
            assert_eq!(payload["ok"], json!(false));
            assert_eq!(payload["category"], json!("rejected"));
        });
    }

    #[test]
    fn scheduled_redact_an_encrypted_own_event_uses_the_outer_sender() {
        let rt = runtime();
        rt.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server
                .sync_joined_room(&client, room_id!("!scheduled:localhost"))
                .await;
            server
                .mock_room_event()
                .ok(served(&encrypted(EVENT, OWN)))
                .expect(1)
                .mount()
                .await;
            server
                .mock_room_redact()
                .ok(event_id!("$redaction:scheduled"))
                .expect(1)
                .mount()
                .await;
            let events = queue();
            let timelines = harness(&events);
            let lifecycle = timelines.lifecycle();
            tokio::spawn(redact_own_scheduled(
                client,
                Arc::clone(&events),
                timelines,
                ROOM.to_owned(),
                EVENT.to_owned(),
                13,
                lifecycle,
            ));
            let payload = wait_for(&events).await;
            assert_eq!(payload["ok"], json!(true));
            assert_eq!(payload["category"], json!(""));
        });
    }

    #[test]
    fn scheduled_redact_an_encrypted_foreign_event_is_not_own() {
        let rt = runtime();
        rt.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server
                .sync_joined_room(&client, room_id!("!scheduled:localhost"))
                .await;
            server
                .mock_room_event()
                .ok(served(&encrypted(EVENT, "@mallory:localhost")))
                .expect(1)
                .mount()
                .await;
            server
                .mock_room_redact()
                .ok(event_id!("$redaction:scheduled"))
                .expect(0)
                .mount()
                .await;
            let events = queue();
            let timelines = harness(&events);
            let lifecycle = timelines.lifecycle();
            tokio::spawn(redact_own_scheduled(
                client,
                Arc::clone(&events),
                timelines,
                ROOM.to_owned(),
                EVENT.to_owned(),
                14,
                lifecycle,
            ));
            let payload = wait_for(&events).await;
            assert_eq!(payload["ok"], json!(false));
            assert_eq!(payload["category"], json!("not_own"));
        });
    }

    #[test]
    fn scheduled_redact_missing_event_reports_not_found() {
        let rt = runtime();
        rt.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server
                .sync_joined_room(&client, room_id!("!scheduled:localhost"))
                .await;
            let events = queue();
            let timelines = harness(&events);
            let lifecycle = timelines.lifecycle();
            tokio::spawn(redact_own_scheduled(
                client,
                Arc::clone(&events),
                timelines,
                ROOM.to_owned(),
                "$missing:scheduled".to_owned(),
                15,
                lifecycle,
            ));
            let payload = wait_for(&events).await;
            assert_eq!(payload["ok"], json!(false));
            assert_eq!(payload["category"], json!("not_found"));
        });
    }

    #[test]
    fn scheduled_redact_403_response_is_forbidden() {
        let rt = runtime();
        rt.block_on(async {
            let server = loopback(|line| {
                if line.starts_with("GET ") {
                    (200, event_json(&message(EVENT, OWN)))
                } else if line.starts_with("PUT ") {
                    json_error(403, json!({
                        "errcode": "M_FORBIDDEN",
                        "error": "not allowed",
                    }))
                } else {
                    (404, "{}".to_owned())
                }
            });
            let client = client_for(&server).await;
            let events = queue();
            let timelines = harness(&events);
            let lifecycle = timelines.lifecycle();
            tokio::spawn(redact_own_scheduled(
                client,
                Arc::clone(&events),
                timelines,
                ROOM.to_owned(),
                EVENT.to_owned(),
                21,
                lifecycle,
            ));
            let payload = wait_for(&events).await;
            assert_eq!(payload["op_id"], json!(21));
            assert_eq!(payload["room_id"], json!(ROOM));
            assert_eq!(payload["event_id"], json!(EVENT));
            assert_eq!(payload["ok"], json!(false));
            assert_eq!(payload["category"], json!("forbidden"));
            assert!(payload.get("retry_after_ms").is_none());
        });
    }

    #[test]
    fn scheduled_redact_429_response_carries_retry_after() {
        let rt = runtime();
        rt.block_on(async {
            let server = loopback(|line| {
                if line.starts_with("GET ") {
                    (200, event_json(&message(EVENT, OWN)))
                } else if line.starts_with("PUT ") {
                    json_error(429, json!({
                        "errcode": "M_LIMIT_EXCEEDED",
                        "error": "slow down",
                        "retry_after_ms": 2500,
                    }))
                } else {
                    (404, "{}".to_owned())
                }
            });
            let client = client_for(&server).await;
            let events = queue();
            let timelines = harness(&events);
            let lifecycle = timelines.lifecycle();
            tokio::spawn(redact_own_scheduled(
                client,
                Arc::clone(&events),
                timelines,
                ROOM.to_owned(),
                EVENT.to_owned(),
                22,
                lifecycle,
            ));
            let payload = wait_for(&events).await;
            assert_eq!(payload["op_id"], json!(22));
            assert_eq!(payload["room_id"], json!(ROOM));
            assert_eq!(payload["event_id"], json!(EVENT));
            assert_eq!(payload["ok"], json!(false));
            assert_eq!(payload["category"], json!("rate_limited"));
            assert_eq!(payload["retry_after_ms"], json!(2500));
        });
    }

    #[test]
    fn scheduled_redact_invalidation_during_lookup_sends_nothing() {
        let rt = runtime();
        rt.block_on(async {
            let gate = Arc::new((Mutex::new(false), Condvar::new()));
            let handler_gate = Arc::clone(&gate);
            let server = loopback(move |line| {
                if line.starts_with("GET ") {
                    let (lock, wake) = &*handler_gate;
                    let mut released = lock.lock().expect("gate");
                    while !*released {
                        released = wake.wait(released).expect("gate wait");
                    }
                    (200, event_json(&message(EVENT, OWN)))
                } else if line.starts_with("PUT ") {
                    (200, json!({"event_id": "$redaction:scheduled"}).to_string())
                } else {
                    (404, "{}".to_owned())
                }
            });
            let client = client_for(&server).await;
            let events = queue();
            let timelines = harness(&events);
            let lifecycle = timelines.lifecycle();
            let task = tokio::spawn(redact_own_scheduled(
                client,
                Arc::clone(&events),
                Arc::clone(&timelines),
                ROOM.to_owned(),
                EVENT.to_owned(),
                23,
                lifecycle,
            ));
            let deadline = Instant::now() + Duration::from_secs(5);
            while !server
                .requests
                .lock()
                .expect("requests")
                .iter()
                .any(|line| line.starts_with("GET "))
            {
                assert!(Instant::now() < deadline, "the lookup never started");
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
            timelines.advance_lifecycle();
            {
                let (lock, wake) = &*gate;
                *lock.lock().expect("gate") = true;
                wake.notify_all();
            }
            task.await.expect("lookup task");
            tokio::time::sleep(Duration::from_millis(150)).await;
            assert!(take(&events).is_none(), "a terminal payload escaped");
            assert!(
                !server
                    .requests
                    .lock()
                    .expect("requests")
                    .iter()
                    .any(|line| line.starts_with("PUT ")),
                "a redaction was sent after invalidation",
            );
        });
    }
}
