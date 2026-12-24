
use std::sync::Arc;

use matrix_sdk::ruma::api::error::ErrorBody;
use matrix_sdk::ruma::RoomId;
use serde_json::json;

use crate::rooms::{require_client, sniff_image_mime, MAX_AVATAR_BYTES};
use crate::{enqueue, enqueue_terminal_routed, opoutcome, RustClient};

/// Runs on the room-action pool (joined at sign-out); bounded so a hung
/// request becomes a reported failure instead of stalling teardown.
const DISPLAY_NAME_REQUEST_TIMEOUT: std::time::Duration =
    std::time::Duration::from_secs(15);

const DISPLAY_NAME_MAX_CHARS: usize = 255;

pub(crate) fn bound_display_name(name: &str) -> String {
    name.chars().take(DISPLAY_NAME_MAX_CHARS).collect()
}

pub(crate) fn sanitize_error_message(message: &str) -> String {
    let collapsed: String = message
        .chars()
        .map(|c| if c.is_control() { ' ' } else { c })
        .collect();
    collapsed
        .split_whitespace()
        .collect::<Vec<_>>()
        .join(" ")
        .chars()
        .take(200)
        .collect()
}

/// The server's own human-readable refusal message, if any: only
/// `StandardErrorBody.message`, never the error's `Display` (which can carry
/// the request URL). Empty means C++ supplies its own translated wording.
fn server_error_message(err: &matrix_sdk::Error) -> String {
    let Some(api) = err.as_client_api_error() else {
        return String::new();
    };
    let ErrorBody::Standard(body) = &api.body else {
        return String::new();
    };
    sanitize_error_message(&body.message)
}

pub(crate) fn set_own_display_name(
    bridge: &RustClient,
    name: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let bounded = bound_display_name(&name);
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let arg = if bounded.is_empty() {
            None
        } else {
            Some(bounded.as_str())
        };
        let result = tokio::time::timeout(
            DISPLAY_NAME_REQUEST_TIMEOUT,
            client.account().set_display_name(arg),
        )
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, error) = match result {
            Ok(Ok(())) => (true, String::new()),
            Ok(Err(err)) => (false, server_error_message(&err)),
            Err(_) => (false, String::new()),
        };
        enqueue(
            &events,
            json!({
                "type": "own_display_name_result",
                "op_id": op_id,
                "lifecycle": lifecycle,
                "ok": ok,
                "error": error,
            }),
        );
    });
    Ok(())
}

pub(crate) fn set_room_display_name(
    bridge: &RustClient,
    room_id: String,
    name: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let bounded = bound_display_name(&name);
    let parsed = RoomId::parse(&room_id).map_err(|_| "invalid room id".to_owned())?;
    let room = client.get_room(&parsed).ok_or_else(|| "unknown room".to_owned())?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let arg = if bounded.is_empty() { None } else { Some(bounded.clone()) };
        let result = tokio::time::timeout(
            DISPLAY_NAME_REQUEST_TIMEOUT,
            room.set_own_member_display_name(arg),
        )
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, error) = match result {
            Ok(Ok(_)) => (true, String::new()),
            Ok(Err(err)) => (false, server_error_message(&err)),
            Err(_) => (false, String::new()),
        };
        enqueue(&events, json!({
            "type": "room_profile_result",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "room_id": room_id,
            "field": "displayname",
            "ok": ok,
            "error": error,
        }));
    });
    Ok(())
}

const PROFILE_KEYS: [&str; 2] = ["displayname", "avatar_url"];

