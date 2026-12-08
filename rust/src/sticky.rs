//! Pure, memory-only store for MSC4354 stable MatrixRTC memberships.
//!
//! Liveness comes only from the server's relative sticky TTL measured from
//! monotonic receipt. `origin_server_ts` is an ordering key, never a clock.
#![allow(dead_code)]

use std::collections::{BTreeMap, HashMap};

use serde_json::Value;

use crate::rtc::{
    parse_stable_call_membership, AuthenticatedDevice, CallIntent, RtcTransport,
    MembershipAction,
};

pub(crate) const MAX_STICKY_MEMBERS: usize = 128;
pub(crate) const MAX_STICKY_CANDIDATES: usize = 512;
pub(crate) const MAX_STICKY_TOMBSTONES: usize = 512;
pub(crate) const MAX_STICKY_LIFETIME_MS: u64 = 60 * 60 * 1000;

const MAX_WIRE_LEN: usize = 255;

const STABLE_EVENT_TYPE: &str = "m.rtc.member";
const UNSTABLE_EVENT_TYPE: &str = "org.matrix.msc4143.rtc.member";

fn sane(value: &str) -> Option<&str> {
    if value.is_empty() || value.len() > MAX_WIRE_LEN {
        return None;
    }
    if value.chars().any(char::is_control) {
        return None;
    }
    Some(value)
}

fn sticky_key(content: &Value) -> Option<&str> {
    let object = content.as_object()?;
    sane(
        object
            .get("sticky_key")
            .or_else(|| object.get("msc4354_sticky_key"))?
            .as_str()?,
    )
}

/// Stable and unstable spellings of the same protocol event type.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub(crate) enum StickyEventType {
    Stable4143,
}

pub(crate) fn normalize_sticky_event_type(value: &str) -> Option<StickyEventType> {
    match value {
        STABLE_EVENT_TYPE | UNSTABLE_EVENT_TYPE => Some(StickyEventType::Stable4143),
        _ => None,
    }
}

/// MSC4354's map tie-break: highest intended expiry, then highest event ID.
#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub(crate) struct StickyOrder {
    pub intended_expiry_ms: u64,
    pub event_id: String,
}

#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord)]
struct StickyBaseKey {
    room_id: String,
    sender: String,
    event_type: StickyEventType,
    sticky_key: String,
}

/// A device that authenticated this member, if the SDK metadata resolved one.
/// `None` is a distinct unknown identity, never an empty device ID.
#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord)]
struct StickyIdentity(Option<String>);

#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord)]
struct StickyMemberKey {
    base: StickyBaseKey,
    identity: StickyIdentity,
}

#[derive(Clone, Debug)]
pub(crate) struct StickyMember {
    pub room_id: String,
    pub sender: String,
    pub sticky_key: String,
    pub identity: Option<String>,
    pub event_id: String,
    pub member_id: String,
    pub slot_id: String,
    pub intent: Option<CallIntent>,
    pub transports: Vec<RtcTransport>,
    pub authenticated: Option<AuthenticatedDevice>,
    pub order: StickyOrder,
    pub received_at_ms: u64,
    pub expires_at_ms: u64,
    retain_until_ms: u64,
}

#[derive(Clone, Debug)]
struct SeenEvent {
    room_id: String,
    order: StickyOrder,
    key: Option<StickyMemberKey>,
    expires_at_ms: u64,
    upgradable: bool,
}

#[derive(Clone, Debug)]
struct Block {
    order: StickyOrder,
    expires_at_ms: u64,
}

#[derive(Clone, Debug)]
struct Candidate {
    generation: u64,
    room_generation: u64,
    room_id: String,
    event_type: StickyEventType,
    event_id: String,
    sender: String,
    server_ttl_ms: Option<u64>,
    origin_server_ts_ms: u64,
    sticky_duration_ms: Option<u64>,
    received_at_ms: u64,
    expires_at_ms: u64,
}

#[derive(Clone, Debug)]
struct EventMeta {
    generation: u64,
    room_generation: u64,
    room_id: String,
    event_type: StickyEventType,
    event_id: String,
    sender: String,
    server_ttl_ms: Option<u64>,
    origin_server_ts_ms: u64,
    sticky_duration_ms: Option<u64>,
}

pub(crate) struct StickyEventInput<'a> {
    pub account_generation: u64,
    pub room_generation: u64,
    pub room_id: &'a str,
    pub event_type: &'a str,
    pub event_id: &'a str,
    pub sender: &'a str,
    pub content: &'a Value,
    pub authenticated: Option<AuthenticatedDevice>,
    pub server_ttl_ms: Option<u64>,
    pub origin_server_ts_ms: u64,
    pub sticky_duration_ms: Option<u64>,
}

pub(crate) struct StickyCandidateInput<'a> {
    pub account_generation: u64,
    pub room_generation: u64,
    pub room_id: &'a str,
    pub event_type: &'a str,
    pub event_id: &'a str,
    pub sender: &'a str,
    pub server_ttl_ms: Option<u64>,
    pub origin_server_ts_ms: u64,
    pub sticky_duration_ms: Option<u64>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum StickyIngest {
    Applied,
    Duplicate,
    Ignored,
    Expired,
    NotJoined,
    Retired,
    Stale,
    Incomplete,
    Redacted,
}

#[derive(Clone, Debug)]
pub(crate) struct StickyView {
    pub members: Vec<StickyMember>,
    pub incomplete: bool,
}

impl StickyEventInput<'_> {
    fn meta(&self) -> Option<EventMeta> {
        Some(EventMeta {
            generation: self.account_generation,
            room_generation: self.room_generation,
            room_id: sane(self.room_id)?.to_owned(),
            event_type: normalize_sticky_event_type(self.event_type)?,
            event_id: sane(self.event_id)?.to_owned(),
            sender: sane(self.sender)?.to_owned(),
            server_ttl_ms: self.server_ttl_ms,
            origin_server_ts_ms: self.origin_server_ts_ms,
            sticky_duration_ms: self.sticky_duration_ms,
        })
    }
}

impl StickyCandidateInput<'_> {
    fn meta(&self) -> Option<EventMeta> {
        Some(EventMeta {
            generation: self.account_generation,
            room_generation: self.room_generation,
            room_id: sane(self.room_id)?.to_owned(),
            event_type: normalize_sticky_event_type(self.event_type)?,
            event_id: sane(self.event_id)?.to_owned(),
            sender: sane(self.sender)?.to_owned(),
            server_ttl_ms: self.server_ttl_ms,
            origin_server_ts_ms: self.origin_server_ts_ms,
            sticky_duration_ms: self.sticky_duration_ms,
        })
    }
}

impl Candidate {
    fn meta(&self) -> EventMeta {
        EventMeta {
            generation: self.generation,
            room_generation: self.room_generation,
            room_id: self.room_id.clone(),
            event_type: self.event_type,
            event_id: self.event_id.clone(),
            sender: self.sender.clone(),
            server_ttl_ms: self.server_ttl_ms,
            origin_server_ts_ms: self.origin_server_ts_ms,
            sticky_duration_ms: self.sticky_duration_ms,
        }
    }
}

pub(crate) struct StickyStore {
    generation: u64,
    retired: bool,
    room_generations: BTreeMap<String, u64>,
    incomplete: BTreeMap<String, bool>,
    members: BTreeMap<StickyMemberKey, StickyMember>,
    seen: HashMap<String, SeenEvent>,
    blocks: BTreeMap<StickyMemberKey, Block>,
    redactions: BTreeMap<(String, String), u64>,
    candidates: HashMap<String, Candidate>,
}

impl StickyStore {
    pub(crate) fn new(account_generation: u64) -> Self {
        Self {
            generation: account_generation,
            retired: false,
            room_generations: BTreeMap::new(),
            incomplete: BTreeMap::new(),
            members: BTreeMap::new(),
            seen: HashMap::new(),
            blocks: BTreeMap::new(),
            redactions: BTreeMap::new(),
            candidates: HashMap::new(),
        }
    }

