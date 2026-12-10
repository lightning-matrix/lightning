//! Bounded, text-only Automerge engine for collaborative documents (D19).
//!
//! The engine owns one initialized `ROOT.text` object and exposes only local
//! splices, immutable change extraction, dependency-aware application, heads,
//! historical reads and UTF-16 cursors. Every accepted change is validated
//! before it can touch the document; authenticated actor equivocation is a
//! terminal `Conflicted` state, never a first-arrival winner.

use std::collections::{HashMap, HashSet};

use automerge::{
    legacy::{Key, ObjectId, OpId, OpType},
    transaction::Transactable,
    ActorId, AutoCommit, Change, ChangeHash, Cursor, ObjId, ObjType, ReadDoc, ScalarValue, Value,
    ROOT,
};

/// The only application key admitted at the document root.
pub const TEXT_KEY: &str = "text";

/// Accepted actor ids are SHA-256-sized; a longer id is not one of ours.
const MAX_ACTOR_BYTES: usize = 64;

/// Reviewable engineering limits from the collaboration contract.
#[derive(Clone, Debug)]
pub struct Limits {
    pub max_rendered_utf8: usize,
    pub max_change_bytes: usize,
    pub max_changes: usize,
    pub max_actors: usize,
    pub max_heads: usize,
    pub max_unresolved_changes: usize,
    pub max_unresolved_bytes: usize,
}