pub(crate) fn set_room_avatar(
    bridge: &RustClient,
    room_id: String,
    source: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let upload_from = if source.is_empty() || source.starts_with("mxc://") {
        None
    } else {
        let metadata = std::fs::metadata(&source)
            .map_err(|_| "avatar file is not readable".to_owned())?;
        if !metadata.is_file() {
            return Err("avatar path is not a regular file".to_owned());
        }
        if metadata.len() == 0 || metadata.len() > MAX_AVATAR_BYTES {
            return Err("avatar file size is out of range".to_owned());
        }
        Some(source.clone())
    };
    let mxc = if upload_from.is_some() { String::new() } else { source };
    if !mxc.is_empty() && (!mxc.starts_with("mxc://") || mxc.len() <= "mxc://".len()) {
        return Err("avatar must be an mxc URI".to_owned());
    }
    let parsed = RoomId::parse(&room_id).map_err(|_| "invalid room id".to_owned())?;
    let room = client.get_room(&parsed).ok_or_else(|| "unknown room".to_owned())?;
    let user_id = client.user_id().ok_or_else(|| "not signed in".to_owned())?.to_owned();
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let outcome = async {
            let mut mxc = mxc;
            if let Some(path) = upload_from {
                let data = tokio::fs::read(&path)
                    .await
                    .map_err(|_| "avatar file is not readable".to_owned())?;
                let mime_str = sniff_image_mime(&data)
                    .ok_or_else(|| "unsupported image".to_owned())?;
                let mime: mime::Mime = mime_str
                    .parse()
                    .map_err(|_| "unsupported image".to_owned())?;
                let uploaded = client
                    .media()
                    .upload(&mime, data, None)
                    .await
                    .map_err(|e| server_error_message(&e))?;
                mxc = uploaded.content_uri.to_string();
            }
            // Read the raw event, not the typed content (see above).
            let raw = room
                .get_state_event(
                    matrix_sdk::ruma::events::StateEventType::RoomMember,
                    user_id.as_str(),
                )
                .await
                .map_err(|e| server_error_message(&e))?
                .ok_or_else(|| "no membership to edit".to_owned())?;
            let matrix_sdk::deserialized_responses::RawAnySyncOrStrippedState::Sync(
                sync_raw,
            ) = raw
            else {
                return Err("membership is not editable here".to_owned());
            };
            let value: serde_json::Value = sync_raw
                .deserialize_as_unchecked::<serde_json::Value>()
                .map_err(|_| "membership could not be read".to_owned())?;
            let mut content = value
                .get("content")
                .cloned()
                .unwrap_or_else(|| json!({}));
            let object = content
                .as_object_mut()
                .ok_or_else(|| "membership has no content".to_owned())?;
            if object.get("membership").and_then(|v| v.as_str()) != Some("join") {
                return Err("not a joined membership".to_owned());
            }
            if mxc.is_empty() {
                object.remove("avatar_url");
            } else {
                object.insert("avatar_url".to_owned(), json!(mxc));
            }
            room.send_state_event_raw("m.room.member", user_id.as_str(), content)
                .await
                .map(|_| ())
                .map_err(|e| server_error_message(&e))
        }
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, error) = match outcome {
            Ok(()) => (true, String::new()),
            Err(message) => (false, message),
        };
        enqueue(&events, json!({
            "type": "room_profile_result",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "room_id": room_id,
            "field": "avatar_url",
            "ok": ok,
            "error": error,
        }));
    });
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bound_keeps_short_names_byte_identical() {
        for name in [
            "Alice",
            "Rokas Smetonis",
            "Ąžuolas Užupis",
            "日本語の名前",
            "🦊",
            "👨‍👩‍👧‍👦",
            "e\u{0301}\u{0327}",
            "Ω mixed Ωmega 漢字 🦊",
        ] {
            assert_eq!(bound_display_name(name), name, "mangled {name:?}");
        }
    }

    #[test]
    fn bound_cuts_at_a_scalar_boundary_never_inside_one() {
        let name = format!("{}{}", "a".repeat(254), '\u{1F98A}');
        let bounded = bound_display_name(&name);
        assert_eq!(bounded.chars().count(), 255);
        assert_eq!(bounded, name);
        assert!(bounded.ends_with('\u{1F98A}'));
        assert_eq!(bounded.chars().last(), Some('\u{1F98A}'));

        let over = format!("{}{}", "a".repeat(255), '\u{1F98A}');
        let bounded_over = bound_display_name(&over);
        assert_eq!(bounded_over.chars().count(), 255);
        assert!(!bounded_over.contains('\u{1F98A}'));
        assert_eq!(bounded_over, "a".repeat(255));
    }

    #[test]
    fn bound_truncates_long_non_latin_names_at_255_scalars() {
        let name = "\u{65E5}".repeat(300);
        let bounded = bound_display_name(&name);
        assert_eq!(bounded.chars().count(), 255);
        assert_eq!(bounded.len(), 255 * 3);
    }

    #[test]
    fn empty_name_stays_empty_so_the_caller_can_map_it_to_none() {
        assert!(bound_display_name("").is_empty());
    }

    #[test]
    fn error_messages_are_collapsed_and_bounded() {
        assert_eq!(
            sanitize_error_message("Display name too\n\tlong   for  server"),
            "Display name too long for server"
        );
        assert_eq!(sanitize_error_message("   "), "");
        let long = "x".repeat(500);
        assert_eq!(sanitize_error_message(&long).chars().count(), 200);
    }
}

