//! Characterizes the pinned SDK send queue for the outbox work (REL-O01).
//! Assertions use SDK state only: local echoes, send handles and the mock
//! server's received requests. Nothing here parses `Debug` output.

use std::path::PathBuf;
use std::sync::atomic::{AtomicUsize, Ordering};

use matrix_sdk::{
    ruma::{
        event_id, events::room::message::RoomMessageEventContent, room_id, OwnedTransactionId,
        RoomId,
    },
    send_queue::{
        LocalEcho, LocalEchoContent, RoomSendQueue, RoomSendQueueUpdate, SendAbortOutcome,
        SendHandle,
    },
    test_utils::mocks::MatrixMockServer,
    Client, Room,
};
use tokio::sync::broadcast::{error::RecvError, Receiver};
use tokio::time::{Duration, Instant};

type Updates = Receiver<RoomSendQueueUpdate>;

fn handle_of(echo: &LocalEcho) -> SendHandle {
    match &echo.content {
        LocalEchoContent::Event { send_handle, .. } => send_handle.clone(),
        _ => panic!("the local echo is not an event"),
    }
}

fn wedge_of(echo: &LocalEcho) -> &Option<matrix_sdk::QueueWedgeError> {
    match &echo.content {
        LocalEchoContent::Event { send_error, .. } => send_error,
        _ => panic!("the local echo is not an event"),
    }
}

async fn snapshot(queue: &RoomSendQueue) -> Vec<LocalEcho> {
    queue.subscribe().await.expect("send queue snapshot").0
}

async fn room_with_echoes(server: &MatrixMockServer, rid: &RoomId) -> (Client, Room) {
    let client = server.client_builder().build().await;
    let room = server.sync_joined_room(&client, rid).await;
    server.mock_room_state_encryption().plain().mount().await;
    (client, room)
}

async fn wait_for_new_event(
    updates: &mut Updates,
    window: Duration,
) -> (OwnedTransactionId, SendHandle) {
    let deadline = Instant::now() + window;
    loop {
        match tokio::time::timeout_at(deadline, updates.recv()).await {
            Ok(Ok(RoomSendQueueUpdate::NewLocalEvent(echo))) => {
                return (echo.transaction_id.clone(), handle_of(&echo));
            }
            Ok(Ok(_)) | Ok(Err(RecvError::Lagged(_))) => continue,
            Ok(Err(RecvError::Closed)) | Err(_) => panic!("no NewLocalEvent arrived"),
        }
    }
}

async fn wait_for_sent(updates: &mut Updates, window: Duration) -> (OwnedTransactionId, String) {
    let deadline = Instant::now() + window;
    loop {
        match tokio::time::timeout_at(deadline, updates.recv()).await {
            Ok(Ok(RoomSendQueueUpdate::SentEvent {
                transaction_id,
                event_id,
            })) => {
                return (transaction_id, event_id.to_string());
            }
            Ok(Ok(_)) | Ok(Err(RecvError::Lagged(_))) => continue,
            Ok(Err(RecvError::Closed)) | Err(_) => panic!("no SentEvent arrived"),
        }
    }
}

async fn wait_for_error(updates: &mut Updates, window: Duration) -> (OwnedTransactionId, bool) {
    let deadline = Instant::now() + window;
    loop {
        match tokio::time::timeout_at(deadline, updates.recv()).await {
            Ok(Ok(RoomSendQueueUpdate::SendError {
                transaction_id,
                is_recoverable,
                ..
            })) => return (transaction_id, is_recoverable),
            Ok(Ok(_)) | Ok(Err(RecvError::Lagged(_))) => continue,
            Ok(Err(RecvError::Closed)) | Err(_) => panic!("no SendError arrived"),
        }
    }
}

async fn send_paths(server: &MatrixMockServer) -> Vec<String> {
    server
        .server()
        .received_requests()
        .await
        .unwrap_or_default()
        .into_iter()
        .map(|request| request.url.path().to_owned())
        .filter(|path| path.contains("/send/"))
        .collect()
}

