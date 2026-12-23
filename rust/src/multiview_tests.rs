use super::*;
use matrix_sdk::ruma::room_id;
use matrix_sdk::test_utils::mocks::MatrixMockServer;
use matrix_sdk::Client;
use std::collections::VecDeque;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

fn runtime() -> tokio::runtime::Runtime {
    tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .expect("runtime")
}

async fn encrypted_client(server: &MatrixMockServer) -> Client {
    let client = server
        .client_builder()
        .on_builder(|builder| {
            builder.with_encryption_settings(crate::encryption_settings())
        })
        .build()
        .await;
    client.encryption().wait_for_e2ee_initialization_tasks().await;
    client
}

async fn enable_backup(client: &Client) {
    let machine = client.olm_machine_for_testing().await;
    let backup = machine.as_ref().expect("olm machine").backup_machine();
    let key = matrix_sdk_base::crypto::store::types::BackupDecryptionKey::new();
    let public = key.megolm_v1_public_key();
    public.set_version("1".to_owned());
    backup
        .save_decryption_key(Some(key), Some("1".to_owned()))
        .await
        .expect("backup key stored");
    backup.enable_backup_v1(public).await.expect("backup enabled");
    assert!(client.encryption().backups().are_enabled().await);
}

async fn key_fetches_ending(server: &MatrixMockServer, suffix: &str) -> usize {
    server
        .server()
        .received_requests()
        .await
        .unwrap_or_default()
        .iter()
        .filter(|request| {
            let path = request.url.path();
            request.method.as_str() == "GET"
                && path.contains("/room_keys/keys/")
                && path.ends_with(suffix)
        })
        .count()
}

fn registry() -> Arc<TimelineRegistry> {
    Arc::new(TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new()))))
}

fn room_view(room: &str, generation: u64) -> ActiveTimeline {
    ActiveTimeline {
        hidden_reply_refresh: Vec::new(),
        hidden_reply_notify: Arc::new(tokio::sync::Notify::new()),
        room_id: room.to_owned(),
        room_gen: generation,
        timeline: None,
        task: None,
        pagination_busy: Arc::new(AtomicBool::new(false)),
        reached_start: Arc::new(AtomicBool::new(false)),
    }
}

fn insert_view(registry: &TimelineRegistry, room: &str, generation: u64) {
    registry
        .views
        .lock()
        .unwrap()
        .insert(room.to_owned(), room_view(room, generation));
}

fn insert_thread(registry: &TimelineRegistry, room: &str, root: &str, generation: u64) {
    registry.thread_views.lock().unwrap().insert(
        (room.to_owned(), root.to_owned()),
        ActiveThread {
            room_id: room.to_owned(),
            root_event_id: root.to_owned(),
            thread_gen: generation,
            timeline: None,
            task: None,
            pagination_busy: Arc::new(AtomicBool::new(false)),
            reached_start: Arc::new(AtomicBool::new(false)),
            clear_epoch: Arc::new(AtomicU64::new(0)),
        },
    );
}

#[test]
fn superseded_views_cannot_publish_before_the_first_reset_is_polled() {
    let registry = registry();
    let room = "!a:example.org";
    let other_room = "!b:example.org";
    let root = "$thread:example.org";
    let other_root = "$other:example.org";
    let (old_room, lifecycle) = registry.reserve_room_view(room).unwrap().unwrap();
    let (old_thread, _) = registry.reserve_thread_view(room, root).unwrap().unwrap();
    let (other_room_generation, _) = registry.reserve_room_view(other_room).unwrap().unwrap();
    let (other_thread_generation, _) =
        registry.reserve_thread_view(other_room, other_root).unwrap().unwrap();

    let event = |kind, room, root, generation| json!({
        "type": kind, "room_id": room, "thread_root_id": root,
        "room_generation": generation, "thread_generation": generation,
    });
    for (kind, view_room, view_root, generation) in [
        ("timeline_reset", room, "", old_room),
        ("thread_error", room, root, old_thread),
        ("timeline_reset", other_room, "", other_room_generation),
        ("thread_reset", other_room, other_root, other_thread_generation),
    ] {
        enqueue(&registry.events, event(kind, view_room, view_root, generation));
    }

    registry.close_room_view(None, room);
    let (new_room, _) = registry.reserve_room_view(room).unwrap().unwrap();
    let (new_thread, _) = registry.reserve_thread_view(room, root).unwrap().unwrap();
    assert_eq!(registry.events.lock().unwrap().len(), 2);

    registry.enqueue_room_view_event(
        room, old_room, lifecycle, event("timeline_error", room, "", old_room),
    );
    registry.enqueue_thread_view_event(
        room, root, old_thread, lifecycle, event("thread_reset", room, root, old_thread),
    );
    registry.enqueue_room_view_event(
        room, new_room, lifecycle, event("timeline_reset", room, "", new_room),
    );
    registry.enqueue_thread_view_event(
        room, root, new_thread, lifecycle, event("thread_reset", room, root, new_thread),
    );

    let queue = registry.events.lock().unwrap();
    let events: Vec<serde_json::Value> = queue.iter()
        .map(|raw| serde_json::from_str(raw).unwrap())
        .collect();
    assert_eq!(events.len(), 4);
    assert_eq!(events[0]["room_id"].as_str(), Some(other_room));
    assert_eq!(events[1]["thread_root_id"].as_str(), Some(other_root));
    assert_eq!(events[2]["room_generation"].as_u64(), Some(new_room));
    assert_eq!(events[3]["thread_generation"].as_u64(), Some(new_thread));
}

