//! Room identity warnings and explicit other-user verification.
//!
//! One SDK subscription per visible room, shared by every view of that room
//! and cancelled with the last one. The stream controls warning membership
//! only: `Pinned`, `Verified` and membership removal drop a warning and are
//! never reported as trust facts.
//!
//! The other-user half runs the SDK DM/invite/request side effect only for an
//! explicit user action and keeps the intended target, account lifecycle and
//! operation identity attached to the flow.

use std::{
    collections::{BTreeMap, VecDeque},
    sync::{
        atomic::{AtomicU64, Ordering},
        Arc, Mutex,
    },
};

use futures_util::{FutureExt, Stream, StreamExt};
use matrix_sdk::encryption::verification::VerificationRequestState;
use matrix_sdk::ruma::{OwnedUserId, UserId};
use matrix_sdk_base::crypto::{IdentityState, IdentityStatusChange};
use serde_json::{json, Value};

use crate::timeline::TimelineRegistry;
use crate::{
    advertised_verification_methods, cancel_flow_best_effort, classify_identity_lookup_error,
    classify_verification_error, classify_verification_request_error, drive_ready_request,
    flow_slots_are_live, request_cancel_category, verification_cancelled_event, EventQueueRef,
    FlowSlotGuard, RustClient, VerificationClaim, VerificationFailureCategory,
    VerificationStartGate, SHUTDOWN_FLOW_CANCEL_MS, VERIFICATION_PEER_TICKS, VERIFICATION_POLL_MS,
};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum WarningKind {
    PinViolation,
    VerificationViolation,
}

impl WarningKind {
    fn as_str(self) -> &'static str {
        match self {
            Self::PinViolation => "pin_violation",
            Self::VerificationViolation => "verification_violation",
        }
    }

    fn from_state(state: &IdentityState) -> Option<Self> {
        match state {
            IdentityState::PinViolation => Some(Self::PinViolation),
            IdentityState::VerificationViolation => Some(Self::VerificationViolation),
            IdentityState::Pinned | IdentityState::Verified => None,
        }
    }
}

struct Subscription {
    generation: u64,
    epoch: u64,
    refs: usize,
    revision: u64,
    warnings: BTreeMap<String, WarningKind>,
    abort: Option<tokio::task::AbortHandle>,
}

#[derive(Default)]
struct Inner {
    rooms: BTreeMap<String, Subscription>,
}

/// Ref-counted registry of visible-room subscriptions.
pub struct Registry {
    epoch: AtomicU64,
    next_generation: AtomicU64,
    inner: Mutex<Inner>,
}

impl Registry {
    pub fn new() -> Self {
        Self {
            epoch: AtomicU64::new(1),
            next_generation: AtomicU64::new(0),
            inner: Mutex::new(Inner::default()),
        }
    }

    /// `Some(generation)` asks the caller to start one task; `None` means an
    /// existing subscription for the room was reused.
    pub fn open(&self, room_id: &str) -> Option<u64> {
        let Ok(mut inner) = self.inner.lock() else { return None };
        let epoch = self.epoch.load(Ordering::SeqCst);
        let mut stale = false;
        if let Some(sub) = inner.rooms.get_mut(room_id) {
            if sub.epoch == epoch {
                sub.refs = sub.refs.saturating_add(1);
                return None;
            }
            if let Some(abort) = sub.abort.take() {
                abort.abort();
            }
            stale = true;
        }
        if stale {
            inner.rooms.remove(room_id);
        }
        let generation = self.next_generation.fetch_add(1, Ordering::SeqCst) + 1;
        inner.rooms.insert(
            room_id.to_owned(),
            Subscription {
                generation,
                epoch,
                refs: 1,
                revision: 0,
                warnings: BTreeMap::new(),
                abort: None,
            },
        );
        Some(generation)
    }

    pub fn attach(
        &self,
        room_id: &str,
        generation: u64,
        abort: tokio::task::AbortHandle,
    ) {
        if let Ok(mut inner) = self.inner.lock() {
            if let Some(sub) = inner.rooms.get_mut(room_id) {
                if sub.generation == generation {
                    sub.abort = Some(abort);
                    return;
                }
            }
        }
        abort.abort();
    }

    pub fn close(&self, room_id: &str) {
        let Ok(mut inner) = self.inner.lock() else { return };
        let last = match inner.rooms.get_mut(room_id) {
            Some(sub) => {
                sub.refs = sub.refs.saturating_sub(1);
                sub.refs == 0
            }
            None => false,
        };
        if last {
            if let Some(sub) = inner.rooms.remove(room_id) {
                if let Some(abort) = sub.abort {
                    abort.abort();
                }
            }
        }
    }

    /// Ends every subscription and rejects their later callbacks.
    pub fn close_all(&self) {
        self.epoch.fetch_add(1, Ordering::SeqCst);
        let Ok(mut inner) = self.inner.lock() else { return };
        for (_, sub) in std::mem::take(&mut inner.rooms) {
            if let Some(abort) = sub.abort {
                abort.abort();
            }
        }
    }

    /// Ends every subscription except the room whose view is being reloaded.
    pub fn retain_only(&self, room_id: &str) {
        let Ok(mut inner) = self.inner.lock() else { return };
        let kept = inner.rooms.remove(room_id);
        let retired = std::mem::take(&mut inner.rooms);
        if let Some(sub) = kept {
            inner.rooms.insert(room_id.to_owned(), sub);
        }
        for (_, sub) in retired {
            if let Some(abort) = sub.abort {
                abort.abort();
            }
        }
    }

    pub fn live_handlers(&self) -> usize {
        self.inner.lock().map(|inner| inner.rooms.len()).unwrap_or(0)
    }

    pub fn is_current(&self, room_id: &str, generation: u64) -> bool {
        self.inner.lock().map_or(false, |inner| {
            inner
                .rooms
                .get(room_id)
                .is_some_and(|sub| sub.generation == generation)
        })
    }