#[tokio::test(flavor = "multi_thread")]
async fn a_queued_request_is_sent_with_its_transaction_id() {
    let server = MatrixMockServer::new().await;
    let (_client, room) = room_with_echoes(&server, room_id!("!queued:localhost")).await;
    let queue = room.send_queue();
    queue.set_enabled(false);
    server.mock_room_send().ok(event_id!("$sent")).mount().await;

    let (initial, mut updates) = queue.subscribe().await.unwrap();
    assert!(
        initial.is_empty(),
        "a fresh queue reported pending requests"
    );
    queue
        .send(RoomMessageEventContent::text_plain("queued").into())
        .await
        .unwrap();
    let (txn, _handle) = wait_for_new_event(&mut updates, Duration::from_secs(10)).await;

    let echoes = snapshot(&queue).await;
    assert_eq!(
        echoes.len(),
        1,
        "the queued request is not visible as a local echo"
    );
    assert_eq!(echoes[0].transaction_id, txn);
    assert!(
        wedge_of(&echoes[0]).is_none(),
        "a freshly queued request is already wedged"
    );

    queue.set_enabled(true);
    let (sent_txn, event_id) = wait_for_sent(&mut updates, Duration::from_secs(15)).await;
    assert_eq!(
        sent_txn, txn,
        "the sent update names a different transaction id"
    );
    assert_eq!(event_id, "$sent");

    let paths = send_paths(&server).await;
    assert_eq!(paths.len(), 1, "the request was sent {paths:?}");
    assert!(
        paths[0].contains(txn.as_str()),
        "the request did not carry its transaction id"
    );
    assert!(
        snapshot(&queue).await.is_empty(),
        "a sent request is still in the queue"
    );
    server.server().verify().await;
}

#[tokio::test(flavor = "multi_thread")]
async fn a_recoverable_send_error_keeps_the_request_and_retries_the_same_transaction_id() {
    let server = MatrixMockServer::new().await;
    let (_client, room) = room_with_echoes(&server, room_id!("!recoverable:localhost")).await;
    let queue = room.send_queue();
    queue.set_enabled(false);
    // Scoped so the success reply cannot exist until the error is observed.
    let failure = server.mock_room_send().error500().mount_as_scoped().await;

    let (_, mut updates) = queue.subscribe().await.unwrap();
    queue
        .send(RoomMessageEventContent::text_plain("retry").into())
        .await
        .unwrap();
    let (txn, _handle) = wait_for_new_event(&mut updates, Duration::from_secs(10)).await;
    queue.set_enabled(true);

    let (error_txn, is_recoverable) = wait_for_error(&mut updates, Duration::from_secs(25)).await;
    assert_eq!(error_txn, txn, "the send error names another request");
    assert!(is_recoverable, "a 5xx send error was reported as terminal");
    let echoes = snapshot(&queue).await;
    let echo = echoes
        .iter()
        .find(|echo| echo.transaction_id == txn)
        .expect("a recoverable failure removed the request");
    assert!(
        wedge_of(echo).is_none(),
        "a recoverable failure wedged the request"
    );

    drop(failure);
    server
        .mock_room_send()
        .ok(event_id!("$retried"))
        .mount()
        .await;
    queue.set_enabled(true);
    let (sent_txn, event_id) = wait_for_sent(&mut updates, Duration::from_secs(25)).await;
    assert_eq!(sent_txn, txn, "the retry used a new transaction id");
    assert_eq!(event_id, "$retried");

    let paths = send_paths(&server).await;
    assert!(paths.len() > 1, "the request was not retried: {paths:?}");
    assert!(
        paths.iter().all(|path| path.contains(txn.as_str())),
        "a retry used a different transaction id: {paths:?}"
    );
    server.server().verify().await;
}