pub(crate) fn set_own_avatar(
    bridge: &RustClient,
    local_path: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let metadata = std::fs::metadata(&local_path)
        .map_err(|_| "avatar file is not readable".to_owned())?;
    if !metadata.is_file() {
        return Err("avatar path is not a regular file".to_owned());
    }
    if metadata.len() == 0 || metadata.len() > MAX_AVATAR_BYTES {
        return Err("avatar file size is out of range".to_owned());
    }
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let result = async {
            let data = tokio::fs::read(&local_path)
                .await
                .map_err(|_| "read_failed".to_owned())?;
            let mime_str =
                sniff_image_mime(&data).ok_or_else(|| "unsupported_image".to_owned())?;
            let mime: mime::Mime =
                mime_str.parse().map_err(|_| "unsupported_image".to_owned())?;
            client
                .account()
                .upload_avatar(&mime, data)
                .await
                .map(|_| ())
                .map_err(|err| server_error_message(&err))
        }
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, error) = match result {
            Ok(()) => (true, String::new()),
            Err(err) => (false, err),
        };
        enqueue(
            &events,
            json!({
                "type": "own_avatar_result",
                "op_id": op_id,
                "lifecycle": lifecycle,
                "ok": ok,
                "error": error,
            }),
        );
    });
    Ok(())
}

pub(crate) fn clear_own_avatar(bridge: &RustClient, op_id: u64) -> Result<(), String> {
    let client = require_client(bridge)?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let result = tokio::time::timeout(
            DISPLAY_NAME_REQUEST_TIMEOUT,
            client.account().set_avatar_url(None),
        )
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, error) = match result {
            Ok(Ok(())) => (true, String::new()),
            Ok(Err(err)) => (false, server_error_message(&err)),
            Err(_) => (false, String::new()),
        };
        enqueue(
            &events,
            json!({
                "type": "own_avatar_result",
                "op_id": op_id,
                "lifecycle": lifecycle,
                "ok": ok,
                "error": error,
            }),
        );
    });
    Ok(())
}

const MAX_MUTUAL_ROOMS: usize = 24;

