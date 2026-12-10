use super::*;
use crate::ectrace::{Counted, Snapshot, Stats};
use crate::pagewalk::{walk_backwards, PageTrace, WalkBudget};
use matrix_sdk::ruma::{api::client::sync::sync_events::v5, room_id, serde::Raw};
use matrix_sdk::test_utils::mocks::{MatrixMockServer, RoomMessagesResponseTemplate};
use matrix_sdk_base::RequestedRequiredStates;
use matrix_sdk_ui::timeline::{Timeline, TimelineBuilder, TimelineFocus};
use std::path::Path;
use std::time::{Duration, Instant};

const ROOM: &str = "!reads:localhost";
const IDLE: Duration = Duration::from_secs(3);
const IDLE_READS_ALLOWED: u64 = 5;

fn message(id: &str, sender: &str, ts: u64) -> serde_json::Value {
    json!({"type": "m.room.message", "event_id": id, "sender": sender, "origin_server_ts": ts,
        "content": {"msgtype": "m.text", "body": id}})
}

fn history() -> Vec<serde_json::Value> {
    let alice = "@alice:localhost";
    let bob = "@bob:localhost";
    let mut ts = 1_000_000u64;
    let mut tick = || {
        ts += 1_000;
        ts
    };
    let mut events = Vec::new();
    for n in 0..40 {
        events.push(message(&format!("$m{n}"), alice, tick()));
    }
    for root in 0..12 {
        for k in 0..3 {
            let mut reply = message(&format!("$t{root}_{k}"), bob, tick());
            reply["content"]["m.relates_to"] = json!({"rel_type": "m.thread",
                "event_id": format!("$m{root}"), "is_falling_back": true,
                "m.in_reply_to": {"event_id": format!("$m{root}")}});
            events.push(reply);
        }
    }
    for n in 0..6 {
        let mut reply = message(&format!("$r{n}"), bob, tick());
        let target = if n < 4 { format!("$m{}", 20 + n) } else { "$uncached".to_owned() };
        reply["content"]["m.relates_to"] = json!({"m.in_reply_to": {"event_id": target}});
        events.push(reply);
    }
    for n in 0..4 {
        let mut edit = message(&format!("$e{n}"), alice, tick());
        edit["content"]["m.new_content"] = json!({"msgtype": "m.text", "body": "edited"});
        edit["content"]["m.relates_to"] =
            json!({"rel_type": "m.replace", "event_id": format!("$m{}", 30 + n)});
        events.push(edit);
    }
    for n in 0..6 {
        events.push(json!({"type": "m.reaction", "event_id": format!("$x{n}"), "sender": bob,
            "origin_server_ts": tick(),
            "content": {"m.relates_to": {"rel_type": "m.annotation", "event_id": "$m35",
                "key": format!("{n}")}}}));
    }
    events
}