#[tokio::test(flavor = "multi_thread")]
async fn a_terminal_send_error_wedges_the_request() {
    let server = MatrixMockServer::new().await;
    let (_client, room) = room_with_echoes(&server, room_id!("!wedged:localhost")).await;
    let queue = room.send_queue();
    server
        .mock_room_send()
        .error_too_large()
        .up_to_n_times(1)
        .mount()
        .await;

    let (_, mut updates) = queue.subscribe().await.unwrap();
    queue
        .send(RoomMessageEventContent::text_plain("wedged").into())
        .await
        .unwrap();
    let (txn, _handle) = wait_for_new_event(&mut updates, Duration::from_secs(10)).await;

    let (error_txn, is_recoverable) = wait_for_error(&mut updates, Duration::from_secs(15)).await;
    assert_eq!(error_txn, txn, "the send error names another request");
    assert!(!is_recoverable, "a 413 was reported as recoverable");

    let echoes = snapshot(&queue).await;
    let echo = echoes
        .iter()
        .find(|echo| echo.transaction_id == txn)
        .expect("a terminal failure removed the request");
    assert!(
        wedge_of(echo).is_some(),
        "a terminal failure was not recorded as wedged"
    );
    assert_eq!(
        send_paths(&server).await.len(),
        1,
        "a terminal failure was retried"
    );
    server.server().verify().await;
}

#[tokio::test(flavor = "multi_thread")]
async fn unwedging_a_wedged_request_resends_the_same_transaction_id() {
    let server = MatrixMockServer::new().await;
    let (_client, room) = room_with_echoes(&server, room_id!("!unwedge:localhost")).await;
    let queue = room.send_queue();
    server
        .mock_room_send()
        .error_too_large()
        .up_to_n_times(1)
        .mount()
        .await;
    server
        .mock_room_send()
        .ok(event_id!("$resumed"))
        .mount()
        .await;

    let (_, mut updates) = queue.subscribe().await.unwrap();
    queue
        .send(RoomMessageEventContent::text_plain("unwedge").into())
        .await
        .unwrap();
    let (txn, handle) = wait_for_new_event(&mut updates, Duration::from_secs(10)).await;
    let (_, is_recoverable) = wait_for_error(&mut updates, Duration::from_secs(15)).await;
    assert!(!is_recoverable);

    let echoes = snapshot(&queue).await;
    let echo = echoes
        .iter()
        .find(|echo| echo.transaction_id == txn)
        .expect("the wedged request is missing");
    assert!(wedge_of(echo).is_some(), "the request was not wedged");

    // Retry re-enables the room queue before unwedging, or the wake is lost.
    queue.set_enabled(true);
    handle.unwedge().await.unwrap();
    let (sent_txn, event_id) = wait_for_sent(&mut updates, Duration::from_secs(15)).await;
    assert_eq!(sent_txn, txn, "the retry used a new transaction id");
    assert_eq!(event_id, "$resumed");

    let paths = send_paths(&server).await;
    assert_eq!(
        paths.len(),
        2,
        "the wedged request was not resent once: {paths:?}"
    );
    assert!(
        paths.iter().all(|path| path.contains(txn.as_str())),
        "the retry used a different transaction id: {paths:?}"
    );
    server.server().verify().await;
}

#[tokio::test(flavor = "multi_thread")]
async fn aborting_before_sending_removes_the_request() {
    let server = MatrixMockServer::new().await;
    let (_client, room) = room_with_echoes(&server, room_id!("!abort:localhost")).await;
    let queue = room.send_queue();
    queue.set_enabled(false);
    server
        .mock_room_send()
        .ok(event_id!("$leaked"))
        .expect(0)
        .mount()
        .await;

    let (_, mut updates) = queue.subscribe().await.unwrap();
    queue
        .send(RoomMessageEventContent::text_plain("stop").into())
        .await
        .unwrap();
    let (txn, handle) = wait_for_new_event(&mut updates, Duration::from_secs(10)).await;

    assert!(
        handle.abort().await.unwrap(),
        "an unsent request was not aborted"
    );
    assert!(
        snapshot(&queue)
            .await
            .iter()
            .all(|echo| echo.transaction_id != txn),
        "the aborted request is still queued"
    );
    let cancelled = loop {
        match tokio::time::timeout(Duration::from_secs(5), updates.recv()).await {
            Ok(Ok(RoomSendQueueUpdate::CancelledLocalEvent { transaction_id })) => {
                break transaction_id
            }
            Ok(Ok(_)) | Ok(Err(RecvError::Lagged(_))) => continue,
            _ => panic!("no cancellation update arrived"),
        }
    };
    assert_eq!(cancelled, txn);
    assert!(
        send_paths(&server).await.is_empty(),
        "an aborted request reached the server"
    );
    server.server().verify().await;
}

