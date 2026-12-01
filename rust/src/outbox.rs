//! In-memory read model of the SDK send queue for the account-wide outbox.
//!
//! The SDK queue owns the requests; this module only projects them and never
//! enqueues, retries or cancels on its own. A projection is per `RustClient`
//! and is rebuilt when a session is installed.

use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::path::Path;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use matrix_sdk::ruma::{OwnedRoomId, OwnedTransactionId, RoomId};
use matrix_sdk::send_queue::{LocalEcho, LocalEchoContent, RoomSendQueueUpdate, SendQueueUpdate};
use matrix_sdk::{Client, QueueWedgeError, Room};
use serde_json::{json, Value};
use tokio::sync::broadcast::error::{RecvError, TryRecvError};

use crate::timeline::TimelineRegistry;
use crate::EventQueueRef;

pub(crate) const PREVIEW_CAP: usize = 120;
const TERMINAL_CAP: usize = 256;

type RowKey = (OwnedRoomId, OwnedTransactionId);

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
    retryable: bool,
    cancelable: bool,
    error_category: Option<String>,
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

    pub(crate) fn reset(&self) {
        let mut state = self.lock();
        state.rows.clear();
        state.terminal_order.clear();
        state.revision = 0;
        state.health = Health::Unavailable;
    }

    pub(crate) fn snapshot(&self) -> Snapshot {
        self.lock().snapshot()
    }

    /// Subscribe before reading the room list: an update emitted between the
    /// read and the listener start is still buffered and applied below.
    pub(crate) async fn refresh(&self, client: &Client) -> Snapshot {
        self.refresh_with(client, || async {}).await
    }

    async fn refresh_with<F, Fut>(&self, client: &Client, after_read: F) -> Snapshot
    where
        F: FnOnce() -> Fut,
        Fut: std::future::Future<Output = ()>,
    {
        let mut updates = client.send_queue().subscribe();
        let mut read = read_rows(client).await;
        after_read().await;
        self.apply_read(read);
        if self.drain_buffered(&mut updates).await {
            read = read_rows(client).await;
            self.apply_read(read);
        }
        self.snapshot()
    }

    /// Re-read everything after a broadcast lag instead of dropping rows.
    pub(crate) async fn recover_after_lag(&self, client: &Client) -> Snapshot {
        let read = read_rows(client).await;
        self.apply_read(read);
        self.snapshot()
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
        for (key, row) in read.rows {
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
                .is_some_and(|row| !row.state.terminal());
            if !active {
                continue;
            }
            if let Some(row) = state.rows.get_mut(&key) {
                // The request left the queue without a terminal update. That
                // is an unknown outcome, not "sent" and not a row to drop.
                row.state = State::Unknown;
                row.retryable = false;
                row.cancelable = false;
                row.error_category = None;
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
        let mut remove: Option<RowKey> = None;
        match &update.update {
            RoomSendQueueUpdate::NewLocalEvent(echo) => {
                if let Some((key, row)) = row_from_echo(&update.room_id, (*echo).clone()) {
                    forget = Some(key.clone());
                    state.rows.insert(key, row);
                    changed = true;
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
                        row.retryable = false;
                        row.cancelable = true;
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
                if let Some(row) = state.rows.get_mut(&key) {
                    if row.state != State::Cancelling && !row.state.terminal() {
                        row.state = if *is_recoverable {
                            State::WaitingRetry
                        } else {
                            State::ActionNeeded
                        };
                        row.retryable = true;
                        row.cancelable = true;
                        row.error_category = Some(category);
                        changed = true;
                    }
                }
            }
            RoomSendQueueUpdate::RetryEvent { transaction_id } => {
                let key = (update.room_id.clone(), (*transaction_id).clone());
                if let Some(row) = state.rows.get_mut(&key) {
                    if row.state != State::Cancelling && !row.state.terminal() {
                        row.state = if row.uploaded {
                            State::Uploaded
                        } else {
                            State::Queued
                        };
                        // The media was uploaded already when only the event is retried.
                        row.restarted = !row.uploaded && row.kind == "attachment";
                        row.progress = None;
                        row.retryable = false;
                        row.cancelable = true;
                        row.error_category = None;
                        forget = Some(key);
                        changed = true;
                    }
                }
            }
            RoomSendQueueUpdate::CancelledLocalEvent { transaction_id } => {
                let key = (update.room_id.clone(), (*transaction_id).clone());
                match state.rows.get_mut(&key) {
                    Some(row) if row.state == State::Cancelling => {
                        remove = Some(key);
                        changed = true;
                    }
                    Some(row) => {
                        row.state = State::Unknown;
                        row.retryable = false;
                        row.cancelable = false;
                        row.error_category = None;
                        terminal = Some(key);
                        changed = true;
                    }
                    None => {}
                }
            }
            RoomSendQueueUpdate::SentEvent { transaction_id, .. } => {
                let key = (update.room_id.clone(), (*transaction_id).clone());
                // A row removed by a cancel must not come back on a late echo.
                if let Some(row) = state.rows.get_mut(&key) {
                    row.state = State::Sent;
                    row.progress = None;
                    row.restarted = false;
                    row.retryable = false;
                    row.cancelable = false;
                    row.error_category = None;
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
                    if !row.uploaded && row.state != State::Cancelling && !row.state.terminal() {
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
                        changed = true;
                    }
                }
            }
        }
        if let Some(key) = remove {
            state.rows.remove(&key);
            state.terminal_order.retain(|old| old != &key);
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

    async fn drain_buffered(
        &self,
        updates: &mut tokio::sync::broadcast::Receiver<SendQueueUpdate>,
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
        guard.revision = guard.revision.saturating_add(1);
    }

    fn remove(&self, room_id: &RoomId, txn: &str) {
        let mut guard = self.lock();
        let key = (room_id.to_owned(), OwnedTransactionId::from(txn));
        if guard.rows.remove(&key).is_some() {
            guard.terminal_order.retain(|old| old != &key);
            guard.revision = guard.revision.saturating_add(1);
        }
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
            row.retryable = false;
            row.cancelable = false;
            row.error_category = None;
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
    ) -> Option<(OwnedTransactionId, matrix_sdk::send_queue::SendHandle)> {
        let (echoes, _updates) = room.send_queue().subscribe().await.ok()?;
        echoes.into_iter().find_map(|echo| {
            if echo.transaction_id.as_str() != txn {
                return None;
            }
            match echo.content {
                LocalEchoContent::Event { send_handle, .. } => {
                    Some((echo.transaction_id, send_handle))
                }
                _ => None,
            }
        })
    }

    /// Unwedge the existing request; never a new send. Re-enables the room
    /// queue first because the SDK loses the wake on a paused queue.
    pub(crate) async fn retry(&self, client: &Client, room_id: &str, txn: &str) -> ActionOutcome {
        let Ok(parsed) = RoomId::parse(room_id) else {
            return ActionOutcome::NotFound;
        };
        let Some(room) = crate::rooms::joined_room(client, room_id).ok() else {
            return self.missing_outcome(&parsed, txn);
        };
        let Some((_, handle)) = Self::action_handle(&room, txn).await else {
            return self.missing_outcome(&parsed, txn);
        };
        room.send_queue().set_enabled(true);
        match handle.unwedge().await {
            Ok(()) => {
                self.mark(&parsed, txn, State::Queued);
                ActionOutcome::Retried
            }
            Err(_) => {
                self.mark(&parsed, txn, State::Unknown);
                ActionOutcome::Unknown
            }
        }
    }

    /// Cancel the existing request. An in-flight request is reported too late
    /// and is never turned into a redaction.
    pub(crate) async fn cancel(
        &self,
        client: &Client,
        room_id: &str,
        txn: &str,
        wait: Duration,
    ) -> ActionOutcome {
        let Ok(parsed) = RoomId::parse(room_id) else {
            return ActionOutcome::NotFound;
        };
        let Some(room) = crate::rooms::joined_room(client, room_id).ok() else {
            return self.missing_outcome(&parsed, txn);
        };
        let Some((owned_txn, handle)) = Self::action_handle(&room, txn).await else {
            return self.missing_outcome(&parsed, txn);
        };
        self.mark(&parsed, txn, State::Cancelling);
        match crate::sendrecovery::cancel_unsent(&room, handle, &owned_txn, wait).await {
            crate::sendrecovery::CancelOutcome::Aborted => {
                self.remove(&parsed, txn);
                ActionOutcome::Removed
            }
            crate::sendrecovery::CancelOutcome::TooLate(_) => {
                self.mark_sent(&parsed, txn);
                ActionOutcome::TooLate
            }
            crate::sendrecovery::CancelOutcome::Failed => {
                self.mark(&parsed, txn, State::Unknown);
                ActionOutcome::Unknown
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
            Err(_) => {
                unreachable_rooms.insert(room_id);
            }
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
        retryable: false,
        cancelable: true,
        error_category: None,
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
    let base = Path::new(name)
        .file_name()
        .and_then(|name| name.to_str())
        .unwrap_or_default();
    base.chars().take(PREVIEW_CAP).collect()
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

async fn subscribe_room_progress(
    client: &Client,
    room_id: &RoomId,
) -> Option<tokio::sync::broadcast::Receiver<RoomSendQueueUpdate>> {
    let room = client.get_room(room_id)?;
    room.send_queue()
        .subscribe()
        .await
        .ok()
        .map(|(_, updates)| updates)
}

async fn rooms_with_unsent_progress(
    client: &Client,
) -> Vec<(
    OwnedRoomId,
    tokio::sync::broadcast::Receiver<RoomSendQueueUpdate>,
)> {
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
    mut updates: tokio::sync::broadcast::Receiver<RoomSendQueueUpdate>,
    outbox: Arc<Outbox>,
    events: EventQueueRef,
    timelines: Arc<TimelineRegistry>,
    lifecycle: u64,
) {
    tasks.spawn(async move {
        loop {
            if !timelines.lifecycle_current(lifecycle) {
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

/// Starts the live projection for one client. The returned handle is aborted
/// when the session is replaced or shut down.
pub(crate) fn start(
    outbox: Arc<Outbox>,
    client: Client,
    events: EventQueueRef,
    timelines: Arc<TimelineRegistry>,
) -> tokio::task::AbortHandle {
    outbox.reset();
    let lifecycle = timelines.lifecycle();
    tokio::spawn(async move {
        let mut updates = client.send_queue().subscribe();
        // Subscribe to rooms before reading, so an early progress update is
        // buffered rather than lost.
        let listeners = rooms_with_unsent_progress(&client).await;
        let read = read_rows(&client).await;
        outbox.apply_read(read);
        let lagged = outbox.drain_buffered(&mut updates).await;
        if lagged {
            let read = read_rows(&client).await;
            outbox.apply_read(read);
        }
        if !timelines.lifecycle_current(lifecycle) {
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
                lifecycle,
            );
        }
        crate::enqueue(&events, outbox.event("snapshot", 0, lifecycle, None));
        loop {
            let received = updates.recv().await;
            if !timelines.lifecycle_current(lifecycle) {
                return;
            }
            match received {
                Ok(update) => {
                    if matches!(&update.update, RoomSendQueueUpdate::NewLocalEvent(_))
                        && listening.insert(update.room_id.clone())
                    {
                        if let Some(listener) =
                            subscribe_room_progress(&client, &update.room_id).await
                        {
                            spawn_room_progress(
                                &mut progress_tasks,
                                update.room_id.clone(),
                                listener,
                                Arc::clone(&outbox),
                                Arc::clone(&events),
                                Arc::clone(&timelines),
                                lifecycle,
                            );
                        }
                    }
                    if outbox.apply_if_current(&update, lifecycle, &timelines) {
                        crate::enqueue(&events, outbox.event("update", 0, lifecycle, None));
                    }
                }
                Err(RecvError::Lagged(_)) => {
                    if !timelines.lifecycle_current(lifecycle) {
                        return;
                    }
                    outbox.recover_after_lag(&client).await;
                    crate::enqueue(&events, outbox.event("update", 0, lifecycle, None));
                }
                Err(RecvError::Closed) => return,
            }
        }
    })
    .abort_handle()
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
    async fn a_broadcast_lag_requests_a_fresh_snapshot() {
        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-lag:localhost");
        let (client, room) = joined(&server, rid).await;
        let outbox = Outbox::new();
        assert!(outbox.refresh(&client).await.rows.is_empty());

        let txn = queue_text(&room, "missed").await;
        let snapshot = outbox.recover_after_lag(&client).await;

        assert_eq!(snapshot.health, Health::Healthy);
        assert_eq!(snapshot.rows.len(), 1);
        assert_eq!(snapshot.rows[0].transaction_id, txn);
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
    async fn rel_t05_a_permanent_upload_rejection_wedges_once_with_its_transaction() {
        use matrix_sdk::attachment::AttachmentConfig;

        let server = MatrixMockServer::new().await;
        let rid = room_id!("!outbox-rel-t05:localhost");
        let client = server.client_builder().build().await;
        server.mock_room_state_encryption().plain().mount().await;
        server
            .mock_authenticated_media_config()
            .ok_default()
            .mount()
            .await;
        server
            .mock_upload()
            .ok(mxc_uri!("mxc://localhost/rel-t05"))
            .expect(1)
            .mount()
            .await;
        server
            .mock_room_send()
            .error_too_large()
            .expect(1)
            .mount()
            .await;
        let room = server.sync_joined_room(&client, rid).await;
        let queue = room.send_queue();
        queue.set_enabled(false);
        let (_, mut updates) = queue.subscribe().await.unwrap();
        queue
            .send_attachment(
                "note.txt",
                mime::TEXT_PLAIN,
                b"permanently refused bytes".to_vec(),
                AttachmentConfig::new(),
            )
            .await
            .expect("the attachment is queued");
        queue.set_enabled(true);

        let txn = loop {
            match tokio::time::timeout(Duration::from_secs(15), updates.recv()).await {
                Ok(Ok(RoomSendQueueUpdate::SendError {
                    transaction_id,
                    is_recoverable: false,
                    ..
                })) => break transaction_id,
                Ok(Ok(_)) | Ok(Err(RecvError::Lagged(_))) => continue,
                _ => panic!("the 413 was not reported as a permanent refusal"),
            }
        };
        let outbox = Outbox::new();
        let wedged = outbox.refresh(&client).await;
        assert_eq!(wedged.rows.len(), 1);
        assert_eq!(wedged.rows[0].transaction_id, txn);
        assert_eq!(wedged.rows[0].kind, "attachment");
        assert_eq!(wedged.rows[0].state, State::ActionNeeded);
        assert!(wedged.rows[0].retryable);
        assert_eq!(
            wedged.rows[0].attachment.as_ref().map(|a| a.filename.clone()),
            Some("note.txt".to_owned())
        );

        let sends = server
            .server()
            .received_requests()
            .await
            .unwrap_or_default()
            .into_iter()
            .filter(|request| request.url.path().contains("/send/"))
            .collect::<Vec<_>>();
        assert_eq!(sends.len(), 1, "the refused event was sent again without a retry");
        assert!(sends[0].url.path().contains(txn.as_str()));
        let body: serde_json::Value = sends[0].body_json().expect("event body");
        assert_eq!(body["msgtype"], serde_json::json!("m.file"));
        assert_eq!(body["body"], serde_json::json!("note.txt"));
        server.server().verify().await;
    }

    #[test]
    fn rel_t05_an_unknown_attachment_size_is_reported_without_a_name_leak() {
        let rid = room_id!("!outbox-rel-t05-size:localhost");
        let value = json!({
            "msgtype": "m.file",
            "body": "private/note.txt",
            "filename": "../../private/note.txt",
            "url": "mxc://example.org/known",
            "info": { "mimetype": "text/plain" }
        });
        let row = row_from_value(&rid, OwnedTransactionId::from("txn-size"), &value);
        assert_eq!(row.kind, "attachment");
        let attachment = row.attachment.as_ref().expect("an attachment summary");
        assert_eq!(attachment.size, 0, "an unknown size must not be invented");
        assert_eq!(attachment.filename, "note.txt", "a path leaked into the summary");
        assert!(row.preview.is_empty(), "an attachment previewed its name");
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
            .cancel(&client, rid.as_str(), txn.as_str(), Duration::from_secs(1))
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

        let outcome = outbox
            .cancel(&client, rid.as_str(), txn.as_str(), Duration::from_secs(2))
            .await;
        assert_eq!(outcome, ActionOutcome::Removed);
        assert!(outbox.snapshot().rows.is_empty());
        assert!(room.send_queue().subscribe().await.unwrap().0.is_empty());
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
        use matrix_sdk::ruma::events::AnyMessageLikeEventContent;
        use matrix_sdk::ruma::{event_id, room_id, RoomId};
        use matrix_sdk::send_queue::{LocalEchoContent, RoomSendQueueUpdate};
        use matrix_sdk::test_utils::client::MockClientBuilder;
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use matrix_sdk::Client;
        use std::path::{Path, PathBuf};
        use std::process::{Child, Command, Stdio};
        use std::time::{Duration as StdDuration, Instant};

        const KEY: [u8; 32] = [0x5C; 32];
        const OWNER: usize = 42_014;
        const ATTACHMENT_BYTES: &[u8] = b"durable attachment bytes";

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
        async fn seed(server: &MatrixMockServer, store: &Path, rid: &RoomId) {
            let client = open(&server.uri(), store, Some(KEY)).await;
            server.sync_joined_room(&client, rid).await;
            server.mock_room_state_encryption().plain().mount().await;
            drop(client);
            tokio::time::sleep(StdDuration::from_millis(100)).await;
        }

        fn spawn(
            mode: &str,
            test_name: &str,
            server: &MatrixMockServer,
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
                    .env("LIGHTNING_OUTBOX_CRASH_SERVER", server.uri())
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
                    std::fs::write(
                        store.join("prepared-attachment.bin"),
                        b"reviewed but never handed to the SDK",
                    )
                    .expect("prepared bytes");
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
                "attachment_queued" => {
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
                }
                other => panic!("unknown crash child mode {other}"),
            }
            loop {
                tokio::time::sleep(StdDuration::from_secs(60)).await;
            }
        }

        async fn restarted(server: &MatrixMockServer, store: &Path) -> Client {
            let client = open(&server.uri(), store, Some(KEY)).await;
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
            seed(&server, &store.0, rid).await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "prepared",
                "outbox_crash_before_the_sdk_accepts_leaves_no_accepted_job",
                &server,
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
            let client = restarted(&server, &store.0).await;
            let snapshot = Outbox::new().refresh(&client).await;
            assert_eq!(snapshot.health, Health::Healthy);
            assert!(
                snapshot.rows.is_empty(),
                "an unaccepted preparation appeared as an accepted outbox row"
            );
        }

        #[tokio::test(flavor = "multi_thread")]
        async fn outbox_crash_after_a_durable_enqueue_keeps_the_same_job() {
            if let Some(mode) = child_mode() {
                return run_child(&mode).await;
            }
            let server = MatrixMockServer::new().await;
            let store = Store::new("durable-enqueue");
            let rid = room_id!("!crash-enqueue:localhost");
            seed(&server, &store.0, rid).await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "queued_text",
                "outbox_crash_after_a_durable_enqueue_keeps_the_same_job",
                &server,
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
            let client = restarted(&server, &store.0).await;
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
            seed(&server, &store.0, rid).await;
            let delay = server
                .mock_room_send()
                .ok_with_delay(event_id!("$inflight"), StdDuration::from_secs(30))
                .mount_as_scoped()
                .await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "in_flight_text",
                "outbox_crash_while_the_send_is_in_flight_keeps_it_queued",
                &server,
                &store.0,
                rid,
                &marker,
            );
            let txn = await_marker(&marker, &store.0).await;
            let paths = await_send_request(&server).await;
            assert!(
                paths.iter().all(|path| path.contains(txn.as_str())),
                "the in-flight request used another transaction id: {paths:?}"
            );
            child.kill();
            drop(delay);

            let client = restarted(&server, &store.0).await;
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

        #[tokio::test(flavor = "multi_thread")]
        async fn outbox_crash_after_acceptance_reconciles_the_same_transaction() {
            if let Some(mode) = child_mode() {
                return run_child(&mode).await;
            }
            let server = MatrixMockServer::new().await;
            let store = Store::new("accepted-lost-response");
            let rid = room_id!("!crash-accepted:localhost");
            seed(&server, &store.0, rid).await;
            let delay = server
                .mock_room_send()
                .ok_with_delay(event_id!("$accepted"), StdDuration::from_secs(30))
                .mount_as_scoped()
                .await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "accepted_text",
                "outbox_crash_after_acceptance_reconciles_the_same_transaction",
                &server,
                &store.0,
                rid,
                &marker,
            );
            let txn = await_marker(&marker, &store.0).await;
            await_send_request(&server).await;
            child.kill();
            drop(delay);
            server
                .mock_room_send()
                .ok(event_id!("$accepted"))
                .mount()
                .await;

            let client = restarted(&server, &store.0).await;
            let outbox = Outbox::new();
            let before = outbox.refresh(&client).await;
            assert_eq!(before.rows.len(), 1, "the unacknowledged job disappeared");
            assert_eq!(before.rows[0].transaction_id.as_str(), txn);
            assert_eq!(before.rows[0].state, State::Queued);

            let mut updates = client.send_queue().subscribe();
            client.send_queue().set_enabled(true).await;
            client
                .send_queue()
                .respawn_tasks_for_rooms_with_unsent_requests()
                .await;
            let deadline = tokio::time::Instant::now() + StdDuration::from_secs(20);
            let sent = loop {
                match tokio::time::timeout_at(deadline, updates.recv()).await {
                    Ok(Ok(update)) => {
                        if let RoomSendQueueUpdate::SentEvent { transaction_id, .. } =
                            &update.update
                        {
                            if transaction_id.as_str() == txn.as_str() {
                                break update;
                            }
                        }
                    }
                    Ok(Err(_)) => {}
                    Err(_) => panic!("the restarted send was never accepted"),
                }
            };
            outbox.apply(&sent);
            let snapshot = outbox.snapshot();
            assert_eq!(snapshot.rows.len(), 1);
            assert_eq!(snapshot.rows[0].transaction_id.as_str(), txn);
            assert_eq!(
                snapshot.rows[0].state,
                State::Sent,
                "the missed final response did not reconcile to sent"
            );
            let paths = send_paths(&server).await;
            assert!(
                paths.len() >= 2,
                "the lost response was not retried: {paths:?}"
            );
            assert!(
                paths.iter().all(|path| path.contains(txn.as_str())),
                "the retry was sent as a new transaction: {paths:?}"
            );
        }

        #[tokio::test(flavor = "multi_thread")]
        async fn outbox_crash_after_a_cancellation_leaves_nothing_to_send() {
            if let Some(mode) = child_mode() {
                return run_child(&mode).await;
            }
            let server = MatrixMockServer::new().await;
            let store = Store::new("cancelled");
            let rid = room_id!("!crash-cancelled:localhost");
            seed(&server, &store.0, rid).await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "cancelled",
                "outbox_crash_after_a_cancellation_leaves_nothing_to_send",
                &server,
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
            let client = restarted(&server, &store.0).await;
            let snapshot = Outbox::new().refresh(&client).await;
            assert_eq!(snapshot.health, Health::Healthy);
            assert!(
                snapshot.rows.is_empty(),
                "a cancelled request came back as an outbox row"
            );
        }

        #[tokio::test(flavor = "multi_thread")]
        async fn outbox_crash_keeps_a_queued_attachment_while_the_key_is_locked() {
            if let Some(mode) = child_mode() {
                return run_child(&mode).await;
            }
            let server = MatrixMockServer::new().await;
            let store = Store::new("attachment-locked-key");
            let rid = room_id!("!crash-attachment:localhost");
            seed(&server, &store.0, rid).await;
            let marker = store.0.join("marker");
            let mut child = spawn(
                "attachment_queued",
                "outbox_crash_keeps_a_queued_attachment_while_the_key_is_locked",
                &server,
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

            let client = restarted(&server, &store.0).await;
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
                            is_recoverable: false,
                            ..
                        } = &update.update
                        {
                            if transaction_id.as_str() == txn.as_str() {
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
        }
    }

    fn media_progress(current: u64, total: u64) -> RoomSendQueueUpdate {
        RoomSendQueueUpdate::MediaUpload {
            related_to: OwnedTransactionId::from("txn-media"),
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

        assert!(outbox.apply(&update(
            rid,
            RoomSendQueueUpdate::CancelledLocalEvent {
                transaction_id: OwnedTransactionId::from(txn),
            },
        )));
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
}