    /// The open subscription's lifecycle and generation, so the UI can bind
    /// before the first snapshot arrives.
    pub fn binding(&self, room_id: &str) -> Option<(u64, u64)> {
        let inner = self.inner.lock().ok()?;
        inner
            .rooms
            .get(room_id)
            .map(|sub| (sub.epoch, sub.generation))
    }

    pub fn snapshot(
        &self,
        room_id: &str,
        generation: u64,
        changes: &[IdentityStatusChange],
    ) -> Option<Value> {
        self.apply(room_id, generation, changes, true)
    }

    pub fn update(
        &self,
        room_id: &str,
        generation: u64,
        changes: &[IdentityStatusChange],
    ) -> Option<Value> {
        self.apply(room_id, generation, changes, false)
    }

    /// Reports a subscription that could not start. Category labels only, so
    /// no SDK error text can reach the UI.
    pub fn failed(&self, room_id: &str, generation: u64, category: &str) -> Option<Value> {
        let mut inner = self.inner.lock().ok()?;
        let sub = inner.rooms.get_mut(room_id)?;
        if sub.generation != generation || sub.epoch != self.epoch.load(Ordering::SeqCst) {
            return None;
        }
        sub.revision = sub.revision.saturating_add(1);
        Some(json!({
            "type": "identity_warnings",
            "room_id": room_id,
            "view_generation": generation,
            "lifecycle": sub.epoch,
            "revision": sub.revision,
            "state": "failed",
            "complete": false,
            "category": category,
        }))
    }

    /// Re-delivers the stored warnings as a fresh ready snapshot. A reused
    /// subscription still needs a completed initial state for its new view.
    pub fn replay_snapshot(&self, room_id: &str) -> Option<Value> {
        let mut inner = self.inner.lock().ok()?;
        let sub = inner.rooms.get_mut(room_id)?;
        sub.revision = sub.revision.saturating_add(1);
        let warnings: Vec<Value> = sub
            .warnings
            .iter()
            .map(|(user, kind)| json!({ "user_id": user, "kind": kind.as_str() }))
            .collect();
        Some(json!({
            "type": "identity_warnings",
            "room_id": room_id,
            "view_generation": sub.generation,
            "lifecycle": sub.epoch,
            "revision": sub.revision,
            "state": "ready",
            "complete": true,
            "warnings": warnings,
            "added": [],
            "removed": [],
        }))
    }

    fn apply(
        &self,
        room_id: &str,
        generation: u64,
        changes: &[IdentityStatusChange],
        snapshot: bool,
    ) -> Option<Value> {
        let mut inner = self.inner.lock().ok()?;
        let sub = inner.rooms.get_mut(room_id)?;
        if sub.generation != generation || sub.epoch != self.epoch.load(Ordering::SeqCst) {
            return None;
        }
        let mut added = Vec::new();
        let mut removed = Vec::new();
        for change in changes {
            let user = change.user_id.to_string();
            match WarningKind::from_state(&change.changed_to) {
                Some(kind) => {
                    if sub.warnings.insert(user.clone(), kind) != Some(kind) {
                        added.push(json!({
                            "user_id": user,
                            "kind": kind.as_str(),
                        }));
                    }
                }
                None => {
                    if sub.warnings.remove(&user).is_some() {
                        removed.push(json!(user));
                    }
                }
            }
        }
        if !snapshot && added.is_empty() && removed.is_empty() {
            return None;
        }
        sub.revision = sub.revision.saturating_add(1);
        let warnings: Vec<Value> = sub
            .warnings
            .iter()
            .map(|(user, kind)| json!({ "user_id": user, "kind": kind.as_str() }))
            .collect();
        Some(json!({
            "type": "identity_warnings",
            "room_id": room_id,
            "view_generation": generation,
            "lifecycle": sub.epoch,
            "revision": sub.revision,
            "state": if snapshot { "ready" } else { "update" },
            "complete": snapshot,
            "warnings": warnings,
            "added": added,
            "removed": removed,
        }))
    }
}

impl Default for Registry {
    fn default() -> Self {
        Self::new()
    }
}

impl Drop for Registry {
    fn drop(&mut self) {
        if let Ok(mut inner) = self.inner.lock() {
            for (_, sub) in std::mem::take(&mut inner.rooms) {
                if let Some(abort) = sub.abort {
                    abort.abort();
                }
            }
        }
    }
}

/// Consumes one SDK identity-status stream. The SDK yields nothing for an
/// empty initial snapshot, so the first poll decides between ready-empty and
/// the first batch before any update can arrive.
pub async fn drive<S>(
    registry: Arc<Registry>,
    events: EventQueueRef,
    room_id: String,
    generation: u64,
    stream: S,
) where
    S: Stream<Item = Vec<IdentityStatusChange>>,
{
    futures_util::pin_mut!(stream);
    let first = stream.next().now_or_never();
    let initial: &[IdentityStatusChange] = match &first {
        Some(Some(batch)) => batch.as_slice(),
        _ => &[],
    };
    let Some(event) = registry.snapshot(&room_id, generation, initial) else {
        return;
    };
    crate::enqueue(&events, event);
    if matches!(first, Some(None)) {
        return;
    }
    while let Some(batch) = stream.next().await {
        match registry.update(&room_id, generation, &batch) {
            Some(event) => crate::enqueue(&events, event),
            None => break,
        }
    }
}

#[cfg(test)]
mod tests {
    use std::{
        collections::VecDeque,
        sync::{Arc, Mutex},
        task::Poll,
    };

    use futures_util::stream;
    use matrix_sdk::ruma::UserId;
    use matrix_sdk_base::crypto::{IdentityState, IdentityStatusChange};
    use serde_json::Value;

    use super::*;

    fn queue() -> EventQueueRef {
        Arc::new(Mutex::new(VecDeque::new()))
    }

    fn take(events: &EventQueueRef) -> Vec<Value> {
        let mut guard = events.lock().unwrap();
        guard
            .drain(..)
            .map(|line| serde_json::from_str(&line).unwrap())
            .collect()
    }