#[test]
fn opening_a_second_view_keeps_the_first_open_and_current() {
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .expect("runtime");
    let (_server, client, _room_a, _room_b) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let a = server
            .sync_joined_room(&client, room_id!("!a:localhost"))
            .await;
        let b = server
            .sync_joined_room(&client, room_id!("!b:localhost"))
            .await;
        server.mock_room_state_encryption().plain().mount().await;
        (server, client, a, b)
    });
    let registry = registry();
    runtime.block_on(async {
        registry
            .open_room_view(&runtime, client.clone(), "!a:localhost".to_owned())
            .unwrap();
        registry
            .open_room_view(&runtime, client, "!b:localhost".to_owned())
            .unwrap();
        let deadline = Instant::now() + Duration::from_secs(10);
        while registry.timeline_for("!a:localhost").is_none()
            || registry.timeline_for("!b:localhost").is_none()
        {
            assert!(Instant::now() < deadline, "both views must build");
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
    });
    let (_, generation_a, lifecycle) = registry.timeline_for("!a:localhost").expect("first view");
    assert!(registry.view_current("!a:localhost", generation_a, lifecycle));
    assert!(registry.timeline_for("!b:localhost").is_some());
    assert_eq!(registry.open_room_ids().len(), 2);
    registry.shutdown(&runtime);
}

#[test]
fn open_room_still_closes_every_other_view() {
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .expect("runtime");
    let client = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        server.client_builder().build().await
    });
    let registry = registry();
    registry
        .open_room_view(&runtime, client.clone(), "!a:localhost".to_owned())
        .unwrap();
    registry
        .open_room_view(&runtime, client.clone(), "!b:localhost".to_owned())
        .unwrap();
    registry.open_room(&runtime, client, "!c:localhost".to_owned());
    assert_eq!(
        registry.open_room_ids(),
        vec!["!c:localhost".to_owned()],
        "open_room must close every other room view"
    );
    registry.shutdown(&runtime);
}

#[test]
fn fifth_view_is_refused_with_view_limit() {
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .expect("runtime");
    let client = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        server.client_builder().build().await
    });
    let registry = registry();
    for index in 0..MAX_ROOM_VIEWS {
        insert_view(&registry, &format!("!r{index}:x"), index as u64 + 1);
    }
    assert_eq!(
        registry
            .open_room_view(&runtime, client.clone(), "!overflow:x".to_owned())
            .unwrap_err(),
        "view_limit"
    );
    assert_eq!(registry.open_room_ids().len(), MAX_ROOM_VIEWS);

    for index in 0..MAX_THREAD_VIEWS {
        insert_thread(
            &registry,
            "!r0:x",
            &format!("$root{index}"),
            index as u64 + 1,
        );
    }
    assert_eq!(
        registry
            .open_thread_view(&runtime, client, "!r0:x".to_owned(), "$overflow".to_owned(),)
            .unwrap_err(),
        "view_limit"
    );
    assert_eq!(
        registry.thread_views.lock().unwrap().len(),
        MAX_THREAD_VIEWS
    );
}

#[test]
fn closing_one_view_leaves_the_other_and_drops_its_read_cover() {
    let registry = registry();
    insert_view(&registry, "!a:x", 1);
    insert_view(&registry, "!b:x", 2);
    assert_eq!(registry.set_unthreaded_read_cover("!a:x", Some(5)), None);
    assert_eq!(registry.set_unthreaded_read_cover("!b:x", Some(7)), None);

    registry.close_room_view(None, "!a:x");

    assert!(!registry.views.lock().unwrap().contains_key("!a:x"));
    assert!(registry.views.lock().unwrap().contains_key("!b:x"));
    assert_eq!(registry.unthreaded_read_cover_ms("!a:x"), None);
    assert_eq!(registry.unthreaded_read_cover_ms("!b:x"), Some(7));
}

#[test]
fn a_stale_generation_of_a_reopened_view_is_rejected() {
    let registry = registry();
    let lifecycle = registry.lifecycle();
    insert_view(&registry, "!a:x", 5);
    assert!(registry.view_current("!a:x", 5, lifecycle));

    registry.close_room_view(None, "!a:x");
    insert_view(&registry, "!a:x", 9);

    assert!(!registry.view_current("!a:x", 5, lifecycle));
    assert!(registry.view_current("!a:x", 9, lifecycle));
}

#[test]
fn retire_media_on_close_keeps_other_views_media() {
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .expect("runtime");
    let client = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let public = server
            .sync_joined_room(&client, room_id!("!public:localhost"))
            .await;
        server.mock_room_state_encryption().plain().mount().await;
        public.latest_encryption_state().await.unwrap();
        client
    });
    let registry = registry();
    insert_view(&registry, "!public:localhost", 1);
    insert_view(&registry, "!private:localhost", 2);
    let media = |name: &str| StoredMedia {
        source: MediaSource::Plain(matrix_sdk::ruma::OwnedMxcUri::from(
            format!("mxc://example.org/{name}").as_str(),
        )),
        thumbnail: None,
        filename: name.to_owned(),
        mimetype: None,
        declared_size: None,
    };
    registry.remember_media("!public:localhost", "$public".to_owned(), media("public"));
    registry.remember_media(
        "!private:localhost",
        "$private".to_owned(),
        media("private"),
    );

    registry.close_room_view(Some(&client), "!public:localhost");
    assert!(
        registry.media_source("$private", false).is_some(),
        "closing the public view must keep the other view's source"
    );
    assert!(
        !registry.media_from_encrypted_room("$public"),
        "a retired public source must stay public"
    );

    registry.close_room_view(Some(&client), "!private:localhost");
    assert!(registry.media_source("$public", false).is_some());
    assert!(registry.media_source("$private", false).is_some());
    assert!(!registry.media_from_encrypted_room("$public"));
    assert!(registry.media_from_encrypted_room("$private"));
    assert!(!crate::rooms::media_may_be_from_encrypted_room(
        &client, &registry, "$public"
    ));
    assert!(
        crate::rooms::media_may_be_from_encrypted_room(&client, &registry, "$private"),
        "the private key must stay on the encrypted side of the kept-file policy"
    );
}