    pub(crate) fn retire(&mut self, account_generation: u64) -> bool {
        if account_generation != self.generation {
            return false;
        }
        self.clear();
        self.retired = true;
        true
    }

    pub(crate) fn room_generation(&self, room_id: &str) -> u64 {
        self.room_generations.get(room_id).copied().unwrap_or(0)
    }

    /// End this room lifetime. Late delivery stamped with the old generation
    /// is rejected; a reopen starts at the returned generation.
    pub(crate) fn retire_room(&mut self, account_generation: u64, room_id: &str) -> Option<u64> {
        if account_generation != self.generation || self.retired {
            return None;
        }
        self.members.retain(|key, _| key.base.room_id != room_id);
        self.seen.retain(|_, seen| seen.room_id != room_id);
        self.blocks.retain(|key, _| key.base.room_id != room_id);
        self.redactions
            .retain(|(room, _), _| room.as_str() != room_id);
        self.candidates
            .retain(|_, candidate| candidate.room_id != room_id);
        self.incomplete.remove(room_id);
        let next = self.room_generation(room_id).saturating_add(1);
        self.room_generations.insert(room_id.to_owned(), next);
        Some(next)
    }

    /// Remember a delivered event before its ciphertext can be decrypted. The
    /// receipt time is kept so a late decryption loses the elapsed TTL.
    pub(crate) fn remember_candidate(
        &mut self,
        input: StickyCandidateInput<'_>,
        received_at_ms: u64,
    ) -> StickyIngest {
        self.purge(received_at_ms);
        if self.retired || input.account_generation != self.generation {
            return StickyIngest::Retired;
        }
        let Some(meta) = input.meta() else {
            return StickyIngest::Ignored;
        };
        if meta.room_generation != self.room_generation(&meta.room_id) {
            return StickyIngest::Stale;
        }
        if self
            .seen
            .get(&meta.event_id)
            .is_some_and(|seen| !seen.upgradable || meta.liveness_ttl().is_none())
        {
            return StickyIngest::Duplicate;
        }
        if self.candidates.contains_key(&meta.event_id) {
            return StickyIngest::Duplicate;
        }
        if self.redaction_applies(&meta.room_id, &meta.event_id) {
            return StickyIngest::Redacted;
        }
        if self.room_candidates(&meta.room_id) >= MAX_STICKY_CANDIDATES {
            self.mark_incomplete(&meta.room_id);
            return StickyIngest::Incomplete;
        }
        let Some(expires_at_ms) = meta.liveness(received_at_ms) else {
            return StickyIngest::NotJoined;
        };
        self.candidates.insert(
            meta.event_id.clone(),
            Candidate {
                generation: meta.generation,
                room_generation: meta.room_generation,
                room_id: meta.room_id,
                event_type: meta.event_type,
                event_id: meta.event_id,
                sender: meta.sender,
                server_ttl_ms: meta.server_ttl_ms,
                origin_server_ts_ms: meta.origin_server_ts_ms,
                sticky_duration_ms: meta.sticky_duration_ms,
                received_at_ms,
                expires_at_ms,
            },
        );
        StickyIngest::Applied
    }

    /// Resolve a remembered ciphertext with its decrypted content. `now_ms`
    /// is the decryption time; the member's deadline still starts at receipt.
    pub(crate) fn resolve_candidate(
        &mut self,
        room_id: &str,
        room_generation: u64,
        event_id: &str,
        content: &Value,
        authenticated: Option<AuthenticatedDevice>,
        now_ms: u64,
    ) -> StickyIngest {
        self.purge(now_ms);
        if self.retired {
            return StickyIngest::Retired;
        }
        let Some(room_id) = sane(room_id) else {
            return StickyIngest::Ignored;
        };
        if room_generation != self.room_generation(room_id) {
            return StickyIngest::Stale;
        }
        let Some(candidate) = self.candidates.remove(event_id) else {
            if self.seen.contains_key(event_id) {
                return StickyIngest::Expired;
            }
            return StickyIngest::Ignored;
        };
        if candidate.generation != self.generation {
            return StickyIngest::Retired;
        }
        if candidate.room_id != room_id
            || candidate.room_generation != self.room_generation(&candidate.room_id)
        {
            return StickyIngest::Stale;
        }
        if let Some(seen) = self.seen.get(event_id) {
            if !seen.upgradable {
                return StickyIngest::Duplicate;
            }
            self.seen.remove(event_id);
        }
        let meta = candidate.meta();
        if self.redaction_applies(&meta.room_id, event_id) {
            return StickyIngest::Redacted;
        }
        self.ingest(
            meta,
            content,
            authenticated,
            candidate.received_at_ms,
            now_ms,
        )
    }

    pub(crate) fn apply(
        &mut self,
        input: StickyEventInput<'_>,
        received_at_ms: u64,
        now_ms: u64,
    ) -> StickyIngest {
        self.purge(now_ms);
        if self.retired || input.account_generation != self.generation {
            return StickyIngest::Retired;
        }
        let Some(meta) = input.meta() else {
            return StickyIngest::Ignored;
        };
        if meta.room_generation != self.room_generation(&meta.room_id) {
            return StickyIngest::Stale;
        }
        if self.redaction_applies(&meta.room_id, &meta.event_id) {
            return StickyIngest::Redacted;
        }
        if let Some(seen) = self.seen.get(&meta.event_id) {
            if !seen.upgradable || meta.liveness_ttl().is_none() {
                return StickyIngest::Duplicate;
            }
            self.seen.remove(&meta.event_id);
        }
        if let Some(candidate) = self.candidates.remove(&meta.event_id) {
            if candidate.generation != self.generation {
                return StickyIngest::Retired;
            }
            if candidate.room_generation != self.room_generation(&candidate.room_id) {
                return StickyIngest::Stale;
            }
            let candidate_meta = candidate.meta();
            if candidate_meta.liveness_ttl().is_none() && meta.liveness_ttl().is_some() {
                return self.ingest(
                    meta,
                    input.content,
                    input.authenticated,
                    received_at_ms,
                    now_ms,
                );
            }
            return self.ingest(
                candidate_meta,
                input.content,
                input.authenticated,
                candidate.received_at_ms,
                now_ms,
            );
        }
        self.ingest(
            meta,
            input.content,
            input.authenticated,
            received_at_ms,
            now_ms,
        )
    }

    /// A redaction removes the exact event it names and blocks older members
    /// of the same instance from arriving later. It does not name a replacement.
    pub(crate) fn redact(
        &mut self,
        account_generation: u64,
        room_generation: u64,
        room_id: &str,
        redacted_event_id: &str,
        now_ms: u64,
    ) -> StickyIngest {
        self.purge(now_ms);
        if self.retired || account_generation != self.generation {
            return StickyIngest::Retired;
        }
        let Some(room_id) = sane(room_id) else {
            return StickyIngest::Ignored;
        };
        if room_generation != self.room_generation(room_id) {
            return StickyIngest::Stale;
        }
        let Some(redacted_event_id) = sane(redacted_event_id) else {
            return StickyIngest::Ignored;
        };
        let seen = self.seen.get(redacted_event_id).cloned();
        let Some(seen) = seen else {
            let expires_at_ms = now_ms.saturating_add(MAX_STICKY_LIFETIME_MS);
            if self.remember_redaction(redacted_event_id, room_id, expires_at_ms) {
                return StickyIngest::Applied;
            }
            self.mark_incomplete(room_id);
            return StickyIngest::Incomplete;
        };
        if seen.room_id != room_id {
            return StickyIngest::Ignored;
        }
        let removed = seen.key.as_ref().is_some_and(|key| {
            self.members
                .get(key)
                .is_some_and(|member| member.event_id == redacted_event_id)
        });
        if let Some(key) = seen.key.clone() {
            if removed {
                self.members.remove(&key);
            }
            self.block(key.clone(), seen.order.clone(), seen.expires_at_ms);
        }
        let expires_at_ms = seen.expires_at_ms.max(now_ms);
        if !self.remember_redaction(redacted_event_id, room_id, expires_at_ms) {
            self.mark_incomplete(room_id);
        }
        if removed {
            StickyIngest::Applied
        } else {
            StickyIngest::Ignored
        }
    }