    fn change(user: &str, state: IdentityState) -> IdentityStatusChange {
        IdentityStatusChange {
            user_id: UserId::parse(user).unwrap().to_owned(),
            changed_to: state,
        }
    }

    async fn drive_all(
        registry: Arc<Registry>,
        events: EventQueueRef,
        room: &str,
        generation: u64,
        batches: Vec<Vec<IdentityStatusChange>>,
    ) {
        drive(
            registry,
            events,
            room.to_owned(),
            generation,
            stream::iter(batches),
        )
        .await;
    }

    #[tokio::test]
    async fn empty_initial_snapshot_is_ready_not_loading() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.open("!room:example.org").unwrap();

        drive_all(registry.clone(), events.clone(), "!room:example.org", generation, vec![]).await;

        let events = take(&events);
        assert_eq!(events.len(), 1, "an empty subscription still completes once");
        assert_eq!(events[0]["state"], "ready");
        assert_eq!(events[0]["complete"], true);
        assert_eq!(events[0]["revision"], 1);
        assert_eq!(events[0]["warnings"], serde_json::json!([]));
        assert_eq!(registry.live_handlers(), 1);
        registry.close("!room:example.org");
        assert_eq!(registry.live_handlers(), 0);
    }

    #[tokio::test]
    async fn nonempty_initial_snapshot_reports_each_warning_kind() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.open("!room:example.org").unwrap();

        drive_all(
            registry.clone(),
            events.clone(),
            "!room:example.org",
            generation,
            vec![vec![
                change("@bob:example.org", IdentityState::PinViolation),
                change("@carol:example.org", IdentityState::VerificationViolation),
            ]],
        )
        .await;

        let events = take(&events);
        assert_eq!(events.len(), 1);
        assert_eq!(events[0]["state"], "ready");
        assert_eq!(events[0]["complete"], true);
        assert_eq!(events[0]["warnings"].as_array().unwrap().len(), 2);
        let names: Vec<&str> = events[0]["added"]
            .as_array()
            .unwrap()
            .iter()
            .map(|entry| entry["kind"].as_str().unwrap())
            .collect();
        assert!(names.contains(&"pin_violation"));
        assert!(names.contains(&"verification_violation"));
    }

    #[tokio::test]
    async fn pending_first_poll_is_ready_empty_then_updates_are_revisioned() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.open("!room:example.org").unwrap();
        let mut polls = 0;
        let stream = stream::poll_fn(move |_cx| {
            polls += 1;
            match polls {
                1 => Poll::Pending,
                2 => Poll::Ready(Some(vec![change(
                    "@bob:example.org",
                    IdentityState::PinViolation,
                )])),
                _ => Poll::Ready(None),
            }
        });

        drive(
            registry.clone(),
            events.clone(),
            "!room:example.org".to_owned(),
            generation,
            stream,
        )
        .await;

        let events = take(&events);
        assert_eq!(events.len(), 2);
        assert_eq!(events[0]["state"], "ready");
        assert_eq!(events[0]["complete"], true);
        assert_eq!(events[0]["revision"], 1);
        assert_eq!(events[0]["warnings"], serde_json::json!([]));
        assert_eq!(events[1]["state"], "update");
        assert_eq!(events[1]["complete"], false);
        assert_eq!(events[1]["revision"], 2);
        assert_eq!(events[1]["added"][0]["user_id"], "@bob:example.org");
    }

    #[tokio::test]
    async fn pinned_after_pin_violation_removes_the_warning_without_trust() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.open("!room:example.org").unwrap();

        drive_all(
            registry.clone(),
            events.clone(),
            "!room:example.org",
            generation,
            vec![
                vec![change("@bob:example.org", IdentityState::PinViolation)],
                vec![change("@bob:example.org", IdentityState::Pinned)],
            ],
        )
        .await;

        let events = take(&events);
        assert_eq!(events.len(), 2);
        assert_eq!(events[1]["state"], "update");
        assert_eq!(events[1]["removed"], serde_json::json!(["@bob:example.org"]));
        assert_eq!(events[1]["warnings"], serde_json::json!([]));
        let rendered = serde_json::to_string(&events).unwrap();
        assert!(!rendered.contains("verified"));
        assert!(!rendered.contains("trusted"));
    }

    #[tokio::test]
    async fn verified_after_verification_violation_removes_the_warning_without_trust() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.open("!room:example.org").unwrap();

        drive_all(
            registry.clone(),
            events.clone(),
            "!room:example.org",
            generation,
            vec![
                vec![change(
                    "@carol:example.org",
                    IdentityState::VerificationViolation,
                )],
                vec![change("@carol:example.org", IdentityState::Verified)],
            ],
        )
        .await;

        let events = take(&events);
        assert_eq!(events.len(), 2);
        assert_eq!(events[1]["removed"], serde_json::json!(["@carol:example.org"]));
        assert_eq!(events[1]["warnings"], serde_json::json!([]));
    }

    #[tokio::test]
    async fn equal_rooms_share_one_subscription_until_the_last_close() {
        let registry = Registry::new();
        let first = registry.open("!room:example.org").unwrap();
        assert_eq!(registry.open("!room:example.org"), None);
        assert_eq!(registry.live_handlers(), 1);

        registry.close("!room:example.org");
        assert_eq!(registry.live_handlers(), 1);
        assert!(registry.is_current("!room:example.org", first));

        registry.close("!room:example.org");
        assert_eq!(registry.live_handlers(), 0);
        assert!(!registry.is_current("!room:example.org", first));
    }

    #[tokio::test]
    async fn closed_room_rejects_late_updates() {
        let registry = Registry::new();
        let events = queue();
        let generation = registry.open("!room:example.org").unwrap();
        registry.close("!room:example.org");

        assert!(registry
            .snapshot(
                "!room:example.org",
                generation,
                &[change("@bob:example.org", IdentityState::PinViolation)],
            )
            .is_none());
        assert!(registry
            .update(
                "!room:example.org",
                generation,
                &[change("@bob:example.org", IdentityState::Pinned)],
            )
            .is_none());
        assert!(take(&events).is_empty());
    }

    #[tokio::test]
    async fn account_switch_retires_the_old_generation() {
        let registry = Registry::new();
        let old = registry.open("!room:example.org").unwrap();
        registry.close_all();
        let new = registry.open("!room:example.org").unwrap();

        assert_ne!(old, new);
        assert_eq!(registry.live_handlers(), 1);
        assert!(registry
            .snapshot(
                "!room:example.org",
                old,
                &[change("@bob:example.org", IdentityState::PinViolation)],
            )
            .is_none());
        assert!(registry
            .snapshot("!room:example.org", new, &[])
            .is_some());
    }

    #[tokio::test]
    async fn reopen_gets_a_fresh_generation() {
        let registry = Registry::new();
        let first = registry.open("!room:example.org").unwrap();
        registry.close("!room:example.org");
        let second = registry.open("!room:example.org").unwrap();

        assert_ne!(first, second);
        assert!(registry
            .update(
                "!room:example.org",
                first,
                &[change("@bob:example.org", IdentityState::PinViolation)],
            )
            .is_none());
    }

    #[tokio::test]
    async fn binding_is_known_as_soon_as_the_room_opens() {
        let registry = Registry::new();
        let generation = registry.open("!room:example.org").unwrap();
        assert_eq!(
            registry.binding("!room:example.org"),
            Some((1, generation))
        );

        registry.close("!room:example.org");
        assert_eq!(registry.binding("!room:example.org"), None);
    }

    #[tokio::test]
    async fn balanced_open_and_close_release_the_subscription() {
        let registry = Registry::new();
        let first = registry.open("!room:example.org").unwrap();
        assert_eq!(registry.open("!room:example.org"), None);
        registry.close("!room:example.org");
        assert_eq!(
            registry.binding("!room:example.org"),
            Some((1, first))
        );
        registry.close("!room:example.org");
        assert_eq!(registry.binding("!room:example.org"), None);
        assert_eq!(registry.live_handlers(), 0);

        let second = registry.open("!room:example.org").unwrap();
        assert!(second > first);
    }

    #[tokio::test]
    async fn reuse_replays_the_stored_snapshot_for_the_new_view() {
        let registry = Registry::new();
        let generation = registry.open("!room:example.org").unwrap();
        let update = registry
            .update(
                "!room:example.org",
                generation,
                &[change("@bob:example.org", IdentityState::PinViolation)],
            )
            .unwrap();
        assert_eq!(registry.open("!room:example.org"), None);

        let replay = registry.replay_snapshot("!room:example.org").unwrap();
        assert_eq!(replay["state"], "ready");
        assert_eq!(replay["complete"], true);
        assert_eq!(replay["view_generation"], generation);
        assert_eq!(replay["revision"], update["revision"].as_u64().unwrap() + 1);
        assert_eq!(replay["warnings"].as_array().unwrap().len(), 1);
        assert_eq!(replay["warnings"][0]["user_id"], "@bob:example.org");
    }

    #[tokio::test]
    async fn reload_retains_only_the_reloaded_room() {
        let registry = Registry::new();
        let a = registry.open("!a:example.org").unwrap();
        let b = registry.open("!b:example.org").unwrap();
        assert_ne!(a, b);

        registry.retain_only("!a:example.org");
        assert_eq!(registry.binding("!a:example.org"), Some((1, a)));
        assert_eq!(registry.binding("!b:example.org"), None);
        assert_eq!(registry.live_handlers(), 1);
    }

    #[tokio::test]
    async fn every_visible_room_has_its_own_single_subscription() {
        let registry = Registry::new();
        let _first = registry.open("!one:example.org").unwrap();
        let _second = registry.open("!two:example.org").unwrap();
        assert_eq!(registry.live_handlers(), 2);

        registry.close("!one:example.org");
        assert_eq!(registry.live_handlers(), 1);
        registry.close("!two:example.org");
        assert_eq!(registry.live_handlers(), 0);
    }

    #[tokio::test]
    async fn failed_subscription_is_categorized_without_sdk_text() {
        let registry = Registry::new();
        let generation = registry.open("!room:example.org").unwrap();
        let event = registry
            .failed("!room:example.org", generation, "subscribe_failed")
            .unwrap();
        assert_eq!(event["state"], "failed");
        assert_eq!(event["category"], "subscribe_failed");
        assert!(event.get("message").is_none());
    }
}

