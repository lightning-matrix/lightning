//! Requests the send queue holds but the user has no message row for, and the
//! server's reasons for refusing them.

use matrix_sdk::{
    ruma::{EventId, OwnedRoomId},
    send_queue::{LocalEchoContent, SendAbortOutcome},
    Client, QueueWedgeError, Room,
};

const REACTION: &str = "m.reaction";
const DUPLICATE_REACTION: &str = "M_DUPLICATE_ANNOTATION";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum RefusedReaction {
    /// The server already has this reaction from us.
    AlreadyThere,
    Rejected,
}

/// Status and errcode of a stored server answer. Only the error's text is
/// kept in the store: `the server returned an error: [403 / M_FORBIDDEN] ..`.
pub(crate) fn server_answer(error: &QueueWedgeError) -> Option<(u16, &str)> {
    let QueueWedgeError::GenericApiError { msg } = error else {
        return None;
    };
    let (_, answer) = msg.split_once("the server returned an error: [")?;
    let (head, _) = answer.split_once(']')?;
    let (status, errcode) = head.split_once(" / ").unwrap_or((head, ""));
    Some((status.trim().parse().ok()?, errcode))
}

/// `None` when a later attempt may still succeed.
pub(crate) fn refused_reaction(error: &QueueWedgeError) -> Option<RefusedReaction> {
    let (status, errcode) = server_answer(error)?;
    if errcode == DUPLICATE_REACTION {
        return Some(RefusedReaction::AlreadyThere);
    }
    ((400..500).contains(&status) && !matches!(status, 401 | 408 | 429))
        .then_some(RefusedReaction::Rejected)
}

/// Removes every reaction the server refused for good. Texts and attachments
/// stay: their rows offer Retry and Cancel, a reaction has none.
pub(crate) async fn drop_refused_reactions(
    client: &Client,
) -> Vec<(OwnedRoomId, RefusedReaction)> {
    let mut dropped = Vec::new();
    let Ok(rooms) = client.state_store().load_rooms_with_unsent_requests().await else {
        return dropped;
    };
    for room_id in rooms {
        let Some(room) = client.get_room(&room_id) else { continue };
        let Ok((echoes, _updates)) = room.send_queue().subscribe().await else { continue };
        for echo in echoes {
            let LocalEchoContent::Event {
                serialized_event, send_handle, send_error: Some(error), ..
            } = echo.content
            else {
                continue;
            };
            let Some(refused) = refused_reaction(&error) else { continue };
            let (_raw, event_type) = serialized_event.into_raw();
            if event_type != REACTION {
                continue;
            }
            if matches!(send_handle.abort_if_unsent().await, Ok(SendAbortOutcome::RemovedQueued)) {
                dropped.push((room_id.clone(), refused));
            }
        }
    }
    dropped
}

/// Retries what a rejected access token held back. The SDK does this on a
/// token refresh, but not when the app starts with a working token.
pub(crate) async fn release_expired_token_sends(client: &Client) {
    let Ok(rooms) = client.state_store().load_rooms_with_unsent_requests().await else {
        return;
    };
    for room_id in rooms {
        let Some(room) = client.get_room(&room_id) else { continue };
        let Ok((echoes, _updates)) = room.send_queue().subscribe().await else { continue };
        for echo in echoes {
            let (LocalEchoContent::Event { send_handle, send_error, .. }
            | LocalEchoContent::Redaction { send_handle, send_error, .. }) = echo.content
            else {
                continue;
            };
            if matches!(send_error, Some(QueueWedgeError::ExpiredAccessToken)) {
                let _ = send_handle.unwedge().await;
            }
        }
    }
}

pub(crate) fn reaction_notice(room_id: &str, lifecycle: u64) -> serde_json::Value {
    serde_json::json!({
        "type": "timeline_send_failed",
        "room_id": room_id,
        "lifecycle": lifecycle,
        "category": "reaction_rejected",
    })
}

