//! Named version checkpoints for one document root.
//!
//! The registry is scoped to the single root its sink was opened for, so a
//! foreign-root reference can never resolve here. Provenance is the SDK
//! event's authenticated sender and server timestamp; heads are validated
//! against the library before storage and re-resolved on every read, so
//! viewing a version never mutates the current document.

use std::collections::{HashMap, HashSet};

use automerge::ChangeHash;
use matrix_sdk::ruma::{EventId, UserId};

/// Engineering cap on stored checkpoints per document.
pub const MAX_VERSIONS: usize = 512;
pub const MAX_LABEL_CHARS: usize = 80;
pub const MAX_HEADS: usize = 256;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum VersionRefusal {
    Malformed,
    LimitExceeded,
    UnknownVersion,
    UnknownHead,
    Unavailable,
}

impl VersionRefusal {
    pub const fn label(self) -> &'static str {
        match self {
            Self::Malformed => "malformed",
            Self::LimitExceeded => "limit_exceeded",
            Self::UnknownVersion => "unknown_version",
            Self::UnknownHead => "unknown_head",
            Self::Unavailable => "unavailable",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SaveOutcome {
    Saved,
    Duplicate,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct NamedVersion {
    pub event_id: String,
    pub label: String,
    pub sender: String,
    pub origin_server_ts_ms: Option<i64>,
    pub heads: Vec<ChangeHash>,
}

/// Bounded per-root checkpoint store. `validate` proves every named head
/// resolves in this document before anything is stored.
#[derive(Default)]
pub struct VersionRegistry {
    versions: Vec<NamedVersion>,
    index: HashMap<String, usize>,
}

impl VersionRegistry {
    pub fn save(
        &mut self,
        event_id: &str,
        label: &str,
        sender: &str,
        origin_server_ts_ms: Option<i64>,
        heads: &[ChangeHash],
        validate: &dyn Fn(&[ChangeHash]) -> Result<(), VersionRefusal>,
    ) -> Result<SaveOutcome, VersionRefusal> {
        if EventId::parse(event_id).is_err() || UserId::parse(sender).is_err() {
            return Err(VersionRefusal::Malformed);
        }
        let label_chars = label.chars().count();
        if label_chars == 0 || label_chars > MAX_LABEL_CHARS {
            return Err(VersionRefusal::Malformed);
        }
        if heads.is_empty() || heads.len() > MAX_HEADS {
            return Err(VersionRefusal::Malformed);
        }
        if self.index.contains_key(event_id) {
            return Ok(SaveOutcome::Duplicate);
        }
        if self.versions.len() >= MAX_VERSIONS {
            return Err(VersionRefusal::LimitExceeded);
        }
        let mut seen = HashSet::with_capacity(heads.len());
        let mut unique = Vec::with_capacity(heads.len());
        for head in heads {
            if seen.insert(*head) {
                unique.push(*head);
            }
        }
        validate(&unique)?;
        self.index.insert(event_id.to_owned(), self.versions.len());
        self.versions.push(NamedVersion {
            event_id: event_id.to_owned(),
            label: label.to_owned(),
            sender: sender.to_owned(),
            origin_server_ts_ms,
            heads: unique,
        });
        Ok(SaveOutcome::Saved)
    }

    pub fn get(&self, event_id: &str) -> Option<&NamedVersion> {
        self.index.get(event_id).map(|&at| &self.versions[at])
    }

    pub fn list(&self) -> &[NamedVersion] {
        &self.versions
    }

    pub fn len(&self) -> usize {
        self.versions.len()
    }

    pub fn is_empty(&self) -> bool {
        self.versions.is_empty()
    }

    pub fn clear(&mut self) {
        self.versions.clear();
        self.index.clear();
    }

    /// Exact historical text for stored heads; a missing version is an
    /// explicit refusal, never the current text.
    pub fn resolve_text(
        &self,
        event_id: &str,
        text_at: &mut dyn FnMut(&[ChangeHash]) -> Result<String, VersionRefusal>,
    ) -> Result<String, VersionRefusal> {
        let version = self.get(event_id).ok_or(VersionRefusal::UnknownVersion)?;
        text_at(&version.heads)
    }
}

#[cfg(test)]
mod tests {
    use std::str::FromStr;

    use automerge::{transaction::Transactable, ActorId, AutoCommit, ObjType, ROOT};

    use super::*;
    use crate::document::engine::DocumentEngine;

    const ALICE: &str = "@alice:localhost";
    const BOB: &str = "@bob:localhost";
    const VERSION_ID: &str = "$version:localhost";

    fn actor(hex: &str) -> ActorId {
        ActorId::from_str(hex).expect("hex actor")
    }

    fn init_bytes(creator: &ActorId) -> Vec<u8> {
        let mut doc = AutoCommit::new().with_actor(creator.clone());
        doc.put_object(ROOT, "text", ObjType::Text).unwrap();
        let hash = doc.commit().expect("init change");
        doc.get_change_by_hash(&hash)
            .expect("init bytes")
            .raw_bytes()
            .to_vec()
    }

    fn engine_with_text() -> (DocumentEngine, Vec<ChangeHash>) {
        let creator = actor("aa");
        let local = actor("bb");
        let init = init_bytes(&creator);
        let mut engine = DocumentEngine::open(&init, &creator, local).unwrap();
        engine.splice_utf16(0, 0, "hello ").unwrap().unwrap();
        let second = engine.splice_utf16(6, 0, "world").unwrap().unwrap();
        (engine, second.heads)
    }

    fn validate_against(
        engine: &DocumentEngine,
    ) -> impl Fn(&[ChangeHash]) -> Result<(), VersionRefusal> + '_ {
        move |heads| {
            engine
                .text_at(heads)
                .map(|_| ())
                .map_err(|_| VersionRefusal::UnknownHead)
        }
    }

    #[test]
    fn concurrent_heads_resolve_exact_text_and_keep_current() {
        let creator = actor("aa");
        let init = init_bytes(&creator);
        let mut left = DocumentEngine::open(&init, &creator, actor("bb")).unwrap();
        let left_change = left.splice_utf16(0, 0, "left ").unwrap().unwrap();
        let mut right = DocumentEngine::open(&init, &creator, actor("cc")).unwrap();
        let right_change = right.splice_utf16(0, 0, "right").unwrap().unwrap();

        let mut engine = DocumentEngine::open(&init, &creator, actor("dd")).unwrap();
        assert!(matches!(
            engine.ingest(&left_change.bytes, &actor("bb")),
            crate::document::engine::IngestOutcome::Applied { .. }
        ));
        let left_heads = engine.heads().unwrap();
        let mut registry = VersionRegistry::default();
        assert_eq!(
            registry
                .save(
                    VERSION_ID,
                    "Left only",
                    ALICE,
                    Some(1_700_000_000_000),
                    &left_heads,
                    &validate_against(&engine),
                )
                .unwrap(),
            SaveOutcome::Saved
        );
        assert!(matches!(
            engine.ingest(&right_change.bytes, &actor("cc")),
            crate::document::engine::IngestOutcome::Applied { .. }
        ));
        let both_heads = engine.heads().unwrap();
        assert_eq!(both_heads.len(), 2);
        assert_eq!(
            registry
                .save(
                    "$both:localhost",
                    "Both",
                    BOB,
                    Some(1_700_000_001_000),
                    &both_heads,
                    &validate_against(&engine),
                )
                .unwrap(),
            SaveOutcome::Saved
        );

        let mut text_at = |heads: &[ChangeHash]| {
            engine
                .text_at(heads)
                .map_err(|_| VersionRefusal::UnknownHead)
        };
        assert_eq!(
            registry.resolve_text(VERSION_ID, &mut text_at).unwrap(),
            "left "
        );
        let both_text = registry.resolve_text("$both:localhost", &mut text_at).unwrap();
        let mut sorted: Vec<char> = both_text.chars().collect();
        sorted.sort_unstable();
        let mut expected: Vec<char> = "left right".chars().collect();
        expected.sort_unstable();
        assert_eq!(sorted, expected, "{both_text}");
        assert_eq!(engine.heads().unwrap(), both_heads);
        assert_eq!(engine.current_text().unwrap(), both_text);
        let stored = registry.get("$both:localhost").unwrap();
        assert_eq!(stored.sender, BOB);
        assert_eq!(stored.origin_server_ts_ms, Some(1_700_000_001_000));
        assert_eq!(stored.heads, both_heads);
        let _ = (&left_change.hash, &right_change.hash);
    }

    #[test]
    fn duplicate_event_id_is_a_noop_and_first_wins() {
        let (engine, heads) = engine_with_text();
        let mut registry = VersionRegistry::default();
        let validate = validate_against(&engine);
        assert_eq!(
            registry
                .save(VERSION_ID, "First", ALICE, None, &heads, &validate)
                .unwrap(),
            SaveOutcome::Saved
        );
        assert_eq!(
            registry
                .save(VERSION_ID, "Second", BOB, None, &heads, &validate)
                .unwrap(),
            SaveOutcome::Duplicate
        );
        assert_eq!(registry.len(), 1);
        assert_eq!(registry.get(VERSION_ID).unwrap().label, "First");
        assert_eq!(registry.get(VERSION_ID).unwrap().sender, ALICE);
    }

    #[test]
    fn unknown_head_is_refused_and_not_stored() {
        let (engine, _heads) = engine_with_text();
        let unknown =
            ChangeHash::from_str(&"00".repeat(32)).unwrap();
        let mut registry = VersionRegistry::default();
        assert_eq!(
            registry.save(
                VERSION_ID,
                "Missing",
                ALICE,
                None,
                &[unknown],
                &validate_against(&engine),
            ),
            Err(VersionRefusal::UnknownHead)
        );
        assert!(registry.is_empty());
        assert_eq!(
            registry.resolve_text(VERSION_ID, &mut |_| Ok(String::new())),
            Err(VersionRefusal::UnknownVersion)
        );
    }

    #[test]
    fn malformed_and_oversized_inputs_are_refused() {
        let (engine, heads) = engine_with_text();
        let validate = validate_against(&engine);
        let mut registry = VersionRegistry::default();
        assert_eq!(
            registry.save("no-dollar", "L", ALICE, None, &heads, &validate),
            Err(VersionRefusal::Malformed)
        );
        assert_eq!(
            registry.save(VERSION_ID, "L", "not-a-user", None, &heads, &validate),
            Err(VersionRefusal::Malformed)
        );
        assert_eq!(
            registry.save(VERSION_ID, "", ALICE, None, &heads, &validate),
            Err(VersionRefusal::Malformed)
        );
        assert_eq!(
            registry.save(
                VERSION_ID,
                &"x".repeat(MAX_LABEL_CHARS + 1),
                ALICE,
                None,
                &heads,
                &validate
            ),
            Err(VersionRefusal::Malformed)
        );
        assert_eq!(
            registry.save(VERSION_ID, "L", ALICE, None, &[], &validate),
            Err(VersionRefusal::Malformed)
        );
        let many: Vec<ChangeHash> = heads.iter().cycle().take(MAX_HEADS + 1).copied().collect();
        assert_eq!(
            registry.save(VERSION_ID, "L", ALICE, None, &many, &validate),
            Err(VersionRefusal::Malformed)
        );
        assert!(registry.is_empty());
    }

    #[test]
    fn cap_refuses_further_versions_but_keeps_existing() {
        let (engine, heads) = engine_with_text();
        let validate = validate_against(&engine);
        let mut registry = VersionRegistry::default();
        for n in 0..MAX_VERSIONS {
            assert_eq!(
                registry
                    .save(
                        &format!("$v{n}:localhost"),
                        "L",
                        ALICE,
                        None,
                        &heads,
                        &validate,
                    )
                    .unwrap(),
                SaveOutcome::Saved
            );
        }
        assert_eq!(
            registry.save(
                "$overflow:localhost",
                "L",
                ALICE,
                None,
                &heads,
                &validate
            ),
            Err(VersionRefusal::LimitExceeded)
        );
        assert_eq!(registry.len(), MAX_VERSIONS);
        registry.clear();
        assert!(registry.is_empty());
        assert!(registry.get(VERSION_ID).is_none());
    }

    #[test]
    fn resolving_unknown_version_never_falls_back_to_current_text() {
        let (engine, heads) = engine_with_text();
        let mut registry = VersionRegistry::default();
        registry
            .save(VERSION_ID, "L", ALICE, None, &heads, &validate_against(&engine))
            .unwrap();
        let current = engine.current_text().unwrap();
        let mut text_at = |heads: &[ChangeHash]| {
            engine
                .text_at(heads)
                .map_err(|_| VersionRefusal::UnknownHead)
        };
        assert_eq!(
            registry.resolve_text("$missing:localhost", &mut text_at),
            Err(VersionRefusal::UnknownVersion)
        );
        assert_eq!(engine.current_text().unwrap(), current);
    }
}