async fn counted_client(server: &MatrixMockServer, dir: &std::path::Path, stats: Arc<Stats>) -> Client {
    let store = Arc::new(matrix_sdk::SqliteEventCacheStore::open(dir, None).await.unwrap());
    let config = matrix_sdk::config::StoreConfig::new(
        matrix_sdk::cross_process_lock::CrossProcessLockConfig::SingleProcess,
    )
    .event_cache_store(Arc::new(Counted::new(store, stats)));
    let client = server
        .client_builder()
        .on_builder(move |b| {
            b.store_config(config).with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    client.event_cache().subscribe().unwrap();
    client
}

async fn sync_history(client: &Client) {
    let mut response = v5::Response::new("1".to_owned());
    let mut room = v5::response::Room::default();
    room.timeline = history()
        .into_iter()
        .map(|v| Raw::from_json_string(v.to_string()).unwrap())
        .collect();
    response.rooms.insert(room_id!("!reads:localhost").to_owned(), room);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();
    let room = client.get_room(room_id!("!reads:localhost")).unwrap();
    let (cache, _handles) = room.event_cache().await.unwrap();
    let last = EventId::parse("$x5").unwrap();
    let deadline = Instant::now() + Duration::from_secs(5);
    while cache.find_event(&last).await.unwrap().is_none() {
        assert!(Instant::now() < deadline, "the history never reached the event cache");
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
}

async fn wait_for(events: &EventQueue, kind: &str) {
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        let seen = {
            let mut queue = events.lock().unwrap();
            let mut seen = false;
            while let Some(raw) = queue.pop_front() {
                if serde_json::from_str::<serde_json::Value>(&raw).unwrap()["type"] == kind {
                    seen = true;
                }
            }
            seen
        };
        if seen {
            return;
        }
        assert!(Instant::now() < deadline, "no {kind} was emitted");
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
}

/// What the store was asked while nothing happened: no sync, no user input.
async fn idle_reads(stats: &Stats) -> (Snapshot, String) {
    tokio::time::sleep(Duration::from_millis(1500)).await;
    let before = stats.snapshot();
    assert!(before.reads() > 0, "the probe saw no store reads at all, so it cannot see a storm");
    let _ = stats.take_top();
    tokio::time::sleep(IDLE).await;
    let delta = stats.snapshot().since(&before);
    let (top, distinct) = stats.take_top();
    (delta, crate::ectrace::trace_line(IDLE.as_secs(), &delta, &top, distinct))
}

fn scratch(name: &str) -> std::path::PathBuf {
    let dir = std::env::temp_dir().join(format!("lightning-ec-reads-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    dir
}

#[test]
fn an_open_room_leaves_the_event_cache_store_alone_while_idle() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let dir = scratch("room");
    let stats = Arc::new(Stats::default());
    let (_server, client) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = counted_client(&server, &dir, Arc::clone(&stats)).await;
        sync_history(&client).await;
        (server, client)
    });
    let events: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
    registry.open_room(&runtime, client.clone(), ROOM.to_owned());
    let (delta, line) = runtime.block_on(async {
        wait_for(&events, "timeline_reset").await;
        idle_reads(&stats).await
    });
    let _ = std::fs::remove_dir_all(&dir);
    assert!(delta.reads() <= IDLE_READS_ALLOWED, "an idle open room kept reading: {line}");
}

#[test]
fn an_open_thread_list_leaves_the_event_cache_store_alone_while_idle() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let dir = scratch("list");
    let stats = Arc::new(Stats::default());
    let (_server, client) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = counted_client(&server, &dir, Arc::clone(&stats)).await;
        sync_history(&client).await;
        (server, client)
    });
    let events: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
    registry.open_room(&runtime, client.clone(), ROOM.to_owned());
    registry.thread_list_gen.store(1, Ordering::SeqCst);
    *registry.active_thread_list.lock().unwrap() = Some(ActiveThreadList {
        room_id: ROOM.to_owned(),
        list_gen: 1,
        service: None,
        tally: Arc::default(),
        task: None,
        pagination_busy: Arc::new(AtomicBool::new(false)),
    });
    let lifecycle = registry.lifecycle_gen.load(Ordering::SeqCst);
    let (delta, line) = runtime.block_on(async {
        wait_for(&events, "timeline_reset").await;
        let task = tokio::spawn(open_thread_list_task(
            Arc::clone(&registry), client.clone(), ROOM.to_owned(), 1, lifecycle,
            Arc::clone(&events)));
        wait_for(&events, "thread_list_reset").await;
        let measured = idle_reads(&stats).await;
        task.abort();
        measured
    });
    let _ = std::fs::remove_dir_all(&dir);
    assert!(delta.reads() <= IDLE_READS_ALLOWED, "an idle thread list kept reading: {line}");
}

#[test]
fn an_open_thread_leaves_the_event_cache_store_alone_while_idle() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let dir = scratch("thread");
    let stats = Arc::new(Stats::default());
    let (_server, client) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = counted_client(&server, &dir, Arc::clone(&stats)).await;
        sync_history(&client).await;
        (server, client)
    });
    let events: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
    registry.open_room(&runtime, client.clone(), ROOM.to_owned());
    registry.thread_gen.store(1, Ordering::SeqCst);
    registry.thread_views.lock().unwrap().insert((ROOM.to_owned(), "$m0".to_owned()), ActiveThread {
        room_id: ROOM.to_owned(),
        root_event_id: "$m0".to_owned(),
        thread_gen: 1,
        timeline: None,
        task: None,
        pagination_busy: Arc::new(AtomicBool::new(false)),
        reached_start: Arc::new(AtomicBool::new(false)),
        clear_epoch: Arc::new(AtomicU64::new(0)),
    });
    let lifecycle = registry.lifecycle_gen.load(Ordering::SeqCst);
    let (delta, line) = runtime.block_on(async {
        wait_for(&events, "timeline_reset").await;
        let task = tokio::spawn(open_thread_task(
            Arc::clone(&registry), client.clone(), ROOM.to_owned(), "$m0".to_owned(), 1,
            lifecycle, Arc::clone(&events)));
        wait_for(&events, "thread_reset").await;
        let measured = idle_reads(&stats).await;
        task.abort();
        measured
    });
    let _ = std::fs::remove_dir_all(&dir);
    assert!(delta.reads() <= IDLE_READS_ALLOWED, "an idle open thread kept reading: {line}");
}

