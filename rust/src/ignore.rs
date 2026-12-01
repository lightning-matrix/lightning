
use std::sync::Arc;

use matrix_sdk::ruma::{
    api::{
        client::{reporting::report_user, room::report_room},
        FeatureFlag, Metadata, SupportedVersions,
    },
    events::ignored_user_list::IgnoredUserListEventContent, EventId, RoomId, UserId,
};
use serde_json::json;

use crate::rooms::{classify_room_error, joined_room, require_client};
use crate::{enqueue, RustClient};

/// Reports run on the room-action pool (joined during sign-out): bounded.
const REPORT_REQUEST_TIMEOUT: std::time::Duration = std::time::Duration::from_secs(15);

pub(crate) fn set_user_ignored(
    bridge: &RustClient,
    user_id: String,
    ignored: bool,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let target = UserId::parse(user_id.trim())
        .map_err(|_| "invalid user id".to_owned())?
        .to_owned();
    if client.user_id() == Some(target.as_ref()) {
        return Err("you cannot ignore yourself".to_owned());
    }
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let result = if ignored {
            client.account().ignore_user(&target).await
        } else {
            client.account().unignore_user(&target).await
        };
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, category) = match result {
            Ok(()) => (true, ""),
            Err(err) => (false, classify_room_error(&err.to_string())),
        };
        enqueue(&events, json!({
            "type": "ignore_user_result",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "user_id": target.to_string(),
            "ignored": ignored,
            "ok": ok,
            "category": category,
        }));
    });
    Ok(())
}

/// The ignore list as stored, without a request.
pub(crate) async fn stored_ignored_users(client: &matrix_sdk::Client) -> Vec<String> {
    client
        .account()
        .account_data::<IgnoredUserListEventContent>()
        .await
        .ok()
        .flatten()
        .and_then(|raw| raw.deserialize().ok())
        .map(|content| content.ignored_users.keys().map(ToString::to_string).collect())
        .unwrap_or_default()
}

pub(crate) fn list_ignored_users(bridge: &RustClient, op_id: u64) -> Result<(), String> {
    let client = require_client(bridge)?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let content = client
            .account()
            .account_data::<IgnoredUserListEventContent>()
            .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        match content {
            Ok(raw) => {
                let users: Vec<String> = raw
                    .and_then(|c| c.deserialize().ok())
                    .map(|content| {
                        content
                            .ignored_users
                            .keys()
                            .map(ToString::to_string)
                            .collect()
                    })
                    .unwrap_or_default();
                enqueue(&events, json!({
                    "type": "ignored_users_list",
                    "op_id": op_id,
                    "lifecycle": lifecycle,
                    "ok": true,
                    "users": users,
                }));
            }
            Err(err) => {
                enqueue(&events, json!({
                    "type": "ignored_users_list",
                    "op_id": op_id,
                    "lifecycle": lifecycle,
                    "ok": false,
                    "category": classify_room_error(&err.to_string()),
                    "users": [],
                }));
            }
        }
    });
    Ok(())
}

fn report_error_category(message: &str) -> &'static str {
    match classify_room_error(message) {
        "unrecognized" | "not_found" => "unsupported",
        other => other,
    }
}

fn report_result_payload(
    event_type: &str,
    op_id: u64,
    lifecycle: u64,
    id_key: &str,
    id: String,
    ok: bool,
    category: String,
) -> serde_json::Value {
    let mut payload = json!({
        "type": event_type,
        "op_id": op_id,
        "lifecycle": lifecycle,
        "ok": ok,
        "category": category,
    });
    if let Some(map) = payload.as_object_mut() {
        map.insert(id_key.to_owned(), json!(id));
    }
    payload
}

pub(crate) fn report_room(
    bridge: &RustClient,
    room_id: String,
    reason: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room_id = RoomId::parse(room_id.trim()).map_err(|_| "invalid room id".to_owned())?;
    let room = client.get_room(&room_id).ok_or_else(|| "unknown room".to_owned())?;
    let reason = reason.trim().to_owned();
    if reason.is_empty() {
        return Err("reason required".to_owned());
    }
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let result = tokio::time::timeout(
            REPORT_REQUEST_TIMEOUT,
            room.report_room(reason),
        )
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, category) = match result {
            Ok(Ok(_)) => (true, ""),
            Ok(Err(err)) => (false, report_error_category(&err.to_string())),
            Err(_) => (false, "network"),
        };
        enqueue(&events, report_result_payload(
            "report_room_result", op_id, lifecycle, "room_id",
            room.room_id().to_string(), ok, category.to_owned()));
    });
    Ok(())
}

pub(crate) fn report_user(
    bridge: &RustClient,
    user_id: String,
    reason: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let target = UserId::parse(user_id.trim())
        .map_err(|_| "invalid user id".to_owned())?
        .to_owned();
    let reason = reason.trim().to_owned();
    if reason.is_empty() {
        return Err("reason required".to_owned());
    }
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let user = target.to_string();
    bridge.spawn_room_action(async move {
        let result = tokio::time::timeout(
            REPORT_REQUEST_TIMEOUT,
            client.send(report_user::v3::Request::new(target, reason)),
        )
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, category) = match result {
            Ok(Ok(_)) => (true, ""),
            Ok(Err(err)) => (false, report_error_category(&err.to_string())),
            Err(_) => (false, "network"),
        };
        enqueue(&events, report_result_payload(
            "report_user_result", op_id, lifecycle, "user_id",
            user, ok, category.to_owned()));
    });
    Ok(())
}

