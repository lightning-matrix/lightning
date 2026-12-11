//! Pure per-operation completion ledger.
//!
//! The ledger owns the record/state contract for one bridge: admission reserves
//! a bounded slot before any effect, a completion guard owns the single terminal
//! transition, and delivery keeps the final record until a poller consumes it.
//! Nothing here knows the SDK, the command queue or any error text.

#![allow(dead_code)]

use std::collections::{HashMap, HashSet, VecDeque};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};

use serde_json::{json, Value};

pub(crate) const DEFAULT_CAPACITY: usize = 512;

// A fresh index job borrows its start request's numeric id, not its terminal slot.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub(crate) enum DeliveryKey {
    Request(u64),
    IndexJob(u64),
}

impl DeliveryKey {
    pub(crate) fn from_event(value: &Value) -> Option<Self> {
        let op_id = value.get("op_id")?.as_u64()?;
        if matches!(value.get("type").and_then(Value::as_str), Some("search_index_all" | "op_outcome"))
            && value.get("operation_scope").and_then(Value::as_str) == Some("index_job")
        {
            Some(Self::IndexJob(op_id))
        } else {
            Some(Self::Request(op_id))
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub(crate) struct OperationKey {
    pub(crate) bridge: u64,
    pub(crate) lifecycle: u64,
    pub(crate) op_id: u64,
    index_job: bool,
}

impl OperationKey {
    pub(crate) const fn new(bridge: u64, lifecycle: u64, op_id: u64) -> Self {
        Self {
            bridge,
            lifecycle,
            op_id,
            index_job: false,
        }
    }

    pub(crate) const fn index_job(bridge: u64, lifecycle: u64, op_id: u64) -> Self {
        Self { bridge, lifecycle, op_id, index_job: true }
    }

    pub(crate) fn delivery_key(self) -> DeliveryKey {
        if self.index_job {
            DeliveryKey::IndexJob(self.op_id)
        } else {
            DeliveryKey::Request(self.op_id)
        }
    }
}

/// Fixed, allow-listed operation families. An unknown label is not a family.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Family {
    Auth,
    Background,
    Calls,
    Export,
    Gifs,
    Identity,
    LinkMedia,
    Media,
    Rooms,
    RoomWidgets,
    Search,
    SessionTokens,
    SettingsSync,
    Generic,
}

impl Family {
    pub(crate) const ALL: [Family; 14] = [
        Family::Auth,
        Family::Background,
        Family::Calls,
        Family::Export,
        Family::Gifs,
        Family::Identity,
        Family::LinkMedia,
        Family::Media,
        Family::Rooms,
        Family::RoomWidgets,
        Family::Search,
        Family::SessionTokens,
        Family::SettingsSync,
        Family::Generic,
    ];

    pub(crate) fn label(self) -> &'static str {
        match self {
            Family::Auth => "auth",
            Family::Background => "background",
            Family::Calls => "calls",
            Family::Export => "export",
            Family::Gifs => "gifs",
            Family::Identity => "identity",
            Family::LinkMedia => "link_media",
            Family::Media => "media",
            Family::Rooms => "rooms",
            Family::RoomWidgets => "room_widgets",
            Family::Search => "search",
            Family::SessionTokens => "session_tokens",
            Family::SettingsSync => "settings_sync",
            Family::Generic => "generic",
        }
    }

    pub(crate) fn from_label(label: &str) -> Option<Self> {
        Self::ALL
            .iter()
            .copied()
            .find(|family| family.label() == label)
    }
}

/// Fixed, allow-listed failure categories. Never an SDK error string.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Category {
    Busy,
    Forbidden,
    Internal,
    Invalid,
    Network,
    NotFound,
    Storage,
    Timeout,
    Unavailable,
    Unknown,
}

impl Category {
    pub(crate) const ALL: [Category; 10] = [
        Category::Busy,
        Category::Forbidden,
        Category::Internal,
        Category::Invalid,
        Category::Network,
        Category::NotFound,
        Category::Storage,
        Category::Timeout,
        Category::Unavailable,
        Category::Unknown,
    ];

    pub(crate) fn label(self) -> &'static str {
        match self {
            Category::Busy => "busy",
            Category::Forbidden => "forbidden",
            Category::Internal => "internal",
            Category::Invalid => "invalid",
            Category::Network => "network",
            Category::NotFound => "not_found",
            Category::Storage => "storage",
            Category::Timeout => "timeout",
            Category::Unavailable => "unavailable",
            Category::Unknown => "unknown",
        }
    }

    pub(crate) fn from_label(label: &str) -> Option<Self> {
        Self::ALL
            .iter()
            .copied()
            .find(|category| category.label() == label)
    }
}

/// The four terminal outcomes. `Succeeded` is the typed-family route; the
/// family result event is the success payload, so no generic success follows.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Terminal {
    Succeeded,
    Failed(Category),
    Cancelled,
    Panicked,
}

