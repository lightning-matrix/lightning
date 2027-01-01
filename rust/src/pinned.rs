
use std::sync::Arc;
use std::time::Duration;

use matrix_sdk::{
    config::RequestConfig,
    deserialized_responses::{EncryptionInfo, TimelineEvent, UnsignedEventLocation},
    ruma::{
        events::{
            relation::RelationType, AnySyncMessageLikeEvent, AnySyncTimelineEvent, StateEventType,
            SyncMessageLikeEvent,
        },
        serde::Raw,
        EventId, OwnedEventId, OwnedRoomId, RoomId,
    },
    Room,
};
use serde_json::{json, Value};

use crate::rooms::{classify_room_error, joined_room, require_client};
use crate::{enqueue, RustClient};

const PINNED_RESOLVE_CAP: usize = 32;

const PINNED_REQUEST_TIMEOUT: Duration = Duration::from_secs(10);

const PREVIEW_MAX_CHARS: usize = 140;

pub(crate) fn one_line(body: &str) -> String {
    let collapsed: String = body
        .chars()
        .map(|c| if c.is_control() { ' ' } else { c })
        .collect();
    let trimmed = collapsed.split_whitespace().collect::<Vec<_>>().join(" ");
    trimmed.chars().take(PREVIEW_MAX_CHARS).collect()
}

fn describe(parsed: &AnySyncTimelineEvent) -> (&'static str, String) {
    use matrix_sdk::ruma::events::room::message::MessageType;

    match parsed {
        AnySyncTimelineEvent::MessageLike(AnySyncMessageLikeEvent::RoomMessage(
            SyncMessageLikeEvent::Original(message),
        )) => match &message.content.msgtype {
            MessageType::Text(c) => ("text", one_line(&c.body)),
            MessageType::Notice(c) => ("notice", one_line(&c.body)),
            MessageType::Emote(c) => ("emote", one_line(&c.body)),
            MessageType::Image(c) => ("image", one_line(&c.body)),
            MessageType::Video(c) => ("video", one_line(&c.body)),
            MessageType::Audio(c) => ("audio", one_line(&c.body)),
            MessageType::File(c) => ("file", one_line(&c.body)),
            MessageType::Location(c) => ("location", one_line(&c.body)),
            other => match crate::timeline::parse_gallery(other)
                .filter(|g| !g.items.is_empty())
            {
                Some(g) => (
                    if g.all_images() { "image" } else { "file" },
                    one_line(&g.caption),
                ),
                None => ("other", String::new()),
            },
        },
        AnySyncTimelineEvent::MessageLike(AnySyncMessageLikeEvent::RoomMessage(
            SyncMessageLikeEvent::Redacted(_),
        )) => ("redacted", String::new()),
        AnySyncTimelineEvent::MessageLike(AnySyncMessageLikeEvent::Sticker(
            SyncMessageLikeEvent::Original(sticker),
        )) => ("sticker", one_line(&sticker.content.body)),
        AnySyncTimelineEvent::MessageLike(AnySyncMessageLikeEvent::RoomEncrypted(_)) => {
            ("encrypted", String::new())
        }
        AnySyncTimelineEvent::MessageLike(AnySyncMessageLikeEvent::UnstablePollStart(
            SyncMessageLikeEvent::Original(poll),
        )) => (
            "poll",
            crate::unstable_poll_start(&poll.content)
                .map(|p| one_line(&p.question))
                .unwrap_or_default(),
        ),
        AnySyncTimelineEvent::MessageLike(AnySyncMessageLikeEvent::PollStart(
            SyncMessageLikeEvent::Original(poll),
        )) => (
            "poll",
            crate::stable_poll_start(&poll.content)
                .map(|p| one_line(&p.question))
                .unwrap_or_default(),
        ),
        _ => ("other", String::new()),
    }
}

type Edit = (TimelineEvent, Option<Arc<EncryptionInfo>>);