pub(crate) fn report_message(
    bridge: &RustClient,
    room_id: String,
    event_id: String,
    reason: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room = joined_room(&client, &room_id)?;
    let event_id = EventId::parse(event_id.trim())
        .map_err(|_| "invalid event id".to_owned())?
        .to_owned();
    let reason = {
        let trimmed = reason.trim();
        if trimmed.is_empty() { None } else { Some(trimmed.to_owned()) }
    };
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let result = tokio::time::timeout(
            REPORT_REQUEST_TIMEOUT,
            room.report_content(event_id.clone(), reason),
        )
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, category) = match result {
            Ok(Ok(_)) => (true, ""),
            Ok(Err(err)) => (false, classify_room_error(&err.to_string())),
            Err(_) => (false, "network"),
        };
        enqueue(&events, json!({
            "type": "report_message_result",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "room_id": room.room_id().to_string(),
            "event_id": event_id.to_string(),
            "ok": ok,
            "category": category,
        }));
    });
    Ok(())
}

/// Which reporting endpoints the server advertises. Never sends a report.
pub(crate) fn probe_report_support(bridge: &RustClient) -> Result<(), String> {
    let client = require_client(bridge)?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let versions = tokio::time::timeout(
            REPORT_REQUEST_TIMEOUT,
            client.supported_versions(),
        )
        .await;
        let (room, user) = match versions {
            Ok(Ok(versions)) => report_support_from(&versions),
            _ => (false, false),
        };
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        enqueue(&events, json!({
            "type": "report_support",
            "lifecycle": lifecycle,
            "room": room,
            "user": user,
        }));
    });
    Ok(())
}

fn report_support_from(sv: &SupportedVersions) -> (bool, bool) {
    let room = report_room::v3::Request::PATH_BUILDER.is_supported(sv)
        || sv.features.contains(&FeatureFlag::from("org.matrix.msc4151"));
    let user = report_user::v3::Request::PATH_BUILDER.is_supported(sv)
        || sv.features.contains(&FeatureFlag::from("org.matrix.msc4260"));
    (room, user)
}

#[cfg(test)]
mod tests {
    use super::{report_error_category, report_result_payload, report_support_from};

    use matrix_sdk::ruma::api::SupportedVersions;
    use std::collections::BTreeMap;

    fn versions(list: &[&str], features: &[&str]) -> SupportedVersions {
        let versions = list.iter().map(|v| (*v).to_owned()).collect::<Vec<_>>();
        let mut enabled = BTreeMap::new();
        for feature in features {
            enabled.insert((*feature).to_owned(), true);
        }
        SupportedVersions::from_parts(&versions, &enabled)
    }

    #[test]
    fn report_support_reads_stable_versions() {
        assert_eq!(report_support_from(&versions(&["v1.13"], &[])), (true, false));
        assert_eq!(report_support_from(&versions(&["v1.14"], &[])), (true, true));
        assert_eq!(report_support_from(&versions(&["v1.11"], &[])), (false, false));
    }

    #[test]
    fn report_support_reads_unstable_features() {
        assert_eq!(
            report_support_from(&versions(&["v1.11"], &["org.matrix.msc4260"])),
            (false, true));
        assert_eq!(
            report_support_from(&versions(&["v1.11"], &["org.matrix.msc4151"])),
            (true, false));
    }

    #[test]
    fn an_older_server_reads_as_unsupported() {
        assert_eq!(
            report_error_category(
                "the server returned an error: [404 / M_UNRECOGNIZED] Unrecognized request"),
            "unsupported");
        assert_eq!(report_error_category("M_NOT_FOUND"), "unsupported");
        assert_eq!(report_error_category("M_FORBIDDEN: no"), "forbidden");
        assert_eq!(report_error_category("request timed out"), "network");
    }

    #[test]
    fn report_results_name_the_op_and_target_but_never_the_reason() {
        let room = report_result_payload(
            "report_room_result", 7, 3, "room_id", "!r:hs".to_owned(), true,
            String::new());
        assert_eq!(room["type"], "report_room_result");
        assert_eq!(room["op_id"].as_u64(), Some(7));
        assert_eq!(room["lifecycle"].as_u64(), Some(3));
        assert_eq!(room["room_id"].as_str(), Some("!r:hs"));
        assert_eq!(room["ok"].as_bool(), Some(true));
        assert!(room.get("reason").is_none());

        let user = report_result_payload(
            "report_user_result", 8, 4, "user_id", "@u:hs".to_owned(), false,
            "unsupported".to_owned());
        assert_eq!(user["user_id"].as_str(), Some("@u:hs"));
        assert_eq!(user["ok"].as_bool(), Some(false));
        assert_eq!(user["category"].as_str(), Some("unsupported"));
        assert!(user.get("reason").is_none());
    }
}
