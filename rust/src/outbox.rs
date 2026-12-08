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
            if let Some(previous) = state.rows.get(&key) {
                if previous.state == State::WaitingRetry && row.state == State::Queued && row.cancelable {
                    row.state = previous.state;
                    row.retryable = previous.retryable;
                    row.error_category.clone_from(&previous.error_category);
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
                    if state.rows.get(&key).is_some_and(|existing| existing.state == State::Sent) {
                        return false;
                    }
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
            RoomSendQueueUpdate::RetryEvent { transaction_id } => {
                let key = (update.room_id.clone(), (*transaction_id).clone());
                if let Some(row) = state.rows.get_mut(&key) {
                    if row.state == State::Sent {
                        return false;
                    }
                    row.state = State::Queued;
                    row.retryable = false;
                    row.cancelable = true;
                    row.error_category = None;
                    forget = Some(key);
                    changed = true;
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
                if let Some(row) = state.rows.get_mut(&key) {
                    row.state = State::Sent;
                    row.retryable = false;
                    row.cancelable = false;
                    row.error_category = None;
                } else {
                    state.rows.insert(
                        key.clone(),
                        Row {
                            room_id: update.room_id.clone(),
                            transaction_id: (*transaction_id).clone(),
                            thread_root: None,
                            kind: "other",
                            preview: String::new(),
                            attachment: None,
                            state: State::Sent,
                            progress: None,
                            retryable: false,
                            cancelable: false,
                            error_category: None,
                        },
                    );
                }
                terminal = Some(key);
                changed = true;
            }
            RoomSendQueueUpdate::MediaUpload {
                related_to,
                progress,
                ..
            } => {
                let key = (update.room_id.clone(), (*related_to).clone());
                if let Some(row) = state.rows.get_mut(&key) {
                    row.state = State::Sending;
                    row.progress = Some((
                        u64::try_from(progress.current).unwrap_or(u64::MAX),
                        u64::try_from(progress.total).unwrap_or(u64::MAX),
                    ));
                    changed = true;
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

    fn drain_buffered(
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
        row.retryable = false;
        row.cancelable = matches!(
            state,
            State::Queued | State::Sending | State::WaitingRetry | State::ActionNeeded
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
    ) -> Result<Option<matrix_sdk::send_queue::SendHandle>, matrix_sdk::send_queue::RoomSendQueueError> {
        let (echoes, _updates) = room.send_queue().subscribe().await?;
        Ok(echoes.into_iter().find_map(|echo| {
            if echo.transaction_id.as_str() != txn {
                return None;
            }
            match echo.content {
                LocalEchoContent::Event { send_handle, .. } => {
                    Some(send_handle)
                }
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
                ActionOutcome::Unknown
            }
        }
    }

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
            Ok(true) => {
                self.remove(&parsed, txn);
                ActionOutcome::Removed
            }
            Ok(false) | Err(_) => {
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
    let thread_root = crate::timeline::thread_root_of_content(value).map(str::to_owned);
    Row {
        room_id: room_id.to_owned(),
        transaction_id,
        thread_root,
        kind,
        preview,
        attachment,
        state: State::Queued,
        progress: None,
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
    let session = Arc::downgrade(&session);
    let task = tokio::spawn(async move {
        let outbox = Outbox::new();
        let mut updates = client.send_queue().subscribe();
        let is_current = || {
            session.upgrade().is_some_and(|session| {
                session.lock().is_ok_and(|state| state.generation == generation)
            }) && timelines.lifecycle_current(lifecycle)
        };
        let publish = |action, op_id, outcome| {
            let Some(session) = session.upgrade() else { return false };
            let Ok(state) = session.lock() else { return false };
            if state.generation != generation || !timelines.lifecycle_current(lifecycle) {
                return false;
            }
            crate::enqueue(&events, outbox.event(action, op_id, lifecycle, outcome));
            true
        };
        outbox.reconcile(&client, &mut updates).await;
        if !publish("snapshot", 0, None) {
            return;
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
                                    if outbox.missing_outcome(&room, &txn) == ActionOutcome::TooLate {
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
                        }
                        Err(RecvError::Lagged(_)) => outbox.reconcile(&client, &mut updates).await,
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
        events::room::message::{FileInfo, FileMessageEventContent, MessageType, RoomMessageEventContent},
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
                    break transaction_id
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
                    break transaction_id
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

        let outcome = outbox
            .cancel(&client, rid.as_str(), txn.as_str())
            .await;
        assert_eq!(outcome, ActionOutcome::Removed);
        assert!(outbox.snapshot().rows.is_empty());
        assert!(room.send_queue().subscribe().await.unwrap().0.is_empty());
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
        file.filename = Some(r"C:\hidden\report.pdf".to_owned());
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
}