/// The cached edits of an event and the one the server bundled with it.
async fn known_edits(room: &Room, event_id: &EventId, event: &TimelineEvent) -> Vec<Edit> {
    let Ok((cache, _handles)) = crate::sdk_room_cache(room).await else { return Vec::new() };
    let mut edits: Vec<Edit> = match cache
        .find_event_with_relations(event_id, Some(vec![RelationType::Replacement]))
        .await
    {
        Ok(Some((_, cached))) => cached
            .into_iter()
            .map(|edit| {
                let encryption = edit.encryption_info().cloned();
                (edit, encryption)
            })
            .collect(),
        _ => Vec::new(),
    };
    let Some(bundled) = bundled_edit(event) else { return edits };
    // A bundle can outlive the edit's redaction, which the cache applies.
    let removed = match bundled.0.event_id() {
        Some(id) => matches!(cache.find_event(&id).await,
            Ok(Some(cached)) if crate::timeline::is_redacted(cached.raw())),
        None => true,
    };
    if !removed {
        edits.push(bundled);
    }
    edits
}

fn bundled_edit(event: &TimelineEvent) -> Option<Edit> {
    let unsigned = event.raw().get_field::<Value>("unsigned").ok().flatten()?;
    let edit = unsigned.pointer("/m.relations/m.replace")?;
    let edit = Raw::<AnySyncTimelineEvent>::from_json_string(edit.to_string()).ok()?;
    let encryption = event
        .kind
        .unsigned_encryption_map()
        .and_then(|map| map.get(&UnsignedEventLocation::RelationsReplace))
        .and_then(|result| result.encryption_info().cloned());
    Some((TimelineEvent::from_plaintext(edit), encryption))
}

/// The event with the content of its latest valid edit.
fn as_edited(room: &RoomId, event: &TimelineEvent, edits: &[Edit]) -> Option<AnySyncTimelineEvent> {
    let value = event.raw().deserialize_as::<Value>().ok()?;
    edits.iter()
        .filter_map(|(edit, encryption)| {
            let edit_room = edit.raw().get_field::<OwnedRoomId>("room_id").ok()?;
            if from_another_room(edit_room.as_deref(), room) {
                return None;
            }
            matrix_sdk::check_validity_of_replacement_events(
                event.raw(),
                event.encryption_info().map(|i| &**i),
                edit.raw(),
                encryption.as_deref(),
            )
            .ok()?;
            let rank = (
                edit.raw().get_field::<u64>("origin_server_ts").ok()??,
                edit.event_id()?,
            );
            let edit = edit.raw().deserialize_as::<Value>().ok()?;
            let edit = crate::replacement::parse(&edit)?;
            if !crate::replacement::complete_message(edit.new_content) {
                return None;
            }
            let mut projected = value.clone();
            projected["content"] = edit.new_content.clone();
            let parsed = serde_json::from_value(projected).ok()?;
            if !matches!(&parsed, AnySyncTimelineEvent::MessageLike(
                AnySyncMessageLikeEvent::RoomMessage(SyncMessageLikeEvent::Original(_))
            )) || describe(&parsed).0 == "other" {
                return None;
            }
            Some((rank, parsed))
        })
        .max_by(|(left, _), (right, _)| left.cmp(right))
        .map(|(_, parsed)| parsed)
        .or_else(|| serde_json::from_value(value).ok())
}

fn from_another_room(event_room: Option<&RoomId>, room: &RoomId) -> bool {
    event_room.is_some_and(|r| r != room)
}

const PINNED_KEY: &str = "m.room.pinned_events";

// Unknown is an error, never an empty list: only an answered read clears the caller's list.
fn choose_ids(
    store: Option<Vec<OwnedEventId>>,
    remote: Option<Result<Option<Vec<OwnedEventId>>, String>>,
) -> Result<Vec<OwnedEventId>, String> {
    match remote {
        Some(Ok(Some(ids))) => Ok(ids),
        Some(Ok(None)) => Ok(Vec::new()),
        Some(Err(category)) => store.ok_or(category),
        None => store.ok_or_else(|| "unknown".to_owned()),
    }
}