    pub(crate) fn view(&mut self, now_ms: u64) -> StickyView {
        self.purge(now_ms);
        self.collect_members(None)
    }

    pub(crate) fn room_view(&mut self, room_id: &str, now_ms: u64) -> StickyView {
        self.purge(now_ms);
        self.collect_members(Some(room_id))
    }

    pub(crate) fn is_incomplete(&self) -> bool {
        self.incomplete.values().any(|incomplete| *incomplete)
    }

    pub(crate) fn room_incomplete(&self, room_id: &str) -> bool {
        self.incomplete.get(room_id).copied().unwrap_or(false)
    }

    fn collect_members(&self, room_id: Option<&str>) -> StickyView {
        let mut members: Vec<StickyMember> = self
            .members
            .values()
            .filter(|member| room_id.is_none_or(|room| member.room_id == room))
            .cloned()
            .collect();
        members.sort_by(|a, b| a.order.cmp(&b.order));
        let incomplete = match room_id {
            Some(room) => self.room_incomplete(room),
            None => self.is_incomplete(),
        };
        StickyView {
            members,
            incomplete,
        }
    }

    fn mark_incomplete(&mut self, room_id: &str) {
        self.incomplete.insert(room_id.to_owned(), true);
    }

    fn room_members(&self, room_id: &str) -> usize {
        self.members
            .keys()
            .filter(|key| key.base.room_id == room_id)
            .count()
    }

    fn room_candidates(&self, room_id: &str) -> usize {
        let generation = self.room_generation(room_id);
        self.candidates
            .values()
            .filter(|candidate| {
                candidate.room_id == room_id && candidate.room_generation == generation
            })
            .count()
    }

    fn redaction_applies(&self, room_id: &str, event_id: &str) -> bool {
        self.redactions
            .contains_key(&(room_id.to_owned(), event_id.to_owned()))
    }

    fn clear(&mut self) {
        self.incomplete.clear();
        self.room_generations.clear();
        self.members.clear();
        self.seen.clear();
        self.blocks.clear();
        self.redactions.clear();
        self.candidates.clear();
    }

    fn ingest(
        &mut self,
        meta: EventMeta,
        content: &Value,
        authenticated: Option<AuthenticatedDevice>,
        received_at_ms: u64,
        now_ms: u64,
    ) -> StickyIngest {
        let Some(sticky_key) = sticky_key(content) else {
            return StickyIngest::Ignored;
        };
        let base = StickyBaseKey {
            room_id: meta.room_id.clone(),
            sender: meta.sender.clone(),
            event_type: meta.event_type,
            sticky_key: sticky_key.to_owned(),
        };
        let order = meta.order();
        let retention_ms = meta.original_until(received_at_ms);
        let parsed = parse_stable_call_membership(content, &meta.sender, authenticated);
        let identity = parsed
            .as_ref()
            .and_then(|member| member.authenticated.as_ref())
            .map(|auth| StickyIdentity(Some(auth.device_id.clone())))
            .unwrap_or(StickyIdentity(None));
        let key = StickyMemberKey { base, identity };
        if let Some(member) = parsed {
            if member.sticky_key != sticky_key {
                self.record(meta, None, order, received_at_ms, retention_ms, false);
                return StickyIngest::Ignored;
            }
            if self
                .blocks
                .get(&key)
                .is_some_and(|block| block.order >= order)
            {
                self.record(meta, Some(key), order, received_at_ms, retention_ms, false);
                return StickyIngest::Ignored;
            }
            return match member.action {
                MembershipAction::Leave => self.leave(meta, key, order, received_at_ms),
                MembershipAction::Join => {
                    self.join(meta, key, order, received_at_ms, now_ms, member)
                }
            };
        }
        if content
            .as_object()
            .is_some_and(|object| object.contains_key("member"))
        {
            self.record(meta, None, order, received_at_ms, retention_ms, false);
            return StickyIngest::Ignored;
        }
        if self
            .blocks
            .get(&key)
            .is_some_and(|block| block.order >= order)
        {
            self.record(meta, Some(key), order, received_at_ms, retention_ms, false);
            return StickyIngest::Ignored;
        }
        self.leave(meta, key, order, received_at_ms)
    }

    fn join(
        &mut self,
        meta: EventMeta,
        key: StickyMemberKey,
        order: StickyOrder,
        received_at_ms: u64,
        now_ms: u64,
        member: crate::rtc::StableCallMembership,
    ) -> StickyIngest {
        let retain_until_ms = meta.original_until(received_at_ms);
        let Some(ttl_ms) = meta.liveness_ttl() else {
            self.record(
                meta,
                Some(key),
                order,
                received_at_ms,
                retain_until_ms,
                true,
            );
            return StickyIngest::NotJoined;
        };
        let expires_at_ms = received_at_ms.saturating_add(ttl_ms);
        if expires_at_ms <= now_ms {
            self.block(key.clone(), order.clone(), retain_until_ms);
            self.record(
                meta,
                Some(key),
                order,
                received_at_ms,
                retain_until_ms,
                false,
            );
            return StickyIngest::Expired;
        }
        if let Some(existing) = self.members.get(&key) {
            if existing.order >= order {
                self.record(
                    meta,
                    Some(key),
                    order,
                    received_at_ms,
                    retain_until_ms,
                    false,
                );
                return StickyIngest::Ignored;
            }
        } else if self.room_members(&meta.room_id) >= MAX_STICKY_MEMBERS {
            self.mark_incomplete(&meta.room_id);
            self.record(
                meta,
                Some(key),
                order,
                received_at_ms,
                retain_until_ms,
                false,
            );
            return StickyIngest::Incomplete;
        }
        if self.tombstone_count() >= MAX_STICKY_TOMBSTONES {
            self.mark_incomplete(&meta.room_id);
            return StickyIngest::Incomplete;
        }
        let room_id = key.base.room_id.clone();
        let sender = key.base.sender.clone();
        let sticky_key = key.base.sticky_key.clone();
        if !self.record(
            meta.clone(),
            Some(key.clone()),
            order.clone(),
            received_at_ms,
            retain_until_ms,
            false,
        ) {
            return StickyIngest::Incomplete;
        }
        self.members.insert(
            key,
            StickyMember {
                room_id,
                sender,
                sticky_key,
                identity: member
                    .authenticated
                    .as_ref()
                    .map(|auth| auth.device_id.clone()),
                event_id: meta.event_id,
                member_id: member.member_id,
                slot_id: member.slot_id,
                intent: member.intent,
                transports: member.transports,
                authenticated: member.authenticated,
                order,
                received_at_ms,
                expires_at_ms,
                retain_until_ms,
            },
        );
        StickyIngest::Applied
    }

    fn leave(
        &mut self,
        meta: EventMeta,
        key: StickyMemberKey,
        order: StickyOrder,
        received_at_ms: u64,
    ) -> StickyIngest {
        let expired_at_ms = meta.original_until(received_at_ms);
        let removed = self
            .members
            .get(&key)
            .is_some_and(|member| member.order <= order);
        if removed {
            self.members.remove(&key);
        }
        self.block(key.clone(), order.clone(), expired_at_ms);
        self.record(meta, Some(key), order, received_at_ms, expired_at_ms, false);
        if removed {
            StickyIngest::Applied
        } else {
            StickyIngest::Ignored
        }
    }

    fn block(&mut self, key: StickyMemberKey, order: StickyOrder, expires_at_ms: u64) {
        match self.blocks.get_mut(&key) {
            Some(existing) if existing.order >= order => {}
            _ => {
                if !self.blocks.contains_key(&key)
                    && self.tombstone_count() >= MAX_STICKY_TOMBSTONES
                {
                    self.mark_incomplete(&key.base.room_id);
                    return;
                }
                self.blocks.insert(
                    key,
                    Block {
                        order,
                        expires_at_ms,
                    },
                );
            }
        }
    }

