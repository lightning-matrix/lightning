//! Deterministic reducer for one joined shared-playback session. The caller
//! injects monotonic milliseconds; no event timestamp extends a live lease.

#![allow(dead_code)]

use std::collections::{BTreeMap, HashMap, HashSet, VecDeque};

use serde_json::{json, Value};

use crate::productevents::{admit_incoming, ProductEventKind, Refusal};

pub(crate) const SESSION_MAX_MS: u64 = 4 * 60 * 60 * 1000;
pub(crate) const MAX_CLOCK: u64 = 1_000_000;
pub(crate) const LEASE_MS: u64 = 20_000;
pub(crate) const CHALLENGE_TTL_MS: u64 = 10_000;
pub(crate) const REQUEST_INTERVAL_MS: u64 = 5_000;
pub(crate) const SAMPLE_INTERVAL_MS: u64 = 1_000;
pub(crate) const HEARTBEAT_INTERVAL_MS: u64 = 5_000;
pub(crate) const MAX_BOOTSTRAP_ATTEMPTS: u8 = 3;
pub(crate) const MAX_CANDIDATES: usize = 64;
pub(crate) const MAX_SEEN_IDS: usize = 4096;
pub(crate) const MAX_CHALLENGES: usize = 32;
pub(crate) const MAX_CHALLENGES_PER_USER: usize = 4;
pub(crate) const MAX_REPLIES: usize = 8;
pub(crate) const MAX_BASE_SAMPLE_BYTES: usize = 1024;
pub(crate) const MAX_REPLY_BYTES: usize = 352;
pub(crate) const MAX_SAMPLE_BYTES: usize = 4096;
pub(crate) const MAX_USER_ID_BYTES: usize = 255;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum PlaybackError {
    Schema(Refusal),
    WrongRoom,
    WrongSession,
    WrongRevision,
    WrongStamp,
    StaleSample,
    ForgedSender,
    InvalidReplies,
    InvalidNonce,
    InvalidControlId,
    StaleNonce,
    WrongAccount,
    StaleConsent,
    DuplicateReply,
    NotArmed,
    NoWinner,
    Ended,
    ClockExhausted,
    RateLimited,
    AttemptsExhausted,
    QueueFull,
}

impl PlaybackError {
    #[cfg(test)]
    pub(crate) const fn label(self) -> &'static str {
        match self {
            Self::Schema(Refusal::UnknownType) => "schema_unknown_type",
            Self::Schema(Refusal::StateEvent) => "schema_state_event",
            Self::Schema(Refusal::UnsupportedVersion) => "schema_unsupported_version",
            Self::Schema(Refusal::InvalidContent) => "schema_invalid_content",
            Self::Schema(Refusal::InvalidRoomId) => "schema_invalid_room_id",
            Self::Schema(Refusal::InvalidEventId) => "schema_invalid_event_id",
            Self::Schema(Refusal::Oversized) => "schema_oversized",
            Self::Schema(Refusal::NotJoined) => "schema_not_joined",
            Self::Schema(Refusal::MissingTransactionId) => "schema_missing_transaction_id",
            Self::Schema(Refusal::InvalidTransactionId) => "schema_invalid_transaction_id",
            Self::Schema(Refusal::PlaintextInEncryptedRoom) => "schema_plaintext",
            Self::WrongRoom => "wrong_room",
            Self::WrongSession => "wrong_session",
            Self::WrongRevision => "wrong_revision",
            Self::WrongStamp => "wrong_stamp",
            Self::StaleSample => "stale_sample",
            Self::ForgedSender => "forged_sender",
            Self::InvalidReplies => "invalid_replies",
            Self::InvalidNonce => "invalid_nonce",
            Self::InvalidControlId => "invalid_control_id",
            Self::StaleNonce => "stale_nonce",
            Self::WrongAccount => "wrong_account",
            Self::StaleConsent => "stale_consent",
            Self::DuplicateReply => "duplicate_reply",
            Self::NotArmed => "not_armed",
            Self::NoWinner => "no_winner",
            Self::Ended => "ended",
            Self::ClockExhausted => "clock_exhausted",
            Self::RateLimited => "rate_limited",
            Self::AttemptsExhausted => "attempts_exhausted",
            Self::QueueFull => "queue_full",
        }
    }
}

/// Logical control stamp. Ordering is the protocol ordering.
#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub(crate) struct Stamp {
    pub(crate) clock: u64,
    pub(crate) sender: String,
    pub(crate) control_id: String,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct Session {
    pub(crate) room_id: String,
    pub(crate) session_id: String,
    pub(crate) source_event_id: String,
    pub(crate) source_revision: String,
    pub(crate) max_duration_ms: u64,
}

impl Session {
    pub(crate) fn from_event(
        room_id: &str,
        session_id: &str,
        room_encrypted: bool,
        event_encrypted: bool,
        content: &Value,
    ) -> Result<Self, PlaybackError> {
        admit_incoming(
            ProductEventKind::PlaybackSession.event_type(),
            room_encrypted,
            event_encrypted,
            content,
        )
        .map_err(PlaybackError::Schema)?;
        let object = content
            .as_object()
            .ok_or(PlaybackError::Schema(Refusal::InvalidContent))?;
        let field = |key: &str| {
            object
                .get(key)
                .and_then(Value::as_str)
                .map(ToOwned::to_owned)
                .ok_or(PlaybackError::Schema(Refusal::InvalidContent))
        };
        let max_duration_ms = object
            .get("max_duration_ms")
            .and_then(Value::as_u64)
            .filter(|value| (1..=SESSION_MAX_MS).contains(value))
            .ok_or(PlaybackError::Schema(Refusal::InvalidContent))?;
        Ok(Self {
            room_id: room_id.to_owned(),
            session_id: session_id.to_owned(),
            source_event_id: field("source_event_id")?,
            source_revision: field("source_revision")?,
            max_duration_ms,
        })
    }
}