// Explicit other-user verification.
//
// The SDK creates a DM, re-invites a departed peer and sends the request
// inside `UserIdentity::request_verification_with_methods`; only the explicit
// user action runs that side effect.

pub(crate) const OTHER_USER_FLOW_TAG: &str = "outgoing-other-user";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum StartRefusal {
    InvalidArguments,
    InvalidUser,
    OwnAccount,
    NotLoggedIn,
    StaleLifecycle,
    Busy,
}

impl StartRefusal {
    pub(crate) fn detail(self) -> &'static str {
        match self {
            Self::InvalidArguments => "invalid_arguments",
            Self::InvalidUser => "invalid user id",
            Self::OwnAccount => "cannot verify the signed-in account as another user",
            Self::NotLoggedIn => "Rust SDK session is not logged in.",
            Self::StaleLifecycle => "stale lifecycle",
            Self::Busy => "A verification is already in progress.",
        }
    }
}

pub(crate) fn parse_target(raw: &str, own: &UserId) -> Result<OwnedUserId, StartRefusal> {
    let target = UserId::parse(raw).map_err(|_| StartRefusal::InvalidUser)?;
    if target == own {
        return Err(StartRefusal::OwnAccount);
    }
    Ok(target)
}

fn started_event(
    target: &UserId,
    flow_id: &str,
    other_user: &UserId,
    lifecycle: u64,
    op_id: u64,
) -> Value {
    json!({
        "type": "verification_request_started",
        "flow_id": flow_id,
        "lifecycle": lifecycle,
        "other_user_id": other_user.as_str(),
        "is_self_verification": false,
        "op_id": op_id,
        "target_user_id": target.as_str(),
        "flow_tag": OTHER_USER_FLOW_TAG,
    })
}