#[test]
fn media_provenance_overflow_is_fail_closed_and_evicts_sources() {
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .expect("runtime");
    let client = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let public = server
            .sync_joined_room(&client, room_id!("!public:localhost"))
            .await;
        server.mock_room_state_encryption().plain().mount().await;
        public.latest_encryption_state().await.unwrap();
        client
    });
    let registry = registry();
    insert_view(&registry, "!public:localhost", 1);
    let media = StoredMedia {
        source: MediaSource::Plain(matrix_sdk::ruma::OwnedMxcUri::from(
            "mxc://example.org/overflow",
        )),
        thumbnail: None,
        filename: "overflow".to_owned(),
        mimetype: None,
        declared_size: None,
    };
    registry.remember_media("!public:localhost", "$kept".to_owned(), media);
    registry.encrypted_room_media.lock().unwrap().lost = true;
    assert!(registry.media_from_encrypted_room("$unseen"));
    registry.close_room_view(Some(&client), "!public:localhost");
    assert!(
        registry.media_source("$kept", false).is_none(),
        "eviction must clear sources rather than guess their privacy"
    );
}

#[test]
fn backup_attempt_marks_are_per_room() {
    let registry = registry();
    insert_view(&registry, "!b:x", 1);
    insert_view(&registry, "!a:x", 2);
    insert_view(&registry, "!c:x", 3);

    let mut rooms = registry.open_room_ids();
    rooms.sort();
    assert_eq!(
        rooms,
        vec!["!a:x".to_owned(), "!b:x".to_owned(), "!c:x".to_owned(),]
    );

    for room in &rooms {
        assert!(registry.mark_backup_attempt(room), "first pass per room");
    }
    assert!(
        !registry.mark_backup_attempt("!a:x"),
        "a second pass inside the same lifecycle is already recorded"
    );
    assert!(registry.mark_backup_attempt("!a:x\u{1f}SESSION"));
    registry.clear_backup_attempt("!a:x");
    assert!(registry.mark_backup_attempt("!a:x"));
}

#[test]
fn backup_epoch_admits_only_the_focused_view_then_focus_admits_the_other_once() {
    let runtime = runtime();
    let (server, client) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = encrypted_client(&server).await;
        enable_backup(&client).await;
        (server, client)
    });
    let registry = registry();
    let focused = "!focused:aaa.localhost";
    let other = "!other:bbb.localhost";
    insert_view(&registry, other, 1);
    insert_view(&registry, focused, 2);
    *registry.focused.lock().unwrap() = Some(focused.to_owned());

    runtime.block_on(async {
        registry.reset_backup_attempts();
        registry.download_focused_backup_keys(&client).await;
        assert_eq!(
            key_fetches_ending(&server, "aaa.localhost").await, 2,
            "the focused view gets its one bounded whole-room pass"
        );
        assert_eq!(
            key_fetches_ending(&server, "bbb.localhost").await, 0,
            "the other open view must wait for its own admission"
        );

        assert!(registry.focus_room_view(&runtime, client.clone(), other));
        let deadline = Instant::now() + Duration::from_secs(10);
        while key_fetches_ending(&server, "bbb.localhost").await == 0 {
            assert!(Instant::now() < deadline, "focus did not admit the view");
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
        assert!(registry.focus_room_view(&runtime, client.clone(), other));
        while key_fetches_ending(&server, "bbb.localhost").await < 2 {
            assert!(Instant::now() < deadline, "the bounded pass did not finish");
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
        tokio::time::sleep(Duration::from_millis(100)).await;
        assert_eq!(
            key_fetches_ending(&server, "bbb.localhost").await, 2,
            "focusing again inside the same attempt budget must not fetch again"
        );
        assert_eq!(
            key_fetches_ending(&server, "aaa.localhost").await, 2,
            "focusing the other view must not disturb the first one"
        );
    });
    registry.shutdown(&runtime);
}

#[test]
fn a_backup_completion_from_a_closed_view_is_ignored() {
    let registry = registry();
    let room = "!a:x";
    insert_view(&registry, room, 5);
    let lifecycle = registry.lifecycle();
    let epoch = registry.backup_epoch();
    assert!(registry.mark_backup_attempt_in(epoch, room, Instant::now()));
    registry.close_room_view(None, room);
    insert_view(&registry, room, 9);

    assert!(
        !registry.finish_backup_pass_in_view(epoch, room, Some(5), lifecycle, false),
        "a pass for the closed generation is stale"
    );
    assert!(
        !registry.mark_backup_attempt_in(epoch, room, Instant::now()),
        "a stale completion must not clear the reopened view's mark"
    );
    assert!(
        registry.finish_backup_pass_in_view(epoch, room, Some(9), lifecycle, false),
        "the current generation's completion is accepted"
    );
    assert!(
        registry.mark_backup_attempt_in(epoch, room, Instant::now()),
        "the current view's failed pass frees its mark"
    );
}

fn ffi_error(result: *mut std::ffi::c_char) -> String {
    assert!(!result.is_null(), "FFI must return a string");
    let message = unsafe { std::ffi::CStr::from_ptr(result) }
        .to_string_lossy()
        .into_owned();
    unsafe { crate::mx_rust_free_cstring(result) };
    message
}

#[test]
fn view_ffi_rejects_null_and_invalid_arguments() {
    let bad_utf8 = [0xffu8, 0u8];
    let bad = bad_utf8.as_ptr() as *const std::ffi::c_char;
    unsafe {
        assert!(ffi_error(crate::mx_rust_timeline_view_open(
            std::ptr::null_mut(),
            std::ptr::null(),
        ))
        .starts_with("error"));
        assert!(ffi_error(crate::mx_rust_timeline_view_close(
            std::ptr::null_mut(),
            std::ptr::null(),
        ))
        .starts_with("error"));
        assert!(ffi_error(crate::mx_rust_thread_view_open(
            std::ptr::null_mut(),
            std::ptr::null(),
            std::ptr::null(),
        ))
        .starts_with("error"));
        assert!(ffi_error(crate::mx_rust_thread_view_close(
            std::ptr::null_mut(),
            std::ptr::null(),
            std::ptr::null(),
        ))
        .starts_with("error"));

        assert!(
            ffi_error(crate::mx_rust_timeline_view_open(std::ptr::null_mut(), bad,))
                .starts_with("error")
        );
        assert!(ffi_error(crate::mx_rust_timeline_view_close(
            std::ptr::null_mut(),
            bad,
        ))
        .starts_with("error"));
        assert!(ffi_error(crate::mx_rust_thread_view_open(
            std::ptr::null_mut(),
            bad,
            bad,
        ))
        .starts_with("error"));
        assert!(ffi_error(crate::mx_rust_thread_view_close(
            std::ptr::null_mut(),
            bad,
            bad,
        ))
        .starts_with("error"));
    }
}

#[test]
fn a_read_cover_completion_from_a_closed_view_is_dropped() {
    let registry = registry();
    insert_view(&registry, "!a:x", 1);
    let lifecycle = registry.lifecycle();
    assert_eq!(
        registry.set_unthreaded_read_cover_current("!a:x", 1, lifecycle, Some(5),),
        Some(None)
    );
    registry.close_room_view(None, "!a:x");
    insert_view(&registry, "!a:x", 2);
    assert_eq!(
        registry.set_unthreaded_read_cover_current("!a:x", 1, lifecycle, Some(6),),
        None,
        "the closed view's slow read must not land on the reopened view"
    );
    assert_eq!(registry.unthreaded_read_cover_ms("!a:x"), None);
    assert_eq!(
        registry.set_unthreaded_read_cover_current("!a:x", 2, lifecycle, Some(7),),
        Some(None)
    );
    assert_eq!(registry.unthreaded_read_cover_ms("!a:x"), Some(7));
}

#[test]
fn a_failed_pending_view_is_reclaimed_and_reuses_its_slot() {
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .expect("runtime");
    let client = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        server.client_builder().build().await
    });
    let registry = registry();
    registry
        .open_room_view(&runtime, client.clone(), "!missing:x".to_owned())
        .unwrap();
    let deadline = Instant::now() + Duration::from_secs(10);
    while registry.views.lock().unwrap().contains_key("!missing:x") {
        assert!(
            Instant::now() < deadline,
            "the failed view was not reclaimed"
        );
        std::thread::sleep(Duration::from_millis(20));
    }
    registry
        .open_room_view(&runtime, client.clone(), "!reused:x".to_owned())
        .expect("the reclaimed slot must be reusable");
    assert!(registry.views.lock().unwrap().contains_key("!reused:x"));
    registry.shutdown(&runtime);
}

