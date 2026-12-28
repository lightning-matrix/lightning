//! Local addition, not upstream: the redaction of an edit gives the edited
//! event back to the timelines, and a redacted event keeps the relation it had.

use matrix_sdk_base::{apply_redaction, event_cache::Event, linked_chunk::Position};
use ruma::{
    EventId,
    events::{AnySyncTimelineEvent, room::redaction::SyncRoomRedactionEvent},
    room_version_rules::RedactionRules,
    serde::Raw,
};
use serde_json::{Value, json};

use super::caches::event_linked_chunk::EventLinkedChunk;

/// The `unsigned` field of a redacted event that holds the `rel_type` and
/// `event_id` its content had, for a redaction this cache applied itself.
pub const REDACTED_RELATION: &str = "org.lightning_matrix.redacted_relation";

fn relation(event: &Raw<AnySyncTimelineEvent>) -> Option<Value> {
    let content = event.get_field::<Value>("content").ok()??;
    let relation = content.get("m.relates_to")?;
    Some(json!({
        "rel_type": relation.get("rel_type")?.as_str()?,
        "event_id": relation.get("event_id")?.as_str()?,
    }))
}

/// [`apply_redaction`], keeping the event's relation in its `unsigned`.
pub(super) fn redact_keeping_relation(
    event: &Raw<AnySyncTimelineEvent>,
    redaction: &Raw<SyncRoomRedactionEvent>,
    rules: &RedactionRules,
) -> Option<Raw<AnySyncTimelineEvent>> {
    let redacted = apply_redaction(event, redaction, rules)?;
    Some(with_relation(&redacted, relation(event)).unwrap_or(redacted))
}

fn with_relation(
    redacted: &Raw<AnySyncTimelineEvent>,
    relation: Option<Value>,
) -> Option<Raw<AnySyncTimelineEvent>> {
    let relation = relation?;
    let mut json = redacted.deserialize_as::<Value>().ok()?;
    json.get_mut("unsigned")?.as_object_mut()?.insert(REDACTED_RELATION.to_owned(), relation);
    Some(Raw::new(&json).ok()?.cast_unchecked())
}

/// `event` without its bundled edit, if that edit is `edit_id`.
fn without_bundled_edit(
    event: &Raw<AnySyncTimelineEvent>,
    edit_id: &EventId,
) -> Option<Raw<AnySyncTimelineEvent>> {
    // Runs over every loaded event, so parse only those that name the edit.
    if !event.json().get().contains(edit_id.as_str()) {
        return None;
    }

    let mut json = event.deserialize_as::<Value>().ok()?;
    let relations = json.get_mut("unsigned")?.get_mut("m.relations")?.as_object_mut()?;
    if relations.get("m.replace")?.get("event_id")?.as_str()? != edit_id.as_str() {
        return None;
    }
    relations.remove("m.replace");
    Some(Raw::new(&json).ok()?.cast_unchecked())
}

/// The loaded event that loses `edit_id` when that is redacted: the one `edit`
/// replaces, or the one that bundles it. It comes without the bundled edit.
///
/// `edit` is the edit before its redaction, if known. Replacing the returned
/// event makes a timeline build its item again; matrix-sdk-ui alone leaves the
/// edited content there once the last edit is gone.
pub(super) fn event_losing_edit(
    chunk: &EventLinkedChunk,
    edit_id: &EventId,
    edit: Option<&Event>,
) -> Option<(Position, Event)> {
    let relation = edit
        .and_then(|edit| relation(edit.raw()))
        .filter(|relation| relation["rel_type"] == "m.replace");
    let edited_id = relation.as_ref().and_then(|relation| relation["event_id"].as_str());

    chunk.revents().find_map(|(position, event)| {
        let stripped = without_bundled_edit(event.raw(), edit_id);
        let is_edited = edited_id.is_some() && event.event_id().map(|id| id.as_str()) == edited_id;
        if stripped.is_none() && !is_edited {
            return None;
        }

        let mut event = event.clone();
        if let Some(stripped) = stripped {
            event.replace_raw(stripped.cast_unchecked());
        }
        Some((position, event))
    })
}

/// Whether `event_id` is loaded in `chunk`, by itself or as a bundled edit.
pub(super) fn is_loaded(chunk: &EventLinkedChunk, event_id: &EventId) -> bool {
    chunk.revents().any(|(_, event)| {
        event.event_id() == Some(event_id) || without_bundled_edit(event.raw(), event_id).is_some()
    })
}
