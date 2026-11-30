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