#[test]
fn a_refused_fifth_view_leaves_subscriptions_unchanged() {
    use crate::warm_rooms::SubscriptionSet;
    use matrix_sdk::ruma::OwnedRoomId;

    let registry = registry();
    let mut subscriptions = SubscriptionSet::default();
    for index in 0..MAX_ROOM_VIEWS {
        let room = format!("!r{index}:x");
        insert_view(&registry, &room, index as u64 + 1);
        subscriptions.open(OwnedRoomId::try_from(room.as_str()).unwrap());
    }
    let before = subscriptions.desired();
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .expect("runtime");
    let client = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        server.client_builder().build().await
    });
    assert_eq!(
        registry
            .open_room_view(&runtime, client, "!fifth:x".to_owned())
            .unwrap_err(),
        "view_limit"
    );
    assert_eq!(
        subscriptions.desired(),
        before,
        "a refused view must not touch the warm subscription set"
    );
}

#[test]
fn a_key_import_retries_every_open_view_and_skips_closed_ones() {
    let runtime = runtime();
    let (server, client) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        server
            .sync_joined_room(&client, room_id!("!a:localhost"))
            .await;
        server
            .sync_joined_room(&client, room_id!("!b:localhost"))
            .await;
        server.mock_room_state_encryption().plain().mount().await;
        (server, client)
    });
    let _ = server;
    let events: Arc<Mutex<VecDeque<String>>> = Arc::new(Mutex::new(VecDeque::new()));
    let registry = Arc::new(TimelineRegistry::new(events.clone()));
    runtime.block_on(async {
        registry
            .open_room_view(&runtime, client.clone(), "!a:localhost".to_owned())
            .unwrap();
        registry
            .open_room_view(&runtime, client.clone(), "!b:localhost".to_owned())
            .unwrap();
        let deadline = Instant::now() + Duration::from_secs(10);
        while registry.timeline_for("!a:localhost").is_none()
            || registry.timeline_for("!b:localhost").is_none()
        {
            assert!(Instant::now() < deadline, "both views must build");
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
        let started = |events: &Arc<Mutex<VecDeque<String>>>, room: &str| {
            events
                .lock()
                .unwrap()
                .iter()
                .filter(|raw| {
                    raw.contains("\"type\":\"timeline_retry_decryption\"")
                        && raw.contains("\"state\":\"started\"")
                        && raw.contains(room)
                })
                .count()
        };
        let sessions = || {
            vec![
                ("!a:localhost".to_owned(), vec!["SESSION_A".to_owned()]),
                ("!b:localhost".to_owned(), vec!["SESSION_B".to_owned()]),
            ]
        };

        events.lock().unwrap().clear();
        registry.retry_decryption_after_import(&client, &sessions()).await;
        assert_eq!(started(&events, "!a:localhost"), 1);
        assert_eq!(started(&events, "!b:localhost"), 1);

        registry.close_room_view(Some(&client), "!b:localhost");
        events.lock().unwrap().clear();
        registry.retry_decryption_after_import(&client, &sessions()).await;
        assert_eq!(started(&events, "!a:localhost"), 1);
        assert_eq!(
            started(&events, "!b:localhost"), 0,
            "a closed view must not be retried"
        );
    });
    registry.shutdown(&runtime);
}

