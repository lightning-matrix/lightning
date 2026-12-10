//! Counts the SDK's own `/messages` sends from its tracing span, so the
//! timeline trace can tell a cache-served page from a real network round trip,
//! including an empty or all-duplicate answer.

use std::collections::HashMap;
use std::sync::{Mutex, OnceLock};

use tracing::field::{Field, Visit};
use tracing::span::{Id, Record};
use tracing::Subscriber;
use tracing_subscriber::layer::{Context, Layer};
use tracing_subscriber::registry::LookupSpan;

static MESSAGE_REQUESTS: OnceLock<Mutex<HashMap<String, u64>>> = OnceLock::new();

#[cfg(test)]
pub(crate) static TEST_LOCK: Mutex<()> = Mutex::new(());

fn counts() -> &'static Mutex<HashMap<String, u64>> {
    MESSAGE_REQUESTS.get_or_init(|| Mutex::new(HashMap::new()))
}

fn normalize_room(raw: &str) -> String {
    raw.replace("%21", "!").replace("%3a", ":").replace("%3A", ":")
}

pub(crate) fn room_key(room_id: &str) -> String {
    crate::redact_matrix_id(&normalize_room(room_id))
}

fn room_from_uri(uri: &str) -> Option<String> {
    let path = uri.split(['?', '#']).next()?;
    if !path.ends_with("/messages") {
        return None;
    }
    let after = path.split("/rooms/").nth(1)?;
    let room = after.split('/').next()?;
    (!room.is_empty()).then(|| room_key(room))
}

pub(crate) fn message_requests(room_id: &str) -> u64 {
    counts()
        .lock()
        .ok()
        .and_then(|map| map.get(&room_key(room_id)).copied())
        .unwrap_or(0)
}

pub(crate) fn clear() {
    if let Ok(mut map) = counts().lock() {
        map.clear();
    }
}

#[derive(Default)]
struct UriField {
    uri: Option<String>,
}

impl Visit for UriField {
    fn record_debug(&mut self, field: &Field, value: &dyn std::fmt::Debug) {
        if field.name() == "uri" {
            self.uri = Some(format!("{value:?}"));
        }
    }

    fn record_str(&mut self, field: &Field, value: &str) {
        if field.name() == "uri" {
            self.uri = Some(value.to_owned());
        }
    }
}

#[derive(Clone, Copy, Default)]
pub(crate) struct HttpTraceLayer;

impl<S> Layer<S> for HttpTraceLayer
where
    S: Subscriber + for<'a> LookupSpan<'a>,
{
    fn on_record(&self, _id: &Id, values: &Record<'_>, _ctx: Context<'_, S>) {
        let mut uri = UriField::default();
        values.record(&mut uri);
        let Some(uri) = uri.uri else { return };
        let Some(room) = room_from_uri(&uri) else { return };
        if let Ok(mut map) = counts().lock() {
            *map.entry(room).or_default() += 1;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_room_messages_sends_are_counted_and_ids_are_hashed() {
        use tracing_subscriber::layer::SubscriberExt;
        let _guard = TEST_LOCK.lock().unwrap_or_else(|p| p.into_inner());
        clear();
        let room = "!room:localhost";
        let subscriber = tracing_subscriber::registry().with(HttpTraceLayer);
        tracing::subscriber::with_default(subscriber, || {
            let span = tracing::info_span!("send", uri = tracing::field::Empty);
            let _enter = span.enter();
            span.record("uri", "https://hs/_matrix/client/v3/rooms/%21room:localhost/messages?from=p1");
            span.record("uri", "https://hs/_matrix/client/v3/rooms/%21room:localhost/sync");
        });
        assert_eq!(message_requests(room), 1);
        clear();
    }
}