fn failed_event(
    target: &UserId,
    category: VerificationFailureCategory,
    lifecycle: u64,
    op_id: u64,
) -> Value {
    json!({
        "type": "verification_failed",
        "flow_id": "",
        "lifecycle": lifecycle,
        "category": category.as_str(),
        "op_id": op_id,
        "target_user_id": target.as_str(),
        "flow_tag": OTHER_USER_FLOW_TAG,
    })
}

fn publish_failure(
    starts: &VerificationStartGate,
    attempt: u64,
    timelines: &TimelineRegistry,
    lifecycle: u64,
    events: &EventQueueRef,
    target: &UserId,
    op_id: u64,
    category: VerificationFailureCategory,
) {
    starts.publish(
        attempt,
        timelines,
        lifecycle,
        events,
        failed_event(target, category, lifecycle, op_id),
    );
}

pub(crate) fn start(
    bridge: &RustClient,
    raw_target: &str,
    expected_lifecycle: u64,
    op_id: u64,
) -> Result<(), String> {
    if op_id == 0 {
        return Err(StartRefusal::InvalidArguments.detail().to_owned());
    }
    let Some(client) = bridge.client.lock().ok().and_then(|guard| guard.clone()) else {
        return Err(StartRefusal::NotLoggedIn.detail().to_owned());
    };
    let Some(own) = client.user_id().map(ToOwned::to_owned) else {
        return Err(StartRefusal::NotLoggedIn.detail().to_owned());
    };
    let target = parse_target(raw_target, &own).map_err(|refusal| refusal.detail().to_owned())?;

    let lifecycle = bridge.timelines.lifecycle();
    if expected_lifecycle != lifecycle {
        return Err(StartRefusal::StaleLifecycle.detail().to_owned());
    }
    let starts = Arc::clone(&bridge.verification_start);
    let Some(attempt) = starts.begin(&bridge.events, || {
        flow_slots_are_live(
            &bridge.active_request,
            &bridge.active_sas,
            &bridge.active_qr,
        )
    }) else {
        return Err(StartRefusal::Busy.detail().to_owned());
    };

    let timelines = Arc::clone(&bridge.timelines);
    let events = Arc::clone(&bridge.events);
    let request_slot = Arc::clone(&bridge.active_request);
    let sas_slot = Arc::clone(&bridge.active_sas);
    let qr_slot = Arc::clone(&bridge.active_qr);
    let nudges = Arc::clone(&bridge.recovery_nudges);
    let shutdown = Arc::clone(&bridge.verification_shutdown);
    bridge.spawn_verification_task(async move {
        let fail = |category| {
            publish_failure(
                &starts, attempt, &timelines, lifecycle, &events, &target, op_id, category,
            );
        };

        let identity = match client.encryption().get_user_identity(&target).await {
            Ok(Some(identity)) => Some(identity),
            Ok(None) => match client.encryption().request_user_identity(&target).await {
                Ok(identity) => identity,
                Err(err) => {
                    fail(classify_verification_error(&err));
                    return;
                }
            },
            Err(err) => {
                fail(classify_identity_lookup_error(&err));
                return;
            }
        };
        let Some(identity) = identity else {
            fail(VerificationFailureCategory::UserIdentityMissing);
            return;
        };
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        if identity.user_id() != &*target {
            fail(VerificationFailureCategory::Unknown);
            return;
        }

        let request = match identity
            .request_verification_with_methods(advertised_verification_methods())
            .await
        {
            Ok(request) => request,
            Err(err) => {
                fail(classify_verification_request_error(&err));
                return;
            }
        };
        if !timelines.lifecycle_current(lifecycle) {
            let _ = request.cancel().await;
            return;
        }
        if request.other_user_id() != &*target || request.is_self_verification() {
            let _ = request.cancel().await;
            fail(VerificationFailureCategory::Unknown);
            return;
        }

        let flow_id = request.flow_id().to_string();
        let other_user = request.other_user_id().to_owned();
        let claimed = starts.claim(
            attempt,
            &request_slot,
            |slot| {
                slot.as_ref().map_or(true, |request| {
                    request.is_cancelled() || request.is_done() || request.is_passive()
                })
            },
            request.clone(),
        );
        match claimed {
            VerificationClaim::Claimed => {}
            VerificationClaim::Stale => {
                let _ = request.cancel().await;
                return;
            }
            VerificationClaim::Occupied => {
                let _ = request.cancel().await;
                fail(VerificationFailureCategory::Unknown);
                return;
            }
        }
        let _slots = FlowSlotGuard::new(
            Arc::clone(&request_slot),
            Arc::clone(&sas_slot),
            Arc::clone(&qr_slot),
            flow_id.clone(),
        );

        if !starts.publish(
            attempt,
            &timelines,
            lifecycle,
            &events,
            started_event(&target, &flow_id, &other_user, lifecycle, op_id),
        ) {
            let _ = request.cancel().await;
            return;
        }

        let mut ready = false;
        for _ in 0..VERIFICATION_PEER_TICKS {
            if shutdown.load(Ordering::SeqCst) {
                cancel_flow_best_effort(
                    None,
                    None,
                    Some(&request),
                    std::time::Duration::from_millis(SHUTDOWN_FLOW_CANCEL_MS),
                )
                .await;
                return;
            }
            tokio::time::sleep(std::time::Duration::from_millis(VERIFICATION_POLL_MS)).await;
            if !timelines.lifecycle_current(lifecycle) {
                let _ = request.cancel().await;
                return;
            }
            match request.state() {
                VerificationRequestState::Ready { .. }
                | VerificationRequestState::Transitioned { .. } => {
                    ready = true;
                    break;
                }
                VerificationRequestState::Done | VerificationRequestState::Cancelled(_) => break,
                VerificationRequestState::Created { .. }
                | VerificationRequestState::Requested { .. } => {}
            }
        }
        if !ready {
            let was_cancelled = request.is_cancelled();
            if !was_cancelled && !request.is_done() {
                let _ = request.cancel().await;
            }
            let category = if was_cancelled {
                request_cancel_category(&request)
            } else {
                VerificationFailureCategory::Timeout
            };
            if category != VerificationFailureCategory::CancelledLocal {
                starts.publish(
                    attempt,
                    &timelines,
                    lifecycle,
                    &events,
                    verification_cancelled_event(&flow_id, lifecycle, category),
                );
            }
            return;
        }

        if !starts.publish(
            attempt,
            &timelines,
            lifecycle,
            &events,
            json!({
                "type": "verification_ready",
                "flow_id": flow_id.clone(),
                "lifecycle": lifecycle,
                "op_id": op_id,
                "target_user_id": target.as_str(),
                "flow_tag": OTHER_USER_FLOW_TAG,
            }),
        ) {
            let _ = request.cancel().await;
            return;
        }

        drive_ready_request(
            &client, &request, &flow_id, lifecycle, &events, &sas_slot, &qr_slot, &nudges,
            &shutdown,
        )
        .await;
    });
    Ok(())
}

