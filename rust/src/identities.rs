//! Room identity-warning subscriptions.
//!
//! One SDK subscription per visible room, owned by the integrated room-view
//! registry and cancelled with the last visible view. The stream controls
//! warning membership only: `Pinned`, `Verified` and membership removal drop a
//! warning and are never reported as trust facts.

pub(crate) mod other_user;

use std::{
    collections::{BTreeMap, VecDeque},
    sync::{
        atomic::{AtomicU64, Ordering},
        Arc, Mutex,
    },
    time::Duration,
};

use futures_util::{FutureExt, Stream, StreamExt};
use matrix_sdk::Client;
use matrix_sdk_base::crypto::{IdentityState, IdentityStatusChange, RoomIdentityState};
use serde_json::{json, Value};

use crate::{enqueue, timeline::TimelineRegistry, EventQueueRef, RustClient};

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

#[derive(Clone, Debug, PartialEq, Eq)]
struct WarningEntry {
    kind: WarningKind,
    fingerprint: String,
}

enum SubscriptionState {
    Loading,
    Ready,
    Failed(String),
}

struct Subscription {
    generation: u64,
    epoch: u64,
    revision: u64,
    state: SubscriptionState,
    warnings: BTreeMap<String, WarningEntry>,
    abort: Option<tokio::task::AbortHandle>,
}

#[derive(Default)]
struct Inner {
    rooms: BTreeMap<String, Subscription>,
}