async fn fu170_persistent_client(
    server: &MatrixMockServer,
    dir: &Path,
    stats: Arc<Stats>,
) -> Client {
    let config = matrix_sdk::SqliteStoreConfig::new(dir);
    let state = Arc::new(
        matrix_sdk::SqliteStateStore::open_with_config(&config).await.unwrap(),
    );
    let event_cache = Arc::new(
        matrix_sdk::SqliteEventCacheStore::open_with_config(&config).await.unwrap(),
    );
    let stores = matrix_sdk::config::StoreConfig::new(
        matrix_sdk::cross_process_lock::CrossProcessLockConfig::SingleProcess,
    )
    .state_store(state)
    .event_cache_store(Arc::new(Counted::new(event_cache, stats)));
    let client = server
        .client_builder()
        .on_builder(move |builder| builder.store_config(stores))
        .build()
        .await;
    client.event_cache().subscribe().unwrap();
    client
}

async fn fu170_sync_limited_newest(client: &Client) {
    let mut response = v5::Response::new("1".to_owned());
    let mut room = v5::response::Room::default();
    room.timeline = vec![Raw::from_json_string(
        message("$newest", "@alice:localhost", 2_000).to_string(),
    )
    .unwrap()];
    room.limited = true;
    room.prev_batch = Some("p1".to_owned());
    response.rooms.insert(room_id!("!reads:localhost").to_owned(), room);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();
}

fn fu170_older_page() -> Vec<Raw<matrix_sdk::ruma::events::AnyTimelineEvent>> {
    let create = json!({
        "type": "m.room.create", "state_key": "", "sender": "@alice:localhost",
        "event_id": "$create", "origin_server_ts": 500,
        "content": { "creator": "@alice:localhost", "room_version": "10" },
    });
    [message("$older", "@alice:localhost", 1_000), create]
        .into_iter()
        .map(|event| Raw::from_json_string(event.to_string()).unwrap())
        .collect()
}

async fn messages_requests(server: &MatrixMockServer) -> usize {
    server
        .server()
        .received_requests()
        .await
        .unwrap_or_default()
        .iter()
        .filter(|request| request.url.path().ends_with("/messages"))
        .count()
}

async fn fu170_take_trace_line(events: &EventQueue) -> String {
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        let found = {
            let mut queue = events.lock().unwrap();
            let mut found = None;
            while let Some(raw) = queue.pop_front() {
                let value: serde_json::Value = serde_json::from_str(&raw).unwrap();
                if value["type"] == "rust_trace" {
                    let line = value["line"].as_str().unwrap_or_default().to_owned();
                    if line.starts_with("timeline-cache page") {
                        found = Some(line);
                    }
                }
            }
            found
        };
        if let Some(line) = found {
            return line;
        }
        assert!(Instant::now() < deadline, "no timeline-cache page was emitted");
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
}

async fn take_event(events: &EventQueue, kind: &str) -> serde_json::Value {
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        let found = {
            let mut queue = events.lock().unwrap();
            let mut found = None;
            while let Some(raw) = queue.pop_front() {
                let value: serde_json::Value = serde_json::from_str(&raw).unwrap();
                if value["type"] == kind {
                    found = Some(value);
                }
            }
            found
        };
        if let Some(value) = found {
            return value;
        }
        assert!(Instant::now() < deadline, "no {kind} was emitted");
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
}

fn messages_page(
    events: Vec<serde_json::Value>,
    end: Option<&str>,
) -> RoomMessagesResponseTemplate {
    let page = RoomMessagesResponseTemplate::default().events(
        events
            .into_iter()
            .map(|value| Raw::from_json_string(value.to_string()).unwrap())
            .collect::<Vec<_>>(),
    );
    match end {
        Some(token) => page.end_token(token),
        None => page,
    }
}

async fn persistent_client(server: &MatrixMockServer, dir: &std::path::Path) -> Client {
    let client = server
        .client_builder()
        .on_builder(|builder| {
            builder.sqlite_store(dir, None).with_threading_support(
                matrix_sdk::ThreadingSupport::Enabled { with_subscriptions: false },
            )
        })
        .build()
        .await;
    client.event_cache().subscribe().unwrap();
    client
}

async fn live_timeline(client: &Client) -> Arc<Timeline> {
    let room = client.get_room(room_id!("!reads:localhost")).expect("the synced room");
    Arc::new(
        TimelineBuilder::new(&room)
            .event_filter(crate::timeline::lightning_event_filter)
            .with_focus(TimelineFocus::Live { hide_threaded_events: true })
            .build()
            .await
            .unwrap(),
    )
}