#[test]
fn identity_ownership_follows_visible_views_and_reload_at_live() {
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .expect("runtime");
    let (_server, client, _room_a, _room_b) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let a = server
            .sync_joined_room(&client, room_id!("!a:localhost"))
            .await;
        let b = server
            .sync_joined_room(&client, room_id!("!b:localhost"))
            .await;
        server.mock_room_state_encryption().plain().mount().await;
        (server, client, a, b)
    });
    let timeline = registry();
    let events: crate::EventQueueRef = Arc::new(Mutex::new(VecDeque::new()));
    let identities = crate::identities::Registry::new();

    runtime.block_on(async {
        timeline
            .open_room_view(&runtime, client.clone(), "!a:localhost".to_owned())
            .unwrap();
    });
    let first = identities.sync_visible(&events, &timeline.open_room_ids());
    assert_eq!(first.len(), 1);

    runtime.block_on(async {
        timeline
            .open_room_view(&runtime, client.clone(), "!a:localhost".to_owned())
            .unwrap();
    });
    assert!(identities
        .sync_visible(&events, &timeline.open_room_ids())
        .is_empty());
    assert_eq!(identities.live_handlers(), 1);

    runtime.block_on(async {
        timeline
            .open_room_view(&runtime, client.clone(), "!b:localhost".to_owned())
            .unwrap();
    });
    assert_eq!(
        identities
            .sync_visible(&events, &timeline.open_room_ids())
            .len(),
        1
    );
    assert_eq!(identities.live_handlers(), 2);

    let a_generation = first[0].1;
    assert!(identities.publish_snapshot(&events, "!a:localhost", a_generation, &[]));
    runtime.block_on(async {
        timeline.reload_room_at_live(
            &runtime,
            client.clone(),
            "!b:localhost".to_owned(),
        );
    });
    let visible = timeline.open_room_ids();
    assert_eq!(visible, vec!["!b:localhost".to_owned()]);
    assert!(identities.sync_visible(&events, &visible).is_empty());
    assert_eq!(identities.live_handlers(), 1);
    assert!(!identities.is_current("!a:localhost", a_generation));
    let queued: Vec<serde_json::Value> = {
        let mut guard = events.lock().unwrap();
        guard
            .drain(..)
            .map(|line| serde_json::from_str(&line).unwrap())
            .collect()
    };
    assert!(queued
        .iter()
        .all(|event| event["room_id"] != "!a:localhost"));
    runtime.block_on(async {
        timeline.close_room_view(Some(&client), "!b:localhost");
    });
    timeline.shutdown(&runtime);
}

#[test]
fn a_decrypted_thread_reply_missing_from_the_open_thread_enters_it() {
    use matrix_sdk::ruma::{
        api::client::sync::sync_events::msc4186 as v5, device_id,
        events::AnySyncTimelineEvent, serde::Raw, UserId,
    };
    use matrix_sdk_base::crypto::{olm::EncryptionSettings, OlmMachine};
    use matrix_sdk_base::RequestedRequiredStates;
    use matrix_sdk_ui::timeline::TimelineFocus;
    use serde_json::json;

    let runtime = runtime();
    let registry = registry();
    let room_id = "!threadutd:localhost";
    let root = "$threadroot:localhost";
    let reply = "$threadreply:localhost";
    runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = encrypted_client(&server).await;
        let room_typed = room_id!("!threadutd:localhost");

        let sender =
            OlmMachine::new(&UserId::parse("@alice:localhost").unwrap(), device_id!("SENDER"))
                .await;
        sender
            .share_room_key(&room_typed, std::iter::empty(), EncryptionSettings::default())
            .await
            .unwrap();
        let root_content = json!({"msgtype": "m.text", "body": "root"});
        let reply_content = json!({
            "msgtype": "m.text", "body": "reply",
            "m.relates_to": {
                "rel_type": "m.thread", "event_id": root,
                "is_falling_back": true, "m.in_reply_to": {"event_id": root},
            },
        });
        let mut timeline_events: Vec<Raw<AnySyncTimelineEvent>> = Vec::new();
        for (event_id, content, ts) in
            [(root, root_content, 1_000u64), (reply, reply_content, 2_000u64)]
        {
            let raw_content = Raw::from_json_string(content.to_string()).unwrap();
            let encrypted = sender
                .encrypt_room_event_raw(&room_typed, "m.room.message", &raw_content)
                .await
                .unwrap();
            let mut content: serde_json::Value =
                serde_json::from_str(encrypted.content.json().get()).unwrap();
            // The encryptor copies the thread relation into the cleartext;
            // drop it so the reply arrives as a client that sends none does.
            if let Some(object) = content.as_object_mut() {
                object.remove("m.relates_to");
            }
            timeline_events.push(
                Raw::from_json_string(
                    json!({
                        "event_id": event_id, "type": "m.room.encrypted",
                        "sender": "@alice:localhost", "origin_server_ts": ts,
                        "content": content,
                    })
                    .to_string(),
                )
                .unwrap(),
            );
        }

        let mut response = v5::Response::new("pos-1".to_owned());
        let mut entry = v5::response::Room::default();
        entry.required_state = vec![
            Raw::from_json_string(
                json!({
                    "type": "m.room.encryption", "state_key": "",
                    "event_id": "$encryption", "origin_server_ts": 500u64,
                    "sender": "@alice:localhost",
                    "content": {"algorithm": "m.megolm.v1.aes-sha2"},
                })
                .to_string(),
            )
            .unwrap(),
        ];
        entry.timeline = timeline_events;
        response.rooms.insert(room_typed.to_owned(), entry);
        client
            .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
            .await
            .expect("sync processed");
        let room = client.get_room(room_typed).expect("room known");

        let timeline = Arc::new(
            crate::timeline::lightning_timeline_builder(&room)
                .with_focus(TimelineFocus::Thread {
                    thread_id: matrix_sdk::ruma::EventId::parse(root).unwrap(),
                })
                .build()
                .await
                .expect("thread timeline"),
        );
        let reply_id = matrix_sdk::ruma::EventId::parse(reply).unwrap();
        assert!(
            timeline.item_by_event_id(&reply_id).await.is_none(),
            "premise: the undecryptable reply is not in the open thread"
        );
        registry.thread_views.lock().unwrap().insert(
            (room_id.to_owned(), root.to_owned()),
            ActiveThread {
                room_id: room_id.to_owned(),
                root_event_id: root.to_owned(),
                thread_gen: 1,
                timeline: Some(Arc::clone(&timeline)),
                task: None,
                pagination_busy: Arc::new(std::sync::atomic::AtomicBool::new(false)),
                reached_start: Arc::new(std::sync::atomic::AtomicBool::new(false)),
                clear_epoch: Arc::new(std::sync::atomic::AtomicU64::new(0)),
            },
        );

        let receiver_guard = client.olm_machine_for_testing().await;
        let receiver = receiver_guard.as_ref().expect("olm machine");
        let keys = sender.store().export_room_keys(|_| true).await.unwrap();
        receiver
            .store()
            .import_exported_room_keys(keys, |_, _| {})
            .await
            .unwrap();
        let (cache, _handles) = crate::sdk_room_cache(&room).await.unwrap();
        let deadline = Instant::now() + Duration::from_secs(10);
        loop {
            let decrypted = cache
                .find_event(&reply_id)
                .await
                .unwrap()
                .is_some_and(|event| event.encryption_info().is_some());
            if decrypted {
                break;
            }
            assert!(Instant::now() < deadline, "the reply never decrypted in the room cache");
            tokio::time::sleep(Duration::from_millis(20)).await;
        }
        assert!(
            timeline.item_by_event_id(&reply_id).await.is_none(),
            "premise: redecryption alone does not enter the open thread"
        );

        let still_missing = registry
            .insert_resolved_replies_into_open_threads(&client, room_id, &[reply.to_owned()])
            .await;
        assert_eq!(still_missing, 0);
        assert!(
            timeline.item_by_event_id(&reply_id).await.is_some(),
            "the decrypted reply must enter the open thread"
        );
    });
    registry.shutdown(&runtime);
}