#[derive(Clone, Copy, Debug)]
pub(crate) struct Incoming<'a> {
    pub(crate) event_type: &'a str,
    pub(crate) room_id: &'a str,
    pub(crate) event_id: &'a str,
    pub(crate) sender: &'a str,
    pub(crate) room_encrypted: bool,
    pub(crate) event_encrypted: bool,
    pub(crate) from_history: bool,
    pub(crate) content: &'a Value,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct Ingest {
    pub(crate) applied: bool,
    pub(crate) renewed_lease: bool,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct LogicalState {
    pub(crate) session_id: String,
    pub(crate) source_revision: String,
    pub(crate) ended: bool,
    pub(crate) winning: Option<Stamp>,
    pub(crate) position_ms: u64,
    pub(crate) remote_playing: bool,
    pub(crate) playing: bool,
    pub(crate) lease_live: bool,
    pub(crate) follow_armed: bool,
    pub(crate) last_sample_seq: Option<u64>,
    pub(crate) session_expired: bool,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct Reply {
    pub(crate) request_id: String,
    pub(crate) requester_user_id: String,
}

#[derive(Clone, Debug, PartialEq, Eq)]
struct Control {
    stamp: Stamp,
    event_id: String,
    position_ms: u64,
    playing: bool,
    end: bool,
}

#[derive(Default, Debug)]
struct SeenSet {
    set: HashSet<String>,
    order: VecDeque<String>,
}

impl SeenSet {
    fn insert(&mut self, id: &str) -> bool {
        if !self.set.insert(id.to_owned()) {
            return false;
        }
        self.order.push_back(id.to_owned());
        while self.order.len() > MAX_SEEN_IDS {
            if let Some(oldest) = self.order.pop_front() {
                self.set.remove(&oldest);
            }
        }
        true
    }

    fn contains(&self, id: &str) -> bool {
        self.set.contains(id)
    }

    fn len(&self) -> usize {
        self.set.len()
    }
}

#[derive(Clone, Debug)]
struct Outstanding {
    nonce: String,
    stamp: Stamp,
    account: String,
    account_generation: u64,
    consent_generation: u64,
    sent_at: u64,
}

#[derive(Clone, Debug, Default)]
struct Bucket {
    tokens_milli: u64,
    updated_at: u64,
}

#[derive(Clone, Debug)]
struct Challenge {
    nonce: String,
    requester: String,
    received_at: u64,
}

/// Bounded controller-side reply queue. One outgoing sample per second and at
/// most eight replies per sample, taken round-robin between requesters.
#[derive(Default, Debug)]
pub(crate) struct ReplyBatcher {
    stamp: Option<Stamp>,
    users: VecDeque<String>,
    queues: HashMap<String, VecDeque<Challenge>>,
    buckets: HashMap<String, Bucket>,
    seen: SeenSet,
    last_emit: Option<u64>,
}

impl ReplyBatcher {
    pub(crate) fn stamp(&self) -> Option<&Stamp> {
        self.stamp.as_ref()
    }

    pub(crate) fn set_stamp(&mut self, stamp: Option<Stamp>) {
        if self.stamp != stamp {
            self.stamp = stamp;
            self.retire();
        }
    }

    fn retire(&mut self) {
        self.users.clear();
        self.queues.clear();
        self.buckets.clear();
    }

    pub(crate) fn admit(
        &mut self,
        nonce: &str,
        requester: &str,
        stamp: &Stamp,
        now: u64,
    ) -> Result<bool, PlaybackError> {
        if self.stamp.as_ref() != Some(stamp) {
            return Err(PlaybackError::WrongStamp);
        }
        if !is_lower_hex(nonce, 32) {
            return Err(PlaybackError::InvalidNonce);
        }
        if requester.is_empty() || requester.len() > MAX_USER_ID_BYTES {
            return Err(PlaybackError::InvalidReplies);
        }
        let reply_bytes = serde_json::to_vec(&json!({
            "request_id": nonce,
            "requester_user_id": requester,
        }))
        .map_err(|_| PlaybackError::InvalidReplies)?;
        if reply_bytes.len() > MAX_REPLY_BYTES {
            return Err(PlaybackError::InvalidReplies);
        }
        let request_key = format!("{nonce}:{requester}");
        if self.seen.contains(&request_key) {
            return Ok(false);
        }
        self.expire(now);
        let total: usize = self.queues.values().map(VecDeque::len).sum();
        let per_user = self.queues.get(requester).map(VecDeque::len).unwrap_or(0);
        if total >= MAX_CHALLENGES || per_user >= MAX_CHALLENGES_PER_USER {
            return Err(PlaybackError::QueueFull);
        }
        let bucket = self
            .buckets
            .entry(requester.to_owned())
            .or_insert_with(|| Bucket {
                tokens_milli: (MAX_CHALLENGES_PER_USER as u64) * 1000,
                updated_at: now,
            });
        let elapsed = now.saturating_sub(bucket.updated_at);
        bucket.tokens_milli = bucket
            .tokens_milli
            .saturating_add(elapsed)
            .min((MAX_CHALLENGES_PER_USER as u64) * 1000);
        bucket.updated_at = now;
        if bucket.tokens_milli < 1000 {
            return Err(PlaybackError::RateLimited);
        }
        bucket.tokens_milli -= 1000;
        if !self.queues.contains_key(requester) {
            self.users.push_back(requester.to_owned());
        }
        self.queues
            .entry(requester.to_owned())
            .or_default()
            .push_back(Challenge {
                nonce: nonce.to_owned(),
                requester: requester.to_owned(),
                received_at: now,
            });
        self.seen.insert(&request_key);
        Ok(true)
    }

    pub(crate) fn expire(&mut self, now: u64) {
        self.buckets
            .retain(|_, bucket| now.saturating_sub(bucket.updated_at) < CHALLENGE_TTL_MS);
        let mut empty = Vec::new();
        for (user, queue) in self.queues.iter_mut() {
            while queue.front().is_some_and(|challenge| {
                now >= challenge.received_at.saturating_add(CHALLENGE_TTL_MS)
            }) {
                queue.pop_front();
            }
            if queue.is_empty() {
                empty.push(user.clone());
            }
        }
        if empty.is_empty() {
            return;
        }
        for user in empty {
            self.queues.remove(&user);
            self.users.retain(|current| current != &user);
        }
    }

    pub(crate) fn last_emit(&self) -> Option<u64> {
        self.last_emit
    }

    pub(crate) fn can_emit(&self, now: u64) -> bool {
        self.last_emit
            .is_none_or(|last| now.saturating_sub(last) >= SAMPLE_INTERVAL_MS)
    }

    /// Returns the replies due in this one-second slot, if any. A reply stays
    /// queued unless `fits` accepts the batch that would carry it.
    pub(crate) fn take_batch(
        &mut self,
        now: u64,
        fits: impl Fn(&[Reply]) -> bool,
    ) -> Option<Vec<Reply>> {
        self.expire(now);
        if self.queues.is_empty() {
            return None;
        }
        if !self.can_emit(now) {
            return None;
        }
        let mut replies: Vec<Reply> = Vec::new();
        while replies.len() < MAX_REPLIES && !self.users.is_empty() {
            let user = self.users.pop_front().expect("checked not empty");
            let next = self
                .queues
                .get(&user)
                .and_then(|queue| queue.front())
                .map(|challenge| Reply {
                    request_id: challenge.nonce.clone(),
                    requester_user_id: challenge.requester.clone(),
                });
            let Some(reply) = next else {
                self.queues.remove(&user);
                continue;
            };
            replies.push(reply);
            if !fits(&replies) {
                replies.pop();
                self.users.push_front(user);
                break;
            }
            let queue = self.queues.get_mut(&user).expect("front was present");
            queue.pop_front();
            if queue.is_empty() {
                self.queues.remove(&user);
            } else {
                self.users.push_back(user);
            }
        }
        if replies.is_empty() {
            return None;
        }
        self.last_emit = Some(now);
        Some(replies)
    }

    pub(crate) fn pending_count(&self) -> usize {
        self.queues.values().map(VecDeque::len).sum()
    }

    pub(crate) fn pending_for(&self, user: &str) -> usize {
        self.queues.get(user).map(VecDeque::len).unwrap_or(0)
    }

    pub(crate) fn note_emit(&mut self, now: u64) {
        self.last_emit = Some(now);
    }
}

pub(crate) struct PlaybackReducer {
    session: Session,
    account: String,
    account_generation: u64,
    controls: BTreeMap<Stamp, Control>,
    seen: SeenSet,
    position_ms: u64,
    remote_playing: bool,
    last_sample_seq: Option<u64>,
    last_sample_event: Option<String>,
    follow_armed: bool,
    consent_generation: u64,
    lease_until: Option<u64>,
    lease_live: bool,
    outstanding: Option<Outstanding>,
    last_request_at: Option<u64>,
    bootstrap_attempts: u8,
    used_nonces: SeenSet,
    joined_at: Option<u64>,
    session_expired: bool,
    heartbeat_seq: u64,
    last_heartbeat_at: Option<u64>,
    batcher: ReplyBatcher,
}

impl PlaybackReducer {
    pub(crate) fn new(session: Session, account: String, account_generation: u64) -> Self {
        Self {
            session,
            account,
            account_generation,
            controls: BTreeMap::new(),
            seen: SeenSet::default(),
            position_ms: 0,
            remote_playing: false,
            last_sample_seq: None,
            last_sample_event: None,
            follow_armed: false,
            consent_generation: 0,
            lease_until: None,
            lease_live: false,
            outstanding: None,
            last_request_at: None,
            bootstrap_attempts: 0,
            used_nonces: SeenSet::default(),
            joined_at: None,
            session_expired: false,
            heartbeat_seq: 0,
            last_heartbeat_at: None,
            batcher: ReplyBatcher::default(),
        }
    }

    pub(crate) fn session(&self) -> &Session {
        &self.session
    }

    pub(crate) fn join(&mut self, now: u64) {
        self.joined_at = Some(now);
        self.session_expired = false;
    }

    pub(crate) fn state(&self) -> LogicalState {
        let winner = self.controls.values().next_back();
        let ended = winner.is_some_and(|control| control.end);
        LogicalState {
            session_id: self.session.session_id.clone(),
            source_revision: self.session.source_revision.clone(),
            ended,
            winning: winner.map(|control| control.stamp.clone()),
            position_ms: self.position_ms,
            remote_playing: self.remote_playing,
            playing: self.follow_armed
                && self.lease_live
                && self.remote_playing
                && !ended
                && !self.session_expired,
            lease_live: self.lease_live && !ended && !self.session_expired,
            follow_armed: self.follow_armed && !self.session_expired,
            last_sample_seq: self.last_sample_seq,
            session_expired: self.session_expired,
        }
    }

    pub(crate) fn candidate_count(&self) -> usize {
        self.controls.len()
    }

    pub(crate) fn seen_count(&self) -> usize {
        self.seen.len()
    }

    pub(crate) fn lease_deadline_ms(&self) -> Option<u64> {
        self.lease_until
    }

    pub(crate) fn next_local_clock(&self) -> Option<u64> {
        let observed = self
            .controls
            .keys()
            .next_back()
            .map(|stamp| stamp.clock)
            .unwrap_or(0);
        (observed < MAX_CLOCK).then(|| observed + 1)
    }

    /// Builds a local Play/Pause/Seek snapshot at max observed clock + 1.
    /// Applying it stays the caller's send/echo step; this never emits a
    /// remote control on its own.
    pub(crate) fn local_control_content(
        &self,
        control_id: &str,
        position_ms: u64,
        playing: bool,
    ) -> Result<Value, PlaybackError> {
        if !is_lower_hex(control_id, 32) {
            return Err(PlaybackError::InvalidControlId);
        }
        let clock = self
            .next_local_clock()
            .ok_or(PlaybackError::ClockExhausted)?;
        Ok(json!({
            "v": 1,
            "kind": "control",
            "clock": clock,
            "control_id": control_id,
            "source_revision": self.session.source_revision,
            "position_ms": clamp_position(position_ms, self.session.max_duration_ms),
            "playing": playing,
            "rate_milli": 1000,
            "m.relates_to": { "rel_type": "m.reference", "event_id": self.session.session_id },
        }))
    }

    pub(crate) fn local_end_content(&self, control_id: &str) -> Result<Value, PlaybackError> {
        if !is_lower_hex(control_id, 32) {
            return Err(PlaybackError::InvalidControlId);
        }
        let clock = self
            .next_local_clock()
            .ok_or(PlaybackError::ClockExhausted)?;
        Ok(json!({
            "v": 1,
            "kind": "end",
            "clock": clock,
            "control_id": control_id,
            "source_revision": self.session.source_revision,
            "m.relates_to": { "rel_type": "m.reference", "event_id": self.session.session_id },
        }))
    }

    pub(crate) fn arm_follow(&mut self) {
        self.follow_armed = true;
        self.consent_generation = self.consent_generation.wrapping_add(1);
        self.outstanding = None;
        self.lease_live = false;
        self.lease_until = None;
    }

    pub(crate) fn revoke_follow(&mut self) {
        self.follow_armed = false;
        self.consent_generation = self.consent_generation.wrapping_add(1);
        self.outstanding = None;
        self.lease_live = false;
        self.lease_until = None;
    }

    pub(crate) fn switch_account(&mut self, account: &str, generation: u64) {
        if self.account == account && self.account_generation == generation {
            return;
        }
        self.account = account.to_owned();
        self.account_generation = generation;
        self.controls.clear();
        self.seen = SeenSet::default();
        self.used_nonces = SeenSet::default();
        self.position_ms = 0;
        self.remote_playing = false;
        self.last_sample_seq = None;
        self.last_sample_event = None;
        self.follow_armed = false;
        self.consent_generation = self.consent_generation.wrapping_add(1);
        self.lease_until = None;
        self.lease_live = false;
        self.outstanding = None;
        self.last_request_at = None;
        self.bootstrap_attempts = 0;
        self.heartbeat_seq = 0;
        self.last_heartbeat_at = None;
        self.batcher = ReplyBatcher::default();
    }

    /// Starts one explicit Join/resync: fresh nonce budget, paused playback.
    pub(crate) fn begin_resync(&mut self, now: u64) -> Result<(), PlaybackError> {
        self.tick(now);
        if self.session_expired {
            return Err(PlaybackError::Ended);
        }
        if !self.follow_armed {
            return Err(PlaybackError::NotArmed);
        }
        self.outstanding = None;
        self.last_request_at = None;
        self.bootstrap_attempts = 0;
        self.lease_live = false;
        self.lease_until = None;
        Ok(())
    }

    pub(crate) fn issue_request(&mut self, nonce: &str, now: u64) -> Result<Value, PlaybackError> {
        self.tick(now);
        if self.session_expired {
            return Err(PlaybackError::Ended);
        }
        if !self.follow_armed {
            return Err(PlaybackError::NotArmed);
        }
        if !is_lower_hex(nonce, 32) {
            return Err(PlaybackError::InvalidNonce);
        }
        let winner = self
            .controls
            .values()
            .next_back()
            .filter(|control| !control.end)
            .map(|control| control.stamp.clone())
            .ok_or(PlaybackError::NoWinner)?;
        if self.bootstrap_attempts >= MAX_BOOTSTRAP_ATTEMPTS {
            return Err(PlaybackError::AttemptsExhausted);
        }
        if let Some(last) = self.last_request_at {
            if now.saturating_sub(last) < REQUEST_INTERVAL_MS {
                return Err(PlaybackError::RateLimited);
            }
        }
        self.bootstrap_attempts = self.bootstrap_attempts.saturating_add(1);
        self.last_request_at = Some(now);
        self.outstanding = Some(Outstanding {
            nonce: nonce.to_owned(),
            stamp: winner.clone(),
            account: self.account.clone(),
            account_generation: self.account_generation,
            consent_generation: self.consent_generation,
            sent_at: now,
        });
        Ok(json!({
            "v": 1,
            "kind": "request_sample",
            "clock": winner.clock,
            "control_id": winner.control_id,
            "source_revision": self.session.source_revision,
            "nonce": nonce,
            "m.relates_to": { "rel_type": "m.reference", "event_id": self.session.session_id },
        }))
    }

    pub(crate) fn due_sample(&mut self, now: u64) -> Option<Vec<Reply>> {
        self.tick(now);
        self.batcher.take_batch(now, |_| true)
    }

    pub(crate) fn pending_replies(&self) -> usize {
        self.batcher.pending_count()
    }

    /// Emits one outgoing sample at most per second: queued replies first,
    /// otherwise a heartbeat only while this account owns the winning playing
    /// control. A paused winner still answers queued requests. A winner change
    /// resets the sequence and the heartbeat.
    pub(crate) fn due_local_sample(&mut self, now: u64, position_ms: u64) -> Option<Value> {
        self.tick(now);
        if self.session_expired {
            return None;
        }
        let winner = self.controls.values().next_back()?.clone();
        if winner.end || winner.stamp.sender != self.account {
            return None;
        }
        if !self.batcher.can_emit(now) {
            return None;
        }
        let heartbeat_due = winner.playing
            && match self.last_heartbeat_at {
                Some(last) => now.saturating_sub(last) >= HEARTBEAT_INTERVAL_MS,
                None => {
                    self.last_heartbeat_at = Some(now);
                    false
                }
            };
        let seq = self.heartbeat_seq.wrapping_add(1);
        let position = clamp_position(position_ms, self.session.max_duration_ms);
        let base = sample_base(&self.session, &winner.stamp, seq, position, winner.playing);
        if !sample_fits(&base, &[]) {
            return None;
        }
        let replies = self
            .batcher
            .take_batch(now, |batch| sample_fits(&base, batch))
            .unwrap_or_default();
        if replies.is_empty() && !heartbeat_due {
            return None;
        }
        let value = sample_value(&base, &replies);
        self.heartbeat_seq = seq;
        if self.batcher.last_emit().is_none_or(|last| last != now) {
            self.batcher.note_emit(now);
        }
        self.last_heartbeat_at = Some(now);
        Some(value)
    }

    pub(crate) fn tick(&mut self, now: u64) {
        if let Some(joined) = self.joined_at {
            if now.saturating_sub(joined) >= self.session.max_duration_ms {
                self.session_expired = true;
                self.follow_armed = false;
                self.lease_live = false;
                self.lease_until = None;
                self.outstanding = None;
                self.batcher.retire();
            }
        }
        if let Some(deadline) = self.lease_until {
            if now >= deadline {
                self.lease_until = None;
                self.lease_live = false;
                self.follow_armed = false;
                self.consent_generation = self.consent_generation.wrapping_add(1);
            }
        }
        let challenge_expired = self
            .outstanding
            .as_ref()
            .is_some_and(|outstanding| now > outstanding.sent_at.saturating_add(CHALLENGE_TTL_MS));
        if challenge_expired {
            self.outstanding = None;
        }
        self.batcher.expire(now);
    }

    pub(crate) fn ingest(
        &mut self,
        incoming: Incoming<'_>,
        now: u64,
    ) -> Result<Ingest, PlaybackError> {
        self.tick(now);
        let kind = admit_incoming(
            incoming.event_type,
            incoming.room_encrypted,
            incoming.event_encrypted,
            incoming.content,
        )
        .map_err(PlaybackError::Schema)?;
        if kind != ProductEventKind::Playback {
            return Err(PlaybackError::WrongSession);
        }
        if incoming.room_id != self.session.room_id {
            return Err(PlaybackError::WrongRoom);
        }
        let object = incoming
            .content
            .as_object()
            .ok_or(PlaybackError::Schema(Refusal::InvalidContent))?;
        let relation = object
            .get("m.relates_to")
            .and_then(Value::as_object)
            .ok_or(PlaybackError::Schema(Refusal::InvalidEventId))?;
        if relation.get("event_id").and_then(Value::as_str)
            != Some(self.session.session_id.as_str())
        {
            return Err(PlaybackError::WrongSession);
        }
        if object.get("source_revision").and_then(Value::as_str)
            != Some(self.session.source_revision.as_str())
        {
            return Err(PlaybackError::WrongRevision);
        }
        if !self.seen.insert(incoming.event_id) {
            return Ok(Ingest::default());
        }
        let clock = object
            .get("clock")
            .and_then(Value::as_u64)
            .ok_or(PlaybackError::Schema(Refusal::InvalidContent))?;
        let control_id = object
            .get("control_id")
            .and_then(Value::as_str)
            .ok_or(PlaybackError::Schema(Refusal::InvalidContent))?;
        let stamp = Stamp {
            clock,
            sender: incoming.sender.to_owned(),
            control_id: control_id.to_owned(),
        };
        match object.get("kind").and_then(Value::as_str) {
            Some("control") => {
                let position_ms = position_ms(object)?;
                let playing = playing(object)?;
                self.apply_control(
                    stamp,
                    incoming.event_id.to_owned(),
                    position_ms,
                    playing,
                    false,
                    now,
                )
            }
            Some("end") => {
                self.apply_control(stamp, incoming.event_id.to_owned(), 0, false, true, now)
            }
            Some("sample") => {
                let position_ms = position_ms(object)?;
                let playing = playing(object)?;
                let sample_seq = object
                    .get("sample_seq")
                    .and_then(Value::as_u64)
                    .ok_or(PlaybackError::Schema(Refusal::InvalidContent))?;
                let replies = sample_replies(object)?;
                self.apply_sample(
                    stamp,
                    incoming.event_id.to_owned(),
                    sample_seq,
                    position_ms,
                    playing,
                    &replies,
                    incoming.from_history,
                    now,
                )
            }
            Some("request_sample") => {
                let nonce = object
                    .get("nonce")
                    .and_then(Value::as_str)
                    .ok_or(PlaybackError::Schema(Refusal::InvalidContent))?;
                self.apply_request(clock, control_id, nonce, incoming.sender, now)
            }
            _ => Err(PlaybackError::Schema(Refusal::InvalidContent)),
        }
    }

    fn apply_control(
        &mut self,
        stamp: Stamp,
        event_id: String,
        position_ms: u64,
        playing: bool,
        end: bool,
        now: u64,
    ) -> Result<Ingest, PlaybackError> {
        if let Some(existing) = self.controls.get(&stamp) {
            if existing.event_id <= event_id {
                return Ok(Ingest::default());
            }
        }
        let before = self.controls.values().next_back().cloned();
        self.controls.insert(
            stamp.clone(),
            Control {
                stamp,
                event_id,
                position_ms: clamp_position(position_ms, self.session.max_duration_ms),
                playing,
                end,
            },
        );
        while self.controls.len() > MAX_CANDIDATES {
            if let Some(oldest) = self.controls.keys().next().cloned() {
                self.controls.remove(&oldest);
            }
        }
        let after = self.controls.values().next_back().cloned();
        if after != before {
            self.last_sample_seq = None;
            self.last_sample_event = None;
            self.heartbeat_seq = 0;
            self.last_heartbeat_at = None;
            self.outstanding = None;
            self.lease_until = None;
            self.lease_live = false;
            if let Some(winner) = &after {
                self.position_ms = winner.position_ms;
                self.remote_playing = winner.playing;
                self.batcher.set_stamp(Some(winner.stamp.clone()));
                if winner.stamp.sender == self.account && winner.playing {
                    self.last_heartbeat_at = Some(now);
                }
                if winner.end {
                    self.follow_armed = false;
                    self.consent_generation = self.consent_generation.wrapping_add(1);
                }
            } else {
                self.position_ms = 0;
                self.remote_playing = false;
                self.batcher.set_stamp(None);
            }
        }
        Ok(Ingest {
            applied: true,
            renewed_lease: false,
        })
    }

    #[allow(clippy::too_many_arguments)]
    fn apply_sample(
        &mut self,
        stamp: Stamp,
        event_id: String,
        sample_seq: u64,
        position_ms: u64,
        playing: bool,
        replies: &[Reply],
        from_history: bool,
        now: u64,
    ) -> Result<Ingest, PlaybackError> {
        let winner = self
            .controls
            .values()
            .next_back()
            .cloned()
            .ok_or(PlaybackError::NoWinner)?;
        if winner.end {
            return Err(PlaybackError::Ended);
        }
        if stamp.sender != winner.stamp.sender {
            return Err(PlaybackError::ForgedSender);
        }
        if stamp != winner.stamp {
            return Err(PlaybackError::WrongStamp);
        }
        let renewed = self.accept_replies(replies, &stamp, now, from_history)?;
        let apply = match (self.last_sample_seq, sample_seq) {
            (Some(last), seq) if seq < last => false,
            (Some(last), seq) if seq == last => match &self.last_sample_event {
                Some(previous) => event_id < *previous,
                None => false,
            },
            _ => true,
        };
        if apply {
            self.position_ms = clamp_position(position_ms, self.session.max_duration_ms);
            self.remote_playing = playing;
            self.last_sample_seq = Some(sample_seq);
            self.last_sample_event = Some(event_id);
        }
        Ok(Ingest {
            applied: apply,
            renewed_lease: renewed,
        })
    }

    fn accept_replies(
        &mut self,
        replies: &[Reply],
        stamp: &Stamp,
        now: u64,
        from_history: bool,
    ) -> Result<bool, PlaybackError> {
        if from_history {
            return Ok(false);
        }
        // A batch can include earlier attempts from the same requester.
        let matching = self.outstanding.as_ref().and_then(|outstanding| {
            replies.iter().find(|reply| {
                reply.request_id == outstanding.nonce && reply.requester_user_id == self.account
            })
        });
        for reply in matching.map(std::slice::from_ref).unwrap_or(replies) {
            let Some(outstanding) = self.outstanding.clone() else {
                if reply.requester_user_id == self.account {
                    return Err(if self.used_nonces.contains(&reply.request_id) {
                        PlaybackError::DuplicateReply
                    } else {
                        PlaybackError::StaleNonce
                    });
                }
                continue;
            };
            if reply.request_id != outstanding.nonce {
                if reply.requester_user_id == self.account {
                    return Err(if self.used_nonces.contains(&reply.request_id) {
                        PlaybackError::DuplicateReply
                    } else {
                        PlaybackError::StaleNonce
                    });
                }
                continue;
            }
            if reply.requester_user_id != self.account {
                return Err(PlaybackError::WrongAccount);
            }
            if outstanding.account != self.account
                || outstanding.account_generation != self.account_generation
            {
                return Err(PlaybackError::WrongAccount);
            }
            if outstanding.consent_generation != self.consent_generation || !self.follow_armed {
                return Err(PlaybackError::StaleConsent);
            }
            if outstanding.stamp != *stamp {
                return Err(PlaybackError::WrongStamp);
            }
            if now > outstanding.sent_at.saturating_add(CHALLENGE_TTL_MS) {
                return Err(PlaybackError::StaleNonce);
            }
            self.used_nonces.insert(&outstanding.nonce);
            self.outstanding = None;
            self.lease_until = Some(now.saturating_add(LEASE_MS));
            self.lease_live = true;
            self.bootstrap_attempts = 0;
            return Ok(true);
        }
        Ok(false)
    }

    fn apply_request(
        &mut self,
        clock: u64,
        control_id: &str,
        nonce: &str,
        sender: &str,
        now: u64,
    ) -> Result<Ingest, PlaybackError> {
        if self.session_expired {
            return Err(PlaybackError::Ended);
        }
        let Some(winner) = self.controls.values().next_back().cloned() else {
            return Ok(Ingest::default());
        };
        if winner.end
            || winner.stamp.sender != self.account
            || clock != winner.stamp.clock
            || control_id != winner.stamp.control_id
        {
            return Ok(Ingest::default());
        }
        let stamp = winner.stamp;
        let accepted = self.batcher.admit(nonce, sender, &stamp, now)?;
        Ok(Ingest {
            applied: accepted,
            renewed_lease: false,
        })
    }
}

fn position_ms(object: &serde_json::Map<String, Value>) -> Result<u64, PlaybackError> {
    object
        .get("position_ms")
        .and_then(Value::as_u64)
        .map(|value| value.min(SESSION_MAX_MS))
        .ok_or(PlaybackError::Schema(Refusal::InvalidContent))
}

fn playing(object: &serde_json::Map<String, Value>) -> Result<bool, PlaybackError> {
    object
        .get("playing")
        .and_then(Value::as_bool)
        .ok_or(PlaybackError::Schema(Refusal::InvalidContent))
}

fn clamp_position(value: u64, max_duration_ms: u64) -> u64 {
    value.min(max_duration_ms).min(SESSION_MAX_MS)
}

pub(crate) fn validate_sample_size(object: &serde_json::Map<String, Value>) -> Result<(), Refusal> {
    let mut base = object.clone();
    base.remove("replies");
    let base_bytes = serde_json::to_vec(&base).map_err(|_| Refusal::InvalidContent)?;
    let whole_bytes = serde_json::to_vec(object).map_err(|_| Refusal::InvalidContent)?;
    if base_bytes.len() > MAX_BASE_SAMPLE_BYTES || whole_bytes.len() > MAX_SAMPLE_BYTES {
        return Err(Refusal::Oversized);
    }
    Ok(())
}

pub(crate) fn sample_replies(
    object: &serde_json::Map<String, Value>,
) -> Result<Vec<Reply>, PlaybackError> {
    let Some(list) = object.get("replies") else {
        return Ok(Vec::new());
    };
    let list = list.as_array().ok_or(PlaybackError::InvalidReplies)?;
    if list.len() > MAX_REPLIES {
        return Err(PlaybackError::InvalidReplies);
    }
    let mut replies = Vec::with_capacity(list.len());
    for entry in list {
        let entry = entry.as_object().ok_or(PlaybackError::InvalidReplies)?;
        let request_id = entry
            .get("request_id")
            .and_then(Value::as_str)
            .ok_or(PlaybackError::InvalidReplies)?;
        if !is_lower_hex(request_id, 32) {
            return Err(PlaybackError::InvalidNonce);
        }
        let requester = entry
            .get("requester_user_id")
            .and_then(Value::as_str)
            .ok_or(PlaybackError::InvalidReplies)?;
        if requester.len() > MAX_USER_ID_BYTES
            || matrix_sdk::ruma::UserId::parse(requester).is_err()
        {
            return Err(PlaybackError::InvalidReplies);
        }
        let entry_bytes = serde_json::to_vec(&Value::Object(entry.clone()))
            .map_err(|_| PlaybackError::Schema(Refusal::InvalidContent))?;
        if entry_bytes.len() > MAX_REPLY_BYTES {
            return Err(PlaybackError::Schema(Refusal::Oversized));
        }
        if entry.len() != 2 {
            return Err(PlaybackError::InvalidReplies);
        }
        replies.push(Reply {
            request_id: request_id.to_owned(),
            requester_user_id: requester.to_owned(),
        });
    }
    Ok(replies)
}

fn sample_base(
    session: &Session,
    stamp: &Stamp,
    sample_seq: u64,
    position_ms: u64,
    playing: bool,
) -> Value {
    json!({
        "v": 1,
        "kind": "sample",
        "clock": stamp.clock,
        "control_id": stamp.control_id,
        "source_revision": session.source_revision,
        "position_ms": position_ms,
        "sample_seq": sample_seq,
        "playing": playing,
        "m.relates_to": { "rel_type": "m.reference", "event_id": session.session_id },
    })
}

fn sample_value(base: &Value, replies: &[Reply]) -> Value {
    let mut value = base.clone();
    if !replies.is_empty() {
        value["replies"] = Value::Array(
            replies
                .iter()
                .map(|reply| {
                    json!({
                        "request_id": reply.request_id,
                        "requester_user_id": reply.requester_user_id,
                    })
                })
                .collect(),
        );
    }
    value
}

fn sample_fits(base: &Value, replies: &[Reply]) -> bool {
    serde_json::to_vec(&sample_value(base, replies))
        .is_ok_and(|bytes| bytes.len() <= MAX_SAMPLE_BYTES)
}

fn is_lower_hex(value: &str, len: usize) -> bool {
    value.len() == len
        && value
            .bytes()
            .all(|byte| byte.is_ascii_digit() || (b'a'..=b'f').contains(&byte))
}

#[cfg(test)]
mod tests {
    use super::*;

    const ROOM: &str = "!playback:localhost";
    const SESSION: &str = "$session:localhost";
    const SOURCE: &str = "$media:localhost";
    const REV: &str = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const REV2: &str = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
    const ALICE: &str = "@alice:localhost";
    const BOB: &str = "@bob:localhost";
    const CAROL: &str = "@carol:localhost";
    const ZERO_ID: &str = "00000000000000000000000000000000";
    const MID_ID: &str = "11111111111111111111111111111111";
    const HIGH_ID: &str = "ffffffffffffffffffffffffffffffff";

    fn session_json() -> Value {
        json!({
            "v": 1,
            "source_event_id": SOURCE,
            "source_revision": REV,
            "max_duration_ms": 14_400_000,
        })
    }

    fn session() -> Session {
        Session::from_event(ROOM, SESSION, false, false, &session_json()).unwrap()
    }

    fn reducer(account: &str) -> PlaybackReducer {
        PlaybackReducer::new(session(), account.to_owned(), 1)
    }

    fn control_json(clock: u64, control_id: &str, position: u64, playing: bool) -> Value {
        json!({
            "v": 1,
            "kind": "control",
            "clock": clock,
            "control_id": control_id,
            "source_revision": REV,
            "position_ms": position,
            "playing": playing,
            "rate_milli": 1000,
            "m.relates_to": { "rel_type": "m.reference", "event_id": SESSION },
        })
    }

    fn sample_json(
        clock: u64,
        control_id: &str,
        seq: u64,
        position: u64,
        playing: bool,
        replies: Option<Value>,
    ) -> Value {
        let mut value = json!({
            "v": 1,
            "kind": "sample",
            "clock": clock,
            "control_id": control_id,
            "source_revision": REV,
            "position_ms": position,
            "sample_seq": seq,
            "playing": playing,
            "m.relates_to": { "rel_type": "m.reference", "event_id": SESSION },
        });
        if let Some(replies) = replies {
            value["replies"] = replies;
        }
        value
    }

    fn end_json(clock: u64, control_id: &str) -> Value {
        json!({
            "v": 1,
            "kind": "end",
            "clock": clock,
            "control_id": control_id,
            "source_revision": REV,
            "m.relates_to": { "rel_type": "m.reference", "event_id": SESSION },
        })
    }

    fn request_json(clock: u64, control_id: &str, nonce: &str) -> Value {
        json!({
            "v": 1,
            "kind": "request_sample",
            "clock": clock,
            "control_id": control_id,
            "source_revision": REV,
            "nonce": nonce,
            "m.relates_to": { "rel_type": "m.reference", "event_id": SESSION },
        })
    }

    fn live<'a>(content: &'a Value, sender: &'a str, event_id: &'a str) -> Incoming<'a> {
        Incoming {
            event_type: "org.lightning.playback",
            room_id: ROOM,
            event_id,
            sender,
            room_encrypted: false,
            event_encrypted: false,
            from_history: false,
            content,
        }
    }

    fn history<'a>(content: &'a Value, sender: &'a str, event_id: &'a str) -> Incoming<'a> {
        Incoming {
            from_history: true,
            ..live(content, sender, event_id)
        }
    }

    fn reply(request_id: &str, requester: &str) -> Value {
        json!([{ "request_id": request_id, "requester_user_id": requester }])
    }

    fn hex32(index: usize) -> String {
        format!("{index:032x}")
    }

    fn request_nonce(r: &mut PlaybackReducer, nonce: &str, now: u64) -> Value {
        let content = r.issue_request(nonce, now).unwrap();
        assert_eq!(content["kind"], "request_sample");
        content
    }

    fn winner_control(r: &mut PlaybackReducer, clock: u64, sender: &str, id: &str) {
        let content = control_json(clock, id, 0, true);
        let event_id = format!("$control-{clock}-{id}:localhost");
        r.ingest(live(&content, sender, &event_id), 0).unwrap();
    }

    #[test]
    fn equal_clocks_break_by_sender_then_control_id() {
        let mut by_sender = reducer(ALICE);
        let bob = control_json(5, ZERO_ID, 1_000, true);
        let carol = control_json(5, ZERO_ID, 2_000, true);
        by_sender
            .ingest(live(&bob, BOB, "$a:localhost"), 0)
            .unwrap();
        by_sender
            .ingest(live(&carol, CAROL, "$b:localhost"), 0)
            .unwrap();
        assert_eq!(by_sender.state().winning.unwrap().sender, CAROL);
        assert_eq!(by_sender.state().position_ms, 2_000);

        let mut by_id = reducer(ALICE);
        let low = control_json(5, ZERO_ID, 1_000, true);
        let high = control_json(5, HIGH_ID, 3_000, true);
        by_id.ingest(live(&low, BOB, "$c:localhost"), 0).unwrap();
        by_id.ingest(live(&high, BOB, "$d:localhost"), 0).unwrap();
        assert_eq!(by_id.state().winning.unwrap().control_id, HIGH_ID);
        assert_eq!(by_id.state().position_ms, 3_000);

        let mut reversed = reducer(ALICE);
        reversed
            .ingest(live(&high, BOB, "$d:localhost"), 0)
            .unwrap();
        reversed.ingest(live(&low, BOB, "$c:localhost"), 0).unwrap();
        assert_eq!(reversed.state(), by_id.state());
    }

    #[test]
    fn duplicate_valid_controls_converge_on_the_same_winning_stamp() {
        let mut r = reducer(ALICE);
        let low = control_json(2, MID_ID, 500, true);
        let high = control_json(9, MID_ID, 4_000, false);
        for _ in 0..3 {
            r.ingest(live(&high, BOB, "$high:localhost"), 0).unwrap();
            r.ingest(live(&low, BOB, "$low:localhost"), 0).unwrap();
        }
        assert_eq!(r.state().winning.unwrap().clock, 9);
        assert_eq!(r.state().position_ms, 4_000);
        assert!(!r.state().remote_playing);
        assert_eq!(r.candidate_count(), 2);
    }

    #[test]
    fn out_of_order_samples_keep_the_highest_sequence() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        let s5 = sample_json(5, MID_ID, 5, 5_000, true, None);
        let s3 = sample_json(5, MID_ID, 3, 3_000, false, None);
        let s7 = sample_json(5, MID_ID, 7, 7_000, true, None);
        assert!(
            r.ingest(live(&s5, BOB, "$s5:localhost"), 100)
                .unwrap()
                .applied
        );
        assert!(
            !r.ingest(live(&s3, BOB, "$s3:localhost"), 100)
                .unwrap()
                .applied
        );
        assert_eq!(r.state().position_ms, 5_000);
        assert!(
            !r.ingest(live(&s5, BOB, "$s5b:localhost"), 100)
                .unwrap()
                .applied
        );
        assert!(
            r.ingest(live(&s7, BOB, "$s7:localhost"), 100)
                .unwrap()
                .applied
        );
        assert_eq!(r.state().position_ms, 7_000);
        assert_eq!(r.state().last_sample_seq, Some(7));
    }

    #[test]
    fn a_sample_from_a_forged_sender_is_rejected() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        let sample = sample_json(5, MID_ID, 1, 1_000, true, None);
        assert_eq!(
            r.ingest(live(&sample, CAROL, "$forged:localhost"), 100),
            Err(PlaybackError::ForgedSender)
        );
        assert_eq!(r.state().last_sample_seq, None);
    }

    #[test]
    fn a_foreign_source_revision_is_rejected() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        let mut control = control_json(6, MID_ID, 6_000, true);
        control["source_revision"] = json!(REV2);
        assert_eq!(
            r.ingest(live(&control, BOB, "$rev:localhost"), 0),
            Err(PlaybackError::WrongRevision)
        );
        let mut sample = sample_json(5, MID_ID, 2, 2_000, true, None);
        sample["source_revision"] = json!(REV2);
        assert_eq!(
            r.ingest(live(&sample, BOB, "$rev-sample:localhost"), 100),
            Err(PlaybackError::WrongRevision)
        );
        assert_eq!(r.state().winning.unwrap().clock, 5);
    }

    #[test]
    fn the_clock_cap_closes_the_local_control_path() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, MAX_CLOCK - 1, BOB, MID_ID);
        assert_eq!(r.next_local_clock(), Some(MAX_CLOCK));
        winner_control(&mut r, MAX_CLOCK, CAROL, MID_ID);
        assert_eq!(r.next_local_clock(), None);

        let over = control_json(MAX_CLOCK + 1, MID_ID, 0, true);
        assert_eq!(
            r.ingest(live(&over, CAROL, "$over:localhost"), 0),
            Err(PlaybackError::Schema(Refusal::InvalidContent))
        );
    }

    #[test]
    fn oversized_samples_are_rejected_before_state_changes() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        let mut over_whole = sample_json(5, MID_ID, 1, 1_000, true, None);
        over_whole["pad"] = json!("x".repeat(MAX_SAMPLE_BYTES));
        assert_eq!(
            r.ingest(live(&over_whole, BOB, "$big:localhost"), 100),
            Err(PlaybackError::Schema(Refusal::Oversized))
        );
        let mut over_base = sample_json(5, MID_ID, 2, 1_000, true, None);
        over_base["pad"] = json!("x".repeat(MAX_BASE_SAMPLE_BYTES));
        assert_eq!(
            r.ingest(live(&over_base, BOB, "$base:localhost"), 100),
            Err(PlaybackError::Schema(Refusal::Oversized))
        );
        assert_eq!(r.state().last_sample_seq, None);
    }

    #[test]
    fn history_samples_never_renew_the_lease() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        r.arm_follow();
        let nonce = hex32(1);
        request_nonce(&mut r, &nonce, 0);
        let sample = sample_json(5, MID_ID, 10, 9_000, true, Some(reply(&nonce, ALICE)));
        let ingest = r
            .ingest(history(&sample, BOB, "$history-sample:localhost"), 100)
            .unwrap();
        assert!(ingest.applied);
        assert!(!ingest.renewed_lease);
        assert_eq!(r.state().position_ms, 9_000);
        assert!(!r.state().lease_live);
        assert!(!r.state().playing);

        r.revoke_follow();
        let older_reply = sample_json(5, MID_ID, 11, 10_000, true, Some(reply(&hex32(90), ALICE)));
        let ingest = r
            .ingest(
                history(&older_reply, BOB, "$retired-history:localhost"),
                200,
            )
            .unwrap();
        assert!(ingest.applied);
        assert!(!ingest.renewed_lease);
        assert_eq!(r.state().position_ms, 10_000);
        assert_eq!(r.state().last_sample_seq, Some(11));
        assert!(!r.state().lease_live);
        assert!(!r.state().playing);
        assert!(!r.state().follow_armed);
        assert_eq!(r.lease_deadline_ms(), None);
    }

    #[test]
    fn old_high_sequence_samples_do_not_renew_a_withheld_lease() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        r.arm_follow();
        let nonce = hex32(2);
        request_nonce(&mut r, &nonce, 0);
        let first = sample_json(5, MID_ID, 50, 5_000, true, None);
        r.ingest(live(&first, BOB, "$live-50:localhost"), 100)
            .unwrap();
        r.tick(LEASE_MS + 1);
        assert!(!r.state().lease_live);
        assert!(!r.state().playing);
        let after = sample_json(5, MID_ID, 500, 5_000, true, None);
        let ingest = r
            .ingest(live(&after, BOB, "$live-500:localhost"), LEASE_MS + 2)
            .unwrap();
        assert!(ingest.applied);
        assert!(!r.state().lease_live);
        assert!(!r.state().playing);
    }

    #[test]
    fn buffered_heartbeats_from_a_dead_controller_never_renew_the_lease() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        r.arm_follow();
        let nonce = hex32(70);
        request_nonce(&mut r, &nonce, 0);
        let accepted = sample_json(5, MID_ID, 1, 1_000, true, Some(reply(&nonce, ALICE)));
        assert!(
            r.ingest(live(&accepted, BOB, "$accepted:localhost"), 100)
                .unwrap()
                .renewed_lease
        );
        let deadline = r.lease_deadline_ms().unwrap();

        for seq in 2..=4 {
            let beat = sample_json(5, MID_ID, seq, 1_000 + seq, true, None);
            let event_id = format!("$beat-{seq}:localhost");
            let ingest = r.ingest(live(&beat, BOB, &event_id), 100 + seq).unwrap();
            assert!(!ingest.renewed_lease);
            assert_eq!(r.lease_deadline_ms(), Some(deadline));
            assert!(r.state().lease_live);
        }

        r.tick(deadline);
        assert!(!r.state().lease_live);
        assert!(!r.state().follow_armed);
        let late = sample_json(5, MID_ID, 500, 9_000, true, None);
        r.ingest(live(&late, BOB, "$late:localhost"), deadline + 1)
            .unwrap();
        assert!(!r.state().lease_live);
        assert!(!r.state().playing);
    }

    #[test]
    fn late_decryption_needs_current_consent_and_a_matching_live_reply() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        let guessed = sample_json(5, MID_ID, 1, 1_000, true, Some(reply(&hex32(80), ALICE)));
        let ingest = r
            .ingest(history(&guessed, BOB, "$unarmed:localhost"), 100)
            .unwrap();
        assert!(!ingest.renewed_lease);
        assert!(!r.state().lease_live);
        assert!(!r.state().playing);

        r.arm_follow();
        let nonce = hex32(81);
        request_nonce(&mut r, &nonce, 0);
        let late = sample_json(5, MID_ID, 2, 2_000, true, Some(reply(&nonce, ALICE)));
        let ingest = r
            .ingest(history(&late, BOB, "$late:localhost"), 100)
            .unwrap();
        assert!(!ingest.renewed_lease);
        assert!(!r.state().lease_live);
        assert!(!r.state().playing);

        let fresh = sample_json(5, MID_ID, 3, 2_000, true, Some(reply(&nonce, ALICE)));
        let ingest = r
            .ingest(live(&fresh, BOB, "$fresh:localhost"), 200)
            .unwrap();
        assert!(ingest.renewed_lease);
        assert!(r.state().lease_live);
        assert!(r.state().playing);
    }

    #[test]
    fn a_matching_reply_renews_the_lease_with_account_and_stamp_binding() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        r.arm_follow();
        let nonce = hex32(3);
        request_nonce(&mut r, &nonce, 0);
        let sample = sample_json(5, MID_ID, 1, 4_000, true, Some(reply(&nonce, ALICE)));
        let ingest = r
            .ingest(live(&sample, BOB, "$reply:localhost"), 100)
            .unwrap();
        assert!(ingest.renewed_lease);
        assert!(r.state().lease_live);
        assert!(r.state().playing);
        assert_eq!(r.lease_deadline_ms(), Some(100 + LEASE_MS));
    }

    #[test]
    fn a_current_reply_is_not_masked_by_an_earlier_attempt_in_the_batch() {
        for reverse in [false, true] {
            let mut r = reducer(ALICE);
            winner_control(&mut r, 5, BOB, MID_ID);
            r.arm_follow();
            let first = hex32(60);
            let current = hex32(61);
            request_nonce(&mut r, &first, 0);
            request_nonce(&mut r, &current, REQUEST_INTERVAL_MS);
            let mut replies = json!([
                { "request_id": first, "requester_user_id": ALICE },
                { "request_id": current, "requester_user_id": ALICE },
            ]);
            if reverse {
                replies.as_array_mut().unwrap().reverse();
            }
            let sample = sample_json(5, MID_ID, 1, 4_000, true, Some(replies));
            let ingest = r
                .ingest(live(&sample, BOB, "$batched-reply:localhost"), 6_000)
                .unwrap();
            assert!(ingest.renewed_lease);
            assert!(ingest.applied);
            assert!(r.state().playing);
            assert_eq!(r.lease_deadline_ms(), Some(6_000 + LEASE_MS));
            assert!(r.outstanding.is_none());
            assert!(r.used_nonces.contains(&current));
            assert!(!r.used_nonces.contains(&first));
        }
    }

    #[test]
    fn a_reply_for_another_account_or_controller_is_rejected() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        r.arm_follow();
        let nonce = hex32(4);
        request_nonce(&mut r, &nonce, 0);
        let wrong_account = sample_json(5, MID_ID, 1, 1_000, true, Some(reply(&nonce, CAROL)));
        assert_eq!(
            r.ingest(live(&wrong_account, BOB, "$wrong-account:localhost"), 100),
            Err(PlaybackError::WrongAccount)
        );
        let forged = sample_json(5, MID_ID, 2, 1_000, true, Some(reply(&nonce, ALICE)));
        assert_eq!(
            r.ingest(live(&forged, CAROL, "$wrong-sender:localhost"), 100),
            Err(PlaybackError::ForgedSender)
        );
        assert!(!r.state().lease_live);
    }

    #[test]
    fn stale_nonce_and_duplicate_reply_do_not_extend_the_lease() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        r.arm_follow();
        let first = hex32(5);
        request_nonce(&mut r, &first, 0);
        let accepted = sample_json(5, MID_ID, 1, 1_000, true, Some(reply(&first, ALICE)));
        assert!(
            r.ingest(live(&accepted, BOB, "$accepted:localhost"), 100)
                .unwrap()
                .renewed_lease
        );
        let deadline = r.lease_deadline_ms();

        let repeat = sample_json(5, MID_ID, 2, 1_000, true, Some(reply(&first, ALICE)));
        assert_eq!(
            r.ingest(live(&repeat, BOB, "$repeat:localhost"), 200),
            Err(PlaybackError::DuplicateReply)
        );
        assert_eq!(r.lease_deadline_ms(), deadline);

        r.begin_resync(1_000).unwrap();
        let second = hex32(6);
        request_nonce(&mut r, &second, 1_000);
        let stale = sample_json(5, MID_ID, 3, 1_000, true, Some(reply(&hex32(99), ALICE)));
        assert_eq!(
            r.ingest(live(&stale, BOB, "$stale:localhost"), 1_100),
            Err(PlaybackError::StaleNonce)
        );
        assert_eq!(r.lease_deadline_ms(), None);
        assert!(!r.state().lease_live);
    }

    #[test]
    fn the_winning_controller_admits_bounded_requests_and_serves_replies() {
        let mut controller = reducer(ALICE);
        winner_control(&mut controller, 5, ALICE, MID_ID);
        let nonce = hex32(30);
        let request = request_json(5, MID_ID, &nonce);
        assert!(
            controller
                .ingest(live(&request, BOB, "$request:localhost"), 0)
                .unwrap()
                .applied
        );
        let batch = controller.due_sample(0).expect("reply batch");
        assert_eq!(batch.len(), 1);
        assert_eq!(batch[0].request_id, nonce);
        assert_eq!(batch[0].requester_user_id, BOB);

        let duplicate = request_json(5, MID_ID, &nonce);
        assert!(
            !controller
                .ingest(live(&duplicate, BOB, "$request-repeat:localhost"), 1_000)
                .unwrap()
                .applied
        );
        let stale_stamp = request_json(4, MID_ID, &hex32(31));
        assert!(
            !controller
                .ingest(live(&stale_stamp, BOB, "$request-stale:localhost"), 2_000)
                .unwrap()
                .applied
        );

        let mut follower = reducer(ALICE);
        winner_control(&mut follower, 5, BOB, MID_ID);
        let other = request_json(5, MID_ID, &hex32(32));
        assert!(
            !follower
                .ingest(live(&other, CAROL, "$request-other:localhost"), 0)
                .unwrap()
                .applied
        );
    }

    #[test]
    fn a_join_expires_after_the_session_budget() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        r.join(0);
        r.arm_follow();
        let max = r.session().max_duration_ms;
        r.tick(max);
        assert!(r.state().session_expired);
        assert!(!r.state().follow_armed);
        assert_eq!(r.begin_resync(max), Err(PlaybackError::Ended));
        assert_eq!(r.issue_request(&hex32(40), max), Err(PlaybackError::Ended));
    }

    #[test]
    fn an_expired_controller_discards_pending_replies_and_refuses_new_requests() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, ALICE, MID_ID);
        r.join(0);
        let max = r.session().max_duration_ms;
        let pending = request_json(5, MID_ID, &hex32(70));
        assert!(
            r.ingest(live(&pending, BOB, "$pending:localhost"), max - 1)
                .unwrap()
                .applied
        );
        assert_eq!(r.batcher.pending_count(), 1);
        assert!(r.due_sample(max).is_none());
        assert!(r.state().session_expired);
        assert_eq!(r.batcher.pending_count(), 0);
        let later = request_json(5, MID_ID, &hex32(71));
        assert_eq!(
            r.ingest(live(&later, BOB, "$after-expiry:localhost"), max + 1),
            Err(PlaybackError::Ended)
        );
        assert!(r.due_sample(max + SAMPLE_INTERVAL_MS).is_none());
    }

    #[test]
    fn a_retired_consent_or_stamp_cannot_renew_the_lease() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        r.arm_follow();
        let first = hex32(50);
        request_nonce(&mut r, &first, 0);
        r.revoke_follow();
        let revoked = sample_json(5, MID_ID, 1, 1_000, true, Some(reply(&first, ALICE)));
        assert_eq!(
            r.ingest(live(&revoked, BOB, "$revoked:localhost"), 100),
            Err(PlaybackError::StaleNonce)
        );
        assert!(!r.state().lease_live);

        r.arm_follow();
        r.begin_resync(200).unwrap();
        let second = hex32(51);
        request_nonce(&mut r, &second, 200);
        let newer = control_json(6, MID_ID, 2_000, true);
        r.ingest(live(&newer, BOB, "$newer-control:localhost"), 300)
            .unwrap();
        let wrong_stamp = sample_json(5, MID_ID, 2, 1_000, true, Some(reply(&second, ALICE)));
        assert_eq!(
            r.ingest(live(&wrong_stamp, BOB, "$wrong-stamp:localhost"), 400),
            Err(PlaybackError::WrongStamp)
        );
        assert!(!r.state().lease_live);
    }

    #[test]
    fn a_fresh_resync_response_resumes_following_after_expiry() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        r.arm_follow();
        let first = hex32(7);
        request_nonce(&mut r, &first, 0);
        let first_sample = sample_json(5, MID_ID, 1, 1_000, true, Some(reply(&first, ALICE)));
        assert!(
            r.ingest(live(&first_sample, BOB, "$first-lease:localhost"), 100)
                .unwrap()
                .renewed_lease
        );
        assert!(r.state().playing);
        r.tick(100 + LEASE_MS + 1);
        assert!(!r.state().follow_armed);
        assert!(!r.state().lease_live);

        r.arm_follow();
        r.begin_resync(100 + LEASE_MS + 2).unwrap();
        let fresh = hex32(8);
        request_nonce(&mut r, &fresh, 100 + LEASE_MS + 2);
        let sample = sample_json(5, MID_ID, 9, 2_000, true, Some(reply(&fresh, ALICE)));
        let ingest = r
            .ingest(live(&sample, BOB, "$fresh:localhost"), 100 + LEASE_MS + 3)
            .unwrap();
        assert!(ingest.renewed_lease);
        assert!(r.state().playing);
        assert!(r.state().lease_live);
    }

    #[test]
    fn an_end_with_the_winning_stamp_is_terminal() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        r.arm_follow();
        let end = end_json(6, HIGH_ID);
        r.ingest(live(&end, CAROL, "$end:localhost"), 100).unwrap();
        assert!(r.state().ended);
        assert!(!r.state().playing);
        assert!(!r.state().follow_armed);

        let older = control_json(4, ZERO_ID, 1_000, true);
        r.ingest(live(&older, BOB, "$older:localhost"), 100)
            .unwrap();
        assert!(r.state().ended);

        let sample = sample_json(5, MID_ID, 1, 1_000, true, None);
        assert_eq!(
            r.ingest(live(&sample, BOB, "$after-end:localhost"), 100),
            Err(PlaybackError::Ended)
        );
        assert_eq!(r.next_local_clock(), Some(7));
    }

    #[test]
    fn the_reducer_holds_only_bounded_candidate_and_seen_state() {
        let mut r = reducer(ALICE);
        for index in 1..=5_000u64 {
            let content = control_json(index, &hex32(index as usize), index, true);
            let event_id = format!("$event-{index}:localhost");
            r.ingest(live(&content, BOB, &event_id), 0).unwrap();
        }
        assert!(r.candidate_count() <= MAX_CANDIDATES);
        assert!(r.seen_count() <= MAX_SEEN_IDS);
        assert_eq!(r.state().winning.unwrap().clock, 5_000);
    }

    #[test]
    fn another_room_or_session_does_not_change_state() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        let before = r.state();
        let control = control_json(6, MID_ID, 6_000, true);
        let mut other_room = live(&control, BOB, "$room:localhost");
        other_room.room_id = "!other:localhost";
        assert_eq!(r.ingest(other_room, 0), Err(PlaybackError::WrongRoom));
        let mut other_session = control_json(7, MID_ID, 7_000, true);
        other_session["m.relates_to"]["event_id"] = json!("$other-session:localhost");
        assert_eq!(
            r.ingest(live(&other_session, BOB, "$session:localhost"), 0),
            Err(PlaybackError::WrongSession)
        );
        assert_eq!(r.state(), before);
    }

    #[test]
    fn a_session_from_a_foreign_schema_is_rejected() {
        let mut wrong_version = session_json();
        wrong_version["v"] = json!(2);
        assert_eq!(
            Session::from_event(ROOM, SESSION, false, false, &wrong_version),
            Err(PlaybackError::Schema(Refusal::UnsupportedVersion))
        );
        let mut wrong_source = session_json();
        wrong_source["source_event_id"] = json!("not-an-event");
        assert_eq!(
            Session::from_event(ROOM, SESSION, false, false, &wrong_source),
            Err(PlaybackError::Schema(Refusal::InvalidEventId))
        );
        assert_eq!(
            Session::from_event(ROOM, SESSION, true, false, &session_json()),
            Err(PlaybackError::Schema(Refusal::PlaintextInEncryptedRoom))
        );
    }

    #[test]
    fn reply_challenges_are_capped_and_duplicate_nonces_do_not_extend_expiry() {
        let mut batcher = ReplyBatcher::default();
        let stamp = Stamp {
            clock: 1,
            sender: ALICE.to_owned(),
            control_id: MID_ID.to_owned(),
        };
        batcher.set_stamp(Some(stamp.clone()));
        for index in 0..MAX_CHALLENGES {
            let user = format!("@u{}:localhost", index / MAX_CHALLENGES_PER_USER);
            assert_eq!(batcher.admit(&hex32(index), &user, &stamp, 0), Ok(true));
        }
        assert_eq!(batcher.pending_count(), MAX_CHALLENGES);
        assert!(batcher.buckets.len() <= MAX_CHALLENGES);
        assert_eq!(
            batcher.admit(&hex32(100), "@overflow:localhost", &stamp, 0),
            Err(PlaybackError::QueueFull)
        );
        let user = "@u0:localhost";
        assert_eq!(batcher.pending_for(user), MAX_CHALLENGES_PER_USER);
        assert_eq!(
            batcher.admit(&hex32(101), user, &stamp, 0),
            Err(PlaybackError::QueueFull)
        );
        assert_eq!(batcher.admit(&hex32(0), user, &stamp, 0), Ok(false));
        assert_eq!(batcher.pending_for(user), MAX_CHALLENGES_PER_USER);

        let mut late = ReplyBatcher::default();
        late.set_stamp(Some(stamp.clone()));
        assert_eq!(late.admit(&hex32(0), user, &stamp, 0), Ok(true));
        assert_eq!(late.admit(&hex32(0), user, &stamp, 5_000), Ok(false));
        late.expire(CHALLENGE_TTL_MS);
        assert_eq!(late.pending_count(), 0);
        assert!(late.buckets.is_empty());
    }

    #[test]
    fn a_copied_nonce_cannot_suppress_another_requesters_reply() {
        let mut batcher = ReplyBatcher::default();
        let stamp = Stamp {
            clock: 1,
            sender: ALICE.to_owned(),
            control_id: MID_ID.to_owned(),
        };
        batcher.set_stamp(Some(stamp.clone()));
        let nonce = hex32(80);
        assert_eq!(batcher.admit(&nonce, CAROL, &stamp, 0), Ok(true));
        assert_eq!(batcher.admit(&nonce, BOB, &stamp, 0), Ok(true));
        assert_eq!(batcher.admit(&nonce, BOB, &stamp, 1), Ok(false));
        let replies = batcher.take_batch(1, |_| true).unwrap();
        assert_eq!(replies.len(), 2);
        for requester in [BOB, CAROL] {
            assert!(replies.iter().any(|reply| {
                reply.request_id == nonce && reply.requester_user_id == requester
            }));
        }
        assert_eq!(batcher.pending_count(), 0);
    }

    #[test]
    fn reply_batches_are_fair_bounded_and_one_per_second() {
        let mut batcher = ReplyBatcher::default();
        let stamp = Stamp {
            clock: 1,
            sender: ALICE.to_owned(),
            control_id: MID_ID.to_owned(),
        };
        batcher.set_stamp(Some(stamp.clone()));
        let users = 8;
        for index in 0..(users * MAX_CHALLENGES_PER_USER) {
            let user = format!("@u{}:localhost", index % users);
            assert_eq!(batcher.admit(&hex32(index), &user, &stamp, 0), Ok(true));
        }
        let mut delivered = 0;
        for second in 0..5u64 {
            let batch = batcher.take_batch(second * SAMPLE_INTERVAL_MS, |_| true);
            if second == 0 {
                let batch = batch.expect("first batch");
                assert_eq!(batch.len(), MAX_REPLIES);
                let unique: HashSet<&str> = batch
                    .iter()
                    .map(|reply| reply.requester_user_id.as_str())
                    .collect();
                assert_eq!(unique.len(), MAX_REPLIES);
                delivered += batch.len();
            } else if let Some(batch) = batch {
                assert_eq!(batch.len(), MAX_REPLIES);
                let unique: HashSet<&str> = batch
                    .iter()
                    .map(|reply| reply.requester_user_id.as_str())
                    .collect();
                assert_eq!(unique.len(), MAX_REPLIES);
                delivered += batch.len();
            }
        }
        assert_eq!(delivered, MAX_CHALLENGES);
        assert_eq!(batcher.pending_count(), 0);
        assert!(batcher.take_batch(5_000, |_| true).is_none());
    }

    #[test]
    fn a_reply_that_does_not_fit_stays_queued_until_it_is_served() {
        let mut batcher = ReplyBatcher::default();
        let stamp = Stamp {
            clock: 1,
            sender: ALICE.to_owned(),
            control_id: MID_ID.to_owned(),
        };
        batcher.set_stamp(Some(stamp.clone()));
        assert_eq!(batcher.admit(&hex32(0), BOB, &stamp, 0), Ok(true));
        assert_eq!(batcher.admit(&hex32(1), BOB, &stamp, 0), Ok(true));
        assert_eq!(batcher.admit(&hex32(2), CAROL, &stamp, 0), Ok(true));

        let first = batcher
            .take_batch(0, |batch| batch.len() <= 2)
            .expect("two replies fit");
        assert_eq!(first.len(), 2);
        let mut served: Vec<String> = first.iter().map(|r| r.request_id.clone()).collect();
        assert_eq!(batcher.pending_count(), 1);

        assert!(batcher.take_batch(1_000, |_| false).is_none());
        assert_eq!(batcher.pending_count(), 1);

        let rest = batcher.take_batch(2_000, |_| true).expect("the held reply");
        served.extend(rest.iter().map(|r| r.request_id.clone()));
        served.sort();
        assert_eq!(served, vec![hex32(0), hex32(1), hex32(2)]);
        assert_eq!(batcher.pending_count(), 0);
    }

    #[test]
    fn a_requester_whose_encoded_reply_exceeds_the_budget_is_refused() {
        let mut batcher = ReplyBatcher::default();
        let stamp = Stamp {
            clock: 1,
            sender: ALICE.to_owned(),
            control_id: MID_ID.to_owned(),
        };
        batcher.set_stamp(Some(stamp.clone()));
        let escaped = format!("@{}:localhost", "\"".repeat(244));
        assert_eq!(escaped.len(), MAX_USER_ID_BYTES);
        assert_eq!(
            batcher.admit(&hex32(0), &escaped, &stamp, 0),
            Err(PlaybackError::InvalidReplies)
        );
        assert_eq!(batcher.pending_count(), 0);
        assert_eq!(batcher.admit(&hex32(1), BOB, &stamp, 0), Ok(true));
    }

    #[test]
    fn requests_are_rate_limited_and_attempts_reset_on_resync() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        r.arm_follow();
        assert_eq!(
            r.issue_request("not-hex", 0),
            Err(PlaybackError::InvalidNonce)
        );
        request_nonce(&mut r, &hex32(10), 0);
        assert_eq!(
            r.issue_request(&hex32(11), 1_000),
            Err(PlaybackError::RateLimited)
        );
        request_nonce(&mut r, &hex32(12), REQUEST_INTERVAL_MS);
        request_nonce(&mut r, &hex32(13), 2 * REQUEST_INTERVAL_MS);
        assert_eq!(
            r.issue_request(&hex32(14), 3 * REQUEST_INTERVAL_MS),
            Err(PlaybackError::AttemptsExhausted)
        );
        r.begin_resync(3 * REQUEST_INTERVAL_MS).unwrap();
        request_nonce(&mut r, &hex32(15), 3 * REQUEST_INTERVAL_MS);
    }

    #[test]
    fn base_reply_and_whole_sample_limits_are_enforced() {
        let nonce = hex32(20);
        let long_user = format!("@{}:localhost", "u".repeat(MAX_USER_ID_BYTES));
        let content = sample_json(5, MID_ID, 1, 1_000, true, Some(reply(&nonce, &long_user)));
        assert_eq!(
            sample_replies(content.as_object().unwrap()),
            Err(PlaybackError::InvalidReplies)
        );
        let too_many = json!((0..(MAX_REPLIES + 1))
            .map(|index| json!({
                "request_id": hex32(index),
                "requester_user_id": ALICE,
            }))
            .collect::<Vec<_>>());
        let content = sample_json(5, MID_ID, 1, 1_000, true, Some(too_many));
        assert_eq!(
            sample_replies(content.as_object().unwrap()),
            Err(PlaybackError::InvalidReplies)
        );
        let mut oversized_reply =
            sample_json(5, MID_ID, 1, 1_000, true, Some(reply(&nonce, ALICE)));
        oversized_reply["replies"][0]["pad"] = json!("x".repeat(MAX_REPLY_BYTES));
        assert_eq!(
            sample_replies(oversized_reply.as_object().unwrap()),
            Err(PlaybackError::Schema(Refusal::Oversized))
        );
    }

    #[test]
    fn a_local_control_is_a_complete_snapshot_at_the_next_clock() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        let control = r.local_control_content(HIGH_ID, 2_500, true).unwrap();
        assert_eq!(control["v"], 1);
        assert_eq!(control["kind"], "control");
        assert_eq!(control["clock"], 6);
        assert_eq!(control["control_id"], HIGH_ID);
        assert_eq!(control["source_revision"], REV);
        assert_eq!(control["position_ms"], 2_500);
        assert_eq!(control["playing"], true);
        assert_eq!(control["rate_milli"], 1_000);
        assert_eq!(control["m.relates_to"]["event_id"], SESSION);
        assert_eq!(r.next_local_clock(), Some(6));

        let end = r.local_end_content(ZERO_ID).unwrap();
        assert_eq!(end["kind"], "end");
        assert_eq!(end["clock"], 6);
        assert_eq!(
            r.local_control_content("not-hex", 0, true),
            Err(PlaybackError::InvalidControlId)
        );

        r.ingest(live(&control, ALICE, "$local-control:localhost"), 0)
            .unwrap();
        assert_eq!(r.state().winning.unwrap().clock, 6);
        assert_eq!(r.next_local_clock(), Some(7));
    }

    #[test]
    fn a_clock_at_the_cap_refuses_new_local_controls() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, MAX_CLOCK, BOB, MID_ID);
        assert_eq!(
            r.local_control_content(MID_ID, 0, true),
            Err(PlaybackError::ClockExhausted)
        );
        assert_eq!(
            r.local_end_content(MID_ID),
            Err(PlaybackError::ClockExhausted)
        );
    }

    #[test]
    fn only_the_winning_local_playing_controller_publishes_five_second_heartbeats() {
        let mut r = reducer(ALICE);
        let local = r.local_control_content(MID_ID, 1_000, true).unwrap();
        r.ingest(live(&local, ALICE, "$local:localhost"), 0)
            .unwrap();

        assert!(r
            .due_local_sample(HEARTBEAT_INTERVAL_MS - 1, 1_400)
            .is_none());
        let first = r
            .due_local_sample(HEARTBEAT_INTERVAL_MS, 1_500)
            .expect("first heartbeat");
        assert_eq!(first["kind"], "sample");
        assert_eq!(first["sample_seq"], 1);
        assert_eq!(first["clock"], 1);
        assert_eq!(first["position_ms"], 1_500);
        assert_eq!(first["playing"], true);
        assert!(first.get("replies").is_none());
        assert!(r
            .due_local_sample(2 * HEARTBEAT_INTERVAL_MS - 1, 2_900)
            .is_none());
        let second = r
            .due_local_sample(2 * HEARTBEAT_INTERVAL_MS, 3_000)
            .expect("second heartbeat");
        assert_eq!(second["sample_seq"], 2);

        let newer = control_json(2, HIGH_ID, 2_000, true);
        r.ingest(
            live(&newer, BOB, "$newer:localhost"),
            2 * HEARTBEAT_INTERVAL_MS,
        )
        .unwrap();
        assert!(r
            .due_local_sample(3 * HEARTBEAT_INTERVAL_MS, 4_000)
            .is_none());

        let local = r.local_control_content(ZERO_ID, 4_000, true).unwrap();
        assert_eq!(local["clock"], 3);
        r.ingest(
            live(&local, ALICE, "$local-again:localhost"),
            3 * HEARTBEAT_INTERVAL_MS,
        )
        .unwrap();
        assert!(r
            .due_local_sample(4 * HEARTBEAT_INTERVAL_MS - 1, 4_900)
            .is_none());
        let restarted = r
            .due_local_sample(4 * HEARTBEAT_INTERVAL_MS, 5_000)
            .expect("heartbeat after the new winner");
        assert_eq!(restarted["sample_seq"], 1);
        assert_eq!(restarted["control_id"], ZERO_ID);

        let paused = r.local_control_content(MID_ID, 5_000, false).unwrap();
        r.ingest(
            live(&paused, ALICE, "$local-paused:localhost"),
            5 * HEARTBEAT_INTERVAL_MS,
        )
        .unwrap();
        assert!(r
            .due_local_sample(10 * HEARTBEAT_INTERVAL_MS, 5_000)
            .is_none());
    }

    #[test]
    fn a_paused_winner_answers_requests_but_sends_no_heartbeat() {
        let mut r = reducer(ALICE);
        let paused = r.local_control_content(MID_ID, 1_000, false).unwrap();
        r.ingest(live(&paused, ALICE, "$local-paused:localhost"), 0)
            .unwrap();
        assert!(r.due_local_sample(HEARTBEAT_INTERVAL_MS, 1_000).is_none());
        let nonce = hex32(71);
        let request = request_json(1, MID_ID, &nonce);
        assert!(
            r.ingest(live(&request, BOB, "$request-paused:localhost"), 6_000)
                .unwrap()
                .applied
        );
        let sample = r
            .due_local_sample(6_000, 1_000)
            .expect("reply to a paused winner");
        assert_eq!(sample["replies"][0]["request_id"], nonce.as_str());
        assert_eq!(sample["playing"], false);
        assert!(r.due_local_sample(12_000, 1_000).is_none());
    }

    #[test]
    fn replies_and_heartbeats_share_one_outgoing_sample_per_second() {
        let mut r = reducer(ALICE);
        let local = r.local_control_content(MID_ID, 0, true).unwrap();
        r.ingest(live(&local, ALICE, "$local:localhost"), 0)
            .unwrap();
        let nonce = hex32(70);
        let request = request_json(1, MID_ID, &nonce);
        assert!(
            r.ingest(live(&request, BOB, "$request:localhost"), 0)
                .unwrap()
                .applied
        );
        let sample = r.due_local_sample(1_000, 1_000).expect("reply sample");
        assert_eq!(sample["replies"][0]["request_id"], nonce.as_str());
        assert_eq!(sample["sample_seq"], 1);
        assert!(r.due_local_sample(1_500, 1_500).is_none());
        assert!(r.due_local_sample(2_000, 2_000).is_none());
        let heartbeat = r.due_local_sample(6_000, 6_000).expect("heartbeat");
        assert_eq!(heartbeat["sample_seq"], 2);
        assert!(heartbeat.get("replies").is_none());
    }

    #[test]
    fn accepted_challenges_survive_a_flood_and_every_sample_stays_bounded() {
        let mut r = reducer(ALICE);
        let local = r.local_control_content(MID_ID, 0, true).unwrap();
        r.ingest(live(&local, ALICE, "$local:localhost"), 0)
            .unwrap();
        let users: Vec<String> = (0..8)
            .map(|index| format!("@{}{}:localhost", "u".repeat(239), index))
            .collect();
        for index in 0..MAX_CHALLENGES {
            let user = &users[index % users.len()];
            let request = request_json(1, MID_ID, &hex32(index));
            assert!(
                r.ingest(
                    live(&request, user, &format!("$accepted-{index}:localhost")),
                    0,
                )
                .unwrap()
                .applied
            );
        }
        assert_eq!(r.pending_replies(), MAX_CHALLENGES);

        for index in 1_000..1_200 {
            let request = request_json(1, MID_ID, &hex32(index));
            let _ = r.ingest(
                live(
                    &request,
                    "@abuser:localhost",
                    &format!("$flood-{index}:localhost"),
                ),
                0,
            );
        }
        assert_eq!(r.pending_replies(), MAX_CHALLENGES);

        let mut served = HashSet::new();
        let mut at = 0;
        while r.pending_replies() > 0 {
            let sample = r.due_local_sample(at, 0).expect("queued sample");
            let replies = sample["replies"].as_array().expect("replies");
            assert!(replies.len() <= MAX_REPLIES);
            assert!(serde_json::to_vec(&sample).unwrap().len() <= MAX_SAMPLE_BYTES);
            for reply in replies {
                served.insert(reply["request_id"].as_str().unwrap().to_owned());
            }
            at += SAMPLE_INTERVAL_MS;
            assert!(at < 60_000);
        }
        assert_eq!(served.len(), MAX_CHALLENGES);
        assert!(!served.contains(&hex32(1_000)));
    }

    #[test]
    fn shuffled_control_sets_converge_on_the_same_logical_state() {
        let mut events = Vec::new();
        for index in 0..12u64 {
            let sender = match index % 3 {
                0 => BOB,
                1 => CAROL,
                _ => "@dave:localhost",
            };
            let content = control_json(
                1 + index % 5,
                &hex32((index * 7) as usize),
                index * 100,
                index % 2 == 0,
            );
            events.push((content, sender.to_owned(), format!("$e{index}:localhost")));
        }
        let mut orders: Vec<Vec<usize>> = vec![
            (0..events.len()).collect(),
            (0..events.len()).rev().collect(),
        ];
        let mut state = 0x1234_5678u64;
        for _ in 0..6 {
            let mut order: Vec<usize> = (0..events.len()).collect();
            for index in (1..order.len()).rev() {
                state = state
                    .wrapping_mul(6_364_136_223_846_793_005)
                    .wrapping_add(1);
                let swap = (state >> 33) as usize % (index + 1);
                order.swap(index, swap);
            }
            orders.push(order);
        }
        let expected = apply_controls(&orders[0], &events);
        for order in &orders[1..] {
            assert_eq!(apply_controls(order, &events), expected);
        }
    }

    fn apply_controls(order: &[usize], events: &[(Value, String, String)]) -> LogicalState {
        let mut r = reducer(ALICE);
        for &index in order {
            let (content, sender, event_id) = &events[index];
            r.ingest(live(content, sender, event_id), 0).unwrap();
        }
        r.state()
    }

    #[test]
    fn an_end_and_a_newer_control_converge_in_either_order() {
        for reverse in [false, true] {
            let mut r = reducer(ALICE);
            winner_control(&mut r, 5, BOB, MID_ID);
            r.arm_follow();
            let nonce = hex32(120);
            request_nonce(&mut r, &nonce, 0);
            let lease = sample_json(5, MID_ID, 1, 1_000, true, Some(reply(&nonce, ALICE)));
            assert!(r.ingest(live(&lease, BOB, "$lease:localhost"), 100).unwrap().renewed_lease);
            assert!(r.state().playing);

            let end = end_json(6, HIGH_ID);
            let newer = control_json(7, MID_ID, 3_000, true);
            if reverse {
                r.ingest(live(&newer, BOB, "$newer:localhost"), 200).unwrap();
                r.ingest(live(&end, CAROL, "$end:localhost"), 200).unwrap();
            } else {
                r.ingest(live(&end, CAROL, "$end:localhost"), 200).unwrap();
                r.ingest(live(&newer, BOB, "$newer:localhost"), 200).unwrap();
            }
            let state = r.state();
            assert!(!state.ended);
            assert_eq!(state.winning.unwrap().clock, 7);
            assert_eq!(state.position_ms, 3_000);
            assert!(!state.playing);
            assert!(!state.lease_live);
        }

        for reverse in [false, true] {
            let mut r = reducer(ALICE);
            let end = end_json(8, MID_ID);
            let older = control_json(7, MID_ID, 3_000, true);
            if reverse {
                r.ingest(live(&end, BOB, "$end:localhost"), 0).unwrap();
                r.ingest(live(&older, BOB, "$older:localhost"), 0).unwrap();
            } else {
                r.ingest(live(&older, BOB, "$older:localhost"), 0).unwrap();
                r.ingest(live(&end, BOB, "$end:localhost"), 0).unwrap();
            }
            assert!(r.state().ended);
            assert_eq!(r.state().winning.unwrap().clock, 8);
            assert!(!r.state().playing);
        }
    }

    #[test]
    fn malformed_playback_fields_are_rejected_without_state_change() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        let before = r.state();
        let seen_before = r.seen_count();

        let mut mutations: Vec<Value> = Vec::new();
        let mut control = control_json(6, MID_ID, 9_000, true);
        control["clock"] = json!(0);
        mutations.push(control);
        let mut control = control_json(6, MID_ID, 9_000, true);
        control["clock"] = json!(u64::MAX);
        mutations.push(control);
        let mut control = control_json(6, MID_ID, 9_000, true);
        control["control_id"] = json!("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
        mutations.push(control);
        let mut control = control_json(6, MID_ID, 9_000, true);
        control["control_id"] = json!("not-hex");
        mutations.push(control);
        let mut control = control_json(6, MID_ID, 9_000, true);
        control["rate_milli"] = json!(999);
        mutations.push(control);
        let mut control = control_json(6, MID_ID, 9_000, true);
        control["rate_milli"] = json!("1000");
        mutations.push(control);
        let mut control = control_json(6, MID_ID, 9_000, true);
        control["position_ms"] = json!(-1);
        mutations.push(control);
        let mut control = control_json(6, MID_ID, 9_000, true);
        control["position_ms"] = json!(u64::MAX);
        mutations.push(control);
        let mut control = control_json(6, MID_ID, 9_000, true);
        control["position_ms"] = json!(SESSION_MAX_MS + 1);
        mutations.push(control);
        let mut control = control_json(6, MID_ID, 9_000, true);
        control["playing"] = json!("true");
        mutations.push(control);
        let mut control = control_json(6, MID_ID, 9_000, true);
        control["source"] = json!("https://example.org/media.wav");
        mutations.push(control);
        let mut sample = sample_json(5, MID_ID, 1, 9_000, true, None);
        sample["sample_seq"] = json!(-1);
        mutations.push(sample);
        let mut sample = sample_json(5, MID_ID, 1, 9_000, true, None);
        sample.as_object_mut().unwrap().remove("sample_seq");
        mutations.push(sample);
        let mut sample = sample_json(5, MID_ID, 1, 9_000, true, None);
        sample["position_ms"] = json!(-500);
        mutations.push(sample);
        let mut sample = sample_json(5, MID_ID, 1, 9_000, true, None);
        sample["playing"] = json!(1);
        mutations.push(sample);
        let mut many_replies = Vec::new();
        for index in 0..9 {
            many_replies.push(json!({
                "request_id": hex32(200 + index),
                "requester_user_id": BOB,
            }));
        }
        mutations.push(sample_json(5, MID_ID, 2, 9_000, true, Some(json!(many_replies))));
        mutations.push(sample_json(
            5,
            MID_ID,
            3,
            9_000,
            true,
            Some(json!([{ "request_id": hex32(300), "requester_user_id": "alice" }])),
        ));
        mutations.push(sample_json(
            5,
            MID_ID,
            4,
            9_000,
            true,
            Some(json!([{ "request_id": "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "requester_user_id": ALICE }])),
        ));
        mutations.push(sample_json(
            5,
            MID_ID,
            5,
            9_000,
            true,
            Some(json!([{ "request_id": hex32(301), "requester_user_id": ALICE, "extra": 1 }])),
        ));

        for (index, content) in mutations.iter().enumerate() {
            let event_id = format!("$malformed-{index}:localhost");
            assert!(
                r.ingest(live(content, BOB, &event_id), 100).is_err(),
                "mutation {index} was accepted"
            );
            assert_eq!(r.state(), before, "mutation {index} changed state");
            assert_eq!(r.seen_count(), seen_before);
            assert_eq!(r.candidate_count(), 1);
        }
    }

    #[test]
    fn replayed_event_id_with_mutated_content_is_ignored() {
        let mut r = reducer(ALICE);
        let first = control_json(5, MID_ID, 1_000, false);
        r.ingest(live(&first, BOB, "$duplicate:localhost"), 0).unwrap();
        let mutated = control_json(6, MID_ID, 9_000, true);
        let ingest = r.ingest(live(&mutated, BOB, "$duplicate:localhost"), 0).unwrap();
        assert!(!ingest.applied);
        assert_eq!(r.state().winning.unwrap().clock, 5);
        assert_eq!(r.state().position_ms, 1_000);
        assert_eq!(r.candidate_count(), 1);

        let legit = control_json(6, MID_ID, 2_000, false);
        r.ingest(live(&legit, BOB, "$legit:localhost"), 0).unwrap();
        assert_eq!(r.state().position_ms, 2_000);
        assert_eq!(r.candidate_count(), 2);
    }

    #[test]
    fn content_supplied_author_fields_are_rejected() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        let mut control = control_json(6, MID_ID, 9_000, true);
        control["sender"] = json!(CAROL);
        assert!(r.ingest(live(&control, BOB, "$spoof-control:localhost"), 0).is_err());
        let mut sample = sample_json(5, MID_ID, 1, 9_000, true, None);
        sample["sender"] = json!(BOB);
        sample["author"] = json!(BOB);
        assert_eq!(
            r.ingest(live(&sample, CAROL, "$spoof-sample:localhost"), 100),
            Err(PlaybackError::Schema(Refusal::InvalidContent))
        );
        assert_eq!(r.state().winning.unwrap().sender, BOB);
        assert_eq!(r.state().last_sample_seq, None);
    }

    #[test]
    fn a_maximum_sample_sequence_cannot_wrap_back_to_zero() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        let max = sample_json(5, MID_ID, u64::MAX, 1_000, true, None);
        assert!(r.ingest(live(&max, BOB, "$max:localhost"), 100).unwrap().applied);
        assert_eq!(r.state().last_sample_seq, Some(u64::MAX));

        let wrapped = sample_json(5, MID_ID, 0, 9_000, true, None);
        assert!(!r.ingest(live(&wrapped, BOB, "$wrapped:localhost"), 100).unwrap().applied);
        assert_eq!(r.state().position_ms, 1_000);
        assert_eq!(r.state().last_sample_seq, Some(u64::MAX));
    }

    #[test]
    fn an_oversized_envelope_is_rejected_before_the_event_id_is_seen() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        let mut over = control_json(6, MID_ID, 9_000, true);
        over["pad"] = json!("x".repeat(61 * 1024));
        assert_eq!(
            r.ingest(live(&over, BOB, "$over:localhost"), 0),
            Err(PlaybackError::Schema(Refusal::Oversized))
        );
        assert_eq!(r.seen_count(), 1);

        let legit = control_json(6, MID_ID, 2_000, true);
        assert!(r.ingest(live(&legit, BOB, "$over:localhost"), 0).unwrap().applied);
        assert_eq!(r.state().position_ms, 2_000);
    }

    #[test]
    fn shuffled_samples_converge_on_the_same_state() {
        let samples: Vec<Value> = (1..=5u64)
            .map(|seq| sample_json(5, MID_ID, seq, seq * 1_000, seq % 2 == 1, None))
            .collect();
        let mut forward = reducer(ALICE);
        winner_control(&mut forward, 5, BOB, MID_ID);
        for (index, sample) in samples.iter().enumerate() {
            let event_id = format!("$s{}:localhost", index + 1);
            forward.ingest(live(sample, BOB, &event_id), 100).unwrap();
        }
        let mut reversed = reducer(ALICE);
        winner_control(&mut reversed, 5, BOB, MID_ID);
        for (index, sample) in samples.iter().enumerate().rev() {
            let event_id = format!("$s{}:localhost", index + 1);
            reversed.ingest(live(sample, BOB, &event_id), 100).unwrap();
        }
        assert_eq!(reversed.state(), forward.state());
        assert_eq!(forward.state().position_ms, 5_000);
        assert_eq!(forward.state().last_sample_seq, Some(5));
    }

    #[test]
    fn switch_account_retires_consent_candidates_and_seen_state() {
        let mut r = reducer(ALICE);
        winner_control(&mut r, 5, BOB, MID_ID);
        r.arm_follow();
        let nonce = hex32(400);
        request_nonce(&mut r, &nonce, 0);

        r.switch_account(BOB, 2);
        let state = r.state();
        assert!(state.winning.is_none());
        assert!(!state.follow_armed);
        assert!(!state.lease_live);
        assert!(!state.playing);
        assert_eq!(r.candidate_count(), 0);
        assert_eq!(r.seen_count(), 0);
        assert_eq!(r.lease_deadline_ms(), None);

        let sample = sample_json(5, MID_ID, 1, 1_000, true, Some(reply(&nonce, BOB)));
        assert_eq!(
            r.ingest(live(&sample, BOB, "$after-switch:localhost"), 100),
            Err(PlaybackError::NoWinner)
        );
    }
}