#[tokio::test(flavor = "multi_thread")]
async fn aborting_after_sending_is_refused() {
    let server = MatrixMockServer::new().await;
    let (_client, room) = room_with_echoes(&server, room_id!("!late:localhost")).await;
    let queue = room.send_queue();
    server.mock_room_send().ok(event_id!("$gone")).mount().await;
    server
        .mock_room_redact()
        .ok(event_id!("$redaction"))
        .expect(0)
        .mount()
        .await;

    let (_, mut updates) = queue.subscribe().await.unwrap();
    queue
        .send(RoomMessageEventContent::text_plain("late").into())
        .await
        .unwrap();
    let (txn, handle) = wait_for_new_event(&mut updates, Duration::from_secs(10)).await;

    let (sent_txn, _) = wait_for_sent(&mut updates, Duration::from_secs(15)).await;
    assert_eq!(sent_txn, txn);
    assert!(
        !handle.abort().await.unwrap(),
        "aborting a sent request reported success"
    );
    assert_eq!(
        send_paths(&server).await.len(),
        1,
        "the sent request was sent again"
    );
    server.server().verify().await;
}

#[tokio::test(flavor = "multi_thread")]
async fn aborting_an_in_flight_send_aborts_the_request() {
    let server = MatrixMockServer::new().await;
    let (_client, room) = room_with_echoes(&server, room_id!("!inflight:localhost")).await;
    let queue = room.send_queue();
    queue.set_enabled(true);
    server
        .mock_room_send()
        .ok_with_delay(event_id!("$slow"), Duration::from_secs(10))
        .mount()
        .await;
    server
        .mock_room_redact()
        .ok(event_id!("$redaction"))
        .expect(0)
        .mount()
        .await;

    let (_, mut updates) = queue.subscribe().await.unwrap();
    queue
        .send(RoomMessageEventContent::text_plain("slow").into())
        .await
        .unwrap();
    let (txn, handle) = wait_for_new_event(&mut updates, Duration::from_secs(10)).await;

    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        if !send_paths(&server).await.is_empty() {
            break;
        }
        assert!(Instant::now() < deadline, "the send was not dispatched");
        tokio::time::sleep(Duration::from_millis(10)).await;
    }

    assert_eq!(
        handle.abort_if_unsent().await.unwrap(),
        SendAbortOutcome::AbortedInFlight,
        "an in-flight request was not aborted"
    );

    // The cancellation update arrives once the sending task dropped the
    // request future; a SentEvent must never follow it.
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        match tokio::time::timeout_at(deadline, updates.recv()).await {
            Ok(Ok(RoomSendQueueUpdate::CancelledLocalEvent { transaction_id })) => {
                assert_eq!(transaction_id, txn);
                break;
            }
            Ok(Ok(RoomSendQueueUpdate::SentEvent { .. })) => {
                panic!("a cancelled in-flight request was reported sent")
            }
            Ok(Ok(_)) | Ok(Err(RecvError::Lagged(_))) => continue,
            _ => panic!("no cancellation update arrived"),
        }
    }
    assert!(
        snapshot(&queue)
            .await
            .iter()
            .all(|echo| echo.transaction_id != txn),
        "the aborted request is still queued"
    );
    server.server().verify().await;
}

struct StoreDir(PathBuf);

impl StoreDir {
    fn new(name: &str) -> Self {
        static NEXT: AtomicUsize = AtomicUsize::new(0);
        let path = std::env::temp_dir().join(format!(
            "lightning-send-queue-{name}-{}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::SeqCst)
        ));
        let _ = std::fs::remove_dir_all(&path);
        std::fs::create_dir_all(&path).expect("store dir");
        Self(path)
    }
}

impl Drop for StoreDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

