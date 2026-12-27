//! "Show hidden events": the reactions, edits and removals that the SDK folds
//! into their targets, read from the loaded events. They never become timeline
//! items, so they cannot count as unread or notify.

use std::collections::{HashMap, VecDeque};
use std::sync::Arc;

use matrix_sdk::ruma::{EventId, UserId};
use serde_json::{json, Value};

use crate::rooms::{joined_room, require_client};
use crate::{enqueue_terminal_routed, opoutcome, RustClient};

const WALK_LIMIT: usize = 2_000;
const LINE_LIMIT: usize = 400;
/// Older events a line may stand under; C++ takes the first that has a row.
const ANCHORS: usize = 12;
/// Targets outside the walk that are looked up in the event cache store.
const LOOKUP_LIMIT: usize = 100;

#[derive(Debug, Clone, PartialEq, Eq)]
struct Target {
    kind: String,
    sender: String,
    threaded: bool,
    parent: Option<String>,
}

fn text<'a>(event: &'a Value, key: &str) -> &'a str {
    event[key].as_str().unwrap_or_default()
}

fn relation(event: &Value) -> (&str, &str) {
    let relation = &event["content"]["m.relates_to"];
    (text(relation, "rel_type"), text(relation, "event_id"))
}

fn as_target(event: &Value) -> Target {
    Target {
        kind: text(event, "type").to_owned(),
        sender: text(event, "sender").to_owned(),
        threaded: relation(event).0 == "m.thread",
        parent: hidden(event).map(|(_, parent)| parent.to_owned()),
    }
}

/// The hidden line an event stands for, with the event it acts on.
fn hidden(event: &Value) -> Option<(&'static str, &str)> {
    if event.get("state_key").is_some() || !event["unsigned"]["redacted_because"].is_null() {
        return None;
    }
    let (kind, target) = match (text(event, "type"), relation(event)) {
        ("m.room.redaction", _) => {
            let old = text(event, "redacts");
            ("removal", if old.is_empty() { text(&event["content"], "redacts") } else { old })
        }
        ("m.reaction", ("m.annotation", target))
            if event["content"]["m.relates_to"]["key"].is_string() => ("reaction", target),
        // Still unreadable, so it has a row of its own.
        ("m.room.encrypted", _) => return None,
        (_, ("m.replace", target)) if event["content"]["m.new_content"].is_object() =>
            ("edit", target),
        _ => return None,
    };
    (!target.is_empty()).then_some((kind, target))
}

/// Events that are neither a line nor something a line can stand under.
fn passed_over(event: &Value) -> bool {
    matches!(
        text(event, "type"),
        "m.reaction" | "m.room.redaction" | "org.matrix.msc3401.call.member"
            | "org.matrix.msc4143.rtc.member" | "m.call.member" | "m.rtc.member"
            | "m.poll.response" | "m.poll.end" | "org.matrix.msc3381.poll.response"
            | "org.matrix.msc3381.poll.end"
    ) || relation(event).0 == "m.thread"
}

/// The targets that are not among `events`, those of the newest lines first.
fn missing_targets(events: &[Value]) -> Vec<String> {
    let known: std::collections::HashSet<&str> =
        events.iter().map(|event| text(event, "event_id")).collect();
    let mut out: Vec<String> = Vec::new();
    for event in events.iter().rev() {
        if let Some((_, target)) = hidden(event) {
            if !known.contains(target) && !out.iter().any(|id| id == target) {
                out.push(target.to_owned());
                if out.len() == LOOKUP_LIMIT {
                    break;
                }
            }
        }
    }
    out
}

fn main_target<'a>(mut id: &'a str, targets: &'a HashMap<String, Target>) -> Option<&'a str> {
    for _ in 0..ANCHORS {
        let target = targets.get(id)?;
        if target.threaded {
            return None;
        }
        match target.parent.as_deref() {
            Some(parent) => id = parent,
            None => return Some(id),
        }
    }
    None
}