#[cfg(test)]
mod live_delivery_tests {
    use std::collections::VecDeque;
    use std::sync::{Arc, Mutex};
    use std::time::{Duration, Instant};

    use matrix_sdk::ruma::serde::Raw;
    use matrix_sdk::test_utils::mocks::MatrixMockServer;
    use matrix_sdk_base::RequestedRequiredStates;
    use serde_json::json;

    const PLAIN: &str = "!plain:localhost";
    const LOCKED: &str = "!locked:localhost";
    const ME: &str = "@alice:localhost";
    const HEX32: &str = "0123456789abcdef0123456789abcdef";
    const HEX64: &str = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

    fn raw<T>(value: serde_json::Value) -> Raw<T> {
        Raw::from_json_string(value.to_string()).unwrap()
    }

    fn member(user: &str) -> Raw<matrix_sdk::ruma::events::AnySyncStateEvent> {
        raw(json!({
            "type": "m.room.member", "state_key": user, "sender": user,
            "event_id": "$me", "origin_server_ts": 1_700_000_000_000u64,
            "content": { "membership": "join" },
        }))
    }

    fn create() -> Raw<matrix_sdk::ruma::events::AnySyncStateEvent> {
        raw(json!({
            "type": "m.room.create", "state_key": "", "sender": ME,
            "event_id": "$create", "origin_server_ts": 1_700_000_000_000u64,
            "content": { "creator": ME, "room_version": "10" },
        }))
    }