#[cfg(test)]
mod verification_tests {
    use std::ffi::{c_char, c_void, CStr, CString};
    use std::path::PathBuf;
    use std::time::{Duration, Instant};

    use matrix_sdk::ruma::{
        event_id, events::room::member::RoomMemberEvent, room_id, serde::Raw, user_id, DeviceId,
        UserId,
    };
    use matrix_sdk::test_utils::mocks::MatrixMockServer;
    use matrix_sdk::Client;
    use serde_json::{json, Value};

    use super::{parse_target, StartRefusal, OTHER_USER_FLOW_TAG};
    use crate::RustClient;

    fn runtime() -> tokio::runtime::Runtime {
        tokio::runtime::Builder::new_multi_thread()
            .enable_all()
            .build()
            .expect("runtime")
    }

    fn bridge_with(client: Client) -> RustClient {
        let bridge = RustClient::new(PathBuf::new()).expect("bridge");
        *bridge.client.lock().expect("client slot") = Some(client);
        bridge
    }

    unsafe fn take(ptr: *mut c_char) -> String {
        if ptr.is_null() {
            return String::new();
        }
        let text = unsafe { CStr::from_ptr(ptr) }
            .to_string_lossy()
            .into_owned();
        unsafe { crate::mx_rust_free_cstring(ptr) };
        text
    }

    unsafe fn start(bridge: &RustClient, target: &str, lifecycle: u64, op_id: u64) -> String {
        let target = CString::new(target).expect("target");
        let raw = unsafe {
            crate::mx_rust_start_user_verification(
                bridge as *const RustClient as *mut c_void,
                target.as_ptr(),
                lifecycle,
                op_id,
            )
        };
        unsafe { take(raw) }
    }

    fn wait_for_event(
        bridge: &RustClient,
        predicate: impl Fn(&Value) -> bool,
        budget: Duration,
    ) -> Value {
        let deadline = Instant::now() + budget;
        let mut seen = Vec::new();
        loop {
            if let Some(raw) = bridge.events.lock().expect("events").pop_front() {
                let event: Value = serde_json::from_str(&raw).expect("json");
                if predicate(&event) {
                    return event;
                }
                seen.push(event);
                continue;
            }
            assert!(
                Instant::now() < deadline,
                "no matching event; seen {seen:?}"
            );
            std::thread::sleep(Duration::from_millis(10));
        }
    }

    fn request_lines(runtime: &tokio::runtime::Runtime, server: &MatrixMockServer) -> Vec<String> {
        runtime
            .block_on(server.server().received_requests())
            .expect("requests")
            .iter()
            .map(|request| format!("{} {}", request.method, request.url.path()))
            .collect()
    }

    async fn crypto_client(server: &MatrixMockServer, user: &str, device: &str) -> Client {
        let user = UserId::parse(user).expect("user id");
        let device: &DeviceId = device.into();
        server
            .client_builder_for_crypto_end_to_end(&user, device)
            .build()
            .await
    }

    async fn server_with_signing_alice_and_bob() -> (MatrixMockServer, Client, Client) {
        let server = MatrixMockServer::new().await;
        server.mock_crypto_endpoints_preset().await;
        server.mock_versions().ok().mount().await;
        server
            .mock_room_state_encryption()
            .expect_any_access_token()
            .plain()
            .mount()
            .await;
        let alice = crypto_client(&server, "@alice:example.org", "ALICE").await;
        let bob = crypto_client(&server, "@bob:example.org", "BOB").await;
        alice
            .encryption()
            .bootstrap_cross_signing(None)
            .await
            .expect("alice signing");
        bob.encryption()
            .bootstrap_cross_signing(None)
            .await
            .expect("bob signing");
        (server, alice, bob)
    }

    fn member_event(user: &UserId, room: &matrix_sdk::ruma::RoomId) -> Raw<RoomMemberEvent> {
        Raw::new(&json!({
            "type": "m.room.member",
            "state_key": user.as_str(),
            "sender": user.as_str(),
            "content": {"membership": "join"},
            "event_id": format!("$join-{}", user.localpart()),
            "origin_server_ts": 1,
            "room_id": room.as_str(),
        }))
        .expect("raw member")
        .cast_unchecked()
    }

    async fn existing_dm(
        server: &MatrixMockServer,
        alice: &Client,
        bob: &UserId,
        active_peer: bool,
    ) -> matrix_sdk::ruma::OwnedRoomId {
        let room = room_id!("!SVkFJHzfwvuaIEawgC:localhost").to_owned();
        server.sync_joined_room(alice, &room).await;
        let mut direct = serde_json::Map::new();
        direct.insert(bob.to_string(), json!([room.as_str()]));
        server
            .mock_sync()
            .ok_and_run(alice, |builder| {
                builder.add_custom_global_account_data(json!({
                    "type": "m.direct",
                    "content": direct,
                }));
            })
            .await;
        let mut members = vec![member_event(alice.user_id().expect("alice"), &room)];
        if active_peer {
            members.push(member_event(bob, &room));
        }
        server.mock_get_members().ok(members).mount().await;
        room
    }

