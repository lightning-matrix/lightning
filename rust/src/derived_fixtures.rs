use std::sync::OnceLock;

use serde::Deserialize;
use serde_json::Value;

pub(crate) const ROOM: &str = "!history:localhost";
pub(crate) const OTHER_ROOM: &str = "!other:localhost";
pub(crate) const ORIGINAL: &str = "$original";
pub(crate) const SPEC_VERSION: &str = "Matrix Client-Server API v1.11";
const CORPUS_VERSION: u32 = 1;

#[derive(Clone, Copy, PartialEq)]
pub(crate) enum Projection {
    Search,
    Media,
    Export,
    Preview,
}

#[derive(Clone, Deserialize)]
pub(crate) struct Scenario {
    pub name: String,
    pub spec: String,
    pub original: Option<Value>,
    pub original_encrypted: bool,
    pub edits: Vec<Value>,
    pub before_redaction: Option<Value>,
    pub expected: Option<Value>,
    /// Whether this event pair can be delivered to a real SDK timeline.
    pub timeline: bool,
    /// The room-list/notification preview text, absent when no preview applies.
    pub notification: Option<String>,
    /// The original arrives encrypted and is first shown as undecryptable.
    #[serde(default)]
    pub delayed_key: bool,
    /// The timeline's arrival-order result, when it differs from the spec result.
    #[serde(default)]
    pub timeline_expected: Option<TimelineExpect>,
}

#[derive(Clone, Deserialize)]
pub(crate) struct TimelineExpect {
    pub body: String,
    pub edited: bool,
}

#[derive(Clone, Deserialize)]
pub(crate) struct PageRange {
    pub from_ms: u64,
    pub to_ms: u64,
}

#[derive(Clone, Deserialize)]
pub(crate) struct FixturePage {
    pub end: Option<String>,
    pub events: Vec<Value>,
}

#[derive(Clone, Deserialize)]
pub(crate) struct PaginationExpect {
    pub pager: String,
    pub export_stop: String,
    pub export_rows: Vec<String>,
    pub media_rows: Vec<String>,
}

#[derive(Clone, Deserialize)]
pub(crate) struct PaginationCase {
    pub name: String,
    pub spec: String,
    pub range: Option<PageRange>,
    pub pages: Vec<FixturePage>,
    pub expected: PaginationExpect,
}

#[derive(Deserialize)]
struct Corpus {
    version: u32,
    spec_version: String,
    scenarios: Vec<Scenario>,
    #[serde(default)]
    pagination: Vec<PaginationCase>,
}

/// The one versioned corpus every projection test reads. Behaviour is asserted
/// through each projection's own entry point; nothing here names an
/// implementation function.
fn corpus() -> &'static Corpus {
    static CORPUS: OnceLock<Corpus> = OnceLock::new();
    CORPUS.get_or_init(|| {
        let corpus: Corpus = serde_json::from_str(include_str!(
            "../../tests/data/derived-events-v1.json"
        ))
        .expect("the shared derived-event corpus parses");
        assert_eq!(corpus.version, CORPUS_VERSION, "unexpected corpus version");
        assert_eq!(corpus.spec_version, SPEC_VERSION, "the pinned spec moved");
        corpus
    })
}

pub(crate) fn scenarios() -> &'static [Scenario] {
    &corpus().scenarios
}

pub(crate) fn pagination() -> &'static [PaginationCase] {
    &corpus().pagination
}

impl Scenario {
    /// Newest first, as a backward walk meets them: edits, then the original.
    pub fn history<'a>(&'a self, room: &'a str) -> impl Iterator<Item = (&'a Value, bool)> + 'a {
        let encrypted = self.original_encrypted;
        self.edits.iter().map(|e| (e, false))
            .chain(self.original.iter().map(move |e| (e, encrypted)))
            .filter(move |(e, _)| e["room_id"] == room)
    }

    /// The replacement whose content the projection shows, if any.
    pub fn selected_edit(&self) -> Option<&str> {
        let original = self.original.as_ref()?;
        let expected = self.expected.as_ref()?;
        if original["content"] == *expected {
            return None;
        }
        self.edits.iter()
            .find(|e| e["room_id"] == ROOM && e["content"]["m.new_content"] == *expected)
            .and_then(|e| e["event_id"].as_str())
    }

    /// What the projection should show for the original; `None` when it has no row.
    pub fn content_for(&self, projection: Projection) -> Option<&Value> {
        // Scope, not divergence: search and media history never list state events, and search only messages.
        if let Some(original) = &self.original {
            if matches!(projection, Projection::Search | Projection::Media)
                && original.get("state_key").is_some()
            {
                return None;
            }
            if projection == Projection::Search && original["type"] == "m.sticker" {
                return None;
            }
        }
        self.expected.as_ref()
    }

    pub fn original_redacted(&self) -> bool {
        self.original
            .as_ref()
            .is_some_and(|o| o.pointer("/unsigned/redacted_because").is_some())
    }

    pub fn original_state(&self) -> bool {
        self.original.as_ref().is_some_and(|o| o.get("state_key").is_some())
    }
}

