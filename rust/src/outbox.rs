//! In-memory read model of the SDK send queue for the account-wide outbox.
//!
//! The SDK queue owns the requests; this module only projects them and never
//! enqueues, retries or cancels on its own. A projection is per `RustClient`
//! and is rebuilt when a session is installed.

use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::sync::{Arc, Mutex};
#[cfg(test)]
use std::time::Duration;

use matrix_sdk::ruma::{OwnedRoomId, OwnedTransactionId, RoomId};
use matrix_sdk::send_queue::{LocalEcho, LocalEchoContent, RoomSendQueueUpdate, SendQueueUpdate};
use matrix_sdk::{Client, QueueWedgeError, Room};
use serde_json::{json, Value};
use tokio::sync::{broadcast, mpsc};
use tokio::sync::broadcast::error::{RecvError, TryRecvError};

use crate::timeline::TimelineRegistry;
use crate::EventQueueRef;

pub(crate) const PREVIEW_CAP: usize = 120;
const TERMINAL_CAP: usize = 256;

type RowKey = (OwnedRoomId, OwnedTransactionId);
type RoomProgressListener = (
    OwnedRoomId,
    tokio::sync::broadcast::Receiver<RoomSendQueueUpdate>,
);

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum Health {
    Healthy,
    Partial,
    Unavailable,
}