    #[test]
    fn target_validation_rejects_invalid_and_own_ids() {
        let own = user_id!("@alice:example.org");
        assert!(parse_target("@bob:example.org", own).is_ok());
        assert_eq!(
            parse_target("@alice:example.org", own),
            Err(StartRefusal::OwnAccount)
        );
        assert_eq!(
            parse_target("not-a-user", own),
            Err(StartRefusal::InvalidUser)
        );
    }

    #[test]
    fn absent_dm_creates_one_dm_for_the_intended_user() {
        let runtime = runtime();
        let (server, alice, bob) = runtime.block_on(server_with_signing_alice_and_bob());
        let bob_id = bob.user_id().expect("bob").to_owned();
        runtime.block_on(async {
            server
                .mock_create_room()
                .expect_any_access_token()
                .ok()
                .mount()
                .await;
            server
                .mock_room_send()
                .ok(event_id!("$verification"))
                .mount()
                .await;
        });

        let bridge = bridge_with(alice);
        let lifecycle = bridge.timelines.lifecycle();
        let reply = unsafe { start(&bridge, bob_id.as_str(), lifecycle, 42) };
        assert!(reply.is_empty(), "start dispatch: {reply}");

        let started = wait_for_event(
            &bridge,
            |event| {
                matches!(
                    event["type"].as_str(),
                    Some("verification_request_started" | "verification_failed")
                )
            },
            Duration::from_secs(30),
        );
        assert_eq!(
            started["type"],
            "verification_request_started",
            "start failed: {started}; requests: {:?}",
            request_lines(&runtime, &server)
        );
        assert_eq!(started["flow_tag"], OTHER_USER_FLOW_TAG);
        assert_eq!(started["target_user_id"], bob_id.as_str());
        assert_eq!(started["other_user_id"], bob_id.as_str());
        assert_eq!(started["is_self_verification"], false);
        assert_eq!(started["op_id"], 42);
        assert_eq!(started["lifecycle"], lifecycle);

        let requests = runtime
            .block_on(server.server().received_requests())
            .expect("requests");
        let create: Vec<_> = requests
            .iter()
            .filter(|request| request.url.path().ends_with("/createRoom"))
            .collect();
        assert_eq!(create.len(), 1, "unexpected createRoom count");
        let body: Value = serde_json::from_slice(&create[0].body).expect("create body");
        assert_eq!(body["invite"], json!([bob_id.as_str()]));
        assert_eq!(body["is_direct"], true);
        let sends = requests
            .iter()
            .filter(|request| request.url.path().contains("/send/m.room.message/"))
            .count();
        assert_eq!(sends, 1, "unexpected room message count");
        let invites = requests
            .iter()
            .filter(|request| request.url.path().ends_with("/invite"))
            .count();
        assert_eq!(invites, 0, "a new DM must not also invite separately");
        let to_device = requests
            .iter()
            .filter(|request| request.url.path().contains("/sendToDevice/"))
            .count();
        assert_eq!(
            to_device, 0,
            "the own-device path was used for another user"
        );
    }

    #[test]
    fn existing_dm_reuses_the_room_and_targets_the_intended_user() {
        let runtime = runtime();
        let (server, alice, bob) = runtime.block_on(server_with_signing_alice_and_bob());
        let bob_id = bob.user_id().expect("bob").to_owned();
        let room = runtime.block_on(existing_dm(&server, &alice, &bob_id, true));
        runtime.block_on(async {
            server
                .mock_room_send()
                .ok(event_id!("$verification"))
                .mount()
                .await;
        });

        let bridge = bridge_with(alice);
        let lifecycle = bridge.timelines.lifecycle();
        let reply = unsafe { start(&bridge, bob_id.as_str(), lifecycle, 7) };
        assert!(reply.is_empty(), "start dispatch: {reply}");
        let started = wait_for_event(
            &bridge,
            |event| {
                matches!(
                    event["type"].as_str(),
                    Some("verification_request_started" | "verification_failed")
                )
            },
            Duration::from_secs(30),
        );
        assert_eq!(
            started["type"],
            "verification_request_started",
            "start failed: {started}; requests: {:?}",
            request_lines(&runtime, &server)
        );
        assert_eq!(started["flow_tag"], OTHER_USER_FLOW_TAG);
        assert_eq!(started["target_user_id"], bob_id.as_str());

        let requests = runtime
            .block_on(server.server().received_requests())
            .expect("requests");
        assert_eq!(
            requests
                .iter()
                .filter(|request| request.url.path().ends_with("/createRoom"))
                .count(),
            0,
            "an existing DM was recreated"
        );
        assert_eq!(
            requests
                .iter()
                .filter(|request| request.url.path().ends_with("/invite"))
                .count(),
            0,
            "an active peer was invited again"
        );
        let sends: Vec<_> = requests
            .iter()
            .filter(|request| request.url.path().contains("/send/m.room.message/"))
            .collect();
        assert_eq!(sends.len(), 1, "unexpected room message count");
        let prefix = format!(
            "/_matrix/client/v3/rooms/{}/send/m.room.message/",
            room.as_str()
        );
        assert!(
            sends[0].url.path().starts_with(prefix.as_str()),
            "the request went to another room: {}",
            sends[0].url.path()
        );
    }