async fn persist_request(
    server: &MatrixMockServer,
    store: &StoreDir,
    rid: &RoomId,
) -> OwnedTransactionId {
    let path = store.0.clone();
    let client = server
        .client_builder()
        .on_builder(move |builder| builder.sqlite_store(&path, None))
        .build()
        .await;
    let room = server.sync_joined_room(&client, rid).await;
    server.mock_room_state_encryption().plain().mount().await;
    let queue = room.send_queue();
    queue.set_enabled(false);
    queue
        .send(RoomMessageEventContent::text_plain("survives").into())
        .await
        .unwrap();
    let txn = snapshot(&queue).await[0].transaction_id.clone();
    drop(room);
    txn
}

async fn reopened_client(server: &MatrixMockServer, store: &StoreDir) -> Client {
    let path = store.0.clone();
    server
        .client_builder()
        .on_builder(move |builder| builder.sqlite_store(&path, None))
        .build()
        .await
}

#[tokio::test(flavor = "multi_thread")]
async fn a_restarted_client_sees_the_persisted_request() {
    let server = MatrixMockServer::new().await;
    let store = StoreDir::new("persisted");
    let rid = room_id!("!persisted:localhost");
    let txn = persist_request(&server, &store, rid).await;
    tokio::time::sleep(Duration::from_millis(100)).await;

    let client = reopened_client(&server, &store).await;
    // Keep the queue disabled so reading the snapshot cannot start a send.
    client.send_queue().set_enabled(false);
    let echoes = client
        .send_queue()
        .local_echoes()
        .await
        .expect("the second client cannot read the queue");
    let echo = echoes
        .get(rid)
        .and_then(|room| room.iter().find(|echo| echo.transaction_id == txn))
        .expect("the restarted client does not see the persisted request");
    assert_eq!(echo.transaction_id, txn);
    assert!(
        wedge_of(echo).is_none(),
        "the persisted request came back wedged"
    );
    assert!(
        send_paths(&server).await.is_empty(),
        "reading the persisted request sent it"
    );
}

#[tokio::test(flavor = "multi_thread")]
async fn a_restarted_client_respawns_the_persisted_request() {
    let server = MatrixMockServer::new().await;
    let store = StoreDir::new("respawn");
    let rid = room_id!("!restart:localhost");
    let txn = persist_request(&server, &store, rid).await;
    tokio::time::sleep(Duration::from_millis(100)).await;

    let client = reopened_client(&server, &store).await;
    server
        .mock_room_send()
        .ok_with_delay(event_id!("$respawned"), Duration::from_secs(5))
        .mount()
        .await;
    // Nothing else opens the room queue: only the startup respawn may.
    let mut updates = client.send_queue().subscribe();
    client
        .send_queue()
        .respawn_tasks_for_rooms_with_unsent_requests()
        .await;

    let deadline = Instant::now() + Duration::from_secs(20);
    let event_id = loop {
        match tokio::time::timeout_at(deadline, updates.recv()).await {
            Ok(Ok(matrix_sdk::send_queue::SendQueueUpdate {
                room_id,
                update:
                    RoomSendQueueUpdate::SentEvent {
                        transaction_id,
                        event_id,
                    },
            })) if &*room_id == rid && transaction_id == txn => {
                break event_id.to_string();
            }
            Ok(Ok(_)) | Ok(Err(RecvError::Lagged(_))) => continue,
            Ok(Err(RecvError::Closed)) | Err(_) => panic!("the respawned request was never sent"),
        }
    };
    assert_eq!(event_id, "$respawned");
    let paths = send_paths(&server).await;
    assert_eq!(
        paths.len(),
        1,
        "the respawn sent the request {} times",
        paths.len()
    );
    assert!(
        paths[0].contains(txn.as_str()),
        "the respawn did not preserve the transaction id"
    );
    server.server().verify().await;
}

#[test]
#[ignore = "wiremock can delay or fail a response, not accept the event and then drop the response; \
           a timed-out delayed response only proves the network-failure path"]
fn an_accepted_send_with_a_lost_response_must_be_reported_as_unknown() {
    // A real homeserver may accept the event and lose the response. matrix-sdk
    // resends with the same transaction id and the server deduplicates; the
    // outbox must report "unknown" until an event id or a fresh snapshot says
    // otherwise. REL-O05 covers it with a process/interruption fixture.
}