pub(crate) fn mutual_rooms(
    bridge: &RustClient,
    user_id: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let target = matrix_sdk::ruma::UserId::parse(user_id.as_str())
        .map_err(|_| "invalid user id".to_owned())?;
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let action = async move {
        let mut rooms: Vec<serde_json::Value> = Vec::new();
        // False when a room's member list is not fully loaded or the cap was hit:
        // the target may share rooms the local store cannot show yet.
        let mut complete = true;
        for room in client.joined_rooms() {
            if rooms.len() >= MAX_MUTUAL_ROOMS {
                complete = false;
                break;
            }
            let joined = matches!(
                room.get_member_no_sync(&target).await,
                Ok(Some(ref m))
                    if m.membership()
                        == &matrix_sdk::ruma::events::room::member::MembershipState::Join
            );
            if !joined {
                if !room.are_members_synced() {
                    complete = false;
                }
                continue;
            }
            rooms.push(json!({
                "room_id": room.room_id().to_string(),
                "name": room.cached_display_name()
                    .map(|n| n.to_string())
                    .unwrap_or_default(),
                "avatar_url": room.avatar_url().map(|u| u.to_string())
                    .unwrap_or_default(),
                "is_direct": room.is_direct().await.unwrap_or(false),
            }));
        }
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        enqueue_terminal_routed(
            &terminal,
            None,
            None,
            json!({
                "type": "mutual_rooms_result",
                "op_id": op_id,
                "lifecycle": lifecycle,
                "user_id": user_id,
                "rooms": rooms,
                "complete": complete,
            }),
        );
    };
    if !bridge.spawn_correlated_action_emitting(
        opoutcome::Family::Rooms, op_id, action) {
        return Err("the operation queue is busy".to_owned());
    }
    Ok(())
}

const MAX_JOIN_CHAIN_FETCHES: usize = 10;

fn membership_of(event: &serde_json::Value) -> Option<&str> {
    event.get("content")?.get("membership")?.as_str()
}

/// Walks `unsigned.replaces_state` back from the current member event to the
/// event that started the current stay, and says whether that was proven. If
/// not, the person joined at that time or earlier.
fn join_started_at(
    current: serde_json::Value,
    mut fetch: impl FnMut(&str) -> Option<serde_json::Value>,
) -> Option<(u64, bool)> {
    let mut cur = current;
    let mut fetches = 0;
    loop {
        let ts = crate::roster::past_time(cur.get("origin_server_ts")?.as_u64()?)?;
        let unsigned = cur.get("unsigned");
        let previous = unsigned
            .and_then(|u| u.get("prev_content"))
            .and_then(|c| c.get("membership"))
            .and_then(|m| m.as_str());
        if crate::roster::is_the_join(previous) {
            return Some((ts, true));
        }
        let replaces = unsigned
            .and_then(|u| u.get("replaces_state"))
            .and_then(|v| v.as_str());
        let (Some(replaces), true) = (replaces, fetches < MAX_JOIN_CHAIN_FETCHES) else {
            return Some((ts, false));
        };
        fetches += 1;
        let Some(prev) = fetch(replaces) else {
            return Some((ts, false));
        };
        let membership = membership_of(&prev);
        if membership != Some("join") {
            return Some((ts, crate::roster::is_the_join(membership)));
        }
        cur = prev;
    }
}

