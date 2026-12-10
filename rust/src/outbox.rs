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

    #[cfg(test)]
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
        match handle.abort_if_unsent().await {
            Ok(true) => self.remove(&parsed, txn),
            Ok(false) | Err(_) => {
                self.mark(&parsed, txn, State::Unknown);
                if self.missing_outcome(&parsed, txn) == ActionOutcome::TooLate {
                    ActionOutcome::TooLate
                } else {
                    ActionOutcome::Unknown
                }
            }
        }
    }

    #[cfg(test)]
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
                    QueuedRequestKind::Event { content } => {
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
    }
    let complete = unreachable_rooms.is_empty();
    Some(ReadResult {
        rows,
        unreachable_rooms,
        complete,
    })
}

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
        let listeners =
            initial_projection(&outbox, &client, &mut updates, || async {}).await;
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
            .ok_with_delay(event_id!("$sent"), Duration::from_secs(2))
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
        assert!(client.state_store().load_dependent_queued_requests(rid).await.unwrap().is_empty());
        assert!(matches!(
            tokio::time::timeout(Duration::from_secs(10), updates.recv()).await.unwrap().unwrap(),
            RoomSendQueueUpdate::SentEvent { transaction_id, .. } if transaction_id == txn
        ));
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
}