impl Default for Limits {
    fn default() -> Self {
        Self {
            max_rendered_utf8: 64 * 1024,
            max_change_bytes: 4 * 1024 * 1024,
            max_changes: 20_000,
            max_actors: 512,
            max_heads: 256,
            max_unresolved_changes: 256,
            max_unresolved_bytes: 1024 * 1024,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum LimitKind {
    RenderedText,
    ChangeBytes,
    Changes,
    Actors,
    Heads,
    UnresolvedChanges,
    UnresolvedBytes,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RejectReason {
    Malformed,
    ActorMismatch,
    WrongRoot,
    NotTextOnly,
    SequenceOutOfOrder,
    InvalidIndex,
    SurrogateSplit,
    LimitExceeded(LimitKind),
    Conflicted,
    UnknownHead,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum EngineState {
    Open,
    Conflicted,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum IngestOutcome {
    Applied { heads: Vec<ChangeHash> },
    Duplicate,
    Unresolved { missing: Vec<ChangeHash> },
    Rejected(RejectReason),
    Conflicted,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ConflictTombstone {
    pub actor: ActorId,
    pub sequence: u64,
    /// The two competing hashes, sorted, so both delivery orders agree.
    pub hashes: [ChangeHash; 2],
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LocalChange {
    pub hash: ChangeHash,
    pub bytes: Vec<u8>,
    pub heads: Vec<ChangeHash>,
}

#[derive(Clone)]
pub struct DocumentEngine {
    doc: AutoCommit,
    text: ObjId,
    text_op: OpId,
    local_actor: ActorId,
    limits: Limits,
    state: EngineState,
    conflict: Option<ConflictTombstone>,
    heads: Vec<ChangeHash>,
    applied: HashSet<ChangeHash>,
    claims: HashMap<(ActorId, u64), ChangeHash>,
    max_seq: HashMap<ActorId, u64>,
    actors: HashSet<ActorId>,
    pending: HashMap<ChangeHash, Change>,
    pending_bytes: usize,
    applied_bytes: usize,
}

impl DocumentEngine {
    pub fn open(
        init: &[u8],
        init_actor: &ActorId,
        local_actor: ActorId,
    ) -> Result<Self, RejectReason> {
        Self::open_with_limits(init, init_actor, local_actor, Limits::default())
    }

    pub fn open_with_limits(
        init: &[u8],
        init_actor: &ActorId,
        local_actor: ActorId,
        limits: Limits,
    ) -> Result<Self, RejectReason> {
        if init_actor.to_bytes().len() > MAX_ACTOR_BYTES
            || local_actor.to_bytes().len() > MAX_ACTOR_BYTES
        {
            return Err(RejectReason::Malformed);
        }
        if init.len() > limits.max_change_bytes {
            return Err(RejectReason::LimitExceeded(LimitKind::ChangeBytes));
        }
        let change = Change::from_bytes(init.to_vec()).map_err(|_| RejectReason::Malformed)?;
        if change.actor_id() != init_actor {
            return Err(RejectReason::ActorMismatch);
        }
        if change.raw_bytes().len() > limits.max_change_bytes {
            return Err(RejectReason::LimitExceeded(LimitKind::ChangeBytes));
        }
        if change.seq() != 1 || change.start_op().get() != 1 || !change.deps().is_empty() {
            return Err(RejectReason::WrongRoot);
        }
        let text_op = init_text_op(&change)?;
        for (maximum, kind) in [
            (limits.max_changes, LimitKind::Changes),
            (limits.max_actors, LimitKind::Actors),
            (limits.max_heads, LimitKind::Heads),
        ] {
            if maximum == 0 {
                return Err(RejectReason::LimitExceeded(kind));
            }
        }

        let mut doc = AutoCommit::new().with_actor(local_actor.clone());
        doc.apply_changes(vec![change.clone()])
            .map_err(|_| RejectReason::Malformed)?;

        let text = match doc.get(ROOT, TEXT_KEY) {
            Ok(Some((Value::Object(ObjType::Text), id))) => id,
            _ => return Err(RejectReason::WrongRoot),
        };
        match &text {
            ObjId::Id(counter, actor, _) if *counter == text_op.0 && actor == &text_op.1 => {}
            _ => return Err(RejectReason::WrongRoot),
        }
        let body = validate_text_state(&mut doc, &text, &limits)?;
        if !body.is_empty() {
            return Err(RejectReason::WrongRoot);
        }

        let heads = doc.get_heads();
        let hash = change.hash();
        let actor = change.actor_id().clone();
        let mut applied = HashSet::new();
        applied.insert(hash);
        let mut claims = HashMap::new();
        claims.insert((actor.clone(), change.seq()), hash);
        let mut max_seq = HashMap::new();
        max_seq.insert(actor.clone(), change.seq());
        let mut actors = HashSet::new();
        actors.insert(actor);

        Ok(Self {
            doc,
            text,
            text_op,
            local_actor,
            limits,
            state: EngineState::Open,
            conflict: None,
            heads,
            applied,
            claims,
            max_seq,
            actors,
            pending: HashMap::new(),
            pending_bytes: 0,
            applied_bytes: change.raw_bytes().len(),
        })
    }

    pub fn state(&self) -> EngineState {
        self.state
    }

    pub fn conflict(&self) -> Option<&ConflictTombstone> {
        self.conflict.as_ref()
    }

    pub fn local_actor(&self) -> &ActorId {
        &self.local_actor
    }

    pub fn heads(&self) -> Result<Vec<ChangeHash>, RejectReason> {
        if self.state == EngineState::Conflicted {
            return Err(RejectReason::Conflicted);
        }
        Ok(self.heads.clone())
    }

    pub fn current_text(&self) -> Result<String, RejectReason> {
        if self.state == EngineState::Conflicted {
            return Err(RejectReason::Conflicted);
        }
        self.doc
            .text(&self.text)
            .map_err(|_| RejectReason::Malformed)
    }

    pub fn text_at(&self, heads: &[ChangeHash]) -> Result<String, RejectReason> {
        if self.state == EngineState::Conflicted {
            return Err(RejectReason::Conflicted);
        }
        if heads.iter().any(|head| !self.applied.contains(head)) {
            return Err(RejectReason::UnknownHead);
        }
        self.doc
            .text_at(&self.text, heads)
            .map_err(|_| RejectReason::UnknownHead)
    }

    pub fn pending_changes(&self) -> usize {
        self.pending.len()
    }

    /// All accepted changes, in causal order, including the init change.
    pub fn changes(&mut self) -> Vec<Vec<u8>> {
        self.doc
            .get_changes(&[])
            .iter()
            .map(|change| change.raw_bytes().to_vec())
            .collect()
    }

    pub fn changes_since(&mut self, heads: &[ChangeHash]) -> Vec<Vec<u8>> {
        self.doc
            .get_changes(heads)
            .iter()
            .map(|change| change.raw_bytes().to_vec())
            .collect()
    }

    /// Apply one authenticated change. `authenticated_actor` is derived from
    /// the SDK event sender and must match the change's acting actor.
    pub fn ingest(&mut self, bytes: &[u8], authenticated_actor: &ActorId) -> IngestOutcome {
        if self.state == EngineState::Conflicted {
            return IngestOutcome::Conflicted;
        }
        let change = match self.decode_change(bytes, authenticated_actor) {
            Ok(change) => change,
            Err(reason) => return IngestOutcome::Rejected(reason),
        };
        self.ingest_change(change)
    }

    pub(crate) fn ingest_batch<'a>(
        &mut self,
        changes: impl IntoIterator<Item = &'a [u8]>,
        actor: &ActorId,
    ) -> IngestOutcome {
        if self.state == EngineState::Conflicted {
            return IngestOutcome::Conflicted;
        }
        let changes = match changes
            .into_iter()
            .map(|bytes| self.decode_change(bytes, actor))
            .collect::<Result<Vec<_>, _>>()
        {
            Ok(changes) => changes,
            Err(reason) => return IngestOutcome::Rejected(reason),
        };
        let mut trial = self.clone();
        let mut outcome = IngestOutcome::Duplicate;
        for change in changes {
            match trial.ingest_change(change) {
                IngestOutcome::Rejected(reason) => return IngestOutcome::Rejected(reason),
                IngestOutcome::Conflicted => {
                    let conflict = trial.conflict.expect("conflict records its cause");
                    let [first, second] = conflict.hashes;
                    self.enter_conflict(conflict.actor, conflict.sequence, first, second);
                    return IngestOutcome::Conflicted;
                }
                IngestOutcome::Applied { .. } => {
                    outcome = IngestOutcome::Applied { heads: trial.heads.clone() };
                }
                pending @ IngestOutcome::Unresolved { .. }
                    if !matches!(outcome, IngestOutcome::Applied { .. }) =>
                {
                    outcome = pending;
                }
                IngestOutcome::Unresolved { .. } | IngestOutcome::Duplicate => {}
            }
        }
        *self = trial;
        outcome
    }

    fn decode_change(&self, bytes: &[u8], actor: &ActorId) -> Result<Change, RejectReason> {
        if bytes.len() > self.limits.max_change_bytes {
            return Err(RejectReason::LimitExceeded(LimitKind::ChangeBytes));
        }
        let change = Change::from_bytes(bytes.to_vec()).map_err(|_| RejectReason::Malformed)?;
        if change.actor_id() != actor {
            return Err(RejectReason::ActorMismatch);
        }
        if actor.to_bytes().len() > MAX_ACTOR_BYTES {
            return Err(RejectReason::Malformed);
        }
        validate_change_ops(&change, &self.text_op)?;
        Ok(change)
    }

    fn ingest_change(&mut self, change: Change) -> IngestOutcome {
        if change.raw_bytes().len() > self.limits.max_change_bytes {
            return IngestOutcome::Rejected(RejectReason::LimitExceeded(LimitKind::ChangeBytes));
        }
        let actor = change.actor_id().clone();
        let hash = change.hash();
        let seq = change.seq();
        let key = (actor.clone(), seq);
        let existing = self.claims.get(&key).copied();
        if existing == Some(hash) {
            return IngestOutcome::Duplicate;
        }
        if let Some(existing) = existing {
            self.enter_conflict(actor, seq, existing, hash);
            return IngestOutcome::Conflicted;
        }
        if self.max_seq.get(&actor).is_some_and(|max| seq <= *max) {
            return IngestOutcome::Rejected(RejectReason::SequenceOutOfOrder);
        }
        if !self.actors.contains(&actor) && self.actors.len() + 1 > self.limits.max_actors {
            return IngestOutcome::Rejected(RejectReason::LimitExceeded(LimitKind::Actors));
        }
        let missing: Vec<ChangeHash> = change
            .deps()
            .iter()
            .copied()
            .filter(|dep| !self.applied.contains(dep))
            .collect();
        if !missing.is_empty() {
            let raw_len = change.raw_bytes().len();
            if self.pending.len() + 1 > self.limits.max_unresolved_changes {
                return IngestOutcome::Rejected(RejectReason::LimitExceeded(
                    LimitKind::UnresolvedChanges,
                ));
            }
            if self.pending_bytes + raw_len > self.limits.max_unresolved_bytes {
                return IngestOutcome::Rejected(RejectReason::LimitExceeded(
                    LimitKind::UnresolvedBytes,
                ));
            }
            self.claims.insert(key, hash);
            self.actors.insert(actor);
            self.pending.insert(hash, change);
            self.pending_bytes += raw_len;
            return IngestOutcome::Unresolved { missing };
        }

        match self.try_apply(&change) {
            Ok(()) => {}
            Err(reason) => return IngestOutcome::Rejected(reason),
        }
        self.drain_pending();
        IngestOutcome::Applied {
            heads: self.heads.clone(),
        }
    }

    /// Apply a local UTF-16 splice. Indices count UTF-16 code units; a position
    /// inside a surrogate pair is rejected instead of being rounded.
    pub fn splice_utf16(
        &mut self,
        index: usize,
        delete: usize,
        insert: &str,
    ) -> Result<Option<LocalChange>, RejectReason> {
        self.splice_utf16_with_change_limit(index, delete, insert, usize::MAX)
    }

    pub(crate) fn splice_utf16_with_change_limit(
        &mut self,
        index: usize,
        delete: usize,
        insert: &str,
        max_encoded_bytes: usize,
    ) -> Result<Option<LocalChange>, RejectReason> {
        if self.state == EngineState::Conflicted {
            return Err(RejectReason::Conflicted);
        }
        let text = self.current_text()?;
        validate_span(&text, index, delete)?;
        if insert.len() > self.limits.max_rendered_utf8 {
            return Err(RejectReason::LimitExceeded(LimitKind::RenderedText));
        }

        let mut scratch = self.doc.clone();
        scratch
            .splice_text(&self.text, index, delete as isize, insert)
            .map_err(|_| RejectReason::InvalidIndex)?;
        let Some(hash) = scratch.commit() else {
            return Ok(None);
        };
        let change = scratch
            .get_change_by_hash(&hash)
            .ok_or(RejectReason::Malformed)?;
        if change.raw_bytes().len() > max_encoded_bytes {
            return Err(RejectReason::LimitExceeded(LimitKind::ChangeBytes));
        }
        let bytes = change.raw_bytes().to_vec();
        let actor = self.local_actor.clone();
        match self.ingest(&bytes, &actor) {
            IngestOutcome::Applied { heads } => Ok(Some(LocalChange { hash, bytes, heads })),
            IngestOutcome::Duplicate => Ok(None),
            IngestOutcome::Rejected(reason) => Err(reason),
            IngestOutcome::Conflicted => Err(RejectReason::Conflicted),
            IngestOutcome::Unresolved { .. } => Err(RejectReason::Malformed),
        }
    }

    pub fn cursor_at(&self, index: usize) -> Result<Cursor, RejectReason> {
        if self.state == EngineState::Conflicted {
            return Err(RejectReason::Conflicted);
        }
        let text = self.current_text()?;
        validate_span(&text, index, 0)?;
        self.doc
            .get_cursor(&self.text, index, None)
            .map_err(|_| RejectReason::InvalidIndex)
    }

    pub fn cursor_position(&self, cursor: &Cursor) -> Result<usize, RejectReason> {
        if self.state == EngineState::Conflicted {
            return Err(RejectReason::Conflicted);
        }
        self.doc
            .get_cursor_position(&self.text, cursor, None)
            .map_err(|_| RejectReason::InvalidIndex)
    }

    fn try_apply(&mut self, change: &Change) -> Result<(), RejectReason> {
        let actor = change.actor_id().clone();
        let seq = change.seq();
        let hash = change.hash();
        let raw_len = change.raw_bytes().len();
        let previous = self.max_seq.get(&actor).copied().unwrap_or(0);
        if previous.checked_add(1) != Some(seq) {
            return Err(RejectReason::SequenceOutOfOrder);
        }
        if self.applied.len() >= self.limits.max_changes {
            return Err(RejectReason::LimitExceeded(LimitKind::Changes));
        }
        if raw_len > self.limits.max_change_bytes - self.applied_bytes {
            return Err(RejectReason::LimitExceeded(LimitKind::ChangeBytes));
        }

        let mut trial = self.doc.clone();
        trial
            .apply_changes(vec![change.clone()])
            .map_err(|_| RejectReason::Malformed)?;
        if trial.get_change_by_hash(&hash).is_none() {
            return Err(RejectReason::Malformed);
        }
        validate_text_state(&mut trial, &self.text, &self.limits)?;
        let heads = trial.get_heads();
        if heads.len() > self.limits.max_heads {
            return Err(RejectReason::LimitExceeded(LimitKind::Heads));
        }

        self.doc = trial;
        self.heads = heads;
        self.applied.insert(hash);
        self.claims.insert((actor.clone(), seq), hash);
        self.max_seq.insert(actor.clone(), seq);
        self.actors.insert(actor);
        self.applied_bytes += raw_len;
        Ok(())
    }

    fn drain_pending(&mut self) {
        loop {
            let mut ready: Vec<_> = self
                .pending
                .values()
                .filter(|change| change.deps().iter().all(|dep| self.applied.contains(dep)))
                .map(Change::hash)
                .collect();
            ready.sort_unstable();
            let mut progressed = false;
            for hash in ready {
                let change = self
                    .pending
                    .get(&hash)
                    .expect("pending ready change")
                    .clone();
                if self.try_apply(&change).is_ok() {
                    self.pending.remove(&hash);
                    self.pending_bytes -= change.raw_bytes().len();
                    progressed = true;
                }
            }
            if !progressed {
                return;
            }
        }
    }

    fn enter_conflict(
        &mut self,
        actor: ActorId,
        sequence: u64,
        first: ChangeHash,
        second: ChangeHash,
    ) {
        let mut hashes = [first, second];
        hashes.sort_unstable();
        self.state = EngineState::Conflicted;
        self.conflict = Some(ConflictTombstone {
            actor,
            sequence,
            hashes,
        });
        self.doc = AutoCommit::new();
        self.pending.clear();
        self.pending_bytes = 0;
        self.heads.clear();
        self.applied.clear();
        self.claims.clear();
        self.max_seq.clear();
        self.actors.clear();
        self.applied_bytes = 0;
    }
}

fn init_text_op(change: &Change) -> Result<OpId, RejectReason> {
    let expanded = change.decode();
    if expanded.operations.len() != 1 {
        return Err(RejectReason::WrongRoot);
    }
    let op = &expanded.operations[0];
    if op.obj != ObjectId::Root || op.insert {
        return Err(RejectReason::WrongRoot);
    }
    match &op.key {
        Key::Map(key) if key.as_str() == TEXT_KEY => {}
        _ => return Err(RejectReason::WrongRoot),
    }
    if op.action != OpType::Make(ObjType::Text) {
        return Err(RejectReason::WrongRoot);
    }
    Ok(OpId::new(change.start_op().get(), change.actor_id()))
}

fn validate_change_ops(change: &Change, text_op: &OpId) -> Result<(), RejectReason> {
    let expanded = change.decode();
    if expanded.operations.is_empty() {
        return Err(RejectReason::NotTextOnly);
    }
    for op in &expanded.operations {
        match &op.obj {
            ObjectId::Id(id) if id == text_op => {}
            _ => return Err(RejectReason::WrongRoot),
        }
        match &op.action {
            OpType::Put(ScalarValue::Str(_)) if op.insert => {}
            OpType::Delete if !op.insert => {}
            _ => return Err(RejectReason::NotTextOnly),
        }
        if !matches!(&op.key, Key::Seq(_)) {
            return Err(RejectReason::NotTextOnly);
        }
    }
    Ok(())
}

fn validate_text_state(
    doc: &mut AutoCommit,
    text: &ObjId,
    limits: &Limits,
) -> Result<String, RejectReason> {
    let keys: Vec<String> = doc.keys(ROOT).collect();
    if keys.len() != 1 || keys[0] != TEXT_KEY {
        return Err(RejectReason::WrongRoot);
    }
    match doc.get(ROOT, TEXT_KEY) {
        Ok(Some((Value::Object(ObjType::Text), id))) if id == *text => {}
        _ => return Err(RejectReason::WrongRoot),
    }
    if doc.object_type(text) != Ok(ObjType::Text) {
        return Err(RejectReason::WrongRoot);
    }
    if !doc
        .marks(text)
        .map_err(|_| RejectReason::WrongRoot)?
        .is_empty()
    {
        return Err(RejectReason::NotTextOnly);
    }
    for (value, _) in doc.values(text) {
        if matches!(value, Value::Object(_)) {
            return Err(RejectReason::NotTextOnly);
        }
    }
    let body = doc.text(text).map_err(|_| RejectReason::WrongRoot)?;
    if body.len() > limits.max_rendered_utf8 {
        return Err(RejectReason::LimitExceeded(LimitKind::RenderedText));
    }
    Ok(body)
}

/// A UTF-16 position is usable only when it sits between scalar values.
fn is_utf16_boundary(text: &str, position: usize) -> bool {
    if position == 0 {
        return true;
    }
    let mut units = 0usize;
    for ch in text.chars() {
        units += ch.len_utf16();
        if units == position {
            return true;
        }
        if units > position {
            return false;
        }
    }
    false
}

fn validate_span(text: &str, index: usize, delete: usize) -> Result<(), RejectReason> {
    let length: usize = text.chars().map(char::len_utf16).sum();
    let end = index
        .checked_add(delete)
        .filter(|end| *end <= length)
        .ok_or(RejectReason::InvalidIndex)?;
    if index > length {
        return Err(RejectReason::InvalidIndex);
    }
    if !is_utf16_boundary(text, index) || !is_utf16_boundary(text, end) {
        return Err(RejectReason::SurrogateSplit);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use automerge::marks::{ExpandMark, Mark};
    use std::str::FromStr;

    fn actor(hex: &str) -> ActorId {
        ActorId::from_str(hex).expect("hex actor")
    }

    fn init(creator: &ActorId) -> Vec<u8> {
        let mut doc = AutoCommit::new().with_actor(creator.clone());
        doc.put_object(ROOT, TEXT_KEY, ObjType::Text).unwrap();
        let hash = doc.commit().expect("init change");
        doc.get_change_by_hash(&hash)
            .expect("init bytes")
            .raw_bytes()
            .to_vec()
    }

    fn open(init: &[u8], creator: &ActorId, local: &ActorId) -> DocumentEngine {
        DocumentEngine::open(init, creator, local.clone()).expect("open")
    }

    fn deliver(engine: &mut DocumentEngine, bytes: &[u8]) -> IngestOutcome {
        let actor = Change::from_bytes(bytes.to_vec())
            .expect("valid change")
            .actor_id()
            .clone();
        engine.ingest(bytes, &actor)
    }

    struct Lcg(u64);

    impl Lcg {
        fn next(&mut self) -> u64 {
            self.0 ^= self.0 << 13;
            self.0 ^= self.0 >> 7;
            self.0 ^= self.0 << 17;
            self.0
        }

        fn pick(&mut self, limit: u64) -> u64 {
            if limit == 0 {
                0
            } else {
                self.next() % limit
            }
        }
    }

    #[test]
    fn doc_engine_generated_interleavings_converge() {
        let creator = actor("01");
        let init_bytes = init(&creator);
        let mut engines = vec![
            open(&init_bytes, &creator, &actor("a1")),
            open(&init_bytes, &creator, &actor("a2")),
            open(&init_bytes, &creator, &actor("a3")),
        ];
        let mut lcg = Lcg(0x9e37_79b9_7f4a_7c15);
        let mut pool: Vec<Vec<u8>> = Vec::new();

        for _ in 0..48 {
            let index = lcg.pick(3) as usize;
            let text = engines[index].current_text().unwrap();
            let length: usize = text.chars().map(char::len_utf16).sum();
            let change = if length == 0 || lcg.pick(3) != 0 {
                let position = lcg.pick((length + 1) as u64) as usize;
                let letter = ['a', 'b', 'c', 'd', ' '][lcg.pick(5) as usize];
                engines[index]
                    .splice_utf16(position, 0, &letter.to_string())
                    .unwrap()
            } else {
                let position = lcg.pick(length as u64) as usize;
                engines[index].splice_utf16(position, 1, "").unwrap()
            };
            if let Some(change) = change {
                pool.push(change.bytes);
            }
            if !pool.is_empty() && lcg.pick(2) == 0 {
                let change = lcg.pick(pool.len() as u64) as usize;
                let target = lcg.pick(3) as usize;
                let bytes = pool[change].clone();
                let _ = deliver(&mut engines[target], &bytes);
            }
        }

        for _ in 0..2 {
            let mut order: Vec<usize> = (0..pool.len()).collect();
            for i in (1..order.len()).rev() {
                let j = lcg.pick((i + 1) as u64) as usize;
                order.swap(i, j);
            }
            for &index in &order {
                for engine in engines.iter_mut() {
                    let _ = deliver(engine, &pool[index]);
                }
            }
        }

        let text = engines[0].current_text().unwrap();
        let heads = engines[0].heads().unwrap();
        for engine in &engines {
            assert_eq!(engine.current_text().unwrap(), text);
            assert_eq!(engine.heads().unwrap(), heads);
            assert_eq!(engine.pending_changes(), 0);
        }
    }

    #[test]
    fn doc_engine_replay_is_a_noop() {
        let creator = actor("02");
        let init_bytes = init(&creator);
        let mut author = open(&init_bytes, &creator, &actor("b1"));
        let first = author.splice_utf16(0, 0, "hello").unwrap().unwrap();
        let second = author.splice_utf16(5, 0, " world").unwrap().unwrap();

        let mut replica = open(&init_bytes, &creator, &actor("b2"));
        assert!(matches!(
            replica.ingest(&first.bytes, &actor("b1")),
            IngestOutcome::Applied { .. }
        ));
        assert!(matches!(
            replica.ingest(&second.bytes, &actor("b1")),
            IngestOutcome::Applied { .. }
        ));
        let heads = replica.heads().unwrap();
        assert_eq!(replica.current_text().unwrap(), "hello world");

        assert_eq!(
            replica.ingest(&first.bytes, &actor("b1")),
            IngestOutcome::Duplicate
        );
        assert_eq!(
            replica.ingest(&second.bytes, &actor("b1")),
            IngestOutcome::Duplicate
        );
        assert_eq!(replica.heads().unwrap(), heads);
        assert_eq!(replica.current_text().unwrap(), "hello world");
    }

    #[test]
    fn doc_engine_missing_dependency_then_arrives() {
        let creator = actor("03");
        let init_bytes = init(&creator);
        let author_actor = actor("c1");
        let mut author = open(&init_bytes, &creator, &author_actor);
        let first = author.splice_utf16(0, 0, "hello").unwrap().unwrap();
        let second = author.splice_utf16(5, 0, " world").unwrap().unwrap();

        let mut replica = open(&init_bytes, &creator, &actor("c2"));
        match replica.ingest(&second.bytes, &author_actor) {
            IngestOutcome::Unresolved { missing } => assert_eq!(missing, vec![first.hash]),
            other => panic!("expected unresolved, got {other:?}"),
        }
        assert_eq!(replica.current_text().unwrap(), "");
        assert_eq!(replica.pending_changes(), 1);

        match replica.ingest(&first.bytes, &author_actor) {
            IngestOutcome::Applied { .. } => {}
            other => panic!("expected applied, got {other:?}"),
        }
        assert_eq!(replica.current_text().unwrap(), "hello world");
        assert_eq!(replica.pending_changes(), 0);
        assert_eq!(replica.heads().unwrap(), author.heads().unwrap());
    }

    #[test]
    fn doc_engine_utf16_emoji_combining_rtl() {
        let creator = actor("04");
        let init_bytes = init(&creator);
        let mut engine = open(&init_bytes, &creator, &creator);

        engine.splice_utf16(0, 0, "a\u{1f600}b").unwrap().unwrap();
        assert_eq!(engine.current_text().unwrap(), "a\u{1f600}b");
        engine.splice_utf16(3, 0, "!").unwrap().unwrap();
        assert_eq!(engine.current_text().unwrap(), "a\u{1f600}!b");
        engine.splice_utf16(1, 0, "\u{301}").unwrap().unwrap();
        engine.splice_utf16(0, 0, "\u{5d0}").unwrap().unwrap();
        assert_eq!(engine.current_text().unwrap(), "\u{5d0}a\u{301}\u{1f600}!b");
    }

    #[test]
    fn doc_engine_rejects_surrogate_split() {
        let creator = actor("05");
        let init_bytes = init(&creator);
        let mut engine = open(&init_bytes, &creator, &creator);
        engine.splice_utf16(0, 0, "\u{1f600}").unwrap().unwrap();
        let heads = engine.heads().unwrap();

        assert_eq!(
            engine.splice_utf16(1, 0, "x"),
            Err(RejectReason::SurrogateSplit)
        );
        assert_eq!(
            engine.splice_utf16(0, 1, ""),
            Err(RejectReason::SurrogateSplit)
        );
        assert_eq!(engine.heads().unwrap(), heads);
        assert_eq!(engine.current_text().unwrap(), "\u{1f600}");
    }

    #[test]
    fn doc_engine_rejects_wrong_root() {
        let creator = actor("06");
        let init_bytes = init(&creator);
        let evil_actor = actor("d1");
        let mut evil = AutoCommit::new().with_actor(evil_actor.clone());
        evil.put_object(ROOT, "evil", ObjType::Map).unwrap();
        let hash = evil.commit().unwrap();
        let bytes = evil.get_change_by_hash(&hash).unwrap().raw_bytes().to_vec();

        let mut engine = open(&init_bytes, &creator, &creator);
        let heads = engine.heads().unwrap();
        assert_eq!(
            engine.ingest(&bytes, &evil_actor),
            IngestOutcome::Rejected(RejectReason::WrongRoot)
        );
        assert_eq!(engine.heads().unwrap(), heads);
        assert_eq!(engine.current_text().unwrap(), "");
    }

    #[test]
    fn doc_engine_rejects_rich_text() {
        let creator = actor("07");
        let init_bytes = init(&creator);
        let evil_actor = actor("d2");
        let mut evil = AutoCommit::new().with_actor(evil_actor.clone());
        evil.apply_changes(vec![Change::from_bytes(init_bytes.clone()).unwrap()])
            .unwrap();
        let text = match evil.get(ROOT, TEXT_KEY).unwrap() {
            Some((_, id)) => id,
            None => panic!("text object"),
        };
        evil.splice_text(&text, 0, 0, "x").unwrap();
        evil.mark(
            &text,
            Mark::new("bold".into(), ScalarValue::Boolean(true), 0, 1),
            ExpandMark::None,
        )
        .unwrap();
        let hash = evil.commit().unwrap();
        let bytes = evil.get_change_by_hash(&hash).unwrap().raw_bytes().to_vec();

        let mut engine = open(&init_bytes, &creator, &creator);
        let heads = engine.heads().unwrap();
        assert_eq!(
            engine.ingest(&bytes, &evil_actor),
            IngestOutcome::Rejected(RejectReason::NotTextOnly)
        );
        assert_eq!(engine.heads().unwrap(), heads);
    }

    #[test]
    fn doc_engine_rejects_actor_spoof() {
        let creator = actor("08");
        let init_bytes = init(&creator);
        let author = actor("e1");
        let mut writer = open(&init_bytes, &creator, &author);
        let change = writer.splice_utf16(0, 0, "spoofed").unwrap().unwrap();

        let mut engine = open(&init_bytes, &creator, &actor("e2"));
        let heads = engine.heads().unwrap();
        assert_eq!(
            engine.ingest(&change.bytes, &creator),
            IngestOutcome::Rejected(RejectReason::ActorMismatch)
        );
        assert_eq!(engine.heads().unwrap(), heads);
        assert_eq!(engine.current_text().unwrap(), "");
    }

    #[test]
    fn doc_engine_duplicate_sequence_hash_is_noop() {
        let creator = actor("09");
        let init_bytes = init(&creator);
        let author = actor("f1");
        let mut writer = open(&init_bytes, &creator, &author);
        let change = writer.splice_utf16(0, 0, "one").unwrap().unwrap();

        let mut replica = open(&init_bytes, &creator, &actor("f2"));
        assert!(matches!(
            replica.ingest(&change.bytes, &author),
            IngestOutcome::Applied { .. }
        ));
        let heads = replica.heads().unwrap();
        assert_eq!(
            replica.ingest(&change.bytes, &author),
            IngestOutcome::Duplicate
        );
        assert_eq!(replica.heads().unwrap(), heads);
    }

    #[test]
    fn doc_engine_conflict_is_order_independent_and_terminal() {
        let creator = actor("0a");
        let init_bytes = init(&creator);
        let competing = actor("aa");
        let mut left = open(&init_bytes, &creator, &competing);
        let left_change = left.splice_utf16(0, 0, "left").unwrap().unwrap();
        let mut right = open(&init_bytes, &creator, &competing);
        let right_change = right.splice_utf16(0, 0, "right").unwrap().unwrap();
        assert_ne!(left_change.hash, right_change.hash);

        let mut first = open(&init_bytes, &creator, &actor("bb"));
        assert!(matches!(
            first.ingest(&left_change.bytes, &competing),
            IngestOutcome::Applied { .. }
        ));
        assert_eq!(
            first.ingest(&right_change.bytes, &competing),
            IngestOutcome::Conflicted
        );
        let mut second = open(&init_bytes, &creator, &actor("cc"));
        assert!(matches!(
            second.ingest(&right_change.bytes, &competing),
            IngestOutcome::Applied { .. }
        ));
        assert_eq!(
            second.ingest(&left_change.bytes, &competing),
            IngestOutcome::Conflicted
        );

        assert_eq!(first.state(), EngineState::Conflicted);
        assert_eq!(second.state(), EngineState::Conflicted);
        assert_eq!(first.conflict(), second.conflict());
        let tombstone = first.conflict().unwrap();
        assert_eq!(tombstone.actor, competing);
        assert!(tombstone.hashes.contains(&left_change.hash));
        assert!(tombstone.hashes.contains(&right_change.hash));
        for engine in [&mut first, &mut second] {
            assert_eq!(engine.current_text(), Err(RejectReason::Conflicted));
            assert_eq!(engine.heads(), Err(RejectReason::Conflicted));
            assert_eq!(
                engine.text_at(&[left_change.hash]),
                Err(RejectReason::Conflicted)
            );
            assert!(engine.changes().is_empty());
            assert!(engine.changes_since(&[]).is_empty());
            assert_eq!(
                engine.splice_utf16(0, 0, "late"),
                Err(RejectReason::Conflicted)
            );
        }

        assert_eq!(
            first.ingest(&left_change.bytes, &competing),
            IngestOutcome::Conflicted
        );
        assert_eq!(
            first.ingest(&right_change.bytes, &competing),
            IngestOutcome::Conflicted
        );
        assert_eq!(first.state(), EngineState::Conflicted);
        assert_eq!(first.conflict(), second.conflict());

        let mut rebuilt = open(&init_bytes, &creator, &actor("dd"));
        assert!(matches!(
            rebuilt.ingest(&left_change.bytes, &competing),
            IngestOutcome::Applied { .. }
        ));
        assert_eq!(
            rebuilt.ingest(&right_change.bytes, &competing),
            IngestOutcome::Conflicted
        );
        assert_eq!(rebuilt.conflict(), first.conflict());
        assert_eq!(rebuilt.current_text(), Err(RejectReason::Conflicted));
    }

    #[test]
    fn doc_engine_limit_rendered_text() {
        let creator = actor("0b");
        let init_bytes = init(&creator);
        let limits = Limits {
            max_rendered_utf8: 8,
            ..Limits::default()
        };
        let mut engine =
            DocumentEngine::open_with_limits(&init_bytes, &creator, creator.clone(), limits)
                .unwrap();
        let heads = engine.heads().unwrap();
        assert_eq!(
            engine.splice_utf16(0, 0, "123456789"),
            Err(RejectReason::LimitExceeded(LimitKind::RenderedText))
        );
        assert_eq!(engine.heads().unwrap(), heads);
        assert_eq!(engine.current_text().unwrap(), "");
    }

    #[test]
    fn doc_engine_limit_unresolved_changes() {
        let creator = actor("0c");
        let init_bytes = init(&creator);
        let author = actor("ab");
        let mut writer = open(&init_bytes, &creator, &author);
        let first = writer.splice_utf16(0, 0, "a").unwrap().unwrap();
        let second = writer.splice_utf16(1, 0, "b").unwrap().unwrap();
        let third = writer.splice_utf16(2, 0, "c").unwrap().unwrap();

        let limits = Limits {
            max_unresolved_changes: 1,
            ..Limits::default()
        };
        let mut replica =
            DocumentEngine::open_with_limits(&init_bytes, &creator, actor("ac"), limits).unwrap();
        match replica.ingest(&second.bytes, &author) {
            IngestOutcome::Unresolved { missing } => assert_eq!(missing, vec![first.hash]),
            other => panic!("expected unresolved, got {other:?}"),
        }
        assert_eq!(
            replica.ingest(&third.bytes, &author),
            IngestOutcome::Rejected(RejectReason::LimitExceeded(LimitKind::UnresolvedChanges))
        );
        assert_eq!(replica.current_text().unwrap(), "");
    }

    #[test]
    fn doc_engine_pending_changes_do_not_use_the_accepted_change_budget() {
        let creator = actor("0e");
        let init_bytes = init(&creator);
        let author = actor("af");
        let mut writer = open(&init_bytes, &creator, &author);
        let first = writer.splice_utf16(0, 0, "a").unwrap().unwrap();
        let second = writer.splice_utf16(1, 0, "b").unwrap().unwrap();
        let mut reader = DocumentEngine::open_with_limits(
            &init_bytes,
            &creator,
            actor("b0"),
            Limits {
                max_changes: 2,
                ..Limits::default()
            },
        )
        .unwrap();
        assert_eq!(
            reader.ingest(&second.bytes, &author),
            IngestOutcome::Unresolved { missing: vec![first.hash] }
        );
        assert!(matches!(
            reader.ingest(&first.bytes, &author),
            IngestOutcome::Applied { .. }
        ));
        assert_eq!(reader.current_text().unwrap(), "a");
        assert_eq!(reader.pending_changes(), 1);
    }

    #[test]
    fn doc_engine_cursor_survives_remote_insert() {
        let creator = actor("0d");
        let init_bytes = init(&creator);
        let local = actor("ad");
        let mut engine = open(&init_bytes, &creator, &local);
        engine.splice_utf16(0, 0, "a\u{1f600}b").unwrap().unwrap();
        let cursor = engine.cursor_at(1).unwrap();
        let before = engine.current_text().unwrap();
        let heads = engine.heads().unwrap();

        let remote_actor = actor("ae");
        let mut remote = open(&init_bytes, &creator, &remote_actor);
        let remote_change = remote.splice_utf16(0, 0, "X").unwrap().unwrap();
        assert!(matches!(
            engine.ingest(&remote_change.bytes, &remote_actor),
            IngestOutcome::Applied { .. }
        ));

        assert_eq!(engine.current_text().unwrap(), "Xa\u{1f600}b");
        assert_eq!(engine.text_at(&heads).unwrap(), before);
        assert_eq!(engine.cursor_position(&cursor).unwrap(), 2);
    }
}