    fn record(
        &mut self,
        meta: EventMeta,
        key: Option<StickyMemberKey>,
        order: StickyOrder,
        _received_at_ms: u64,
        expires_at_ms: u64,
        upgradable: bool,
    ) -> bool {
        if self.seen.contains_key(&meta.event_id) {
            return true;
        }
        if self.tombstone_count() >= MAX_STICKY_TOMBSTONES {
            self.mark_incomplete(&meta.room_id);
            return false;
        }
        self.seen.insert(
            meta.event_id,
            SeenEvent {
                room_id: meta.room_id,
                order,
                key,
                expires_at_ms,
                upgradable,
            },
        );
        true
    }

    fn remember_redaction(&mut self, event_id: &str, room_id: &str, expires_at_ms: u64) -> bool {
        let key = (room_id.to_owned(), event_id.to_owned());
        if let Some(existing) = self.redactions.get_mut(&key) {
            *existing = (*existing).max(expires_at_ms);
            return true;
        }
        if self.tombstone_count() >= MAX_STICKY_TOMBSTONES {
            return false;
        }
        self.redactions.insert(key, expires_at_ms);
        true
    }

    fn tombstone_count(&self) -> usize {
        self.seen.len() + self.blocks.len() + self.redactions.len()
    }

    fn purge(&mut self, now_ms: u64) {
        let expired: Vec<(StickyMemberKey, StickyMember)> = self
            .members
            .iter()
            .filter(|(_, member)| member.expires_at_ms <= now_ms)
            .map(|(key, member)| (key.clone(), member.clone()))
            .collect();
        for (key, member) in expired {
            self.members.remove(&key);
            self.block(key.clone(), member.order, member.retain_until_ms);
        }
        let expired_candidates: Vec<Candidate> = self
            .candidates
            .values()
            .filter(|candidate| candidate.expires_at_ms <= now_ms)
            .cloned()
            .collect();
        for candidate in expired_candidates {
            self.candidates.remove(&candidate.event_id);
            if candidate.room_generation != self.room_generation(&candidate.room_id) {
                continue;
            }
            if self
                .seen
                .get(&candidate.event_id)
                .is_some_and(|seen| seen.upgradable)
            {
                self.seen.remove(&candidate.event_id);
            }
            let meta = candidate.meta();
            let order = meta.order();
            let retention_ms = meta.original_until(candidate.received_at_ms);
            self.record(
                meta,
                None,
                order,
                candidate.received_at_ms,
                retention_ms,
                false,
            );
        }
        self.seen.retain(|_, seen| seen.expires_at_ms > now_ms);
        self.blocks.retain(|_, block| block.expires_at_ms > now_ms);
        self.redactions
            .retain(|_, expires_at_ms| *expires_at_ms > now_ms);
    }
}

impl EventMeta {
    fn order(&self) -> StickyOrder {
        StickyOrder {
            intended_expiry_ms: self.origin_server_ts_ms.saturating_add(
                self.sticky_duration_ms
                    .unwrap_or(0)
                    .min(MAX_STICKY_LIFETIME_MS),
            ),
            event_id: self.event_id.clone(),
        }
    }

    /// Authoritative remaining lifetime, bounded to MSC4354's one-hour maximum.
    fn liveness_ttl(&self) -> Option<u64> {
        self.server_ttl_ms
            .filter(|ttl| *ttl > 0)
            .map(|ttl| ttl.min(MAX_STICKY_LIFETIME_MS))
    }

    fn liveness(&self, received_at_ms: u64) -> Option<u64> {
        self.liveness_ttl()
            .map(|ttl| received_at_ms.saturating_add(ttl))
    }

    fn original_until(&self, received_at_ms: u64) -> u64 {
        let declared = self
            .sticky_duration_ms
            .unwrap_or(0)
            .min(MAX_STICKY_LIFETIME_MS);
        let remaining = self.server_ttl_ms.unwrap_or(0).min(MAX_STICKY_LIFETIME_MS);
        received_at_ms.saturating_add(declared.max(remaining))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn content(member_id: &str, membership: &str) -> Value {
        json!({
            "slot_id": "m.call#room",
            "member": { "id": member_id, "membership": membership },
            "application": { "type": "m.call", "intent": "m.audio" },
            "sticky_key": member_id
        })
    }

    fn withdrawal(member_id: &str) -> Value {
        json!({ "sticky_key": member_id })
    }

    fn device(user: &str, device: &str) -> Option<AuthenticatedDevice> {
        Some(AuthenticatedDevice {
            user_id: user.to_owned(),
            device_id: device.to_owned(),
        })
    }

    fn apply<'a>(
        store: &mut StickyStore,
        room: &'a str,
        event_type: &'a str,
        event_id: &'a str,
        sender: &'a str,
        content: &'a Value,
        authenticated: Option<AuthenticatedDevice>,
        ttl: Option<u64>,
        origin: u64,
        duration: Option<u64>,
        received: u64,
        now: u64,
    ) -> StickyIngest {
        let room_generation = store.room_generation(room);
        store.apply(
            StickyEventInput {
                account_generation: 1,
                room_generation,
                room_id: room,
                event_type,
                event_id,
                sender,
                content,
                authenticated,
                server_ttl_ms: ttl,
                origin_server_ts_ms: origin,
                sticky_duration_ms: duration,
            },
            received,
            now,
        )
    }