// The room's newest event arrives in a limited timeline with a gap behind it,
// so the first backward page has to go to the network.
async fn sync_limited_newest(server: &MatrixMockServer, client: &Client) {
    server.sync_joined_room(client, room_id!("!reads:localhost")).await;
    let mut response = v5::Response::new("s1".to_owned());
    let mut room = v5::response::Room::default();
    room.timeline = vec![Raw::from_json_string(
        message("$newest", "@alice:localhost", 5_000).to_string(),
    )
    .unwrap()];
    room.limited = true;
    room.prev_batch = Some("p1".to_owned());
    response.rooms.insert(room_id!("!reads:localhost").to_owned(), room);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();
    let room = client.get_room(room_id!("!reads:localhost")).unwrap();
    let (cache, _handles) = room.event_cache().await.unwrap();
    let deadline = Instant::now() + Duration::from_secs(5);
    while cache.events().await.unwrap().iter().all(|event| {
        event.event_id().map(|id| id.to_string()).as_deref() != Some("$newest")
    }) {
        assert!(Instant::now() < deadline, "the newest event never reached the event cache");
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
}

fn older_page() -> Vec<serde_json::Value> {
    (0..20u64)
        .rev()
        .map(|n| message(&format!("$old{n}"), "@alice:localhost", 1_000 + n))
        .collect()
}

async fn trace_walk(
    timeline: &Arc<Timeline>,
    traces: &EventQueue,
    registry: &TimelineRegistry,
    room_gen: u64,
) -> crate::pagewalk::WalkOutcome {
    let trace = PageTrace { events: Arc::clone(traces), room_gen };
    let claim = registry.start_check_claim(ROOM, 1);
    walk_backwards(
        timeline,
        20,
        WalkBudget { max_pages: 1, max_time: Duration::from_secs(10) },
        || true,
        &claim,
        Some(&trace),
    )
    .await
    .expect("walk")
    .outcome
}

fn take_trace_line(events: &EventQueue) -> String {
    let mut queue = events.lock().unwrap();
    while let Some(raw) = queue.pop_front() {
        let value: serde_json::Value = serde_json::from_str(&raw).unwrap();
        if value["type"] == "rust_trace" {
            let line = value["line"].as_str().unwrap().to_owned();
            if line.starts_with("timeline-pagination") {
                return line;
            }
        }
    }
    panic!("no timeline-pagination trace was emitted");
}

// The room's next limited timeline arrives with a gap in front of the history
// the earlier walk had already stored.
async fn sync_later_limited(client: &Client) {
    let mut response = v5::Response::new("2".to_owned());
    let mut room = v5::response::Room::default();
    room.timeline = vec![Raw::from_json_string(
        message("$tail", "@alice:localhost", 6_000).to_string(),
    )
    .unwrap()];
    room.limited = true;
    room.prev_batch = Some("p3".to_owned());
    response.rooms.insert(room_id!("!reads:localhost").to_owned(), room);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();
    let room = client.get_room(room_id!("!reads:localhost")).unwrap();
    let (cache, _handles) = room.event_cache().await.unwrap();
    let deadline = Instant::now() + Duration::from_secs(5);
    while cache.find_event(&EventId::parse("$tail").unwrap()).await.unwrap().is_none() {
        assert!(Instant::now() < deadline, "the new tail never reached the event cache");
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
}

// Waits for the controller-visible terminal state and returns every trace
// line emitted while it waited.
async fn wait_for_pagination_end(events: &EventQueue) -> Vec<String> {
    let mut traces = Vec::new();
    let deadline = Instant::now() + Duration::from_secs(15);
    loop {
        {
            let mut queue = events.lock().unwrap();
            while let Some(raw) = queue.pop_front() {
                let value: serde_json::Value = serde_json::from_str(&raw).unwrap();
                if value["type"] == "rust_trace" {
                    traces.push(value["line"].as_str().unwrap().to_owned());
                }
                if value["type"] == "timeline_pagination"
                    && (value["state"] == "idle" || value["state"] == "failed")
                {
                    return traces;
                }
            }
        }
        assert!(Instant::now() < deadline, "pagination never reached a terminal state");
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
}

fn production_pagination_traces() -> Vec<String> {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let dir = scratch("gate");
    let stats = Arc::new(Stats::default());
    let (_server, client) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = counted_client(&server, &dir, Arc::clone(&stats)).await;
        sync_limited_newest(&server, &client).await;
        server
            .mock_room_messages()
            .match_from("p1")
            .ok(messages_page(older_page(), Some("p2")))
            .mount()
            .await;
        (server, client)
    });
    let events: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
    registry.open_room(&runtime, client, ROOM.to_owned());
    runtime.block_on(async { wait_for(&events, "timeline_reset").await });
    registry.paginate_back(&runtime, ROOM.to_owned(), 20).unwrap();
    let traces = runtime.block_on(async { wait_for_pagination_end(&events).await });
    let _ = std::fs::remove_dir_all(&dir);
    traces
}

#[test]
fn a_network_back_pagination_emits_its_source_events_and_elapsed_time() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let dir = scratch("trace-network");
    let stats = Arc::new(Stats::default());
    let (line, outcome) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = counted_client(&server, &dir, Arc::clone(&stats)).await;
        sync_limited_newest(&server, &client).await;
        server
            .mock_room_messages()
            .match_from("p1")
            .ok(messages_page(older_page(), Some("p2")))
            .mount()
            .await;
        let timeline = live_timeline(&client).await;
        let traces: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let outcome = trace_walk(&timeline, &traces, &registry, 7).await;
        (take_trace_line(&traces), outcome)
    });
    let _ = std::fs::remove_dir_all(&dir);
    assert!(!outcome.hit_start, "{outcome:?}");
    assert!(line.contains("open=7"), "{line}");
    assert!(line.contains("source=network"), "{line}");
    assert!(line.contains("events=20"), "{line}");
    assert!(line.contains("network_events=20"), "{line}");
    assert!(line.contains("store_events=0"), "{line}");
    assert!(line.contains("elapsed_ms="), "{line}");
    assert!(!line.contains(ROOM), "the room id was not redacted: {line}");
}