pub(crate) fn member_join_date(
    bridge: &RustClient,
    room_id: String,
    user_id: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room_id_parsed = RoomId::parse(room_id.as_str())
        .map_err(|_| "invalid room id".to_owned())?;
    let user = matrix_sdk::ruma::UserId::parse(user_id.as_str())
        .map_err(|_| "invalid user id".to_owned())?;
    let room = client
        .get_room(&room_id_parsed)
        .ok_or_else(|| "unknown room".to_owned())?;
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let action = async move {
        let mut joined_at: Option<(u64, bool)> = None;
        let raw = room
            .get_state_event(
                matrix_sdk::ruma::events::StateEventType::RoomMember,
                user.as_str(),
            )
            .await
            .ok()
            .flatten();
        if let Some(matrix_sdk::deserialized_responses::RawAnySyncOrStrippedState::Sync(
            sync_raw,
        )) = raw
        {
            let current = sync_raw
                .deserialize_as_unchecked::<serde_json::Value>()
                .ok();
            if let Some(current) = current.filter(|c| membership_of(c) == Some("join")) {
                let mut chain: Vec<(String, serde_json::Value)> = Vec::new();
                let mut cursor = current.clone();
                // Fetches are async, so resolve the chain ahead of the pure walk.
                for _ in 0..=MAX_JOIN_CHAIN_FETCHES {
                    let Some(next_id) = cursor
                        .get("unsigned")
                        .and_then(|u| u.get("replaces_state"))
                        .and_then(|v| v.as_str())
                        .map(str::to_owned)
                    else {
                        break;
                    };
                    let prev_known_non_join = cursor
                        .get("unsigned")
                        .and_then(|u| u.get("prev_content"))
                        .and_then(|c| c.get("membership"))
                        .and_then(|m| m.as_str())
                        .is_some_and(|m| m != "join");
                    if prev_known_non_join {
                        break;
                    }
                    let Ok(id) = matrix_sdk::ruma::EventId::parse(next_id.as_str()) else {
                        break;
                    };
                    let Ok(event) = room.event(&id, None).await else {
                        break;
                    };
                    let Ok(value) = event
                        .raw()
                        .deserialize_as_unchecked::<serde_json::Value>()
                    else {
                        break;
                    };
                    if membership_of(&value) != Some("join") {
                        chain.push((next_id, value));
                        break;
                    }
                    chain.push((next_id, value.clone()));
                    cursor = value;
                }
                joined_at = join_started_at(current, |id| {
                    chain.iter().find(|(k, _)| k == id).map(|(_, v)| v.clone())
                });
            }
        }
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        enqueue_terminal_routed(
            &terminal,
            None,
            None,
            json!({
                "type": "member_join_date_result",
                "op_id": op_id,
                "lifecycle": lifecycle,
                "room_id": room_id,
                "user_id": user_id,
                "joined_at_ms": joined_at.map(|j| j.0),
                "joined_exact": joined_at.is_some_and(|j| j.1),
            }),
        );
    };
    if !bridge.spawn_correlated_action_emitting(
        opoutcome::Family::Rooms, op_id, action) {
        return Err("the operation queue is busy".to_owned());
    }
    Ok(())
}

#[cfg(test)]
mod join_date_tests {
    use super::join_started_at;
    use serde_json::{json, Value};

    fn ev(ts: u64, membership: &str, replaces: Option<&str>, prev: Option<&str>) -> Value {
        let mut unsigned = json!({});
        if let Some(r) = replaces {
            unsigned["replaces_state"] = json!(r);
        }
        if let Some(p) = prev {
            unsigned["prev_content"] = json!({"membership": p});
        }
        json!({"origin_server_ts": ts, "content": {"membership": membership},
               "unsigned": unsigned})
    }

    #[test]
    fn a_name_change_still_reports_the_original_join() {
        let current = ev(300, "join", Some("$b"), Some("join"));
        let found = join_started_at(current, |id| match id {
            "$b" => Some(ev(200, "join", Some("$a"), Some("join"))),
            "$a" => Some(ev(100, "leave", None, None)),
            _ => None,
        });
        assert_eq!(found, Some((200, true)));
    }

    #[test]
    fn without_evidence_the_time_is_only_an_upper_bound() {
        assert_eq!(join_started_at(ev(50, "join", None, None), |_| None), Some((50, false)));
        assert_eq!(join_started_at(ev(50, "join", None, Some("join")), |_| None), Some((50, false)));
        assert_eq!(join_started_at(ev(50, "join", None, Some("leave")), |_| None), Some((50, true)));
    }

    #[test]
    fn a_failed_fetch_or_the_cap_proves_nothing() {
        let current = ev(300, "join", Some("$b"), Some("join"));
        assert_eq!(join_started_at(current, |_| None), Some((300, false)));
        let endless = |_: &str| Some(ev(1, "join", Some("$x"), Some("join")));
        assert_eq!(
            join_started_at(ev(2, "join", Some("$x"), Some("join")), endless),
            Some((1, false))
        );
    }

    #[test]
    fn a_future_date_is_no_date() {
        assert_eq!(join_started_at(ev(u64::MAX, "join", None, Some("invite")), |_| None), None);
    }
}