fn lines(
    events: &[Value],
    looked_up: &HashMap<String, Target>,
    ignored: impl Fn(&str) -> bool,
) -> Vec<Value> {
    let mut targets = looked_up.clone();
    for event in events {
        targets.insert(text(event, "event_id").to_owned(), as_target(event));
    }
    let mut anchors: VecDeque<&str> = VecDeque::new();
    let mut out: VecDeque<Value> = VecDeque::new();
    for event in events {
        let id = text(event, "event_id");
        let Some((kind, target_id)) = hidden(event) else {
            if !id.is_empty() && !passed_over(event) {
                anchors.push_front(id);
                anchors.truncate(ANCHORS);
            }
            continue;
        };
        let sender = text(event, "sender");
        let target = targets.get(target_id);
        let anchor_target = match target {
            Some(target) => {
                if kind == "edit" && (target.sender != sender || target.kind != text(event, "type")) {
                    continue;
                }
                let Some(main) = main_target(target_id, &targets) else { continue };
                main
            }
            None if kind == "removal" => target_id,
            None => continue,
        };
        if relation(event).0 == "m.thread" || id.is_empty() || ignored(sender) {
            continue;
        }
        let key = if kind == "reaction" {
            let key = crate::bound_reaction_event_key(text(&event["content"]["m.relates_to"], "key"));
            if key.is_empty() {
                continue;
            }
            key
        } else {
            String::new()
        };
        out.push_back(json!({
            "event_id": id,
            "kind": kind,
            "sender": sender,
            "ts": event["origin_server_ts"].as_u64().unwrap_or(0),
            "key": key,
            "target_id": anchor_target,
            "target_type": target.map(|target| target.kind.as_str()).unwrap_or_default(),
            "after": anchors.iter().collect::<Vec<_>>(),
        }));
        if out.len() > LINE_LIMIT {
            out.pop_front();
        }
    }
    out.into()
}

