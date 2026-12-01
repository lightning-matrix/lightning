use super::*;
use matrix_sdk::ruma::room_id;
use matrix_sdk::test_utils::mocks::MatrixMockServer;
use std::collections::VecDeque;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

fn registry() -> Arc<TimelineRegistry> {
    Arc::new(TimelineRegistry::new(Arc::new(Mutex::new(VecDeque::new()))))
}

fn room_view(room: &str, generation: u64) -> ActiveTimeline {
    ActiveTimeline {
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
        client.event_cache().subscribe().unwrap();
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
        registry
            .open_room_view(&runtime, client.clone(), format!("!r{index}:localhost"))
            .expect("below the cap");
    }
    assert_eq!(
        registry
            .open_room_view(&runtime, client.clone(), "!overflow:localhost".to_owned())
            .unwrap_err(),
        "view_limit"
    );
    for index in 0..MAX_THREAD_VIEWS {
        registry
            .open_thread_view(
                &runtime,
                client.clone(),
                "!r0:localhost".to_owned(),
                format!("$root{index}"),
            )
            .expect("below the thread cap");
    }
    assert_eq!(
        registry
            .open_thread_view(
                &runtime,
                client,
                "!r0:localhost".to_owned(),
                "$overflow".to_owned(),
            )
            .unwrap_err(),
        "view_limit"
    );
    registry.shutdown(&runtime);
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
        server
            .sync_joined_room(&client, room_id!("!a:localhost"))
            .await;
        server.mock_room_state_encryption().plain().mount().await;
        client
    });
    let registry = registry();
    insert_view(&registry, "!a:localhost", 1);
    insert_view(&registry, "!b:localhost", 2);
    let media = |name: &str| StoredMedia {
        source: MediaSource::Plain(matrix_sdk::ruma::OwnedMxcUri::from(
            format!("mxc://example.org/{name}").as_str(),
        )),
        thumbnail: None,
        filename: name.to_owned(),
        mimetype: None,
        declared_size: None,
    };
    registry.remember_media("!a:localhost/media".to_owned(), media("a"));
    registry.remember_media("!b:localhost/media".to_owned(), media("b"));

    registry.close_room_view(Some(&client), "!a:localhost");

    assert!(
        registry.media_source("!b:localhost/media", false).is_some(),
        "closing one view must not retire another view's media"
    );
}

#[test]
fn backup_download_targets_every_open_view_once() {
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
fn identity_ownership_follows_visible_views_and_reload_at_live() {
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
        .expect("runtime");
    let (_server, client, _room_a, _room_b) = runtime.block_on(async {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        client.event_cache().subscribe().unwrap();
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