    fn encryption() -> Raw<matrix_sdk::ruma::events::AnySyncStateEvent> {
        raw(json!({
            "type": "m.room.encryption", "state_key": "", "sender": ME,
            "event_id": "$encryption", "origin_server_ts": 1_700_000_000_000u64,
            "content": { "algorithm": "m.megolm.v1.aes-sha2" },
        }))
    }

    fn control(event_id: &str) -> serde_json::Value {
        json!({
            "type": "org.lightning.playback",
            "event_id": event_id,
            "sender": "@bob:localhost",
            "origin_server_ts": 1_700_000_000_001u64,
            "content": {
                "v": 1, "kind": "control", "clock": 7, "control_id": HEX32,
                "source_revision": HEX64, "position_ms": 42_000, "playing": true,
                "rate_milli": 1000,
                "m.relates_to": { "rel_type": "m.reference", "event_id": "$session:localhost" },
            },
        })
    }

    fn message(event_id: &str) -> serde_json::Value {
        json!({
            "type": "m.room.message",
            "event_id": event_id,
            "sender": "@bob:localhost",
            "origin_server_ts": 1_700_000_000_002u64,
            "content": { "msgtype": "m.text", "body": "barrier" },
        })
    }

    fn delivery_events(events: &Arc<Mutex<VecDeque<String>>>) -> Vec<serde_json::Value> {
        events
            .lock()
            .unwrap()
            .iter()
            .filter_map(|raw| serde_json::from_str(raw).ok())
            .filter(|value: &serde_json::Value| value["type"] == "product_event")
            .collect()
    }