pub(crate) fn fetch_pinned(
    bridge: &RustClient,
    room_id: String,
    allow_remote: bool,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room = joined_room(&client, &room_id)?;
    let own_id = client.user_id().map(ToOwned::to_owned);
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let can_pin = match own_id.as_deref() {
            Some(own) => match room.get_member_no_sync(own).await.ok().flatten() {
                Some(m) => m.can_send_state(StateEventType::RoomPinnedEvents),
                None => room.power_levels().await.ok().is_some_and(|levels| {
                    levels.user_can_send_state(own, StateEventType::RoomPinnedEvents)
                }),
            },
            None => false,
        };

        // The caller spends a remote read only to correct the store, whose copy can lag or lack the state.
        // `load_pinned_events()` takes no RequestConfig, so it is wrapped in a timeout.
        let store_ids = room.pinned_event_ids();
        let remote = if allow_remote {
            crate::optprobe::state_pace(&client).await;
            let loaded = tokio::time::timeout(
                PINNED_REQUEST_TIMEOUT,
                room.load_pinned_events(),
            )
            .await;
            let outcome = match loaded {
                Ok(Ok(Some(ids))) => {
                    crate::optprobe::state_forget(&client, &room_id, PINNED_KEY);
                    Ok(Some(ids))
                }
                Ok(Ok(None)) => {
                    crate::optprobe::state_mark_absent(&client, &room_id, PINNED_KEY);
                    Ok(None)
                }
                Ok(Err(err)) => Err(classify_room_error(&err.to_string()).to_owned()),
                _ => Err("network".to_owned()),
            };
            Some(outcome)
        } else {
            None
        };
        let ids: Vec<OwnedEventId> = match choose_ids(store_ids, remote) {
            Ok(ids) => ids,
            Err(category) => {
                if timelines.lifecycle_current(lifecycle) {
                    enqueue(&events, json!({
                        "type": "room_pinned",
                        "op_id": op_id,
                        "lifecycle": lifecycle,
                        "room_id": room_id,
                        "ok": false,
                        "can_pin": can_pin,
                        "category": category,
                    }));
                }
                return;
            }
        };

        let total = ids.len();
        let truncated = total > PINNED_RESOLVE_CAP;
        let all_ids: Vec<String> = ids.iter().map(|id| id.to_string()).collect();
        let resolve: Vec<OwnedEventId> = ids
            .into_iter()
            .skip(total.saturating_sub(PINNED_RESOLVE_CAP))
            .collect();

        let config = RequestConfig::new()
            .disable_retry()
            .timeout(PINNED_REQUEST_TIMEOUT);
        let mut entries = Vec::with_capacity(resolve.len());
        for event_id in resolve {
            if !timelines.lifecycle_current(lifecycle) {
                return;
            }
            let loaded = room.load_or_fetch_event(&event_id, Some(config)).await;
            let foreign = loaded.as_ref().ok().is_some_and(|ev| {
                let event_room = ev
                    .raw()
                    .get_field::<OwnedRoomId>("room_id")
                    .ok()
                    .flatten();
                from_another_room(event_room.as_deref(), room.room_id())
            });
            let parsed = match loaded.ok().filter(|_| !foreign) {
                Some(event) => {
                    let edits = known_edits(&room, &event_id, &event).await;
                    as_edited(room.room_id(), &event, &edits)
                }
                None => None,
            };
            let Some(parsed) = parsed else {
                entries.push(json!({
                    "event_id": event_id.to_string(),
                    "available": false,
                }));
                continue;
            };
            let (kind, preview) = describe(&parsed);
            let sender = parsed.sender().to_owned();
            let member = room.get_member_no_sync(&sender).await.ok().flatten();
            entries.push(json!({
                "event_id": event_id.to_string(),
                "available": true,
                "sender": sender.to_string(),
                "sender_display_name": member
                    .as_ref()
                    .and_then(|m| m.display_name().map(|s| s.to_owned()))
                    .unwrap_or_default(),
                "sender_avatar_url": member
                    .as_ref()
                    .and_then(|m| m.avatar_url().map(|a| a.to_string()))
                    .unwrap_or_default(),
                "timestamp_ms": u64::from(parsed.origin_server_ts().0),
                "kind": kind,
                "preview": preview,
            }));
        }

        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        enqueue(&events, json!({
            "type": "room_pinned",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "room_id": room_id,
            "ok": true,
            "can_pin": can_pin,
            "total": total,
            "truncated": truncated,
            "ids": all_ids,
            "entries": entries,
        }));
    });
    Ok(())
}