    fn join<'a>(
        store: &mut StickyStore,
        room: &'a str,
        event_id: &'a str,
        member_id: &'a str,
        device_id: &'a str,
        ttl: u64,
        origin: u64,
        received: u64,
        now: u64,
    ) -> StickyIngest {
        apply(
            store,
            room,
            STABLE_EVENT_TYPE,
            event_id,
            "@a:x",
            &content(member_id, "join"),
            device("@a:x", device_id),
            Some(ttl),
            origin,
            Some(ttl),
            received,
            now,
        )
    }

    fn redact(store: &mut StickyStore, room: &str, event_id: &str, now: u64) -> StickyIngest {
        let room_generation = store.room_generation(room);
        store.redact(1, room_generation, room, event_id, now)
    }

    fn resolve(
        store: &mut StickyStore,
        room: &str,
        event_id: &str,
        content: &Value,
        authenticated: Option<AuthenticatedDevice>,
        now: u64,
    ) -> StickyIngest {
        let room_generation = store.room_generation(room);
        store.resolve_candidate(room, room_generation, event_id, content, authenticated, now)
    }

    #[test]
    fn permutations_converge() {
        let events = [
            ("$a", "m1", 100, 10),
            ("$b", "m2", 200, 20),
            ("$c", "m3", 50, 5),
        ];
        let mut expected = None;
        for order in [[0, 1, 2], [2, 1, 0], [1, 0, 2], [0, 2, 1]] {
            let mut store = StickyStore::new(1);
            for index in order {
                let (event_id, member_id, origin, ttl) = events[index];
                join(
                    &mut store, "!r:x", event_id, member_id, "DEV", ttl, origin, 1_000, 1_000,
                );
            }
            let members: Vec<_> = store
                .view(1_000)
                .members
                .into_iter()
                .map(|member| member.member_id)
                .collect();
            if let Some(expected) = &expected {
                assert_eq!(&members, expected);
            } else {
                expected = Some(members);
            }
        }
    }

    #[test]
    fn ordering_is_intended_expiry_then_event_id() {
        let mut store = StickyStore::new(1);
        join(
            &mut store,
            "!r:x",
            "$z",
            "late-but-low-id",
            "D",
            10_000,
            100,
            1,
            1,
        );
        join(
            &mut store,
            "!r:x",
            "$a",
            "early-but-high-id",
            "D",
            10_000,
            200,
            1,
            1,
        );
        let members = store.view(1).members;
        assert_eq!(members[0].event_id, "$z");
        assert_eq!(members[1].event_id, "$a");
    }

    #[test]
    fn equal_intended_expiry_ties_on_highest_event_id() {
        let mut store = StickyStore::new(1);
        apply(
            &mut store,
            "!r:x",
            STABLE_EVENT_TYPE,
            "$a",
            "@a:x",
            &content("same", "join"),
            device("@a:x", "D"),
            Some(10_000),
            100,
            Some(1_000),
            1,
            1,
        );
        apply(
            &mut store,
            "!r:x",
            UNSTABLE_EVENT_TYPE,
            "$z",
            "@a:x",
            &content("same", "join"),
            device("@a:x", "D"),
            Some(10_000),
            100,
            Some(1_000),
            1,
            1,
        );
        let members = store.view(1).members;
        assert_eq!(members.len(), 1);
        assert_eq!(members[0].event_id, "$z");
    }

    #[test]
    fn duplicate_same_event_with_changed_ttl_does_not_extend() {
        let mut store = StickyStore::new(1);
        assert_eq!(
            join(&mut store, "!r:x", "$a", "m1", "D", 1_000, 0, 1_000, 1_000),
            StickyIngest::Applied
        );
        assert_eq!(
            join(&mut store, "!r:x", "$a", "m1", "D", 60_000, 0, 1_000, 1_500),
            StickyIngest::Duplicate
        );
        assert_eq!(store.view(1_999).members.len(), 1);
        assert!(store.view(2_000).members.is_empty());
    }

    #[test]
    fn duplicate_within_original_lifetime_does_not_resurrect() {
        let mut store = StickyStore::new(1);
        join(&mut store, "!r:x", "$a", "m1", "D", 1_000, 0, 1_000, 1_000);
        assert_eq!(
            join(&mut store, "!r:x", "$a", "m1", "D", 60_000, 0, 1_999, 1_999),
            StickyIngest::Duplicate
        );
        assert_eq!(store.view(1_999).members.len(), 1);
        assert!(store.view(2_000).members.is_empty());
    }

    #[test]
    fn duplicate_after_expiry_does_not_resurrect() {
        let mut store = StickyStore::new(1);
        apply(
            &mut store,
            "!r:x",
            STABLE_EVENT_TYPE,
            "$a",
            "@a:x",
            &content("m1", "join"),
            device("@a:x", "D"),
            Some(100),
            0,
            Some(10_000),
            1_000,
            1_000,
        );
        assert!(store.view(2_000).members.is_empty());
        assert_eq!(
            apply(
                &mut store,
                "!r:x",
                STABLE_EVENT_TYPE,
                "$a",
                "@a:x",
                &content("m1", "join"),
                device("@a:x", "D"),
                Some(60_000),
                0,
                Some(10_000),
                2_001,
                2_001,
            ),
            StickyIngest::Duplicate
        );
        assert!(store.view(2_001).members.is_empty());
    }

    #[test]
    fn ttl_less_copy_then_positive_ttl_establishes() {
        let mut store = StickyStore::new(1);
        assert_eq!(
            apply(
                &mut store,
                "!r:x",
                STABLE_EVENT_TYPE,
                "$a",
                "@a:x",
                &content("m1", "join"),
                device("@a:x", "D"),
                None,
                0,
                Some(10_000),
                1_000,
                1_000,
            ),
            StickyIngest::NotJoined
        );
        assert!(store.view(1_000).members.is_empty());
        assert_eq!(
            apply(
                &mut store,
                "!r:x",
                STABLE_EVENT_TYPE,
                "$a",
                "@a:x",
                &content("m1", "join"),
                device("@a:x", "D"),
                Some(10_000),
                0,
                Some(10_000),
                1_500,
                1_500,
            ),
            StickyIngest::Applied
        );
        assert_eq!(store.view(1_500).members.len(), 1);
        assert_eq!(store.view(11_499).members.len(), 1);
        assert!(store.view(11_500).members.is_empty());
    }

    #[test]
    fn positive_ttl_then_ttl_less_copy_does_not_renew() {
        let mut store = StickyStore::new(1);
        join(&mut store, "!r:x", "$a", "m1", "D", 1_000, 0, 1_000, 1_000);
        assert_eq!(
            apply(
                &mut store,
                "!r:x",
                STABLE_EVENT_TYPE,
                "$a",
                "@a:x",
                &content("m1", "join"),
                device("@a:x", "D"),
                None,
                0,
                Some(1_000),
                1_500,
                1_500,
            ),
            StickyIngest::Duplicate
        );
        assert_eq!(store.view(1_999).members.len(), 1);
        assert!(store.view(2_000).members.is_empty());
    }

    #[test]
    fn delayed_decryption_keeps_deadline_against_ttl_less_copy() {
        let mut store = StickyStore::new(1);
        assert_eq!(
            store.remember_candidate(
                StickyCandidateInput {
                    account_generation: 1,
                    room_generation: 0,
                    room_id: "!r:x",
                    event_type: STABLE_EVENT_TYPE,
                    event_id: "$late",
                    sender: "@a:x",
                    server_ttl_ms: Some(1_000),
                    origin_server_ts_ms: 0,
                    sticky_duration_ms: Some(1_000),
                },
                1_000,
            ),
            StickyIngest::Applied
        );
        assert_eq!(
            resolve(
                &mut store,
                "!r:x",
                "$late",
                &content("m1", "join"),
                device("@a:x", "D"),
                1_400
            ),
            StickyIngest::Applied
        );
        assert_eq!(
            apply(
                &mut store,
                "!r:x",
                STABLE_EVENT_TYPE,
                "$late",
                "@a:x",
                &content("m1", "join"),
                device("@a:x", "D"),
                None,
                0,
                Some(1_000),
                1_500,
                1_500,
            ),
            StickyIngest::Duplicate
        );
        assert_eq!(store.view(1_999).members.len(), 1);
        assert!(store.view(2_000).members.is_empty());
    }

    #[test]
    fn ttl_less_copy_then_positive_candidate_resolves() {
        let mut store = StickyStore::new(1);
        assert_eq!(
            apply(
                &mut store,
                "!r:x",
                STABLE_EVENT_TYPE,
                "$a",
                "@a:x",
                &content("m1", "join"),
                device("@a:x", "D"),
                None,
                0,
                Some(10_000),
                1_000,
                1_000,
            ),
            StickyIngest::NotJoined
        );
        assert_eq!(
            store.remember_candidate(
                StickyCandidateInput {
                    account_generation: 1,
                    room_generation: 0,
                    room_id: "!r:x",
                    event_type: STABLE_EVENT_TYPE,
                    event_id: "$a",
                    sender: "@a:x",
                    server_ttl_ms: Some(1_000),
                    origin_server_ts_ms: 0,
                    sticky_duration_ms: Some(10_000),
                },
                1_200,
            ),
            StickyIngest::Applied
        );
        assert_eq!(
            resolve(
                &mut store,
                "!r:x",
                "$a",
                &content("m1", "join"),
                device("@a:x", "D"),
                1_400
            ),
            StickyIngest::Applied
        );
        assert_eq!(store.view(2_199).members.len(), 1);
        assert!(store.view(2_200).members.is_empty());
    }

    #[test]
    fn ttl_less_candidate_does_not_block_positive_redelivery() {
        let mut store = StickyStore::new(1);
        assert_eq!(
            store.remember_candidate(
                StickyCandidateInput {
                    account_generation: 1,
                    room_generation: 0,
                    room_id: "!r:x",
                    event_type: STABLE_EVENT_TYPE,
                    event_id: "$late",
                    sender: "@a:x",
                    server_ttl_ms: None,
                    origin_server_ts_ms: 0,
                    sticky_duration_ms: Some(1_000),
                },
                1_000,
            ),
            StickyIngest::NotJoined
        );
        assert_eq!(
            apply(
                &mut store,
                "!r:x",
                STABLE_EVENT_TYPE,
                "$late",
                "@a:x",
                &content("m1", "join"),
                device("@a:x", "D"),
                Some(1_000),
                0,
                Some(1_000),
                1_500,
                1_500,
            ),
            StickyIngest::Applied
        );
        assert_eq!(store.view(1_500).members.len(), 1);
    }

    #[test]
    fn tombstone_expiry_boundary() {
        let mut store = StickyStore::new(1);
        apply(
            &mut store,
            "!r:x",
            STABLE_EVENT_TYPE,
            "$member",
            "@a:x",
            &content("m1", "join"),
            device("@a:x", "D"),
            Some(100),
            100,
            Some(1_000),
            1_000,
            1_000,
        );
        assert_eq!(
            apply(
                &mut store,
                "!r:x",
                STABLE_EVENT_TYPE,
                "$old1",
                "@a:x",
                &content("m1", "join"),
                device("@a:x", "D"),
                Some(10_000),
                50,
                Some(1_000),
                1_900,
                1_999,
            ),
            StickyIngest::Ignored
        );
        assert_eq!(
            apply(
                &mut store,
                "!r:x",
                STABLE_EVENT_TYPE,
                "$old2",
                "@a:x",
                &content("m1", "join"),
                device("@a:x", "D"),
                Some(10_000),
                60,
                Some(1_000),
                2_000,
                2_000,
            ),
            StickyIngest::Applied
        );
        assert_eq!(store.view(2_000).members.len(), 1);
    }

    #[test]
    fn expiry_is_a_half_open_boundary() {
        let mut store = StickyStore::new(1);
        join(&mut store, "!r:x", "$a", "m1", "D", 1_000, 0, 1_000, 1_000);
        assert_eq!(store.view(1_999).members.len(), 1);
        assert!(store.view(2_000).members.is_empty());
    }

    #[test]
    fn delayed_decryption_subtracts_elapsed_time() {
        let mut store = StickyStore::new(1);
        assert_eq!(
            store.remember_candidate(
                StickyCandidateInput {
                    account_generation: 1,
                    room_generation: 0,
                    room_id: "!r:x",
                    event_type: STABLE_EVENT_TYPE,
                    event_id: "$late",
                    sender: "@a:x",
                    server_ttl_ms: Some(1_000),
                    origin_server_ts_ms: 0,
                    sticky_duration_ms: Some(1_000),
                },
                1_000,
            ),
            StickyIngest::Applied
        );
        assert_eq!(
            resolve(
                &mut store,
                "!r:x",
                "$late",
                &content("m1", "join"),
                device("@a:x", "D"),
                1_400,
            ),
            StickyIngest::Applied
        );
        assert_eq!(store.view(1_999).members.len(), 1);
        assert!(store.view(2_000).members.is_empty());
    }

    #[test]
    fn late_decryption_after_expiry_does_not_join() {
        let mut store = StickyStore::new(1);
        store.remember_candidate(
            StickyCandidateInput {
                account_generation: 1,
                room_generation: 0,
                room_id: "!r:x",
                event_type: STABLE_EVENT_TYPE,
                event_id: "$late",
                sender: "@a:x",
                server_ttl_ms: Some(1_000),
                origin_server_ts_ms: 0,
                sticky_duration_ms: Some(1_000),
            },
            1_000,
        );
        assert_ne!(
            resolve(
                &mut store,
                "!r:x",
                "$late",
                &content("m1", "join"),
                device("@a:x", "D"),
                2_001,
            ),
            StickyIngest::Applied
        );
        assert!(store.view(2_001).members.is_empty());
    }

    #[test]
    fn redaction_after_join_removes_the_member() {
        let mut store = StickyStore::new(1);
        join(&mut store, "!r:x", "$a", "m1", "D", 10_000, 0, 1, 1);
        assert_eq!(redact(&mut store, "!r:x", "$a", 2), StickyIngest::Applied);
        assert!(store.view(2).members.is_empty());
        assert_eq!(
            join(&mut store, "!r:x", "$a", "m1", "D", 10_000, 0, 2, 2),
            StickyIngest::Redacted
        );
    }

    #[test]
    fn redaction_before_join_cannot_resurrect() {
        let mut store = StickyStore::new(1);
        assert_eq!(redact(&mut store, "!r:x", "$a", 1), StickyIngest::Applied);
        assert_eq!(
            join(&mut store, "!r:x", "$a", "m1", "D", 10_000, 0, 2, 2),
            StickyIngest::Redacted
        );
        assert!(store.view(2).members.is_empty());
    }

    #[test]
    fn redaction_only_affects_its_room() {
        let mut store = StickyStore::new(1);
        join(&mut store, "!r:x", "$a", "m1", "D", 10_000, 0, 1, 1);
        assert_eq!(
            redact(&mut store, "!other:x", "$a", 2),
            StickyIngest::Ignored
        );
        assert_eq!(store.view(2).members.len(), 1);
    }

    #[test]
    fn foreign_unknown_redaction_does_not_hide_actual_room_redaction() {
        let mut store = StickyStore::new(1);
        assert_eq!(
            redact(&mut store, "!other:x", "$a", 1),
            StickyIngest::Applied
        );
        assert_eq!(redact(&mut store, "!r:x", "$a", 2), StickyIngest::Applied);
        assert_eq!(
            join(&mut store, "!r:x", "$a", "m1", "D", 10_000, 3, 3, 3),
            StickyIngest::Redacted
        );
    }

    #[test]
    fn redaction_of_an_expired_member_cannot_bring_it_back() {
        let mut store = StickyStore::new(1);
        join(&mut store, "!r:x", "$a", "m1", "D", 100, 0, 1_000, 1_000);
        assert!(store.view(1_100).members.is_empty());
        assert_eq!(
            redact(&mut store, "!r:x", "$a", 1_200),
            StickyIngest::Applied
        );
        assert_eq!(
            join(&mut store, "!r:x", "$a", "m1", "D", 10_000, 0, 2_000, 1_200),
            StickyIngest::Redacted
        );
        assert!(store.view(1_201).members.is_empty());
    }

    #[test]
    fn leave_removes_and_blocks_older_joins() {
        let mut store = StickyStore::new(1);
        join(&mut store, "!r:x", "$old", "m1", "D", 10_000, 100, 1, 1);
        apply(
            &mut store,
            "!r:x",
            STABLE_EVENT_TYPE,
            "$leave",
            "@a:x",
            &content("m1", "leave"),
            device("@a:x", "D"),
            Some(10_000),
            200,
            Some(10_000),
            2,
            2,
        );
        assert!(store.view(2).members.is_empty());
        assert_eq!(
            join(&mut store, "!r:x", "$old2", "m1", "D", 10_000, 150, 3, 3),
            StickyIngest::Ignored
        );
        assert!(store.view(3).members.is_empty());
    }

    #[test]
    fn a_new_instance_after_leave_is_accepted() {
        let mut store = StickyStore::new(1);
        join(&mut store, "!r:x", "$old", "m1", "D", 10_000, 100, 1, 1);
        apply(
            &mut store,
            "!r:x",
            STABLE_EVENT_TYPE,
            "$leave",
            "@a:x",
            &content("m1", "leave"),
            device("@a:x", "D"),
            Some(10_000),
            200,
            Some(10_000),
            2,
            2,
        );
        assert_eq!(
            join(&mut store, "!r:x", "$new", "m1", "D", 10_000, 300, 3, 3),
            StickyIngest::Applied
        );
        assert_eq!(store.view(3).members.len(), 1);
    }

    #[test]
    fn a_withdrawal_removes_an_unresolved_member() {
        let mut store = StickyStore::new(1);
        apply(
            &mut store,
            "!r:x",
            STABLE_EVENT_TYPE,
            "$a",
            "@a:x",
            &content("m1", "join"),
            None,
            Some(10_000),
            0,
            Some(10_000),
            1,
            1,
        );
        apply(
            &mut store,
            "!r:x",
            STABLE_EVENT_TYPE,
            "$gone",
            "@a:x",
            &withdrawal("m1"),
            None,
            Some(10_000),
            5,
            Some(10_000),
            2,
            2,
        );
        assert!(store.view(2).members.is_empty());
    }

    #[test]
    fn unresolved_withdrawal_does_not_remove_an_authenticated_instance() {
        let mut store = StickyStore::new(1);
        join(&mut store, "!r:x", "$a", "m1", "D", 10_000, 0, 1, 1);
        apply(
            &mut store,
            "!r:x",
            STABLE_EVENT_TYPE,
            "$gone",
            "@a:x",
            &withdrawal("m1"),
            None,
            Some(10_000),
            5,
            Some(10_000),
            2,
            2,
        );
        let members = store.view(2).members;
        assert_eq!(members.len(), 1);
        assert_eq!(members[0].identity.as_deref(), Some("D"));
    }

    #[test]
    fn unresolved_join_and_authenticated_join_stay_distinct() {
        let mut store = StickyStore::new(1);
        apply(
            &mut store,
            "!r:x",
            STABLE_EVENT_TYPE,
            "$u",
            "@a:x",
            &content("m1", "join"),
            None,
            Some(10_000),
            0,
            Some(10_000),
            1,
            1,
        );
        join(&mut store, "!r:x", "$a", "m1", "D", 10_000, 0, 1, 1);
        let members = store.view(1).members;
        assert_eq!(members.len(), 2);
        assert!(members.iter().any(|member| member.identity.is_none()));
        assert!(members
            .iter()
            .any(|member| member.identity.as_deref() == Some("D")));
    }

    #[test]
    fn two_devices_same_key_one_expiry_does_not_block_the_other() {
        let mut store = StickyStore::new(1);
        join(&mut store, "!r:x", "$one", "shared", "DEV1", 1_000, 0, 1, 1);
        join(
            &mut store, "!r:x", "$two", "shared", "DEV2", 10_000, 0, 1, 1,
        );
        let members = store.view(2_000).members;
        assert_eq!(members.len(), 1);
        assert_eq!(members[0].identity.as_deref(), Some("DEV2"));
    }

    #[test]
    fn two_devices_same_key_one_redaction_does_not_remove_the_other() {
        let mut store = StickyStore::new(1);
        join(
            &mut store, "!r:x", "$one", "shared", "DEV1", 10_000, 0, 1, 1,
        );
        join(
            &mut store, "!r:x", "$two", "shared", "DEV2", 10_000, 0, 1, 1,
        );
        assert_eq!(redact(&mut store, "!r:x", "$one", 2), StickyIngest::Applied);
        let members = store.view(2).members;
        assert_eq!(members.len(), 1);
        assert_eq!(members[0].identity.as_deref(), Some("DEV2"));
    }

    #[test]
    fn room_leave_rejects_queued_delivery_and_reopens() {
        let mut store = StickyStore::new(1);
        let old = store.room_generation("!r:x");
        assert_eq!(
            store.remember_candidate(
                StickyCandidateInput {
                    account_generation: 1,
                    room_generation: old,
                    room_id: "!r:x",
                    event_type: STABLE_EVENT_TYPE,
                    event_id: "$queued",
                    sender: "@a:x",
                    server_ttl_ms: Some(10_000),
                    origin_server_ts_ms: 0,
                    sticky_duration_ms: Some(10_000),
                },
                1_000,
            ),
            StickyIngest::Applied
        );
        assert_eq!(store.retire_room(1, "!r:x"), Some(old + 1));
        assert_eq!(
            store.resolve_candidate(
                "!r:x",
                old,
                "$queued",
                &content("m1", "join"),
                device("@a:x", "D"),
                2_000,
            ),
            StickyIngest::Stale
        );
        assert_eq!(
            store.apply(
                StickyEventInput {
                    account_generation: 1,
                    room_generation: old,
                    room_id: "!r:x",
                    event_type: STABLE_EVENT_TYPE,
                    event_id: "$late",
                    sender: "@a:x",
                    content: &content("m1", "join"),
                    authenticated: device("@a:x", "D"),
                    server_ttl_ms: Some(10_000),
                    origin_server_ts_ms: 0,
                    sticky_duration_ms: Some(10_000),
                },
                2_000,
                2_000,
            ),
            StickyIngest::Stale
        );
        assert!(store.room_view("!r:x", 2_000).members.is_empty());
        assert_eq!(
            join(&mut store, "!r:x", "$new", "m1", "D", 10_000, 3_000, 3_000, 3_000),
            StickyIngest::Applied
        );
        assert_eq!(store.room_view("!r:x", 3_000).members.len(), 1);
    }

    #[test]
    fn candidate_memory_is_bounded_across_room_generations() {
        let mut store = StickyStore::new(1);
        for generation in 0..3 {
            assert_eq!(store.room_generation("!r:x"), generation);
            for index in 0..MAX_STICKY_CANDIDATES {
                let event_id = format!("$c{index}");
                assert_eq!(
                    store.remember_candidate(
                        StickyCandidateInput {
                            account_generation: 1,
                            room_generation: generation,
                            room_id: "!r:x",
                            event_type: STABLE_EVENT_TYPE,
                            event_id: &event_id,
                            sender: "@a:x",
                            server_ttl_ms: Some(10_000),
                            origin_server_ts_ms: 0,
                            sticky_duration_ms: Some(10_000),
                        },
                        1_000,
                    ),
                    StickyIngest::Applied
                );
            }
            assert_eq!(store.candidates.len(), MAX_STICKY_CANDIDATES);
            assert_eq!(
                store.remember_candidate(
                    StickyCandidateInput {
                        account_generation: 1,
                        room_generation: generation,
                        room_id: "!r:x",
                        event_type: STABLE_EVENT_TYPE,
                        event_id: "$overflow",
                        sender: "@a:x",
                        server_ttl_ms: Some(10_000),
                        origin_server_ts_ms: 0,
                        sticky_duration_ms: Some(10_000),
                    },
                    1_000,
                ),
                StickyIngest::Incomplete
            );
            assert_eq!(store.retire_room(1, "!r:x"), Some(generation + 1));
            assert!(store.candidates.is_empty());
            assert_eq!(
                store.resolve_candidate(
                    "!r:x",
                    generation,
                    "$c0",
                    &content("m1", "join"),
                    device("@a:x", "D"),
                    2_000,
                ),
                StickyIngest::Stale
            );
        }
        assert_eq!(store.room_generations.len(), 1);
    }

    #[test]
    fn room_leave_clears_the_room_only() {
        let mut store = StickyStore::new(1);
        join(&mut store, "!r:x", "$a", "m1", "D", 10_000, 0, 1, 1);
        join(&mut store, "!other:x", "$b", "m2", "D", 10_000, 0, 1, 1);
        assert_eq!(store.retire_room(1, "!r:x"), Some(1));
        let members = store.view(1).members;
        assert_eq!(members.len(), 1);
        assert_eq!(members[0].room_id, "!other:x");
    }

    #[test]
    fn account_switch_rejects_the_previous_generation() {
        let mut store = StickyStore::new(1);
        join(&mut store, "!r:x", "$a", "m1", "D", 10_000, 0, 1, 1);
        assert!(store.retire(1));
        assert!(store.view(1).members.is_empty());
        assert_eq!(
            join(&mut store, "!r:x", "$a", "m1", "D", 10_000, 0, 2, 2),
            StickyIngest::Retired
        );
        let mut next = StickyStore::new(2);
        assert_eq!(
            next.apply(
                StickyEventInput {
                    account_generation: 1,
                    room_generation: 0,
                    room_id: "!r:x",
                    event_type: STABLE_EVENT_TYPE,
                    event_id: "$a",
                    sender: "@a:x",
                    content: &content("m1", "join"),
                    authenticated: device("@a:x", "D"),
                    server_ttl_ms: Some(10_000),
                    origin_server_ts_ms: 0,
                    sticky_duration_ms: Some(10_000),
                },
                2,
                2,
            ),
            StickyIngest::Retired
        );
        assert!(next.view(2).members.is_empty());
    }

    #[test]
    fn aliases_normalize_without_collapsing_distinct_identities() {
        let mut store = StickyStore::new(1);
        apply(
            &mut store,
            "!r:x",
            STABLE_EVENT_TYPE,
            "$a",
            "@a:x",
            &content("shared", "join"),
            device("@a:x", "DEV1"),
            Some(10_000),
            100,
            Some(10_000),
            1,
            1,
        );
        apply(
            &mut store,
            "!r:x",
            UNSTABLE_EVENT_TYPE,
            "$b",
            "@a:x",
            &content("shared", "join"),
            device("@a:x", "DEV2"),
            Some(10_000),
            100,
            Some(10_000),
            1,
            1,
        );
        let members = store.view(1).members;
        assert_eq!(members.len(), 2);
        assert_eq!(
            members
                .iter()
                .map(|member| member.identity.clone())
                .collect::<Vec<_>>(),
            vec![Some("DEV1".to_owned()), Some("DEV2".to_owned())]
        );
        let mut unknown = StickyStore::new(1);
        apply(
            &mut unknown,
            "!r:x",
            UNSTABLE_EVENT_TYPE,
            "$c",
            "@a:x",
            &content("unknown", "join"),
            None,
            Some(10_000),
            1,
            Some(10_000),
            1,
            1,
        );
        let members = unknown.view(1).members;
        assert_eq!(members.len(), 1);
        assert_eq!(members[0].identity, None);
    }

    #[test]
    fn wall_clock_skew_does_not_change_liveness() {
        let mut store = StickyStore::new(1);
        apply(
            &mut store,
            "!r:x",
            STABLE_EVENT_TYPE,
            "$a",
            "@a:x",
            &content("m1", "join"),
            device("@a:x", "D"),
            Some(1_000),
            u64::MAX / 2,
            Some(u64::MAX),
            5_000,
            5_000,
        );
        assert_eq!(store.view(5_999).members.len(), 1);
        assert!(store.view(6_000).members.is_empty());
    }

    #[test]
    fn missing_or_nonpositive_ttl_is_not_joined() {
        for ttl in [None, Some(0)] {
            let mut store = StickyStore::new(1);
            apply(
                &mut store,
                "!r:x",
                STABLE_EVENT_TYPE,
                "$a",
                "@a:x",
                &content("m1", "join"),
                device("@a:x", "D"),
                ttl,
                0,
                Some(10_000),
                1,
                1,
            );
            assert!(store.view(1).members.is_empty());
        }
    }

    #[test]
    fn member_capacity_overflow_is_incomplete() {
        let mut store = StickyStore::new(1);
        for index in 0..MAX_STICKY_MEMBERS {
            let event_id = format!("$m{index}");
            let member_id = format!("m{index}");
            assert_eq!(
                join(&mut store, "!r:x", &event_id, &member_id, "D", 10_000, 0, 1, 1),
                StickyIngest::Applied
            );
        }
        let event_id = "$overflow";
        assert_eq!(
            join(&mut store, "!r:x", event_id, "overflow", "D", 10_000, 0, 1, 1),
            StickyIngest::Incomplete
        );
        let view = store.view(1);
        assert_eq!(view.members.len(), MAX_STICKY_MEMBERS);
        assert!(view.incomplete);
    }

    #[test]
    fn one_room_overflow_does_not_suppress_another() {
        let mut store = StickyStore::new(1);
        for index in 0..MAX_STICKY_MEMBERS {
            let event_id = format!("$a{index}");
            let member_id = format!("a{index}");
            join(
                &mut store, "!r:x", &event_id, &member_id, "D", 10_000, 0, 1, 1,
            );
        }
        assert_eq!(
            join(
                &mut store,
                "!r:x",
                "$overflow",
                "overflow",
                "D",
                10_000,
                0,
                1,
                1
            ),
            StickyIngest::Incomplete
        );
        assert_eq!(
            join(&mut store, "!other:x", "$b", "b", "D", 10_000, 0, 1, 1),
            StickyIngest::Applied
        );
        let full = store.room_view("!r:x", 1);
        assert_eq!(full.members.len(), MAX_STICKY_MEMBERS);
        assert!(full.incomplete);
        let other = store.room_view("!other:x", 1);
        assert_eq!(other.members.len(), 1);
        assert!(!other.incomplete);
    }

    #[test]
    fn candidate_capacity_overflow_is_incomplete() {
        let mut store = StickyStore::new(1);
        for index in 0..MAX_STICKY_CANDIDATES {
            let event_id = format!("$c{index}");
            assert_eq!(
                store.remember_candidate(
                    StickyCandidateInput {
                        account_generation: 1,
                        room_generation: 0,
                        room_id: "!r:x",
                        event_type: STABLE_EVENT_TYPE,
                        event_id: &event_id,
                        sender: "@a:x",
                        server_ttl_ms: Some(10_000),
                        origin_server_ts_ms: 0,
                        sticky_duration_ms: Some(10_000),
                    },
                    1,
                ),
                StickyIngest::Applied
            );
        }
        assert_eq!(
            store.remember_candidate(
                StickyCandidateInput {
                    account_generation: 1,
                    room_generation: 0,
                    room_id: "!r:x",
                    event_type: STABLE_EVENT_TYPE,
                    event_id: "$overflow",
                    sender: "@a:x",
                    server_ttl_ms: Some(10_000),
                    origin_server_ts_ms: 0,
                    sticky_duration_ms: Some(10_000),
                },
                1,
            ),
            StickyIngest::Incomplete
        );
        assert!(store.view(1).incomplete);
    }

    #[test]
    fn candidate_overflow_in_one_room_does_not_suppress_another() {
        let mut store = StickyStore::new(1);
        for index in 0..MAX_STICKY_CANDIDATES {
            let event_id = format!("$c{index}");
            assert_eq!(
                store.remember_candidate(
                    StickyCandidateInput {
                        account_generation: 1,
                        room_generation: 0,
                        room_id: "!r:x",
                        event_type: STABLE_EVENT_TYPE,
                        event_id: &event_id,
                        sender: "@a:x",
                        server_ttl_ms: Some(10_000),
                        origin_server_ts_ms: 0,
                        sticky_duration_ms: Some(10_000),
                    },
                    1,
                ),
                StickyIngest::Applied
            );
        }
        assert_eq!(
            store.remember_candidate(
                StickyCandidateInput {
                    account_generation: 1,
                    room_generation: 0,
                    room_id: "!r:x",
                    event_type: STABLE_EVENT_TYPE,
                    event_id: "$overflow",
                    sender: "@a:x",
                    server_ttl_ms: Some(10_000),
                    origin_server_ts_ms: 0,
                    sticky_duration_ms: Some(10_000),
                },
                1,
            ),
            StickyIngest::Incomplete
        );
        assert_eq!(
            store.remember_candidate(
                StickyCandidateInput {
                    account_generation: 1,
                    room_generation: 0,
                    room_id: "!other:x",
                    event_type: STABLE_EVENT_TYPE,
                    event_id: "$other",
                    sender: "@a:x",
                    server_ttl_ms: Some(10_000),
                    origin_server_ts_ms: 0,
                    sticky_duration_ms: Some(10_000),
                },
                1,
            ),
            StickyIngest::Applied
        );
        assert!(store.room_incomplete("!r:x"));
        assert!(!store.room_incomplete("!other:x"));
    }

    #[test]
    fn tombstone_capacity_overflow_is_incomplete() {
        let mut store = StickyStore::new(1);
        for index in 0..=MAX_STICKY_TOMBSTONES {
            let event_id = format!("$t{index}");
            redact(&mut store, "!r:x", &event_id, 1);
        }
        assert!(store.is_incomplete());
    }
}