    #[test]
    fn removed_peer_is_reinvited_before_the_request() {
        let runtime = runtime();
        let (server, alice, bob) = runtime.block_on(server_with_signing_alice_and_bob());
        let bob_id = bob.user_id().expect("bob").to_owned();
        let room = runtime.block_on(existing_dm(&server, &alice, &bob_id, false));
        runtime.block_on(async {
            server.mock_invite_user_by_id().ok().mount().await;
            server
                .mock_room_send()
                .ok(event_id!("$verification"))
                .mount()
                .await;
        });

        let bridge = bridge_with(alice);
        let lifecycle = bridge.timelines.lifecycle();
        let reply = unsafe { start(&bridge, bob_id.as_str(), lifecycle, 9) };
        assert!(reply.is_empty(), "start dispatch: {reply}");
        let started = wait_for_event(
            &bridge,
            |event| {
                matches!(
                    event["type"].as_str(),
                    Some("verification_request_started" | "verification_failed")
                )
            },
            Duration::from_secs(30),
        );
        assert_eq!(
            started["type"],
            "verification_request_started",
            "start failed: {started}; requests: {:?}",
            request_lines(&runtime, &server)
        );
        assert_eq!(started["target_user_id"], bob_id.as_str());

        let requests = runtime
            .block_on(server.server().received_requests())
            .expect("requests");
        let invites: Vec<_> = requests
            .iter()
            .filter(|request| request.url.path().ends_with("/invite"))
            .collect();
        assert_eq!(invites.len(), 1, "a removed peer was not invited once");
        let body: Value = serde_json::from_slice(&invites[0].body).expect("invite body");
        assert_eq!(body["user_id"], bob_id.as_str());
        assert_eq!(
            requests
                .iter()
                .filter(|request| request.url.path().ends_with("/createRoom"))
                .count(),
            0,
            "an existing DM was recreated"
        );
        assert_eq!(
            requests
                .iter()
                .filter(|request| request.url.path().contains("/send/m.room.message/"))
                .count(),
            1,
            "unexpected room message count"
        );
        let _ = room;
    }

    #[test]
    fn own_identity_is_refused_without_any_request() {
        let runtime = runtime();
        let (server, alice) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            server.mock_crypto_endpoints_preset().await;
            server.mock_versions().ok().mount().await;
            let alice = crypto_client(&server, "@alice:example.org", "ALICE").await;
            alice
                .encryption()
                .bootstrap_cross_signing(None)
                .await
                .expect("signing");
            (server, alice)
        });
        let alice_id = alice.user_id().expect("alice").to_string();
        let bridge = bridge_with(alice);
        let lifecycle = bridge.timelines.lifecycle();
        let reply = unsafe { start(&bridge, &alice_id, lifecycle, 3) };
        assert!(
            reply.contains("cannot verify the signed-in account"),
            "own id was not refused: {reply}"
        );

        std::thread::sleep(Duration::from_millis(100));
        assert!(
            bridge
                .events
                .lock()
                .expect("events")
                .iter()
                .all(|raw| !raw.contains("verification_request_started")),
            "a refused own id produced a flow"
        );
        let requests = runtime
            .block_on(server.server().received_requests())
            .expect("requests");
        for needle in [
            "/createRoom",
            "/invite",
            "/send/m.room.message/",
            "/sendToDevice/",
        ] {
            assert_eq!(
                requests
                    .iter()
                    .filter(|request| request.url.path().contains(needle))
                    .count(),
                0,
                "a refused own id reached {needle}"
            );
        }
    }

    #[test]
    fn missing_target_identity_is_a_fixed_failure() {
        let runtime = runtime();
        let (server, alice) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            server.mock_crypto_endpoints_preset().await;
            server.mock_versions().ok().mount().await;
            let alice = crypto_client(&server, "@alice:example.org", "ALICE").await;
            alice
                .encryption()
                .bootstrap_cross_signing(None)
                .await
                .expect("signing");
            (server, alice)
        });
        let bob = user_id!("@bob:example.org");
        let bridge = bridge_with(alice);
        let lifecycle = bridge.timelines.lifecycle();
        let reply = unsafe { start(&bridge, bob.as_str(), lifecycle, 11) };
        assert!(reply.is_empty(), "start dispatch: {reply}");
        let failure = wait_for_event(
            &bridge,
            |event| event["type"] == "verification_failed",
            Duration::from_secs(30),
        );
        assert_eq!(failure["category"], "user_identity_missing");
        assert_eq!(failure["flow_id"], "");
        assert_eq!(failure["op_id"], 11);
        assert_eq!(failure["target_user_id"], bob.as_str());
        assert!(
            !failure.as_object().expect("object").contains_key("message"),
            "raw SDK prose leaked: {failure}"
        );

        let requests = runtime
            .block_on(server.server().received_requests())
            .expect("requests");
        for needle in [
            "/createRoom",
            "/invite",
            "/send/m.room.message/",
            "/sendToDevice/",
        ] {
            assert_eq!(
                requests
                    .iter()
                    .filter(|request| request.url.path().contains(needle))
                    .count(),
                0,
                "a missing identity still reached {needle}"
            );
        }
    }

    #[test]
    fn stale_lifecycle_is_refused_without_any_request() {
        let runtime = runtime();
        let (server, alice) = runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            server.mock_crypto_endpoints_preset().await;
            server.mock_versions().ok().mount().await;
            let alice = crypto_client(&server, "@alice:example.org", "ALICE").await;
            alice
                .encryption()
                .bootstrap_cross_signing(None)
                .await
                .expect("signing");
            (server, alice)
        });
        let bridge = bridge_with(alice);
        let old_lifecycle = bridge.timelines.lifecycle();
        bridge.timelines.advance_lifecycle();
        let reply = unsafe { start(&bridge, "@bob:example.org", old_lifecycle, 13) };
        assert!(reply.contains("stale lifecycle"), "not refused: {reply}");
        std::thread::sleep(Duration::from_millis(100));
        assert!(
            bridge
                .events
                .lock()
                .expect("events")
                .iter()
                .all(|raw| !raw.contains("verification_")),
            "a stale lifecycle produced a verification event"
        );
        let requests = runtime
            .block_on(server.server().received_requests())
            .expect("requests");
        for needle in [
            "/createRoom",
            "/invite",
            "/send/m.room.message/",
            "/sendToDevice/",
        ] {
            assert_eq!(
                requests
                    .iter()
                    .filter(|request| request.url.path().contains(needle))
                    .count(),
                0,
                "a stale lifecycle reached {needle}"
            );
        }
    }
}
