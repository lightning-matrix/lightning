//! Room identity-warning subscriptions.
//!
//! One SDK subscription per visible room, shared by every view of that room
//! and cancelled with the last one. The stream controls warning membership
//! only: `Pinned`, `Verified` and membership removal drop a warning and are
//! never reported as trust facts.

use std::{
    collections::{BTreeMap, VecDeque},
    sync::{
        atomic::{AtomicU64, Ordering},
        Arc, Mutex,
    },
};

use futures_util::{FutureExt, Stream, StreamExt};
use matrix_sdk_base::crypto::{IdentityState, IdentityStatusChange};
use serde_json::{json, Value};

use crate::EventQueueRef;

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

enum SubscriptionState {
    Loading,
    Ready,
    Failed(String),
}

struct Subscription {
    generation: u64,
    epoch: u64,
    refs: usize,
    revision: u64,
    state: SubscriptionState,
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
                state: SubscriptionState::Loading,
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
        sub.state = SubscriptionState::Failed(category.to_owned());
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

    /// Replays only an observed initial state; reuse cannot complete a pending load.
    pub fn replay_snapshot(&self, room_id: &str) -> Option<Value> {
        let mut inner = self.inner.lock().ok()?;
        let sub = inner.rooms.get_mut(room_id)?;
        if sub.epoch != self.epoch.load(Ordering::SeqCst) {
            return None;
        }
        match &sub.state {
            SubscriptionState::Loading => return None,
            SubscriptionState::Failed(category) => {
                sub.revision = sub.revision.saturating_add(1);
                return Some(json!({
                    "type": "identity_warnings",
                    "room_id": room_id,
                    "view_generation": sub.generation,
                    "lifecycle": sub.epoch,
                    "revision": sub.revision,
                    "state": "failed",
                    "complete": false,
                    "category": category,
                }));
            }
            SubscriptionState::Ready => {}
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
        if snapshot {
            sub.state = SubscriptionState::Ready;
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
        let snapshot = registry
            .snapshot(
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
        assert_eq!(replay["revision"], snapshot["revision"].as_u64().unwrap() + 1);
        assert_eq!(replay["warnings"].as_array().unwrap().len(), 1);
        assert_eq!(replay["warnings"][0]["user_id"], "@bob:example.org");
    }

    #[tokio::test]
    async fn reused_pending_subscription_waits_for_the_initial_snapshot() {
        let registry = Registry::new();
        let generation = registry.open("!room:example.org").unwrap();
        assert_eq!(registry.open("!room:example.org"), None);
        assert!(registry.replay_snapshot("!room:example.org").is_none());

        let snapshot = registry
            .snapshot("!room:example.org", generation, &[])
            .unwrap();
        assert_eq!(snapshot["revision"], 1);
        let replay = registry.replay_snapshot("!room:example.org").unwrap();
        assert_eq!(replay["state"], "ready");
        assert_eq!(replay["warnings"], serde_json::json!([]));
    }

    #[tokio::test]
    async fn reused_failed_subscription_preserves_the_failure() {
        let registry = Registry::new();
        let generation = registry.open("!room:example.org").unwrap();
        let failed = registry
            .failed("!room:example.org", generation, "subscribe_failed")
            .unwrap();
        assert_eq!(registry.open("!room:example.org"), None);

        let replay = registry.replay_snapshot("!room:example.org").unwrap();
        assert_eq!(replay["state"], "failed");
        assert_eq!(replay["complete"], false);
        assert_eq!(replay["category"], "subscribe_failed");
        assert_eq!(replay["view_generation"], generation);
        assert_eq!(replay["revision"], failed["revision"].as_u64().unwrap() + 1);
        assert!(replay.get("warnings").is_none());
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