impl Health {
    pub(crate) const fn as_str(self) -> &'static str {
        match self {
            Self::Healthy => "healthy",
            Self::Partial => "partial",
            Self::Unavailable => "unavailable",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum State {
    Queued,
    Sending,
    Uploaded,
    WaitingRetry,
    ActionNeeded,
    Cancelling,
    Sent,
    Unknown,
}

impl State {
    const fn as_str(self) -> &'static str {
        match self {
            Self::Queued => "queued",
            Self::Sending => "sending",
            Self::Uploaded => "uploaded",
            Self::WaitingRetry => "waiting_retry",
            Self::ActionNeeded => "action_needed",
            Self::Cancelling => "cancelling",
            Self::Sent => "sent",
            Self::Unknown => "unknown",
        }
    }

    const fn terminal(self) -> bool {
        matches!(self, Self::Sent | Self::Unknown)
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
struct Attachment {
    mime: String,
    size: u64,
    filename: String,
}

#[derive(Clone, Debug)]
pub(crate) struct Row {
    room_id: OwnedRoomId,
    transaction_id: OwnedTransactionId,
    thread_root: Option<String>,
    kind: &'static str,
    preview: String,
    attachment: Option<Attachment>,
    state: State,
    progress: Option<(u64, u64)>,
    // Media is uploaded but the event is not yet accepted.
    uploaded: bool,
    // Progress went backwards: the upload restarted from byte zero.
    restarted: bool,
    retry_prepared: bool,
    retryable: bool,
    cancelable: bool,
    error_category: Option<String>,
    // Server-provided wait before the next attempt; absent when the SDK did not say.
    retry_after_ms: Option<u64>,
}

impl Row {
    fn json(&self) -> Value {
        json!({
            "room_id": self.room_id.as_str(),
            "transaction_id": self.transaction_id.as_str(),
            "thread_root": self.thread_root,
            "kind": self.kind,
            "preview": self.preview,
            "attachment": self.attachment.as_ref().map(|attachment| json!({
                "mime": attachment.mime,
                "size": attachment.size,
                "filename": attachment.filename,
            })),
            "state": self.state.as_str(),
            "progress": self.progress.map(|(current, total)| json!({
                "current": current,
                "total": total,
            })),
            "progress_restarted": self.restarted,
            "retryable": self.retryable,
            "cancelable": self.cancelable,
            "error_category": self.error_category,
            "retry_after_ms": self.retry_after_ms,
        })
    }
}

#[derive(Clone, Debug)]
pub(crate) struct Snapshot {
    pub(crate) revision: u64,
    pub(crate) health: Health,
    pub(crate) rows: Vec<Row>,
}

struct StateData {
    rows: BTreeMap<RowKey, Row>,
    revision: u64,
    health: Health,
    terminal_order: VecDeque<RowKey>,
    cancelled: BTreeSet<RowKey>,
}

impl StateData {
    fn snapshot(&self) -> Snapshot {
        Snapshot {
            revision: self.revision,
            health: self.health,
            rows: self.rows.values().cloned().collect(),
        }
    }

    fn remember_terminal(&mut self, key: RowKey) {
        if !self.terminal_order.contains(&key) {
            self.terminal_order.push_back(key);
        }
        while self.terminal_order.len() > TERMINAL_CAP {
            let Some(old) = self.terminal_order.pop_front() else {
                break;
            };
            if self.rows.get(&old).is_some_and(|row| row.state.terminal()) {
                self.rows.remove(&old);
            }
            self.cancelled.remove(&old);
        }
    }

    fn forget_terminal(&mut self, key: &RowKey) {
        self.terminal_order.retain(|old| old != key);
    }
}

/// One client's outbox projection. Locked briefly; never held across an await.
pub(crate) struct Outbox {
    state: Mutex<StateData>,
}

impl Outbox {
    pub(crate) fn new() -> Self {
        Self {
            state: Mutex::new(StateData {
                rows: BTreeMap::new(),
                revision: 0,
                // Healthy requires a successful snapshot; never claim empty.
                health: Health::Unavailable,
                terminal_order: VecDeque::new(),
                cancelled: BTreeSet::new(),
            }),
        }
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, StateData> {
        self.state
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    #[cfg(test)]
    fn seed_attachment(&self, room_id: &RoomId, txn: &str) {
        let transaction_id = OwnedTransactionId::from(txn);
        let row = row_from_value(
            room_id,
            transaction_id.clone(),
            &json!({
                "msgtype": "m.file",
                "body": "note.txt",
                "url": "mxc://send-queue.localhost/upload",
                "info": { "mimetype": "text/plain", "size": 8 },
            }),
        );
        self.lock()
            .rows
            .insert((room_id.to_owned(), transaction_id), row);
    }

    pub(crate) fn snapshot(&self) -> Snapshot {
        self.lock().snapshot()
    }

    /// Subscribe before reading the room list: an update emitted between the
    /// read and the listener start is still buffered and applied below.
    #[cfg(test)]
    async fn refresh(&self, client: &Client) -> Snapshot {
        self.refresh_with(client, || async {}).await
    }

    #[cfg(test)]
    async fn refresh_with<F, Fut>(&self, client: &Client, after_read: F) -> Snapshot
    where
        F: FnOnce() -> Fut,
        Fut: std::future::Future<Output = ()>,
    {
        let mut updates = client.send_queue().subscribe();
        let read = read_rows(client).await;
        after_read().await;
        self.apply_read(read);
        if self.drain_buffered(&mut updates) {
            self.reconcile(client, &mut updates).await;
        }
        self.snapshot()
    }

    async fn reconcile(&self, client: &Client, updates: &mut broadcast::Receiver<SendQueueUpdate>) {
        loop {
            self.apply_read(read_rows(client).await);
            if !self.drain_buffered(updates) {
                return;
            }
        }
    }

    /// The storage read itself failed; keep every row and say so.
    #[cfg(test)]
    pub(crate) fn note_storage_failure(&self) -> Snapshot {
        self.apply_read(None);
        self.snapshot()
    }

    fn apply_read(&self, read: Option<ReadResult>) {
        let mut state = self.lock();
        let Some(read) = read else {
            state.health = Health::Unavailable;
            state.revision = state.revision.saturating_add(1);
            return;
        };
        let fresh: BTreeSet<RowKey> = read.rows.keys().cloned().collect();
        for (key, mut row) in read.rows {
            if state.cancelled.contains(&key) {
                continue;
            }
            if let Some(previous) = state.rows.get(&key) {
                if previous.state == State::Sent {
                    continue;
                }
                // The SDK inventory has no live byte counters or attempt history.
                if previous.kind == "attachment" && row.kind == "attachment" {
                    if previous.uploaded && !row.uploaded {
                        row.uploaded = true;
                        if row.state == State::Queued {
                            row.state = State::Uploaded;
                        }
                    }
                    if row.state == State::Queued
                        && matches!(previous.state, State::Queued | State::Sending)
                    {
                        row.state = previous.state;
                        row.progress = previous.progress;
                        row.restarted = previous.restarted;
                        row.retry_prepared = previous.retry_prepared;
                    }
                }
                if previous.state == State::Uploaded && row.state == State::Uploaded {
                    row.retry_prepared = previous.retry_prepared;
                }
                if (previous.state == State::WaitingRetry
                    || (previous.state == State::ActionNeeded
                        && previous.kind == "attachment"
                        && row.kind == "attachment"
                        && !previous.uploaded))
                    && previous.uploaded == row.uploaded
                    && matches!(row.state, State::Queued | State::Uploaded)
                {
                    row.state = previous.state;
                    row.progress = previous.progress;
                    row.restarted = previous.restarted;
                    row.retryable = previous.retryable;
                    row.error_category = previous.error_category.clone();
                    row.retry_after_ms = previous.retry_after_ms;
                }
                if previous.state == State::Cancelling {
                    row.state = State::Cancelling;
                    row.progress = None;
                    row.restarted = false;
                    row.retry_prepared = false;
                    row.retryable = false;
                    row.cancelable = false;
                    row.error_category = None;
                    row.retry_after_ms = None;
                }
            }
            state.forget_terminal(&key);
            state.rows.insert(key, row);
        }
        let keys: Vec<RowKey> = state.rows.keys().cloned().collect();
        for key in keys {
            if fresh.contains(&key) || read.unreachable_rooms.contains(&key.0) {
                continue;
            }
            let active = state
                .rows
                .get(&key)
                .is_some_and(|row| !row.state.terminal() && row.state != State::Cancelling);
            if !active {
                continue;
            }
            if state.rows.get(&key).is_some_and(|row| row.kind == REACTION_KIND) {
                state.rows.remove(&key);
                continue;
            }
            if let Some(row) = state.rows.get_mut(&key) {
                // The request left the queue without a terminal update. That
                // is an unknown outcome, not "sent" and not a row to drop.
                row.state = State::Unknown;
                row.progress = None;
                row.restarted = false;
                row.retry_prepared = false;
                row.retryable = false;
                row.cancelable = false;
                row.error_category = None;
                row.retry_after_ms = None;
            }
            state.remember_terminal(key);
        }
        state.health = if read.complete {
            Health::Healthy
        } else {
            Health::Partial
        };
        state.revision = state.revision.saturating_add(1);
    }

    /// Applies one queue update if the lifecycle it was subscribed under is
    /// still current.
    pub(crate) fn apply_if_current(
        &self,
        update: &SendQueueUpdate,
        lifecycle: u64,
        timelines: &TimelineRegistry,
    ) -> bool {
        if !timelines.lifecycle_current(lifecycle) {
            return false;
        }
        self.apply(update)
    }

    fn apply(&self, update: &SendQueueUpdate) -> bool {
        let mut state = self.lock();
        let mut changed = false;
        let mut forget: Option<RowKey> = None;
        let mut terminal: Option<RowKey> = None;
        match &update.update {
            RoomSendQueueUpdate::NewLocalEvent(echo) => {
                if let Some((key, row)) = row_from_echo(&update.room_id, (*echo).clone()) {
                    if !state.cancelled.contains(&key) && !state.rows.contains_key(&key) {
                        state.rows.insert(key, row);
                        changed = true;
                    }
                }
            }
            RoomSendQueueUpdate::ReplacedLocalEvent {
                transaction_id,
                new_content,
            } => {
                let key = (update.room_id.clone(), (*transaction_id).clone());
                if let Some(row) = state.rows.get_mut(&key) {
                    update_row_content(row, new_content);
                    if row.kind == "attachment"
                        && row.uploaded
                        && !row.state.terminal()
                        && row.state != State::Cancelling
                    {
                        row.state = State::Uploaded;
                        row.progress = None;
                        row.restarted = false;
                        row.retry_prepared = false;
                        row.retryable = false;
                        row.cancelable = true;
                        row.error_category = None;
                    row.retry_after_ms = None;
                    }
                    changed = true;
                }
            }
            RoomSendQueueUpdate::SendError {
                transaction_id,
                error,
                is_recoverable,
            } => {
                let key = (update.room_id.clone(), (*transaction_id).clone());
                let category = crate::rooms::classify_send_error(&**error).to_owned();
                let (_, retry_after_ms) = crate::bgsession::rate_limit_facts(
                    error.client_api_error_kind(),
                    error.as_client_api_error().map(|e| e.status_code.as_u16()),
                );
                if let Some(row) = state.rows.get_mut(&key) {
                    if row.state != State::Cancelling && !row.state.terminal() {
                        row.state = if *is_recoverable {
                            State::WaitingRetry
                        } else {
                            State::ActionNeeded
                        };
                        row.retry_prepared = false;
                        row.retryable = true;
                        row.cancelable = true;
                        row.error_category = Some(category);
                        row.retry_after_ms = retry_after_ms;
                        changed = true;
                    }
                }
            }
            RoomSendQueueUpdate::RetryEvent { transaction_id } => {
                let key = (update.room_id.clone(), (*transaction_id).clone());
                if let Some(row) = state.rows.get_mut(&key) {
                    // unwedge() wakes the queue before emitting RetryEvent.
                    if !row.retry_prepared
                        && row.state != State::Cancelling
                        && !row.state.terminal()
                    {
                        row.state = if row.uploaded {
                            State::Uploaded
                        } else {
                            State::Queued
                        };
                        // The media was uploaded already when only the event is retried.
                        row.restarted = !row.uploaded && row.kind == "attachment";
                        row.retry_prepared = true;
                        row.progress = None;
                        row.retryable = false;
                        row.cancelable = true;
                        row.error_category = None;
                    row.retry_after_ms = None;
                        forget = Some(key);
                        changed = true;
                    }
                }
            }
            RoomSendQueueUpdate::CancelledLocalEvent { transaction_id } => {
                let key = (update.room_id.clone(), (*transaction_id).clone());
                if state.rows.get(&key).is_some_and(|row| {
                    row.kind == REACTION_KIND && row.state != State::Cancelling
                }) {
                    state.rows.remove(&key);
                    state.forget_terminal(&key);
                    changed = true;
                }
                match state.rows.get_mut(&key) {
                    // abort() also emits this when it queues a dependent redaction.
                    // Only the cancel action's outcome can settle our cancellation.
                    Some(row) if !row.state.terminal() && row.state != State::Cancelling => {
                        row.state = State::Unknown;
                        row.progress = None;
                        row.restarted = false;
                        row.retry_prepared = false;
                        row.retryable = false;
                        row.cancelable = false;
                        row.error_category = None;
                    row.retry_after_ms = None;
                        terminal = Some(key);
                        changed = true;
                    }
                    _ => {}
                }
            }
            RoomSendQueueUpdate::SentEvent { transaction_id, .. } => {
                let key = (update.room_id.clone(), (*transaction_id).clone());
                // A row removed by a cancel must not come back on a late echo.
                if let Some(row) = state.rows.get_mut(&key) {
                    row.state = State::Sent;
                    row.progress = None;
                    row.restarted = false;
                    row.retry_prepared = false;
                    row.retryable = false;
                    row.cancelable = false;
                    row.error_category = None;
                    row.retry_after_ms = None;
                    terminal = Some(key);
                    changed = true;
                }
            }
            RoomSendQueueUpdate::MediaUpload {
                related_to,
                progress,
                ..
            } => {
                let key = (update.room_id.clone(), (*related_to).clone());
                if let Some(row) = state.rows.get_mut(&key) {
                    if !row.uploaded
                        && !matches!(row.state, State::Cancelling | State::ActionNeeded)
                        && !row.state.terminal()
                    {
                        let next = (
                            u64::try_from(progress.current).unwrap_or(u64::MAX),
                            u64::try_from(progress.total).unwrap_or(u64::MAX),
                        );
                        if row.progress.is_some_and(|(current, _)| next.0 < current) {
                            row.restarted = true;
                        }
                        row.state = State::Sending;
                        row.progress = Some(next);
                        row.retryable = false;
                        row.cancelable = true;
                        row.error_category = None;
                    row.retry_after_ms = None;
                        changed = true;
                    }
                }
            }
        }
        if let Some(key) = forget {
            state.forget_terminal(&key);
        }
        if let Some(key) = terminal {
            state.remember_terminal(key);
        }
        if changed {
            state.revision = state.revision.saturating_add(1);
        }
        changed
    }

    fn rejects_reaction(&self, update: &SendQueueUpdate) -> bool {
        let RoomSendQueueUpdate::SendError { transaction_id, error, is_recoverable: false } =
            &update.update
        else {
            return false;
        };
        let key = (update.room_id.clone(), transaction_id.clone());
        self.lock().rows.get(&key).is_some_and(|row| row.kind == REACTION_KIND)
            && crate::wedgedsends::refused_reaction(&QueueWedgeError::from(&**error))
                == Some(crate::wedgedsends::RefusedReaction::Rejected)
    }

    /// One log line per stopped send, by category only.
    fn stopped_event(update: &SendQueueUpdate) -> Option<Value> {
        let RoomSendQueueUpdate::SendError { error, is_recoverable, .. } = &update.update else {
            return None;
        };
        let category = if *is_recoverable {
            crate::rooms::classify_send_error(&**error).to_owned()
        } else {
            crate::sendstats::refusal_class(&QueueWedgeError::from(&**error))
        };
        Some(json!({
            "type": "send_queue_stopped",
            "refused": !is_recoverable,
            "category": category,
        }))
    }

    fn drain_buffered(
        &self,
        updates: &mut broadcast::Receiver<SendQueueUpdate>,
    ) -> bool {
        loop {
            match updates.try_recv() {
                Ok(update) => {
                    self.apply(&update);
                }
                Err(TryRecvError::Empty) => return false,
                Err(TryRecvError::Lagged(_)) => return true,
                Err(TryRecvError::Closed) => return false,
            }
        }
    }

    fn mark(&self, room_id: &RoomId, txn: &str, state: State) {
        let mut guard = self.lock();
        let key = (room_id.to_owned(), OwnedTransactionId::from(txn));
        let Some(row) = guard.rows.get_mut(&key) else {
            return;
        };
        if row.state == State::Sent {
            return;
        }
        row.retry_prepared = state == State::Queued;
        let state = if state == State::Queued && row.uploaded {
            State::Uploaded
        } else {
            state
        };
        row.state = state;
        row.progress = None;
        row.restarted = matches!(state, State::Queued) && row.kind == "attachment";
        row.retryable = false;
        row.cancelable = matches!(
            state,
            State::Queued
                | State::Sending
                | State::Uploaded
                | State::WaitingRetry
                | State::ActionNeeded
        );
        row.error_category = None;
        row.retry_after_ms = None;
        if state.terminal() {
            guard.remember_terminal(key);
        } else {
            guard.forget_terminal(&key);
        }
        guard.revision = guard.revision.saturating_add(1);
    }

    fn remove(&self, room_id: &RoomId, txn: &str) -> ActionOutcome {
        let mut guard = self.lock();
        let key = (room_id.to_owned(), OwnedTransactionId::from(txn));
        if guard.rows.get(&key).is_some_and(|row| row.state == State::Sent) {
            return ActionOutcome::TooLate;
        }
        let removed = guard.rows.remove(&key).is_some();
        let remembered = guard.cancelled.insert(key.clone());
        if remembered {
            guard.remember_terminal(key);
        }
        if removed || remembered {
            guard.revision = guard.revision.saturating_add(1);
        }
        ActionOutcome::Removed
    }

    fn mark_sent(&self, room_id: &RoomId, txn: &str) {
        let mut guard = self.lock();
        let key = (room_id.to_owned(), OwnedTransactionId::from(txn));
        {
            let Some(row) = guard.rows.get_mut(&key) else {
                return;
            };
            row.state = State::Sent;
            row.progress = None;
            row.restarted = false;
            row.retry_prepared = false;
            row.retryable = false;
            row.cancelable = false;
            row.error_category = None;
            row.retry_after_ms = None;
        }
        guard.remember_terminal(key);
        guard.revision = guard.revision.saturating_add(1);
    }

    fn missing_outcome(&self, room_id: &RoomId, txn: &str) -> ActionOutcome {
        let guard = self.lock();
        let key = (room_id.to_owned(), OwnedTransactionId::from(txn));
        match guard.rows.get(&key).map(|row| row.state) {
            Some(State::Sent) => ActionOutcome::TooLate,
            Some(State::Unknown) => ActionOutcome::Unknown,
            _ => ActionOutcome::NotFound,
        }
    }

    async fn action_handle(
        room: &Room,
        txn: &str,
    ) -> Result<Option<matrix_sdk::send_queue::SendHandle>, matrix_sdk::send_queue::RoomSendQueueError>
    {
        let (echoes, _updates) = room.send_queue().subscribe().await?;
        Ok(echoes.into_iter().find_map(|echo| {
            if echo.transaction_id.as_str() != txn {
                return None;
            }
            match echo.content {
                LocalEchoContent::Event { send_handle, .. } => Some(send_handle),
                _ => None,
            }
        }))
    }

    /// Unwedge the existing request and wake the room queue if it was paused.
    pub(crate) async fn retry(&self, client: &Client, room_id: &str, txn: &str) -> ActionOutcome {
        let Ok(parsed) = RoomId::parse(room_id) else {
            return ActionOutcome::NotFound;
        };
        let Some(room) = crate::rooms::joined_room(client, room_id).ok() else {
            return self.missing_outcome(&parsed, txn);
        };
        let handle = match Self::action_handle(&room, txn).await {
            Ok(Some(handle)) => handle,
            Ok(None) => return self.missing_outcome(&parsed, txn),
            Err(_) => return ActionOutcome::Unknown,
        };
        match handle.unwedge().await {
            Ok(()) => {
                room.send_queue().set_enabled(true);
                self.mark(&parsed, txn, State::Queued);
                ActionOutcome::Retried
            }
            Err(_) => {
                self.mark(&parsed, txn, State::Unknown);
                if self.missing_outcome(&parsed, txn) == ActionOutcome::TooLate {
                    ActionOutcome::TooLate
                } else {
                    ActionOutcome::Unknown
                }
            }
        }
    }

    /// Cancel the existing request without ever scheduling a redaction.
    async fn cancel(&self, client: &Client, room_id: &str, txn: &str) -> ActionOutcome {
        let Ok(parsed) = RoomId::parse(room_id) else {
            return ActionOutcome::NotFound;
        };
        let Some(room) = crate::rooms::joined_room(client, room_id).ok() else {
            return self.missing_outcome(&parsed, txn);
        };
        let handle = match Self::action_handle(&room, txn).await {
            Ok(Some(handle)) => handle,
            Ok(None) => return self.missing_outcome(&parsed, txn),
            Err(_) => return ActionOutcome::Unknown,
        };
        self.mark(&parsed, txn, State::Cancelling);
        let txn_owned = matrix_sdk::ruma::OwnedTransactionId::from(txn);
        let outcome = crate::sendrecovery::cancel_unsent(
            &room,
            handle,
            &txn_owned,
            crate::sendrecovery::CANCEL_IN_FLIGHT_WAIT,
        )
        .await;
        self.finish_cancel(&parsed, txn, outcome)
    }

    fn finish_cancel(
        &self,
        room_id: &RoomId,
        txn: &str,
        outcome: crate::sendrecovery::CancelOutcome,
    ) -> ActionOutcome {
        match outcome {
            crate::sendrecovery::CancelOutcome::Aborted => self.remove(room_id, txn),
            crate::sendrecovery::CancelOutcome::TooLate(Some(_)) => {
                self.mark_sent(room_id, txn);
                ActionOutcome::TooLate
            }
            crate::sendrecovery::CancelOutcome::TooLate(None)
            | crate::sendrecovery::CancelOutcome::Failed => {
                self.mark(room_id, txn, State::Unknown);
                if self.missing_outcome(room_id, txn) == ActionOutcome::TooLate {
                    ActionOutcome::TooLate
                } else {
                    ActionOutcome::Unknown
                }
            }
        }
    }

    pub(crate) fn event(
        &self,
        action: &str,
        op_id: u64,
        lifecycle: u64,
        outcome: Option<&str>,
    ) -> Value {
        let snapshot = self.snapshot();
        let mut value = json!({
            "type": "outbox_update",
            "action": action,
            "op_id": op_id,
            "lifecycle": lifecycle,
            "revision": snapshot.revision,
            "health": snapshot.health.as_str(),
            "rows": snapshot.rows.iter().map(Row::json).collect::<Vec<_>>(),
        });
        if let Some(outcome) = outcome {
            value["category"] = json!(outcome);
            value["outcome"] = json!(outcome);
        }
        value
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum ActionOutcome {
    Retried,
    Removed,
    TooLate,
    NotFound,
    Unknown,
}

impl ActionOutcome {
    pub(crate) const fn retry_category(self) -> &'static str {
        match self {
            Self::Retried => "retried",
            Self::TooLate => "too_late",
            Self::NotFound => "not_found",
            _ => "unknown",
        }
    }

    pub(crate) const fn cancel_category(self) -> &'static str {
        match self {
            Self::Removed => "removed",
            Self::TooLate => "too_late",
            Self::NotFound => "not_found",
            _ => "unknown",
        }
    }
}

struct ReadResult {
    rows: BTreeMap<RowKey, Row>,
    unreachable_rooms: BTreeSet<OwnedRoomId>,
    complete: bool,
}

async fn read_rows(client: &Client) -> Option<ReadResult> {
    // The SDK's own local_echoes() hides this error and returns an empty map;
    // ask the state store directly so a failure is not reported as "empty".
    let rooms = match client.state_store().load_rooms_with_unsent_requests().await {
        Ok(rooms) => rooms,
        Err(_) => return None,
    };
    let mut rows = BTreeMap::new();
    let mut unreachable_rooms = BTreeSet::new();
    for room_id in rooms {
        let Some(room) = client.get_room(&room_id) else {
            let requests = client.state_store().load_send_queue_requests(&room_id).await.ok()?;
            for request in requests {
                use matrix_sdk_base::store::QueuedRequestKind;
                let (txn, value) = match request.kind {
                    QueuedRequestKind::Event { content, .. } => {
                        let (raw, _) = content.into_raw();
                        (request.transaction_id, serde_json::from_str(raw.json().get()).ok()?)
                    }
                    QueuedRequestKind::MediaUpload { related_to, content_type, .. } => {
                        (related_to, json!({"msgtype": "m.file", "info": {"mimetype": content_type}}))
                    }
                    _ => continue,
                };
                let mut row = row_from_value(&room_id, txn.clone(), &value);
                row.state = State::Unknown;
                row.cancelable = false;
                rows.insert((room_id.clone(), txn), row);
            }
            unreachable_rooms.insert(room_id);
            continue;
        };
        match room.send_queue().subscribe().await {
            Ok((echoes, _updates)) => {
                for echo in echoes {
                    if let Some((key, row)) = row_from_echo(&room_id, echo) {
                        rows.insert(key, row);
                    }
                }
            }
            Err(_) => return None,
        }
        // A wedged media upload stores its error on the upload request, which
        // no echo carries; surface it on the event row it related to.
        match client.state_store().load_send_queue_requests(&room_id).await {
            Ok(requests) => {
                for request in requests {
                    let Some(error) = &request.error else { continue };
                    use matrix_sdk_base::store::QueuedRequestKind;
                    let txn = match &request.kind {
                        QueuedRequestKind::MediaUpload { related_to, .. } => related_to.clone(),
                        _ => request.transaction_id.clone(),
                    };
                    if let Some(row) = rows.get_mut(&(room_id.clone(), txn)) {
                        if !row.state.terminal() {
                            row.state = State::ActionNeeded;
                            row.retryable = true;
                            row.error_category = Some(wedge_category(error));
                        }
                    }
                }
            }
            Err(_) => return None,
        }
    }
    let complete = unreachable_rooms.is_empty();
    Some(ReadResult {
        rows,
        unreachable_rooms,
        complete,
    })
}

/// A reaction has nothing to show in the outbox once it left the queue.
const REACTION_KIND: &str = "reaction";

fn row_from_echo(room_id: &RoomId, echo: LocalEcho) -> Option<(RowKey, Row)> {
    let LocalEchoContent::Event {
        serialized_event,
        send_error,
        ..
    } = echo.content
    else {
        return None;
    };
    let (raw, _event_type) = serialized_event.into_raw();
    let value: Value = serde_json::from_str(raw.json().get()).ok()?;
    let mut row = row_from_value(room_id, echo.transaction_id.clone(), &value);
    if let Some(error) = send_error {
        row.state = State::ActionNeeded;
        row.retryable = true;
        row.error_category = Some(wedge_category(&error));
    }
    let key = (room_id.to_owned(), echo.transaction_id);
    Some((key, row))
}

fn row_from_value(room_id: &RoomId, transaction_id: OwnedTransactionId, value: &Value) -> Row {
    let msgtype = value.get("msgtype").and_then(Value::as_str);
    let kind = match msgtype {
        _ if value["m.relates_to"]["rel_type"] == "m.annotation" => REACTION_KIND,
        Some("m.text" | "m.emote" | "m.notice") => "text",
        Some("m.image" | "m.file" | "m.video" | "m.audio") => "attachment",
        _ => "other",
    };
    let body = value
        .get("body")
        .and_then(Value::as_str)
        .unwrap_or_default();
    let preview = if kind == "text" {
        safe_preview(body)
    } else {
        String::new()
    };
    let attachment = (kind == "attachment").then(|| attachment_of(value));
    let uploaded = kind == "attachment" && attachment_uploaded(value);
    let thread_root = crate::timeline::thread_root_of_content(value).map(str::to_owned);
    Row {
        room_id: room_id.to_owned(),
        transaction_id,
        thread_root,
        kind,
        preview,
        attachment,
        state: if uploaded {
            State::Uploaded
        } else {
            State::Queued
        },
        progress: None,
        uploaded,
        restarted: false,
        retry_prepared: false,
        retryable: false,
        cancelable: true,
        error_category: None,
        retry_after_ms: None,
    }
}

fn update_row_content(row: &mut Row, content: &matrix_sdk::store::SerializableEventContent) {
    let (raw, _event_type) = content.clone().into_raw();
    let Ok(value) = serde_json::from_str::<Value>(raw.json().get()) else {
        return;
    };
    let refreshed = row_from_value(&row.room_id, row.transaction_id.clone(), &value);
    row.thread_root = refreshed.thread_root;
    row.kind = refreshed.kind;
    row.preview = refreshed.preview;
    row.attachment = refreshed.attachment;
    row.uploaded = refreshed.uploaded;
}

fn attachment_uploaded(value: &Value) -> bool {
    let source = value
        .get("url")
        .and_then(Value::as_str)
        .or_else(|| value.get("file")?.get("url")?.as_str());
    source.is_some_and(|url| {
        url.strip_prefix("mxc://")
            .is_some_and(|rest| !rest.starts_with("send-queue.localhost/"))
    })
}

fn attachment_of(value: &Value) -> Attachment {
    let info = value.get("info");
    let mime = info
        .and_then(|info| info.get("mimetype"))
        .and_then(Value::as_str)
        .unwrap_or_default()
        .to_owned();
    let size = info
        .and_then(|info| info.get("size"))
        .and_then(Value::as_u64)
        .unwrap_or(0);
    let name = value
        .get("filename")
        .and_then(Value::as_str)
        .or_else(|| value.get("body").and_then(Value::as_str))
        .unwrap_or_default();
    Attachment {
        mime,
        size,
        filename: display_name(name),
    }
}

fn display_name(name: &str) -> String {
    let base = name.rsplit(['/', '\\']).next().unwrap_or_default();
    safe_preview(base)
}

fn safe_preview(text: &str) -> String {
    text.chars()
        .take(PREVIEW_CAP)
        .map(|c| if c.is_control() { ' ' } else { c })
        .collect()
}

fn wedge_category(error: &QueueWedgeError) -> String {
    // Only the variant name is exposed; its payload can carry ids or server text.
    let debug = format!("{error:?}");
    let variant: String = debug
        .chars()
        .take_while(|c| c.is_ascii_alphanumeric() || *c == '_')
        .collect();
    let category = match variant.as_str() {
        "InvalidMimeType" => "unsupported_media",
        "MissingMediaContent" => "media_unavailable",
        "InsecureDevices" | "IdentityViolations" => "unverified_devices",
        "CrossVerificationRequired" => "verification_required",
        "GenericApiError" => "server_refused",
        _ => "action_needed",
    };
    category.to_owned()
}

pub(crate) enum Request {
    Snapshot(u64),
    Retry(u64, String, String),
    Cancel(u64, String, String),
}

#[derive(Default)]
pub(crate) struct Session {
    generation: u64,
    task: Option<(mpsc::Sender<Request>, tokio::task::JoinHandle<()>)>,
    stopping: Vec<tokio::task::JoinHandle<()>>,
}

impl Session {
    pub(crate) fn stop(&mut self, events: &EventQueueRef) -> u64 {
        self.generation = self.generation.wrapping_add(1);
        self.stopping.retain(|task| !task.is_finished());
        if let Some((sender, task)) = self.task.take() {
            drop(sender);
            self.stopping.push(task);
            if let Ok(mut queue) = events.lock() {
                queue.retain(|event| {
                    !event.contains(r#""type":"outbox_update""#)
                        || !serde_json::from_str::<Value>(event)
                            .is_ok_and(|value| value["type"] == "outbox_update")
                });
            }
        }
        self.generation
    }

    pub(crate) fn take_stopping_tasks(&mut self) -> Vec<tokio::task::JoinHandle<()>> {
        std::mem::take(&mut self.stopping)
    }

    pub(crate) fn request(&self, request: Request) -> Result<(), String> {
        let Some((sender, _)) = &self.task else {
            return Err("outbox session unavailable".to_owned());
        };
        sender.try_send(request).map_err(|_| "outbox request unavailable".to_owned())
    }
}

fn session_is_current(session: &std::sync::Weak<Mutex<Session>>, generation: u64) -> bool {
    session.upgrade().is_some_and(|session| {
        session.lock().is_ok_and(|state| state.generation == generation)
    })
}

async fn subscribe_room_progress(
    client: &Client,
    room_id: &RoomId,
) -> Option<broadcast::Receiver<RoomSendQueueUpdate>> {
    let room = client.get_room(room_id)?;
    room.send_queue()
        .subscribe()
        .await
        .ok()
        .map(|(_, updates)| updates)
}

async fn rooms_with_unsent_progress(client: &Client) -> Vec<RoomProgressListener> {
    let Ok(rooms) = client.state_store().load_rooms_with_unsent_requests().await else {
        return Vec::new();
    };
    let mut listeners = Vec::new();
    for room_id in rooms {
        if let Some(updates) = subscribe_room_progress(client, &room_id).await {
            listeners.push((room_id, updates));
        }
    }
    listeners
}

/// The global broadcast omits `MediaUpload`, so each room's own channel is
/// forwarded here for progress only; terminal updates still come from the
/// global subscription.
fn spawn_room_progress(
    tasks: &mut tokio::task::JoinSet<()>,
    room_id: OwnedRoomId,
    mut updates: broadcast::Receiver<RoomSendQueueUpdate>,
    outbox: Arc<Outbox>,
    events: EventQueueRef,
    timelines: Arc<TimelineRegistry>,
    session: std::sync::Weak<Mutex<Session>>,
    lifecycle: u64,
    generation: u64,
) {
    tasks.spawn(async move {
        loop {
            if !session_is_current(&session, generation)
                || !timelines.lifecycle_current(lifecycle)
            {
                return;
            }
            match updates.recv().await {
                Ok(update @ RoomSendQueueUpdate::MediaUpload { .. }) => {
                    let update = SendQueueUpdate {
                        room_id: room_id.clone(),
                        update,
                    };
                    if outbox.apply_if_current(&update, lifecycle, &timelines) {
                        crate::enqueue(&events, outbox.event("update", 0, lifecycle, None));
                    }
                }
                Ok(_) => {}
                Err(RecvError::Lagged(_)) => {}
                Err(RecvError::Closed) => return,
            }
        }
    });
}

async fn initial_projection<F, Fut>(
    outbox: &Outbox,
    client: &Client,
    updates: &mut broadcast::Receiver<SendQueueUpdate>,
    after_listeners: F,
) -> Vec<RoomProgressListener>
where
    F: FnOnce() -> Fut,
    Fut: std::future::Future<Output = ()>,
{
    let mut listeners = rooms_with_unsent_progress(client).await;
    after_listeners().await;
    outbox.reconcile(client, updates).await;
    let listening = listeners.iter().map(|(room, _)| room.clone()).collect();
    listeners.extend(missing_room_progress(outbox, client, &listening).await);
    listeners
}

async fn missing_room_progress(
    outbox: &Outbox,
    client: &Client,
    listening: &BTreeSet<OwnedRoomId>,
) -> Vec<RoomProgressListener> {
    let rooms: BTreeSet<_> = outbox
        .snapshot()
        .rows
        .into_iter()
        .filter(|row| !row.state.terminal())
        .map(|row| row.room_id)
        .collect();
    let mut listeners = Vec::new();
    for room_id in rooms.difference(listening) {
        if let Some(updates) = subscribe_room_progress(client, room_id).await {
            listeners.push((room_id.clone(), updates));
        }
    }
    listeners
}

pub(crate) fn start(
    session: Arc<Mutex<Session>>,
    generation: u64,
    client: Client,
    events: EventQueueRef,
    timelines: Arc<TimelineRegistry>,
) {
    let Ok(mut state) = session.lock() else { return };
    if state.generation != generation || state.task.is_some() {
        return;
    }
    let lifecycle = timelines.lifecycle();
    let (sender, mut requests) = mpsc::channel(64);
    let current = Arc::downgrade(&session);
    let task = tokio::spawn(async move {
        let outbox = Arc::new(Outbox::new());
        let mut updates = client.send_queue().subscribe();
        let is_current = || {
            session_is_current(&current, generation) && timelines.lifecycle_current(lifecycle)
        };
        let publish = |action, op_id, outcome| {
            if !session_is_current(&current, generation)
                || !timelines.lifecycle_current(lifecycle)
            {
                return false;
            }
            crate::enqueue(&events, outbox.event(action, op_id, lifecycle, outcome));
            true
        };
        let notice = |room_id: &RoomId| {
            crate::enqueue(
                &events,
                crate::wedgedsends::reaction_notice(room_id.as_str(), lifecycle),
            );
        };
        // Left behind by an earlier run, which reported no error to this one.
        let dropped = crate::wedgedsends::drop_refused_reactions(&client).await;
        let listeners =
            initial_projection(&outbox, &client, &mut updates, || async {}).await;
        if !is_current() {
            return;
        }
        if let Some((room_id, _)) = dropped
            .iter()
            .find(|(_, refused)| *refused == crate::wedgedsends::RefusedReaction::Rejected)
        {
            notice(room_id);
        }
        if !is_current() || !publish("snapshot", 0, None) {
            return;
        }
        let mut progress_tasks = tokio::task::JoinSet::new();
        let mut listening = BTreeSet::new();
        for (room_id, listener) in listeners {
            listening.insert(room_id.clone());
            spawn_room_progress(
                &mut progress_tasks,
                room_id,
                listener,
                Arc::clone(&outbox),
                Arc::clone(&events),
                Arc::clone(&timelines),
                current.clone(),
                lifecycle,
                generation,
            );
        }
        loop {
            tokio::select! {
                request = requests.recv() => {
                    let Some(request) = request else { return };
                    if !is_current() {
                        return;
                    }
                    if outbox.drain_buffered(&mut updates) {
                        outbox.reconcile(&client, &mut updates).await;
                    }
                    if !is_current() {
                        return;
                    }
                    let (action, op_id, category) = match request {
                        Request::Snapshot(op_id) => ("snapshot", op_id, None),
                        Request::Retry(op_id, room, txn) => {
                            let outcome = outbox.retry(&client, &room, &txn).await;
                            ("retry", op_id, Some(outcome.retry_category()))
                        }
                        Request::Cancel(op_id, room, txn) => {
                            let mut outcome = outbox.cancel(&client, &room, &txn).await;
                            if outcome == ActionOutcome::Unknown {
                                if outbox.drain_buffered(&mut updates) {
                                    outbox.reconcile(&client, &mut updates).await;
                                }
                                if let Ok(room) = RoomId::parse(&room) {
                                    if outbox.missing_outcome(&room, &txn)
                                        == ActionOutcome::TooLate
                                    {
                                        outcome = ActionOutcome::TooLate;
                                    }
                                }
                            }
                            ("cancel", op_id, Some(outcome.cancel_category()))
                        }
                    };
                    outbox.reconcile(&client, &mut updates).await;
                    if !publish(action, op_id, category) {
                        return;
                    }
                }
                received = updates.recv() => {
                    match received {
                        Ok(update) => {
                            if is_current() && outbox.rejects_reaction(&update) {
                                notice(&update.room_id);
                            }
                            if let Some(event) = Outbox::stopped_event(&update) {
                                crate::enqueue(&events, event);
                            }
                            if !outbox.apply_if_current(&update, lifecycle, &timelines) {
                                continue;
                            }
                            if matches!(&update.update, RoomSendQueueUpdate::NewLocalEvent(_))
                                && !listening.contains(&update.room_id)
                            {
                                if let Some(listener) =
                                    subscribe_room_progress(&client, &update.room_id).await
                                {
                                    if !is_current() {
                                        return;
                                    }
                                    listening.insert(update.room_id.clone());
                                    spawn_room_progress(
                                        &mut progress_tasks,
                                        update.room_id.clone(),
                                        listener,
                                        Arc::clone(&outbox),
                                        Arc::clone(&events),
                                        Arc::clone(&timelines),
                                        current.clone(),
                                        lifecycle,
                                        generation,
                                    );
                                }
                            }
                        }
                        Err(RecvError::Lagged(_)) => {
                            outbox.reconcile(&client, &mut updates).await;
                            let listeners =
                                missing_room_progress(&outbox, &client, &listening).await;
                            for (room_id, listener) in listeners {
                                listening.insert(room_id.clone());
                                spawn_room_progress(
                                    &mut progress_tasks,
                                    room_id,
                                    listener,
                                    Arc::clone(&outbox),
                                    Arc::clone(&events),
                                    Arc::clone(&timelines),
                                    current.clone(),
                                    lifecycle,
                                    generation,
                                );
                            }
                        }
                        Err(RecvError::Closed) => return,
                    }
                    if !publish("update", 0, None) {
                        return;
                    }
                }
            }
        }
    });
    state.task = Some((sender, task));
}

#[cfg(test)]
mod tests {
    use super::*;
    use matrix_sdk::ruma::{
        event_id,
        events::room::message::{
            FileInfo, FileMessageEventContent, MessageType, RoomMessageEventContent,
        },
        mxc_uri, room_id, UInt,
    };
    use matrix_sdk::test_utils::mocks::MatrixMockServer;

    async fn joined(server: &MatrixMockServer, rid: &RoomId) -> (Client, Room) {
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, rid).await;
        server.mock_room_state_encryption().plain().mount().await;
        (client, room)
    }

    async fn queue_text(room: &Room, body: &str) -> OwnedTransactionId {
        let queue = room.send_queue();
        queue.set_enabled(false);
        queue
            .send(RoomMessageEventContent::text_plain(body).into())
            .await
            .unwrap();
        let echoes = queue.subscribe().await.unwrap().0;
        echoes.last().expect("a queued echo").transaction_id.clone()
    }

    fn update(room_id: &RoomId, update: RoomSendQueueUpdate) -> SendQueueUpdate {
        SendQueueUpdate {
            room_id: room_id.to_owned(),
            update,
        }
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn an_item_in_a_room_with_no_open_timeline_is_listed() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-list:localhost");
        let (client, room) = joined(&server, rid).await;
        let txn = queue_text(&room, "hello").await;

        let outbox = Outbox::new();
        let snapshot = outbox.refresh(&client).await;

        assert_eq!(snapshot.health, Health::Healthy);
        assert_eq!(snapshot.rows.len(), 1);
        let row = &snapshot.rows[0];
        assert_eq!(row.room_id, *rid);
        assert_eq!(row.transaction_id, txn);
        assert_eq!(row.kind, "text");
        assert_eq!(row.preview, "hello");
        assert_eq!(row.state, State::Queued);
        assert!(!row.retryable);
        assert!(row.cancelable);
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn an_update_that_lands_after_the_snapshot_read_is_reconciled() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-gap:localhost");
        let (client, room) = joined(&server, rid).await;
        let outbox = Outbox::new();

        let snapshot = outbox
            .refresh_with(&client, || async {
                queue_text(&room, "late").await;
            })
            .await;

        assert_eq!(
            snapshot.rows.len(),
            1,
            "an update emitted after the snapshot read was dropped"
        );
        assert_eq!(snapshot.rows[0].preview, "late");
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn startup_subscribes_to_a_room_enqueued_during_inventory() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-startup-progress:localhost");
        let (client, room) = joined(&server, rid).await;
        let outbox = Outbox::new();
        let mut updates = client.send_queue().subscribe();
        let listeners = initial_projection(&outbox, &client, &mut updates, || async {
            queue_text(&room, "queued during inventory").await;
        }).await;
        assert_eq!(outbox.snapshot().rows.len(), 1);
        assert_eq!(listeners.len(), 1);
        assert_eq!(listeners[0].0, rid.to_owned());
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_broadcast_lag_requests_a_fresh_snapshot() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-lag:localhost");
        let (client, room) = joined(&server, rid).await;
        let outbox = Outbox::new();
        assert!(outbox.refresh(&client).await.rows.is_empty());

        let mut source = client.send_queue().subscribe();
        let (overflow, mut updates) = broadcast::channel(1);
        let txn = queue_text(&room, "missed").await;
        overflow.send(source.recv().await.unwrap()).unwrap();
        queue_text(&room, "last").await;
        overflow.send(source.recv().await.unwrap()).unwrap();

        assert!(outbox.drain_buffered(&mut updates));
        outbox.reconcile(&client, &mut updates).await;
        let snapshot = outbox.snapshot();

        assert_eq!(snapshot.health, Health::Healthy);
        assert_eq!(snapshot.rows.len(), 2);
        assert!(snapshot.rows.iter().any(|row| row.transaction_id == txn));
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_failed_storage_read_keeps_the_rows_and_reports_unavailable() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-store:localhost");
        let (client, room) = joined(&server, rid).await;
        queue_text(&room, "kept").await;

        let outbox = Outbox::new();
        let healthy = outbox.refresh(&client).await;
        assert_eq!(healthy.health, Health::Healthy);
        assert_eq!(healthy.rows.len(), 1);

        let failed = outbox.note_storage_failure();
        assert_eq!(failed.health, Health::Unavailable);
        assert_eq!(failed.rows.len(), 1, "a failed read reported zero pending");
        assert_eq!(failed.rows[0].preview, "kept");
        assert!(failed.revision > healthy.revision);
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_room_without_a_joined_room_object_is_still_listed() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-left:localhost");
        let (client, room) = joined(&server, rid).await;
        let txn = queue_text(&room, "stranded").await;
        crate::membership_lost::retire_locally(&room, crate::membership_lost::Loss::Left).await;
        assert_eq!(
            client.get_room(rid).unwrap().state(),
            matrix_sdk::RoomState::Left
        );

        let outbox = Outbox::new();
        let snapshot = outbox.refresh(&client).await;
        assert_eq!(
            snapshot.rows.len(),
            1,
            "a left room's request was not listed"
        );
        assert_eq!(snapshot.rows[0].transaction_id, txn);
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_callback_from_an_old_lifecycle_is_dropped() {
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let timelines = TimelineRegistry::new(events);
        let lifecycle = timelines.lifecycle();
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-old:localhost");
        let (client, room) = joined(&server, rid).await;
        let txn = queue_text(&room, "old").await;
        let outbox = Outbox::new();
        outbox.refresh(&client).await;

        timelines.advance_lifecycle();
        let cancellation = update(
            rid,
            RoomSendQueueUpdate::CancelledLocalEvent {
                transaction_id: txn.clone(),
            },
        );
        assert!(!outbox.apply_if_current(&cancellation, lifecycle, &timelines));
        assert_eq!(outbox.snapshot().rows[0].state, State::Queued);

        assert!(outbox.apply_if_current(&cancellation, timelines.lifecycle(), &timelines));
        assert_eq!(outbox.snapshot().rows[0].state, State::Unknown);
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_duplicate_terminal_event_yields_one_terminal_row() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-dup:localhost");
        let (client, room) = joined(&server, rid).await;
        let txn = queue_text(&room, "once").await;
        let outbox = Outbox::new();
        outbox.refresh(&client).await;

        let sent = update(
            rid,
            RoomSendQueueUpdate::SentEvent {
                transaction_id: txn.clone(),
                event_id: event_id!("$sent").to_owned(),
            },
        );
        assert!(outbox.apply(&sent));
        assert!(outbox.apply(&sent));

        let snapshot = outbox.snapshot();
        assert_eq!(snapshot.rows.len(), 1);
        assert_eq!(snapshot.rows[0].state, State::Sent);
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_refused_reaction_leaves_the_outbox_without_an_unknown_row() {
        use matrix_sdk::ruma::events::{reaction::ReactionEventContent, relation::Annotation};
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-reaction:localhost");
        let (client, room) = joined(&server, rid).await;
        server
            .mock_room_send()
            .respond_with_code_and_json(
                403,
                serde_json::json!({ "errcode": "M_FORBIDDEN", "error": "no" }),
            )
            .mount()
            .await;
        let mut updates = client.send_queue().subscribe();
        let outbox = Outbox::new();
        let reaction = ReactionEventContent::new(Annotation::new(
            event_id!("$target").to_owned(),
            "+".to_owned(),
        ));
        room.send_queue().send(reaction.into()).await.unwrap();
        loop {
            let update = tokio::time::timeout(Duration::from_secs(15), updates.recv())
                .await
                .expect("the reaction was not refused")
                .unwrap();
            let rejected = outbox.rejects_reaction(&update);
            outbox.apply(&update);
            if matches!(update.update, RoomSendQueueUpdate::SendError { .. }) {
                assert_eq!(
                    Outbox::stopped_event(&update),
                    Some(json!({
                        "type": "send_queue_stopped", "refused": true, "category": "M_FORBIDDEN"
                    }))
                );
                assert!(rejected, "the refusal would pass without a notice");
                break;
            }
            assert!(!rejected);
        }
        assert_eq!(outbox.snapshot().rows[0].kind, "reaction");

        assert_eq!(crate::wedgedsends::drop_refused_reactions(&client).await.len(), 1);
        assert!(!outbox.drain_buffered(&mut updates));
        assert!(outbox.snapshot().rows.is_empty(), "a dropped reaction left a row behind");
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn retry_keeps_the_transaction_id() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-retry:localhost");
        let (client, room) = joined(&server, rid).await;
        let queue = room.send_queue();
        queue.set_enabled(false);
        server
            .mock_room_send()
            .error_too_large()
            .up_to_n_times(1)
            .mount()
            .await;
        server
            .mock_room_send()
            .ok(event_id!("$retried"))
            .mount()
            .await;
        let (_, mut updates) = queue.subscribe().await.unwrap();
        let handle = queue
            .send(RoomMessageEventContent::text_plain("retry me").into())
            .await
            .unwrap();
        queue.set_enabled(true);

        let txn = loop {
            match tokio::time::timeout(Duration::from_secs(15), updates.recv()).await {
                Ok(Ok(RoomSendQueueUpdate::SendError {
                    transaction_id,
                    is_recoverable: false,
                    ..
                })) => break transaction_id,
                Ok(Ok(_)) | Ok(Err(RecvError::Lagged(_))) => continue,
                _ => panic!("the request was not wedged"),
            }
        };
        drop(handle);

        let outbox = Outbox::new();
        let wedged = outbox.refresh(&client).await;
        assert_eq!(wedged.rows[0].state, State::ActionNeeded);
        assert!(wedged.rows[0].retryable);

        let outcome = outbox.retry(&client, rid.as_str(), txn.as_str()).await;
        assert_eq!(outcome, ActionOutcome::Retried);

        let sent = loop {
            match tokio::time::timeout(Duration::from_secs(15), updates.recv()).await {
                Ok(Ok(RoomSendQueueUpdate::SentEvent { transaction_id, .. })) => {
                    break transaction_id;
                }
                Ok(Ok(_)) | Ok(Err(RecvError::Lagged(_))) => continue,
                _ => panic!("the retried request was not sent"),
            }
        };
        assert_eq!(sent, txn, "the retry used a new transaction id");
        let paths = server
            .server()
            .received_requests()
            .await
            .unwrap_or_default()
            .into_iter()
            .map(|request| request.url.path().to_owned())
            .filter(|path| path.contains("/send/"))
            .collect::<Vec<_>>();
        assert_eq!(paths.len(), 2, "the request was sent {} times", paths.len());
        assert!(paths.iter().all(|path| path.contains(txn.as_str())));
        server.server().verify().await;
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn cancel_after_send_is_too_late() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-late:localhost");
        let (client, room) = joined(&server, rid).await;
        let queue = room.send_queue();
        queue.set_enabled(false);
        server.mock_room_send().ok(event_id!("$gone")).mount().await;
        server
            .mock_room_redact()
            .ok(event_id!("$redaction"))
            .expect(0)
            .mount()
            .await;
        let (_, mut updates) = queue.subscribe().await.unwrap();
        queue
            .send(RoomMessageEventContent::text_plain("late").into())
            .await
            .unwrap();
        let outbox = Outbox::new();
        outbox.refresh(&client).await;
        queue.set_enabled(true);

        let txn = loop {
            match tokio::time::timeout(Duration::from_secs(15), updates.recv()).await {
                Ok(Ok(RoomSendQueueUpdate::SentEvent { transaction_id, .. })) => {
                    break transaction_id;
                }
                Ok(Ok(_)) | Ok(Err(RecvError::Lagged(_))) => continue,
                _ => panic!("the request was not sent"),
            }
        };
        outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::SentEvent {
                transaction_id: txn.clone(),
                event_id: event_id!("$gone").to_owned(),
            },
        ));

        let outcome = outbox
            .cancel(&client, rid.as_str(), txn.as_str())
            .await;
        assert_eq!(outcome, ActionOutcome::TooLate);
        assert_eq!(outbox.snapshot().rows[0].state, State::Sent);
        server.server().verify().await;
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn cancel_before_send_removes_the_item() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-cancel:localhost");
        let (client, room) = joined(&server, rid).await;
        let txn = queue_text(&room, "stop").await;
        let outbox = Outbox::new();
        outbox.refresh(&client).await;
        let stale_read = read_rows(&client).await;
        let stale_echo = room.send_queue().subscribe().await.unwrap().0.remove(0);

        let outcome = outbox
            .cancel(&client, rid.as_str(), txn.as_str())
            .await;
        assert_eq!(outcome, ActionOutcome::Removed);
        assert!(outbox.snapshot().rows.is_empty());
        assert!(room.send_queue().subscribe().await.unwrap().0.is_empty());
        outbox.apply_read(stale_read);
        assert!(!outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::NewLocalEvent(stale_echo),
        )));
        assert!(outbox.snapshot().rows.is_empty());
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn cancelling_an_in_flight_send_never_queues_a_redaction() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-in-flight:localhost");
        let (client, room) = joined(&server, rid).await;
        server
            .mock_room_send()
            .with_delay(Duration::from_secs(2)).ok(event_id!("$sent"))
            .mount()
            .await;
        server.mock_room_redact().ok(event_id!("$redaction")).expect(0).mount().await;
        let txn = queue_text(&room, "in flight").await;
        let outbox = Outbox::new();
        outbox.refresh(&client).await;
        let queue = room.send_queue();
        let (_, mut updates) = queue.subscribe().await.unwrap();
        queue.set_enabled(true);
        tokio::time::timeout(Duration::from_secs(10), async {
            loop {
                if server.server().received_requests().await.unwrap().iter()
                    .any(|request| request.url.path().ends_with(txn.as_str()))
                {
                    break;
                }
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        }).await.expect("send was not dispatched");

        assert_eq!(outbox.cancel(&client, rid.as_str(), txn.as_str()).await, ActionOutcome::Unknown);
        let rows = outbox.snapshot().rows;
        assert_eq!(rows.len(), 1);
        assert_eq!(rows[0].state, State::Unknown);
        assert!(client.state_store().load_dependent_queued_requests(rid).await.unwrap().is_empty());
        let deadline = tokio::time::Instant::now() + Duration::from_secs(10);
        loop {
            match tokio::time::timeout_at(deadline, updates.recv()).await {
                Ok(Ok(RoomSendQueueUpdate::CancelledLocalEvent { transaction_id }))
                    if transaction_id == txn =>
                {
                    break;
                }
                Ok(Ok(RoomSendQueueUpdate::SentEvent { .. })) => {
                    panic!("a cancelled in-flight send was reported sent")
                }
                Ok(Ok(_)) => continue,
                _ => panic!("no cancellation update arrived"),
            }
        }
        server.server().verify().await;
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn preview_and_attachment_summary_are_safe() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-preview:localhost");
        let (client, room) = joined(&server, rid).await;
        let queue = room.send_queue();
        queue.set_enabled(false);
        let long = "x".repeat(PREVIEW_CAP * 3);
        queue
            .send(RoomMessageEventContent::text_plain(long.as_str()).into())
            .await
            .unwrap();

        let mut file = FileMessageEventContent::plain(
            "report.pdf".to_owned(),
            mxc_uri!("mxc://example/report").to_owned(),
        );
        file.filename = Some("../hidden/report.pdf".to_owned());
        let mut info = FileInfo::new();
        info.mimetype = Some("application/pdf".to_owned());
        info.size = Some(UInt::from(4096u32));
        file.info = Some(Box::new(info));
        queue
            .send(RoomMessageEventContent::new(MessageType::File(file)).into())
            .await
            .unwrap();

        let outbox = Outbox::new();
        let snapshot = outbox.refresh(&client).await;
        let text = snapshot.rows.iter().find(|row| row.kind == "text").unwrap();
        assert_eq!(text.preview.chars().count(), PREVIEW_CAP);
        let attachment = snapshot
            .rows
            .iter()
            .find(|row| row.kind == "attachment")
            .unwrap();
        assert!(
            attachment.preview.is_empty(),
            "an attachment leaked a filename into preview"
        );
        let summary = attachment.attachment.as_ref().unwrap();
        assert_eq!(summary.mime, "application/pdf");
        assert_eq!(summary.size, 4096);
        assert_eq!(summary.filename, "report.pdf");
        assert!(!attachment.json().to_string().contains("hidden"));
    }

    fn media_progress(current: u64, total: u64) -> RoomSendQueueUpdate {
        media_progress_for("txn-media", current, total)
    }

    fn media_progress_for(txn: &str, current: u64, total: u64) -> RoomSendQueueUpdate {
        RoomSendQueueUpdate::MediaUpload {
            related_to: OwnedTransactionId::from(txn),
            file: None,
            index: 0,
            progress: matrix_sdk::send_queue::AbstractProgress {
                current: usize::try_from(current).unwrap(),
                total: usize::try_from(total).unwrap(),
            },
        }
    }

    fn json_state(row: &Row) -> String {
        row.json()["state"].as_str().unwrap_or_default().to_owned()
    }

    fn json_restarted(row: &Row) -> bool {
        row.json()["progress_restarted"].as_bool() == Some(true)
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn refresh_keeps_upload_retry_phase_and_progress() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-refresh-progress:localhost");
        let (client, room) = joined(&server, rid).await;
        let queue = room.send_queue();
        queue.set_enabled(false);
        let file = FileMessageEventContent::plain(
            "note.txt".to_owned(),
            mxc_uri!("mxc://send-queue.localhost/upload").to_owned(),
        );
        queue
            .send(RoomMessageEventContent::new(MessageType::File(file)).into())
            .await
            .unwrap();
        let echo = queue.subscribe().await.unwrap().0.remove(0);
        let txn = echo.transaction_id.clone();
        let outbox = Outbox::new();
        assert_eq!(outbox.refresh(&client).await.rows[0].state, State::Queued);

        outbox.mark(rid, txn.as_str(), State::Queued);
        let row = outbox.refresh(&client).await.rows.remove(0);
        assert_eq!(row.state, State::Queued);
        assert!(row.restarted);
        assert!(row.progress.is_none());

        assert!(outbox.apply(&update(
            rid,
            media_progress_for(txn.as_str(), 5, 100),
        )));
        let row = outbox.refresh(&client).await.rows.remove(0);
        assert_eq!(row.state, State::Sending);
        assert_eq!(row.progress, Some((5, 100)));
        assert!(row.restarted);
        assert!(row.cancelable);
        assert!(!outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::RetryEvent {
                transaction_id: txn,
            },
        )));
        assert!(!outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::NewLocalEvent(echo),
        )));
        assert_eq!(outbox.snapshot().rows[0].progress, Some((5, 100)));
    }