    fn timeline_events(events: &Arc<Mutex<VecDeque<String>>>) -> usize {
        events
            .lock()
            .unwrap()
            .iter()
            .filter(|raw| raw.contains("\"type\":\"timeline_event\""))
            .count()
    }

    #[test]
    fn a_live_sdk_control_reaches_the_view_and_a_plaintext_injection_does_not() {
        let rt = tokio::runtime::Runtime::new().expect("runtime");
        let (client, _server) = rt.block_on(async {
            let server = MatrixMockServer::new().await;
            server.mock_room_state_encryption().plain().mount().await;
            let client = server.client_builder().build().await;
            let mut response = matrix_sdk::ruma::api::client::sync::sync_events::v5::Response::new(
                "pos-1".to_owned(),
            );
            let mut plain =
                matrix_sdk::ruma::api::client::sync::sync_events::v5::response::Room::default();
            plain.required_state = vec![create(), member(ME)];
            response.rooms.insert(
                matrix_sdk::ruma::room_id!("!plain:localhost").to_owned(),
                plain,
            );
            let mut locked =
                matrix_sdk::ruma::api::client::sync::sync_events::v5::response::Room::default();
            locked.required_state = vec![create(), encryption(), member(ME)];
            response.rooms.insert(
                matrix_sdk::ruma::room_id!("!locked:localhost").to_owned(),
                locked,
            );
            client
                .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
                .await
                .expect("initial sync processed");
            (client, server)
        });

        let events: Arc<Mutex<VecDeque<String>>> = Arc::new(Mutex::new(VecDeque::new()));
        crate::install_event_handlers(
            &client,
            Arc::clone(&events),
            Arc::new(crate::timeline::TimelineRegistry::new(Arc::clone(&events))),
            Default::default(),
            Default::default(),
            Default::default(),
            Arc::new(crate::VerificationStartGate::default()),
            Arc::new(crate::syncnotify::SyncNotify::default()),
        );

        rt.block_on(async {
            let mut response = matrix_sdk::ruma::api::client::sync::sync_events::v5::Response::new(
                "pos-2".to_owned(),
            );
            let mut plain =
                matrix_sdk::ruma::api::client::sync::sync_events::v5::response::Room::default();
            plain.timeline = vec![
                raw(control("$live-control:localhost")),
                raw(message("$plain-barrier:localhost")),
            ];
            response.rooms.insert(
                matrix_sdk::ruma::room_id!("!plain:localhost").to_owned(),
                plain,
            );
            let mut locked =
                matrix_sdk::ruma::api::client::sync::sync_events::v5::response::Room::default();
            locked.timeline = vec![
                raw(control("$injected:localhost")),
                raw(message("$locked-barrier:localhost")),
            ];
            response.rooms.insert(
                matrix_sdk::ruma::room_id!("!locked:localhost").to_owned(),
                locked,
            );
            client
                .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
                .await
                .expect("live sync processed");
        });

        let deadline = Instant::now() + Duration::from_secs(10);
        while timeline_events(&events) < 2 && Instant::now() < deadline {
            std::thread::sleep(Duration::from_millis(20));
        }
        let delivered = delivery_events(&events);
        assert_eq!(
            delivered.len(),
            1,
            "only the plaintext room's decrypted control may reach the view: {delivered:?}"
        );
        assert_eq!(delivered[0]["room_id"], PLAIN);
        assert_eq!(delivered[0]["session_id"], "$session:localhost");
        assert_eq!(delivered[0]["event_id"], "$live-control:localhost");
        assert_eq!(delivered[0]["sender"], "@bob:localhost");
        assert_eq!(delivered[0]["encrypted"], false);
        assert_eq!(delivered[0]["from_history"], false);
    }
}
