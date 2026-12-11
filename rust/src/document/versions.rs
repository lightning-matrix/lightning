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

use crate::document::engine::{DocumentEngine, LocalChange, RejectReason};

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

/// One restore change must stay inside the 32 KiB single-event change budget.
const MAX_RESTORE_CHANGE_BYTES: usize = 32 * 1024;
const MAX_RESTORE_INSERT_CHUNK: usize = 8 * 1024;
const MAX_RESTORE_DELETE_CHUNK: usize = 4 * 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RestoreRefusal {
    StaleHeads,
    UnknownHead,
    Unavailable,
    LimitExceeded,
    Malformed,
}

impl RestoreRefusal {
    pub const fn label(self) -> &'static str {
        match self {
            Self::StaleHeads => "stale_heads",
            Self::UnknownHead => "unknown_head",
            Self::Unavailable => "unavailable",
            Self::LimitExceeded => "limit_exceeded",
            Self::Malformed => "malformed",
        }
    }

    fn from_engine(reason: RejectReason) -> Self {
        match reason {
            RejectReason::UnknownHead => Self::UnknownHead,
            RejectReason::Conflicted => Self::Unavailable,
            RejectReason::LimitExceeded(_) => Self::LimitExceeded,
            _ => Self::Malformed,
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum RestoreOutcome {
    /// Texts already matched; history and heads are untouched.
    Noop { heads: Vec<ChangeHash> },
    /// New bounded changes applied on top of the current heads.
    Restored { changes: Vec<LocalChange> },
}

fn utf16_len(text: &str) -> usize {
    text.chars().map(char::len_utf16).sum()
}

fn same_heads(left: &[ChangeHash], right: &[ChangeHash]) -> bool {
    if left.len() != right.len() {
        return false;
    }
    let mut sorted = left.to_vec();
    sorted.sort_unstable();
    let mut other = right.to_vec();
    other.sort_unstable();
    sorted == other
}

/// Replace the current text with the text at `version_heads` as a new edit on
/// top of `expected_current_heads`. Stale expectations refuse without touching
/// the engine; applied restore changes never rewind accepted history, so the
/// prior current and version heads stay resolvable afterwards.
pub fn restore_as_new_edit(
    engine: &mut DocumentEngine,
    version_heads: &[ChangeHash],
    expected_current_heads: &[ChangeHash],
) -> Result<RestoreOutcome, RestoreRefusal> {
    if version_heads.is_empty() || version_heads.len() > MAX_HEADS {
        return Err(RestoreRefusal::Malformed);
    }
    let current_heads = engine.heads().map_err(RestoreRefusal::from_engine)?;
    if !same_heads(&current_heads, expected_current_heads) {
        return Err(RestoreRefusal::StaleHeads);
    }
    let current = engine.current_text().map_err(RestoreRefusal::from_engine)?;
    let target = engine
        .text_at(version_heads)
        .map_err(RestoreRefusal::from_engine)?;
    if current == target {
        return Ok(RestoreOutcome::Noop { heads: current_heads });
    }

    let current_chars: Vec<char> = current.chars().collect();
    let target_chars: Vec<char> = target.chars().collect();
    let mut prefix = 0;
    while prefix < current_chars.len().min(target_chars.len())
        && current_chars[prefix] == target_chars[prefix]
    {
        prefix += 1;
    }
    let mut suffix = 0;
    while suffix < current_chars.len() - prefix
        && suffix < target_chars.len() - prefix
        && current_chars[current_chars.len() - 1 - suffix]
            == target_chars[target_chars.len() - 1 - suffix]
    {
        suffix += 1;
    }
    let prefix_text: String = current_chars[..prefix].iter().collect();
    let start = utf16_len(&prefix_text);
    let deleted: String =
        current_chars[prefix..current_chars.len() - suffix].iter().collect();
    let inserted: String =
        target_chars[prefix..target_chars.len() - suffix].iter().collect();

    let mut chunks: Vec<String> = Vec::new();
    let mut chunk = String::new();
    for ch in inserted.chars() {
        if !chunk.is_empty() && chunk.len() + ch.len_utf8() > MAX_RESTORE_INSERT_CHUNK {
            chunks.push(std::mem::take(&mut chunk));
        }
        chunk.push(ch);
    }
    if !chunk.is_empty() || chunks.is_empty() {
        chunks.push(chunk);
    }

    // Bound every resulting change: delete the middle in pieces first, then
    // insert in pieces into the vacated span.
    let mut ops: Vec<(usize, usize, String)> = Vec::new();
    let mut delete_piece = String::new();
    for ch in deleted.chars() {
        if !delete_piece.is_empty()
            && delete_piece.len() + ch.len_utf8() > MAX_RESTORE_DELETE_CHUNK
        {
            ops.push((start, utf16_len(&delete_piece), String::new()));
            delete_piece = String::new();
        }
        delete_piece.push(ch);
    }
    if !delete_piece.is_empty() {
        ops.push((start, utf16_len(&delete_piece), String::new()));
    }
    let mut cursor = start;
    for piece in &chunks {
        ops.push((cursor, 0, piece.clone()));
        cursor += utf16_len(piece);
    }
    // Apply on a clone so a mid-restore limit refusal cannot leave a
    // half-restored document behind.
    let mut trial = engine.clone();
    let mut changes = Vec::with_capacity(ops.len());
    for (index, delete, insert) in &ops {
        let applied = trial
            .splice_utf16_with_change_limit(
                *index,
                *delete,
                insert,
                MAX_RESTORE_CHANGE_BYTES,
            )
            .map_err(RestoreRefusal::from_engine)?;
        if let Some(change) = applied {
            changes.push(change);
        }
    }
    if trial.current_text().map_err(RestoreRefusal::from_engine)? != target {
        return Err(RestoreRefusal::Malformed);
    }
    *engine = trial;
    Ok(RestoreOutcome::Restored { changes })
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

    #[test]
    fn restore_applies_as_new_change_and_preserves_history() {
        let creator = actor("aa");
        let init = init_bytes(&creator);
        let mut engine = DocumentEngine::open(&init, &creator, actor("bb")).unwrap();
        engine.splice_utf16(0, 0, "hello").unwrap().unwrap();
        let version_heads = engine.heads().unwrap();
        engine.splice_utf16(5, 0, " brave world").unwrap().unwrap();
        let pre_restore_heads = engine.heads().unwrap();
        assert_eq!(engine.current_text().unwrap(), "hello brave world");

        let outcome = restore_as_new_edit(&mut engine, &version_heads, &pre_restore_heads)
            .unwrap();
        let RestoreOutcome::Restored { changes } = outcome else {
            panic!("expected restored outcome");
        };
        assert_eq!(changes.len(), 1);
        let new_heads = engine.heads().unwrap();
        assert_ne!(new_heads, pre_restore_heads);
        assert_eq!(new_heads, changes[0].heads);
        assert_eq!(engine.current_text().unwrap(), "hello");
        assert_eq!(engine.text_at(&version_heads).unwrap(), "hello");
        assert_eq!(
            engine.text_at(&pre_restore_heads).unwrap(),
            "hello brave world"
        );
    }

    #[test]
    fn restore_with_stale_expected_heads_is_refused_without_mutation() {
        let creator = actor("aa");
        let init = init_bytes(&creator);
        let mut engine = DocumentEngine::open(&init, &creator, actor("bb")).unwrap();
        let first = engine.splice_utf16(0, 0, "hello").unwrap().unwrap();
        let version_heads = engine.heads().unwrap();
        let previewed_heads = version_heads.clone();

        let mut remote = DocumentEngine::open(&init, &creator, actor("cc")).unwrap();
        assert!(matches!(
            remote.ingest(&first.bytes, &actor("bb")),
            crate::document::engine::IngestOutcome::Applied { .. }
        ));
        let later = remote.splice_utf16(5, 0, "!").unwrap().unwrap();
        assert!(matches!(
            engine.ingest(&later.bytes, &actor("cc")),
            crate::document::engine::IngestOutcome::Applied { .. }
        ));
        let current_heads = engine.heads().unwrap();
        assert_ne!(current_heads, previewed_heads);
        assert_eq!(
            restore_as_new_edit(&mut engine, &version_heads, &previewed_heads),
            Err(RestoreRefusal::StaleHeads)
        );
        assert_eq!(engine.heads().unwrap(), current_heads);
        assert_eq!(engine.current_text().unwrap(), "hello!");

        assert!(matches!(
            restore_as_new_edit(&mut engine, &version_heads, &current_heads).unwrap(),
            RestoreOutcome::Restored { .. }
        ));
        assert_eq!(engine.current_text().unwrap(), "hello");
        assert_eq!(engine.text_at(&current_heads).unwrap(), "hello!");
        assert_eq!(engine.text_at(&version_heads).unwrap(), "hello");
    }

    #[test]
    fn restore_of_current_text_is_noop() {
        let (mut engine, heads) = engine_with_text();
        let before = engine.heads().unwrap();
        assert_eq!(
            restore_as_new_edit(&mut engine, &heads, &heads).unwrap(),
            RestoreOutcome::Noop { heads: before.clone() }
        );
        assert_eq!(engine.heads().unwrap(), before);
    }

    #[test]
    fn large_restore_is_split_into_bounded_changes() {
        let creator = actor("aa");
        let init = init_bytes(&creator);
        let mut engine = DocumentEngine::open(&init, &creator, actor("bb")).unwrap();
        let target = "x".repeat(20_000);
        engine.splice_utf16(0, 0, &target).unwrap().unwrap();
        let version_heads = engine.heads().unwrap();
        engine.splice_utf16(0, 20_000, "short").unwrap().unwrap();
        let pre_restore_heads = engine.heads().unwrap();

        let outcome = restore_as_new_edit(&mut engine, &version_heads, &pre_restore_heads)
            .unwrap();
        let RestoreOutcome::Restored { changes } = outcome else {
            panic!("expected restored outcome");
        };
        assert!(changes.len() > 1, "insert must be chunked: {}", changes.len());
        for change in &changes {
            assert!(change.bytes.len() <= MAX_RESTORE_CHANGE_BYTES);
        }
        assert_eq!(engine.current_text().unwrap(), target);
        assert_eq!(engine.text_at(&pre_restore_heads).unwrap(), "short");
    }

    #[test]
    fn large_delete_restore_is_split_into_bounded_changes() {
        let creator = actor("aa");
        let init = init_bytes(&creator);
        let mut engine = DocumentEngine::open(&init, &creator, actor("bb")).unwrap();
        engine.splice_utf16(0, 0, "short").unwrap().unwrap();
        let version_heads = engine.heads().unwrap();
        let big = "y".repeat(20_000);
        engine.splice_utf16(0, 5, &big).unwrap().unwrap();
        let pre_restore_heads = engine.heads().unwrap();
        assert_eq!(engine.current_text().unwrap(), big);

        let outcome = restore_as_new_edit(&mut engine, &version_heads, &pre_restore_heads)
            .unwrap();
        let RestoreOutcome::Restored { changes } = outcome else {
            panic!("expected restored outcome");
        };
        assert!(changes.len() > 1, "deletion must be chunked: {}", changes.len());
        for change in &changes {
            assert!(change.bytes.len() <= MAX_RESTORE_CHANGE_BYTES);
        }
        assert_eq!(engine.current_text().unwrap(), "short");
        assert_eq!(engine.text_at(&pre_restore_heads).unwrap(), big);
        assert_eq!(engine.text_at(&version_heads).unwrap(), "short");
    }
}