    fn inventory_row(row: Row) -> Option<ReadResult> {
        let key = (row.room_id.clone(), row.transaction_id.clone());
        Some(ReadResult {
            rows: BTreeMap::from([(key, row)]),
            unreachable_rooms: BTreeSet::new(),
            complete: true,
        })
    }

    #[test]
    fn recoverable_upload_error_survives_inventory_until_progress_resumes() {
        let rid = room_id!("!outbox-refresh-retry-error:localhost");
        let txn = "txn-media";
        let outbox = Outbox::new();
        outbox.seed_attachment(rid, txn);
        let queued = outbox.snapshot().rows.remove(0);
        assert!(outbox.apply(&update(rid, media_progress(20, 100))));
        assert!(outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::SendError {
                transaction_id: OwnedTransactionId::from(txn),
                error: Arc::new(matrix_sdk::Error::ConcurrentRequestFailed),
                is_recoverable: true,
            },
        )));
        outbox.apply_read(inventory_row(queued));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(row.state, State::WaitingRetry);
        assert!(row.retryable);
        assert_eq!(row.error_category.as_deref(), Some("network"));

        assert!(outbox.apply(&update(rid, media_progress(3, 100))));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(row.state, State::Sending);
        assert!(row.restarted);
        assert!(!row.retryable);
        assert!(row.error_category.is_none());
    }

    #[test]
    fn stored_failure_and_upload_completion_take_precedence_over_progress() {
        let rid = room_id!("!outbox-refresh-uploaded:localhost");
        let txn = "txn-media";
        let outbox = Outbox::new();
        outbox.seed_attachment(rid, txn);
        let queued = outbox.snapshot().rows.remove(0);
        assert!(outbox.apply(&update(rid, media_progress(50, 100))));

        let mut failed = queued.clone();
        failed.state = State::ActionNeeded;
        failed.retryable = true;
        failed.error_category = Some("server_refused".to_owned());
        outbox.apply_read(inventory_row(failed));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(row.state, State::ActionNeeded);
        assert!(row.retryable);
        assert_eq!(row.error_category.as_deref(), Some("server_refused"));
        assert!(row.progress.is_none());
        assert!(!outbox.apply(&update(rid, media_progress(55, 100))));
        outbox.apply_read(inventory_row(queued.clone()));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(row.state, State::ActionNeeded);
        assert!(row.retryable);
        assert_eq!(row.error_category.as_deref(), Some("server_refused"));

        outbox.mark(rid, txn, State::Queued);
        assert!(outbox.apply(&update(rid, media_progress(60, 100))));
        let uploaded = row_from_value(
            rid,
            OwnedTransactionId::from(txn),
            &json!({
                "msgtype": "m.file",
                "body": "note.txt",
                "url": "mxc://example.org/uploaded",
            }),
        );
        outbox.apply_read(inventory_row(uploaded));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(row.state, State::Uploaded);
        assert!(!row.restarted);
        assert!(row.progress.is_none());
        assert!(row.cancelable);

        outbox.apply_read(inventory_row(queued));
        assert_eq!(outbox.snapshot().rows[0].state, State::Uploaded);
        assert!(!outbox.apply(&update(rid, media_progress(1, 100))));
    }

    #[test]
    fn cancellation_notification_and_inventory_do_not_settle_in_flight_cancel() {
        let rid = room_id!("!outbox-cancel-in-flight:localhost");
        let txn = "txn-media";
        let outbox = Outbox::new();
        outbox.seed_attachment(rid, txn);
        let queued = outbox.snapshot().rows.remove(0);
        outbox.mark(rid, txn, State::Cancelling);
        let cancelled = update(
            rid,
            RoomSendQueueUpdate::CancelledLocalEvent {
                transaction_id: OwnedTransactionId::from(txn),
            },
        );
        assert!(!outbox.apply(&cancelled));
        outbox.apply_read(inventory_row(queued.clone()));
        assert_eq!(outbox.snapshot().rows[0].state, State::Cancelling);
        outbox.apply_read(Some(ReadResult {
            rows: BTreeMap::new(),
            unreachable_rooms: BTreeSet::new(),
            complete: true,
        }));
        assert_eq!(outbox.snapshot().rows[0].state, State::Cancelling);
        assert!(!outbox.apply(&update(rid, media_progress(100, 100))));

        assert_eq!(
            outbox.finish_cancel(
                rid,
                txn,
                crate::sendrecovery::CancelOutcome::TooLate(Some(
                    event_id!("$accepted").to_owned(),
                )),
            ),
            ActionOutcome::TooLate
        );
        assert!(!outbox.apply(&cancelled));
        outbox.apply_read(inventory_row(queued));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(row.state, State::Sent);
        assert!(!row.cancelable);
    }

    #[test]
    fn known_server_acceptance_is_not_erased_by_an_uncertain_cancel_result() {
        let rid = room_id!("!outbox-cancel-accepted:localhost");
        let txn = "txn-media";
        let outbox = Outbox::new();
        outbox.seed_attachment(rid, txn);
        outbox.mark(rid, txn, State::Cancelling);
        assert!(outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::SentEvent {
                transaction_id: OwnedTransactionId::from(txn),
                event_id: event_id!("$accepted").to_owned(),
            },
        )));
        assert_eq!(
            outbox.finish_cancel(rid, txn, crate::sendrecovery::CancelOutcome::TooLate(None)),
            ActionOutcome::TooLate
        );
        assert_eq!(outbox.snapshot().rows[0].state, State::Sent);
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn progress_restarts_from_zero_after_a_retry() {
        let rid = room_id!("!outbox-progress:localhost");
        let txn = "txn-media";
        let outbox = Outbox::new();
        outbox.seed_attachment(&rid, txn);

        assert!(outbox.apply(&update(rid, media_progress(40, 100))));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(json_state(&row), "sending");
        assert_eq!(row.progress, Some((40, 100)));
        assert!(!json_restarted(&row));

        assert!(outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::RetryEvent {
                transaction_id: OwnedTransactionId::from(txn),
            },
        )));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(json_state(&row), "queued");
        assert_eq!(row.progress, None, "stale progress survived the retry");
        assert!(
            json_restarted(&row),
            "a retry did not say the upload restarts"
        );

        assert!(outbox.apply(&update(rid, media_progress(5, 100))));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(json_state(&row), "sending");
        assert_eq!(row.progress, Some((5, 100)));
        assert!(json_restarted(&row));
        assert!(outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::SendError {
                transaction_id: OwnedTransactionId::from(txn),
                error: Arc::new(matrix_sdk::Error::ConcurrentRequestFailed),
                is_recoverable: false,
            },
        )));
        assert!(outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::RetryEvent {
                transaction_id: OwnedTransactionId::from(txn),
            },
        )));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(row.state, State::Queued);
        assert!(row.progress.is_none());
        assert!(row.restarted);
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn a_backwards_progress_update_is_marked_as_a_restart() {
        let rid = room_id!("!outbox-restart:localhost");
        let txn = "txn-media";
        let outbox = Outbox::new();
        outbox.seed_attachment(&rid, txn);

        assert!(outbox.apply(&update(rid, media_progress(70, 100))));
        assert!(!json_restarted(&outbox.snapshot().rows[0]));
        assert!(outbox.apply(&update(rid, media_progress(10, 100))));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(row.progress, Some((10, 100)));
        assert!(
            json_restarted(&row),
            "the attempt reset but was presented as continuous"
        );
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn an_uploaded_attachment_waits_for_acceptance() {
        use matrix_sdk::store::SerializableEventContent;

        let rid = room_id!("!outbox-uploaded:localhost");
        let txn = "txn-media";
        let outbox = Outbox::new();
        outbox.seed_attachment(&rid, txn);
        let key = OwnedTransactionId::from(txn);

        let content =
            RoomMessageEventContent::new(MessageType::File(FileMessageEventContent::plain(
                "note.txt".to_owned(),
                mxc_uri!("mxc://example.org/uploaded").to_owned(),
            )));
        let event: matrix_sdk::ruma::events::AnyMessageLikeEventContent = content.into();
        let new_content = SerializableEventContent::new(&event).unwrap();
        assert!(outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::ReplacedLocalEvent {
                transaction_id: key.clone(),
                new_content,
            },
        )));

        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(json_state(&row), "uploaded");
        assert!(row.cancelable);
        assert!(!row.retryable);
        assert!(!matches!(json_state(&row).as_str(), "sent" | "unknown"));
        assert_eq!(row.progress, None);

        let from_store = row_from_value(
            rid,
            key.clone(),
            &json!({
                "msgtype": "m.file",
                "body": "note.txt",
                "url": "mxc://example.org/uploaded",
                "info": { "mimetype": "text/plain", "size": 8 },
            }),
        );
        assert_eq!(
            json_state(&from_store),
            "uploaded",
            "a stored uploaded attachment was shown as queued again"
        );

        assert!(outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::SentEvent {
                transaction_id: key,
                event_id: event_id!("$uploaded-sent").to_owned(),
            },
        )));
        assert_eq!(json_state(&outbox.snapshot().rows[0]), "sent");
    }

    #[test]
    fn retrying_an_uploaded_attachment_does_not_restart_the_upload() {
        let rid = room_id!("!outbox-uploaded-retry:localhost");
        let txn = OwnedTransactionId::from("txn-media");
        let outbox = Outbox::new();
        let row = row_from_value(rid, txn.clone(), &json!({
            "msgtype": "m.file",
            "body": "note.txt",
            "url": "mxc://example.org/uploaded",
        }));
        outbox.lock().rows.insert((rid.to_owned(), txn.clone()), row);
        outbox.mark(rid, txn.as_str(), State::Queued);
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(row.state, State::Uploaded);
        assert!(!row.restarted);
        assert!(row.cancelable);
        assert!(!outbox.apply(&update(rid, media_progress(1, 100))));
    }

    #[test]
    fn a_cancel_without_acceptance_evidence_is_unknown() {
        let rid = room_id!("!outbox-cancel-unknown:localhost");
        let outbox = Outbox::new();
        outbox.seed_attachment(rid, "txn-media");
        outbox.mark(rid, "txn-media", State::Cancelling);
        let outcome = outbox.finish_cancel(
            rid, "txn-media", crate::sendrecovery::CancelOutcome::TooLate(None));
        assert_eq!(outcome, ActionOutcome::Unknown);
        assert_eq!(outcome.cancel_category(), "unknown");
        assert_eq!(outbox.snapshot().rows[0].state, State::Unknown);
        assert!(!outbox.apply(&update(rid, media_progress(100, 100))));
        assert_eq!(outbox.snapshot().rows[0].state, State::Unknown);
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn late_progress_and_sent_callbacks_do_not_resurrect_a_cancel() {
        let rid = room_id!("!outbox-cancel-late:localhost");
        let txn = "txn-media";
        let outbox = Outbox::new();
        outbox.seed_attachment(&rid, txn);
        outbox.mark(rid, txn, State::Cancelling);

        assert!(!outbox.apply(&update(rid, media_progress(60, 100))));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(json_state(&row), "cancelling");
        assert_eq!(row.progress, None);

        assert!(!outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::CancelledLocalEvent {
                transaction_id: OwnedTransactionId::from(txn),
            },
        )));
        assert_eq!(outbox.snapshot().rows[0].state, State::Cancelling);
        assert_eq!(
            outbox.finish_cancel(rid, txn, crate::sendrecovery::CancelOutcome::Aborted),
            ActionOutcome::Removed
        );
        assert!(outbox.snapshot().rows.is_empty());

        assert!(!outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::SentEvent {
                transaction_id: OwnedTransactionId::from(txn),
                event_id: event_id!("$late-sent").to_owned(),
            },
        )));
        assert!(
            outbox.snapshot().rows.is_empty(),
            "a late sent callback re-added a cancelled row"
        );
    }

    fn rate_limited_send_error(ms: u64) -> matrix_sdk::Error {
        use matrix_sdk::ruma::api::error::{
            Error as ApiError, ErrorBody, ErrorKind, FromHttpResponseError,
            LimitExceededErrorData, RetryAfter, StandardErrorBody,
        };
        let mut data = LimitExceededErrorData::new();
        data.retry_after = Some(RetryAfter::Delay(Duration::from_millis(ms)));
        let api = ApiError::new(
            matrix_sdk::reqwest::StatusCode::from_u16(429).unwrap(),
            ErrorBody::Standard(StandardErrorBody::new(
                ErrorKind::LimitExceeded(data),
                "limited".to_owned(),
            )),
        );
        matrix_sdk::HttpError::from(FromHttpResponseError::Server(
            matrix_sdk::RumaApiError::MatrixError(api),
        ))
        .into()
    }

    fn rate_limited_error_update(txn: &str, error: matrix_sdk::Error) -> RoomSendQueueUpdate {
        RoomSendQueueUpdate::SendError {
            transaction_id: OwnedTransactionId::from(txn),
            error: Arc::new(error),
            is_recoverable: true,
        }
    }

    #[test]
    fn a_retry_after_hint_is_projected_and_cleared() {
        let rid = room_id!("!outbox-retry-after:localhost");
        let txn = "txn-media";
        let outbox = Outbox::new();
        outbox.seed_attachment(rid, txn);

        assert!(outbox.apply(&update(
            rid,
            rate_limited_error_update(txn, rate_limited_send_error(2500)),
        )));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(json_state(&row), "waiting_retry");
        assert_eq!(row.error_category.as_deref(), Some("rate_limited"));
        assert_eq!(row.json()["retry_after_ms"], json!(2500));

        assert!(outbox.apply(&update(rid, media_progress_for(txn, 5, 100))));
        let row = outbox.snapshot().rows.remove(0);
        assert_eq!(json_state(&row), "sending");
        assert!(row.json()["retry_after_ms"].is_null(), "progress kept the old hint");

        assert!(outbox.apply(&update(
            rid,
            rate_limited_error_update(txn, rate_limited_send_error(4000)),
        )));
        assert!(outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::RetryEvent {
                transaction_id: OwnedTransactionId::from(txn),
            },
        )));
        let row = outbox.snapshot().rows.remove(0);
        assert!(row.json()["retry_after_ms"].is_null(), "a retry kept the old hint");

        assert!(outbox.apply(&update(
            rid,
            rate_limited_error_update(txn, rate_limited_send_error(1000)),
        )));
        assert!(outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::SentEvent {
                transaction_id: OwnedTransactionId::from(txn),
                event_id: event_id!("$retry-after-sent").to_owned(),
            },
        )));
        assert!(outbox.snapshot().rows[0].json()["retry_after_ms"].is_null());
    }
    /// Crash/restart fixtures (REL-O05). Each test runs the same test binary a
    /// second time through an env-var child mode, SIGKILLs it at one named
    /// point, then reopens the same store and asserts the outbox state.
    mod crash_tests {
        use super::queue_text;
        use crate::outbox::{Health, Outbox, State};
        use matrix_sdk::attachment::AttachmentConfig;
        use matrix_sdk::cross_process_lock::CrossProcessLockConfig;
        use matrix_sdk::media::{MediaFormat, MediaRequestParameters};
        use matrix_sdk::ruma::events::room::message::{
            MessageType, RoomMessageEventContent,
        };
        use matrix_sdk::ruma::events::room::MediaSource;
        use matrix_sdk::ruma::events::AnyMessageLikeEventContent;
        use matrix_sdk::ruma::{event_id, mxc_uri, room_id, RoomId};
        use matrix_sdk_base::media::store::IgnoreMediaRetentionPolicy;
        use matrix_sdk::send_queue::{LocalEchoContent, RoomSendQueueUpdate};
        use matrix_sdk::test_utils::client::MockClientBuilder;
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use matrix_sdk::Client;
        use std::collections::BTreeMap;
        use std::path::{Path, PathBuf};
        use std::process::{Child, Command, Stdio};
        use std::sync::{Arc, Mutex};
        use std::time::{Duration as StdDuration, Instant};
        use tokio::io::{AsyncBufReadExt, AsyncReadExt, AsyncWriteExt, BufReader};
        use tokio::net::{TcpListener, TcpStream};
        use tokio::sync::Notify;

        const KEY: [u8; 32] = [0x5C; 32];
        const OWNER: usize = 42_014;
        const ATTACHMENT_BYTES: &[u8] = b"durable attachment bytes";
        const PREPARED_BYTES: &[u8] = b"reviewed but never handed to the SDK";

        fn prepared_request() -> MediaRequestParameters {
            MediaRequestParameters {
                source: MediaSource::Plain(mxc_uri!("mxc://localhost/prepared").to_owned()),
                format: MediaFormat::File,
            }
        }

        struct Store(PathBuf);

        impl Store {
            fn new(tag: &str) -> Self {
                let path = std::env::temp_dir().join(format!(
                    "lightning-outbox-crash-{tag}-{}",
                    std::process::id()
                ));
                let _ = std::fs::remove_dir_all(&path);
                std::fs::create_dir_all(&path).expect("crash test store dir");
                Self(path)
            }
        }

        impl Drop for Store {
            fn drop(&mut self) {
                let _ = std::fs::remove_dir_all(&self.0);
            }
        }

        struct CrashChild(Child);

        impl Drop for CrashChild {
            fn drop(&mut self) {
                let _ = self.0.kill();
                let _ = self.0.wait();
            }
        }

        impl CrashChild {
            fn kill(&mut self) {
                assert!(
                    self.0.try_wait().expect("child status").is_none(),
                    "the crash child exited before it could be killed"
                );
                self.0.kill().expect("kill the crash child");
                let status = self.0.wait().expect("reap the crash child");
                assert!(!status.success(), "the killed child exited successfully");
            }
        }

        fn child_mode() -> Option<String> {
            std::env::var("LIGHTNING_OUTBOX_CRASH_CHILD").ok()
        }

        async fn open(server_url: &str, store: &Path, key: Option<[u8; 32]>) -> Client {
            crate::mediastore::set_key(
                OWNER,
                store,
                key.map(crate::mediastore::KeyBytes),
                key.is_some(),
            );
            let (config, probe) = crate::mediastore::open_account_stores_with(
                store,
                CrossProcessLockConfig::SingleProcess,
                false,
            )
            .await
            .expect("the crash test store opens");
            drop(probe);
            MockClientBuilder::new(Some(server_url))
                .on_builder(move |builder| builder.store_config(config))
                .build()
                .await
        }

        /// A joined room persisted into the store, so a restarted client sees
        /// it without syncing.
        async fn seed(server: &MatrixMockServer, server_url: &str, store: &Path, rid: &RoomId) {
            let client = open(server_url, store, Some(KEY)).await;
            server.sync_joined_room(&client, rid).await;
            server.mock_room_state_encryption().plain().mount().await;
            drop(client);
            tokio::time::sleep(StdDuration::from_millis(100)).await;
        }

        fn spawn(
            mode: &str,
            test_name: &str,
            server_url: &str,
            store: &Path,
            rid: &RoomId,
            marker: &Path,
        ) -> CrashChild {
            let exact = format!(
                "{}::{test_name}",
                module_path!().split_once("::").expect("crate path").1
            );
            let log = std::fs::File::create(store.join("child.log")).expect("child log");
            CrashChild(
                Command::new(std::env::current_exe().expect("test binary"))
                    .args(["--exact", exact.as_str(), "--test-threads=1"])
                    .env("LIGHTNING_OUTBOX_CRASH_CHILD", mode)
                    .env("LIGHTNING_OUTBOX_CRASH_SERVER", server_url)
                    .env("LIGHTNING_OUTBOX_CRASH_STORE", store)
                    .env("LIGHTNING_OUTBOX_CRASH_ROOM", rid.as_str())
                    .env("LIGHTNING_OUTBOX_CRASH_MARKER", marker)
                    .stdout(Stdio::from(log.try_clone().expect("child log")))
                    .stderr(Stdio::from(log))
                    .spawn()
                    .expect("the crash child starts"),
            )
        }

        async fn await_marker(marker: &Path, store: &Path) -> String {
            let deadline = Instant::now() + StdDuration::from_secs(60);
            loop {
                if let Ok(text) = std::fs::read_to_string(marker) {
                    let text = text.trim();
                    if !text.is_empty() {
                        return text.to_owned();
                    }
                }
                if Instant::now() >= deadline {
                    let log = std::fs::read_to_string(store.join("child.log")).unwrap_or_default();
                    panic!("the crash child never reported readiness; child log: {log}");
                }
                tokio::time::sleep(StdDuration::from_millis(20)).await;
            }
        }

        async fn send_paths(server: &MatrixMockServer) -> Vec<String> {
            server
                .server()
                .received_requests()
                .await
                .unwrap_or_default()
                .into_iter()
                .map(|request| request.url.path().to_owned())
                .filter(|path| path.contains("/send/"))
                .collect()
        }

        fn send_path_has_transaction(path: &str, transaction: &str) -> bool {
            path.rsplit('/').next() == Some(transaction)
        }

        #[test]
        fn outbox_crash_transaction_matching_rejects_suffixes() {
            let path = "/_matrix/client/v3/rooms/room/send/m.room.message/txn";
            assert!(send_path_has_transaction(path, "txn"));
            assert!(!send_path_has_transaction(&format!("{path}-new"), "txn"));
            assert!(!send_path_has_transaction(&format!("{path}/other"), "txn"));
        }

        #[derive(Default)]
        struct AcceptedTransaction {
            requests: usize,
            events: Vec<String>,
        }

        #[derive(Default)]
        struct AcceptanceLedger {
            transactions: BTreeMap<(String, String), AcceptedTransaction>,
            paths: Vec<String>,
            next_event: usize,
        }

        impl AcceptanceLedger {
            fn accept(&mut self, path: &str) -> String {
                self.paths.push(path.to_owned());
                let segments: Vec<_> = path.split('/').collect();
                let ["", "_matrix", "client", "v3", "rooms", room, "send", "m.room.message", txn] =
                    segments.as_slice()
                else {
                    panic!("unexpected room send path");
                };
                assert!(!room.is_empty() && !txn.is_empty());
                let mut room_bytes = Vec::new();
                let mut bytes = room.as_bytes().iter();
                while let Some(&byte) = bytes.next() {
                    if byte == b'%' {
                        let hex = [*bytes.next().unwrap(), *bytes.next().unwrap()];
                        room_bytes.push(u8::from_str_radix(std::str::from_utf8(&hex).unwrap(), 16).unwrap());
                    } else {
                        room_bytes.push(byte);
                    }
                }
                let room = String::from_utf8(room_bytes).expect("room path segment");
                let record = self.transactions.entry((room, txn.to_string())).or_default();
                record.requests += 1;
                if let Some(event) = record.events.first() {
                    return event.clone();
                }
                self.next_event += 1;
                let event = format!("$accepted-{}", self.next_event);
                record.events.push(event.clone());
                event
            }

            fn event_for(&self, room: &RoomId, txn: &str) -> Option<&str> {
                self.transactions
                    .get(&(room.to_string(), txn.to_owned()))?
                    .events
                    .first()
                    .map(String::as_str)
            }

            fn verify(
                &self,
                room: &RoomId,
                txn: &str,
                event: &str,
                requests: usize,
            ) -> Result<(), &'static str> {
                if !self.paths.iter().all(|path| send_path_has_transaction(path, txn)) {
                    return Err("a room send used a different transaction");
                }
                if self.transactions.len() != 1 {
                    return Err("room sends used more than one room/transaction key");
                }
                let record = self.transactions.get(&(room.to_string(), txn.to_owned()))
                    .ok_or("the original room/transaction was not accepted")?;
                if record.requests != requests || self.paths.len() != requests {
                    return Err("unexpected request count for the original transaction");
                }
                if self.transactions.values().map(|record| record.events.len()).sum::<usize>() != 1 {
                    return Err("the server accepted more or fewer than one logical event");
                }
                if self.event_for(room, txn) != Some(event) {
                    return Err("the response did not identify the original accepted event");
                }
                Ok(())
            }
        }

        #[test]
        fn outbox_crash_acceptance_ledger_rejects_new_transaction_and_duplicate_event() {
            let rid = room_id!("!ledger:localhost");
            let path = format!("/_matrix/client/v3/rooms/{rid}/send/m.room.message/txn");
            let mut ledger = AcceptanceLedger::default();
            let first = ledger.accept(&path);
            assert_eq!(ledger.accept(&path), first);
            assert_eq!(ledger.verify(rid, "txn", &first, 2), Ok(()));
            assert_eq!(ledger.verify(rid, "txn", &first, 1),
                Err("unexpected request count for the original transaction"));

            let mut new_txn = AcceptanceLedger::default();
            let first = new_txn.accept(&path);
            assert_ne!(new_txn.accept(&format!("{path}-new")), first);
            assert_eq!(new_txn.verify(rid, "txn", &first, 2),
                Err("a room send used a different transaction"));

            let mut other_room = AcceptanceLedger::default();
            let first = other_room.accept(&path);
            assert_ne!(other_room.accept(&path.replace(rid.as_str(), "!other:localhost")), first);
            assert_eq!(other_room.verify(rid, "txn", &first, 2),
                Err("room sends used more than one room/transaction key"));

            let mut encoded_room = AcceptanceLedger::default();
            let first = encoded_room.accept(&path);
            assert_eq!(encoded_room.accept(&path.replace(rid.as_str(), "%21ledger%3Alocalhost")), first);
            assert_eq!(encoded_room.verify(rid, "txn", &first, 2), Ok(()));

            ledger.transactions.get_mut(&(rid.to_string(), "txn".to_owned()))
                .unwrap().events.push("$duplicate".to_owned());
            let first = ledger.event_for(rid, "txn").unwrap();
            assert_eq!(ledger.verify(rid, "txn", first, 2),
                Err("the server accepted more or fewer than one logical event"));
        }

        #[derive(Clone, Copy, PartialEq, Eq)]
        enum HoldResponse {
            Upload,
            RoomSend,
        }

        #[derive(Default)]
        struct GateState {
            resumed: bool,
            ledger: AcceptanceLedger,
        }

        // The SDK exposes upload mocks but not wiremock's response type. Gate their
        // acknowledgements at the loopback transport without a new dependency.
        struct ResponseGate {
            uri: String,
            state: Arc<Mutex<GateState>>,
            held: Arc<Notify>,
            task: tokio::task::JoinHandle<()>,
        }

        impl ResponseGate {
            async fn start(server: &MatrixMockServer, hold: HoldResponse) -> Self {
                let listener = TcpListener::bind("127.0.0.1:0").await.expect("bind response gate");
                let uri = format!("http://{}", listener.local_addr().unwrap());
                let upstream = server.uri();
                let http = reqwest::Client::builder()
                    .no_proxy()
                    .redirect(reqwest::redirect::Policy::none())
                    .build()
                    .expect("mock forwarding client");
                let state = Arc::new(Mutex::new(GateState::default()));
                let held = Arc::new(Notify::new());
                let task = tokio::spawn({
                    let state = Arc::clone(&state);
                    let held = Arc::clone(&held);
                    async move {
                        let mut connections = tokio::task::JoinSet::new();
                        loop {
                            tokio::select! {
                                accepted = listener.accept() => {
                                    let (stream, _) = accepted.expect("accept mock connection");
                                    connections.spawn(serve_gated_request(
                                        stream, http.clone(), upstream.clone(), hold,
                                        Arc::clone(&state), Arc::clone(&held),
                                    ));
                                }
                                finished = connections.join_next(), if !connections.is_empty() => {
                                    if let Err(error) = finished.unwrap().expect("mock connection task") {
                                        assert!(matches!(error.kind(),
                                            std::io::ErrorKind::ConnectionReset |
                                            std::io::ErrorKind::ConnectionAborted |
                                            std::io::ErrorKind::BrokenPipe |
                                            std::io::ErrorKind::UnexpectedEof),
                                            "mock connection failed: {:?}", error.kind());
                                    }
                                }
                            }
                        }
                    }
                });
                Self { uri, state, held, task }
            }

            async fn await_held(&self) {
                tokio::time::timeout(StdDuration::from_secs(30), self.held.notified())
                    .await.expect("the mock never withheld a response");
            }

            fn resume(&self) {
                self.state.lock().unwrap().resumed = true;
            }
        }

        impl Drop for ResponseGate {
            fn drop(&mut self) {
                self.task.abort();
            }
        }

        async fn serve_gated_request(
            stream: TcpStream,
            http: reqwest::Client,
            upstream: String,
            hold: HoldResponse,
            state: Arc<Mutex<GateState>>,
            held: Arc<Notify>,
        ) -> std::io::Result<()> {
            let mut stream = BufReader::new(stream);
            let mut line = String::new();
            if stream.read_line(&mut line).await? == 0 {
                return Ok(());
            }
            let mut parts = line.split_whitespace();
            let method = parts.next().unwrap().parse::<reqwest::Method>().unwrap();
            let target = parts.next().unwrap().to_owned();
            assert!(target.starts_with("/_matrix/"));
            assert_eq!(parts.next(), Some("HTTP/1.1"));
            let mut length = 0;
            let mut headers = reqwest::header::HeaderMap::new();
            loop {
                line.clear();
                if stream.read_line(&mut line).await? == 0 {
                    return Ok(());
                }
                if line == "\r\n" {
                    break;
                }
                let (name, value) = line.split_once(':').expect("mock request header");
                if name.eq_ignore_ascii_case("content-length") {
                    length = value.trim().parse::<usize>().expect("request length");
                } else if name.eq_ignore_ascii_case("transfer-encoding") {
                    panic!("unexpected streamed request framing");
                } else if name.eq_ignore_ascii_case("authorization") || name.eq_ignore_ascii_case("content-type") {
                    headers.insert(reqwest::header::HeaderName::from_bytes(name.as_bytes()).unwrap(),
                        reqwest::header::HeaderValue::from_bytes(value.trim().as_bytes()).unwrap());
                }
            }
            assert!(length <= 1024 * 1024, "unexpectedly large mock request");
            let mut body = vec![0; length];
            stream.read_exact(&mut body).await?;
            let path = target.split('?').next().unwrap();
            let upload = method == reqwest::Method::POST && path == "/_matrix/media/v3/upload";
            let (status, response, withhold) = if method == reqwest::Method::PUT && path.contains("/send/") {
                let content: serde_json::Value = serde_json::from_slice(&body)
                    .expect("room send must contain a JSON event");
                match hold {
                    HoldResponse::Upload => {
                        assert!(content["msgtype"] == "m.file"
                            && content["url"] == "mxc://localhost/crash-upload",
                            "the resumed attachment must reference the uploaded media");
                    }
                    HoldResponse::RoomSend => {
                        assert!(content["msgtype"] == "m.text", "expected a text event");
                    }
                }
                let mut state = state.lock().unwrap();
                let event = state.ledger.accept(path);
                let response = serde_json::to_vec(&serde_json::json!({"event_id": event})).unwrap();
                (reqwest::StatusCode::OK, response, hold == HoldResponse::RoomSend && !state.resumed)
            } else {
                let response = http.request(method, format!("{upstream}{target}"))
                    .headers(headers).body(body).send().await.expect("forward to Matrix mock");
                let status = response.status();
                let response = response.bytes().await.expect("Matrix mock response").to_vec();
                if upload {
                    assert!(status.is_success(), "the mock did not accept the upload");
                }
                let withhold = upload && hold == HoldResponse::Upload && !state.lock().unwrap().resumed;
                (status, response, withhold)
            };
            if withhold {
                held.notify_one();
                // A restart may enable new responses, but must never release the old socket.
                let _ = stream.read(&mut [0u8; 1]).await;
                return Ok(());
            }
            let head = format!(
                "HTTP/1.1 {} {}\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: {}\r\n\r\n",
                status.as_u16(), status.canonical_reason().unwrap_or(""), response.len(),
            );
            stream.get_mut().write_all(head.as_bytes()).await?;
            stream.get_mut().write_all(&response).await
        }

        async fn upload_bodies(server: &MatrixMockServer) -> Vec<Vec<u8>> {
            server.server().received_requests().await.expect("mock requests")
                .into_iter()
                .filter(|request| request.method.as_str() == "POST"
                    && request.url.path() == "/_matrix/media/v3/upload")
                .map(|request| request.body.clone())
                .collect()
        }

        fn is_media_upload_path(path: &str) -> bool {
            path.strip_prefix("/_matrix/media/")
                .and_then(|path| path.split_once('/'))
                .is_some_and(|(_, endpoint)| {
                    endpoint == "upload" || endpoint.starts_with("upload/")
                })
        }

        #[test]
        fn outbox_crash_media_upload_detection_excludes_key_uploads() {
            for path in [
                "/_matrix/media/v3/upload",
                "/_matrix/media/r0/upload",
                "/_matrix/media/v3/upload/localhost/media-id",
            ] {
                assert!(
                    is_media_upload_path(path),
                    "missed media upload endpoint: {path}"
                );
            }
            for path in [
                "/_matrix/client/v3/keys/upload",
                "/_matrix/client/v3/keys/device_signing/upload",
                "/_matrix/client/v3/keys/signatures/upload",
                "/_matrix/media/v3/download/localhost/upload",
                "/_matrix/client/v1/media/config",
            ] {
                assert!(
                    !is_media_upload_path(path),
                    "not a media upload endpoint: {path}"
                );
            }
        }

        async fn await_send_request(server: &MatrixMockServer) -> Vec<String> {
            let deadline = Instant::now() + StdDuration::from_secs(30);
            loop {
                let paths = send_paths(server).await;
                if !paths.is_empty() {
                    return paths;
                }
                assert!(Instant::now() < deadline, "the child never started its send");
                tokio::time::sleep(StdDuration::from_millis(30)).await;
            }
        }

        /// The child half of every fixture: reopen the seeded store, perform
        /// the one action the kill point needs, report its transaction id, then
        /// stay alive until the parent kills it.
        async fn run_child(mode: &str) {
            let url = std::env::var("LIGHTNING_OUTBOX_CRASH_SERVER").expect("server url");
            let store = PathBuf::from(
                std::env::var("LIGHTNING_OUTBOX_CRASH_STORE").expect("store path"),
            );
            let rid = RoomId::parse(
                std::env::var("LIGHTNING_OUTBOX_CRASH_ROOM").expect("room id"),
            )
            .expect("a valid room id");
            let marker = PathBuf::from(
                std::env::var("LIGHTNING_OUTBOX_CRASH_MARKER").expect("marker path"),
            );
            let client = open(&url, &store, Some(KEY)).await;
            client.send_queue().set_enabled(false).await;
            let room = client.get_room(&rid).expect("the seeded room is loaded");
            match mode {
                "prepared" => {
                    client
                        .media_store()
                        .lock()
                        .await
                        .expect("media store")
                        .add_media_content(
                            &prepared_request(),
                            PREPARED_BYTES.to_vec(),
                            IgnoreMediaRetentionPolicy::No,
                        )
                        .await
                        .expect("prepared payload");
                    std::fs::write(&marker, b"prepared").expect("marker");
                }
                "queued_text" => {
                    let txn = queue_text(&room, "durable queued text").await;
                    std::fs::write(&marker, txn.as_str()).expect("marker");
                }
                "in_flight_text" | "accepted_text" => {
                    let txn = queue_text(&room, "in flight").await;
                    std::fs::write(&marker, txn.as_str()).expect("marker");
                    tokio::time::sleep(StdDuration::from_millis(300)).await;
                    client.send_queue().set_enabled(true).await;
                }
                "cancelled" => {
                    let queue = room.send_queue();
                    let handle = queue
                        .send(RoomMessageEventContent::text_plain("cancelled").into())
                        .await
                        .expect("the request queues");
                    let txn = queue
                        .subscribe()
                        .await
                        .expect("queue snapshot")
                        .0
                        .last()
                        .expect("a local echo")
                        .transaction_id
                        .clone();
                    handle.abort().await.expect("the request is removed");
                    std::fs::write(&marker, txn.as_str()).expect("marker");
                }
                "attachment_queued" | "attachment_upload" => {
                    let queue = room.send_queue();
                    queue
                        .send_attachment(
                            "crash-note.txt",
                            mime::TEXT_PLAIN,
                            ATTACHMENT_BYTES.to_vec(),
                            AttachmentConfig::new(),
                        )
                        .await
                        .expect("the attachment request queues");
                    let txn = queue
                        .subscribe()
                        .await
                        .expect("queue snapshot")
                        .0
                        .last()
                        .expect("a local echo")
                        .transaction_id
                        .clone();
                    std::fs::write(&marker, txn.as_str()).expect("marker");
                    if mode == "attachment_upload" {
                        client.send_queue().set_enabled(true).await;
                    }
                }
                other => panic!("unknown crash child mode {other}"),
            }
            loop {
                tokio::time::sleep(StdDuration::from_secs(60)).await;
            }
        }

        async fn restarted(server_url: &str, store: &Path) -> Client {
            let client = open(server_url, store, Some(KEY)).await;
            // A restart must be able to read the queue without draining it.
            client.send_queue().set_enabled(false).await;
            client
        }

        #[tokio::test(flavor = "multi_thread")]
        async fn outbox_crash_before_the_sdk_accepts_leaves_no_accepted_job() {
            if let Some(mode) = child_mode() {
                return run_child(&mode).await;
            }
            let server = MatrixMockServer::new().await;
            let store = Store::new("before-acceptance");
            let rid = room_id!("!crash-before:localhost");
            seed(&server, &server.uri(), &store.0, rid).await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "prepared",
                "outbox_crash_before_the_sdk_accepts_leaves_no_accepted_job",
                &server.uri(),
                &store.0,
                rid,
                &marker,
            );
            assert_eq!(await_marker(&marker, &store.0).await, "prepared");
            child.kill();
            assert!(
                send_paths(&server).await.is_empty(),
                "nothing was enqueued, but the server received a send"
            );
            let client = restarted(&server.uri(), &store.0).await;
            let snapshot = Outbox::new().refresh(&client).await;
            assert_eq!(snapshot.health, Health::Healthy);
            assert!(
                snapshot.rows.is_empty(),
                "an unaccepted preparation appeared as an accepted outbox row"
            );
            let kept = client
                .media_store()
                .lock()
                .await
                .expect("media store")
                .get_media_content(&prepared_request())
                .await
                .expect("prepared payload read")
                .expect("the prepared payload survived the restart");
            assert_eq!(kept, PREPARED_BYTES);
        }

        #[tokio::test(flavor = "multi_thread")]
        async fn outbox_crash_after_a_durable_enqueue_keeps_the_same_job() {
            if let Some(mode) = child_mode() {
                return run_child(&mode).await;
            }
            let server = MatrixMockServer::new().await;
            let store = Store::new("durable-enqueue");
            let rid = room_id!("!crash-enqueue:localhost");
            seed(&server, &server.uri(), &store.0, rid).await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "queued_text",
                "outbox_crash_after_a_durable_enqueue_keeps_the_same_job",
                &server.uri(),
                &store.0,
                rid,
                &marker,
            );
            let txn = await_marker(&marker, &store.0).await;
            child.kill();
            assert!(
                send_paths(&server).await.is_empty(),
                "a request queued with the queue disabled reached the server"
            );
            let client = restarted(&server.uri(), &store.0).await;
            let snapshot = Outbox::new().refresh(&client).await;
            assert_eq!(snapshot.health, Health::Healthy);
            assert_eq!(snapshot.rows.len(), 1, "the durable job disappeared");
            let row = &snapshot.rows[0];
            assert_eq!(row.transaction_id.as_str(), txn);
            assert_eq!(row.state, State::Queued);
            assert!(row.cancelable, "a queued job cannot be cancelled");
        }

        #[tokio::test(flavor = "multi_thread")]
        async fn outbox_crash_while_the_send_is_in_flight_keeps_it_queued() {
            if let Some(mode) = child_mode() {
                return run_child(&mode).await;
            }
            let server = MatrixMockServer::new().await;
            let store = Store::new("in-flight");
            let rid = room_id!("!crash-inflight:localhost");
            seed(&server, &server.uri(), &store.0, rid).await;
            let delay = server
                .mock_room_send()
                .with_delay(StdDuration::from_secs(30))
                .ok(event_id!("$inflight"))
                .mount_as_scoped()
                .await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "in_flight_text",
                "outbox_crash_while_the_send_is_in_flight_keeps_it_queued",
                &server.uri(),
                &store.0,
                rid,
                &marker,
            );
            let txn = await_marker(&marker, &store.0).await;
            let paths = await_send_request(&server).await;
            assert!(
                paths.iter().all(|path| send_path_has_transaction(path, &txn)),
                "the in-flight request used another transaction id: {paths:?}"
            );
            child.kill();
            drop(delay);

            let client = restarted(&server.uri(), &store.0).await;
            let snapshot = Outbox::new().refresh(&client).await;
            assert_eq!(snapshot.health, Health::Healthy);
            assert_eq!(snapshot.rows.len(), 1, "the in-flight job disappeared");
            assert_eq!(snapshot.rows[0].transaction_id.as_str(), txn);
            assert_eq!(
                snapshot.rows[0].state,
                State::Queued,
                "an unanswered send was reported as accepted"
            );
            assert_eq!(
                send_paths(&server).await.len(),
                1,
                "reading the restarted queue sent the request again"
            );
        }

        async fn resume_and_await_sent(
            client: &Client,
            outbox: &Outbox,
            rid: &RoomId,
            txn: &str,
        ) -> String {
            let mut updates = client.send_queue().subscribe();
            client.send_queue().set_enabled(true).await;
            client
                .send_queue()
                .respawn_tasks_for_rooms_with_unsent_requests()
                .await;
            let deadline = tokio::time::Instant::now() + StdDuration::from_secs(20);
            let event = loop {
                let update = tokio::time::timeout_at(deadline, updates.recv())
                    .await.expect("the restarted send was never accepted")
                    .expect("the restarted send lost its queue updates");
                outbox.apply(&update);
                if let RoomSendQueueUpdate::SentEvent { transaction_id, event_id } = &update.update {
                    assert_eq!(update.room_id.as_str(), rid.as_str());
                    assert_eq!(transaction_id.as_str(), txn, "recovery sent another transaction");
                    break event_id.to_string();
                }
                assert!(outbox.snapshot().rows.iter().all(|row| row.state != State::Sent),
                    "preparation was reported as sent before a room send acknowledgement");
            };
            let snapshot = outbox.refresh(client).await;
            assert_eq!(snapshot.health, Health::Healthy);
            assert_eq!(snapshot.rows.len(), 1);
            assert_eq!(snapshot.rows[0].room_id.as_str(), rid.as_str());
            assert_eq!(snapshot.rows[0].transaction_id.as_str(), txn);
            assert_eq!(snapshot.rows[0].state, State::Sent,
                "the restarted send did not reconcile to sent");
            assert!(client.state_store().load_rooms_with_unsent_requests().await
                .expect("read the recovered queue").is_empty(),
                "recovery left another unsent request in the store");
            event
        }

        #[tokio::test(flavor = "multi_thread")]
        async fn outbox_crash_while_attachment_upload_is_in_flight_preserves_payload() {
            if let Some(mode) = child_mode() {
                return run_child(&mode).await;
            }
            let server = MatrixMockServer::new().await;
            let gate = ResponseGate::start(&server, HoldResponse::Upload).await;
            let store = Store::new("upload-in-flight");
            let rid = room_id!("!crash-upload:localhost");
            seed(&server, &gate.uri, &store.0, rid).await;
            server.mock_authenticated_media_config().ok_default().mount().await;
            server.mock_upload().ok(mxc_uri!("mxc://localhost/crash-upload")).mount().await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "attachment_upload",
                "outbox_crash_while_attachment_upload_is_in_flight_preserves_payload",
                &gate.uri,
                &store.0,
                rid,
                &marker,
            );
            let txn = await_marker(&marker, &store.0).await;
            gate.await_held().await;
            assert_eq!(upload_bodies(&server).await, vec![ATTACHMENT_BYTES.to_vec()],
                "the parent mock did not receive the attachment before the kill");
            assert!(gate.state.lock().unwrap().ledger.paths.is_empty(),
                "the room send was attempted before upload acknowledgement");
            child.kill();

            let client = restarted(&gate.uri, &store.0).await;
            let outbox = Outbox::new();
            let snapshot = outbox.refresh(&client).await;
            assert_eq!(snapshot.health, Health::Healthy);
            assert_eq!(snapshot.rows.len(), 1, "the uploading attachment disappeared");
            let row = &snapshot.rows[0];
            assert_eq!(row.room_id.as_str(), rid.as_str());
            assert_eq!(row.transaction_id.as_str(), txn);
            assert_eq!(row.kind, "attachment");
            assert_eq!(row.state, State::Queued, "an unacknowledged upload was reported as sent");
            assert_attachment_preserved(&client, rid, &txn).await;
            assert_eq!(upload_bodies(&server).await, vec![ATTACHMENT_BYTES.to_vec()],
                "reading the restarted queue started another upload");
            assert!(gate.state.lock().unwrap().ledger.paths.is_empty(),
                "reading the restarted queue sent the attachment");

            gate.resume();
            let event = resume_and_await_sent(&client, &outbox, rid, &txn).await;
            assert!(!gate.task.is_finished(), "the mock response gate failed");
            gate.state.lock().unwrap().ledger.verify(rid, &txn, &event, 1)
                .expect("attachment recovery must send exactly one logical room event");
            assert_eq!(upload_bodies(&server).await, vec![ATTACHMENT_BYTES.to_vec(); 2],
                "the restarted upload did not send the preserved bytes exactly once");
        }

        #[tokio::test(flavor = "multi_thread")]
        async fn outbox_crash_after_acceptance_reconciles_the_same_transaction() {
            if let Some(mode) = child_mode() {
                return run_child(&mode).await;
            }
            let server = MatrixMockServer::new().await;
            let gate = ResponseGate::start(&server, HoldResponse::RoomSend).await;
            let store = Store::new("accepted-lost-response");
            let rid = room_id!("!crash-accepted:localhost");
            seed(&server, &gate.uri, &store.0, rid).await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "accepted_text",
                "outbox_crash_after_acceptance_reconciles_the_same_transaction",
                &gate.uri,
                &store.0,
                rid,
                &marker,
            );
            let txn = await_marker(&marker, &store.0).await;
            gate.await_held().await;
            let accepted = {
                let state = gate.state.lock().unwrap();
                let event = state.ledger.event_for(rid, &txn).expect("the server accepted no event");
                state.ledger.verify(rid, &txn, event, 1)
                    .expect("the server must accept the original transaction before the kill");
                event.to_owned()
            };
            child.kill();

            let client = restarted(&gate.uri, &store.0).await;
            let outbox = Outbox::new();
            let before = outbox.refresh(&client).await;
            assert_eq!(before.health, Health::Healthy);
            assert_eq!(before.rows.len(), 1, "the unacknowledged job disappeared");
            assert_eq!(before.rows[0].room_id.as_str(), rid.as_str());
            assert_eq!(before.rows[0].transaction_id.as_str(), txn);
            assert_eq!(before.rows[0].state, State::Queued);
            gate.state.lock().unwrap().ledger.verify(rid, &txn, &accepted, 1)
                .expect("reading the restarted queue must not retry the accepted transaction");

            gate.resume();
            let event = resume_and_await_sent(&client, &outbox, rid, &txn).await;
            assert_eq!(event, accepted, "the retry returned a different event id");
            assert!(!gate.task.is_finished(), "the mock response gate failed");
            gate.state.lock().unwrap().ledger.verify(rid, &txn, &accepted, 2)
                .expect("the two PUTs must identify exactly one accepted logical event");
        }

        #[tokio::test(flavor = "multi_thread")]
        async fn outbox_crash_after_a_cancellation_leaves_nothing_to_send() {
            if let Some(mode) = child_mode() {
                return run_child(&mode).await;
            }
            let server = MatrixMockServer::new().await;
            let store = Store::new("cancelled");
            let rid = room_id!("!crash-cancelled:localhost");
            seed(&server, &server.uri(), &store.0, rid).await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "cancelled",
                "outbox_crash_after_a_cancellation_leaves_nothing_to_send",
                &server.uri(),
                &store.0,
                rid,
                &marker,
            );
            let txn = await_marker(&marker, &store.0).await;
            assert!(!txn.is_empty());
            child.kill();
            assert!(
                send_paths(&server).await.is_empty(),
                "a cancelled request reached the server"
            );
            let client = restarted(&server.uri(), &store.0).await;
            let snapshot = Outbox::new().refresh(&client).await;
            assert_eq!(snapshot.health, Health::Healthy);
            assert!(
                snapshot.rows.is_empty(),
                "a cancelled request came back as an outbox row"
            );
        }

        async fn assert_attachment_preserved(client: &Client, rid: &RoomId, txn: &str) {
            let echoes = client.send_queue().local_echoes().await.expect("local echoes");
            let echo = echoes
                .get(rid)
                .and_then(|list| list.iter().find(|echo| echo.transaction_id.as_str() == txn))
                .expect("the attachment echo");
            let LocalEchoContent::Event { serialized_event, .. } = &echo.content else {
                panic!("the attachment echo is not an event");
            };
            let AnyMessageLikeEventContent::RoomMessage(message) =
                serialized_event.deserialize().expect("the queued content deserializes")
            else {
                panic!("the queued attachment is not a room message");
            };
            let MessageType::File(file) = &message.msgtype else {
                panic!("the queued attachment is not a file");
            };
            let request = MediaRequestParameters {
                source: file.source.clone(),
                format: MediaFormat::File,
            };
            let bytes = client
                .media_store()
                .lock()
                .await
                .expect("the media store opens with its key")
                .get_media_content(&request)
                .await
                .expect("the pinned bytes read")
                .expect("the queued attachment's bytes are preserved");
            assert_eq!(bytes, ATTACHMENT_BYTES);
        }

        #[tokio::test(flavor = "multi_thread")]
        async fn outbox_crash_keeps_a_queued_attachment_while_the_key_is_locked() {
            if let Some(mode) = child_mode() {
                return run_child(&mode).await;
            }
            let server = MatrixMockServer::new().await;
            let store = Store::new("attachment-locked-key");
            let rid = room_id!("!crash-attachment:localhost");
            seed(&server, &server.uri(), &store.0, rid).await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "attachment_queued",
                "outbox_crash_keeps_a_queued_attachment_while_the_key_is_locked",
                &server.uri(),
                &store.0,
                rid,
                &marker,
            );
            let txn = await_marker(&marker, &store.0).await;
            child.kill();
            assert!(
                send_paths(&server).await.is_empty(),
                "a queued attachment reached the server before its upload"
            );

            let client = restarted(&server.uri(), &store.0).await;
            let room = client.get_room(rid).expect("the room is loaded");
            let snapshot = Outbox::new().refresh(&client).await;
            assert_eq!(snapshot.rows.len(), 1, "the durable attachment disappeared");
            let row = &snapshot.rows[0];
            assert_eq!(row.transaction_id.as_str(), txn);
            assert_eq!(row.kind, "attachment");
            assert_eq!(
                row.attachment.as_ref().expect("attachment metadata").filename,
                "crash-note.txt"
            );
            assert_attachment_preserved(&client, rid, &txn).await;
            drop(room);
            drop(client);
            tokio::time::sleep(StdDuration::from_millis(100)).await;

            let db = crate::cachelayout::placement_of(&store.0)
                .media_store
                .join(crate::mediastore::DIR_NAME)
                .join(crate::mediastore::MEDIA_DB);
            let sealed = std::fs::read(&db).expect("the sealed media database");

            let locked = open(&server.uri(), &store.0, None).await;
            locked.send_queue().set_enabled(false).await;
            let outbox = Outbox::new();
            let locked_snapshot = outbox.refresh(&locked).await;
            assert_eq!(
                locked_snapshot.rows.len(),
                1,
                "a locked keyring hid the queued attachment"
            );
            assert_eq!(locked_snapshot.rows[0].transaction_id.as_str(), txn);
            assert_eq!(
                crate::mediastore::active(&store.0).state_name(),
                "temporarily_unavailable",
                "a locked keyring was not reported as blocked"
            );
            assert_eq!(
                std::fs::read(&db).expect("the sealed media database"),
                sealed,
                "a locked keyring changed the sealed payload store"
            );

            let mut updates = locked.send_queue().subscribe();
            locked.send_queue().set_enabled(true).await;
            locked
                .send_queue()
                .respawn_tasks_for_rooms_with_unsent_requests()
                .await;
            let deadline = tokio::time::Instant::now() + StdDuration::from_secs(20);
            let blocked = loop {
                match tokio::time::timeout_at(deadline, updates.recv()).await {
                    Ok(Ok(update)) => {
                        if let RoomSendQueueUpdate::SendError {
                            transaction_id,
                            error,
                            is_recoverable: false,
                        } = &update.update
                        {
                            if transaction_id.as_str() == txn.as_str() {
                                assert_eq!(update.room_id.as_str(), rid.as_str());
                                assert!(
                                    matches!(
                                        error.as_ref(),
                                        matrix_sdk::Error::SendQueueWedgeError(wedge)
                                            if matches!(wedge.as_ref(), matrix_sdk::QueueWedgeError::MissingMediaContent)
                                    ),
                                    "the attachment must be blocked by missing media bytes"
                                );
                                break update;
                            }
                        }
                    }
                    Ok(Err(_)) => {}
                    Err(_) => panic!("a payload without its key was never blocked"),
                }
            };
            outbox.apply(&blocked);
            assert_eq!(
                outbox.snapshot().rows[0].state,
                State::ActionNeeded,
                "a payload without its key was reported as sent"
            );
            assert!(
                send_paths(&server).await.is_empty(),
                "a payload without its key reached the server"
            );
            let requests = server.server().received_requests().await.expect("mock requests");
            assert!(
                requests
                    .iter()
                    .all(|request| !is_media_upload_path(request.url.path())),
                "a payload without its key reached a media upload endpoint"
            );
            assert_eq!(
                std::fs::read(&db).expect("the sealed media database"),
                sealed,
                "the blocked send changed the sealed payload store"
            );
            locked.send_queue().set_enabled(false).await;
            drop(updates);
            drop(locked);
            tokio::time::sleep(StdDuration::from_millis(100)).await;

            let unlocked = restarted(&server.uri(), &store.0).await;
            let preserved = Outbox::new().refresh(&unlocked).await;
            assert_eq!(preserved.rows.len(), 1, "the blocked attachment disappeared");
            assert_eq!(preserved.rows[0].transaction_id.as_str(), txn);
            assert_attachment_preserved(&unlocked, rid, &txn).await;
        }
    }
}
