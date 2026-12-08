use super::*;
use crate::ectrace::{Counted, Snapshot, Stats};
use matrix_sdk::ruma::{api::client::sync::sync_events::v5, room_id, serde::Raw};
use matrix_sdk::test_utils::mocks::{MatrixMockServer, RoomMessagesResponseTemplate};
use matrix_sdk_base::RequestedRequiredStates;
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

async fn persistent_client(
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

async fn sync_limited_newest(client: &Client) {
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

fn older_page() -> Vec<Raw<matrix_sdk::ruma::events::AnyTimelineEvent>> {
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

async fn live_timeline(client: &Client) -> Arc<matrix_sdk_ui::timeline::Timeline> {
    let room = client.get_room(room_id!("!reads:localhost")).unwrap();
    Arc::new(
        matrix_sdk_ui::timeline::TimelineBuilder::new(&room)
            .event_filter(crate::timeline::lightning_event_filter)
            .with_focus(matrix_sdk_ui::timeline::TimelineFocus::Live {
                hide_threaded_events: true,
            })
            .build()
            .await
            .unwrap(),
    )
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

async fn take_trace_line(events: &EventQueue) -> String {
    let line = take_event(events, "rust_trace").await;
    line["line"].as_str().unwrap_or_default().to_owned()
}

async fn wait_for(events: &EventQueue, kind: &str) {
    let _ = take_event(events, kind).await;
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
        let client = persistent_client(&server, &dir, Arc::clone(&stats)).await;
        sync_limited_newest(&client).await;
        server
            .mock_room_messages()
            .match_from("p1")
            .ok(RoomMessagesResponseTemplate::default().events(older_page()))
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
        let client = persistent_client(&server, &dir, Arc::clone(&stats)).await;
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
            let client = persistent_client(&server, &dir, Arc::clone(&stats)).await;
            sync_limited_newest(&client).await;
            server
                .mock_room_messages()
                .match_from("p1")
                .ok(RoomMessagesResponseTemplate::default().events(older_page()))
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
                Some(crate::pagewalk::PageTrace { events: &traces, room_gen: 11 }),
            )
            .await
            .unwrap();
            let network = take_trace_line(&traces).await;
            assert!(network.contains("open=11"), "{network}");
            assert!(network.contains("requests=1"), "{network}");
            assert!(network.contains("gap_before=1"), "{network}");
            assert!(network.contains("network=2"), "{network}");
            assert!(network.contains("shown=1"), "{network}");

            let before = messages_requests(&server).await;
            drop(timeline);
            drop(client);
            tokio::time::sleep(Duration::from_millis(500)).await;
            let client = persistent_client(&server, &dir, Arc::clone(&stats)).await;
            let timeline = live_timeline(&client).await;
            crate::pagewalk::walk_backwards(
                &timeline, 20, budget, || true,
                &registry.start_check_claim(ROOM, 2),
                Some(crate::pagewalk::PageTrace { events: &traces, room_gen: 12 }),
            )
            .await
            .unwrap();
            let cached = take_trace_line(&traces).await;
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
            sync_limited_newest(&client).await;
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
                Some(crate::pagewalk::PageTrace { events: &traces, room_gen: 21 }),
            )
            .await
            .unwrap();
            let line = take_trace_line(&traces).await;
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
            sync_limited_newest(&client).await;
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
                Some(crate::pagewalk::PageTrace { events: &traces, room_gen: 31 }),
            )
            .await
            .unwrap();
            let line = take_trace_line(&traces).await;
            assert!(line.contains("open=31"), "{line}");
            assert!(line.contains("requests=1"), "{line}");
            assert!(line.contains("shown=0"), "{line}");
            assert!(line.contains("network=0"), "{line}");
            crate::httptrace::clear();
        });
    });
    let _ = std::fs::remove_dir_all(&dir);
}