#[test]
fn a_back_paginated_page_is_served_from_the_store_after_a_client_restart() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let dir = scratch("trace-store");
    let (network_line, store_line, outcome) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let first = persistent_client(&server, &dir).await;
        sync_limited_newest(&server, &first).await;
        server
            .mock_room_messages()
            .match_from("p1")
            .ok(messages_page(older_page(), Some("p2")))
            .mount()
            .await;
        let timeline = live_timeline(&first).await;
        let pending: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        trace_walk(&timeline, &pending, &registry, 11).await;
        let network_line = take_trace_line(&pending);
        drop(timeline);
        drop(first);
        tokio::time::sleep(Duration::from_millis(500)).await;

        let second = persistent_client(&server, &dir).await;
        assert!(second.get_room(room_id!("!reads:localhost")).is_some(),
                "the room did not come back from the store");
        let timeline = live_timeline(&second).await;
        let traces: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let outcome = trace_walk(&timeline, &traces, &registry, 12).await;
        (network_line, take_trace_line(&traces), outcome)
    });
    let _ = std::fs::remove_dir_all(&dir);
    assert!(network_line.contains("source=network"), "{network_line}");
    assert!(store_line.contains("open=12"), "{store_line}");
    assert!(store_line.contains("source=store"), "{store_line}");
    assert!(store_line.contains("network_events=0"), "{store_line}");
    assert!(store_line.contains("store_events=20"), "{store_line}");
    assert!(store_line.contains("elapsed_ms="), "{store_line}");
    assert!(!outcome.hit_start, "{outcome:?}");
}

#[test]
fn a_failing_network_page_emits_a_failed_trace_line() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let dir = scratch("trace-failed");
    let (result, line) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = counted_client(&server, &dir, Arc::new(Stats::default())).await;
        sync_limited_newest(&server, &client).await;
        let timeline = live_timeline(&client).await;
        let traces: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let trace = PageTrace { events: Arc::clone(&traces), room_gen: 21 };
        let claim = registry.start_check_claim(ROOM, 1);
        let result = walk_backwards(
            &timeline,
            20,
            WalkBudget { max_pages: 1, max_time: Duration::from_secs(5) },
            || true,
            &claim,
            Some(&trace),
        )
        .await;
        (result.is_err(), take_trace_line(&traces))
    });
    let _ = std::fs::remove_dir_all(&dir);
    assert!(result, "an unanswered /messages must fail the walk");
    assert!(line.contains("open=21"), "{line}");
    assert!(line.contains("source=network"), "{line}");
    assert!(line.contains("result=failed"), "{line}");
    assert!(line.contains("events=0"), "{line}");
    assert!(line.contains("network_calls=1"), "{line}");
    assert!(line.contains("elapsed_ms="), "{line}");
    assert!(!line.contains(ROOM), "the room id was not redacted: {line}");
}

#[test]
fn a_later_limited_sync_puts_a_gap_before_stored_history() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let dir = scratch("trace-gap");
    let (stored, gap) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let first = persistent_client(&server, &dir).await;
        sync_limited_newest(&server, &first).await;
        server
            .mock_room_messages()
            .match_from("p1")
            .ok(messages_page(older_page(), Some("p2")))
            .mount()
            .await;
        let timeline = live_timeline(&first).await;
        let pending: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        trace_walk(&timeline, &pending, &registry, 31).await;
        let stored = take_trace_line(&pending);
        drop(timeline);
        tokio::time::sleep(Duration::from_millis(200)).await;

        sync_later_limited(&first).await;
        drop(first);
        tokio::time::sleep(Duration::from_millis(500)).await;

        let offline = persistent_client(&server, &dir).await;
        let timeline = live_timeline(&offline).await;
        let traces: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let trace = PageTrace { events: Arc::clone(&traces), room_gen: 32 };
        let claim = registry.start_check_claim(ROOM, 1);
        let result = walk_backwards(
            &timeline,
            20,
            WalkBudget { max_pages: 1, max_time: Duration::from_secs(5) },
            || true,
            &claim,
            Some(&trace),
        )
        .await;
        assert!(result.is_err(), "the gap must need the server: {result:?}");
        (stored, take_trace_line(&traces))
    });
    let _ = std::fs::remove_dir_all(&dir);
    assert!(stored.contains("source=network"), "{stored}");
    assert!(stored.contains("result=ok"), "{stored}");
    assert!(gap.contains("open=32"), "{gap}");
    assert!(gap.contains("source=network"), "{gap}");
    assert!(gap.contains("result=failed"), "{gap}");
    assert!(gap.contains("network_calls=1"), "{gap}");
    assert!(!gap.contains(ROOM), "the room id was not redacted: {gap}");
}