/// Tracks one subscription per room the timeline registry reports as visible.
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

    /// Reconciles subscriptions with the authoritative visible-room list.
    /// Returns only rooms that need a new task, so repeated idempotent opens
    /// never count as new ownership. Retired rooms are aborted and their
    /// queued events removed under the same lock as `publish_*`.
    pub fn sync_visible(
        &self,
        events: &EventQueueRef,
        visible: &[String],
    ) -> Vec<(String, u64)> {
        let Ok(mut inner) = self.inner.lock() else {
            return Vec::new();
        };
        let epoch = self.epoch.load(Ordering::SeqCst);
        let mut retired = Vec::new();
        inner.rooms.retain(|room, sub| {
            let keep = visible.iter().any(|id| id == room) && sub.epoch == epoch;
            if !keep {
                if let Some(abort) = sub.abort.take() {
                    abort.abort();
                }
                retired.push(room.clone());
            }
            keep
        });
        if !retired.is_empty() {
            purge_identity_events(events, Some(&retired));
        }
        let mut starts = Vec::new();
        for room in visible {
            if inner.rooms.contains_key(room) {
                continue;
            }
            let generation = self.next_generation.fetch_add(1, Ordering::SeqCst) + 1;
            inner.rooms.insert(
                room.clone(),
                Subscription {
                    generation,
                    epoch,
                    revision: 0,
                    state: SubscriptionState::Loading,
                    warnings: BTreeMap::new(),
                    abort: None,
                },
            );
            starts.push((room.clone(), generation));
        }
        starts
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

    /// Account change or shutdown: retire every subscription and queued event.
    pub fn clear(&self, events: &EventQueueRef) {
        self.epoch.fetch_add(1, Ordering::SeqCst);
        let Ok(mut inner) = self.inner.lock() else { return };
        for (_, sub) in std::mem::take(&mut inner.rooms) {
            if let Some(abort) = sub.abort {
                abort.abort();
            }
        }
        purge_identity_events(events, None);
    }

    pub fn lifecycle(&self) -> u64 {
        self.epoch.load(Ordering::SeqCst)
    }

    pub fn lifecycle_current(&self, lifecycle: u64) -> bool {
        self.lifecycle() == lifecycle
    }

    pub fn live_handlers(&self) -> usize {
        self.inner.lock().map(|inner| inner.rooms.len()).unwrap_or(0)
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

    pub fn is_current(&self, room_id: &str, generation: u64) -> bool {
        self.inner.lock().map_or(false, |inner| {
            inner.rooms.get(room_id).is_some_and(|sub| {
                sub.generation == generation
                    && sub.epoch == self.epoch.load(Ordering::SeqCst)
            })
        })
    }

    pub fn publish_snapshot(
        &self,
        events: &EventQueueRef,
        room_id: &str,
        generation: u64,
        changes: &[IdentityStatusChange],
    ) -> bool {
        self.publish(events, room_id, generation, changes, &BTreeMap::new(), true)
    }

    pub fn publish_update(
        &self,
        events: &EventQueueRef,
        room_id: &str,
        generation: u64,
        changes: &[IdentityStatusChange],
    ) -> bool {
        self.publish(events, room_id, generation, changes, &BTreeMap::new(), false)
    }

    pub fn publish_snapshot_with_fingerprints(
        &self,
        events: &EventQueueRef,
        room_id: &str,
        generation: u64,
        changes: &[IdentityStatusChange],
        fingerprints: &BTreeMap<String, String>,
    ) -> bool {
        self.publish(events, room_id, generation, changes, fingerprints, true)
    }

    pub fn publish_update_with_fingerprints(
        &self,
        events: &EventQueueRef,
        room_id: &str,
        generation: u64,
        changes: &[IdentityStatusChange],
        fingerprints: &BTreeMap<String, String>,
    ) -> bool {
        self.publish(events, room_id, generation, changes, fingerprints, false)
    }

    /// Rooms with a live subscription in the current epoch, with the
    /// generation their events will be stamped with.
    pub fn subscribed_rooms(&self) -> Vec<(String, u64)> {
        let Ok(inner) = self.inner.lock() else {
            return Vec::new();
        };
        let epoch = self.epoch.load(Ordering::SeqCst);
        inner
            .rooms
            .iter()
            .filter(|(_, sub)| sub.epoch == epoch)
            .map(|(room, sub)| (room.clone(), sub.generation))
            .collect()
    }

    /// Users with a live warning in any current-epoch subscription.
    pub fn warned_users(&self) -> Vec<matrix_sdk::ruma::OwnedUserId> {
        let Ok(inner) = self.inner.lock() else {
            return Vec::new();
        };
        let epoch = self.epoch.load(Ordering::SeqCst);
        let mut users: std::collections::BTreeSet<String> = std::collections::BTreeSet::new();
        for sub in inner.rooms.values() {
            if sub.epoch != epoch {
                continue;
            }
            users.extend(sub.warnings.keys().cloned());
        }
        users
            .into_iter()
            .filter_map(|user| matrix_sdk::ruma::UserId::parse(user.as_str()).ok().map(|u| u.to_owned()))
            .collect()
    }

    /// Republishes one user's SDK-computed state into one subscribed room.
    /// Generation and epoch are rechecked by `publish`, so a stale caller
    /// cannot stamp another view's snapshot.
    pub fn publish_user_state(
        &self,
        events: &EventQueueRef,
        room_id: &str,
        generation: u64,
        user_id: &matrix_sdk::ruma::UserId,
        changed_to: IdentityState,
        fingerprint: &str,
    ) -> bool {
        let change = IdentityStatusChange {
            user_id: user_id.to_owned(),
            changed_to,
        };
        let mut fingerprints = BTreeMap::new();
        fingerprints.insert(user_id.to_string(), fingerprint.to_owned());
        self.publish_update_with_fingerprints(
            events,
            room_id,
            generation,
            &[change],
            &fingerprints,
        )
    }

    /// Reports a subscription that could not start. Category labels only, so
    /// no SDK error text can reach the UI.
    pub fn publish_failed(
        &self,
        events: &EventQueueRef,
        room_id: &str,
        generation: u64,
        category: &str,
    ) -> bool {
        let Ok(mut inner) = self.inner.lock() else {
            return false;
        };
        let Some(sub) = inner.rooms.get_mut(room_id) else {
            return false;
        };
        if sub.generation != generation || sub.epoch != self.epoch.load(Ordering::SeqCst) {
            return false;
        }
        sub.state = SubscriptionState::Failed(category.to_owned());
        sub.revision = sub.revision.saturating_add(1);
        let event = json!({
            "type": "identity_warnings",
            "room_id": room_id,
            "view_generation": generation,
            "lifecycle": sub.epoch,
            "revision": sub.revision,
            "state": "failed",
            "complete": false,
            "category": category,
        });
        crate::enqueue(events, event);
        true
    }

    /// Ends every subscription except the room whose view is being reloaded.
    pub fn retain_only(&self, events: &EventQueueRef, room_id: &str) {
        let Ok(mut inner) = self.inner.lock() else { return };
        let kept = inner.rooms.remove(room_id);
        let retired = std::mem::take(&mut inner.rooms);
        if let Some(sub) = kept {
            inner.rooms.insert(room_id.to_owned(), sub);
        }
        let retired_ids: Vec<String> = retired.keys().cloned().collect();
        for (_, sub) in retired {
            if let Some(abort) = sub.abort {
                abort.abort();
            }
        }
        if !retired_ids.is_empty() {
            purge_identity_events(events, Some(&retired_ids));
        }
    }

    /// Re-emits the stored state for a view that adopted an existing
    /// subscription. A pending load is not replayed: its first snapshot will
    /// arrive on the subscription itself.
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
            .map(|(user, entry)| {
                json!({
                    "user_id": user,
                    "kind": entry.kind.as_str(),
                    "fingerprint": entry.fingerprint.as_str(),
                })
            })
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

    /// Validation, revision update and enqueue stay under the registry lock so
    /// a last-view close cannot interleave between them. Returns false only
    /// for a retired/stale subscription; an unchanged current batch returns
    /// true without emitting, so the stream keeps running.
    fn publish(
        &self,
        events: &EventQueueRef,
        room_id: &str,
        generation: u64,
        changes: &[IdentityStatusChange],
        fingerprints: &BTreeMap<String, String>,
        snapshot: bool,
    ) -> bool {
        let Ok(mut inner) = self.inner.lock() else {
            return false;
        };
        let Some(sub) = inner.rooms.get_mut(room_id) else {
            return false;
        };
        if sub.generation != generation || sub.epoch != self.epoch.load(Ordering::SeqCst) {
            return false;
        }
        let mut added = Vec::new();
        let mut removed = Vec::new();
        for change in changes {
            let user = change.user_id.to_string();
            match WarningKind::from_state(&change.changed_to) {
                Some(kind) => {
                    let fingerprint = fingerprints.get(&user).cloned().unwrap_or_default();
                    let entry = WarningEntry {
                        kind,
                        fingerprint: fingerprint.clone(),
                    };
                    if sub.warnings.insert(user.clone(), entry.clone()) != Some(entry) {
                        added.push(json!({
                            "user_id": user,
                            "kind": kind.as_str(),
                            "fingerprint": fingerprint,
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
            return true;
        }
        if snapshot {
            sub.state = SubscriptionState::Ready;
        }
        sub.revision = sub.revision.saturating_add(1);
        let warnings: Vec<Value> = sub
            .warnings
            .iter()
            .map(|(user, entry)| {
                json!({
                    "user_id": user,
                    "kind": entry.kind.as_str(),
                    "fingerprint": entry.fingerprint.as_str(),
                })
            })
            .collect();
        let event = json!({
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
        });
        crate::enqueue(events, event);
        true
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

/// Drops warning events a retired room can no longer deliver.
fn purge_identity_events(events: &EventQueueRef, rooms: Option<&[String]>) {
    let Ok(mut queue) = events.lock() else { return };
    queue.retain(|line| {
        if !line.contains("identity_warnings") {
            return true;
        }
        let Ok(value) = serde_json::from_str::<Value>(line) else {
            return true;
        };
        if value.get("type").and_then(Value::as_str) != Some("identity_warnings") {
            return true;
        }
        let Some(rooms) = rooms else { return false };
        let room = value.get("room_id").and_then(Value::as_str).unwrap_or("");
        !rooms.iter().any(|retired| retired == room)
    });
}

async fn reviewed_fingerprints(
    client: Option<&Client>,
    changes: &[IdentityStatusChange],
) -> BTreeMap<String, String> {
    let Some(client) = client else {
        return BTreeMap::new();
    };
    let mut out = BTreeMap::new();
    for change in changes {
        if WarningKind::from_state(&change.changed_to).is_none() {
            continue;
        }
        if let Ok(Some(identity)) = client.encryption().get_user_identity(&change.user_id).await {
            if let Some(key) = identity.master_key().get_first_key() {
                out.insert(change.user_id.to_string(), key.to_base64());
            }
        }
    }
    out
}

/// Consumes one SDK identity-status stream. The SDK yields nothing for an
/// empty initial snapshot, so the first poll decides between ready-empty and
/// the first batch before any update can arrive.
pub async fn drive<S>(
    registry: Arc<Registry>,
    events: EventQueueRef,
    client: Option<&Client>,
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
    let fingerprints = reviewed_fingerprints(client, initial).await;
    if !registry.publish_snapshot_with_fingerprints(
        &events,
        &room_id,
        generation,
        initial,
        &fingerprints,
    ) {
        return;
    }
    if matches!(first, Some(None)) {
        return;
    }
    while let Some(batch) = stream.next().await {
        let fingerprints = reviewed_fingerprints(client, &batch).await;
        if !registry.publish_update_with_fingerprints(
            &events,
            &room_id,
            generation,
            &batch,
            &fingerprints,
        ) {
            break;
        }
    }
}

/// Refetch and per-room state lookup for republication, behind a seam so
/// the done-to-publish decision can be tested without a homeserver.
#[matrix_sdk::async_trait]
pub(crate) trait RepublishBackend: Send + Sync {
    /// Refetch the identity from the server, then return its master-key
    /// fingerprint from the local store. `None` when no identity is known.
    async fn refetch_fingerprint(
        &self,
        user_id: &matrix_sdk::ruma::UserId,
    ) -> Option<String>;
    /// The SDK-computed state for this user in this room. `Unavailable`
    /// (room cannot be resolved) must stay distinct from `Absent` (the
    /// SDK's current room state does not name the user): only `Absent`
    /// maps to `Pinned` by the caller.
    async fn state_for_room(
        &self,
        room_id: &str,
        user_id: &matrix_sdk::ruma::UserId,
    ) -> RepublishRoomState;
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum RepublishRoomState {
    /// The room could not be resolved, so no state was computed.
    Unavailable,
    /// The room resolved and its current state does not name the user.
    Absent,
    /// The SDK's current room state for the user.
    Present(IdentityState),
}

struct SdkRepublishBackend {
    client: Client,
}

#[matrix_sdk::async_trait]
impl RepublishBackend for SdkRepublishBackend {
    async fn refetch_fingerprint(
        &self,
        user_id: &matrix_sdk::ruma::UserId,
    ) -> Option<String> {
        let _ = tokio::time::timeout(
            IDENTITY_REFETCH_TIMEOUT,
            self.client.encryption().request_user_identity(user_id),
        )
        .await;
        match self.client.encryption().get_user_identity(user_id).await {
            Ok(Some(identity)) => identity
                .master_key()
                .get_first_key()
                .map(|key| key.to_base64()),
            _ => None,
        }
    }

    async fn state_for_room(
        &self,
        room_id: &str,
        user_id: &matrix_sdk::ruma::UserId,
    ) -> RepublishRoomState {
        let Some(parsed) = matrix_sdk::ruma::OwnedRoomId::try_from(room_id).ok() else {
            return RepublishRoomState::Unavailable;
        };
        let Some(room) = self.client.get_room(&parsed) else {
            return RepublishRoomState::Unavailable;
        };
        match RoomIdentityState::new(room)
            .await
            .current_state()
            .into_iter()
            .find(|change| change.user_id.as_str() == user_id.as_str())
        {
            Some(change) => RepublishRoomState::Present(change.changed_to),
            None => RepublishRoomState::Absent,
        }
    }
}

/// After an other-user verification completes, the identity the SDK signs
/// during SAS is not necessarily the copy in the local store, and the room
/// streams are not guaranteed to re-emit. Refetch the identity and republish
/// each subscribed room's SDK-computed state for this user, scoped by the
/// expected epoch: if the registry epoch advanced during the refetch
/// (account change), nothing is published. Trust is never promoted here:
/// the published state is whatever the SDK reports after the refetch.
pub(crate) async fn republish_with<B: RepublishBackend + ?Sized>(
    backend: &B,
    registry: &Registry,
    events: &EventQueueRef,
    user_id: &matrix_sdk::ruma::UserId,
    expected_epoch: u64,
) {
    if registry.lifecycle() != expected_epoch {
        return;
    }
    let Some(fingerprint) = backend.refetch_fingerprint(user_id).await else {
        return;
    };
    if registry.lifecycle() != expected_epoch {
        return;
    }
    for (room_id, generation) in registry.subscribed_rooms() {
        let changed_to = match backend.state_for_room(&room_id, user_id).await {
            RepublishRoomState::Unavailable => continue,
            RepublishRoomState::Absent => IdentityState::Pinned,
            RepublishRoomState::Present(state) => state,
        };
        registry.publish_user_state(
            events,
            &room_id,
            generation,
            user_id,
            changed_to,
            &fingerprint,
        );
    }
}

pub(crate) async fn republish_after_verification(
    client: &Client,
    registry: &Registry,
    events: &EventQueueRef,
    user_id: &matrix_sdk::ruma::UserId,
    expected_epoch: u64,
) {
    let backend = SdkRepublishBackend {
        client: client.clone(),
    };
    republish_with(&backend, registry, events, user_id, expected_epoch).await;
}

/// Refetch and republish every currently warned user, for callers that
/// cannot rely on the room streams having noticed a server-side change.
pub(crate) async fn republish_warned_users(
    client: &Client,
    registry: &Registry,
    events: &EventQueueRef,
) {
    let epoch = registry.lifecycle();
    let backend = SdkRepublishBackend {
        client: client.clone(),
    };
    for user_id in registry.warned_users() {
        republish_with(&backend, registry, events, &user_id, epoch).await;
    }
}

const IDENTITY_REFETCH_TIMEOUT: Duration = Duration::from_secs(10);

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Action {
    Pin,
    WithdrawVerification,
}

impl Action {
    fn label(self) -> &'static str {
        match self {
            Self::Pin => "pin",
            Self::WithdrawVerification => "withdraw_verification",
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct IdentityFacts {
    fingerprint: String,
    verified: bool,
    verification_violation: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ActionFailure {
    Changed,
    Missing,
    Network,
    Storage,
}

impl ActionFailure {
    fn category(self) -> &'static str {
        match self {
            Self::Changed => "invalid",
            Self::Missing => "not_found",
            Self::Network => "network",
            Self::Storage => "storage",
        }
    }
}

/// One freshly fetched identity. The action is called on this same object so a
/// change between the review check and the write cannot slip through.
#[matrix_sdk::async_trait]
pub(crate) trait ReviewedIdentity: Send {
    fn facts(&self) -> IdentityFacts;
    async fn pin(&self) -> Result<(), ActionFailure>;
    async fn withdraw_verification(&self) -> Result<(), ActionFailure>;
    async fn refresh(&self) -> Option<IdentityFacts>;
}

#[matrix_sdk::async_trait]
pub(crate) trait IdentityBackend: Send + Sync {
    async fn refetch(
        &self,
        user_id: &matrix_sdk::ruma::UserId,
    ) -> Result<Option<Box<dyn ReviewedIdentity>>, ActionFailure>;
}

struct SdkBackend {
    client: Client,
}

struct SdkReviewed {
    client: Client,
    user_id: matrix_sdk::ruma::OwnedUserId,
    identity: matrix_sdk::encryption::identities::UserIdentity,
}

fn identity_facts(identity: &matrix_sdk::encryption::identities::UserIdentity) -> IdentityFacts {
    IdentityFacts {
        fingerprint: identity
            .master_key()
            .get_first_key()
            .map(|key| key.to_base64())
            .unwrap_or_default(),
        verified: identity.is_verified(),
        verification_violation: identity.has_verification_violation(),
    }
}

#[matrix_sdk::async_trait]
impl IdentityBackend for SdkBackend {
    async fn refetch(
        &self,
        user_id: &matrix_sdk::ruma::UserId,
    ) -> Result<Option<Box<dyn ReviewedIdentity>>, ActionFailure> {
        let result = tokio::time::timeout(
            IDENTITY_REFETCH_TIMEOUT,
            self.client.encryption().request_user_identity(user_id),
        )
        .await;
        match result {
            Ok(Ok(Some(identity))) => Ok(Some(Box::new(SdkReviewed {
                client: self.client.clone(),
                user_id: user_id.to_owned(),
                identity,
            }))),
            Ok(Ok(None)) => Ok(None),
            Ok(Err(_)) | Err(_) => Err(ActionFailure::Network),
        }
    }
}

#[matrix_sdk::async_trait]
impl ReviewedIdentity for SdkReviewed {
    fn facts(&self) -> IdentityFacts {
        identity_facts(&self.identity)
    }

    async fn pin(&self) -> Result<(), ActionFailure> {
        self.identity.pin().await.map_err(|_| ActionFailure::Storage)
    }

    async fn withdraw_verification(&self) -> Result<(), ActionFailure> {
        self.identity
            .withdraw_verification()
            .await
            .map_err(|_| ActionFailure::Storage)
    }

    async fn refresh(&self) -> Option<IdentityFacts> {
        self.client
            .encryption()
            .get_user_identity(&self.user_id)
            .await
            .ok()
            .flatten()
            .map(|identity| identity_facts(&identity))
    }
}

struct Outcome {
    events: EventQueueRef,
    identities: Arc<Registry>,
    timelines: Arc<TimelineRegistry>,
    timeline_lifecycle: u64,
    op_id: u64,
    lifecycle: u64,
    action: Action,
    user_id: String,
    finished: bool,
}

impl Outcome {
    fn new(
        events: EventQueueRef,
        identities: Arc<Registry>,
        timelines: Arc<TimelineRegistry>,
        timeline_lifecycle: u64,
        op_id: u64,
        lifecycle: u64,
        action: Action,
        user_id: String,
    ) -> Self {
        Self {
            events,
            identities,
            timelines,
            timeline_lifecycle,
            op_id,
            lifecycle,
            action,
            user_id,
            finished: false,
        }
    }

    fn is_current(&self) -> bool {
        self.identities.lifecycle_current(self.lifecycle)
            && self.timelines.lifecycle_current(self.timeline_lifecycle)
    }

    fn succeed(mut self, facts: Option<IdentityFacts>) {
        if !self.is_current() {
            self.finished = true;
            return;
        }
        let mut event = json!({
            "type": "identity_action_result",
            "op_id": self.op_id,
            "lifecycle": self.lifecycle,
            "action": self.action.label(),
            "user_id": self.user_id.as_str(),
            "ok": true,
            "facts_known": facts.is_some(),
        });
        if let Some(facts) = facts {
            event["verified"] = json!(facts.verified);
            event["verification_violation"] = json!(facts.verification_violation);
        }
        enqueue(&self.events, event);
        self.finished = true;
    }

    fn fail(mut self, failure: ActionFailure) {
        if !self.is_current() {
            self.finished = true;
            return;
        }
        enqueue(
            &self.events,
            json!({
                "type": "op_outcome",
                "op_id": self.op_id,
                "lifecycle": self.lifecycle,
                "family": "identity",
                "outcome": "failed",
                "category": failure.category(),
            }),
        );
        self.finished = true;
    }

    fn disarm(mut self) {
        self.finished = true;
    }
}

impl Drop for Outcome {
    fn drop(&mut self) {
        if self.finished || !self.is_current() {
            return;
        }
        enqueue(
            &self.events,
            json!({
                "type": "op_outcome",
                "op_id": self.op_id,
                "lifecycle": self.lifecycle,
                "family": "identity",
                "outcome": "panicked",
            }),
        );
    }
}

pub(crate) async fn execute<B: IdentityBackend + ?Sized>(
    backend: &B,
    action: Action,
    user_id: matrix_sdk::ruma::OwnedUserId,
    expected_fingerprint: String,
    lifecycle: u64,
    identities: Arc<Registry>,
    timelines: Arc<TimelineRegistry>,
    timeline_lifecycle: u64,
    events: EventQueueRef,
    op_id: u64,
) {
    let mut outcome = Outcome::new(
        events,
        identities,
        timelines,
        timeline_lifecycle,
        op_id,
        lifecycle,
        action,
        user_id.to_string(),
    );
    if !outcome.is_current() {
        outcome.disarm();
        return;
    }
    let reviewed = match backend.refetch(&user_id).await {
        Ok(Some(reviewed)) => reviewed,
        Ok(None) => {
            if outcome.is_current() {
                outcome.fail(ActionFailure::Missing);
            } else {
                outcome.disarm();
            }
            return;
        }
        Err(failure) => {
            if outcome.is_current() {
                outcome.fail(failure);
            } else {
                outcome.disarm();
            }
            return;
        }
    };
    if !outcome.is_current() {
        outcome.disarm();
        return;
    }
    if reviewed.facts().fingerprint != expected_fingerprint {
        outcome.fail(ActionFailure::Changed);
        return;
    }
    let result = match action {
        Action::Pin => reviewed.pin().await,
        Action::WithdrawVerification => reviewed.withdraw_verification().await,
    };
    if !outcome.is_current() {
        outcome.disarm();
        return;
    }
    match result {
        Ok(()) => {
            let facts = reviewed.refresh().await;
            if !outcome.is_current() {
                outcome.disarm();
                return;
            }
            outcome.succeed(facts);
        }
        Err(failure) => outcome.fail(failure),
    }
}

pub(crate) fn start(
    bridge: &RustClient,
    action: Action,
    user_id: String,
    expected_fingerprint: String,
    expected_lifecycle: u64,
    op_id: u64,
) -> Result<(), String> {
    if op_id == 0 || expected_fingerprint.trim().is_empty() {
        return Err("invalid_arguments".to_owned());
    }
    let user_id = matrix_sdk::ruma::UserId::parse(&user_id)
        .map_err(|_| "invalid user id".to_owned())?
        .to_owned();
    let Some(client) = bridge.client.lock().ok().and_then(|guard| guard.clone()) else {
        return Err("Rust SDK session is not logged in.".to_owned());
    };
    let lifecycle = bridge.identities.lifecycle();
    if expected_lifecycle != lifecycle {
        return Err("stale_lifecycle".to_owned());
    }
    let identities = Arc::clone(&bridge.identities);
    let timelines = Arc::clone(&bridge.timelines);
    let timeline_lifecycle = timelines.lifecycle();
    let events = Arc::clone(&bridge.events);
    let backend = SdkBackend { client };
    let mut tasks = bridge
        .room_action_tasks
        .lock()
        .map_err(|_| "storage".to_owned())?;
    tasks.retain(|task| !task.is_finished());
    tasks.push(bridge.runtime.spawn(async move {
        execute(
            &backend,
            action,
            user_id,
            expected_fingerprint,
            lifecycle,
            identities,
            timelines,
            timeline_lifecycle,
            events,
            op_id,
        )
        .await;
    }));
    Ok(())
}

#[cfg(test)]
mod tests {
    use std::{
        collections::{BTreeMap, VecDeque},
        sync::{Arc, Mutex},
        task::Poll,
    };

    use futures_util::stream;
    use matrix_sdk::ruma::UserId;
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

    fn rooms(ids: &[&str]) -> Vec<String> {
        ids.iter().map(|id| (*id).to_owned()).collect()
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
            None,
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
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;

        drive_all(registry.clone(), events.clone(), "!room:example.org", generation, vec![]).await;

        let events = take(&events);
        assert_eq!(events.len(), 1, "an empty subscription still completes once");
        assert_eq!(events[0]["state"], "ready");
        assert_eq!(events[0]["complete"], true);
        assert_eq!(events[0]["revision"], 1);
        assert_eq!(events[0]["warnings"], serde_json::json!([]));
        assert_eq!(registry.live_handlers(), 1);
    }

    #[tokio::test]
    async fn nonempty_initial_snapshot_reports_each_warning_kind() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;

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
        let kinds: Vec<&str> = events[0]["added"]
            .as_array()
            .unwrap()
            .iter()
            .map(|entry| entry["kind"].as_str().unwrap())
            .collect();
        assert!(kinds.contains(&"pin_violation"));
        assert!(kinds.contains(&"verification_violation"));
    }

    #[tokio::test]
    async fn pending_first_poll_is_ready_empty_then_updates_are_revisioned() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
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
            None,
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

    #[test]
    fn verified_republish_removes_the_warning_entry() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        let bob = UserId::parse("@bob:example.org").unwrap().to_owned();
        let mut fingerprints = BTreeMap::new();
        fingerprints.insert(bob.to_string(), "FP-ONE".to_owned());
        assert!(registry.publish_snapshot_with_fingerprints(
            &events,
            "!room:example.org",
            generation,
            &[change("@bob:example.org", IdentityState::PinViolation)],
            &fingerprints,
        ));
        let snapshot = take(&events);
        assert_eq!(snapshot[0]["warnings"][0]["fingerprint"], "FP-ONE");

        assert!(registry.publish_user_state(
            &events,
            "!room:example.org",
            generation,
            &bob,
            IdentityState::Verified,
            "FP-ONE",
        ));
        let update = take(&events);
        assert_eq!(update.len(), 1, "verified republish emits one update: {update:?}");
        assert_eq!(update[0]["state"], "update");
        assert_eq!(update[0]["warnings"], serde_json::json!([]));
        assert_eq!(update[0]["removed"], serde_json::json!(["@bob:example.org"]));

        assert!(registry.publish_user_state(
            &events,
            "!room:example.org",
            generation,
            &bob,
            IdentityState::PinViolation,
            "FP-TWO",
        ));
        let update = take(&events);
        assert_eq!(update[0]["warnings"][0]["fingerprint"], "FP-TWO");
    }

    #[test]
    fn stale_generation_republish_is_scoped_out() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        let bob = UserId::parse("@bob:example.org").unwrap().to_owned();
        assert!(!registry.publish_user_state(
            &events,
            "!room:example.org",
            generation + 999,
            &bob,
            IdentityState::Verified,
            "FP-ONE",
        ));
        assert!(take(&events).is_empty(), "stale republish must not emit");
        assert_eq!(
            registry.subscribed_rooms(),
            vec![("!room:example.org".to_owned(), generation)]
        );

        registry.clear(&events);
        let new_generation =
            registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        assert_eq!(
            registry.subscribed_rooms(),
            vec![("!room:example.org".to_owned(), new_generation)],
            "old epoch rooms are excluded after clear"
        );
        assert!(!registry.publish_user_state(
            &events,
            "!room:example.org",
            generation,
            &bob,
            IdentityState::Verified,
            "FP-ONE",
        ));
        assert!(
            take(&events).is_empty(),
            "stale-epoch republish must not emit"
        );
    }

    struct FakeRepublish {
        fingerprint: Option<String>,
        states: BTreeMap<(String, String), IdentityState>,
        unavailable: std::collections::BTreeSet<String>,
        on_refetch: Mutex<Option<Box<dyn FnOnce() + Send + Sync>>>,
        refetched: Arc<Mutex<bool>>,
    }

    #[matrix_sdk::async_trait]
    impl RepublishBackend for FakeRepublish {
        async fn refetch_fingerprint(
            &self,
            _user_id: &matrix_sdk::ruma::UserId,
        ) -> Option<String> {
            *self.refetched.lock().unwrap() = true;
            if let Some(hook) = self.on_refetch.lock().unwrap().take() {
                hook();
            }
            self.fingerprint.clone()
        }

        async fn state_for_room(
            &self,
            room_id: &str,
            user_id: &matrix_sdk::ruma::UserId,
        ) -> RepublishRoomState {
            if self.unavailable.contains(room_id) {
                return RepublishRoomState::Unavailable;
            }
            match self.states.get(&(room_id.to_owned(), user_id.to_string())) {
                Some(state) => RepublishRoomState::Present(state.clone()),
                None => RepublishRoomState::Absent,
            }
        }
    }

    fn seeded_warning() -> (Arc<Registry>, EventQueueRef, u64, matrix_sdk::ruma::OwnedUserId) {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        let bob = UserId::parse("@bob:example.org").unwrap().to_owned();
        let mut fingerprints = BTreeMap::new();
        fingerprints.insert(bob.to_string(), "FP-ONE".to_owned());
        assert!(registry.publish_snapshot_with_fingerprints(
            &events,
            "!room:example.org",
            generation,
            &[change("@bob:example.org", IdentityState::PinViolation)],
            &fingerprints,
        ));
        let _ = take(&events);
        (registry, events, generation, bob)
    }

    #[tokio::test]
    async fn done_republish_clears_seeded_warning_through_backend() {
        let (registry, events, _generation, bob) = seeded_warning();
        let backend = FakeRepublish {
            fingerprint: Some("FP-ONE".to_owned()),
            states: BTreeMap::from([(
                ("!room:example.org".to_owned(), bob.to_string()),
                IdentityState::Verified,
            )]),
            unavailable: std::collections::BTreeSet::new(),
            on_refetch: Mutex::new(None),
            refetched: Arc::new(Mutex::new(false)),
        };
        republish_with(
            &backend,
            &registry,
            &events,
            &bob,
            registry.lifecycle(),
        )
        .await;
        let update = take(&events);
        assert_eq!(update.len(), 1, "done republish emits one update: {update:?}");
        assert_eq!(update[0]["warnings"], serde_json::json!([]));
        assert_eq!(update[0]["removed"], serde_json::json!(["@bob:example.org"]));
    }

    #[tokio::test]
    async fn done_republish_absent_user_defaults_to_pinned() {
        let (registry, events, _generation, bob) = seeded_warning();
        let backend = FakeRepublish {
            fingerprint: Some("FP-ONE".to_owned()),
            states: BTreeMap::new(),
            unavailable: std::collections::BTreeSet::new(),
            on_refetch: Mutex::new(None),
            refetched: Arc::new(Mutex::new(false)),
        };
        republish_with(
            &backend,
            &registry,
            &events,
            &bob,
            registry.lifecycle(),
        )
        .await;
        let update = take(&events);
        assert_eq!(update.len(), 1, "absent-user republish emits one update: {update:?}");
        assert_eq!(update[0]["warnings"], serde_json::json!([]));
        assert_eq!(update[0]["removed"], serde_json::json!(["@bob:example.org"]));
    }

    #[tokio::test]
    async fn done_republish_room_unavailable_publishes_nothing() {
        let (registry, events, _generation, bob) = seeded_warning();
        let backend = FakeRepublish {
            fingerprint: Some("FP-ONE".to_owned()),
            states: BTreeMap::from([(
                ("!room:example.org".to_owned(), bob.to_string()),
                IdentityState::Verified,
            )]),
            unavailable: std::collections::BTreeSet::from(["!room:example.org".to_owned()]),
            on_refetch: Mutex::new(None),
            refetched: Arc::new(Mutex::new(false)),
        };
        republish_with(
            &backend,
            &registry,
            &events,
            &bob,
            registry.lifecycle(),
        )
        .await;
        assert!(
            take(&events).is_empty(),
            "an unavailable room must not publish over the seeded warning"
        );
    }

    #[tokio::test]
    async fn epoch_advance_during_refetch_publishes_nothing() {
        let (registry, events, _generation, bob) = seeded_warning();
        let epoch = registry.lifecycle();
        let clear_registry = Arc::clone(&registry);
        let clear_events = Arc::clone(&events);
        let refetched = Arc::new(Mutex::new(false));
        let backend = FakeRepublish {
            fingerprint: Some("FP-ONE".to_owned()),
            states: BTreeMap::from([(
                ("!room:example.org".to_owned(), bob.to_string()),
                IdentityState::Verified,
            )]),
            unavailable: std::collections::BTreeSet::new(),
            on_refetch: Mutex::new(Some(Box::new(move || {
                clear_registry.clear(&clear_events);
                let new_generation =
                    clear_registry.sync_visible(&clear_events, &rooms(&["!room:example.org"]))[0].1;
                let mut fingerprints = BTreeMap::new();
                fingerprints.insert("@bob:example.org".to_owned(), "FP-ONE".to_owned());
                assert!(clear_registry.publish_snapshot_with_fingerprints(
                    &clear_events,
                    "!room:example.org",
                    new_generation,
                    &[change("@bob:example.org", IdentityState::PinViolation)],
                    &fingerprints,
                ));
                let _ = take(&clear_events);
            }))),
            refetched: Arc::clone(&refetched),
        };
        republish_with(&backend, &registry, &events, &bob, epoch).await;
        assert!(*refetched.lock().unwrap());
        assert!(
            take(&events).is_empty(),
            "epoch advance during refetch must not emit for the old target"
        );
    }

    #[tokio::test]
    async fn profile_only_update_does_not_end_the_subscription() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;

        drive_all(
            registry.clone(),
            events.clone(),
            "!room:example.org",
            generation,
            vec![
                vec![],
                vec![],
                vec![change("@bob:example.org", IdentityState::PinViolation)],
            ],
        )
        .await;

        let events = take(&events);
        assert_eq!(events.len(), 2, "only the initial snapshot and the key reset");
        assert_eq!(events[0]["state"], "ready");
        assert_eq!(events[1]["state"], "update");
        assert_eq!(events[1]["revision"], 2);
        assert_eq!(events[1]["added"], serde_json::json!([
            { "user_id": "@bob:example.org", "kind": "pin_violation",
              "fingerprint": "" }
        ]));
    }

    #[tokio::test]
    async fn routine_states_keep_watching_for_a_real_key_reset() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;

        drive_all(
            registry.clone(),
            events.clone(),
            "!room:example.org",
            generation,
            vec![
                vec![],
                vec![change("@bob:example.org", IdentityState::Pinned)],
                vec![change("@carol:example.org", IdentityState::Verified)],
                vec![change("@carol:example.org", IdentityState::VerificationViolation)],
                vec![change("@bob:example.org", IdentityState::Pinned)],
                vec![change("@carol:example.org", IdentityState::Pinned)],
                vec![change("@carol:example.org", IdentityState::VerificationViolation)],
            ],
        )
        .await;

        let events = take(&events);
        assert_eq!(events.len(), 4, "routine states must not end the subscription");
        assert_eq!(events[0]["state"], "ready");
        assert_eq!(events[0]["revision"], 1);
        assert_eq!(events[0]["warnings"], serde_json::json!([]));

        assert_eq!(events[1]["state"], "update");
        assert_eq!(events[1]["revision"], 2);
        assert_eq!(events[1]["warnings"], serde_json::json!([
            { "user_id": "@carol:example.org", "kind": "verification_violation",
              "fingerprint": "" }
        ]));
        assert_eq!(events[1]["added"], serde_json::json!([
            { "user_id": "@carol:example.org", "kind": "verification_violation",
              "fingerprint": "" }
        ]));

        assert_eq!(events[2]["state"], "update");
        assert_eq!(events[2]["revision"], 3);
        assert_eq!(events[2]["removed"], serde_json::json!(["@carol:example.org"]));
        assert_eq!(events[2]["warnings"], serde_json::json!([]));

        assert_eq!(events[3]["state"], "update");
        assert_eq!(events[3]["revision"], 4);
        assert_eq!(events[3]["warnings"], serde_json::json!([
            { "user_id": "@carol:example.org", "kind": "verification_violation",
              "fingerprint": "" }
        ]));
    }

    #[tokio::test]
    async fn pinned_after_pin_violation_removes_the_warning_without_trust() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;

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
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;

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
    async fn duplicate_opens_are_idempotent_and_the_final_close_retires() {
        let registry = Registry::new();
        let events = queue();
        let first = registry.sync_visible(&events, &rooms(&["!room:example.org"]));
        assert_eq!(first.len(), 1);
        assert!(registry
            .sync_visible(&events, &rooms(&["!room:example.org"]))
            .is_empty());
        assert_eq!(registry.live_handlers(), 1);

        assert!(registry.publish_snapshot(
            &events,
            "!room:example.org",
            first[0].1,
            &[change("@bob:example.org", IdentityState::PinViolation)],
        ));
        assert_eq!(take(&events).len(), 1);

        assert!(registry.sync_visible(&events, &[]).is_empty());
        assert_eq!(registry.live_handlers(), 0);
        assert!(take(&events).is_empty(), "the closed room's event was discarded");
        assert!(!registry.publish_update(
            &events,
            "!room:example.org",
            first[0].1,
            &[change("@bob:example.org", IdentityState::Pinned)],
        ));
    }

    #[tokio::test]
    async fn reload_retires_the_other_open_room_and_keeps_the_target() {
        let registry = Registry::new();
        let events = queue();
        let starts = registry.sync_visible(
            &events,
            &rooms(&["!reload:example.org", "!other:example.org"]),
        );
        let reload_generation = starts[0].1;
        let other_generation = starts[1].1;
        assert!(registry.publish_snapshot(
            &events,
            "!reload:example.org",
            reload_generation,
            &[change("@bob:example.org", IdentityState::PinViolation)],
        ));
        assert!(registry.publish_snapshot(
            &events,
            "!other:example.org",
            other_generation,
            &[change("@carol:example.org", IdentityState::PinViolation)],
        ));

        assert!(registry
            .sync_visible(&events, &rooms(&["!reload:example.org"]))
            .is_empty());
        assert_eq!(registry.live_handlers(), 1);
        assert!(registry.is_current("!reload:example.org", reload_generation));
        assert!(!registry.is_current("!other:example.org", other_generation));
        let queued = take(&events);
        assert_eq!(queued.len(), 1);
        assert_eq!(queued[0]["room_id"], "!reload:example.org");
    }

    #[tokio::test]
    async fn close_then_reopen_discards_old_generation_and_queued_events() {
        let registry = Registry::new();
        let events = queue();
        let old = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        assert!(registry.publish_snapshot(
            &events,
            "!room:example.org",
            old,
            &[change("@bob:example.org", IdentityState::PinViolation)],
        ));

        assert!(registry.sync_visible(&events, &[]).is_empty());
        assert!(take(&events).is_empty());

        let new = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        assert_ne!(old, new);
        assert!(!registry.publish_snapshot(&events, "!room:example.org", old, &[]));
        assert!(registry.publish_snapshot(&events, "!room:example.org", new, &[]));
        assert_eq!(take(&events).len(), 1);
    }

    #[tokio::test]
    async fn account_change_retires_every_generation() {
        let registry = Registry::new();
        let events = queue();
        let old = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        registry.clear(&events);
        let new = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;

        assert_ne!(old, new);
        assert_eq!(registry.live_handlers(), 1);
        assert!(!registry.publish_snapshot(&events, "!room:example.org", old, &[]));
        assert!(registry.publish_snapshot(&events, "!room:example.org", new, &[]));
    }

    #[tokio::test]
    async fn every_visible_room_has_its_own_single_subscription() {
        let registry = Registry::new();
        let events = queue();
        let starts = registry.sync_visible(&events, &rooms(&["!one:example.org", "!two:example.org"]));
        assert_eq!(starts.len(), 2);
        assert_eq!(registry.live_handlers(), 2);

        registry.sync_visible(&events, &rooms(&["!two:example.org"]));
        assert_eq!(registry.live_handlers(), 1);
        registry.sync_visible(&events, &[]);
        assert_eq!(registry.live_handlers(), 0);
    }

    #[tokio::test]
    async fn harmless_update_keeps_the_stream_and_a_later_violation_arrives() {
        let registry = Arc::new(Registry::new());
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;

        drive_all(
            registry.clone(),
            events.clone(),
            "!room:example.org",
            generation,
            vec![
                vec![],
                vec![change("@bob:example.org", IdentityState::Pinned)],
                vec![change("@bob:example.org", IdentityState::PinViolation)],
            ],
        )
        .await;

        let events = take(&events);
        assert_eq!(events.len(), 2);
        assert_eq!(events[0]["state"], "ready");
        assert_eq!(events[0]["warnings"], serde_json::json!([]));
        assert_eq!(events[1]["state"], "update");
        assert_eq!(events[1]["added"][0]["user_id"], "@bob:example.org");
        assert_eq!(events[1]["added"][0]["kind"], "pin_violation");
    }

    #[tokio::test]
    async fn binding_is_known_as_soon_as_the_room_opens() {
        let registry = Registry::new();
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        assert_eq!(registry.binding("!room:example.org"), Some((1, generation)));
        registry.sync_visible(&events, &[]);
        assert_eq!(registry.binding("!room:example.org"), None);
    }

    #[tokio::test]
    async fn reused_subscription_replays_the_stored_snapshot_with_fingerprints() {
        let registry = Registry::new();
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        let fingerprints = BTreeMap::from([("@bob:example.org".to_owned(), "fp".to_owned())]);
        assert!(registry.publish_snapshot_with_fingerprints(
            &events,
            "!room:example.org",
            generation,
            &[change("@bob:example.org", IdentityState::PinViolation)],
            &fingerprints,
        ));
        let snapshot = take(&events).remove(0);
        assert!(registry
            .sync_visible(&events, &rooms(&["!room:example.org"]))
            .is_empty());

        let replay = registry.replay_snapshot("!room:example.org").unwrap();
        assert_eq!(replay["state"], "ready");
        assert_eq!(replay["complete"], true);
        assert_eq!(replay["view_generation"], generation);
        assert_eq!(replay["revision"], snapshot["revision"].as_u64().unwrap() + 1);
        assert_eq!(replay["warnings"][0]["user_id"], "@bob:example.org");
        assert_eq!(replay["warnings"][0]["fingerprint"], "fp");
    }

    #[tokio::test]
    async fn reused_pending_subscription_waits_for_the_initial_snapshot() {
        let registry = Registry::new();
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        assert!(registry
            .sync_visible(&events, &rooms(&["!room:example.org"]))
            .is_empty());
        assert!(registry.replay_snapshot("!room:example.org").is_none());

        assert!(registry.publish_snapshot(&events, "!room:example.org", generation, &[]));
        let replay = registry.replay_snapshot("!room:example.org").unwrap();
        assert_eq!(replay["state"], "ready");
        assert_eq!(replay["warnings"], serde_json::json!([]));
    }

    #[tokio::test]
    async fn reused_failed_subscription_preserves_the_failure() {
        let registry = Registry::new();
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        assert!(registry.publish_failed(
            &events,
            "!room:example.org",
            generation,
            "subscribe_failed",
        ));
        take(&events);
        assert!(registry
            .sync_visible(&events, &rooms(&["!room:example.org"]))
            .is_empty());

        let replay = registry.replay_snapshot("!room:example.org").unwrap();
        assert_eq!(replay["state"], "failed");
        assert_eq!(replay["complete"], false);
        assert_eq!(replay["category"], "subscribe_failed");
        assert!(replay.get("warnings").is_none());
    }

    #[tokio::test]
    async fn failed_subscription_is_categorized_without_sdk_text() {
        let registry = Registry::new();
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        assert!(registry.publish_failed(
            &events,
            "!room:example.org",
            generation,
            "subscribe_failed",
        ));
        let events = take(&events);
        assert_eq!(events[0]["state"], "failed");
        assert_eq!(events[0]["category"], "subscribe_failed");
        assert!(events[0].get("message").is_none());
    }

    #[tokio::test]
    async fn warning_entries_carry_the_reviewed_fingerprint() {
        let registry = Registry::new();
        let events = queue();
        let generation = registry.sync_visible(&events, &rooms(&["!room:example.org"]))[0].1;
        let fingerprints = BTreeMap::from([(
            "@bob:example.org".to_owned(),
            "BOBMASTERKEY".to_owned(),
        )]);

        assert!(registry.publish_snapshot_with_fingerprints(
            &events,
            "!room:example.org",
            generation,
            &[change("@bob:example.org", IdentityState::PinViolation)],
            &fingerprints,
        ));

        let events = take(&events);
        assert_eq!(events[0]["warnings"][0]["fingerprint"], "BOBMASTERKEY");
        assert_eq!(events[0]["added"][0]["fingerprint"], "BOBMASTERKEY");
    }

    #[derive(Default)]
    struct FakeCalls {
        pin: u32,
        withdraw: u32,
        refresh: u32,
    }

    struct FakeReviewed {
        facts: IdentityFacts,
        refreshed: Option<IdentityFacts>,
        failure: Option<ActionFailure>,
        calls: Arc<Mutex<FakeCalls>>,
    }

    #[matrix_sdk::async_trait]
    impl ReviewedIdentity for FakeReviewed {
        fn facts(&self) -> IdentityFacts {
            self.facts.clone()
        }

        async fn pin(&self) -> Result<(), ActionFailure> {
            self.calls.lock().unwrap().pin += 1;
            match self.failure {
                Some(failure) => Err(failure),
                None => Ok(()),
            }
        }

        async fn withdraw_verification(&self) -> Result<(), ActionFailure> {
            self.calls.lock().unwrap().withdraw += 1;
            match self.failure {
                Some(failure) => Err(failure),
                None => Ok(()),
            }
        }

        async fn refresh(&self) -> Option<IdentityFacts> {
            self.calls.lock().unwrap().refresh += 1;
            self.refreshed.clone()
        }
    }

    struct FakeBackend {
        fingerprint: Option<&'static str>,
        refetch_failure: Option<ActionFailure>,
        action_failure: Option<ActionFailure>,
        refreshed: Option<IdentityFacts>,
        calls: Arc<Mutex<FakeCalls>>,
        advance: Option<(Arc<Registry>, EventQueueRef)>,
        advance_timeline: Option<Arc<TimelineRegistry>>,
    }

    impl FakeBackend {
        fn new(fingerprint: Option<&'static str>) -> Self {
            Self {
                fingerprint,
                refetch_failure: None,
                action_failure: None,
                refreshed: None,
                calls: Arc::new(Mutex::new(FakeCalls::default())),
                advance: None,
                advance_timeline: None,
            }
        }
    }

    #[matrix_sdk::async_trait]
    impl IdentityBackend for FakeBackend {
        async fn refetch(
            &self,
            _user_id: &UserId,
        ) -> Result<Option<Box<dyn ReviewedIdentity>>, ActionFailure> {
            if let Some((registry, events)) = &self.advance {
                registry.clear(events);
            }
            if let Some(timelines) = &self.advance_timeline {
                timelines.advance_lifecycle();
            }
            if let Some(failure) = self.refetch_failure {
                return Err(failure);
            }
            let Some(fingerprint) = self.fingerprint else {
                return Ok(None);
            };
            Ok(Some(Box::new(FakeReviewed {
                facts: IdentityFacts {
                    fingerprint: fingerprint.to_owned(),
                    verified: false,
                    verification_violation: true,
                },
                refreshed: self.refreshed.clone(),
                failure: self.action_failure,
                calls: Arc::clone(&self.calls),
            })))
        }
    }

    async fn run_action(
        backend: &FakeBackend,
        action: Action,
        expected_fingerprint: &str,
        lifecycle: u64,
        identities: Arc<Registry>,
        events: &EventQueueRef,
        op_id: u64,
    ) -> Vec<Value> {
        let timelines = backend.advance_timeline.as_ref().map(Arc::clone)
            .unwrap_or_else(|| Arc::new(TimelineRegistry::new(Arc::clone(events))));
        let timeline_lifecycle = timelines.lifecycle();
        execute(
            backend,
            action,
            UserId::parse("@bob:example.org").unwrap().to_owned(),
            expected_fingerprint.to_owned(),
            lifecycle,
            identities,
            timelines,
            timeline_lifecycle,
            Arc::clone(events),
            op_id,
        )
        .await;
        take(events)
    }

    fn clear_facts() -> IdentityFacts {
        IdentityFacts {
            fingerprint: "REVIEWED".to_owned(),
            verified: false,
            verification_violation: false,
        }
    }

    fn test_bridge() -> RustClient {
        let bridge = RustClient::new(
            std::env::temp_dir().join("lightning-identity-action-test"),
        )
        .unwrap();
        let client = bridge.runtime.block_on(async {
            Client::builder()
                .homeserver_url("http://127.0.0.1:9")
                .build()
                .await
                .unwrap()
        });
        *bridge.client.lock().unwrap() = Some(client);
        bridge
    }

    #[test]
    fn an_action_accepts_the_lifecycle_published_after_identity_clear() {
        let bridge = test_bridge();
        bridge.identities.clear(&bridge.events);
        if bridge.identities.epoch.load(Ordering::SeqCst) == bridge.timelines.lifecycle() {
            bridge.identities.clear(&bridge.events);
        }
        let generation = bridge.identities.sync_visible(
            &bridge.events,
            &rooms(&["!room:example.org"]),
        )[0].1;
        assert!(bridge.identities.publish_snapshot_with_fingerprints(
            &bridge.events,
            "!room:example.org",
            generation,
            &[change("@bob:example.org", IdentityState::PinViolation)],
            &BTreeMap::from([("@bob:example.org".to_owned(), "REVIEWED".to_owned())]),
        ));
        let warning = take(&bridge.events).remove(0);
        let lifecycle = warning["lifecycle"].as_u64().unwrap();
        assert_ne!(lifecycle, bridge.timelines.lifecycle());

        let accepted = start(
            &bridge,
            Action::Pin,
            "@bob:example.org".to_owned(),
            "REVIEWED".to_owned(),
            lifecycle,
            21,
        );
        let tasks = std::mem::take(&mut *bridge.room_action_tasks.lock().unwrap());
        for task in &tasks {
            task.abort();
        }
        bridge.runtime.block_on(futures_util::future::join_all(tasks));
        assert_eq!(accepted, Ok(()));
    }

    #[test]
    fn an_unavailable_task_pool_refuses_the_action_synchronously() {
        let bridge = test_bridge();
        let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            let _tasks = bridge.room_action_tasks.lock().unwrap();
            panic!("poison the task pool");
        }));
        let result = start(
            &bridge,
            Action::Pin,
            "@bob:example.org".to_owned(),
            "REVIEWED".to_owned(),
            bridge.identities.epoch.load(Ordering::SeqCst),
            22,
        );
        assert_eq!(result, Err("storage".to_owned()));
        assert!(take(&bridge.events).is_empty());
    }

    #[tokio::test]
    async fn pin_acknowledges_only_the_reviewed_identity() {
        let events = queue();
        let identities = Arc::new(Registry::new());
        let lifecycle = identities.lifecycle();
        let mut backend = FakeBackend::new(Some("REVIEWED"));
        backend.refreshed = Some(clear_facts());

        let out = run_action(
            &backend,
            Action::Pin,
            "REVIEWED",
            lifecycle,
            identities,
            &events,
            11,
        )
        .await;

        assert_eq!(out.len(), 1, "one correlated outcome");
        assert_eq!(out[0]["type"], "identity_action_result");
        assert_eq!(out[0]["op_id"], 11);
        assert_eq!(out[0]["action"], "pin");
        assert_eq!(out[0]["ok"], true);
        assert_eq!(out[0]["verified"], false);
        assert_eq!(out[0]["verification_violation"], false);
        assert!(out[0].get("pinned").is_none());
        let calls = backend.calls.lock().unwrap();
        assert_eq!(calls.pin, 1);
        assert_eq!(calls.withdraw, 0);
        assert_eq!(calls.refresh, 1);
    }

    #[tokio::test]
    async fn withdraw_never_runs_a_verification() {
        let events = queue();
        let identities = Arc::new(Registry::new());
        let lifecycle = identities.lifecycle();
        let mut backend = FakeBackend::new(Some("REVIEWED"));
        backend.refreshed = Some(clear_facts());

        let out = run_action(
            &backend,
            Action::WithdrawVerification,
            "REVIEWED",
            lifecycle,
            identities,
            &events,
            12,
        )
        .await;

        assert_eq!(out.len(), 1);
        assert_eq!(out[0]["type"], "identity_action_result");
        assert_eq!(out[0]["action"], "withdraw_verification");
        assert_eq!(out[0]["ok"], true);
        assert_eq!(out[0]["verified"], false);
        let calls = backend.calls.lock().unwrap();
        assert_eq!(calls.withdraw, 1);
        assert_eq!(calls.pin, 0);
        assert_eq!(calls.refresh, 1);
        let rendered = serde_json::to_string(&out).unwrap();
        assert!(!rendered.contains("trusted"));
        assert!(!rendered.contains("\"verified\":true"));
    }

    #[tokio::test]
    async fn a_changed_identity_is_refused_before_acting() {
        let events = queue();
        let identities = Arc::new(Registry::new());
        let lifecycle = identities.lifecycle();
        let backend = FakeBackend::new(Some("CHANGED"));

        let out = run_action(
            &backend,
            Action::Pin,
            "REVIEWED",
            lifecycle,
            identities,
            &events,
            13,
        )
        .await;

        assert_eq!(out.len(), 1);
        assert_eq!(out[0]["type"], "op_outcome");
        assert_eq!(out[0]["family"], "identity");
        assert_eq!(out[0]["outcome"], "failed");
        assert_eq!(out[0]["category"], "invalid");
        let calls = backend.calls.lock().unwrap();
        assert_eq!(calls.pin, 0);
        assert_eq!(calls.withdraw, 0);
        assert_eq!(calls.refresh, 0);
    }

    #[tokio::test]
    async fn a_missing_identity_is_reported_not_acknowledged() {
        let events = queue();
        let identities = Arc::new(Registry::new());
        let lifecycle = identities.lifecycle();
        let backend = FakeBackend::new(None);

        let out = run_action(
            &backend,
            Action::WithdrawVerification,
            "REVIEWED",
            lifecycle,
            identities,
            &events,
            14,
        )
        .await;

        assert_eq!(out.len(), 1);
        assert_eq!(out[0]["type"], "op_outcome");
        assert_eq!(out[0]["category"], "not_found");
        assert_eq!(backend.calls.lock().unwrap().withdraw, 0);
    }

    #[tokio::test]
    async fn one_failure_outcome_and_no_second_event() {
        let events = queue();
        let identities = Arc::new(Registry::new());
        let lifecycle = identities.lifecycle();
        let mut backend = FakeBackend::new(Some("REVIEWED"));
        backend.action_failure = Some(ActionFailure::Storage);

        let out = run_action(
            &backend,
            Action::Pin,
            "REVIEWED",
            lifecycle,
            identities,
            &events,
            15,
        )
        .await;

        assert_eq!(out.len(), 1);
        assert_eq!(out[0]["type"], "op_outcome");
        assert_eq!(out[0]["category"], "storage");
        assert_eq!(backend.calls.lock().unwrap().pin, 1);
    }

    #[tokio::test]
    async fn a_retired_account_receives_no_identity_outcome() {
        let events = queue();
        let identities = Arc::new(Registry::new());
        let lifecycle = identities.lifecycle();
        let mut backend = FakeBackend::new(Some("REVIEWED"));
        backend.advance = Some((Arc::clone(&identities), Arc::clone(&events)));

        let out = run_action(
            &backend,
            Action::Pin,
            "REVIEWED",
            lifecycle,
            identities,
            &events,
            16,
        )
        .await;

        assert!(out.is_empty(), "a retired lifecycle must not project: {out:?}");
        let calls = backend.calls.lock().unwrap();
        assert_eq!(calls.pin, 0);
    }

    #[tokio::test]
    async fn timeline_retirement_alone_prevents_identity_mutation() {
        let events = queue();
        let identities = Arc::new(Registry::new());
        let lifecycle = identities.lifecycle();
        let mut backend = FakeBackend::new(Some("REVIEWED"));
        backend.advance_timeline = Some(Arc::new(TimelineRegistry::new(Arc::clone(&events))));

        let out = run_action(
            &backend, Action::Pin, "REVIEWED", lifecycle,
            Arc::clone(&identities), &events, 18,
        ).await;

        assert!(identities.lifecycle_current(lifecycle));
        assert!(out.is_empty(), "a retired timeline projected an outcome: {out:?}");
        let calls = backend.calls.lock().unwrap();
        assert_eq!(calls.pin, 0);
        assert_eq!(calls.withdraw, 0);
    }

    #[tokio::test]
    async fn a_lookup_failure_is_one_network_outcome() {
        let events = queue();
        let identities = Arc::new(Registry::new());
        let lifecycle = identities.lifecycle();
        let mut backend = FakeBackend::new(Some("REVIEWED"));
        backend.refetch_failure = Some(ActionFailure::Network);

        let out = run_action(
            &backend,
            Action::Pin,
            "REVIEWED",
            lifecycle,
            identities,
            &events,
            17,
        )
        .await;

        assert_eq!(out.len(), 1);
        assert_eq!(out[0]["category"], "network");
    }
}