impl Terminal {
    pub(crate) fn label(self) -> &'static str {
        match self {
            Terminal::Succeeded => "succeeded",
            Terminal::Failed(_) => "failed",
            Terminal::Cancelled => "cancelled",
            Terminal::Panicked => "panicked",
        }
    }

    pub(crate) fn category(self) -> Option<Category> {
        match self {
            Terminal::Failed(category) => Some(category),
            _ => None,
        }
    }

    pub(crate) fn needs_generic_envelope(self) -> bool {
        !matches!(self, Terminal::Succeeded)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum State {
    Pending,
    Indeterminate,
    CancelRequested,
    Terminal,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Refusal {
    Busy,
    Invalid,
    Retired,
    Duplicate,
    Poisoned,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Settlement {
    Won,
    Duplicate,
    Stale,
    ForeignFamily,
    Poisoned,
}

pub(crate) enum Admission {
    Accepted(CompletionGuard),
    Refused(Refusal),
}

impl Admission {
    pub(crate) fn accepted(self) -> Option<CompletionGuard> {
        match self {
            Admission::Accepted(guard) => Some(guard),
            Admission::Refused(_) => None,
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct Diagnostics {
    pub(crate) duplicate_terminal: u64,
    pub(crate) stale_terminal: u64,
    pub(crate) foreign_family: u64,
    pub(crate) refused_busy: u64,
    pub(crate) refused_duplicate: u64,
    pub(crate) refused_retired: u64,
    pub(crate) detached: u64,
    pub(crate) dropped_terminals: u64,
    pub(crate) ignored_progress: u64,
    pub(crate) ignored_transition: u64,
    pub(crate) unknown_event: u64,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct TerminalRecord {
    pub(crate) key: OperationKey,
    pub(crate) family: Family,
    pub(crate) terminal: Terminal,
}

impl TerminalRecord {
    /// Generic exception envelope; success travels as the family's typed result.
    pub(crate) fn generic_exception_json(&self) -> Option<Value> {
        if !self.terminal.needs_generic_envelope() {
            return None;
        }
        let mut payload = json!({
            "type": "op_outcome",
            "op_id": self.key.op_id,
            "lifecycle": self.key.lifecycle,
            "family": self.family.label(),
            "outcome": self.terminal.label(),
        });
        if self.key.index_job {
            payload["operation_scope"] = json!("index_job");
            payload["job_op_id"] = json!(self.key.op_id);
        }
        if let Some(category) = self.terminal.category() {
            payload["category"] = json!(category.label());
        }
        Some(payload)
    }
}

struct Entry {
    family: Family,
    state: State,
    progress: u32,
    terminal: Option<Terminal>,
}

struct Inner {
    capacity: usize,
    entries: HashMap<OperationKey, Entry>,
    order: VecDeque<OperationKey>,
    pending: usize,
    undelivered: usize,
    retired: HashMap<u64, u64>,
    diagnostics: Diagnostics,
}

struct LedgerInner {
    state: Mutex<Inner>,
    poisoned: AtomicBool,
}

#[derive(Clone)]
pub(crate) struct Ledger {
    inner: Arc<LedgerInner>,
}

impl Ledger {
    pub(crate) fn new(capacity: usize) -> Self {
        Self {
            inner: Arc::new(LedgerInner {
                state: Mutex::new(Inner {
                    capacity,
                    entries: HashMap::new(),
                    order: VecDeque::new(),
                    pending: 0,
                    undelivered: 0,
                    retired: HashMap::new(),
                    diagnostics: Diagnostics::default(),
                }),
                poisoned: AtomicBool::new(false),
            }),
        }
    }

    fn lock(&self) -> Option<MutexGuard<'_, Inner>> {
        match self.inner.state.lock() {
            Ok(guard) => Some(guard),
            Err(_) => {
                self.inner.poisoned.store(true, Ordering::SeqCst);
                None
            }
        }
    }

    pub(crate) fn is_poisoned(&self) -> bool {
        if self.inner.poisoned.load(Ordering::SeqCst) {
            return true;
        }
        match self.inner.state.try_lock() {
            Ok(_) | Err(std::sync::TryLockError::WouldBlock) => false,
            Err(std::sync::TryLockError::Poisoned(_)) => {
                self.inner.poisoned.store(true, Ordering::SeqCst);
                true
            }
        }
    }

    pub(crate) fn admit(&self, key: OperationKey, family: Family) -> Admission {
        if key.op_id == 0 {
            return Admission::Refused(Refusal::Invalid);
        }
        if self.is_poisoned() {
            return Admission::Refused(Refusal::Poisoned);
        }
        let Some(mut inner) = self.lock() else {
            return Admission::Refused(Refusal::Poisoned);
        };
        if inner
            .retired
            .get(&key.bridge)
            .is_some_and(|retired| key.lifecycle <= *retired)
        {
            inner.diagnostics.refused_retired = inner.diagnostics.refused_retired.saturating_add(1);
            return Admission::Refused(Refusal::Retired);
        }
        if inner.entries.contains_key(&key) {
            inner.diagnostics.refused_duplicate =
                inner.diagnostics.refused_duplicate.saturating_add(1);
            return Admission::Refused(Refusal::Duplicate);
        }
        if inner.pending + inner.undelivered >= inner.capacity {
            inner.diagnostics.refused_busy = inner.diagnostics.refused_busy.saturating_add(1);
            return Admission::Refused(Refusal::Busy);
        }
        inner.entries.insert(
            key,
            Entry {
                family,
                state: State::Pending,
                progress: 0,
                terminal: None,
            },
        );
        inner.pending += 1;
        Admission::Accepted(CompletionGuard(Arc::new(GuardInner {
            ledger: self.clone(),
            key,
            family,
            finished: AtomicBool::new(false),
        })))
    }

    pub(crate) fn state(&self, key: &OperationKey) -> Option<State> {
        self.lock()
            .and_then(|inner| inner.entries.get(key).map(|entry| entry.state))
    }

    pub(crate) fn progress_of(&self, key: &OperationKey) -> Option<u32> {
        self.lock()
            .and_then(|inner| inner.entries.get(key).map(|entry| entry.progress))
    }

    pub(crate) fn note_progress(&self, key: &OperationKey) -> bool {
        let Some(mut inner) = self.lock() else {
            return false;
        };
        let Some(entry) = inner.entries.get_mut(key) else {
            return false;
        };
        if entry.state == State::Pending {
            entry.progress = entry.progress.saturating_add(1);
            return true;
        }
        drop(entry);
        inner.diagnostics.ignored_progress = inner.diagnostics.ignored_progress.saturating_add(1);
        false
    }

    pub(crate) fn mark_indeterminate(&self, key: &OperationKey) -> bool {
        let Some(mut inner) = self.lock() else {
            return false;
        };
        let Some(entry) = inner.entries.get_mut(key) else {
            return false;
        };
        if entry.state == State::Pending {
            entry.state = State::Indeterminate;
            return true;
        }
        drop(entry);
        inner.diagnostics.ignored_transition =
            inner.diagnostics.ignored_transition.saturating_add(1);
        false
    }

    pub(crate) fn request_cancel(&self, key: &OperationKey) -> bool {
        let Some(mut inner) = self.lock() else {
            return false;
        };
        match inner.entries.get_mut(key) {
            Some(entry) if matches!(entry.state, State::Pending | State::Indeterminate) => {
                entry.state = State::CancelRequested;
                true
            }
            _ => false,
        }
    }

    fn note_duplicate(&self) {
        if let Some(mut inner) = self.lock() {
            inner.diagnostics.duplicate_terminal =
                inner.diagnostics.duplicate_terminal.saturating_add(1);
        }
    }

    pub(crate) fn settle_event(
        &self,
        key: OperationKey,
        family: Family,
        terminal: Terminal,
    ) -> Settlement {
        self.settle(key, family, terminal)
    }

    fn settle(&self, key: OperationKey, family: Family, terminal: Terminal) -> Settlement {
        let Some(mut inner) = self.lock() else {
            return Settlement::Poisoned;
        };
        let verdict = match inner.entries.get(&key) {
            None => Settlement::Stale,
            Some(entry) if entry.family != family => Settlement::ForeignFamily,
            Some(entry) if entry.state == State::Terminal => Settlement::Duplicate,
            Some(_) => Settlement::Won,
        };
        match verdict {
            Settlement::Stale => {
                inner.diagnostics.stale_terminal =
                    inner.diagnostics.stale_terminal.saturating_add(1);
                Settlement::Stale
            }
            Settlement::ForeignFamily => {
                inner.diagnostics.foreign_family =
                    inner.diagnostics.foreign_family.saturating_add(1);
                Settlement::ForeignFamily
            }
            Settlement::Duplicate => {
                inner.diagnostics.duplicate_terminal =
                    inner.diagnostics.duplicate_terminal.saturating_add(1);
                Settlement::Duplicate
            }
            _ => {
                if let Some(entry) = inner.entries.get_mut(&key) {
                    entry.state = State::Terminal;
                    entry.terminal = Some(terminal);
                }
                inner.pending = inner.pending.saturating_sub(1);
                inner.undelivered = inner.undelivered.saturating_add(1);
                inner.order.push_back(key);
                Settlement::Won
            }
        }
    }

    pub(crate) fn poll_terminal(&self) -> Option<TerminalRecord> {
        let Some(mut inner) = self.lock() else {
            return None;
        };
        let key = inner.order.pop_front()?;
        let Entry {
            family, terminal, ..
        } = inner.entries.remove(&key)?;
        inner.undelivered = inner.undelivered.saturating_sub(1);
        terminal.map(|terminal| TerminalRecord {
            key,
            family,
            terminal,
        })
    }

    pub(crate) fn take_terminal(&self, key: &OperationKey) -> Option<TerminalRecord> {
        let Some(mut inner) = self.lock() else {
            return None;
        };
        if inner.entries.get(key).map(|entry| entry.state) != Some(State::Terminal) {
            return None;
        }
        let Entry {
            family, terminal, ..
        } = inner.entries.remove(key)?;
        inner.order.retain(|queued| queued != key);
        inner.undelivered = inner.undelivered.saturating_sub(1);
        terminal.map(|terminal| TerminalRecord {
            key: *key,
            family,
            terminal,
        })
    }

    /// Give up an in-flight record without claiming any backend outcome.
    /// Used when a lifecycle ends before the worker confirms what happened.
    pub(crate) fn discard(&self, key: OperationKey) -> bool {
        let Some(mut inner) = self.lock() else {
            return false;
        };
        let Some(entry) = inner.entries.remove(&key) else {
            return false;
        };
        inner.order.retain(|queued| queued != &key);
        if entry.state == State::Terminal {
            inner.undelivered = inner.undelivered.saturating_sub(1);
            inner.diagnostics.dropped_terminals =
                inner.diagnostics.dropped_terminals.saturating_add(1);
        } else {
            inner.pending = inner.pending.saturating_sub(1);
            inner.diagnostics.detached = inner.diagnostics.detached.saturating_add(1);
        }
        true
    }

    /// Drop records through this lifecycle and refuse new admissions to them.
    pub(crate) fn retire_lifecycle(&self, bridge: u64, lifecycle: u64) -> usize {
        let Some(mut inner) = self.lock() else {
            return 0;
        };
        let doomed: Vec<OperationKey> = inner
            .entries
            .iter()
            .filter(|(key, _)| key.bridge == bridge && key.lifecycle <= lifecycle)
            .map(|(key, _)| *key)
            .collect();
        let mut detached = 0;
        for key in doomed {
            if let Some(entry) = inner.entries.remove(&key) {
                if entry.state == State::Terminal {
                    inner.undelivered = inner.undelivered.saturating_sub(1);
                    inner.diagnostics.dropped_terminals =
                        inner.diagnostics.dropped_terminals.saturating_add(1);
                } else {
                    inner.pending = inner.pending.saturating_sub(1);
                    inner.diagnostics.detached = inner.diagnostics.detached.saturating_add(1);
                }
            }
            inner.order.retain(|queued| queued != &key);
            detached += 1;
        }
        let _ = inner
            .retired
            .entry(bridge)
            .and_modify(|retired| *retired = (*retired).max(lifecycle))
            .or_insert(lifecycle);
        detached
    }

    /// Bridge retirement releases every record and resets diagnostics.
    pub(crate) fn retire_bridge(&self, bridge: u64) -> usize {
        let Some(mut inner) = self.lock() else {
            return 0;
        };
        let doomed: Vec<OperationKey> = inner
            .entries
            .keys()
            .filter(|key| key.bridge == bridge)
            .copied()
            .collect();
        let detached = doomed.len();
        for key in doomed {
            if let Some(entry) = inner.entries.remove(&key) {
                if entry.state == State::Terminal {
                    inner.undelivered = inner.undelivered.saturating_sub(1);
                } else {
                    inner.pending = inner.pending.saturating_sub(1);
                }
            }
        }
        inner.order.retain(|queued| queued.bridge != bridge);
        inner.retired.insert(bridge, u64::MAX);
        inner.diagnostics = Diagnostics::default();
        detached
    }

    pub(crate) fn diagnostics(&self) -> Diagnostics {
        self.lock()
            .map(|inner| inner.diagnostics)
            .unwrap_or_default()
    }

    pub(crate) fn note_unknown_event(&self) {
        if let Some(mut inner) = self.lock() {
            inner.diagnostics.unknown_event = inner.diagnostics.unknown_event.saturating_add(1);
        }
    }

    pub(crate) fn reserved(&self) -> usize {
        self.lock()
            .map(|inner| inner.pending + inner.undelivered)
            .unwrap_or(0)
    }

    pub(crate) fn capacity(&self) -> usize {
        self.lock().map(|inner| inner.capacity).unwrap_or(0)
    }
}

/// Bounded, coalesced progress storage. It never competes with terminal slots.
pub(crate) const PROGRESS_CAP: usize = 64;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Reservation {
    Granted,
    Busy,
    Duplicate,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Route {
    Final,
    Duplicate,
    Settled,
    Legacy,
}

/// Fixed allow-listed diagnostic buckets for events the bridge cannot map.
/// The caller's string is never stored, so arbitrary type names cannot grow
/// the ledger.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum UnknownEvent {
    Malformed,
    Unmapped,
    ForeignBridge,
    Other,
}

impl UnknownEvent {
    pub(crate) const COUNT: usize = 4;

    fn index(self) -> usize {
        match self {
            UnknownEvent::Malformed => 0,
            UnknownEvent::Unmapped => 1,
            UnknownEvent::ForeignBridge => 2,
            UnknownEvent::Other => 3,
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct DeliveryDiagnostics {
    pub(crate) delivered: u64,
    pub(crate) duplicate_final: u64,
    pub(crate) refused_busy: u64,
    pub(crate) refused_duplicate: u64,
    pub(crate) ignored_progress: u64,
    pub(crate) dropped_when_full: u64,
    pub(crate) detached: u64,
    pub(crate) unknown: [u64; UnknownEvent::COUNT],
}

impl Default for DeliveryDiagnostics {
    fn default() -> Self {
        Self {
            delivered: 0,
            duplicate_final: 0,
            refused_busy: 0,
            refused_duplicate: 0,
            ignored_progress: 0,
            dropped_when_full: 0,
            detached: 0,
            unknown: [0; UnknownEvent::COUNT],
        }
    }
}

/// Reserved terminal capacity for one command lane.
///
/// `reserved + undelivered <= capacity` at all times. A reservation is taken
/// before an operation has any side effect; a final event replaces it, and the
/// slot is released only when that final record is consumed or retired.
pub(crate) struct Delivery {
    capacity: usize,
    reserved: HashSet<DeliveryKey>,
    undelivered: HashSet<DeliveryKey>,
    settled: VecDeque<DeliveryKey>,
    settled_set: HashSet<DeliveryKey>,
    progress: HashMap<u64, u32>,
    progress_order: VecDeque<u64>,
    overflow_custody: Option<(u64, String)>,
    diagnostics: DeliveryDiagnostics,
}

impl Delivery {
    pub(crate) fn new(capacity: usize) -> Self {
        Self {
            capacity,
            reserved: HashSet::new(),
            undelivered: HashSet::new(),
            settled: VecDeque::new(),
            settled_set: HashSet::new(),
            progress: HashMap::new(),
            progress_order: VecDeque::new(),
            overflow_custody: None,
            diagnostics: DeliveryDiagnostics::default(),
        }
    }

    pub(crate) fn reserve(&mut self, op_id: u64) -> Reservation {
        self.reserve_key(DeliveryKey::Request(op_id))
    }

    pub(crate) fn reserve_key(&mut self, key: DeliveryKey) -> Reservation {
        let occupied = |key| self.reserved.contains(&key) || self.undelivered.contains(&key);
        if occupied(key)
            || matches!(key, DeliveryKey::Request(id) if occupied(DeliveryKey::IndexJob(id)))
        {
            self.diagnostics.refused_duplicate =
                self.diagnostics.refused_duplicate.saturating_add(1);
            return Reservation::Duplicate;
        }
        if self.reserved.len() + self.undelivered.len() >= self.capacity {
            self.diagnostics.refused_busy = self.diagnostics.refused_busy.saturating_add(1);
            return Reservation::Busy;
        }
        self.reserved.insert(key);
        Reservation::Granted
    }

    pub(crate) fn route_final(&mut self, op_id: u64) -> Route {
        self.route_final_key(DeliveryKey::Request(op_id))
    }

    /// Route an op-scoped command event. `Legacy` means the op holds no
    /// reservation, so the caller keeps the old delivery behaviour.
    pub(crate) fn route_final_key(&mut self, key: DeliveryKey) -> Route {
        if self.reserved.remove(&key) {
            self.remove_progress(key);
            self.undelivered.insert(key);
            self.diagnostics.delivered = self.diagnostics.delivered.saturating_add(1);
            return Route::Final;
        }
        if self.undelivered.contains(&key) {
            self.diagnostics.duplicate_final = self.diagnostics.duplicate_final.saturating_add(1);
            return Route::Duplicate;
        }
        if self.settled_set.contains(&key) || matches!(key, DeliveryKey::IndexJob(_)) {
            self.diagnostics.duplicate_final = self.diagnostics.duplicate_final.saturating_add(1);
            return Route::Settled;
        }
        Route::Legacy
    }

    pub(crate) fn is_reserved(&self, op_id: u64) -> bool {
        self.reserved.contains(&DeliveryKey::Request(op_id))
    }

    pub(crate) fn is_undelivered(&self, op_id: u64) -> bool {
        self.is_undelivered_key(DeliveryKey::Request(op_id))
    }

    pub(crate) fn is_undelivered_key(&self, key: DeliveryKey) -> bool {
        self.undelivered.contains(&key)
    }

    /// Release the slot once the final record has been polled. Returns false
    /// for a repeated or foreign call.
    pub(crate) fn consumed(&mut self, op_id: u64) -> bool {
        self.consumed_key(DeliveryKey::Request(op_id))
    }

    pub(crate) fn consumed_key(&mut self, key: DeliveryKey) -> bool {
        if !self.undelivered.remove(&key) {
            return false;
        }
        self.remember_settled(key);
        true
    }

    /// A refused or abandoned operation gives its slot back.
    pub(crate) fn release_reserved(&mut self, op_id: u64) {
        let key = DeliveryKey::Request(op_id);
        if self.reserved.remove(&key) {
            self.remove_progress(key);
            self.diagnostics.detached = self.diagnostics.detached.saturating_add(1);
            self.remember_settled(key);
        }
    }

    pub(crate) fn abandon(&mut self, op_id: u64) {
        self.abandon_key(DeliveryKey::Request(op_id));
    }

    pub(crate) fn abandon_key(&mut self, key: DeliveryKey) {
        let reserved = self.reserved.remove(&key);
        let undelivered = self.undelivered.remove(&key);
        self.remove_progress(key);
        if reserved || undelivered {
            self.diagnostics.detached = self.diagnostics.detached.saturating_add(1);
            self.remember_settled(key);
        }
    }

    pub(crate) fn note_progress(&mut self, op_id: u64) -> bool {
        if !self.reserved.contains(&DeliveryKey::Request(op_id)) {
            self.diagnostics.ignored_progress = self.diagnostics.ignored_progress.saturating_add(1);
            return false;
        }
        if let Some(count) = self.progress.get_mut(&op_id) {
            *count = count.saturating_add(1);
            return true;
        }
        while self.progress.len() >= PROGRESS_CAP {
            let Some(oldest) = self.progress_order.pop_front() else {
                break;
            };
            self.progress.remove(&oldest);
        }
        if self.progress.len() >= PROGRESS_CAP {
            return false;
        }
        self.progress.insert(op_id, 1);
        self.progress_order.push_back(op_id);
        true
    }

    pub(crate) fn progress_of(&self, op_id: u64) -> Option<u32> {
        self.progress.get(&op_id).copied()
    }

    pub(crate) fn progress_len(&self) -> usize {
        self.progress.len()
    }

    pub(crate) fn note_unknown_event(&mut self, kind: UnknownEvent) {
        let count = &mut self.diagnostics.unknown[kind.index()];
        *count = count.saturating_add(1);
    }

    /// Classify an arbitrary label into the fixed buckets without retaining it.
    pub(crate) fn note_unknown_event_name(&mut self, name: &str) {
        let kind = if name.is_empty() {
            UnknownEvent::Malformed
        } else if name.starts_with("op_") {
            UnknownEvent::Unmapped
        } else {
            UnknownEvent::Other
        };
        self.note_unknown_event(kind);
    }

    pub(crate) fn note_dropped_when_full(&mut self) {
        self.diagnostics.dropped_when_full = self.diagnostics.dropped_when_full.saturating_add(1);
    }

    pub(crate) fn retain_overflow_custody(&mut self, generation: u64, event: String) {
        if self.overflow_custody.as_ref().is_none_or(|(saved, _)| generation > *saved) {
            self.overflow_custody = Some((generation, event));
        }
    }

    pub(crate) fn take_overflow_custody(&mut self) -> Option<String> {
        self.overflow_custody.take().map(|(_, event)| event)
    }

    /// Bridge retirement releases every reservation and resets the buckets.
    pub(crate) fn retire(&mut self) {
        self.reserved.clear();
        self.undelivered.clear();
        self.settled.clear();
        self.settled_set.clear();
        self.progress.clear();
        self.progress_order.clear();
        self.overflow_custody = None;
        self.diagnostics = DeliveryDiagnostics::default();
    }

    pub(crate) fn reserved(&self) -> usize {
        self.reserved.len()
    }

    pub(crate) fn undelivered(&self) -> usize {
        self.undelivered.len()
    }

    pub(crate) fn capacity(&self) -> usize {
        self.capacity
    }

    pub(crate) fn diagnostics(&self) -> &DeliveryDiagnostics {
        &self.diagnostics
    }

    fn remove_progress(&mut self, key: DeliveryKey) {
        if let DeliveryKey::Request(op_id) = key {
            if self.progress.remove(&op_id).is_some() {
                self.progress_order.retain(|queued| *queued != op_id);
            }
        }
    }

    fn remember_settled(&mut self, key: DeliveryKey) {
        while self.settled.len() >= self.capacity {
            let Some(oldest) = self.settled.pop_front() else {
                break;
            };
            self.settled_set.remove(&oldest);
        }
        if self.settled_set.insert(key) {
            self.settled.push_back(key);
        }
    }
}

struct GuardInner {
    ledger: Ledger,
    key: OperationKey,
    family: Family,
    finished: AtomicBool,
}

/// Owns the single terminal transition for one admitted operation. Clones
/// share the same once flag; the last clone dropped without a terminal
/// settles the reservation as a panic so capacity and outcome are not lost.
pub(crate) struct CompletionGuard(Arc<GuardInner>);

impl Clone for CompletionGuard {
    fn clone(&self) -> Self {
        Self(Arc::clone(&self.0))
    }
}

impl CompletionGuard {
    pub(crate) fn key(&self) -> OperationKey {
        self.0.key
    }

    pub(crate) fn finish(&self, terminal: Terminal) -> Settlement {
        if self.0.finished.swap(true, Ordering::SeqCst) {
            self.0.ledger.note_duplicate();
            return Settlement::Duplicate;
        }
        self.0.ledger.settle(self.0.key, self.0.family, terminal)
    }
    pub(crate) fn finish_typed(&self) -> Settlement {
        self.finish_typed_as(Terminal::Succeeded)
    }

    /// The typed family event carries this terminal, so no generic envelope
    /// follows and the record is released.
    pub(crate) fn finish_typed_as(&self, terminal: Terminal) -> Settlement {
        let settlement = self.finish(terminal);
        if settlement == Settlement::Won {
            let _ = self.0.ledger.take_terminal(&self.0.key);
        }
        settlement
    }

    /// Release the record without a terminal: the lifecycle ended before the
    /// worker confirmed its effect, so no outcome can be claimed.
    pub(crate) fn detach(&self) -> bool {
        if self.0.finished.swap(true, Ordering::SeqCst) {
            return false;
        }
        self.0.ledger.discard(self.0.key)
    }
}

impl Drop for GuardInner {
    fn drop(&mut self) {
        if !self.finished.swap(true, Ordering::SeqCst) {
            self.ledger
                .settle(self.key, self.family, Terminal::Panicked);
        }
    }
}

#[cfg(test)]
mod tests {
    use std::sync::{Arc, Barrier};
    use std::thread;

    use super::*;

    fn ledger(capacity: usize) -> Ledger {
        Ledger::new(capacity)
    }

    fn admit(ledger: &Ledger, key: OperationKey, family: Family) -> CompletionGuard {
        match ledger.admit(key, family) {
            Admission::Accepted(guard) => guard,
            Admission::Refused(refusal) => panic!("unexpected refusal: {refusal:?}"),
        }
    }

    #[test]
    fn family_and_category_labels_are_a_closed_allow_list() {
        for family in Family::ALL {
            assert_eq!(Family::from_label(family.label()), Some(family));
        }
        for category in Category::ALL {
            assert_eq!(Category::from_label(category.label()), Some(category));
        }
        assert_eq!(Family::from_label("attacker-controlled free text"), None);
        assert_eq!(Category::from_label("upstream error: secret URL"), None);
    }

    #[test]
    fn the_generic_envelope_carries_only_allow_listed_labels() {
        let key = OperationKey::new(3, 4, 17);
        let failed = TerminalRecord {
            key,
            family: Family::RoomWidgets,
            terminal: Terminal::Failed(Category::Network),
        };
        assert_eq!(
            failed.generic_exception_json(),
            Some(json!({
                "type": "op_outcome",
                "op_id": 17,
                "lifecycle": 4,
                "family": "room_widgets",
                "outcome": "failed",
                "category": "network",
            }))
        );
        let cancelled = TerminalRecord {
            key,
            family: Family::Media,
            terminal: Terminal::Cancelled,
        };
        let payload = cancelled.generic_exception_json().expect("envelope");
        assert_eq!(payload["outcome"], "cancelled");
        assert!(payload.get("category").is_none());
        let succeeded = TerminalRecord {
            key,
            family: Family::Media,
            terminal: Terminal::Succeeded,
        };
        assert!(succeeded.generic_exception_json().is_none());
    }

    #[derive(Clone, Copy, Debug)]
    enum Action {
        Progress,
        Indeterminate,
        Cancel,
        Succeed,
        Fail,
        CancelTerminal,
        Panic,
    }

    fn drive(
        ledger: &Ledger,
        guard: &CompletionGuard,
        key: &OperationKey,
        action: Action,
    ) -> (State, bool) {
        let accepted = match action {
            Action::Progress => ledger.note_progress(key),
            Action::Indeterminate => ledger.mark_indeterminate(key),
            Action::Cancel => ledger.request_cancel(key),
            Action::Succeed => guard.finish(Terminal::Succeeded) == Settlement::Won,
            Action::Fail => guard.finish(Terminal::Failed(Category::Network)) == Settlement::Won,
            Action::CancelTerminal => guard.finish(Terminal::Cancelled) == Settlement::Won,
            Action::Panic => guard.finish(Terminal::Panicked) == Settlement::Won,
        };
        (
            ledger.state(key).expect("operation remains tracked"),
            accepted,
        )
    }

    fn reach(ledger: &Ledger, guard: &CompletionGuard, key: &OperationKey, state: State) {
        match state {
            State::Pending => {}
            State::Indeterminate => {
                assert!(ledger.mark_indeterminate(key));
            }
            State::CancelRequested => {
                assert!(ledger.request_cancel(key));
            }
            State::Terminal => {
                assert_eq!(guard.finish(Terminal::Succeeded), Settlement::Won);
            }
        }
        assert_eq!(ledger.state(key), Some(state));
    }

    #[test]
    fn state_transition_table_matches_the_contract() {
        use Action::{Cancel, CancelTerminal, Fail, Indeterminate, Panic, Progress, Succeed};
        use State::{
            CancelRequested, Indeterminate as IndeterminateState, Pending,
            Terminal as TerminalState,
        };
        let table = [
            (Pending, Progress, Pending, true),
            (Pending, Indeterminate, IndeterminateState, true),
            (Pending, Cancel, CancelRequested, true),
            (Pending, Succeed, TerminalState, true),
            (Pending, Fail, TerminalState, true),
            (IndeterminateState, Progress, IndeterminateState, false),
            (IndeterminateState, Indeterminate, IndeterminateState, false),
            (IndeterminateState, Cancel, CancelRequested, true),
            (IndeterminateState, Succeed, TerminalState, true),
            (CancelRequested, Progress, CancelRequested, false),
            (CancelRequested, Indeterminate, CancelRequested, false),
            (CancelRequested, Cancel, CancelRequested, false),
            (CancelRequested, Succeed, TerminalState, true),
            (CancelRequested, CancelTerminal, TerminalState, true),
            (TerminalState, Progress, TerminalState, false),
            (TerminalState, Indeterminate, TerminalState, false),
            (TerminalState, Cancel, TerminalState, false),
            (TerminalState, Succeed, TerminalState, false),
            (TerminalState, Panic, TerminalState, false),
        ];
        for (index, (start, action, expected, accepted)) in table.into_iter().enumerate() {
            let ledger = ledger(4);
            let key = OperationKey::new(1, 1, index as u64 + 1);
            let guard = admit(&ledger, key, Family::Generic);
            reach(&ledger, &guard, &key, start);
            let (state, got_accepted) = drive(&ledger, &guard, &key, action);
            assert_eq!(state, expected, "row {index}: {start:?} + {action:?}");
            assert_eq!(
                got_accepted, accepted,
                "row {index}: {start:?} + {action:?}"
            );
        }
    }

    #[test]
    fn cancel_before_the_worker_starts_settles_cancelled_once() {
        let ledger = ledger(2);
        let key = OperationKey::new(1, 1, 301);
        let guard = admit(&ledger, key, Family::Media);
        assert!(ledger.request_cancel(&key));
        assert_eq!(ledger.state(&key), Some(State::CancelRequested));
        assert_eq!(guard.finish(Terminal::Cancelled), Settlement::Won);
        assert_eq!(guard.finish(Terminal::Cancelled), Settlement::Duplicate);
        let record = ledger.poll_terminal().expect("one cancellation");
        assert_eq!(record.terminal, Terminal::Cancelled);
        assert!(ledger.poll_terminal().is_none());
    }

    #[test]
    fn a_repeated_cancel_request_is_idempotent_and_cannot_displace_a_completion() {
        let ledger = ledger(2);
        let key = OperationKey::new(1, 1, 302);
        let guard = admit(&ledger, key, Family::Media);
        assert!(ledger.request_cancel(&key));
        assert!(!ledger.request_cancel(&key));
        assert_eq!(guard.finish(Terminal::Succeeded), Settlement::Won);
        assert!(!ledger.request_cancel(&key), "a finished operation cannot be cancelled");
        let record = ledger.poll_terminal().expect("the completion won");
        assert_eq!(record.terminal, Terminal::Succeeded);
    }

    #[test]
    fn a_cancel_requested_before_a_failure_reports_the_failure() {
        let ledger = ledger(2);
        let key = OperationKey::new(1, 1, 303);
        let guard = admit(&ledger, key, Family::Media);
        assert!(ledger.request_cancel(&key));
        assert_eq!(
            guard.finish(Terminal::Failed(Category::Storage)),
            Settlement::Won
        );
        assert_eq!(guard.finish(Terminal::Cancelled), Settlement::Duplicate);
        let record = ledger.poll_terminal().expect("the failure won");
        assert_eq!(record.terminal, Terminal::Failed(Category::Storage));
    }

    #[test]
    fn retiring_a_lifecycle_detaches_a_cancel_requested_operation() {
        let ledger = ledger(2);
        let key = OperationKey::new(7, 2, 304);
        let guard = admit(&ledger, key, Family::Export);
        assert!(ledger.request_cancel(&key));
        assert_eq!(ledger.retire_lifecycle(7, 2), 1);
        assert_eq!(ledger.state(&key), None);
        assert_eq!(guard.finish(Terminal::Cancelled), Settlement::Stale);
        assert_eq!(ledger.reserved(), 0);
        assert!(ledger.poll_terminal().is_none());
    }

    #[test]
    fn duplicate_finish_is_a_safe_no_op_with_bounded_diagnostics() {
        let ledger = ledger(4);
        let key = OperationKey::new(1, 1, 7);
        let guard = admit(&ledger, key, Family::Media);
        assert_eq!(guard.finish(Terminal::Succeeded), Settlement::Won);
        assert_eq!(
            guard.finish(Terminal::Failed(Category::Network)),
            Settlement::Duplicate
        );
        assert_eq!(
            guard.clone().finish(Terminal::Panicked),
            Settlement::Duplicate
        );
        assert_eq!(ledger.diagnostics().duplicate_terminal, 2);
        let record = ledger.poll_terminal().expect("one terminal");
        assert_eq!(record.terminal, Terminal::Succeeded);
        assert!(ledger.poll_terminal().is_none());
    }

    #[test]
    fn a_retired_lifecycle_and_a_reused_bridge_cannot_settle_another_operation() {
        let ledger = ledger(8);
        let old = OperationKey::new(11, 1, 5);
        let old_guard = admit(&ledger, old, Family::Media);
        assert_eq!(ledger.retire_lifecycle(11, 1), 1);
        assert_eq!(ledger.state(&old), None);
        assert_eq!(old_guard.finish(Terminal::Succeeded), Settlement::Stale);
        assert!(matches!(
            ledger.admit(OperationKey::new(11, 1, 6), Family::Media),
            Admission::Refused(Refusal::Retired)
        ));

        let next = OperationKey::new(11, 2, 5);
        let next_guard = admit(&ledger, next, Family::Media);
        assert_eq!(
            ledger.settle_event(old, Family::Media, Terminal::Failed(Category::Network)),
            Settlement::Stale
        );
        assert_eq!(ledger.state(&next), Some(State::Pending));
        assert_eq!(
            ledger.settle_event(next, Family::Gifs, Terminal::Failed(Category::Network)),
            Settlement::ForeignFamily
        );
        assert_eq!(ledger.state(&next), Some(State::Pending));
        assert_eq!(
            next_guard.finish(Terminal::Failed(Category::Timeout)),
            Settlement::Won
        );
        assert_eq!(ledger.diagnostics().foreign_family, 1);

        let reused = OperationKey::new(12, 2, 5);
        let reused_guard = admit(&ledger, reused, Family::Media);
        assert_eq!(
            ledger.settle_event(old, Family::Media, Terminal::Succeeded),
            Settlement::Stale
        );
        assert_eq!(ledger.state(&reused), Some(State::Pending));
        assert_eq!(reused_guard.finish(Terminal::Cancelled), Settlement::Won);
    }

    #[test]
    fn correlated_spawn_typed_success_releases_its_slot_without_a_generic_terminal() {
        let ledger = ledger(2);
        let key = OperationKey::new(1, 1, 10);
        let guard = admit(&ledger, key, Family::Generic);
        assert_eq!(guard.finish_typed(), Settlement::Won);
        assert_eq!(ledger.state(&key), None);
        assert_eq!(ledger.reserved(), 0);
        assert!(ledger.poll_terminal().is_none());
    }

    #[test]
    fn a_typed_cancellation_and_a_detach_release_the_slot_without_a_generic_terminal() {
        let ledger = ledger(4);
        let cancelled = OperationKey::new(1, 1, 30);
        let guard = admit(&ledger, cancelled, Family::Search);
        assert_eq!(
            guard.finish_typed_as(Terminal::Cancelled),
            Settlement::Won
        );
        assert_eq!(ledger.state(&cancelled), None);
        assert!(ledger.poll_terminal().is_none());
        assert_eq!(ledger.reserved(), 0);

        let detached = OperationKey::new(1, 1, 31);
        let guard = admit(&ledger, detached, Family::Search);
        assert!(guard.detach());
        assert!(!guard.detach(), "a detached guard settles once");
        assert_eq!(ledger.state(&detached), None);
        assert!(ledger.poll_terminal().is_none());
        assert_eq!(ledger.reserved(), 0);
        assert_eq!(ledger.diagnostics().detached, 1);
    }

    #[test]
    fn dropping_a_guard_before_spawn_settles_the_reservation_as_a_panic() {
        let ledger = ledger(2);
        let key = OperationKey::new(1, 1, 9);
        let guard = admit(&ledger, key, Family::Background);
        drop(guard);
        assert_eq!(ledger.state(&key), Some(State::Terminal));
        let record = ledger.poll_terminal().expect("panic settled the record");
        assert_eq!(record.terminal, Terminal::Panicked);
        assert_eq!(
            record.generic_exception_json().expect("envelope")["outcome"],
            "panicked"
        );
        assert_eq!(ledger.reserved(), 0);
    }

    #[test]
    fn simultaneous_completion_race_has_exactly_one_winner() {
        const RACERS: usize = 4;
        let ledger = ledger(4);
        let key = OperationKey::new(2, 3, 41);
        let guard = admit(&ledger, key, Family::Media);
        let barrier = Arc::new(Barrier::new(RACERS));
        let terminals = [
            Terminal::Succeeded,
            Terminal::Failed(Category::Network),
            Terminal::Cancelled,
            Terminal::Panicked,
        ];
        let mut racers = Vec::new();
        for terminal in terminals {
            let guard = guard.clone();
            let barrier = Arc::clone(&barrier);
            racers.push(thread::spawn(move || {
                barrier.wait();
                guard.finish(terminal)
            }));
        }
        let results: Vec<Settlement> = racers
            .into_iter()
            .map(|racer| racer.join().expect("racer"))
            .collect();
        assert_eq!(results.iter().filter(|r| **r == Settlement::Won).count(), 1);
        assert_eq!(
            results
                .iter()
                .filter(|r| **r == Settlement::Duplicate)
                .count(),
            RACERS - 1
        );
        assert_eq!(ledger.diagnostics().duplicate_terminal as usize, RACERS - 1);
        assert_eq!(ledger.state(&key), Some(State::Terminal));
        assert!(ledger.poll_terminal().is_some());
        assert!(ledger.poll_terminal().is_none());
    }

    #[test]
    fn admission_refuses_before_effects_and_holds_the_slot_through_indeterminate() {
        let ledger = ledger(2);
        let first = OperationKey::new(1, 1, 1);
        let second = OperationKey::new(1, 1, 2);
        let third = OperationKey::new(1, 1, 3);
        let first_guard = admit(&ledger, first, Family::Media);
        let _second_guard = admit(&ledger, second, Family::Media);
        assert_eq!(ledger.reserved(), 2);
        assert!(matches!(
            ledger.admit(third, Family::Media),
            Admission::Refused(Refusal::Busy)
        ));
        assert_eq!(ledger.state(&third), None, "a refusal creates no record");

        assert!(ledger.mark_indeterminate(&first));
        assert!(matches!(
            ledger.admit(third, Family::Media),
            Admission::Refused(Refusal::Busy)
        ));
        assert_eq!(first_guard.finish(Terminal::Succeeded), Settlement::Won);
        assert!(matches!(
            ledger.admit(third, Family::Media),
            Admission::Refused(Refusal::Busy)
        ));
        assert!(ledger.take_terminal(&first).is_some());
        let third_guard = admit(&ledger, third, Family::Media);
        assert_eq!(third_guard.finish(Terminal::Succeeded), Settlement::Won);
        assert_eq!(ledger.diagnostics().refused_busy, 3);
    }

    #[test]
    fn duplicate_admission_of_one_key_is_refused_without_a_second_record() {
        let ledger = ledger(4);
        let key = OperationKey::new(1, 1, 20);
        let _guard = admit(&ledger, key, Family::Media);
        assert!(matches!(
            ledger.admit(key, Family::Gifs),
            Admission::Refused(Refusal::Duplicate)
        ));
        assert_eq!(ledger.reserved(), 1);
        assert_eq!(ledger.diagnostics().refused_duplicate, 1);
    }

    #[test]
    fn retirement_releases_capacity_and_resets_bridge_diagnostics() {
        let ledger = ledger(2);
        let first = OperationKey::new(5, 1, 1);
        let second = OperationKey::new(5, 2, 2);
        let first_guard = admit(&ledger, first, Family::Media);
        let second_guard = admit(&ledger, second, Family::Media);
        assert_eq!(first_guard.finish(Terminal::Succeeded), Settlement::Won);
        assert_eq!(ledger.retire_lifecycle(5, 2), 2);
        assert_eq!(ledger.reserved(), 0);
        assert_eq!(second_guard.finish(Terminal::Succeeded), Settlement::Stale);
        assert!(
            ledger.poll_terminal().is_none(),
            "retirement drops the terminal"
        );
        let third = OperationKey::new(5, 3, 3);
        let third_guard = admit(&ledger, third, Family::Media);
        assert_eq!(ledger.diagnostics().detached, 1);
        assert_eq!(ledger.diagnostics().dropped_terminals, 1);
        assert_eq!(ledger.retire_bridge(5), 1);
        assert_eq!(ledger.reserved(), 0);
        assert_eq!(ledger.diagnostics(), Diagnostics::default());
        assert!(matches!(
            ledger.admit(third, Family::Media),
            Admission::Refused(Refusal::Retired)
        ));
        let replacement = OperationKey::new(6, 3, 3);
        let _replacement_guard = admit(&ledger, replacement, Family::Media);
        assert_eq!(third_guard.finish(Terminal::Succeeded), Settlement::Stale);
        assert_eq!(ledger.state(&replacement), Some(State::Pending));
    }

    #[test]
    fn zero_operation_id_is_refused_without_reserving_capacity() {
        let ledger = ledger(1);
        assert!(matches!(
            ledger.admit(OperationKey::new(5, 1, 0), Family::Media),
            Admission::Refused(Refusal::Invalid)
        ));
        assert_eq!(ledger.reserved(), 0);
    }

    #[test]
    fn a_poisoned_ledger_refuses_admission_instead_of_reporting_success() {
        let ledger = ledger(4);
        let poisoned = ledger.clone();
        let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            let _guard = poisoned.inner.state.lock().expect("fresh mutex");
            panic!("poison the ledger for the test");
        }));
        assert!(ledger.is_poisoned());
        assert!(matches!(
            ledger.admit(OperationKey::new(1, 1, 1), Family::Media),
            Admission::Refused(Refusal::Poisoned)
        ));
        assert_eq!(ledger.state(&OperationKey::new(1, 1, 1)), None);
    }

    #[test]
    fn unknown_events_are_counted_without_storing_their_text() {
        let ledger = ledger(4);
        ledger.note_unknown_event();
        ledger.note_unknown_event();
        assert_eq!(ledger.diagnostics().unknown_event, 2);
        assert_eq!(Family::from_label("unknown"), None);
        assert_eq!(Category::from_label("unknown"), Some(Category::Unknown));
    }

    fn shuffled(ids: &[u64]) -> Vec<u64> {
        let mut order = ids.to_vec();
        order.sort_by_key(|id| id.wrapping_mul(2_654_435_761) % 1_009);
        order
    }

    #[test]
    fn the_index_start_and_job_have_independent_bounded_terminal_custody() {
        let ledger = ledger(2);
        let request = OperationKey::new(1, 1, 42);
        let job = OperationKey::index_job(1, 1, 42);
        let request_guard = admit(&ledger, request, Family::Search);
        let job_guard = admit(&ledger, job, Family::Search);
        assert_eq!(ledger.reserved(), 2);
        assert!(matches!(ledger.admit(OperationKey::new(1, 1, 43), Family::Search),
            Admission::Refused(Refusal::Busy)));

        let mut delivery = Delivery::new(2);
        let request_key = DeliveryKey::from_event(&json!({
            "type": "search_index_control", "op_id": 42, "job_op_id": 42,
        })).expect("request key");
        let job_key = DeliveryKey::from_event(&json!({
            "type": "search_index_all", "op_id": 42, "job_op_id": 42,
            "operation_scope": "index_job",
        })).expect("job key");
        assert_eq!(request_key, request.delivery_key());
        assert_eq!(job_key, job.delivery_key());
        assert_eq!(delivery.reserve_key(request_key), Reservation::Granted);
        assert_eq!(delivery.reserve_key(job_key), Reservation::Granted);
        assert_eq!(delivery.reserve(43), Reservation::Busy);
        assert_eq!(request_guard.finish_typed(), Settlement::Won);
        assert_eq!(ledger.state(&job), Some(State::Pending));
        assert_eq!(delivery.route_final_key(request_key), Route::Final);
        assert_eq!(delivery.route_final_key(request_key), Route::Duplicate);
        assert!(delivery.consumed_key(request_key));
        assert_eq!(delivery.reserved(), 1);
        assert_eq!(delivery.reserve(42), Reservation::Duplicate);
        assert_eq!(delivery.route_final_key(request_key), Route::Settled);

        assert_eq!(job_guard.finish(Terminal::Panicked), Settlement::Won);
        let record = ledger.take_terminal(&job).expect("job terminal");
        assert_eq!(DeliveryKey::from_event(&record.generic_exception_json().expect("panic payload")), Some(job_key));
        assert_eq!(delivery.route_final_key(job_key), Route::Final);
        assert!(delivery.is_undelivered_key(job_key));
        assert!(!delivery.consumed_key(request_key));
        assert!(delivery.consumed_key(job_key));
        assert_eq!(delivery.route_final_key(job_key), Route::Settled);
        assert_eq!(ledger.reserved(), 0);
        assert_eq!(delivery.reserved() + delivery.undelivered(), 0);
        assert_eq!(delivery.reserve(43), Reservation::Granted);
    }

    #[test]
    fn delivery_full_budget_survives_a_progress_flood_and_refuses_a_new_start() {
        let capacity = DEFAULT_CAPACITY;
        let mut delivery = Delivery::new(capacity);
        let ids: Vec<u64> = (1..=capacity as u64).collect();
        for id in &ids {
            assert_eq!(delivery.reserve(*id), Reservation::Granted, "{id}");
        }
        assert_eq!(delivery.reserve(capacity as u64 + 1), Reservation::Busy);
        assert_eq!(delivery.reserve(ids[0]), Reservation::Duplicate);
        assert_eq!(delivery.diagnostics().refused_busy, 1);
        assert_eq!(delivery.diagnostics().refused_duplicate, 1);
        assert_eq!(delivery.reserved(), capacity);
        assert_eq!(delivery.undelivered(), 0);

        for _ in 0..1_000 {
            assert!(delivery.note_progress(ids[0]));
        }
        assert_eq!(
            delivery.progress_of(ids[0]),
            Some(1_000),
            "progress coalesces"
        );
        assert_eq!(delivery.progress_len(), 1);
        for id in &ids[1..] {
            assert!(delivery.note_progress(*id));
        }
        assert_eq!(
            delivery.progress_len(),
            PROGRESS_CAP,
            "progress storage stays bounded"
        );
        assert_eq!(
            delivery.reserve(capacity as u64 + 1),
            Reservation::Busy,
            "progress never frees a terminal reservation"
        );
        assert_eq!(delivery.reserved() + delivery.undelivered(), capacity);

        let order = shuffled(&ids);
        for id in &order {
            assert_eq!(delivery.route_final(*id), Route::Final);
        }
        assert_eq!(delivery.reserved(), 0);
        assert_eq!(delivery.undelivered(), capacity);
        assert_eq!(delivery.progress_len(), 0);
        assert_eq!(
            delivery.route_final(order[0]),
            Route::Duplicate,
            "a second final for an undelivered op is dropped"
        );
        assert_eq!(
            delivery.reserve(capacity as u64 + 1),
            Reservation::Busy,
            "undelivered finals keep their slots until consumed"
        );
    }

    #[test]
    fn correlated_spawn_release_keeps_an_already_routed_final() {
        let mut delivery = Delivery::new(2);
        assert_eq!(delivery.reserve(1), Reservation::Granted);
        assert_eq!(delivery.route_final(1), Route::Final);
        delivery.release_reserved(1);
        assert_eq!(delivery.undelivered(), 1, "a routed final is not abandoned");
        assert!(delivery.consumed(1));

        assert_eq!(delivery.reserve(2), Reservation::Granted);
        delivery.release_reserved(2);
        assert_eq!(delivery.reserved(), 0);
        assert!(!delivery.consumed(2));
    }

    #[test]
    fn delivery_terminal_outcomes_are_pollable_once_and_re_admitted_after_consume() {
        let capacity = DEFAULT_CAPACITY;
        let mut delivery = Delivery::new(capacity);
        let ids: Vec<u64> = (1..=capacity as u64).collect();
        for id in &ids {
            assert_eq!(delivery.reserve(*id), Reservation::Granted);
        }
        for id in shuffled(&ids) {
            assert_eq!(delivery.route_final(id), Route::Final);
        }
        for id in shuffled(&ids) {
            assert!(delivery.consumed(id), "{id} polled once");
            assert!(!delivery.consumed(id), "{id} polled twice");
            assert!(delivery.reserved() + delivery.undelivered() <= capacity);
        }
        assert_eq!(delivery.undelivered(), 0);
        assert_eq!(delivery.route_final(ids[0]), Route::Settled);

        for id in 1_000..1_000 + capacity as u64 {
            assert_eq!(delivery.reserve(id), Reservation::Granted);
        }
        assert_eq!(
            delivery.reserve(2_000),
            Reservation::Busy,
            "the budget is reusable only after a terminal is consumed"
        );
        assert_eq!(delivery.diagnostics().delivered, capacity as u64);
        assert_eq!(delivery.diagnostics().duplicate_final, 1);
        delivery.retire();
        assert_eq!(delivery.reserved(), 0);
        assert_eq!(delivery.undelivered(), 0);
        assert_eq!(delivery.progress_len(), 0);
        assert_eq!(delivery.diagnostics(), &DeliveryDiagnostics::default());
    }

    #[test]
    fn delivery_unknown_event_diagnostics_have_fixed_cardinality() {
        let mut delivery = Delivery::new(4);
        for index in 0..10_000u32 {
            delivery.note_unknown_event_name(&format!("attacker-type-{index}"));
        }
        assert_eq!(
            delivery.diagnostics().unknown[UnknownEvent::Other.index()],
            10_000
        );
        delivery.note_unknown_event_name("");
        delivery.note_unknown_event_name("op_unmapped");
        delivery.note_unknown_event(UnknownEvent::ForeignBridge);
        assert_eq!(
            delivery.diagnostics().unknown[UnknownEvent::Malformed.index()],
            1
        );
        assert_eq!(
            delivery.diagnostics().unknown[UnknownEvent::Unmapped.index()],
            1
        );
        assert_eq!(
            delivery.diagnostics().unknown[UnknownEvent::ForeignBridge.index()],
            1
        );
        assert_eq!(delivery.diagnostics().unknown.len(), UnknownEvent::COUNT);
        assert_eq!(
            delivery.diagnostics().unknown.iter().sum::<u64>(),
            10_003,
            "labels are bucketed, never stored"
        );
        delivery.retire();
        assert_eq!(delivery.diagnostics().unknown, [0; UnknownEvent::COUNT]);
    }

    #[test]
    fn every_migrated_family_drops_its_terminal_after_lifecycle_retirement() {
        let families = [
            Family::Media,
            Family::Rooms,
            Family::RoomWidgets,
            Family::Search,
        ];
        for (index, family) in families.into_iter().enumerate() {
            let ledger = Ledger::new(8);
            let key = OperationKey::new(1, 7, 9_000 + index as u64);
            let guard = admit(&ledger, key, family);
            assert_eq!(ledger.retire_lifecycle(1, 7), 1);
            assert_eq!(
                guard.finish(Terminal::Failed(Category::Network)),
                Settlement::Stale,
                "{family:?} settled a retired lifecycle",
            );
            assert_eq!(ledger.poll_terminal(), None, "{family:?} delivered a stale terminal");
            assert_eq!(ledger.reserved(), 0, "{family:?} kept a slot");
        }
    }
}