fn synthetic(value: &Value, name: &str) {
    match value {
        Value::String(s) if s.contains("://") => {
            assert!(
                s.starts_with("https://fixture.invalid/")
                    || s.starts_with("mxc://localhost/")
                    || s.starts_with("* https://fixture.invalid/"),
                "{name}: {s} is not synthetic"
            );
        }
        Value::String(s) if s.contains(':') && !s.starts_with('$') => {
            let local = s.rsplit_once(':').map(|(_, host)| host).unwrap_or("");
            assert!(
                local == "localhost" || !s.contains('@'),
                "{name}: {s} is not synthetic"
            );
        }
        Value::Array(items) => items.iter().for_each(|v| synthetic(v, name)),
        Value::Object(fields) => fields.values().for_each(|v| synthetic(v, name)),
        _ => {}
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_corpus_is_versioned_cites_the_pinned_spec_and_uses_no_real_data() {
        assert!(!scenarios().is_empty());
        for case in scenarios() {
            assert!(!case.name.is_empty());
            assert!(case.spec.contains("v1.11"), "{}: {}", case.name, case.spec);
            for (event, _) in case.history(ROOM) {
                synthetic(event, &case.name);
            }
            for event in case.history(OTHER_ROOM).map(|(e, _)| e) {
                synthetic(event, &case.name);
            }
            if let Some(before) = &case.before_redaction {
                synthetic(before, &case.name);
            }
        }
    }

    #[test]
    fn exactly_one_delayed_key_case_requires_its_original_encrypted() {
        let cases: Vec<&Scenario> = scenarios().iter().filter(|case| case.delayed_key).collect();
        assert_eq!(cases.len(), 1);
        assert!(cases[0].original_encrypted);
        assert!(cases[0].edits.is_empty());
    }

    #[test]
    fn the_pagination_fixtures_are_spec_cited_and_synthetic() {
        assert!(!pagination().is_empty());
        for case in pagination() {
            assert!(!case.name.is_empty());
            assert!(case.spec.contains("v1.11"), "{}: {}", case.name, case.spec);
            assert!(!case.pages.is_empty(), "{}", case.name);
            assert!(
                matches!(case.expected.pager.as_str(), "more" | "end" | "stalled"),
                "{}: {}",
                case.name,
                case.expected.pager
            );
            for page in &case.pages {
                for event in &page.events {
                    synthetic(event, &case.name);
                }
            }
        }
    }

    #[test]
    fn the_corpus_names_every_scenario_once() {
        let mut names: Vec<&str> = scenarios().iter().map(|c| c.name.as_str()).collect();
        names.sort_unstable();
        let before = names.len();
        names.dedup();
        assert_eq!(before, names.len(), "duplicate scenario name");
    }

    #[test]
    fn a_redacted_original_reports_redacted_and_a_state_original_reports_state() {
        let redacted = scenarios()
            .iter()
            .find(|c| c.name == "redacted original")
            .unwrap();
        assert!(redacted.original_redacted());
        assert_eq!(redacted.expected, None);
        let state = scenarios()
            .iter()
            .find(|c| c.name == "state event with a message type")
            .unwrap();
        assert!(state.original_state());
        assert_eq!(state.content_for(Projection::Search), None);
    }

    #[test]
    fn the_message_edit_scenarios_are_also_json() {
        let value = scenarios()
            .iter()
            .find(|c| c.name == "valid owner edit")
            .unwrap();
        assert_eq!(value.selected_edit(), Some("$edit"));
        assert_eq!(value.history(ROOM).count(), 2);
        assert_eq!(
            value.expected.as_ref().unwrap()["body"],
            "https://fixture.invalid/updated"
        );
    }
}