async fn reaction_is_queued(room: &Room, target: &EventId, key: &str) -> bool {
    let Ok((echoes, _updates)) = room.send_queue().subscribe().await else {
        return false;
    };
    echoes.into_iter().any(|echo| {
        let LocalEchoContent::Event { serialized_event, .. } = echo.content else {
            return false;
        };
        let (raw, event_type) = serialized_event.into_raw();
        if event_type != REACTION {
            return false;
        }
        let Ok(value) = serde_json::from_str::<serde_json::Value>(raw.json().get()) else {
            return false;
        };
        let relation = &value["m.relates_to"];
        relation["event_id"] == target.as_str() && relation["key"] == key
    })
}

/// The timeline applies a queued reaction a moment after it was queued. A
/// second click in between would find no reaction to remove and queue the same
/// one again.
pub(crate) async fn reaction_is_catching_up(
    timeline: &matrix_sdk_ui::Timeline,
    target: &EventId,
    key: &str,
) -> bool {
    let Some(item) = timeline.item_by_event_id(target).await else {
        return false;
    };
    let room = timeline.room();
    let shown = item
        .reactions()
        .get(key)
        .is_some_and(|senders| senders.contains_key(room.own_user_id()));
    !shown && reaction_is_queued(room, target, key).await
}

#[cfg(test)]
mod tests {
    use std::path::PathBuf;
    use std::sync::atomic::{AtomicUsize, Ordering};
    use std::time::Duration;

    use super::*;
    use matrix_sdk::{
        attachment::AttachmentConfig,
        ruma::{
            event_id,
            events::{
                reaction::ReactionEventContent, relation::Annotation,
                room::message::RoomMessageEventContent, MessageLikeEventType,
            },
            room_id, RoomId,
        },
        send_queue::{RoomSendQueue, RoomSendQueueUpdate},
        test_utils::mocks::MatrixMockServer,
    };
    use tokio::sync::broadcast::{error::RecvError, Receiver};

    const WINDOW: Duration = Duration::from_secs(20);

    fn wedge(msg: &str) -> QueueWedgeError {
        QueueWedgeError::GenericApiError { msg: msg.to_owned() }
    }

    #[test]
    fn only_a_definite_server_refusal_counts() {
        let answer = |text: &str| {
            refused_reaction(&wedge(&format!("the server returned an error: {text}")))
        };
        assert_eq!(
            answer("[400 / M_DUPLICATE_ANNOTATION] Can't send same reaction twice"),
            Some(RefusedReaction::AlreadyThere)
        );
        assert_eq!(answer("[403 / M_FORBIDDEN] no"), Some(RefusedReaction::Rejected));
        assert_eq!(answer("[404] {}"), Some(RefusedReaction::Rejected));
        assert_eq!(answer("[401 / M_UNKNOWN_TOKEN] expired"), None);
        assert_eq!(answer("[429 / M_LIMIT_EXCEEDED] slow"), None);
        assert_eq!(answer("[502] <non-json bytes>"), None);
        assert_eq!(refused_reaction(&wedge("the store is locked")), None);
        assert_eq!(refused_reaction(&QueueWedgeError::ExpiredAccessToken), None);
        assert_eq!(refused_reaction(&QueueWedgeError::CrossVerificationRequired), None);
    }

    struct Store(PathBuf);

    impl Store {
        fn new() -> Self {
            static NEXT: AtomicUsize = AtomicUsize::new(0);
            let path = std::env::temp_dir().join(format!(
                "lightning-wedged-sends-{}-{}",
                std::process::id(),
                NEXT.fetch_add(1, Ordering::SeqCst)
            ));
            let _ = std::fs::remove_dir_all(&path);
            std::fs::create_dir_all(&path).expect("store dir");
            Self(path)
        }
    }

    impl Drop for Store {
        fn drop(&mut self) {
            let _ = std::fs::remove_dir_all(&self.0);
        }
    }

    async fn open(server: &MatrixMockServer, store: &Store) -> Client {
        let path = store.0.clone();
        server
            .client_builder()
            .on_builder(move |builder| builder.sqlite_store(&path, None))
            .build()
            .await
    }