/// Pin (`pin = true`) or unpin one event. The SDK does the read-modify-send,
/// so a concurrent change is never clobbered by a stale list.
///
/// Result event: `room_pin_result { op_id, room_id, event_id, pin, ok,
/// changed, category }`. `changed` is false when it was already so.
pub(crate) fn set_pinned(
    bridge: &RustClient,
    room_id: String,
    event_id: String,
    pin: bool,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room = joined_room(&client, &room_id)?;
    let target = EventId::parse(&event_id).map_err(|_| "invalid event id".to_owned())?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    crate::optprobe::state_forget(&client, &room_id, PINNED_KEY);
    bridge.spawn_room_action(async move {
        let result = if pin {
            room.pin_event(&target).await
        } else {
            room.unpin_event(&target).await
        };
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, changed, category) = match result {
            Ok(changed) => (true, changed, ""),
            Err(err) => (false, false, classify_room_error(&err.to_string())),
        };
        enqueue(&events, json!({
            "type": "room_pin_result",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "room_id": room_id,
            "event_id": event_id,
            "pin": pin,
            "ok": ok,
            "changed": changed,
            "category": category,
        }));
    });
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pin_ids(count: usize) -> Vec<OwnedEventId> {
        (1..=count)
            .map(|i| {
                let raw = format!("$c{i:02}:example.org");
                EventId::parse(raw.as_str()).unwrap().to_owned()
            })
            .collect()
    }

    #[test]
    fn unknown_ids_are_an_error_not_an_empty_list() {
        assert_eq!(choose_ids(None, None), Err("unknown".to_owned()));
        assert_eq!(
            choose_ids(Some(pin_ids(2)), None),
            Ok(pin_ids(2)),
            "a store copy answers a local read"
        );
    }

    #[test]
    fn a_remote_probe_beats_a_store_that_lacks_the_pins() {
        let remote = pin_ids(34);
        assert_eq!(
            choose_ids(Some(Vec::new()), Some(Ok(Some(remote.clone())))),
            Ok(remote.clone()),
            "an empty store copy must not hide 34 server pins"
        );
        assert_eq!(
            choose_ids(None, Some(Ok(Some(remote.clone())))),
            Ok(remote),
            "every id crosses uncapped, resolution decides the entries"
        );
        assert_eq!(
            choose_ids(Some(pin_ids(1)), Some(Ok(None))),
            Ok(Vec::new()),
            "the server saying absent is authoritative"
        );
        assert_eq!(
            choose_ids(Some(pin_ids(1)), Some(Err("network".to_owned()))),
            Ok(pin_ids(1)),
            "a failed probe falls back to the store copy"
        );
        assert_eq!(
            choose_ids(None, Some(Err("network".to_owned()))),
            Err("network".to_owned()),
            "a failed probe with no store copy keeps the last list"
        );
    }

    fn event(value: Value) -> TimelineEvent {
        TimelineEvent::from_plaintext(Raw::from_json_string(value.to_string()).unwrap())
    }

    fn message() -> Value {
        json!({
            "type": "m.room.message", "event_id": "$m:example.org",
            "sender": "@alice:example.org", "origin_server_ts": 1000,
            "content": { "msgtype": "m.text", "body": "before" },
        })
    }

    fn edit(id: &str, body: &str, ts: u64) -> Value {
        json!({
            "type": "m.room.message", "event_id": id,
            "sender": "@alice:example.org", "origin_server_ts": ts,
            "content": {
                "msgtype": "m.text", "body": format!("* {body}"),
                "m.new_content": { "msgtype": "m.text", "body": body },
                "m.relates_to": { "rel_type": "m.replace", "event_id": "$m:example.org" },
            },
        })
    }

    fn shown(event: &TimelineEvent, edits: &[Edit]) -> String {
        let room = RoomId::parse("!here:example.org").unwrap();
        describe(&as_edited(&room, event, edits).expect("a message")).1
    }

    #[test]
    fn a_pinned_message_shows_its_latest_valid_edit() {
        let mut forged = edit("$e3:example.org", "forged", 4000);
        forged["sender"] = json!("@mallory:example.org");
        let edits = [
            (event(edit("$e2:example.org", "latest", 3000)), None),
            (event(edit("$e1:example.org", "older", 2000)), None),
            (event(forged), None),
        ];
        assert_eq!(shown(&event(message()), &[]), "before");
        assert_eq!(shown(&event(message()), &edits), "latest");

        let mut bundled = message();
        bundled["unsigned"] = json!({ "m.relations": {
            "m.replace": edit("$e4:example.org", "bundled", 5000) } });
        let bundled = event(bundled);
        let edit = bundled_edit(&bundled).expect("a bundled edit");
        assert_eq!(shown(&bundled, &[edit]), "bundled");
    }

    #[test]
    fn a_pin_rejects_an_explicit_foreign_room_in_a_bundled_edit() {
        let mut edited = edit("$e:example.org", "foreign", 2000);
        edited["room_id"] = json!("!there:example.org");
        let mut bundled = message();
        bundled["unsigned"] = json!({ "m.relations": { "m.replace": edited } });
        let bundled = event(bundled);
        assert_eq!(shown(&bundled, &[bundled_edit(&bundled).unwrap()]), "before");
    }

    #[test]
    fn a_pin_skips_an_unshowable_newest_edit() {
        let mut broken = edit("$new:example.org", "broken", 3000);
        broken["content"]["m.new_content"] = json!({ "body": "broken" });
        let edits = [
            (event(broken), None),
            (event(edit("$old:example.org", "valid", 2000)), None),
        ];
        let original = event(message());
        assert_eq!(shown(&original, &edits), "valid");
        assert_eq!(shown(&original, &edits[..1]), "before");
    }

    #[test]
    fn a_pin_breaks_edit_timestamp_ties_by_event_id() {
        let edits = [
            (event(edit("$z:example.org", "winner", 2000)), None),
            (event(edit("$a:example.org", "loser", 2000)), None),
        ];
        assert_eq!(shown(&event(message()), &edits), "winner");
    }

    #[test]
    fn one_line_collapses_and_bounds() {
        assert_eq!(one_line("hello\nworld"), "hello world");
        assert_eq!(one_line("  spaced   out \t line "), "spaced out line");
        assert_eq!(one_line("a\u{0007}b"), "a b");
        let long = "x".repeat(PREVIEW_MAX_CHARS + 50);
        assert_eq!(one_line(&long).chars().count(), PREVIEW_MAX_CHARS);
    }

    #[test]
    fn one_line_is_char_bounded_not_byte_bounded() {
        let long = "é".repeat(PREVIEW_MAX_CHARS + 10);
        let out = one_line(&long);
        assert_eq!(out.chars().count(), PREVIEW_MAX_CHARS);
    }

    #[test]
    fn describe_maps_a_gallery_to_its_kind_and_caption() {
        let event = |body: &str, second: &str| {
            let raw = serde_json::json!({
                "type": "m.room.message",
                "event_id": "$gal:example.org",
                "sender": "@alice:example.org",
                "origin_server_ts": 1000,
                "content": {
                    "msgtype": "dm.filament.gallery",
                    "body": body,
                    "itemtypes": [
                        { "itemtype": "m.image", "body": "a.png", "filename": "a.png",
                          "url": "mxc://example.org/a" },
                        { "itemtype": second, "body": "b", "filename": "b",
                          "url": "mxc://example.org/b" },
                    ],
                },
            });
            let parsed: AnySyncTimelineEvent =
                serde_json::from_value(raw).expect("deserialize fixture");
            describe(&parsed)
        };
        assert_eq!(
            event("[a.png: mxc://example.org/a]\n[b: mxc://example.org/b]", "m.image"),
            ("image", String::new())
        );
        assert_eq!(event("side by side", "m.file"), ("file", "side by side".to_owned()));
    }

    #[test]
    fn describe_maps_polls_to_their_question() {
        let stable = serde_json::json!({
            "type": "m.poll.start",
            "event_id": "$p1:example.org",
            "sender": "@alice:example.org",
            "origin_server_ts": 1000,
            "content": {
                "m.text": [{ "body": "Lunch?\n1. Pizza\n2. Soup" }],
                "m.poll": {
                    "kind": "m.disclosed",
                    "max_selections": 1,
                    "question": { "m.text": [{ "body": "Lunch?" }] },
                    "answers": [
                        { "m.id": "a", "m.text": [{ "body": "Pizza" }] },
                        { "m.id": "b", "m.text": [{ "body": "Soup" }] },
                    ],
                },
            },
        });
        let parsed: AnySyncTimelineEvent =
            serde_json::from_value(stable).expect("deserialize fixture");
        assert_eq!(describe(&parsed), ("poll", "Lunch?".to_owned()));

        let unstable = serde_json::json!({
            "type": "org.matrix.msc3381.poll.start",
            "event_id": "$p2:example.org",
            "sender": "@alice:example.org",
            "origin_server_ts": 1000,
            "content": {
                "org.matrix.msc1767.text": "Tea or coffee?",
                "org.matrix.msc3381.poll.start": {
                    "kind": "org.matrix.msc3381.poll.disclosed",
                    "max_selections": 1,
                    "question": { "org.matrix.msc1767.text": "Tea or coffee?" },
                    "answers": [
                        { "id": "a", "org.matrix.msc1767.text": "Tea" },
                        { "id": "b", "org.matrix.msc1767.text": "Coffee" },
                    ],
                },
            },
        });
        let parsed: AnySyncTimelineEvent =
            serde_json::from_value(unstable).expect("deserialize fixture");
        assert_eq!(describe(&parsed), ("poll", "Tea or coffee?".to_owned()));
    }

    #[test]
    fn an_event_from_another_room_is_foreign_and_an_absent_room_is_not() {
        let here = RoomId::parse("!here:example.org").unwrap();
        let there = RoomId::parse("!there:example.org").unwrap();
        assert!(from_another_room(Some(&there), &here));
        assert!(!from_another_room(Some(&here), &here));
        assert!(!from_another_room(None, &here));
    }

    #[test]
    fn describe_maps_message_kinds() {
        let raw_text = serde_json::json!({
            "type": "m.room.message",
            "event_id": "$one:example.org",
            "sender": "@alice:example.org",
            "origin_server_ts": 1000,
            "content": { "msgtype": "m.text", "body": "pinned\nnote" },
        });
        let parsed: AnySyncTimelineEvent =
            serde_json::from_value(raw_text).expect("deserialize fixture");
        assert_eq!(describe(&parsed), ("text", "pinned note".to_owned()));

        let raw_image = serde_json::json!({
            "type": "m.room.message",
            "event_id": "$two:example.org",
            "sender": "@alice:example.org",
            "origin_server_ts": 1000,
            "content": {
                "msgtype": "m.image",
                "body": "cat.png",
                "url": "mxc://example.org/abc",
            },
        });
        let parsed: AnySyncTimelineEvent =
            serde_json::from_value(raw_image).expect("deserialize fixture");
        assert_eq!(describe(&parsed), ("image", "cat.png".to_owned()));

        let raw_redacted = serde_json::json!({
            "type": "m.room.message",
            "event_id": "$three:example.org",
            "sender": "@alice:example.org",
            "origin_server_ts": 1000,
            "content": {},
            "unsigned": {
                "redacted_because": {
                    "type": "m.room.redaction",
                    "event_id": "$r:example.org",
                    "sender": "@alice:example.org",
                    "origin_server_ts": 1001,
                    "content": {},
                },
            },
        });
        let parsed: AnySyncTimelineEvent =
            serde_json::from_value(raw_redacted).expect("deserialize fixture");
        assert_eq!(describe(&parsed), ("redacted", String::new()));

        let raw_encrypted = serde_json::json!({
            "type": "m.room.encrypted",
            "event_id": "$four:example.org",
            "sender": "@alice:example.org",
            "origin_server_ts": 1000,
            "content": {
                "algorithm": "m.megolm.v1.aes-sha2",
                "ciphertext": "AwgAEnB",
                "sender_key": "k",
                "device_id": "D",
                "session_id": "s",
            },
        });
        let parsed: AnySyncTimelineEvent =
            serde_json::from_value(raw_encrypted).expect("deserialize fixture");
        assert_eq!(describe(&parsed), ("encrypted", String::new()));
    }
}
