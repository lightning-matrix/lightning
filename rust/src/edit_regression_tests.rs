use super::*;
use matrix_sdk::ruma::{api::client::sync::sync_events::msc4186 as v5, room_id, serde::Raw};
use matrix_sdk::test_utils::mocks::MatrixMockServer;
use matrix_sdk_base::RequestedRequiredStates;
use std::time::{Duration, Instant};

const ROOM: &str = "!edits:localhost";
const SENDER: &str = "@alice:localhost";
fn message(id: &str, body: &str, ts: u64) -> serde_json::Value {
    json!({"type":"m.room.message", "event_id":id, "sender":SENDER,
        "origin_server_ts":ts, "content":{"msgtype":"m.text", "body":body}})
}
fn edit(id: &str, target: &str, body: &str, ts: u64) -> serde_json::Value {
    let mut value = message(id, "* WRONG fallback", ts);
    value["content"]["m.new_content"] = json!({"msgtype":"m.text", "body":body});
    value["content"]["m.relates_to"] = json!({"rel_type":"m.replace", "event_id":target});
    value
}
async fn cached(client: &Client, ids: &[String]) {
    let room = client.get_room(room_id!("!edits:localhost")).unwrap();
    let (cache, _handles) = crate::sdk_room_cache(&room).await.unwrap();
    let deadline = Instant::now() + Duration::from_secs(5);
    for id in ids {
        let id = matrix_sdk::ruma::EventId::parse(id).unwrap();
        while cache.find_event(&id).await.unwrap().is_none() {
            assert!(Instant::now() < deadline, "{id} never reached the event cache");
            tokio::time::sleep(Duration::from_millis(5)).await;
        }
    }
}
async fn sync(client: &Client, events: Vec<serde_json::Value>, pos: &str) {
    let ids: Vec<String> = events
        .iter()
        .map(|v| v["event_id"].as_str().unwrap().to_owned())
        .collect();
    let mut response = v5::Response::new(pos.to_owned());
    let mut room = v5::response::Room::default();
    room.timeline = events
        .into_iter()
        .map(|v| Raw::from_json_string(v.to_string()).unwrap())
        .collect();
    response
        .rooms
        .insert(room_id!("!edits:localhost").to_owned(), room);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();
    cached(client, &ids).await;
}
async fn build(client: &Client) -> Timeline {
    TimelineBuilder::new(&client.get_room(room_id!("!edits:localhost")).unwrap())
        .event_filter(lightning_event_filter)
        .with_focus(TimelineFocus::Live {
            hide_threaded_events: true,
        })
        .build()
        .await
        .unwrap()
}
async fn row(timeline: &Timeline, id: &str) -> serde_json::Value {
    let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
    timeline
        .items()
        .await
        .iter()
        .find_map(|item| {
            let event = item.as_event()?;
            (event.event_id().map(|e| e.as_str()) == Some(id))
                .then(|| item_to_json(item, ROOM, "@me:localhost", &registry))
        })
        .unwrap_or(serde_json::Value::Null)
}
async fn wait_field(
    timeline: &Timeline,
    id: &str,
    field: &str,
    expected: &str,
) -> serde_json::Value {
    let deadline = Instant::now() + Duration::from_secs(5);
    loop {
        let value = row(timeline, id).await;
        if value[field] == expected {
            return value;
        }
        assert!(
            Instant::now() < deadline,
            "{id}.{field}: expected {expected:?}, got {value}"
        );
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
}
async fn wait_body(timeline: &Timeline, id: &str, expected: &str) -> serde_json::Value {
    wait_field(timeline, id, "body", expected).await
}
#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn live_edits_keep_identity_and_use_new_content() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    let mut original = message("$original", "original", 1000);
    original["content"]["format"] = json!("org.matrix.custom.html");
    original["content"]["formatted_body"] = json!("<b>original</b>");
    sync(&client, vec![original], "1").await;
    let timeline = build(&client).await;
    let before = wait_body(&timeline, "$original", "original").await;
    let mut replacement = edit("$edit1", "$original", "first edit", 2000);
    replacement["content"]["m.new_content"]["format"] = json!("org.matrix.custom.html");
    replacement["content"]["m.new_content"]["formatted_body"] = json!("<b>first edit</b>");
    sync(&client, vec![replacement], "2").await;
    let after = wait_body(&timeline, "$original", "first edit").await;
    assert_eq!(after["item_id"], before["item_id"]);
    assert_eq!(after["edited"], true);
    assert_eq!(after["formatted_body"], "<b>first edit</b>");
    sync(
        &client,
        vec![edit("$edit2", "$original", "second edit", 3000)],
        "3",
    )
    .await;
    let after = wait_body(&timeline, "$original", "second edit").await;
    assert_eq!(after["edited"], true);
    assert!(after["formatted_body"]
        .as_str()
        .unwrap_or_default()
        .is_empty());
    let mut invalid = edit("$invalid", "$original", "forged", 4000);
    invalid["sender"] = json!("@mallory:localhost");
    sync(
        &client,
        vec![invalid, message("$barrier", "barrier", 5000)],
        "4",
    )
    .await;
    wait_body(&timeline, "$barrier", "barrier").await;
    assert_eq!(row(&timeline, "$original").await["body"], "second edit");
}
#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_edit_received_without_a_timeline_survives_reopen() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    sync(&client, vec![message("$original", "original", 1000)], "1").await;
    {
        let timeline = build(&client).await;
        wait_body(&timeline, "$original", "original").await;
    }
    sync(
        &client,
        vec![edit("$edit", "$original", "closed room edit", 2000)],
        "2",
    )
    .await;
    let timeline = build(&client).await;
    let value = wait_body(&timeline, "$original", "closed room edit").await;
    assert_eq!(value["edited"], true);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_edit_refreshes_a_reply_quote() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    let mut reply = message("$reply", "a reply", 2000);
    reply["content"]["m.relates_to"] = json!({"m.in_reply_to":{"event_id":"$original"}});
    sync(
        &client,
        vec![message("$original", "original", 1000), reply],
        "1",
    )
    .await;
    let timeline = build(&client).await;
    wait_body(&timeline, "$reply", "a reply").await;
    timeline
        .fetch_details_for_event(&matrix_sdk::ruma::EventId::parse("$reply").unwrap())
        .await
        .unwrap();
    sync(
        &client,
        vec![
            edit("$edit", "$original", "edited quote", 3000),
            message("$barrier", "barrier", 4000),
        ],
        "2",
    )
    .await;
    wait_body(&timeline, "$barrier", "barrier").await;
    wait_field(&timeline, "$reply", "reply_to_preview", "edited quote").await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_edit_refreshes_thread_reply_and_main_summary() {
    let server = MatrixMockServer::new().await;
    let client = server
        .client_builder()
        .on_builder(|b| {
            b.with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    let mut reply = message("$reply", "thread original", 2000);
    reply["content"]["m.relates_to"] = json!({"rel_type":"m.thread", "event_id":"$root",
        "is_falling_back":true, "m.in_reply_to":{"event_id":"$root"}});
    sync(&client, vec![message("$root", "root", 1000), reply], "1").await;
    let main = build(&client).await;
    let room = client.get_room(room_id!("!edits:localhost")).unwrap();
    let thread = TimelineBuilder::new(&room)
        .event_filter(lightning_event_filter)
        .with_focus(TimelineFocus::Thread {
            thread_id: matrix_sdk::ruma::EventId::parse("$root").unwrap(),
        })
        .build()
        .await
        .unwrap();
    let before = wait_body(&thread, "$reply", "thread original").await;
    sync(
        &client,
        vec![
            edit("$edit", "$reply", "thread edited", 3000),
            message("$barrier", "barrier", 4000),
        ],
        "2",
    )
    .await;
    wait_body(&main, "$barrier", "barrier").await;
    let after = wait_body(&thread, "$reply", "thread edited").await;
    assert_eq!(after["edited"], true);
    assert_eq!(after["item_id"], before["item_id"]);
    assert!(
        row(&main, "$reply").await.is_null(),
        "thread reply leaked into main"
    );
    wait_field(&main, "$root", "thread_latest_preview", "thread edited").await;
}

async fn thread_card(
    main: &Timeline,
    room: &matrix_sdk::Room,
    count: u64,
) -> serde_json::Value {
    let deadline = Instant::now() + Duration::from_secs(5);
    loop {
        let value = row(main, "$hroot").await;
        if value["thread_reply_count"] == count {
            let mut rows = [value];
            annotate_room_gone_rows(room, &mut rows).await;
            let [annotated] = rows;
            return annotated;
        }
        assert!(Instant::now() < deadline, "summary never reached {count}: {value}");
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn the_thread_card_leaves_out_a_hidden_thread_event() {
    let server = MatrixMockServer::new().await;
    let client = server
        .client_builder()
        .on_builder(|b| {
            b.with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    let in_thread = |mut event: serde_json::Value| {
        event["content"]["m.relates_to"] = json!({"rel_type":"m.thread", "event_id":"$hroot",
            "is_falling_back":true, "m.in_reply_to":{"event_id":"$hroot"}});
        event
    };
    sync(
        &client,
        vec![
            message("$hroot", "root", 1000),
            in_thread(message("$hreply1", "reply one", 2000)),
            in_thread(message("$hreply2", "reply two", 3000)),
        ],
        "1",
    )
    .await;
    let main = build(&client).await;
    let room = client.get_room(room_id!("!edits:localhost")).unwrap();
    let shown = thread_card(&main, &room, 2).await;
    assert_eq!(shown["thread_reply_count"], 2, "{shown}");
    assert_eq!(shown["thread_latest_preview"], "reply two", "{shown}");
    assert_eq!(shown["thread_latest_timestamp_ms"], 3000, "{shown}");

    let mut hidden = in_thread(json!({"type":"org.lightning.test.hidden", "event_id":"$hhidden",
        "sender":SENDER, "origin_server_ts":4000, "content":{"body":"hidden"}}));
    hidden["content"]["m.relates_to"]["m.in_reply_to"] = json!({"event_id":"$hreply2"});
    sync(&client, vec![hidden], "2").await;
    let after = thread_card(&main, &room, 3).await;
    assert_eq!(after["thread_reply_count"], 2, "hidden event counted: {after}");
    assert_eq!(after["thread_latest_preview"], "reply two", "{after}");
    assert_eq!(after["thread_latest_kind"], "text", "{after}");
    assert_eq!(after["thread_latest_sender"], SENDER, "{after}");
    assert_eq!(after["thread_latest_timestamp_ms"], 3000, "{after}");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_hidden_latest_reply_with_no_shown_reply_cached_gives_no_preview() {
    let server = MatrixMockServer::new().await;
    let client = server
        .client_builder()
        .on_builder(|b| {
            b.with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    let in_thread = |mut event: serde_json::Value| {
        event["content"]["m.relates_to"] = json!({"rel_type":"m.thread", "event_id":"$rroot",
            "is_falling_back":true, "m.in_reply_to":{"event_id":"$rroot"}});
        event
    };
    let hidden = in_thread(json!({"type":"org.lightning.test.hidden", "event_id":"$rhidden",
        "sender":SENDER, "origin_server_ts":4000, "content":{"body":"hidden"}}));
    let mut root = message("$rroot", "root", 1000);
    root["unsigned"] = json!({"m.relations": {"m.thread": {
        "count": 4, "current_user_participated": false, "latest_event": hidden.clone()}}});
    sync(&client, vec![root, hidden], "1").await;
    let main = build(&client).await;
    let room = client.get_room(room_id!("!edits:localhost")).unwrap();

    let deadline = Instant::now() + Duration::from_secs(5);
    let raw = loop {
        let value = row(&main, "$rroot").await;
        if value["thread_reply_count"].as_u64().unwrap_or(0) > 0 {
            break value;
        }
        assert!(Instant::now() < deadline, "summary never counted the hidden reply: {value}");
        tokio::time::sleep(Duration::from_millis(20)).await;
    };
    let raw_count = raw["thread_reply_count"].as_u64().unwrap();
    async fn annotated(room: &matrix_sdk::Room, raw: &serde_json::Value) -> serde_json::Value {
        let mut rows = [raw.clone()];
        annotate_room_gone_rows(room, &mut rows).await;
        let [card] = rows;
        card
    }
    let reads = || {
        crate::timeline::HIDDEN_THREAD_REPLY_READS
            .lock()
            .unwrap()
            .iter()
            .filter(|id| id.as_str() == "$rroot")
            .count()
    };
    let card = annotated(&room, &raw).await;
    assert_eq!(card["thread_reply_count"], raw_count - 1, "{card}");
    for field in ["thread_latest_sender", "thread_latest_preview", "thread_latest_timestamp_ms"] {
        assert!(card.get(field).is_none(), "{field} names the hidden reply: {card}");
    }
    let before = reads();
    for _ in 0..5 {
        annotated(&room, &raw).await;
    }
    assert_eq!(reads(), before, "an unchanged room re-read the store");

    let shown = in_thread(message("$rshown", "reply three", 3000));
    // 0.19+ no longer saves `Room::relations` results in the event cache; a
    // sync is the supported way to deliver a newly shown reply.
    sync(&client, vec![shown], "2").await;
    let deadline = Instant::now() + Duration::from_secs(15);
    let healed = loop {
        let card = annotated(&room, &raw).await;
        if card["thread_latest_preview"] == "reply three" {
            break card;
        }
        assert!(Instant::now() < deadline, "the cached shown reply never reached the card: {card}");
        tokio::time::sleep(Duration::from_millis(250)).await;
    };
    assert_eq!(healed["thread_latest_sender"], SENDER, "{healed}");
    assert_eq!(healed["thread_latest_timestamp_ms"], 3000, "{healed}");
    assert_eq!(healed["thread_reply_count"], raw_count - 1, "{healed}");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_shown_reply_in_the_open_thread_refreshes_the_root_preview_immediately() {
    use matrix_sdk::test_utils::mocks::RoomRelationsResponseTemplate;
    let server = MatrixMockServer::new().await;
    let client = server
        .client_builder()
        .on_builder(|b| {
            b.with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    let in_thread = |mut event: serde_json::Value| {
        event["content"]["m.relates_to"] = json!({"rel_type":"m.thread", "event_id":"$sroot",
            "is_falling_back":true, "m.in_reply_to":{"event_id":"$sroot"}});
        event
    };
    let hidden = in_thread(json!({"type":"org.lightning.test.hidden", "event_id":"$shidden",
        "sender":SENDER, "origin_server_ts":4000, "content":{"body":"hidden"}}));
    let mut root = message("$sroot", "root", 1000);
    root["unsigned"] = json!({"m.relations": {"m.thread": {
        "count": 4, "current_user_participated": false, "latest_event": hidden.clone()}}});
    sync(&client, vec![root.clone(), hidden], "1").await;
    let room = client.get_room(room_id!("!edits:localhost")).unwrap();

    let mut shown = in_thread(message("$sshown", "reply three", 3000));
    shown["room_id"] = json!(ROOM);
    server
        .mock_room_relations()
        .match_target_event(matrix_sdk::ruma::EventId::parse("$sroot").unwrap())
        .ok(RoomRelationsResponseTemplate::default()
            .events(vec![Raw::from_json_string(shown.to_string()).unwrap()]))
        .mount()
        .await;
    let mut fetched_root = root;
    fetched_root["room_id"] = json!(ROOM);
    server
        .mock_room_event()
        .match_event_id()
        .ok(matrix_sdk::deserialized_responses::TimelineEvent::from_plaintext(
            Raw::from_json_string(fetched_root.to_string()).unwrap(),
        ))
        .mount()
        .await;

    let events: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
    let (room_gen, lifecycle) = registry.reserve_room_view(ROOM).unwrap().unwrap();
    let room_task = tokio::spawn(open_room_task(
        Arc::clone(&registry),
        client.clone(),
        ROOM.to_owned(),
        room_gen,
        lifecycle,
        Arc::clone(&events),
        false,
        None,
    ));

    let reset = next_event(&events, |v| v["type"] == "timeline_reset").await;
    let root_row = reset["items"]
        .as_array()
        .unwrap()
        .iter()
        .find(|r| r["event_id"] == "$sroot")
        .cloned()
        .expect("the root row");
    let count_only = root_row["thread_reply_count"].clone();
    assert!(root_row.get("thread_latest_preview").is_none(), "{root_row}");

    // The thread panel's reply fetch caches the shown reply without naming it
    // in the root's summary.
    room.relations(
        matrix_sdk::ruma::OwnedEventId::try_from("$sroot").unwrap(),
        matrix_sdk::room::RelationsOptions::default(),
    )
    .await
    .unwrap();

    let (thread_gen, _) = registry.reserve_thread_view(ROOM, "$sroot").unwrap().unwrap();
    let thread_task = tokio::spawn(open_thread_task(
        Arc::clone(&registry),
        client.clone(),
        ROOM.to_owned(),
        "$sroot".to_owned(),
        thread_gen,
        lifecycle,
        Arc::clone(&events),
    ));
    next_event(&events, |v| {
        (v["type"] == "thread_reset" || v["type"] == "thread_diff")
            && v.to_string().contains("$sshown")
    })
    .await;

    // No timer may be involved: the card must repaint while the 5 s recount
    // is still pending.
    let deadline = Instant::now() + Duration::from_secs(3);
    let repaint = loop {
        let found = {
            let mut queue = events.lock().unwrap();
            let mut hit = None;
            while let Some(raw) = queue.pop_front() {
                let value: serde_json::Value = serde_json::from_str(&raw).unwrap();
                assert_ne!(
                    value["type"], "timeline_reset",
                    "the card was refreshed by a reset"
                );
                if value["type"] == "timeline_diff"
                    && value["op"] == "set"
                    && value["item"]["event_id"] == "$sroot"
                    && value["item"]["thread_latest_preview"] == "reply three"
                {
                    hit = Some(value);
                    break;
                }
            }
            hit
        };
        if let Some(value) = found {
            break value;
        }
        assert!(Instant::now() < deadline, "the card kept its count-only state");
        tokio::time::sleep(Duration::from_millis(20)).await;
    };
    assert_eq!(repaint["item"]["thread_reply_count"], count_only, "{repaint}");
    assert_eq!(repaint["item"]["thread_latest_timestamp_ms"], 3000, "{repaint}");
    assert_eq!(repaint["item"]["thread_latest_sender"], SENDER, "{repaint}");
    thread_task.abort();
    room_task.abort();
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_resolved_root_preview_is_not_reread_for_every_thread_diff() {
    let server = MatrixMockServer::new().await;
    let client = server
        .client_builder()
        .on_builder(|b| {
            b.with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    let in_thread = |mut event: serde_json::Value| {
        event["content"]["m.relates_to"] = json!({"rel_type":"m.thread", "event_id":"$nroot",
            "is_falling_back":true, "m.in_reply_to":{"event_id":"$nroot"}});
        event
    };
    let earlier = in_thread(json!({"type":"m.room.message", "event_id":"$nearlier",
        "sender":SENDER, "origin_server_ts":2000,
        "content":{"msgtype":"m.text", "body":"earlier reply"}}));
    let latest = in_thread(json!({"type":"m.room.message", "event_id":"$nlatest",
        "sender":SENDER, "origin_server_ts":3000,
        "content":{"msgtype":"m.text", "body":"latest reply"}}));
    let mut root = message("$nroot", "root", 1000);
    root["unsigned"] = json!({"m.relations": {"m.thread": {
        "count": 3, "current_user_participated": false, "latest_event": latest.clone()}}});
    sync(&client, vec![root.clone(), earlier, latest], "1").await;
    let room = client.get_room(room_id!("!edits:localhost")).unwrap();
    let mut fetched_root = root;
    fetched_root["room_id"] = json!(ROOM);
    server
        .mock_room_event()
        .match_event_id()
        .ok(matrix_sdk::deserialized_responses::TimelineEvent::from_plaintext(
            Raw::from_json_string(fetched_root.to_string()).unwrap(),
        ))
        .mount()
        .await;

    let events: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
    let (room_gen, lifecycle) = registry.reserve_room_view(ROOM).unwrap().unwrap();
    let room_task = tokio::spawn(open_room_task(
        Arc::clone(&registry),
        client.clone(),
        ROOM.to_owned(),
        room_gen,
        lifecycle,
        Arc::clone(&events),
        false,
        None,
    ));
    next_event(&events, |v| v["type"] == "timeline_reset").await;

    let (thread_gen, _) = registry.reserve_thread_view(ROOM, "$nroot").unwrap().unwrap();
    let thread_task = tokio::spawn(open_thread_task(
        Arc::clone(&registry),
        client.clone(),
        ROOM.to_owned(),
        "$nroot".to_owned(),
        thread_gen,
        lifecycle,
        Arc::clone(&events),
    ));
    next_event(&events, |v| {
        (v["type"] == "thread_reset" || v["type"] == "thread_diff")
            && v.to_string().contains("$nlatest")
    })
    .await;
    tokio::time::sleep(Duration::from_millis(300)).await;
    events.lock().unwrap().clear();
    crate::timeline::HIDDEN_THREAD_REPLY_READS.lock().unwrap().clear();

    sync(&client, vec![edit("$nedit", "$nearlier", "edited earlier", 4000)], "2").await;
    next_event(&events, |v| {
        (v["type"] == "thread_reset" || v["type"] == "thread_diff")
            && v.to_string().contains("edited earlier")
    })
    .await;

    // 0.20 thread summaries re-emit the root on thread edits; the resolved
    // preview must still come from cache, unchanged and without a re-read.
    let deadline = Instant::now() + Duration::from_secs(1);
    loop {
        let mut queue = events.lock().unwrap();
        while let Some(raw) = queue.pop_front() {
            let value: serde_json::Value = serde_json::from_str(&raw).unwrap();
            if value["type"] == "timeline_diff"
                && value["op"] == "set"
                && value["item"]["event_id"] == "$nroot"
            {
                assert_eq!(
                    value["item"]["thread_latest_preview"], "latest reply",
                    "a resolved root changed preview for another thread diff: {value}"
                );
                assert_eq!(
                    value["item"]["thread_latest_timestamp_ms"], 3000,
                    "a resolved root changed preview for another thread diff: {value}"
                );
            }
        }
        drop(queue);
        if Instant::now() >= deadline {
            break;
        }
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
    let reads = crate::timeline::HIDDEN_THREAD_REPLY_READS
        .lock()
        .unwrap()
        .iter()
        .filter(|id| id.as_str() == "$nroot")
        .count();
    assert_eq!(reads, 0, "a resolved preview was re-read");
    thread_task.abort();
    room_task.abort();
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
#[ignore = "requires localhs and LIGHTNING_EDITS_LOCALHS_ACCOUNTS"]
async fn localhs_remote_edit_over_http() {
    use matrix_sdk::{
        authentication::matrix::MatrixSession, store::RoomLoadSettings, SessionMeta, SessionTokens,
    };
    let accounts: serde_json::Value = serde_json::from_slice(
        &std::fs::read(
            std::env::var("LIGHTNING_EDITS_LOCALHS_ACCOUNTS").expect("opt-in accounts path"),
        )
        .unwrap(),
    )
    .unwrap();
    let account = |name| {
        accounts
            .as_array()
            .unwrap()
            .iter()
            .find(|a| a["username"] == name)
            .unwrap()
            .clone()
    };
    let alice = account("ed001");
    let bob = account("ed002");
    let http = reqwest::Client::new();
    async fn call(
        http: &reqwest::Client,
        user: &serde_json::Value,
        method: reqwest::Method,
        path: &str,
        body: serde_json::Value,
    ) -> serde_json::Value {
        let response = http
            .request(
                method,
                format!("http://127.0.0.1:18008/_matrix/client/v3/{path}"),
            )
            .bearer_auth(user["access_token"].as_str().unwrap())
            .header("Content-Type", "application/json")
            .body(body.to_string())
            .send()
            .await
            .unwrap();
        assert!(
            response.status().is_success(),
            "localhs API {path}: {}",
            response.status()
        );
        serde_json::from_slice(&response.bytes().await.unwrap()).unwrap()
    }
    let room = call(
        &http,
        &alice,
        reqwest::Method::POST,
        "createRoom",
        json!({
            "preset":"private_chat", "invite":[bob["user_id"]], "name":"Lightning edits regression"
        }),
    )
    .await["room_id"]
        .as_str()
        .unwrap()
        .to_owned();
    call(
        &http,
        &bob,
        reqwest::Method::POST,
        &format!("join/{room}"),
        json!({}),
    )
    .await;
    let client = Client::builder()
        .homeserver_url("http://127.0.0.1:18008")
        .with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
            with_subscriptions: false,
        })
        .build()
        .await
        .unwrap();
    client
        .matrix_auth()
        .restore_session(
            MatrixSession {
                meta: SessionMeta {
                    user_id: matrix_sdk::ruma::UserId::parse(bob["user_id"].as_str().unwrap())
                        .unwrap(),
                    device_id: bob["device_id"].as_str().unwrap().into(),
                },
                tokens: SessionTokens {
                    access_token: bob["access_token"].as_str().unwrap().to_owned(),
                    refresh_token: None,
                },
            },
            RoomLoadSettings::default(),
        )
        .await
        .unwrap();
    client
        .sync_once(matrix_sdk::config::SyncSettings::default())
        .await
        .unwrap();
    let original = call(&http, &alice, reqwest::Method::PUT, &format!("rooms/{room}/send/m.room.message/original"),
        json!({"msgtype":"m.text", "body":"original", "format":"org.matrix.custom.html", "formatted_body":"<b>original</b>"})).await;
    let id = original["event_id"].as_str().unwrap();
    client
        .sync_once(matrix_sdk::config::SyncSettings::default())
        .await
        .unwrap();
    let sdk_room = client
        .get_room(&matrix_sdk::ruma::RoomId::parse(&room).unwrap())
        .unwrap();
    assert!(
        !sdk_room.encryption_state().is_encrypted(),
        "localhs test must be unencrypted"
    );
    let timeline = TimelineBuilder::new(&sdk_room)
        .event_filter(lightning_event_filter)
        .with_focus(TimelineFocus::Live {
            hide_threaded_events: true,
        })
        .build()
        .await
        .unwrap();
    let before = wait_body(&timeline, id, "original").await;
    call(&http, &alice, reqwest::Method::PUT, &format!("rooms/{room}/send/m.room.message/edit"), json!({
        "msgtype":"m.text", "body":"* WRONG fallback", "m.new_content":{"msgtype":"m.text", "body":"latest edit",
            "format":"org.matrix.custom.html", "formatted_body":"<b>latest edit</b>"},
        "m.relates_to":{"rel_type":"m.replace", "event_id":id}
    })).await;
    client
        .sync_once(matrix_sdk::config::SyncSettings::default())
        .await
        .unwrap();
    let after = wait_body(&timeline, id, "latest edit").await;
    assert_eq!(after["item_id"], before["item_id"]);
    assert_eq!(after["formatted_body"], "<b>latest edit</b>");
    assert_eq!(after["edited"], true);
    assert_eq!(
        crate::latest_event_preview_text(&sdk_room.latest_event()),
        "latest edit"
    );
    drop(timeline);
    let reopened = TimelineBuilder::new(&sdk_room)
        .event_filter(lightning_event_filter)
        .build()
        .await
        .unwrap();
    wait_body(&reopened, id, "latest edit").await;
    println!("localhs: original -> remote edit -> stable row, edited HTML/marker, latest preview, reopened cache: PASS");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_late_megolm_key_reapplies_an_edit_in_place() {
    use matrix_sdk::ruma::{device_id, user_id};
    use matrix_sdk_base::crypto::{olm::EncryptionSettings, OlmMachine};
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    client
        .encryption()
        .wait_for_e2ee_initialization_tasks()
        .await;
    let receiver = client.olm_machine_for_testing().await;
    let receiver = receiver.as_ref().unwrap();
    async fn encrypted(machine: &OlmMachine, value: serde_json::Value) -> serde_json::Value {
        let room = room_id!("!edits:localhost");
        machine
            .share_room_key(room, std::iter::empty(), EncryptionSettings::default())
            .await
            .unwrap();
        let content = Raw::from_json_string(value["content"].to_string()).unwrap();
        let encrypted = machine
            .encrypt_room_event_raw(room, "m.room.message", &content)
            .await
            .unwrap();
        let mut event = value;
        event["type"] = json!("m.room.encrypted");
        event["content"] = serde_json::from_str(encrypted.content.json().get()).unwrap();
        event
    }
    let first = OlmMachine::new(user_id!("@alice:localhost"), device_id!("FIRST")).await;
    let original = encrypted(&first, message("$original", "original", 1000)).await;
    let keys = first.store().export_room_keys(|_| true).await.unwrap();
    receiver
        .store()
        .import_exported_room_keys(keys, |_, _| {})
        .await
        .unwrap();
    sync(&client, vec![original], "1").await;
    let timeline = build(&client).await;
    let before = wait_body(&timeline, "$original", "original").await;
    let second = OlmMachine::new(user_id!("@alice:localhost"), device_id!("SECOND")).await;
    let replacement = encrypted(&second, edit("$edit", "$original", "late edit", 2000)).await;
    sync(
        &client,
        vec![replacement, message("$barrier", "barrier", 3000)],
        "2",
    )
    .await;
    wait_body(&timeline, "$barrier", "barrier").await;
    assert_eq!(row(&timeline, "$original").await["body"], "original");
    let keys = second.store().export_room_keys(|_| true).await.unwrap();
    receiver
        .store()
        .import_exported_room_keys(keys, |_, _| {})
        .await
        .unwrap();
    let after = wait_body(&timeline, "$original", "late edit").await;
    assert_eq!(after["edited"], true);
    assert_eq!(after["item_id"], before["item_id"]);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_delayed_room_key_reveals_the_corpus_original_under_the_same_id() {
    use crate::derived_fixtures::{scenarios, ORIGINAL, ROOM as FIXTURE_ROOM};
    use matrix_sdk::ruma::{device_id, user_id};
    use matrix_sdk_base::crypto::{olm::EncryptionSettings, OlmMachine};

    let case = scenarios()
        .iter()
        .find(|case| case.delayed_key)
        .expect("the corpus names one delayed-key case");
    let original = case.original.as_ref().unwrap().clone();
    let expected = case.expected.as_ref().unwrap().clone();
    let body = expected["body"].as_str().unwrap();
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    let room = matrix_sdk::ruma::RoomId::parse(FIXTURE_ROOM).unwrap();
    let encryption = server.mock_room_state_encryption();
    let _scope = encryption.encrypted().mount_as_scoped().await;
    server.sync_joined_room(&client, &room).await;
    client
        .encryption()
        .wait_for_e2ee_initialization_tasks()
        .await;
    let receiver = client.olm_machine_for_testing().await;
    let receiver = receiver.as_ref().unwrap();
    let sender =
        OlmMachine::new(user_id!("@owner:localhost"), device_id!("DELAYED")).await;
    sender
        .share_room_key(&room, std::iter::empty(), EncryptionSettings::default())
        .await
        .unwrap();
    let content = Raw::from_json_string(original["content"].to_string()).unwrap();
    let encrypted = sender
        .encrypt_room_event_raw(&room, "m.room.message", &content)
        .await
        .unwrap();
    let mut wire = original.clone();
    wire["type"] = json!("m.room.encrypted");
    wire["content"] = serde_json::from_str(encrypted.content.json().get()).unwrap();
    let timeline = build_in_room(&client, FIXTURE_ROOM).await;
    sync_room(&client, FIXTURE_ROOM, vec![wire], "1").await;
    let deadline = Instant::now() + Duration::from_secs(5);
    let placeholder = loop {
        let row = row(&timeline, ORIGINAL).await;
        if row["event_id"] == ORIGINAL && row["undecryptable"] == true {
            break row;
        }
        assert!(Instant::now() < deadline, "no placeholder: {row}");
        tokio::time::sleep(Duration::from_millis(20)).await;
    };
    assert_eq!(placeholder["body"], "");
    let keys = sender.store().export_room_keys(|_| true).await.unwrap();
    receiver
        .store()
        .import_exported_room_keys(keys, |_, _| {})
        .await
        .unwrap();
    let after = wait_body(&timeline, ORIGINAL, body).await;
    assert_eq!(after["event_id"], ORIGINAL);
    assert_eq!(after["undecryptable"], false);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_quote_loaded_after_an_edit_uses_the_current_target() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    let mut reply = message("$reply", "a reply", 3000);
    reply["content"]["m.relates_to"] = json!({"m.in_reply_to":{"event_id":"$original"}});
    sync(
        &client,
        vec![
            message("$original", "original", 1000),
            edit("$edit", "$original", "edited quote", 2000),
            reply,
        ],
        "1",
    )
    .await;
    let timeline = build(&client).await;
    wait_body(&timeline, "$original", "edited quote").await;
    timeline
        .fetch_details_for_event(&matrix_sdk::ruma::EventId::parse("$reply").unwrap())
        .await
        .unwrap();
    wait_field(&timeline, "$reply", "reply_to_preview", "edited quote").await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn sdk_edit_redaction_restores_the_original_after_the_only_edit() {
    sdk_edit_redaction(false).await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
#[ignore = "known matrix-sdk-ui defect: an invalid edit blocks the fallback to an older one"]
async fn sdk_edit_redaction_skips_a_forged_edit_when_restoring_the_previous_version() {
    sdk_edit_redaction(true).await;
}

async fn focused(client: &Client, focus: TimelineFocus) -> Timeline {
    TimelineBuilder::new(&client.get_room(room_id!("!edits:localhost")).unwrap())
        .event_filter(lightning_event_filter)
        .with_focus(focus)
        .build()
        .await
        .unwrap()
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn removing_all_edits_restores_a_bundled_original_and_marks_the_edits() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    let mut original = message("$original", "original", 1000);
    original["unsigned"] = json!({"m.relations": {
        "m.replace": edit("$second", "$original", "second edit", 3000)}});
    sync(&client, vec![original, message("$next", "next", 1500),
        edit("$first", "$original", "first edit", 2000),
        edit("$second", "$original", "second edit", 3000)], "1").await;
    let timeline = build(&client).await;
    let before = wait_body(&timeline, "$original", "second edit").await;

    sync(&client, vec![redaction("$r1", "$first", 4000)], "2").await;
    sync(&client, vec![redaction("$r2", "$second", 5000)], "3").await;
    let after = wait_body(&timeline, "$original", "original").await;
    assert_eq!(after["edited"], false);
    assert_eq!(after["item_id"], before["item_id"]);

    let reopened = build(&client).await;
    wait_body(&reopened, "$original", "original").await;
    for id in ["$first", "$second"] {
        let row = row(&reopened, id).await;
        assert!(row["removed_edit"] == true, "{id} is a removed message: {row}");
    }

    sync(&client, vec![redaction("$r3", "$next", 6000)], "4").await;
    let removed = wait_field(&build(&client).await, "$next", "msgtype", "redacted").await;
    assert!(removed["removed_edit"].is_null(), "a removed message lost its placeholder");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn removing_the_edit_of_a_reply_restores_it_in_its_own_open_thread() {
    let server = MatrixMockServer::new().await;
    let client = threaded_client(&server).await;
    let mut events = Vec::new();
    for (n, root) in ["$rootA", "$rootB", "$rootC"].into_iter().enumerate() {
        let ts = 1000 + 100 * n as u64;
        events.push(message(root, "root", ts));
        let mut reply = message(&format!("{root}-reply"), "reply", ts + 10);
        reply["content"]["m.relates_to"] = json!({"rel_type":"m.thread", "event_id":root,
            "is_falling_back":true, "m.in_reply_to":{"event_id":root}});
        events.push(reply);
    }
    sync(&client, events, "1").await;
    let mut threads = Vec::new();
    for root in ["$rootA", "$rootB", "$rootC"] {
        let thread_id = matrix_sdk::ruma::EventId::parse(root).unwrap();
        threads.push((root, focused(&client, TimelineFocus::Thread { thread_id }).await));
    }
    for (root, thread) in &threads {
        let reply = format!("{root}-reply");
        let edit_id = format!("{root}-edit");
        sync(&client, vec![edit(&edit_id, &reply, "reply edited", 3000)], "2").await;
        wait_body(thread, &reply, "reply edited").await;
        sync(&client, vec![redaction(&format!("{root}-gone"), &edit_id, 4000)], "3").await;
        wait_body(thread, &reply, "reply").await;
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn removing_an_edit_restores_the_original_in_a_context_view() {
    use matrix_sdk::deserialized_responses::TimelineEvent;
    use matrix_sdk::test_utils::mocks::RoomContextResponseTemplate;
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    sync(&client, vec![message("$live", "live", 9000)], "1").await;
    let mut original = message("$original", "original", 1000);
    original["unsigned"] = json!({"m.relations": {
        "m.replace": edit("$edit", "$original", "edited", 2000)}});
    let event = |value: serde_json::Value| {
        TimelineEvent::from_plaintext(Raw::from_json_string(value.to_string()).unwrap())
    };
    server
        .mock_room_event_context()
        .ok(RoomContextResponseTemplate::new(event(original))
            .events_after(vec![event(message("$after", "after", 1100))]))
        .mount()
        .await;
    let focus = || TimelineFocus::Event {
        target: matrix_sdk::ruma::EventId::parse("$original").unwrap(),
        num_context_events: 10,
        thread_mode: TimelineEventFocusThreadMode::Automatic { hide_threaded_events: true },
    };
    let context = focused(&client, focus()).await;
    let before = wait_body(&context, "$original", "edited").await;

    sync(&client, vec![redaction("$gone", "$edit", 10_000)], "2").await;
    let after = wait_body(&context, "$original", "original").await;
    assert_eq!(after["item_id"], before["item_id"]);
    wait_body(&context, "$after", "after").await;
    assert!(row(&context, "$gone").await.is_null());
    wait_body(&focused(&client, focus()).await, "$original", "original").await;
}

async fn sdk_edit_redaction(with_forgery: bool) {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    let mut events = vec![message("$original", "original", 1000)];
    if with_forgery {
        events.push(edit("$first", "$original", "first edit", 2000));
    }
    events.push(edit("$latest", "$original", "latest edit", 3000));
    if with_forgery {
        let mut invalid = edit("$forged", "$original", "forged", 4000);
        invalid["sender"] = json!("@mallory:localhost");
        events.push(invalid);
    }
    sync(&client, events, "1").await;
    let timeline = build(&client).await;
    wait_body(&timeline, "$original", "latest edit").await;
    sync(
        &client,
        vec![json!({"type":"m.room.redaction", "event_id":"$redact",
        "sender":SENDER, "origin_server_ts":6000, "redacts":"$latest",
        "content":{"redacts":"$latest"}})],
        "2",
    )
    .await;
    wait_body(
        &timeline,
        "$original",
        if with_forgery {
            "first edit"
        } else {
            "original"
        },
    )
    .await;
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_open_thread_refills_after_its_room_cache_is_cleared() {
    use matrix_sdk::deserialized_responses::TimelineEvent;
    use matrix_sdk::test_utils::mocks::RoomRelationsResponseTemplate;
    let server = MatrixMockServer::new().await;
    let client = server
        .client_builder()
        .on_builder(|b| {
            b.with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    let root = message("$root", "root", 1000);
    let mut reply = message("$reply", "in the thread", 2000);
    reply["content"]["m.relates_to"] = json!({"rel_type":"m.thread", "event_id":"$root",
        "is_falling_back":true, "m.in_reply_to":{"event_id":"$root"}});
    sync(&client, vec![root.clone(), reply.clone()], "1").await;

    let mut fetched = reply.clone();
    fetched["room_id"] = json!(ROOM);
    server
        .mock_room_relations()
        .match_target_event(matrix_sdk::ruma::EventId::parse("$root").unwrap())
        .ok(RoomRelationsResponseTemplate::default()
            .events(vec![Raw::from_json_string(fetched.to_string()).unwrap()]))
        .mount()
        .await;
    server
        .mock_room_event()
        .match_event_id()
        .ok(TimelineEvent::from_plaintext(Raw::from_json_string(root.to_string()).unwrap()))
        .mount()
        .await;

    let events: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
    registry.thread_gen.store(1, Ordering::SeqCst);
    let reached = Arc::new(AtomicBool::new(true));
    registry.thread_views.lock().unwrap().insert((ROOM.to_owned(), "$root".to_owned()), ActiveThread {
        room_id: ROOM.to_owned(),
        root_event_id: "$root".to_owned(),
        thread_gen: 1,
        timeline: None,
        task: None,
        pagination_busy: Arc::new(AtomicBool::new(false)),
        reached_start: Arc::clone(&reached),
        clear_epoch: Arc::new(AtomicU64::new(0)),
    });
    let lifecycle = registry.lifecycle_gen.load(Ordering::SeqCst);
    let task = tokio::spawn(open_thread_task(
        Arc::clone(&registry), client.clone(), ROOM.to_owned(), "$root".to_owned(),
        1, lifecycle, Arc::clone(&events)));

    let has_reply = |v: &serde_json::Value| v.to_string().contains("\"$reply\"");
    next_event(&events, |v| {
        (v["type"] == "thread_reset" || v["type"] == "thread_diff") && has_reply(v)
    }).await;
    tokio::time::sleep(Duration::from_millis(200)).await;
    reached.store(true, Ordering::SeqCst);

    let room = client.get_room(room_id!("!edits:localhost")).unwrap();
    client
        .event_cache()
        .expect("event cache")
        .clear_room(room.room_id())
        .await
        .unwrap();

    next_event(&events, |v| v["type"] == "thread_diff" && v["op"] == "clear").await;
    next_event(&events, |v| v["type"] == "thread_pagination" && v["state"] == "loading").await;
    next_event(&events, |v| v["type"] == "thread_diff" && has_reply(v)).await;

    // A pagination that began before a clear must not mark the new thread as started.
    let (timeline, epoch, busy) = {
        let guard = registry.thread_views.lock().unwrap();
        let thread = guard
            .get(&(ROOM.to_owned(), "$root".to_owned()))
            .unwrap();
        (thread.timeline.clone().unwrap(), Arc::clone(&thread.clear_epoch),
         Arc::clone(&thread.pagination_busy))
    };
    let deadline = Instant::now() + Duration::from_secs(5);
    while busy.load(Ordering::SeqCst) {
        assert!(Instant::now() < deadline, "the refill pagination never finished");
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    events.lock().unwrap().clear();
    let started = epoch.load(Ordering::SeqCst);
    epoch.fetch_add(1, Ordering::SeqCst);
    reached.store(false, Ordering::SeqCst);
    finish_thread_pagination(&registry, &timeline, &events, ROOM, "$root", 1, lifecycle,
                             &reached, &epoch, started, Ok(true));
    assert!(!reached.load(Ordering::SeqCst), "a stale answer marked the thread as started");
    next_event(&events, |v| v["type"] == "thread_pagination" && v["state"] == "loading").await;
    task.abort();
}

async fn next_event(
    events: &EventQueue,
    pred: impl Fn(&serde_json::Value) -> bool,
) -> serde_json::Value {
    let deadline = Instant::now() + Duration::from_secs(5);
    loop {
        let found = {
            let mut queue = events.lock().unwrap();
            let mut hit = None;
            while let Some(raw) = queue.pop_front() {
                let value: serde_json::Value = serde_json::from_str(&raw).unwrap();
                if pred(&value) {
                    hit = Some(value);
                    break;
                }
            }
            hit
        };
        if let Some(value) = found {
            return value;
        }
        assert!(Instant::now() < deadline, "the expected thread event never arrived");
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_stable_poll_is_a_poll_row_with_votes_from_both_namespaces() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    let poll = json!({"type":"m.poll.start", "event_id":"$poll", "sender":SENDER,
        "origin_server_ts":1000, "content":{"m.text":[{"body":"Lunch?"}],
        "m.poll":{"kind":"m.disclosed", "max_selections":1,
            "question":{"m.text":[{"body":"Lunch?"}]},
            "answers":[{"m.id":"a", "m.text":[{"body":"Pizza"}]},
                       {"m.id":"b", "m.text":[{"body":"Soup"}]}]}}});
    let reference = json!({"rel_type":"m.reference", "event_id":"$poll"});
    let stable_vote = json!({"type":"m.poll.response", "event_id":"$v1",
        "sender":"@bob:localhost", "origin_server_ts":2000,
        "content":{"m.selections":["a"], "m.relates_to":reference}});
    let unstable_vote = json!({"type":"org.matrix.msc3381.poll.response", "event_id":"$v2",
        "sender":"@carol:localhost", "origin_server_ts":2100,
        "content":{"org.matrix.msc3381.poll.response":{"answers":["a"]},
            "m.relates_to":reference}});
    sync(&client, vec![poll, stable_vote, unstable_vote, message("$after", "after", 3000)], "1")
        .await;
    let timeline = build(&client).await;
    let poll_row = wait_field(&timeline, "$poll", "msgtype", "poll").await;
    assert_eq!(poll_row["poll_question"], "Lunch?");
    assert_eq!(poll_row["poll_answers"].as_array().map(Vec::len), Some(2));
    wait_body(&timeline, "$after", "after").await;
    assert!(row(&timeline, "$v1").await.is_null(), "a vote is never a row");

    let room = client.get_room(room_id!("!edits:localhost")).unwrap();
    let mut watch = crate::stablepoll::Watch::default();
    let items = timeline.items().await;
    let ids = watch.observe(items.iter());
    assert_eq!(ids, vec!["$poll".to_owned()]);
    let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
    let changed = watch.refresh(&room, &registry.stable_poll_tallies, &ids, || true).await;
    assert_eq!(changed, ids);
    let poll_item = items
        .iter()
        .find(|item| item.as_event().and_then(|e| e.event_id()).map(|e| e.as_str()) == Some("$poll"))
        .unwrap();
    let rendered = item_to_json(poll_item, ROOM, "@bob:localhost", &registry);
    let pizza = &rendered["poll_answers"][0];
    assert_eq!(pizza["id"], "a");
    assert_eq!(pizza["count"], 2);
    assert_eq!(pizza["by_me"], true);
    assert_eq!(rendered["poll_total_voters"], 2);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_threaded_stable_poll_stays_out_of_the_main_timeline() {
    let server = MatrixMockServer::new().await;
    let client = server
        .client_builder()
        .on_builder(|b| {
            b.with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    let poll = json!({"type":"m.poll.start", "event_id":"$tpoll", "sender":SENDER,
        "origin_server_ts":2000, "content":{"m.text":[{"body":"In a thread?"}],
        "m.relates_to":{"rel_type":"m.thread", "event_id":"$root"},
        "m.poll":{"kind":"m.disclosed", "max_selections":1,
            "question":{"m.text":[{"body":"In a thread?"}]},
            "answers":[{"m.id":"y", "m.text":[{"body":"Yes"}]},
                       {"m.id":"n", "m.text":[{"body":"No"}]}]}}});
    sync(&client, vec![message("$root", "root", 1000), poll, message("$after", "after", 3000)],
         "1").await;
    let timeline = build(&client).await;
    wait_body(&timeline, "$after", "after").await;
    assert!(row(&timeline, "$tpoll").await.is_null(), "a threaded poll leaked into main");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_stable_poll_thread_root_in_the_panel_gets_its_tally_live() {
    let server = MatrixMockServer::new().await;
    let client = server
        .client_builder()
        .on_builder(|b| {
            b.with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    let poll = json!({"type":"m.poll.start", "event_id":"$root", "sender":SENDER,
        "origin_server_ts":1000, "content":{"m.text":[{"body":"Root?"}],
        "m.poll":{"kind":"m.disclosed", "max_selections":1,
            "question":{"m.text":[{"body":"Root?"}]},
            "answers":[{"m.id":"y", "m.text":[{"body":"Yes"}]},
                       {"m.id":"n", "m.text":[{"body":"No"}]}]}}});
    sync(&client, vec![poll.clone()], "1").await;
    let mut fetched = poll;
    fetched["room_id"] = json!(ROOM);
    server
        .mock_room_event()
        .match_event_id()
        .ok(matrix_sdk::deserialized_responses::TimelineEvent::from_plaintext(
            Raw::from_json_string(fetched.to_string()).unwrap()))
        .mount()
        .await;
    server
        .mock_room_relations()
        .match_target_event(matrix_sdk::ruma::EventId::parse("$root").unwrap())
        .ok(matrix_sdk::test_utils::mocks::RoomRelationsResponseTemplate::default())
        .mount()
        .await;

    let events: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
    registry.thread_gen.store(1, Ordering::SeqCst);
    registry.thread_views.lock().unwrap().insert((ROOM.to_owned(), "$root".to_owned()), ActiveThread {
        room_id: ROOM.to_owned(),
        root_event_id: "$root".to_owned(),
        thread_gen: 1,
        timeline: None,
        task: None,
        pagination_busy: Arc::new(AtomicBool::new(false)),
        reached_start: Arc::new(AtomicBool::new(false)),
        clear_epoch: Arc::new(AtomicU64::new(0)),
    });
    let lifecycle = registry.lifecycle_gen.load(Ordering::SeqCst);
    let task = tokio::spawn(open_thread_task(
        Arc::clone(&registry), client.clone(), ROOM.to_owned(), "$root".to_owned(),
        1, lifecycle, Arc::clone(&events)));

    let poll_row = |v: &serde_json::Value| {
        let rows = v["items"].as_array().cloned().unwrap_or_else(|| vec![v["item"].clone()]);
        rows.into_iter().find(|r| r["event_id"] == "$root" && r["msgtype"] == "poll")
    };
    next_event(&events, |v| {
        (v["type"] == "thread_reset" || v["type"] == "thread_diff") && poll_row(v).is_some()
    }).await;

    let vote = json!({"type":"m.poll.response", "event_id":"$v1", "sender":"@bob:localhost",
        "origin_server_ts":3000, "content":{"m.selections":["y"],
        "m.relates_to":{"rel_type":"m.reference", "event_id":"$root"}}});
    sync(&client, vec![vote], "2").await;
    next_event(&events, |v| {
        v["type"] == "thread_diff"
            && poll_row(v).is_some_and(|r| r["poll_total_voters"] == 1)
    }).await;
    task.abort();
}

async fn open_thread_over(
    held: Vec<serde_json::Value>,
    uncached_replies: Vec<serde_json::Value>,
) -> (MatrixMockServer, Client, EventQueue, tokio::task::JoinHandle<()>) {
    let server = MatrixMockServer::new().await;
    let client = server
        .client_builder()
        .on_builder(|b| {
            b.with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    let root = held.iter().find(|v| v["event_id"] == "$root").unwrap().clone();
    sync(&client, held, "1").await;
    let mut fetched = root;
    fetched["room_id"] = json!(ROOM);
    server
        .mock_room_event()
        .match_event_id()
        .ok(matrix_sdk::deserialized_responses::TimelineEvent::from_plaintext(
            Raw::from_json_string(fetched.to_string()).unwrap()))
        .mount()
        .await;
    let replies = uncached_replies
        .into_iter()
        .map(|mut reply| {
            reply["room_id"] = json!(ROOM);
            Raw::from_json_string(reply.to_string()).unwrap()
        })
        .collect();
    server
        .mock_room_relations()
        .match_target_event(matrix_sdk::ruma::EventId::parse("$root").unwrap())
        .ok(matrix_sdk::test_utils::mocks::RoomRelationsResponseTemplate::default()
            .events(replies))
        .mount()
        .await;

    let events: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
    registry.thread_gen.store(1, Ordering::SeqCst);
    registry.thread_views.lock().unwrap().insert((ROOM.to_owned(), "$root".to_owned()), ActiveThread {
        room_id: ROOM.to_owned(),
        root_event_id: "$root".to_owned(),
        thread_gen: 1,
        timeline: None,
        task: None,
        pagination_busy: Arc::new(AtomicBool::new(false)),
        reached_start: Arc::new(AtomicBool::new(false)),
        clear_epoch: Arc::new(AtomicU64::new(0)),
    });
    let lifecycle = registry.lifecycle_gen.load(Ordering::SeqCst);
    let task = tokio::spawn(open_thread_task(
        Arc::clone(&registry), client.clone(), ROOM.to_owned(), "$root".to_owned(),
        1, lifecycle, Arc::clone(&events)));
    (server, client, events, task)
}

fn thread_reply(id: &str, sender: &str, ts: u64) -> serde_json::Value {
    let mut reply = message(id, id, ts);
    reply["sender"] = json!(sender);
    reply["content"]["m.relates_to"] = json!({"rel_type":"m.thread", "event_id":"$root",
        "is_falling_back":true, "m.in_reply_to":{"event_id":"$root"}});
    reply
}

async fn thread_row(events: &EventQueue, id: &str) -> serde_json::Value {
    let rows = |v: &serde_json::Value| {
        v["items"].as_array().cloned().unwrap_or_else(|| vec![v["item"].clone()])
    };
    let found = next_event(events, |v| {
        (v["type"] == "thread_reset" || v["type"] == "thread_diff")
            && rows(v).iter().any(|r| r["event_id"] == id)
    })
    .await;
    assert_eq!(found["type"], "thread_diff", "{id} was in the snapshot, not appended");
    rows(&found).into_iter().find(|r| r["event_id"] == id).unwrap()
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn opening_a_thread_on_a_message_without_one_forwards_its_root_as_history() {
    let now = crate::push_verdict::now_ms();
    let (_server, client, events, task) =
        open_thread_over(vec![message("$root", "root", now - 5_000)], Vec::new()).await;
    let root = thread_row(&events, "$root").await;
    assert_eq!(root["backlog"], json!(true), "the root was announced as new: {root}");

    sync(&client, vec![thread_reply("$new", "@bob:localhost", crate::push_verdict::now_ms())],
         "2").await;
    let reply = thread_row(&events, "$new").await;
    assert!(reply.get("backlog").is_none(), "a live reply was marked as history: {reply}");
    task.abort();
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn opening_an_uncached_old_thread_forwards_its_replies_as_history() {
    let now = crate::push_verdict::now_ms();
    let (_server, _client, events, task) = open_thread_over(
        vec![message("$root", "root", now - 60_000), message("$later", "later", now - 10_000)],
        vec![thread_reply("$old", "@bob:localhost", now - 30_000)],
    )
    .await;
    let old = thread_row(&events, "$old").await;
    assert_eq!(old["backlog"], json!(true), "an old reply was announced as new: {old}");
    task.abort();
}

async fn sync_without_cache_wait(client: &Client, events: Vec<serde_json::Value>, pos: &str) {
    let mut response = v5::Response::new(pos.to_owned());
    let mut room = v5::response::Room::default();
    room.timeline = events
        .into_iter()
        .map(|v| Raw::from_json_string(v.to_string()).unwrap())
        .collect();
    response.rooms.insert(room_id!("!edits:localhost").to_owned(), room);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();
}

async fn edit_after_build(rounds: u32, original_cached_first: bool) -> Result<(), String> {
    for round in 0..rounds {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        sync_without_cache_wait(&client, vec![message("$old", "old", 1000)], "1").await;
        if original_cached_first {
            cached(&client, &["$old".to_owned()]).await;
        }
        let timeline = build(&client).await;
        sync_without_cache_wait(&client, vec![edit("$edit", "$old", "new", 2000)], "2").await;
        let deadline = Instant::now() + Duration::from_secs(5);
        loop {
            let body = row(&timeline, "$old").await["body"].clone();
            if body == "new" {
                break;
            }
            if Instant::now() >= deadline {
                return Err(format!("round {round}: the edit never arrived, row body {body}"));
            }
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    }
    Ok(())
}

/// An edit synced right after a timeline is built reaches it when the
/// original was already in the event cache.
#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_edit_synced_after_the_timeline_is_built_reaches_it() {
    edit_after_build(40, true).await.unwrap();
}

/// Measurement, not a gate: with the original still in flight to the event
/// cache when the timeline is built, the edit has been seen not to arrive.
#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
#[ignore = "documents an SDK window: see docs/open-items.md"]
async fn an_edit_is_lost_when_the_timeline_is_built_before_the_cache_has_the_original() {
    edit_after_build(40, false).await.unwrap();
}

async fn quote_row_of_unloaded_image(spoiler: bool, id: &str) -> serde_json::Value {
    quote_row_of_unloaded_image_after(spoiler, id, false).await
}

async fn quote_row_of_unloaded_image_after(
    spoiler: bool,
    id: &str,
    first_fetch_fails: bool,
) -> serde_json::Value {
    use matrix_sdk::deserialized_responses::TimelineEvent;
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    let mut reply = message("$reply", "a reply", 6000);
    reply["content"]["m.relates_to"] = json!({"m.in_reply_to":{"event_id":id}});
    sync(&client, vec![reply], "1").await;
    server.mock_room_state_encryption().plain().mount().await;
    let mut image = json!({"type":"m.room.message", "event_id":id, "sender":SENDER,
        "origin_server_ts":1000, "room_id":ROOM, "content":{"msgtype":"m.image",
        "body":"cat.png", "url":"mxc://localhost/cat", "info":{"mimetype":"image/png",
        "w":10, "h":10, "size":10}}});
    if spoiler {
        image["content"][crate::spoiler::UNSTABLE_SPOILER] = json!(true);
    }
    if first_fetch_fails {
        server.mock_room_event().match_event_id().error500().mock_once().mount().await;
    }
    server
        .mock_room_event()
        .match_event_id()
        .ok(TimelineEvent::from_plaintext(Raw::from_json_string(image.to_string()).unwrap()))
        .mount()
        .await;

    let timeline = Arc::new(build(&client).await);
    let (items, mut stream) = timeline.subscribe().await;
    let fetched = Arc::new(Mutex::new(HashSet::new()));
    fetch_missing_reply_details(&timeline, items.iter(), &fetched);
    {
        let timeline = Arc::clone(&timeline);
        tokio::spawn(async move {
            while let Some(diffs) = stream.next().await {
                for diff in diffs {
                    fetch_missing_reply_details(&timeline, diff_items(&diff).iter(), &fetched);
                }
            }
        });
    }
    wait_field(&timeline, "$reply", "reply_to_kind", "image").await;
    let mut rows = [row(&timeline, "$reply").await];
    let room = client.get_room(room_id!("!edits:localhost")).unwrap();
    annotate_room_gone_rows(&room, &mut rows).await;
    let [reply_row] = rows;
    reply_row
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_quote_of_an_unloaded_spoiler_image_has_no_thumbnail() {
    let quote = quote_row_of_unloaded_image(true, "$spoiled").await;
    assert!(quote.get("reply_to_media_key").is_none(), "spoiler thumbnail leaked: {quote}");
    let control = quote_row_of_unloaded_image(false, "$plainimage").await;
    assert!(control.get("reply_to_media_key").is_some(), "control lost its thumbnail: {control}");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_failed_first_spoiler_lookup_does_not_expose_the_thumbnail() {
    let quote = quote_row_of_unloaded_image_after(true, "$spoiledlater", true).await;
    assert!(quote.get("reply_to_media_key").is_none(), "spoiler thumbnail leaked: {quote}");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_valid_edit_that_adds_the_spoiler_marker_hides_the_quote() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    let image = |id: &str, sender: &str| {
        json!({"type":"m.room.message", "event_id":id, "sender":sender,
            "origin_server_ts":1000, "content":{"msgtype":"m.image",
            "body":"cat.png", "url":"mxc://localhost/cat"}})
    };
    let marked_edit = |id: &str, sender: &str, ts: u64| {
        let mut edit = image(id, sender);
        edit["origin_server_ts"] = json!(ts);
        edit["content"]["m.new_content"] = json!({"msgtype":"m.image", "body":"cat.png",
            "url":"mxc://localhost/cat"});
        edit["content"]["m.new_content"][crate::spoiler::UNSTABLE_SPOILER] = json!(true);
        edit["content"]["m.relates_to"] = json!({"rel_type":"m.replace", "event_id":"$marked"});
        edit
    };
    sync(&client, vec![image("$marked", SENDER)], "1").await;
    let room = client.get_room(room_id!("!edits:localhost")).unwrap();
    crate::spoiler::learn_replied_spoiler(&room, matrix_sdk::ruma::event_id!("$marked")).await;
    assert_eq!(crate::spoiler::replied_spoiler_state("$marked"), Some(false));

    sync(&client, vec![marked_edit("$forged", "@mallory:localhost", 2000)], "2").await;
    crate::spoiler::forget_replied_spoiler("$marked");
    crate::spoiler::learn_replied_spoiler(&room, matrix_sdk::ruma::event_id!("$marked")).await;
    assert_eq!(crate::spoiler::replied_spoiler_state("$marked"), Some(false));

    sync(&client, vec![marked_edit("$valid", SENDER, 3000)], "3").await;
    crate::spoiler::forget_replied_spoiler("$marked");
    crate::spoiler::learn_replied_spoiler(&room, matrix_sdk::ruma::event_id!("$marked")).await;
    assert_eq!(crate::spoiler::replied_spoiler_state("$marked"), Some(true));
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_file_swap_edit_gives_the_row_a_media_key_naming_the_new_file() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    let image = json!({"type":"m.room.message", "event_id":"$pic", "sender":SENDER,
        "origin_server_ts":1000, "content":{"msgtype":"m.image",
        "body":"old.png", "url":"mxc://localhost/old"}});
    let swap = |id: &str, name: &str, ts: u64| {
        json!({"type":"m.room.message", "event_id":id, "sender":SENDER,
            "origin_server_ts":ts, "content":{"msgtype":"m.image",
            "body":format!("* {name}"), "url":format!("mxc://localhost/{name}"),
            "m.new_content":{"msgtype":"m.image", "body":name,
                "url":format!("mxc://localhost/{name}")},
            "m.relates_to":{"rel_type":"m.replace", "event_id":"$pic"}}})
    };
    sync(&client, vec![image], "1").await;
    let timeline = build(&client).await;
    assert_eq!(wait_body(&timeline, "$pic", "old.png").await["media_key"], "$pic");

    let mut caption = swap("$caption", "old", 1500);
    caption["content"]["m.new_content"]["body"] = json!("a caption");
    sync(&client, vec![caption], "2").await;
    let row = wait_body(&timeline, "$pic", "a caption").await;
    assert_eq!(row["media_key"], "$pic", "a caption-only edit refetched the bytes: {row}");

    let registry = TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new())));
    let media_of = |key: &str| match registry.media_source(key, false) {
        Some((MediaSource::Plain(mxc), ..)) => mxc.to_string(),
        other => panic!("{key}: {other:?}"),
    };
    for (id, name, ts, pos) in [("$swap1", "new", 2000, "3"), ("$swap2", "third", 3000, "4")] {
        sync(&client, vec![swap(id, name, ts)], pos).await;
        wait_body(&timeline, "$pic", name).await;
        let item = timeline.items().await.iter().find_map(|item| {
            let event = item.as_event()?;
            (event.event_id().map(|e| e.as_str()) == Some("$pic"))
                .then(|| item_to_json(item, ROOM, "@me:localhost", &registry))
        });
        let key = item.unwrap()["media_key"].as_str().unwrap().to_owned();
        assert_eq!(key, format!("$pic#edit:{id}"));
        assert_eq!(media_of(&key), format!("mxc://localhost/{name}"));
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn successive_edits_report_their_effective_replacement_id() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    let original = json!({"type":"m.room.message", "event_id":"$same", "sender":SENDER,
        "origin_server_ts":1000, "content":{"msgtype":"m.image",
        "body":"same.png", "url":"mxc://localhost/same"}});
    let edit = |id: &str, ts: u64| {
        json!({"type":"m.room.message", "event_id":id, "sender":SENDER,
            "origin_server_ts":ts, "content":{"msgtype":"m.image",
            "body":"* same.png", "url":"mxc://localhost/same",
            "m.new_content":{"msgtype":"m.image", "body":"same.png",
                "url":"mxc://localhost/same"},
            "m.relates_to":{"rel_type":"m.replace", "event_id":"$same"}}})
    };
    sync(&client, vec![original], "1").await;
    let timeline = build(&client).await;
    let original_row = wait_body(&timeline, "$same", "same.png").await;
    assert!(
        original_row.get("replacement_event_id").is_none(),
        "an unedited row has no replacement: {original_row}"
    );

    for (id, ts, pos) in [("$edit1", 1500, "2"), ("$edit2", 2000, "3")] {
        sync(&client, vec![edit(id, ts)], pos).await;
        let row = wait_field(&timeline, "$same", "replacement_event_id", id).await;
        assert_eq!(row["media_key"], "$same", "media changed: {row}");
        assert_eq!(
            row["replacement_event_id"], id,
            "the row names the newest effective replacement: {row}"
        );
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_edit_uses_the_timeline_that_holds_the_event() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    sync(&client, vec![message("$old", "old", 1000)], "1").await;
    let holder = Arc::new(build(&client).await);
    wait_body(&holder, "$old", "old").await;
    let other = server.sync_joined_room(&client, room_id!("!empty:localhost")).await;
    let empty = Arc::new(TimelineBuilder::new(&other).build().await.unwrap());
    let id = matrix_sdk::ruma::event_id!("$old");
    let picked = timeline_holding(Arc::clone(&empty), Some(Arc::clone(&holder)), id).await;
    assert!(
        Arc::ptr_eq(&picked, &holder),
        "an event the live timeline does not hold is edited through the context timeline"
    );
    let picked = timeline_holding(Arc::clone(&holder), Some(Arc::clone(&empty)), id).await;
    assert!(Arc::ptr_eq(&picked, &holder));
    let picked = timeline_holding(Arc::clone(&empty), None, id).await;
    assert!(Arc::ptr_eq(&picked, &empty));
}

#[test]
fn media_keys_outlive_a_room_switch_and_keep_their_privacy() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let (_server, client) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let plain = server.sync_joined_room(&client, room_id!("!plain:localhost")).await;
        server.mock_room_state_encryption().plain().mount().await;
        plain.latest_encryption_state().await.unwrap();
        (server, client)
    });
    let stored = |name: &str| StoredMedia {
        source: MediaSource::Plain(format!("mxc://localhost/{name}").as_str().into()),
        thumbnail: None,
        filename: name.to_owned(),
        mimetype: None,
        declared_size: None,
    };
    let registry = Arc::new(TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new()))));
    let view = |room: &str, generation: u64| ActiveTimeline {
        hidden_reply_refresh: Vec::new(),
        hidden_reply_notify: Arc::new(tokio::sync::Notify::new()),
        room_id: room.to_owned(),
        room_gen: generation,
        timeline: None,
        task: None,
        pagination_busy: Arc::new(AtomicBool::new(false)),
        reached_start: Arc::new(AtomicBool::new(false)),
    };
    registry
        .views
        .lock()
        .unwrap()
        .insert("!plain:localhost".to_owned(), view("!plain:localhost", 1));
    registry
        .views
        .lock()
        .unwrap()
        .insert("!unknown:localhost".to_owned(), view("!unknown:localhost", 2));
    registry.remember_media(
        "!plain:localhost",
        "$public".to_owned(),
        stored("public"),
    );
    registry.remember_media(
        "!unknown:localhost",
        "$secret".to_owned(),
        stored("secret"),
    );
    registry.close_room_view(Some(&client), "!plain:localhost");
    registry.close_room_view(Some(&client), "!unknown:localhost");

    assert!(registry.media_source("$public", false).is_some());
    assert!(registry.media_source("$secret", false).is_some());
    assert!(!registry.media_from_encrypted_room("$public"));
    assert!(registry.media_from_encrypted_room("$secret"));
}

async fn open_list(client: &Client) -> (EventQueue, tokio::task::JoinHandle<()>) {
    let events: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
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
    let task = tokio::spawn(open_thread_list_task(
        registry, client.clone(), ROOM.to_owned(), 1, lifecycle, Arc::clone(&events)));
    (events, task)
}
async fn threaded_client(server: &MatrixMockServer) -> Client {
    let client = server
        .client_builder()
        .on_builder(|b| {
            b.with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    client
}
async fn listed_preview(events: &EventQueue, expected: &str) {
    next_event(events, |v| {
        v["type"] == "thread_list_reset"
            && v["items"][0]["root_event_id"] == "$root"
            && v["items"][0]["root_preview"] == expected
    })
    .await;
}
fn redaction(id: &str, target: &str, ts: u64) -> serde_json::Value {
    json!({"type":"m.room.redaction", "event_id":id, "sender":SENDER, "origin_server_ts":ts,
        "redacts":target, "content":{"redacts":target}})
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_root_edit_that_changes_the_event_type_is_not_shown() {
    let server = MatrixMockServer::new().await;
    let client = threaded_client(&server).await;
    sync(&client, vec![message("$before", "before", 500)], "1").await;
    let mut root = json!({"type":"m.sticker", "event_id":"$root", "sender":SENDER,
        "origin_server_ts":1000, "room_id":ROOM,
        "content":{"body":"cat", "url":"mxc://localhost/cat", "info":{}}});
    root["unsigned"] = json!({"m.relations": {
        "m.replace": edit("$bundled", "$root", "not a sticker", 1500)}});
    server
        .mock_room_threads()
        .ok(vec![Raw::from_json_string(root.to_string()).unwrap()], None)
        .mount()
        .await;
    server
        .mock_room_event()
        .match_event_id()
        .ok(matrix_sdk::deserialized_responses::TimelineEvent::from_plaintext(
            Raw::from_json_string(root.to_string()).unwrap(),
        ))
        .mount()
        .await;
    let (events, task) = open_list(&client).await;
    listed_preview(&events, "[sticker]").await;
    sync(&client, vec![edit("$live", "$root", "still not a sticker", 3000),
        message("$barrier", "barrier", 3100)], "2").await;
    tokio::time::sleep(Duration::from_millis(300)).await;
    let shown = events.lock().unwrap().iter().any(|raw| raw.contains("not a sticker"));
    assert!(!shown, "an edit of another event type replaced the root");
    task.abort();
}

#[test]
fn an_encrypted_root_takes_only_encrypted_edits() {
    use matrix_sdk::deserialized_responses::{
        AlgorithmInfo, EncryptionInfo, TimelineEvent, VerificationLevel, VerificationState,
    };
    let raw = |v: serde_json::Value| Raw::from_json_string(v.to_string()).unwrap();
    let info = EncryptionInfo {
        sender: matrix_sdk::ruma::owned_user_id!("@alice:localhost"),
        sender_device: None,
        forwarder: None,
        algorithm_info: AlgorithmInfo::MegolmV1AesSha2 {
            curve25519_key: "key".to_owned(),
            sender_claimed_keys: Default::default(),
            session_id: None,
        },
        verification_state: VerificationState::Unverified(VerificationLevel::UnsignedDevice),
    };
    let root = |encryption: Option<Arc<EncryptionInfo>>| RootRecord {
        raw: raw(message("$root", "original", 1000)),
        encryption,
        redacted: false,
    };
    let plain_edit = TimelineEvent::from_plaintext(raw(edit("$e", "$root", "new", 2000)));
    assert!(valid_root_edit(&root(None), &plain_edit, None).is_some());
    let encrypted = root(Some(Arc::new(info.clone())));
    assert!(valid_root_edit(&encrypted, &plain_edit, None).is_none());
    assert!(valid_root_edit(&encrypted, &plain_edit, Some(&info)).is_some());
}

#[test]
fn a_timestamp_tie_between_root_edits_keeps_the_larger_event_id() {
    use matrix_sdk::ruma::EventId;
    let root = EventId::parse("$root").unwrap();
    let content =
        || TimelineItemContent::MsgLike(matrix_sdk_ui::timeline::MsgLikeContent::redacted());
    let edit = |ts: u64, id: &str| RootEdit {
        ts,
        edit_id: EventId::parse(id).unwrap().to_owned(),
        content: content(),
    };
    let mut tally = ThreadTally::default();
    assert!(tally.edit_root(&root, edit(2000, "$b")));
    assert!(
        !tally.edit_root(&root, edit(2000, "$a")),
        "a smaller event id replaced a larger one at the same timestamp"
    );
    assert_eq!(tally.root_edits.get(&root).unwrap().edit_id.as_str(), "$b");
    assert!(tally.edit_root(&root, edit(2000, "$c")));
    assert_eq!(tally.root_edits.get(&root).unwrap().edit_id.as_str(), "$c");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_root_edit_timestamp_tie_takes_the_larger_event_id() {
    let server = MatrixMockServer::new().await;
    let client = threaded_client(&server).await;
    let mut root = message("$root", "original", 1000);
    sync(
        &client,
        vec![
            message("$before", "before", 500),
            root.clone(),
            edit("$z-late", "$root", "larger id wins", 1500),
            edit("$a-early", "$root", "smaller id loses", 1500),
        ],
        "1",
    )
    .await;
    root["room_id"] = json!(ROOM);
    server
        .mock_room_threads()
        .ok(vec![Raw::from_json_string(root.to_string()).unwrap()], None)
        .mount()
        .await;
    let (events, task) = open_list(&client).await;
    listed_preview(&events, "larger id wins").await;
    task.abort();
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn redactions_of_a_root_and_its_edits_reach_the_thread_list() {
    let server = MatrixMockServer::new().await;
    let client = threaded_client(&server).await;
    let mut root = message("$root", "original", 1000);
    sync(&client, vec![root.clone(), edit("$first", "$root", "first", 2000)], "1").await;
    root["room_id"] = json!(ROOM);
    server
        .mock_room_threads()
        .ok(vec![Raw::from_json_string(root.to_string()).unwrap()], None)
        .mount()
        .await;
    let (events, task) = open_list(&client).await;
    listed_preview(&events, "first").await;

    sync(&client, vec![redaction("$r1", "$first", 3000)], "2").await;
    listed_preview(&events, "original").await;

    sync(&client, vec![edit("$second", "$root", "second", 4000)], "3").await;
    listed_preview(&events, "second").await;

    sync(&client, vec![redaction("$r2", "$root", 5000)], "4").await;
    listed_preview(&events, "[message deleted]").await;
    task.abort();
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn redacting_a_never_edited_root_reaches_the_thread_list() {
    let server = MatrixMockServer::new().await;
    let client = threaded_client(&server).await;
    let mut root = message("$root", "original", 1000);
    sync(&client, vec![root.clone()], "1").await;
    root["room_id"] = json!(ROOM);
    server
        .mock_room_threads()
        .ok(vec![Raw::from_json_string(root.to_string()).unwrap()], None)
        .mount()
        .await;
    let (events, task) = open_list(&client).await;
    listed_preview(&events, "original").await;
    sync(&client, vec![redaction("$r", "$root", 2000)], "2").await;
    listed_preview(&events, "[message deleted]").await;
    task.abort();
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_thread_started_while_the_list_is_open_is_listed_like_the_others() {
    use matrix_sdk::deserialized_responses::TimelineEvent;
    let server = MatrixMockServer::new().await;
    let client = threaded_client(&server).await;
    let mut root = message("$root", "listed", 1000);
    sync(&client, vec![root.clone()], "1").await;
    root["room_id"] = json!(ROOM);
    server
        .mock_room_threads()
        .ok(vec![Raw::from_json_string(root.to_string()).unwrap()], None)
        .mount()
        .await;
    let (events, task) = open_list(&client).await;
    listed_preview(&events, "listed").await;

    let now = thread_list_now_ms();
    let mut fresh = json!({"type":"m.room.message", "event_id":"$fresh", "sender":SENDER,
        "origin_server_ts":now, "content":{"msgtype":"m.image", "body":"the hidden caption",
        "url":"mxc://localhost/cat"}});
    fresh["content"][crate::spoiler::UNSTABLE_SPOILER] = json!(true);
    let mut reply = message("$fr", "a reply", now + 1);
    reply["content"]["m.relates_to"] = json!({"rel_type":"m.thread", "event_id":"$fresh"});
    let mut served = fresh.clone();
    served["room_id"] = json!(ROOM);
    served["unsigned"] = json!({"m.relations": {"m.thread": {
        "count": 3, "current_user_participated": false, "latest_event": reply.clone()}}});
    server
        .mock_room_event()
        .match_event_id()
        .ok(TimelineEvent::from_plaintext(Raw::from_json_string(served.to_string()).unwrap()))
        .mount()
        .await;
    sync(&client, vec![fresh, reply], "2").await;
    next_event(&events, |v| {
        v["type"] == "thread_list_reset"
            && v["items"][0]["root_event_id"] == "$fresh"
            && v["items"][0]["root_preview"] == "[image]"
            && v["items"][0]["reply_count"] == 3
    })
    .await;
    task.abort();
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_root_already_redacted_when_listed_is_shown_deleted() {
    let server = MatrixMockServer::new().await;
    let client = threaded_client(&server).await;
    let mut root = message("$root", "original", 1000);
    sync(&client, vec![root.clone(), redaction("$r", "$root", 2000)], "1").await;
    root["room_id"] = json!(ROOM);
    server
        .mock_room_threads()
        .ok(vec![Raw::from_json_string(root.to_string()).unwrap()], None)
        .mount()
        .await;
    let (events, task) = open_list(&client).await;
    listed_preview(&events, "[message deleted]").await;
    task.abort();
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn the_thread_list_shows_the_latest_edit_of_its_root() {
    use matrix_sdk::deserialized_responses::TimelineEvent;
    let server = MatrixMockServer::new().await;
    let client = server
        .client_builder()
        .on_builder(|b| {
            b.with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    sync(&client, vec![message("$before", "before", 500)], "1").await;

    let mut root = message("$root", "original", 1000);
    root["room_id"] = json!(ROOM);
    root["unsigned"] = json!({"m.relations": {
        "m.replace": edit("$bundled", "$root", "bundled edit", 1500)}});
    server
        .mock_room_threads()
        .ok(vec![Raw::from_json_string(root.to_string()).unwrap()], None)
        .mount()
        .await;
    server
        .mock_room_event()
        .match_event_id()
        .ok(TimelineEvent::from_plaintext(Raw::from_json_string(root.to_string()).unwrap()))
        .mount()
        .await;

    let events: EventQueue = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(Arc::clone(&events)));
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
    let task = tokio::spawn(open_thread_list_task(
        Arc::clone(&registry), client.clone(), ROOM.to_owned(), 1, lifecycle,
        Arc::clone(&events)));
    let preview = |v: &serde_json::Value| {
        let text = v.to_string();
        assert!(!text.contains("forged"), "a forged edit was shown: {v}");
        assert!(!text.contains("\"stale\""), "an older edit replaced a newer one: {v}");
        v["type"] == "thread_list_reset"
            && v["items"][0]["root_event_id"] == "$root"
            && v["items"][0]["root_preview"].as_str().is_some()
    };

    next_event(&events, |v| preview(v) && v["items"][0]["root_preview"] == "bundled edit").await;

    sync(&client, vec![edit("$closed", "$root", "closed: original", 3000)], "2").await;
    next_event(&events, |v| preview(v) && v["items"][0]["root_preview"] == "closed: original")
        .await;

    let mut forged = edit("$forged", "$root", "forged", 4000);
    forged["sender"] = json!("@mallory:localhost");
    sync(&client, vec![forged], "3").await;
    sync(&client, vec![edit("$stale", "$root", "stale", 2000)], "4").await;
    sync(&client, vec![edit("$final", "$root", "final", 5000)], "5").await;
    let last = next_event(&events, |v| preview(v) && v["items"][0]["root_preview"] == "final")
        .await;
    assert_eq!(last["items"][0]["root_sender"], SENDER);
    task.abort();
}

async fn encrypted_original_and_plaintext_edit(server: &MatrixMockServer) -> Client {
    use matrix_sdk::ruma::{device_id, user_id};
    use matrix_sdk_base::crypto::{olm::EncryptionSettings, OlmMachine};
    let client = server.client_builder().build().await;
    client.encryption().wait_for_e2ee_initialization_tasks().await;
    let room_id = room_id!("!edits:localhost");
    let sender = OlmMachine::new(user_id!("@alice:localhost"), device_id!("FIRST")).await;
    sender
        .share_room_key(room_id, std::iter::empty(), EncryptionSettings::default())
        .await
        .unwrap();
    let mut original = message("$original", "original words", 1000);
    let content = Raw::from_json_string(original["content"].to_string()).unwrap();
    let sealed = sender
        .encrypt_room_event_raw(room_id, "m.room.message", &content)
        .await
        .unwrap();
    original["type"] = json!("m.room.encrypted");
    original["content"] = serde_json::from_str(sealed.content.json().get()).unwrap();
    let keys = sender.store().export_room_keys(|_| true).await.unwrap();
    {
        let machine = client.olm_machine_for_testing().await;
        let receiver = machine.as_ref().unwrap();
        receiver.store().import_exported_room_keys(keys, |_, _| {}).await.unwrap();
    }
    sync(
        &client,
        vec![original, edit("$forged", "$original", "FORGED caption", 2000)],
        "1",
    )
    .await;
    client
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_plaintext_edit_of_an_encrypted_message_is_not_the_room_preview() {
    let server = MatrixMockServer::new().await;
    let client = encrypted_original_and_plaintext_edit(&server).await;
    let room_id = room_id!("!edits:localhost");
    client.latest_events().await.expect("event cache").listen_to_room(room_id).await.unwrap();
    let room = client.get_room(room_id).unwrap();
    let deadline = Instant::now() + Duration::from_secs(5);
    while room.latest_event().event_id().as_deref().map(|id| id.as_str()) != Some("$forged") {
        assert!(
            Instant::now() < deadline,
            "matrix-sdk no longer offers the plaintext edit as the latest event: {:?}",
            room.latest_event().event_id()
        );
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    let payload = crate::room_payload(&room).await;
    assert_eq!(payload["last_message_preview"], "original words");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_plaintext_edit_of_an_encrypted_message_is_not_in_its_edit_history() {
    use matrix_sdk::test_utils::mocks::RoomRelationsResponseTemplate;
    let server = MatrixMockServer::new().await;
    let client = encrypted_original_and_plaintext_edit(&server).await;
    let mut forged = edit("$forged", "$original", "FORGED caption", 2000);
    forged["room_id"] = json!(ROOM);
    server
        .mock_room_relations()
        .match_target_event(matrix_sdk::ruma::EventId::parse("$original").unwrap())
        .ok(RoomRelationsResponseTemplate::default()
            .events(vec![Raw::from_json_string(forged.to_string()).unwrap()]))
        .mount()
        .await;
    let dir = std::env::temp_dir().join(format!("lightning-edit-history-{}", std::process::id()));
    let bridge = crate::RustClient::new(dir).expect("bridge");
    *bridge.client.lock().unwrap() = Some(client);
    crate::rooms::request_edit_history(&bridge, ROOM.to_owned(), "$original".to_owned()).unwrap();
    let deadline = Instant::now() + Duration::from_secs(5);
    let answer = loop {
        let found = bridge.events.lock().unwrap().iter()
            .map(|raw| serde_json::from_str::<serde_json::Value>(raw).unwrap())
            .find(|event| event["type"] == "message_edit_history");
        if found.is_some() || Instant::now() >= deadline {
            break found;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    };
    // Dropping the bridge's runtime on this one would panic.
    tokio::task::spawn_blocking(move || drop(bridge)).await.unwrap();
    let answer = answer.expect("no edit history arrived");
    assert_eq!(answer["ok"], true, "{answer}");
    let bodies: Vec<&str> = answer["revisions"].as_array().unwrap().iter()
        .map(|row| row["body"].as_str().unwrap()).collect();
    assert_eq!(bodies, ["original words"]);
}

async fn cached_in_room(client: &Client, room: &str, ids: &[String]) {
    let room = client
        .get_room(&matrix_sdk::ruma::RoomId::parse(room).unwrap())
        .unwrap();
    let (cache, _handles) = crate::sdk_room_cache(&room).await.unwrap();
    let deadline = Instant::now() + Duration::from_secs(5);
    for id in ids {
        let id = matrix_sdk::ruma::EventId::parse(id).unwrap();
        while cache.find_event(&id).await.unwrap().is_none() {
            assert!(Instant::now() < deadline, "{id} never reached the event cache");
            tokio::time::sleep(Duration::from_millis(5)).await;
        }
    }
}

pub(super) async fn sync_room(client: &Client, room: &str, events: Vec<serde_json::Value>, pos: &str) {
    let ids: Vec<String> = events
        .iter()
        .filter(|v| v.get("state_key").is_none())
        .filter_map(|v| v["event_id"].as_str().map(str::to_owned))
        .collect();
    let mut response = v5::Response::new(pos.to_owned());
    let mut body = v5::response::Room::default();
    body.timeline = events
        .into_iter()
        .map(|v| Raw::from_json_string(v.to_string()).unwrap())
        .collect();
    response
        .rooms
        .insert(matrix_sdk::ruma::RoomId::parse(room).unwrap(), body);
    client
        .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
        .await
        .unwrap();
    cached_in_room(client, room, &ids).await;
}

async fn build_in_room(client: &Client, room: &str) -> Timeline {
    TimelineBuilder::new(
        &client
            .get_room(&matrix_sdk::ruma::RoomId::parse(room).unwrap())
            .unwrap(),
    )
    .event_filter(lightning_event_filter)
    .with_focus(TimelineFocus::Live {
        hide_threaded_events: true,
    })
    .build()
    .await
    .unwrap()
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn timeline_matches_derived_fixtures() {
    use crate::derived_fixtures::{scenarios, ORIGINAL, ROOM as FIXTURE_ROOM};

    let server = MatrixMockServer::new().await;
    let mut deliveries: Vec<(String, Vec<String>)> = Vec::new();
    let mut rows: Vec<(String, serde_json::Value)> = Vec::new();
    let timeline_cases: Vec<_> = scenarios().iter().filter(|case| case.timeline).collect();
    for (index, case) in timeline_cases.iter().enumerate() {
        let client = server.client_builder().build().await;
        let original = case.original.as_ref().expect("timeline case has an original");
        sync_room(&client, FIXTURE_ROOM, vec![original.clone()], "1").await;
        let timeline = build_in_room(&client, FIXTURE_ROOM).await;
        let deadline = Instant::now() + Duration::from_secs(5);
        let before = loop {
            let row = row(&timeline, ORIGINAL).await;
            if row["event_id"] == ORIGINAL {
                break row;
            }
            assert!(Instant::now() < deadline, "{}: no original row: {row}", case.name);
            tokio::time::sleep(Duration::from_millis(20)).await;
        };
        if case.original_redacted() {
            assert_eq!(before["redacted"], true, "{}: {before}", case.name);
            assert_eq!(before["body"], "", "{}: {before}", case.name);
        } else {
            assert_eq!(
                before["body"],
                original["content"]["body"],
                "{}: {before}",
                case.name
            );
            assert_eq!(before["edited"], false, "{}: {before}", case.name);
        }
        let mut delivered = Vec::new();
        let mut pos = 2u32;
        for edit in case
            .edits
            .iter()
            .filter(|edit| edit["room_id"] == FIXTURE_ROOM)
        {
            sync_room(&client, FIXTURE_ROOM, vec![edit.clone()], &pos.to_string()).await;
            delivered.push(edit["event_id"].as_str().unwrap_or("").to_owned());
            pos += 1;
        }
        let barrier = format!("$barrier{index}");
        sync_room(
            &client,
            FIXTURE_ROOM,
            vec![message(&barrier, "barrier", 9_000_000 + index as u64)],
            &pos.to_string(),
        )
        .await;
        wait_body(&timeline, &barrier, "barrier").await;
        let after = row(&timeline, ORIGINAL).await;
        if case.original_redacted() {
            assert_eq!(after["redacted"], true, "{}: {after}", case.name);
            assert_eq!(after["body"], "", "{}: {after}", case.name);
        } else if let Some(expected) = &case.timeline_expected {
            assert_eq!(after["body"], expected.body, "{}: {after}", case.name);
            assert_eq!(after["edited"], expected.edited, "{}: {after}", case.name);
        } else {
            let want = case.expected.as_ref().expect("timeline case has expected content");
            assert_eq!(after["body"], want["body"], "{}: {after}", case.name);
            assert_eq!(
                after["edited"],
                case.selected_edit().is_some(),
                "{}: {after}",
                case.name
            );
        }
        deliveries.push((case.name.clone(), delivered));
        rows.push((case.name.clone(), after));
    }
    let order = |name: &str| -> Vec<String> {
        deliveries
            .iter()
            .find(|(case, _)| case == name)
            .unwrap_or_else(|| panic!("{name} was not delivered"))
            .1
            .clone()
    };
    let body = |name: &str| -> serde_json::Value {
        rows.iter()
            .find(|(case, _)| case == name)
            .unwrap_or_else(|| panic!("{name} has no row"))
            .1["body"]
            .clone()
    };
    assert_ne!(order("older edit arrives last"), order("older edit arrives first"));
    assert_ne!(order("equal timestamps"), order("equal timestamps reversed"));
    assert_ne!(body("older edit arrives last"), body("older edit arrives first"));
    assert_ne!(body("equal timestamps"), body("equal timestamps reversed"));
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn editing_media_captions_preserves_metadata_encryption_and_spoiler() {
    let server = MatrixMockServer::new().await;
    let client = server.client_builder().build().await;
    let own_id = client.user_id().unwrap().to_owned();
    let own = own_id.as_str();
    // The permissions of a key are a set: ruma may write them in any order.
    let sorted_ops = |file: &serde_json::Value| {
        let mut file = file.clone();
        if let Some(ops) = file.pointer_mut("/key/key_ops").and_then(|v| v.as_array_mut()) {
            ops.sort_by_key(|op| op.to_string());
        }
        file
    };
    let enc_file = json!({
        "v": "v2",
        "url": "mxc://localhost/enc1",
        "key": {
            "alg": "A256CTR",
            "ext": true,
            "k": "qcHVMSgYg-71CauWBezXI5qkaRb0LuIy-Wx5kIaHMIA",
            "key_ops": ["encrypt", "decrypt"],
            "kty": "oct",
        },
        "iv": "X85+XgHN+HEAAAAAAAAAAA",
        "hashes": { "sha256": "7jHGYSGzBf/mE4W5DGf1vU6Iw7NI0eXyV3NtP9yZw0E" },
    });
    let img = json!({
        "type": "m.room.message",
        "event_id": "$own_img",
        "sender": own,
        "origin_server_ts": 1000,
        "content": {
            "msgtype": "m.image",
            "body": "photo.jpg",
            "file": &enc_file,
            "info": {
                "mimetype": "image/jpeg",
                "size": 482_113,
                "w": 1280,
                "h": 720,
                "is_animated": false,
                "xyz.amorgan.blurhash": "LEHV6nWB2yk8pyo0adR*.7kCMdnj",
            },
        },
    });
    let video = json!({
        "type": "m.room.message",
        "event_id": "$own_vid",
        "sender": own,
        "origin_server_ts": 1100,
        "content": {
            "msgtype": "m.video",
            "body": "clip.mp4",
            "url": "mxc://localhost/vid1",
            "info": {
                "mimetype": "video/mp4",
                "size": 900_000,
                "w": 640,
                "h": 360,
                "duration": 4200,
                "xyz.amorgan.blurhash": "L6PZfSi_.AyE_3t7t7R**0o#DgR4",
            },
        },
    });
    let audio = json!({
        "type": "m.room.message",
        "event_id": "$own_aud",
        "sender": own,
        "origin_server_ts": 1200,
        "content": {
            "msgtype": "m.audio",
            "body": "voice.ogg",
            "url": "mxc://localhost/aud1",
            "info": { "mimetype": "audio/ogg", "size": 8192, "duration": 2500 },
            "org.matrix.msc3245.voice": {},
        },
    });
    let file_ev = json!({
        "type": "m.room.message",
        "event_id": "$own_file",
        "sender": own,
        "origin_server_ts": 1300,
        "content": {
            "msgtype": "m.file",
            "body": "report.pdf",
            "url": "mxc://localhost/file1",
            "info": { "mimetype": "application/pdf", "size": 12_345 },
        },
    });
    let spoiler = json!({
        "type": "m.room.message",
        "event_id": "$own_spoiler",
        "sender": own,
        "origin_server_ts": 1400,
        "content": {
            "msgtype": "m.image",
            "body": "secret.png",
            "file": &enc_file,
            "info": {
                "mimetype": "image/png",
                "size": 22_222,
                "w": 400,
                "h": 300,
                "xyz.amorgan.blurhash": "LEHV6nWB2yk8pyo0adR*.7kCMdnj",
            },
            "page.codeberg.everypizza.msc4193.spoiler": true,
            "page.codeberg.everypizza.msc4193.spoiler.reason": "twist",
        },
    });
    let other_img = json!({
        "type": "m.room.message",
        "event_id": "$other_img",
        "sender": SENDER,
        "origin_server_ts": 1500,
        "content": {
            "msgtype": "m.image",
            "body": "theirs.png",
            "url": "mxc://localhost/other1",
        },
    });
    sync(
        &client,
        vec![img, video, audio, file_ev, spoiler.clone(), other_img],
        "1",
    )
    .await;

    let room = client.get_room(room_id!("!edits:localhost")).unwrap();
    let md_spec = parse_body_spec("").unwrap();

    let added = room
        .make_edit_event(
            &EventId::parse("$own_img").unwrap(),
            caption_edit_content("**sunset**", &md_spec, vec![]),
        )
        .await
        .unwrap();
    let added_json = serde_json::to_value(&added).unwrap();
    assert_eq!(added_json["m.relates_to"]["rel_type"], "m.replace");
    assert_eq!(added_json["m.relates_to"]["event_id"], "$own_img");
    assert_eq!(added_json["m.mentions"], json!({}));
    assert_eq!(added_json["m.new_content"]["msgtype"], "m.image");
    assert_eq!(added_json["m.new_content"]["body"], "**sunset**");
    assert_eq!(added_json["m.new_content"]["filename"], "photo.jpg");
    assert_eq!(
        added_json["m.new_content"]["format"],
        "org.matrix.custom.html"
    );
    assert!(
        added_json["m.new_content"]["formatted_body"]
            .as_str()
            .unwrap_or_default()
            .contains("<strong>sunset</strong>")
    );
    assert_eq!(sorted_ops(&added_json["m.new_content"]["file"]), sorted_ops(&enc_file));
    assert_eq!(added_json["m.new_content"]["info"]["size"], 482_113);
    assert_eq!(
        added_json["m.new_content"]["info"]["xyz.amorgan.blurhash"],
        "LEHV6nWB2yk8pyo0adR*.7kCMdnj"
    );
    assert_eq!(added_json["m.new_content"]["info"]["is_animated"], false);
    assert_eq!(added_json["m.new_content"]["m.mentions"], json!({}));

    let removed = room
        .make_edit_event(
            &EventId::parse("$own_img").unwrap(),
            caption_edit_content("", &md_spec, vec![]),
        )
        .await
        .unwrap();
    let removed_json = serde_json::to_value(&removed).unwrap();
    assert_eq!(removed_json["m.new_content"]["body"], "photo.jpg");
    assert!(removed_json["m.new_content"].get("filename").is_none());
    assert!(removed_json["m.new_content"].get("format").is_none());
    assert!(removed_json["m.new_content"].get("formatted_body").is_none());
    assert_eq!(sorted_ops(&removed_json["m.new_content"]["file"]), sorted_ops(&enc_file));
    assert_eq!(removed_json["m.new_content"]["info"]["size"], 482_113);
    assert_eq!(
        removed_json["m.new_content"]["info"]["xyz.amorgan.blurhash"],
        "LEHV6nWB2yk8pyo0adR*.7kCMdnj"
    );

    for (id, kind, name, url, size) in [
        ("$own_vid", "m.video", "clip.mp4", "mxc://localhost/vid1", 900_000),
        ("$own_aud", "m.audio", "voice.ogg", "mxc://localhost/aud1", 8192),
        ("$own_file", "m.file", "report.pdf", "mxc://localhost/file1", 12_345),
    ] {
        let edited = room
            .make_edit_event(
                &EventId::parse(id).unwrap(),
                caption_edit_content("caption text", &md_spec, vec![]),
            )
            .await
            .unwrap();
        let val = serde_json::to_value(&edited).unwrap();
        assert_eq!(val["m.new_content"]["msgtype"], kind, "{id}");
        assert_eq!(val["m.new_content"]["body"], "caption text", "{id}");
        assert_eq!(val["m.new_content"]["filename"], name, "{id}");
        assert_eq!(val["m.new_content"]["url"], url, "{id}");
        assert_eq!(val["m.new_content"]["info"]["size"], size, "{id}");
    }

    let replaced_file = json!({
        "content": {
            "m.new_content": {
                "msgtype": "m.image",
                "body": "replacement caption",
                "filename": "new.png",
                "url": "mxc://localhost/replaced",
                "info": { "mimetype": "image/png", "size": 3333 },
            },
        },
    });
    let replacement = crate::timeline::caption_edit_on_latest(
        caption_edit_content("", &md_spec, vec![]),
        Some(&replaced_file),
    )
    .unwrap();
    let edited = room
        .make_edit_event(&EventId::parse("$own_img").unwrap(), replacement)
        .await
        .unwrap();
    let edited = serde_json::to_value(&edited).unwrap();
    assert_eq!(edited["m.relates_to"]["event_id"], "$own_img");
    assert_eq!(edited["m.new_content"]["body"], "new.png");
    assert_eq!(edited["m.new_content"]["url"], "mxc://localhost/replaced");
    assert_eq!(edited["m.new_content"]["info"]["size"], 3333);
    assert!(edited["m.new_content"].get("file").is_none());
    assert!(edited["m.new_content"].get("filename").is_none());

    let spoiler_added = build_spoiler_caption_edit(
        &room,
        &EventId::parse("$own_spoiler").unwrap(),
        caption_edit_content("spoiler note", &md_spec, vec![]),
        Some(&spoiler),
        None,
    )
    .await
    .unwrap();
    assert_eq!(spoiler_added["m.new_content"]["body"], "spoiler note");
    assert_eq!(spoiler_added["m.new_content"]["filename"], "secret.png");
    assert_eq!(sorted_ops(&spoiler_added["m.new_content"]["file"]), sorted_ops(&enc_file));
    assert_eq!(spoiler_added["m.new_content"]["info"]["size"], 22_222);
    assert_eq!(
        spoiler_added["m.new_content"]["info"]["xyz.amorgan.blurhash"],
        "LEHV6nWB2yk8pyo0adR*.7kCMdnj"
    );
    assert_eq!(
        spoiler_added["m.new_content"]["page.codeberg.everypizza.msc4193.spoiler"],
        true
    );
    assert_eq!(
        spoiler_added["m.new_content"]["page.codeberg.everypizza.msc4193.spoiler.reason"],
        "twist"
    );
    assert_eq!(
        spoiler_added["page.codeberg.everypizza.msc4193.spoiler"],
        true
    );

    let spoiler_removed = build_spoiler_caption_edit(
        &room,
        &EventId::parse("$own_spoiler").unwrap(),
        caption_edit_content("", &md_spec, vec![]),
        Some(&spoiler),
        None,
    )
    .await
    .unwrap();
    assert_eq!(spoiler_removed["m.new_content"]["body"], "secret.png");
    assert!(spoiler_removed["m.new_content"].get("filename").is_none());
    assert_eq!(
        spoiler_removed["m.new_content"]["page.codeberg.everypizza.msc4193.spoiler"],
        true
    );

    assert!(
        room.make_edit_event(
            &EventId::parse("$other_img").unwrap(),
            caption_edit_content("forged", &md_spec, vec![]),
        )
        .await
        .is_err(),
        "editing another user's media must be rejected"
    );
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn received_media_caption_edits_update_main_and_thread_timelines() {
    let server = MatrixMockServer::new().await;
    let client = server
        .client_builder()
        .on_builder(|b| {
            b.with_threading_support(matrix_sdk::ThreadingSupport::Enabled {
                with_subscriptions: false,
            })
        })
        .build()
        .await;
    let original_image = json!({
        "type": "m.room.message",
        "event_id": "$rimg",
        "sender": SENDER,
        "origin_server_ts": 1000,
        "content": {
            "msgtype": "m.image",
            "body": "cat.png",
            "url": "mxc://localhost/cat1",
            "info": { "mimetype": "image/png", "size": 4096, "w": 200, "h": 150 },
        },
    });
    let thread_video = json!({
        "type": "m.room.message",
        "event_id": "$tmedia",
        "sender": SENDER,
        "origin_server_ts": 2000,
        "content": {
            "msgtype": "m.video",
            "body": "demo.mp4",
            "url": "mxc://localhost/demo1",
            "info": { "mimetype": "video/mp4", "size": 9000 },
            "m.relates_to": {
                "rel_type": "m.thread",
                "event_id": "$mroot",
                "is_falling_back": true,
                "m.in_reply_to": { "event_id": "$mroot" },
            },
        },
    });
    sync(
        &client,
        vec![original_image, message("$mroot", "root", 1500), thread_video],
        "1",
    )
    .await;

    let main = build(&client).await;
    let room = client.get_room(room_id!("!edits:localhost")).unwrap();
    let thread = TimelineBuilder::new(&room)
        .event_filter(lightning_event_filter)
        .with_focus(TimelineFocus::Thread {
            thread_id: EventId::parse("$mroot").unwrap(),
        })
        .build()
        .await
        .unwrap();

    let before = wait_body(&main, "$rimg", "cat.png").await;
    assert_eq!(before["media_filename"], "");
    assert_eq!(before["edited"], false);
    assert_eq!(before["media_key"], "$rimg");

    let add_caption = json!({
        "type": "m.room.message",
        "event_id": "$rimg_edit1",
        "sender": SENDER,
        "origin_server_ts": 3000,
        "content": {
            "msgtype": "m.image",
            "body": "* hello",
            "filename": "cat.png",
            "url": "mxc://localhost/cat1",
            "m.new_content": {
                "msgtype": "m.image",
                "body": "hello",
                "filename": "cat.png",
                "format": "org.matrix.custom.html",
                "formatted_body": "<b>hello</b>",
                "url": "mxc://localhost/cat1",
                "info": { "mimetype": "image/png", "size": 4096, "w": 200, "h": 150 },
            },
            "m.relates_to": { "rel_type": "m.replace", "event_id": "$rimg" },
        },
    });
    sync(&client, vec![add_caption], "2").await;
    let after_add = wait_body(&main, "$rimg", "hello").await;
    assert_eq!(after_add["item_id"], before["item_id"]);
    assert_eq!(after_add["media_filename"], "cat.png");
    assert_eq!(after_add["formatted_body"], "<b>hello</b>");
    assert_eq!(after_add["edited"], true);
    assert_eq!(after_add["media_key"], "$rimg");
    assert_eq!(after_add["media_size"], 4096);

    let remove_caption = json!({
        "type": "m.room.message",
        "event_id": "$rimg_edit2",
        "sender": SENDER,
        "origin_server_ts": 4000,
        "content": {
            "msgtype": "m.image",
            "body": "* cat.png",
            "url": "mxc://localhost/cat1",
            "m.new_content": {
                "msgtype": "m.image",
                "body": "cat.png",
                "url": "mxc://localhost/cat1",
                "info": { "mimetype": "image/png", "size": 4096, "w": 200, "h": 150 },
            },
            "m.relates_to": { "rel_type": "m.replace", "event_id": "$rimg" },
        },
    });
    let forged = json!({
        "type": "m.room.message",
        "event_id": "$rimg_forged",
        "sender": "@mallory:localhost",
        "origin_server_ts": 4500,
        "content": {
            "msgtype": "m.image",
            "body": "* forged",
            "m.new_content": {
                "msgtype": "m.image",
                "body": "forged",
                "filename": "cat.png",
                "url": "mxc://localhost/cat1",
            },
            "m.relates_to": { "rel_type": "m.replace", "event_id": "$rimg" },
        },
    });
    let thread_edit = json!({
        "type": "m.room.message",
        "event_id": "$tmedia_edit",
        "sender": SENDER,
        "origin_server_ts": 5000,
        "content": {
            "msgtype": "m.video",
            "body": "* thread caption",
            "filename": "demo.mp4",
            "url": "mxc://localhost/demo1",
            "m.new_content": {
                "msgtype": "m.video",
                "body": "thread caption",
                "filename": "demo.mp4",
                "url": "mxc://localhost/demo1",
                "info": { "mimetype": "video/mp4", "size": 9000 },
            },
            "m.relates_to": { "rel_type": "m.replace", "event_id": "$tmedia" },
        },
    });
    sync(
        &client,
        vec![
            remove_caption,
            forged,
            thread_edit,
            message("$cap_barrier", "barrier", 6000),
        ],
        "3",
    )
    .await;
    wait_body(&main, "$cap_barrier", "barrier").await;
    let after_remove = wait_body(&main, "$rimg", "cat.png").await;
    assert_eq!(after_remove["media_filename"], "");
    assert!(after_remove["formatted_body"]
        .as_str()
        .unwrap_or_default()
        .is_empty());
    assert_eq!(after_remove["edited"], true);
    assert_eq!(after_remove["media_key"], "$rimg");

    let thread_after = wait_body(&thread, "$tmedia", "thread caption").await;
    assert_eq!(thread_after["media_filename"], "demo.mp4");
    assert_eq!(thread_after["edited"], true);
    assert!(
        row(&main, "$tmedia").await.is_null(),
        "thread media reply leaked into main timeline"
    );
}