pub(crate) fn hidden_events(
    bridge: &RustClient,
    room_id: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room = joined_room(&client, &room_id)?;
    let own = client.user_id().map(ToOwned::to_owned);
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let action = async move {
        let mut events: Vec<Value> = Vec::new();
        let mut looked_up = HashMap::new();
        let mut ok = false;
        if let Ok((cache, _drop_handles)) = crate::sdk_room_cache(&room).await {
            ok = cache
                .rfind_map_event_in_memory_by(|event| {
                    if events.len() == WALK_LIMIT {
                        return Some(());
                    }
                    if let Ok(value) = serde_json::from_str(event.raw().json().get()) {
                        events.push(value);
                    }
                    None
                })
                .await
                .is_ok();
            events.reverse();
            for id in missing_targets(&events) {
                let Ok(event_id) = EventId::parse(&id) else { continue };
                if let Ok(Some(event)) = cache.find_event(&event_id).await {
                    if let Ok(value) = serde_json::from_str::<Value>(event.raw().json().get()) {
                        looked_up.insert(id, as_target(&value));
                    }
                }
            }
        }
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let rows = lines(&events, &looked_up, |sender| {
            match (own.as_deref(), <&UserId>::try_from(sender)) {
                (Some(own), Ok(sender)) => crate::previewbackfill::is_ignored(own, sender),
                _ => false,
            }
        });
        enqueue_terminal_routed(&terminal, None, None, json!({
            "type": "room_hidden_events",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "room_id": room_id,
            "ok": ok,
            "events": rows,
        }));
    };
    if !bridge.spawn_correlated_action_emitting(opoutcome::Family::Rooms, op_id, action) {
        return Err("the operation queue is busy".to_owned());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn event(id: &str, kind: &str, sender: &str, content: Value) -> Value {
        json!({ "event_id": id, "type": kind, "sender": sender,
                "origin_server_ts": 5, "content": content })
    }
    fn message(id: &str) -> Value {
        event(id, "m.room.message", "@ann:hs", json!({ "msgtype": "m.text", "body": "secret" }))
    }
    fn in_thread(id: &str) -> Value {
        event(id, "m.room.message", "@ann:hs", json!({ "msgtype": "m.text", "body": "secret",
            "m.relates_to": { "rel_type": "m.thread", "event_id": "$1" } }))
    }
    fn reaction(id: &str, target: &str) -> Value {
        event(id, "m.reaction", "@ben:hs", json!({
            "m.relates_to": { "rel_type": "m.annotation", "event_id": target, "key": "👍" } }))
    }
    fn edit(id: &str, sender: &str, target: &str) -> Value {
        event(id, "m.room.message", sender, json!({ "msgtype": "m.text", "body": "* secret",
            "m.new_content": { "msgtype": "m.text", "body": "secret" },
            "m.relates_to": { "rel_type": "m.replace", "event_id": target } }))
    }
    fn removal(id: &str, target: &str) -> Value {
        let mut out = event(id, "m.room.redaction", "@mod:hs", json!({}));
        out["redacts"] = json!(target);
        out
    }
    fn short(rows: &[Value]) -> Vec<(String, String, Vec<String>)> {
        rows.iter()
            .map(|row| (
                text(row, "event_id").to_owned(),
                text(row, "kind").to_owned(),
                row["after"].as_array().unwrap().iter()
                    .map(|id| id.as_str().unwrap().to_owned()).collect(),
            ))
            .collect()
    }
    fn line(id: &str, kind: &str, after: &[&str]) -> (String, String, Vec<String>) {
        (id.to_owned(), kind.to_owned(), after.iter().map(|id| id.to_string()).collect())
    }

    #[test]
    fn each_folded_event_is_one_line_under_the_event_before_it() {
        let events = [message("$1"), reaction("$r", "$1"), message("$2"),
                      edit("$e", "@ann:hs", "$1"), removal("$x", "$2")];
        let rows = lines(&events, &HashMap::new(), |_| false);
        assert_eq!(short(&rows), [
            line("$r", "reaction", &["$1"]),
            line("$e", "edit", &["$2", "$1"]),
            line("$x", "removal", &["$2", "$1"]),
        ]);
        assert_eq!(rows[0]["key"], "👍");
        assert_eq!(rows[2]["target_type"], "m.room.message");
        assert!(!json!(rows).to_string().contains("secret"), "no message text leaves here");
    }

    #[test]
    fn nothing_inside_a_thread_becomes_a_line_or_an_anchor() {
        let events = [message("$1"), in_thread("$t"), reaction("$r", "$t"),
                      edit("$e", "@ann:hs", "$t"), removal("$x", "$t"),
                      removal("$xr", "$r"), removal("$xe", "$e"),
                      reaction("$ok", "$1")];
        let rows = lines(&events, &HashMap::new(), |_| false);
        assert_eq!(short(&rows), [line("$ok", "reaction", &["$1"])]);
    }

    #[test]
    fn an_unknown_target_is_looked_up_or_left_out() {
        let events = [message("$1"), reaction("$r", "$old"), reaction("$s", "$gone"),
                      removal("$x", "$gone")];
        assert_eq!(missing_targets(&events), ["$gone", "$old"]);
        let known = HashMap::from([("$old".to_owned(), as_target(&message("$old")))]);
        let rows = lines(&events, &known, |_| false);
        assert_eq!(short(&rows), [
            line("$r", "reaction", &["$1"]),
            line("$x", "removal", &["$1"]),
        ]);
        let threaded = HashMap::from([("$old".to_owned(), as_target(&in_thread("$old")))]);
        assert_eq!(lines(&events, &threaded, |_| false).len(), 1);
    }

    #[test]
    fn forged_edits_removed_reactions_and_ignored_people_have_no_line() {
        let mut gone = reaction("$r", "$1");
        gone["unsigned"] = json!({ "redacted_because": { "type": "m.room.redaction" } });
        let events = [message("$1"), edit("$e", "@eve:hs", "$1"), gone, reaction("$b", "$1")];
        assert!(lines(&events, &HashMap::new(), |sender| sender == "@ben:hs").is_empty());
    }

    #[test]
    fn a_busy_room_keeps_the_newest_lines() {
        let mut events = vec![message("$1")];
        events.extend((0..LINE_LIMIT + 5).map(|i| reaction(&format!("$r{i}"), "$1")));
        let rows = lines(&events, &HashMap::new(), |_| false);
        assert_eq!(rows.len(), LINE_LIMIT);
        assert_eq!(text(&rows[0], "event_id"), "$r5");
    }
}