#[test]
fn an_empty_network_page_is_not_traced_as_a_local_start() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let dir = scratch("trace-empty");
    let (line, outcome) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = counted_client(&server, &dir, Arc::new(Stats::default())).await;
        sync_limited_newest(&server, &client).await;
        server
            .mock_room_messages()
            .match_from("p1")
            .ok(messages_page(Vec::new(), None))
            .mount()
            .await;
        let timeline = live_timeline(&client).await;
        let traces: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let outcome = trace_walk(&timeline, &traces, &registry, 41).await;
        (take_trace_line(&traces), outcome)
    });
    let _ = std::fs::remove_dir_all(&dir);
    assert!(outcome.hit_start, "{outcome:?}");
    assert!(line.contains("source=network"), "{line}");
    assert!(line.contains("result=duplicate"), "{line}");
    assert!(line.contains("events=0"), "{line}");
    assert!(line.contains("network_calls=1"), "{line}");
    assert!(!line.contains("source=start"), "{line}");
}

#[test]
fn a_duplicate_only_network_page_is_traced_as_a_duplicate() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let dir = scratch("trace-duplicate");
    let (line, outcome) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = counted_client(&server, &dir, Arc::new(Stats::default())).await;
        sync_limited_newest(&server, &client).await;
        server
            .mock_room_messages()
            .match_from("p1")
            .ok(messages_page(older_page(), Some("p2")))
            .mount()
            .await;
        let timeline = live_timeline(&client).await;
        let first: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        trace_walk(&timeline, &first, &registry, 51).await;

        server
            .mock_room_messages()
            .match_from("p2")
            .ok(messages_page(older_page(), None))
            .mount()
            .await;
        let traces: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let outcome = trace_walk(&timeline, &traces, &registry, 52).await;
        (take_trace_line(&traces), outcome)
    });
    let _ = std::fs::remove_dir_all(&dir);
    assert!(outcome.hit_start, "the duplicate page resolves the gap: {outcome:?}");
    assert!(line.contains("source=network"), "{line}");
    assert!(line.contains("result=duplicate"), "{line}");
    assert!(line.contains("events=0"), "{line}");
    assert!(line.contains("network_calls=1"), "{line}");
}

#[test]
fn the_pagination_trace_is_opt_in() {
    const CHILD: &str = "LIGHTNING_PAGINATION_TRACE_TEST_CHILD";
    const TRACE: &str = "LIGHTNING_PAGINATION_TRACE";
    const TEST: &str = "timeline::eventcache_read_tests::the_pagination_trace_is_opt_in";
    if let Some(expected) = std::env::var_os(CHILD) {
        let traces = production_pagination_traces();
        if expected == "enabled" {
            assert!(
                traces.iter().any(|line| line.contains("timeline-pagination")
                    && line.contains("source=network")),
                "no network trace was emitted with the gate set: {traces:?}"
            );
        } else {
            assert!(
                traces.iter().all(|line| !line.contains("timeline-pagination")),
                "a trace was emitted with the gate unset: {traces:?}"
            );
        }
        return;
    }

    for enabled in [false, true] {
        let mut child = std::process::Command::new(std::env::current_exe().unwrap());
        child.args(["--exact", TEST, "--test-threads=1"]);
        if enabled {
            child.env(CHILD, "enabled").env(TRACE, "1");
        } else {
            child.env(CHILD, "disabled").env_remove(TRACE);
        }
        let output = child.output().unwrap();
        let stdout = String::from_utf8_lossy(&output.stdout);
        assert!(
            output.status.success() && stdout.contains("1 passed"),
            "trace gate enabled={enabled}: {stdout}\n{}",
            String::from_utf8_lossy(&output.stderr)
        );
    }
}