const ORDER_ROOM: &str = "!places:localhost";

struct OrderFixture {
    registry: Arc<TimelineRegistry>,
    client: Client,
    room: matrix_sdk::Room,
    server: MatrixMockServer,
    runtime: tokio::runtime::Runtime,
}

impl OrderFixture {
    fn new() -> Self {
        use matrix_sdk::ruma::{event_id, mxc_uri};

        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .expect("runtime");
        let (server, client, room) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server.mock_room_state_encryption().plain().mount().await;
            server.mock_authenticated_media_config().ok_default().mount().await;
            server.mock_upload().ok(mxc_uri!("mxc://localhost/place")).mount().await;
            server.mock_room_send().ok(event_id!("$first")).up_to_n_times(1).mount().await;
            server.mock_room_send().ok(event_id!("$second")).mount().await;
            let room = server
                .sync_joined_room(&client, room_id!("!places:localhost"))
                .await;
            room.latest_encryption_state().await.expect("encryption state");
            (server, client, room)
        });
        let registry = registry();
        registry
            .open_room_view(&runtime, client.clone(), ORDER_ROOM.to_owned())
            .expect("the view opens");
        runtime.block_on(async {
            let deadline = Instant::now() + Duration::from_secs(10);
            while registry.timeline_for(ORDER_ROOM).is_none() {
                assert!(Instant::now() < deadline, "the view must build");
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        });
        Self { registry, client, room, server, runtime }
    }

    fn send_text(&self, body: &str) {
        self.send_text_with_id(body, 0);
    }

    fn send_text_with_id(&self, body: &str, send_id: u64) {
        self.registry
            .send_text(
                &self.runtime,
                self.client.clone(),
                ORDER_ROOM.to_owned(),
                body.to_owned(),
                Vec::new(),
                SendBodySpec::default(),
                send_id,
            )
            .expect("the text is accepted");
    }

    fn next_diff(&self, wanted: impl Fn(&serde_json::Value) -> bool) -> serde_json::Value {
        self.runtime.block_on(async {
            let deadline = Instant::now() + Duration::from_secs(10);
            loop {
                let raw = self.registry.events.lock().unwrap().pop_front();
                if let Some(raw) = raw {
                    let value: serde_json::Value = serde_json::from_str(&raw).unwrap();
                    if value["type"] == "timeline_diff" && wanted(&value) {
                        return value;
                    }
                    continue;
                }
                assert!(Instant::now() < deadline, "the expected diff never came");
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
    }

    fn send_picture(&self, room_id: &str) -> Result<(), String> {
        self.registry.send_attachment(
            &self.runtime,
            self.client.clone(),
            room_id.to_owned(),
            AttachmentSource::Data {
                bytes: b"prepared late".to_vec(),
                filename: "picture.txt".to_owned(),
            },
            "text/plain".to_owned(),
            Some("look at this".to_owned()),
            None,
            None,
            None,
            9,
        )
    }

    fn wait_event(&self, wanted: impl Fn(&serde_json::Value) -> bool) -> serde_json::Value {
        self.runtime.block_on(async {
            let deadline = Instant::now() + Duration::from_secs(10);
            loop {
                let raw = self.registry.events.lock().unwrap().pop_front();
                if let Some(raw) = raw {
                    let value: serde_json::Value = serde_json::from_str(&raw).unwrap();
                    if wanted(&value) {
                        return value;
                    }
                    continue;
                }
                assert!(Instant::now() < deadline, "the expected event never came");
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
    }

    fn queued(&self) -> usize {
        self.runtime
            .block_on(self.room.send_queue().subscribe())
            .expect("queue snapshot")
            .0
            .len()
    }

    fn sent_bodies(&self) -> Vec<String> {
        self.runtime
            .block_on(self.server.server().received_requests())
            .expect("requests")
            .iter()
            .filter(|request| request.url.path().contains("/send/m.room.message/"))
            .map(|request| {
                let content: serde_json::Value = serde_json::from_slice(&request.body).unwrap();
                content["body"].as_str().unwrap_or_default().to_owned()
            })
            .collect()
    }
}

#[test]
fn a_text_waits_on_screen_behind_a_reserved_place_and_leaves_after_it() {
    let fixture = OrderFixture::new();
    let place = fixture.registry.reserve_send_place(&fixture.runtime, ORDER_ROOM, "");
    fixture.send_text("second");

    let is_waiting = |value: &serde_json::Value| {
        value["item"]["item_id"].as_str().is_some_and(|id| id.starts_with("waiting:"))
    };
    let shown = fixture.next_diff(is_waiting);
    assert_eq!(shown["op"], "push_back");
    assert_eq!(shown["item"]["body"], "second");
    assert_eq!(shown["item"]["send_state"], "sending");
    assert_eq!(shown["item"]["is_own"], true);
    assert_eq!(fixture.queued(), 0, "the text took the reserved place");

    fixture.registry.begin_send_place(place);
    fixture
        .registry
        .send_attachment(
            &fixture.runtime,
            fixture.client.clone(),
            ORDER_ROOM.to_owned(),
            AttachmentSource::Data {
                bytes: b"prepared late".to_vec(),
                filename: "picture.txt".to_owned(),
            },
            "text/plain".to_owned(),
            None,
            None,
            None,
            None,
            9,
        )
        .expect("the attachment is accepted");
    fixture.registry.end_send_place(place);

    fixture.next_diff(|value| value["op"] == "drop_waiting");
    fixture.next_diff(|value| value["item"]["body"] == "second" && !is_waiting(value));
    let deadline = Instant::now() + Duration::from_secs(10);
    while fixture.sent_bodies().len() < 2 {
        assert!(Instant::now() < deadline, "both messages must be sent");
        std::thread::sleep(Duration::from_millis(20));
    }
    assert_eq!(fixture.sent_bodies(), ["picture.txt", "second"]);
    fixture.registry.shutdown(&fixture.runtime);
}

#[test]
fn shutting_down_hands_waiting_texts_to_the_stored_queue() {
    let fixture = OrderFixture::new();
    fixture.registry.reserve_send_place(&fixture.runtime, ORDER_ROOM, "");
    fixture.send_text("typed before quitting");
    assert_eq!(fixture.queued(), 0);
    fixture.registry.shutdown(&fixture.runtime);
    assert!(
        fixture.queued() == 1 || fixture.sent_bodies() == ["typed before quitting"],
        "the waiting text was lost with its lane"
    );
}

#[test]
fn a_cancelled_waiting_text_is_never_queued() {
    let fixture = OrderFixture::new();
    let place = fixture.registry.reserve_send_place(&fixture.runtime, ORDER_ROOM, "");
    fixture.send_text("never mind");
    fixture.send_text("kept");
    let shown = fixture.next_diff(|value| value["item"]["body"] == "never mind");
    let transaction = shown["item"]["transaction_id"].as_str().unwrap().to_owned();
    fixture
        .registry
        .cancel_send(&fixture.runtime, ORDER_ROOM.to_owned(), transaction)
        .expect("a waiting row can be cancelled");
    fixture.registry.end_send_place(place);
    let deadline = Instant::now() + Duration::from_secs(10);
    while fixture.sent_bodies().is_empty() {
        assert!(Instant::now() < deadline, "the text behind it must be sent");
        std::thread::sleep(Duration::from_millis(20));
    }
    assert_eq!(fixture.sent_bodies(), ["kept"]);
    fixture.registry.shutdown(&fixture.runtime);
}

#[test]
fn a_message_prepared_after_its_room_was_closed_still_goes_there_in_its_place() {
    let fixture = OrderFixture::new();
    // The SDK stores a sent message only in a room that already has events.
    fixture.runtime.block_on(edit_regression_tests::sync_room(
        &fixture.client,
        ORDER_ROOM,
        vec![json!({
            "type": "m.room.message", "event_id": "$earlier",
            "sender": "@bob:localhost", "origin_server_ts": 1_700_000_000_000u64,
            "content": { "msgtype": "m.text", "body": "earlier" }
        })],
        "1",
    ));
    let place = fixture.registry.reserve_send_place(&fixture.runtime, ORDER_ROOM, "");
    fixture.send_text("second");
    fixture.registry.close_room_view(None, ORDER_ROOM);
    assert!(fixture.registry.timeline_for(ORDER_ROOM).is_none());

    fixture.registry.begin_send_place(place);
    fixture.send_picture(ORDER_ROOM).expect("a closed room still takes its message");
    fixture.registry.end_send_place(place);

    let result = fixture.wait_event(|value| value["type"] == "attachment_send_result");
    assert_eq!(result["op_id"], 9);
    assert_eq!(result["ok"], true);
    assert_eq!(result["room_id"], ORDER_ROOM);
    assert_ne!(result["transaction_id"], "");
    let deadline = Instant::now() + Duration::from_secs(10);
    while fixture.sent_bodies().len() < 2 {
        assert!(Instant::now() < deadline, "both messages must be sent");
        std::thread::sleep(Duration::from_millis(20));
    }
    assert_eq!(fixture.sent_bodies(), ["look at this", "second"]);

    fixture
        .registry
        .open_room_view(&fixture.runtime, fixture.client.clone(), ORDER_ROOM.to_owned())
        .expect("the room opens again");
    fixture.wait_event(|value| {
        matches!(value["type"].as_str(), Some("timeline_reset" | "timeline_diff"))
            && value.to_string().contains("look at this")
    });
    fixture.registry.shutdown(&fixture.runtime);
}

#[test]
fn a_room_never_opened_or_no_longer_joined_refuses_a_message() {
    let fixture = OrderFixture::new();
    assert!(fixture.send_picture("!never:localhost").is_err());
    fixture.registry.reserve_room_view("!gone:localhost").unwrap();
    fixture.registry.close_room_view(None, "!gone:localhost");
    assert!(fixture.send_picture("!gone:localhost").is_err());

    fixture.registry.close_room_view(None, ORDER_ROOM);
    fixture.registry.advance_lifecycle();
    assert!(
        fixture.send_picture(ORDER_ROOM).is_err(),
        "a room opened in an ended session counts as opened"
    );
    fixture.registry.shutdown(&fixture.runtime);
}

#[test]
fn a_closed_rooms_message_dies_with_its_session() {
    let fixture = OrderFixture::new();
    let place = fixture.registry.reserve_send_place(&fixture.runtime, ORDER_ROOM, "");
    fixture.registry.close_room_view(None, ORDER_ROOM);
    fixture.send_picture(ORDER_ROOM).expect("accepted while the session lives");
    fixture.registry.advance_lifecycle();
    fixture.registry.end_send_place(place);
    let deadline = Instant::now() + Duration::from_secs(10);
    while !fixture.registry.send_lanes.lock().unwrap().is_empty() {
        assert!(Instant::now() < deadline, "the lane must drain");
        std::thread::sleep(Duration::from_millis(10));
    }
    assert_eq!(fixture.queued(), 0);
    assert!(fixture.sent_bodies().is_empty());
    let events = fixture.registry.events.lock().unwrap();
    assert!(!events.iter().any(|raw| raw.contains("attachment_send_result")));
    drop(events);
    fixture.registry.shutdown(&fixture.runtime);
}

#[test]
fn texts_to_a_closed_room_keep_their_formatting_and_order() {
    let fixture = OrderFixture::new();
    fixture.registry.close_room_view(None, ORDER_ROOM);
    let place = fixture.registry.reserve_send_place(&fixture.runtime, ORDER_ROOM, "");
    fixture.send_text("second");
    fixture.registry.begin_send_place(place);
    fixture
        .registry
        .send_text(
            &fixture.runtime,
            fixture.client.clone(),
            ORDER_ROOM.to_owned(),
            "**first**".to_owned(),
            vec!["@bob:localhost".to_owned()],
            SendBodySpec::default(),
            0,
        )
        .expect("a closed room still takes a text");
    fixture.registry.end_send_place(place);
    let deadline = Instant::now() + Duration::from_secs(10);
    while fixture.sent_bodies().len() < 2 {
        assert!(Instant::now() < deadline, "both texts must be sent");
        std::thread::sleep(Duration::from_millis(20));
    }
    assert_eq!(fixture.sent_bodies(), ["**first**", "second"]);
    let requests = fixture
        .runtime
        .block_on(fixture.server.server().received_requests())
        .expect("requests");
    let first = requests
        .iter()
        .find(|request| request.url.path().contains("/send/m.room.message/"))
        .unwrap();
    let content: serde_json::Value = serde_json::from_slice(&first.body).unwrap();
    assert!(content["formatted_body"].as_str().unwrap().contains("<strong>first</strong>"));
    assert_eq!(content["m.mentions"]["user_ids"][0], "@bob:localhost");
    fixture.registry.shutdown(&fixture.runtime);
}

#[test]
fn a_text_that_cannot_be_queued_comes_back_with_its_id() {
    let fixture = OrderFixture::new();
    fixture.registry.close_room_view(None, ORDER_ROOM);
    assert!(fixture.registry.room_takes_sends(&fixture.client, ORDER_ROOM));
    assert!(!fixture.registry.room_takes_sends(&fixture.client, "!never:localhost"));
    // An unknown reply target cannot be resolved without the event.
    fixture
        .registry
        .send_reply(
            &fixture.runtime,
            fixture.client.clone(),
            ORDER_ROOM.to_owned(),
            "$unknown:localhost".to_owned(),
            "a lost reply".to_owned(),
            Vec::new(),
            SendBodySpec::default(),
            41,
        )
        .expect("accepted for sending");
    let failed = fixture.wait_event(|value| value["type"] == "timeline_send_failed");
    assert_eq!(failed["room_id"], ORDER_ROOM);
    assert_eq!(failed["send_id"], 41);
    fixture.registry.shutdown(&fixture.runtime);
}

#[test]
fn a_sent_or_cancelled_text_settles_its_own_id_once() {
    let fixture = OrderFixture::new();
    let place = fixture.registry.reserve_send_place(&fixture.runtime, ORDER_ROOM, "");
    fixture.send_text_with_id("same", 51);
    fixture.send_text_with_id("same", 52);
    let shown = fixture.next_diff(|value| value["item"]["body"] == "same");
    let transaction = shown["item"]["transaction_id"].as_str().unwrap().to_owned();
    fixture
        .registry
        .cancel_send(&fixture.runtime, ORDER_ROOM.to_owned(), transaction)
        .expect("a waiting row can be cancelled");
    fixture.registry.end_send_place(place);
    let ids: Vec<u64> = (0..2)
        .map(|_| {
            fixture.wait_event(|value| value["type"] == "text_send_settled")["send_id"]
                .as_u64()
                .unwrap()
        })
        .collect();
    assert_eq!(ids, [51, 52]);
    fixture.registry.shutdown(&fixture.runtime);
}