    fn reaction() -> ReactionEventContent {
        ReactionEventContent::new(Annotation::new(
            event_id!("$target").to_owned(),
            "\u{1F44D}".to_owned(),
        ))
    }

    async fn refuse_reactions(server: &MatrixMockServer, status: u16, errcode: &str) {
        server
            .mock_room_send()
            .for_type(MessageLikeEventType::Reaction)
            .respond_with_code_and_json(
                status,
                serde_json::json!({ "errcode": errcode, "error": "refused" }),
            )
            .mount()
            .await;
    }

    async fn accept_messages(server: &MatrixMockServer) {
        server
            .mock_room_send()
            .for_type(MessageLikeEventType::RoomMessage)
            .ok(event_id!("$message"))
            .mount()
            .await;
        server
            .mock_authenticated_media_config()
            .ok_default()
            .mount()
            .await;
        server
            .mock_upload()
            .ok(matrix_sdk::ruma::mxc_uri!("mxc://localhost/file"))
            .mount()
            .await;
    }

    async fn queue_messages(queue: &RoomSendQueue) {
        for text in ["one", "two"] {
            queue.send(RoomMessageEventContent::text_plain(text).into()).await.unwrap();
        }
        queue
            .send_attachment(
                "shot.txt",
                "text/plain".parse().unwrap(),
                b"bytes".to_vec(),
                AttachmentConfig::default(),
            )
            .await
            .unwrap();
    }

    async fn wait_for(
        updates: &mut Receiver<RoomSendQueueUpdate>,
        what: &str,
        mut done: impl FnMut(&RoomSendQueueUpdate) -> bool,
    ) {
        let deadline = tokio::time::Instant::now() + WINDOW;
        loop {
            match tokio::time::timeout_at(deadline, updates.recv()).await {
                Ok(Ok(update)) if done(&update) => return,
                Ok(Ok(_)) | Ok(Err(RecvError::Lagged(_))) => {}
                _ => panic!("{what}"),
            }
        }
    }

    async fn wait_for_sent(updates: &mut Receiver<RoomSendQueueUpdate>, count: usize) {
        let mut sent = 0;
        wait_for(updates, "messages behind a refused request were never sent", |update| {
            if matches!(update, RoomSendQueueUpdate::SentEvent { .. }) {
                sent += 1;
            }
            sent == count
        })
        .await;
    }

    async fn sent_bodies(server: &MatrixMockServer) -> Vec<String> {
        server
            .server()
            .received_requests()
            .await
            .unwrap_or_default()
            .into_iter()
            .filter(|request| request.url.path().contains("/send/m.room.message/"))
            .filter_map(|request| {
                let body: serde_json::Value = serde_json::from_slice(&request.body).ok()?;
                Some(body["body"].as_str()?.to_owned())
            })
            .collect()
    }

    async fn reactions_sent(server: &MatrixMockServer) -> usize {
        server
            .server()
            .received_requests()
            .await
            .unwrap_or_default()
            .iter()
            .filter(|request| request.url.path().contains("/send/m.reaction/"))
            .count()
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn texts_and_an_attachment_pass_a_refused_reaction_in_order() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!passing:localhost")).await;
        server.mock_room_state_encryption().plain().mount().await;
        refuse_reactions(&server, 400, "M_INVALID_PARAM").await;
        accept_messages(&server).await;

        let queue = room.send_queue();
        let (_, mut updates) = queue.subscribe().await.unwrap();
        queue.send(reaction().into()).await.unwrap();
        queue_messages(&queue).await;
        wait_for_sent(&mut updates, 3).await;

        assert_eq!(sent_bodies(&server).await, ["one", "two", "shot.txt"]);
        assert_eq!(
            drop_refused_reactions(&client).await,
            [(room.room_id().to_owned(), RefusedReaction::Rejected)]
        );
        assert!(queue.subscribe().await.unwrap().0.is_empty());
        assert_eq!(reactions_sent(&server).await, 1, "a refused reaction was sent again");
    }