#[test]
fn a_persisted_store_reopen_pages_a_stored_chunk_without_new_messages() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let dir = scratch("persisted-reopen");
    let stats = Arc::new(Stats::default());
    let budget = crate::pagewalk::WalkBudget {
        max_pages: 4,
        max_time: Duration::from_secs(10),
    };
    let (server, before, after, older_seen, pages) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = fu170_persistent_client(&server, &dir, Arc::clone(&stats)).await;
        fu170_sync_limited_newest(&client).await;
        server
            .mock_room_messages()
            .match_from("p1")
            .ok(RoomMessagesResponseTemplate::default().events(fu170_older_page()))
            .mount()
            .await;
        let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
        let timeline = live_timeline(&client).await;
        let first = crate::pagewalk::walk_backwards(
            &timeline,
            20,
            budget,
            || true,
            &registry.start_check_claim(ROOM, 1),
            None,
        )
        .await
        .unwrap();
        let first_seen = timeline.items().await.iter().any(|item| {
            item.as_event()
                .and_then(|event| event.event_id())
                .is_some_and(|id| id.as_str() == "$older")
        });
        assert!(first_seen, "the fetched page never reached the timeline");
        drop(timeline);
        drop(client);
        tokio::time::sleep(Duration::from_millis(500)).await;

        let before = messages_requests(&server).await;
        let client = fu170_persistent_client(&server, &dir, Arc::clone(&stats)).await;
        let timeline = live_timeline(&client).await;
        let second = crate::pagewalk::walk_backwards(
            &timeline,
            20,
            budget,
            || true,
            &registry.start_check_claim(ROOM, 2),
            None,
        )
        .await
        .unwrap();
        let older_seen = timeline.items().await.iter().any(|item| {
            item.as_event()
                .and_then(|event| event.event_id())
                .is_some_and(|id| id.as_str() == "$older")
        });
        let after = messages_requests(&server).await;
        (server, before, after, older_seen, second.outcome.pages)
    });
    let _ = std::fs::remove_dir_all(&dir);
    assert!(older_seen, "the re-opened timeline did not load the stored older event");
    assert_eq!(pages, 1, "the re-opened timeline did not page the stored chunk once");
    assert_eq!(before, after, "a stored page was re-fetched over the network");
    let _ = server;
}

#[test]
fn a_warm_room_reset_reports_its_cached_rows_and_asks_the_server_for_no_messages() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let dir = scratch("warm-reset");
    let stats = Arc::new(Stats::default());
    let (server, client) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = counted_client(&server, &dir, Arc::clone(&stats)).await;
        sync_history(&client).await;
        (server, client)
    });
    let events: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
    registry.open_room(&runtime, client.clone(), ROOM.to_owned());
    let reset = runtime.block_on(async { take_event(&events, "timeline_reset").await });
    let messages = runtime.block_on(async {
        server
            .server()
            .received_requests()
            .await
            .unwrap_or_default()
            .iter()
            .filter(|request| request.url.path().ends_with("/messages"))
            .count()
    });
    let _ = std::fs::remove_dir_all(&dir);
    assert_eq!(messages, 0, "opening a warm room asked the server for history");
    let cached = reset["cached_items"].as_u64().unwrap_or(0);
    let items = reset["items"].as_array().map_or(0, Vec::len) as u64;
    assert_eq!(cached, items, "the reset's cached count must name its rows: {reset}");
    assert!(cached > 1, "a warm room with stored history reset as one row: {reset}");
}

