//! Counts for the support diagnostics: never a room, event, key or text.

use std::collections::BTreeMap;

use matrix_sdk::{ruma::MilliSecondsSinceUnixEpoch, Client, QueueWedgeError};
use serde_json::{json, Value};

/// The kind of refusal. The errcode is server text, so only the shape of a
/// Matrix error code passes.
pub(crate) fn refusal_class(error: &QueueWedgeError) -> String {
    match error {
        QueueWedgeError::GenericApiError { .. } => match crate::wedgedsends::server_answer(error) {
            Some((_, code))
                if code.starts_with("M_")
                    && code.len() <= 40
                    && code.bytes().all(|b| b.is_ascii_uppercase() || b == b'_') =>
            {
                code.to_owned()
            }
            Some((status, _)) => format!("http_{status}"),
            None => "other".to_owned(),
        },
        QueueWedgeError::ExpiredAccessToken => "expired_token".to_owned(),
        QueueWedgeError::MissingMediaContent | QueueWedgeError::InvalidMimeType { .. } => {
            "media".to_owned()
        }
        QueueWedgeError::InsecureDevices { .. }
        | QueueWedgeError::IdentityViolations { .. }
        | QueueWedgeError::CrossVerificationRequired => "encryption_policy".to_owned(),
    }
}

pub(crate) async fn collect(client: &Client) -> Option<Value> {
    let now = u64::from(MilliSecondsSinceUnixEpoch::now().get());
    let mut rooms_waiting = 0u32;
    let mut waiting = 0u32;
    let mut refused = 0u32;
    let mut disabled = 0u32;
    let mut oldest: Option<u64> = None;
    let mut classes: BTreeMap<String, u32> = BTreeMap::new();
    for room_id in client.state_store().load_rooms_with_unsent_requests().await.ok()? {
        let requests = client.state_store().load_send_queue_requests(&room_id).await.ok()?;
        let mut room_waits = false;
        for request in requests {
            let created = u64::from(request.created_at.get());
            oldest = Some(oldest.map_or(created, |known| known.min(created)));
            match &request.error {
                Some(error) => {
                    refused += 1;
                    *classes.entry(refusal_class(error)).or_default() += 1;
                }
                None => {
                    waiting += 1;
                    room_waits = true;
                }
            }
        }
        rooms_waiting += u32::from(room_waits);
        if client.get_room(&room_id).is_some_and(|room| !room.send_queue().is_enabled()) {
            disabled += 1;
        }
    }
    Some(json!({
        "rooms_waiting": rooms_waiting,
        "items_waiting": waiting,
        "items_refused": refused,
        "queues_disabled": disabled,
        "oldest_minutes": oldest.map(|created| now.saturating_sub(created) / 60_000),
        "refusals": classes,
    }))
}

#[cfg(test)]
mod tests {
    use super::*;
    use matrix_sdk::{
        ruma::{events::room::message::RoomMessageEventContent, room_id},
        test_utils::mocks::MatrixMockServer,
    };

    #[test]
    fn a_refusal_class_never_carries_server_text() {
        let class = |answer: &str| {
            refusal_class(&QueueWedgeError::GenericApiError {
                msg: format!("the server returned an error: {answer}"),
            })
        };
        assert_eq!(
            class("[400 / M_DUPLICATE_ANNOTATION] Can't send same reaction twice"),
            "M_DUPLICATE_ANNOTATION"
        );
        assert_eq!(class("[403 / M_@alice:example.org] no"), "http_403");
        assert_eq!(class("[404] {\"room\":\"!a:b\"}"), "http_404");
        assert_eq!(
            refusal_class(&QueueWedgeError::GenericApiError { msg: "!a:b is gone".to_owned() }),
            "other"
        );
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn waiting_refused_and_disabled_are_counted_apart() {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!stats:localhost")).await;
        let queue = room.send_queue();
        queue.set_enabled(false);
        let refused = queue.send(RoomMessageEventContent::text_plain("a").into()).await.unwrap();
        for text in ["b", "c"] {
            queue.send(RoomMessageEventContent::text_plain(text).into()).await.unwrap();
        }
        client
            .state_store()
            .update_send_queue_request_status(
                room.room_id(),
                refused.transaction_id(),
                Some(QueueWedgeError::GenericApiError {
                    msg: "the server returned an error: [403 / M_FORBIDDEN] no".to_owned(),
                }),
            )
            .await
            .unwrap();

        assert_eq!(
            collect(&client).await.unwrap(),
            json!({
                "rooms_waiting": 1,
                "items_waiting": 2,
                "items_refused": 1,
                "queues_disabled": 1,
                "oldest_minutes": 0,
                "refusals": { "M_FORBIDDEN": 1 },
            })
        );
    }
}