    /// Leaves a wedged reaction with `error` and three waiting messages.
    async fn store_with_wedged_reaction(
        server: &MatrixMockServer,
        store: &Store,
        room_id: &RoomId,
        error: QueueWedgeError,
    ) {
        let client = open(server, store).await;
        let room = server.sync_joined_room(&client, room_id).await;
        server.mock_room_state_encryption().plain().mount().await;
        room.latest_encryption_state().await.unwrap();
        let queue = room.send_queue();
        queue.set_enabled(false);
        let handle = queue.send(reaction().into()).await.unwrap();
        queue_messages(&queue).await;
        // SDK 0.18 stored this answer; 0.20 no longer produces it itself.
        client
            .state_store()
            .update_send_queue_request_status(room_id, handle.transaction_id(), Some(error))
            .await
            .unwrap();
        drop((handle, queue, room, client));
        tokio::time::sleep(Duration::from_millis(100)).await;
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_store_blocked_by_a_duplicate_reaction_sends_everything_after_a_restart() {
        let server = MatrixMockServer::new().await;
        let store = Store::new();
        let room_id = room_id!("!stored:localhost");
        store_with_wedged_reaction(
            &server,
            &store,
            room_id,
            wedge(
                "the server returned an error: [400 / M_DUPLICATE_ANNOTATION] \
                 Can't send same reaction twice",
            ),
        )
        .await;
        accept_messages(&server).await;
        assert!(sent_bodies(&server).await.is_empty(), "the setup already sent something");

        let client = open(&server, &store).await;
        let room = client.get_room(room_id).expect("the stored room");
        // A disabled client keeps the subscription ahead of the first send.
        client.send_queue().set_enabled(false).await;
        let (_, mut updates) = room.send_queue().subscribe().await.unwrap();
        client.send_queue().set_enabled(true).await;
        crate::resume_unsent_requests(&client).await;
        wait_for_sent(&mut updates, 3).await;

        assert_eq!(sent_bodies(&server).await, ["one", "two", "shot.txt"]);
        assert_eq!(
            drop_refused_reactions(&client).await,
            [(room_id.to_owned(), RefusedReaction::AlreadyThere)]
        );
        assert!(room.send_queue().subscribe().await.unwrap().0.is_empty());
        assert_eq!(reactions_sent(&server).await, 0, "a refused reaction was sent again");
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_send_stopped_by_an_old_token_goes_first_after_a_restart() {
        let server = MatrixMockServer::new().await;
        let store = Store::new();
        let room_id = room_id!("!token:localhost");
        store_with_wedged_reaction(&server, &store, room_id, QueueWedgeError::ExpiredAccessToken)
            .await;
        server
            .mock_room_send()
            .for_type(MessageLikeEventType::Reaction)
            .ok(event_id!("$reaction"))
            .mount()
            .await;
        accept_messages(&server).await;

        let client = open(&server, &store).await;
        let room = client.get_room(room_id).expect("the stored room");
        let (_, mut updates) = room.send_queue().subscribe().await.unwrap();
        tokio::time::sleep(Duration::from_millis(300)).await;
        assert!(sent_bodies(&server).await.is_empty(), "a rejected token must hold the order");

        crate::resume_unsent_requests(&client).await;
        wait_for_sent(&mut updates, 4).await;
        let sends: Vec<_> = server
            .server()
            .received_requests()
            .await
            .unwrap_or_default()
            .into_iter()
            .filter(|request| request.url.path().contains("/send/"))
            .map(|request| request.url.path().contains("/m.reaction/"))
            .collect();
        assert_eq!(sends, [true, false, false, false]);
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_queued_reaction_is_found_by_target_and_key() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!twice:localhost")).await;
        room.send_queue().set_enabled(false);
        let target = event_id!("$target");
        assert!(!reaction_is_queued(&room, target, "\u{1F44D}").await);
        room.send_queue().send(reaction().into()).await.unwrap();
        assert!(reaction_is_queued(&room, target, "\u{1F44D}").await);
        assert!(!reaction_is_queued(&room, target, "\u{1F389}").await);
        assert!(!reaction_is_queued(&room, event_id!("$other"), "\u{1F44D}").await);
    }
}