#[test]
fn a_cached_page_reports_zero_requests_and_a_network_page_reports_the_real_one() {
    use tracing_subscriber::layer::SubscriberExt;
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    let dir = scratch("trace-pages");
    let stats = Arc::new(Stats::default());
    let subscriber = tracing_subscriber::registry().with(crate::httptrace::HttpTraceLayer);
    tracing::subscriber::with_default(subscriber, || {
        runtime.block_on(async {
            let _guard = crate::httptrace::TEST_LOCK.lock().unwrap_or_else(|p| p.into_inner());
            crate::httptrace::clear();
            let server = MatrixMockServer::new().await;
            let client = fu170_persistent_client(&server, &dir, Arc::clone(&stats)).await;
            fu170_sync_limited_newest(&client).await;
            server
                .mock_room_messages()
                .match_from("p1")
                .ok(RoomMessagesResponseTemplate::default().events(fu170_older_page()))
                .mount()
                .await;
            let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
            let budget = crate::pagewalk::WalkBudget {
                max_pages: 2,
                max_time: Duration::from_secs(10),
            };
            let traces: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
            let timeline = live_timeline(&client).await;
            crate::pagewalk::walk_backwards(
                &timeline, 20, budget, || true,
                &registry.start_check_claim(ROOM, 1),
                Some(&crate::pagewalk::PageTrace { events: Arc::clone(&traces), room_gen: 11 }),
            )
            .await
            .unwrap();
            let network = fu170_take_trace_line(&traces).await;
            assert!(network.contains("open=11"), "{network}");
            assert!(network.contains("requests=1"), "{network}");
            assert!(network.contains("gap_before=1"), "{network}");
            assert!(network.contains("network=2"), "{network}");
            assert!(network.contains("shown=1"), "{network}");

            let before = messages_requests(&server).await;
            drop(timeline);
            drop(client);
            tokio::time::sleep(Duration::from_millis(500)).await;
            let client = fu170_persistent_client(&server, &dir, Arc::clone(&stats)).await;
            let timeline = live_timeline(&client).await;
            crate::pagewalk::walk_backwards(
                &timeline, 20, budget, || true,
                &registry.start_check_claim(ROOM, 2),
                Some(&crate::pagewalk::PageTrace { events: Arc::clone(&traces), room_gen: 12 }),
            )
            .await
            .unwrap();
            let cached = fu170_take_trace_line(&traces).await;
            assert_eq!(before, messages_requests(&server).await);
            assert!(cached.contains("open=12"), "{cached}");
            assert!(cached.contains("requests=0"), "{cached}");
            assert!(cached.contains("store=2"), "{cached}");
            assert!(cached.contains("network=0"), "{cached}");
            crate::httptrace::clear();
        });
    });
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn an_empty_network_page_reports_a_request_with_no_visible_rows() {
    use tracing_subscriber::layer::SubscriberExt;
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    let dir = scratch("trace-empty");
    let stats = Arc::new(Stats::default());
    let subscriber = tracing_subscriber::registry().with(crate::httptrace::HttpTraceLayer);
    tracing::subscriber::with_default(subscriber, || {
        runtime.block_on(async {
            let _guard = crate::httptrace::TEST_LOCK.lock().unwrap_or_else(|p| p.into_inner());
            crate::httptrace::clear();
            let server = MatrixMockServer::new().await;
            let client = counted_client(&server, &dir, Arc::clone(&stats)).await;
            fu170_sync_limited_newest(&client).await;
            server
                .mock_room_messages()
                .match_from("p1")
                .ok(RoomMessagesResponseTemplate::default().end_token("p2"))
                .mount()
                .await;
            server
                .mock_room_messages()
                .match_from("p2")
                .ok(RoomMessagesResponseTemplate::default())
                .mount()
                .await;
            let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
            let traces: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
            let timeline = live_timeline(&client).await;
            crate::pagewalk::walk_backwards(
                &timeline, 20,
                crate::pagewalk::WalkBudget { max_pages: 1, max_time: Duration::from_secs(10) },
                || true,
                &registry.start_check_claim(ROOM, 1),
                Some(&crate::pagewalk::PageTrace { events: Arc::clone(&traces), room_gen: 21 }),
            )
            .await
            .unwrap();
            let line = fu170_take_trace_line(&traces).await;
            assert!(line.contains("open=21"), "{line}");
            assert!(line.contains("requests=2"), "{line}");
            assert!(line.contains("shown=0"), "{line}");
            assert!(line.contains("network=0"), "{line}");
            assert!(line.contains("gap_before=1"), "{line}");
            assert!(line.contains("gap_after=0"), "{line}");
            crate::httptrace::clear();
        });
    });
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn a_duplicate_only_network_page_still_reports_the_request() {
    use tracing_subscriber::layer::SubscriberExt;
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    let dir = scratch("trace-duplicate");
    let stats = Arc::new(Stats::default());
    let subscriber = tracing_subscriber::registry().with(crate::httptrace::HttpTraceLayer);
    tracing::subscriber::with_default(subscriber, || {
        runtime.block_on(async {
            let _guard = crate::httptrace::TEST_LOCK.lock().unwrap_or_else(|p| p.into_inner());
            crate::httptrace::clear();
            let server = MatrixMockServer::new().await;
            let client = counted_client(&server, &dir, Arc::clone(&stats)).await;
            fu170_sync_limited_newest(&client).await;
            let duplicate = Raw::from_json_string(
                message("$newest", "@alice:localhost", 2_000).to_string(),
            )
            .unwrap();
            server
                .mock_room_messages()
                .match_from("p1")
                .ok(RoomMessagesResponseTemplate::default().events(vec![duplicate]))
                .mount()
                .await;
            let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
            let traces: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
            let timeline = live_timeline(&client).await;
            crate::pagewalk::walk_backwards(
                &timeline, 20,
                crate::pagewalk::WalkBudget { max_pages: 1, max_time: Duration::from_secs(10) },
                || true,
                &registry.start_check_claim(ROOM, 1),
                Some(&crate::pagewalk::PageTrace { events: Arc::clone(&traces), room_gen: 31 }),
            )
            .await
            .unwrap();
            let line = fu170_take_trace_line(&traces).await;
            assert!(line.contains("open=31"), "{line}");
            assert!(line.contains("requests=1"), "{line}");
            assert!(line.contains("shown=0"), "{line}");
            assert!(line.contains("network=0"), "{line}");
            crate::httptrace::clear();
        });
    });
    let _ = std::fs::remove_dir_all(&dir);
}
