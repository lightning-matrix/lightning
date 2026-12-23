use std::collections::{HashMap, HashSet};
use std::sync::{
    atomic::{AtomicU64, Ordering},
    Arc, Mutex, MutexGuard,
};
use std::time::Duration;

use matrix_sdk_ui::{
    eyeball_im::{Vector, VectorDiff},
    timeline::TimelineItem,
};
use tokio::sync::{oneshot, watch};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum RowKind {
    Virtual,
    OwnLocal,
    OwnRemote,
    Other,
}

pub(crate) trait OrderedRow: Clone {
    fn row_id(&self) -> String;
    fn row_kind(&self) -> RowKind;
}

impl OrderedRow for Arc<TimelineItem> {
    fn row_id(&self) -> String {
        self.unique_id().0.clone()
    }

    fn row_kind(&self) -> RowKind {
        match self.as_event() {
            None => RowKind::Virtual,
            Some(event) if !event.is_own() => RowKind::Other,
            Some(event) if event.is_local_echo() => RowKind::OwnLocal,
            Some(_) => RowKind::OwnRemote,
        }
    }
}

/// Translates SDK timeline diffs into the order rows are shown in.
///
/// The send queue files each sent event into the event cache at once, and a
/// later sync carrying only our own events moves the echo it repeats to the
/// back (matrix-sdk 0.20 `filter_duplicate_events` never treats own-only
/// batches as duplicates), past anything we sent after it. An own event the
/// SDK removes and re-adds in one batch therefore keeps its row when only our
/// own or virtual rows lie between the two places.
pub(crate) struct SendOrder {
    sdk: Vec<String>,
    shown: Vec<(String, RowKind)>,
    aligned: bool,
    lost: bool,
}

impl SendOrder {
    pub(crate) fn new<T: OrderedRow>(items: &Vector<T>) -> Self {
        let mut order = Self { sdk: Vec::new(), shown: Vec::new(), aligned: true, lost: false };
        order.reset(items);
        order
    }

    fn reset<T: OrderedRow>(&mut self, items: &Vector<T>) {
        self.shown = items.iter().map(|item| (item.row_id(), item.row_kind())).collect();
        self.sdk = self.shown.iter().map(|(id, _)| id.clone()).collect();
        self.aligned = true;
        self.lost = false;
    }

    fn shown_at(&self, id: &str) -> usize {
        self.shown.iter().position(|(shown, _)| shown == id).unwrap_or(self.shown.len())
    }

    fn display_of(&self, sdk_index: usize) -> usize {
        if self.aligned {
            return sdk_index;
        }
        match self.sdk.get(sdk_index) {
            Some(id) => self.shown_at(id),
            None => self.shown.len(),
        }
    }

    pub(crate) fn translate<T: OrderedRow>(
        &mut self,
        diffs: Vec<VectorDiff<T>>,
    ) -> Vec<VectorDiff<T>> {
        let mut out = Vec::with_capacity(diffs.len());
        let mut ghosts = HashSet::new();
        for diff in diffs {
            if self.lost {
                match &diff {
                    VectorDiff::Reset { values } => self.reset(values),
                    VectorDiff::Clear => self.reset(&Vector::<T>::new()),
                    _ => {}
                }
                out.push(diff);
                continue;
            }
            self.step(diff, &mut ghosts, &mut out);
        }
        if !self.lost {
            for id in ghosts {
                let at = self.shown_at(&id);
                self.shown.remove(at);
                out.push(VectorDiff::Remove { index: at });
            }
            if !self.aligned {
                self.aligned = self.shown.len() == self.sdk.len()
                    && self.shown.iter().zip(&self.sdk).all(|((shown, _), sdk)| shown == sdk);
            }
        }
        out
    }

    fn step<T: OrderedRow>(
        &mut self,
        diff: VectorDiff<T>,
        ghosts: &mut HashSet<String>,
        out: &mut Vec<VectorDiff<T>>,
    ) {
        let len = self.sdk.len();
        match diff {
            VectorDiff::Append { values } => {
                for value in values.iter() {
                    self.sdk.push(value.row_id());
                    self.shown.push((value.row_id(), value.row_kind()));
                }
                out.push(VectorDiff::Append { values });
            }
            VectorDiff::PushFront { value } => {
                self.sdk.insert(0, value.row_id());
                self.shown.insert(0, (value.row_id(), value.row_kind()));
                out.push(VectorDiff::PushFront { value });
            }
            VectorDiff::PushBack { value } => self.insert(len, value, true, ghosts, out),
            VectorDiff::Insert { index, value } if index <= len => {
                self.insert(index, value, false, ghosts, out);
            }
            VectorDiff::Set { index, value } if index < len => {
                let at = self.display_of(index);
                self.sdk[index] = value.row_id();
                match self.shown.get_mut(at) {
                    Some(slot) => *slot = (value.row_id(), value.row_kind()),
                    None => self.lost = true,
                }
                out.push(VectorDiff::Set { index: at, value });
            }
            VectorDiff::Remove { index } if index < len => {
                if let Some(at) = self.remove(index, ghosts) {
                    out.push(VectorDiff::Remove { index: at });
                }
            }
            VectorDiff::PopFront if len > 0 => {
                if let Some(at) = self.remove(0, ghosts) {
                    out.push(if at == 0 { VectorDiff::PopFront } else { VectorDiff::Remove { index: at } });
                }
            }
            VectorDiff::PopBack if len > 0 => {
                if let Some(at) = self.remove(len - 1, ghosts) {
                    out.push(if at == self.shown.len() {
                        VectorDiff::PopBack
                    } else {
                        VectorDiff::Remove { index: at }
                    });
                }
            }
            VectorDiff::Truncate { length } if length <= len => {
                if self.aligned {
                    self.sdk.truncate(length);
                    self.shown.truncate(length);
                    out.push(VectorDiff::Truncate { length });
                } else {
                    for index in (length..len).rev() {
                        if let Some(at) = self.remove(index, ghosts) {
                            out.push(VectorDiff::Remove { index: at });
                        }
                    }
                }
            }
            VectorDiff::Clear => {
                ghosts.clear();
                self.reset(&Vector::<T>::new());
                out.push(VectorDiff::Clear);
            }
            VectorDiff::Reset { values } => {
                ghosts.clear();
                self.reset(&values);
                out.push(VectorDiff::Reset { values });
            }
            invalid => {
                self.lost = true;
                out.push(invalid);
            }
        }
    }

    fn remove(&mut self, sdk_index: usize, ghosts: &mut HashSet<String>) -> Option<usize> {
        let at = self.display_of(sdk_index);
        let id = self.sdk.remove(sdk_index);
        match self.shown.get(at) {
            Some((_, RowKind::OwnRemote)) => {
                ghosts.insert(id);
                self.aligned = false;
                None
            }
            Some(_) => {
                self.shown.remove(at);
                Some(at)
            }
            None => {
                self.lost = true;
                Some(at)
            }
        }
    }

    fn insert<T: OrderedRow>(
        &mut self,
        sdk_index: usize,
        value: T,
        push_back: bool,
        ghosts: &mut HashSet<String>,
        out: &mut Vec<VectorDiff<T>>,
    ) {
        let id = value.row_id();
        let kind = value.row_kind();
        let mut at = self.display_of(sdk_index);
        self.sdk.insert(sdk_index, id.clone());
        if ghosts.remove(&id) {
            let ghost = self.shown_at(&id);
            let between = if ghost < at { ghost + 1..at } else { at..ghost };
            if self.shown[between].iter().all(|(_, kind)| *kind != RowKind::Other) {
                self.shown[ghost] = (id, kind);
                out.push(VectorDiff::Set { index: ghost, value });
                return;
            }
            self.shown.remove(ghost);
            out.push(VectorDiff::Remove { index: ghost });
            if ghost < at {
                at -= 1;
            }
        }
        self.shown.insert(at, (id, kind));
        out.push(if push_back && at + 1 == self.shown.len() {
            VectorDiff::PushBack { value }
        } else {
            VectorDiff::Insert { index: at, value }
        });
    }
}

pub(crate) type SendJob = std::pin::Pin<Box<dyn std::future::Future<Output = ()> + Send>>;

/// How long an unfilled place may hold back the sends behind it once it is
/// first in line. A place is released explicitly; this bounds a lost release.
const PLACE_LIMIT: Duration = Duration::from_secs(300);
/// How long a sent row stays known, so the SDK's own echo can replace it.
const ECHO_GRACE: Duration = Duration::from_millis(250);
const WAITING_PREFIX: &str = "waiting:";

/// Process-wide: a place reserved on one client must never name one on another.
static NEXT_ID: AtomicU64 = AtomicU64::new(1);

struct Place {
    lane: String,
    fill: oneshot::Sender<SendJob>,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum WaitingState {
    Waiting,
    Sending,
    Cancelled,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum WaitingCancel {
    /// The transaction belongs to the SDK's queue.
    NotWaiting,
    Cancelled,
    /// Already handed to the SDK's queue; it is sent.
    TooLate,
}

struct WaitingRow {
    id: u64,
    lane: String,
    item: serde_json::Value,
    state: WaitingState,
}

#[derive(Default)]
struct BoardState {
    places: HashMap<u64, Place>,
    /// Places per lane whose turn has not ended, filled or not.
    held: HashMap<String, usize>,
    next: Option<u64>,
    waiting: Vec<WaitingRow>,
}

/// Places in the send lanes for messages still being prepared, and the text
/// messages waiting behind them.
pub(crate) struct SendBoard {
    state: Mutex<BoardState>,
    version: watch::Sender<u64>,
}

struct HeldPlace {
    board: Arc<SendBoard>,
    lane: String,
}

impl Drop for HeldPlace {
    fn drop(&mut self) {
        let mut state = self.board.lock();
        if let Some(count) = state.held.get_mut(&self.lane) {
            *count -= 1;
            if *count == 0 {
                state.held.remove(&self.lane);
            }
        }
    }
}

/// A place taken by a send that queues its event later. Dropping it unfilled
/// releases the place.
pub(crate) struct ClaimedPlace(oneshot::Sender<SendJob>);

impl ClaimedPlace {
    /// Gives the job back when the place has expired.
    pub(crate) fn fill(self, job: SendJob) -> Result<(), SendJob> {
        self.0.send(job)
    }
}

/// A text send that may be shown as waiting. Dropping it removes the row.
pub(crate) struct WaitingSend(Option<(Arc<SendBoard>, u64)>);

impl WaitingSend {
    pub(crate) fn unseen() -> Self {
        Self(None)
    }

    /// Called last before the queue push, as a cancel is refused after it.
    /// False when the user cancelled the message while it waited.
    pub(crate) fn start(&self) -> bool {
        let Some((board, id)) = &self.0 else { return true };
        let mut state = board.lock();
        for row in state.waiting.iter_mut() {
            if row.id == *id && row.state == WaitingState::Waiting {
                row.state = WaitingState::Sending;
                return true;
            }
        }
        false
    }

    /// Keeps the shown row until the SDK's echo had time to arrive.
    pub(crate) fn sent(self) {
        if self.0.is_some() {
            tokio::spawn(async move {
                tokio::time::sleep(ECHO_GRACE).await;
                drop(self);
            });
        }
    }
}

impl Drop for WaitingSend {
    fn drop(&mut self) {
        if let Some((board, id)) = self.0.take() {
            board.lock().waiting.retain(|row| row.id != id);
            board.changed();
        }
    }
}

impl SendBoard {
    pub(crate) fn new() -> Arc<Self> {
        Arc::new(Self {
            state: Mutex::new(BoardState::default()),
            version: watch::channel(0).0,
        })
    }

    fn lock(&self) -> MutexGuard<'_, BoardState> {
        self.state.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    fn changed(&self) {
        self.version.send_modify(|version| *version = version.wrapping_add(1));
    }

    pub(crate) fn subscribe(&self) -> watch::Receiver<u64> {
        self.version.subscribe()
    }

    /// The returned job belongs on `lane`: it runs what fills the place, or
    /// nothing once the place is released.
    pub(crate) fn reserve(self: &Arc<Self>, lane: &str) -> (u64, SendJob) {
        let id = NEXT_ID.fetch_add(1, Ordering::Relaxed);
        let (fill, filled) = oneshot::channel::<SendJob>();
        {
            let mut state = self.lock();
            state.places.insert(id, Place { lane: lane.to_owned(), fill });
            *state.held.entry(lane.to_owned()).or_insert(0) += 1;
        }
        let held = HeldPlace { board: Arc::clone(self), lane: lane.to_owned() };
        let turn: SendJob = Box::pin(async move {
            match tokio::time::timeout(PLACE_LIMIT, filled).await {
                Ok(Ok(job)) => job.await,
                Ok(Err(_)) => {}
                Err(_) => held.board.end(id),
            }
            drop(held);
        });
        (id, turn)
    }

    /// The next send on the place's lane fills it, until `end`.
    pub(crate) fn begin(&self, id: u64) {
        self.lock().next = Some(id);
    }

    /// Releases the place unless a send took it.
    pub(crate) fn end(&self, id: u64) {
        let released = {
            let mut state = self.lock();
            if state.next == Some(id) {
                state.next = None;
            }
            state.places.remove(&id)
        };
        drop(released);
    }

    pub(crate) fn end_all(&self) {
        let released = {
            let mut state = self.lock();
            state.next = None;
            std::mem::take(&mut state.places)
        };
        drop(released);
    }

    pub(crate) fn claim(&self, lane: &str) -> Option<ClaimedPlace> {
        let mut state = self.lock();
        let id = state.next?;
        if state.places.get(&id)?.lane != lane {
            return None;
        }
        state.next = None;
        state.places.remove(&id).map(|place| ClaimedPlace(place.fill))
    }

    /// Shows `item` as a waiting row while an earlier place is still held on
    /// the lane; a send with nothing ahead of it gets no row.
    pub(crate) fn wait(
        self: &Arc<Self>,
        lane: &str,
        item: impl FnOnce() -> serde_json::Value,
    ) -> WaitingSend {
        {
            let state = self.lock();
            let own = state
                .next
                .and_then(|id| state.places.get(&id))
                .is_some_and(|place| place.lane == lane);
            if state.held.get(lane).copied().unwrap_or(0) <= usize::from(own) {
                return WaitingSend::unseen();
            }
        }
        let id = NEXT_ID.fetch_add(1, Ordering::Relaxed);
        let mut item = item();
        let key = format!("{WAITING_PREFIX}{id}");
        item["item_id"] = key.clone().into();
        item["transaction_id"] = key.into();
        self.lock().waiting.push(WaitingRow {
            id,
            lane: lane.to_owned(),
            item,
            state: WaitingState::Waiting,
        });
        self.changed();
        WaitingSend(Some((Arc::clone(self), id)))
    }

    pub(crate) fn cancel(&self, transaction_id: &str) -> WaitingCancel {
        let Some(id) = transaction_id.strip_prefix(WAITING_PREFIX) else {
            return WaitingCancel::NotWaiting;
        };
        let cancelled = id.parse::<u64>().is_ok_and(|id| {
            let mut state = self.lock();
            let row = state
                .waiting
                .iter_mut()
                .find(|row| row.id == id && row.state == WaitingState::Waiting);
            match row {
                Some(row) => {
                    row.state = WaitingState::Cancelled;
                    true
                }
                None => false,
            }
        });
        if !cancelled {
            return WaitingCancel::TooLate;
        }
        self.changed();
        WaitingCancel::Cancelled
    }

    #[cfg(test)]
    fn has_waiting(&self) -> bool {
        self.lock().waiting.iter().any(|row| row.state == WaitingState::Waiting)
    }

    pub(crate) fn waiting(&self, shows: impl Fn(&str) -> bool) -> Vec<(u64, serde_json::Value)> {
        self.lock()
            .waiting
            .iter()
            .filter(|row| row.state == WaitingState::Waiting && shows(&row.lane))
            .map(|row| (row.id, row.item.clone()))
            .collect()
    }
}

/// The waiting rows one view shows after the SDK's rows.
#[derive(Default)]
pub(crate) struct WaitingTail {
    shown: Vec<u64>,
}

impl WaitingTail {
    /// True when the shown rows must be dropped before `diff` is applied:
    /// the diff addresses the end of the list, which is the SDK's last row.
    pub(crate) fn drop_before<T: Clone>(&mut self, diff: &VectorDiff<T>) -> bool {
        match diff {
            VectorDiff::Append { .. }
            | VectorDiff::PushBack { .. }
            | VectorDiff::PopBack
            | VectorDiff::Truncate { .. } => !std::mem::take(&mut self.shown).is_empty(),
            VectorDiff::Clear | VectorDiff::Reset { .. } => {
                self.shown.clear();
                false
            }
            _ => false,
        }
    }

    /// Whether to drop the shown rows, and the rows to append after that.
    pub(crate) fn sync(
        &mut self,
        wanted: Vec<(u64, serde_json::Value)>,
    ) -> (bool, Vec<serde_json::Value>) {
        let ids: Vec<u64> = wanted.iter().map(|(id, _)| *id).collect();
        let drop_shown = !ids.starts_with(&self.shown);
        let kept = if drop_shown { 0 } else { self.shown.len() };
        self.shown = ids;
        (drop_shown, wanted.into_iter().skip(kept).map(|(_, item)| item).collect())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[derive(Clone, Debug)]
    struct Row(&'static str, RowKind);

    impl OrderedRow for Row {
        fn row_id(&self) -> String {
            self.0.to_owned()
        }
        fn row_kind(&self) -> RowKind {
            self.1
        }
    }

    fn own(id: &'static str) -> Row {
        Row(id, RowKind::OwnRemote)
    }

    fn other(id: &'static str) -> Row {
        Row(id, RowKind::Other)
    }

    struct Pair {
        sdk: Vector<Row>,
        shown: Vector<Row>,
        order: SendOrder,
    }

    impl Pair {
        fn new(rows: Vec<Row>) -> Self {
            let sdk: Vector<Row> = rows.into_iter().collect();
            Self { order: SendOrder::new(&sdk), shown: sdk.clone(), sdk }
        }
        fn take(&mut self, batch: Vec<VectorDiff<Row>>) {
            for diff in batch.iter().cloned() {
                diff.apply(&mut self.sdk);
            }
            for diff in self.order.translate(batch) {
                diff.apply(&mut self.shown);
            }
        }
        fn shown(&self) -> Vec<&'static str> {
            self.shown.iter().map(|row| row.0).collect()
        }
        fn sdk(&self) -> Vec<&'static str> {
            self.sdk.iter().map(|row| row.0).collect()
        }
    }

    #[test]
    fn an_echo_refiled_behind_a_later_send_keeps_its_row() {
        let mut pair = Pair::new(vec![other("x"), own("one"), own("two")]);
        pair.take(vec![VectorDiff::Remove { index: 1 }, VectorDiff::PushBack { value: own("one") }]);
        assert_eq!(pair.sdk(), ["x", "two", "one"]);
        assert_eq!(pair.shown(), ["x", "one", "two"]);
        pair.take(vec![VectorDiff::Remove { index: 1 }, VectorDiff::PushBack { value: own("two") }]);
        assert_eq!(pair.shown(), ["x", "one", "two"]);
        pair.take(vec![
            VectorDiff::Set { index: 1, value: own("one") },
            VectorDiff::PushBack { value: other("y") },
        ]);
        assert_eq!(pair.shown(), pair.sdk());
    }

    #[test]
    fn rows_set_while_reordered_land_on_their_own_row() {
        let mut pair = Pair::new(vec![own("one"), own("two")]);
        pair.take(vec![VectorDiff::Remove { index: 0 }, VectorDiff::PushBack { value: own("one") }]);
        pair.take(vec![VectorDiff::Set { index: 0, value: own("two") }]);
        pair.take(vec![VectorDiff::PushBack { value: other("y") }]);
        assert_eq!(pair.sdk(), ["two", "one", "y"]);
        assert_eq!(pair.shown(), ["one", "two", "y"]);
        pair.take(vec![VectorDiff::Remove { index: 2 }]);
        assert_eq!(pair.shown(), ["one", "two"]);
    }

    #[test]
    fn an_echo_behind_someone_elses_event_follows_the_server() {
        let mut pair = Pair::new(vec![own("one")]);
        pair.take(vec![
            VectorDiff::Remove { index: 0 },
            VectorDiff::PushBack { value: other("x") },
            VectorDiff::PushBack { value: own("one") },
        ]);
        assert_eq!(pair.shown(), ["x", "one"]);
        assert_eq!(pair.shown(), pair.sdk());
    }

    #[test]
    fn an_own_event_removed_for_good_leaves() {
        let mut pair = Pair::new(vec![other("x"), own("one"), own("two")]);
        pair.take(vec![VectorDiff::Remove { index: 1 }]);
        assert_eq!(pair.shown(), ["x", "two"]);
        assert_eq!(pair.shown(), pair.sdk());
    }
}

#[cfg(test)]
mod sdk_tests {
    use super::*;
    use crate::timeline::lightning_event_filter;
    use futures_util::{Stream, StreamExt};
    use matrix_sdk::{
        ruma::{
            api::client::sync::sync_events::msc4186 as v5, event_id,
            events::room::message::RoomMessageEventContent, room_id, serde::Raw,
        },
        test_utils::mocks::MatrixMockServer,
        Client,
    };
    use matrix_sdk_base::RequestedRequiredStates;
    use matrix_sdk_ui::timeline::{TimelineBuilder, TimelineFocus};
    use serde_json::json;
    use std::time::{Duration, Instant};

    const OWN: &str = "@example:localhost";

    fn message(id: &str, sender: &str, body: &str) -> serde_json::Value {
        let ts = matrix_sdk::ruma::MilliSecondsSinceUnixEpoch::now().get();
        json!({"type": "m.room.message", "event_id": id, "sender": sender,
            "origin_server_ts": ts, "content": {"msgtype": "m.text", "body": body}})
    }

    async fn sync(client: &Client, events: Vec<serde_json::Value>, pos: &str) {
        let mut response = v5::Response::new(pos.to_owned());
        let mut room = v5::response::Room::default();
        room.timeline = events
            .into_iter()
            .map(|v| Raw::from_json_string(v.to_string()).unwrap())
            .collect();
        response.rooms.insert(room_id!("!order:localhost").to_owned(), room);
        client
            .process_sliding_sync_test_helper(&response, &RequestedRequiredStates::default())
            .await
            .unwrap();
    }

    type Batch = Vec<VectorDiff<Arc<TimelineItem>>>;

    struct View {
        sdk: Vector<Arc<TimelineItem>>,
        shown: Vector<Arc<TimelineItem>>,
        order: SendOrder,
    }

    impl View {
        fn take(&mut self, batch: Batch) {
            for diff in batch.iter().cloned() {
                diff.apply(&mut self.sdk);
            }
            for diff in self.order.translate(batch) {
                diff.apply(&mut self.shown);
            }
        }
    }

    // Own message bodies in row order; a local echo is marked with `~`.
    fn own_bodies(rows: &Vector<Arc<TimelineItem>>) -> Vec<String> {
        rows.iter()
            .filter_map(|row| {
                let event = row.as_event()?;
                if !event.is_own() {
                    return None;
                }
                let body = event.content().as_message()?.body().to_owned();
                Some(if event.is_local_echo() { format!("{body}~") } else { body })
            })
            .collect()
    }

    fn ids(rows: &Vector<Arc<TimelineItem>>) -> Vec<String> {
        rows.iter().map(|row| row.unique_id().0.clone()).collect()
    }

    async fn until<S: Stream<Item = Batch> + Unpin>(
        view: &mut View,
        stream: &mut S,
        sdk_bodies: &[&str],
    ) {
        let deadline = Instant::now() + Duration::from_secs(10);
        while own_bodies(&view.sdk) != sdk_bodies {
            let left = deadline.saturating_duration_since(Instant::now());
            let batch = match tokio::time::timeout(left, stream.next()).await {
                Ok(Some(batch)) => batch,
                _ => panic!(
                    "SDK rows never became {sdk_bodies:?}: {:?}",
                    own_bodies(&view.sdk)
                ),
            };
            view.take(batch);
        }
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn sent_messages_stay_in_send_order_while_their_echoes_arrive() {
        let server = MatrixMockServer::new().await;
        let store = std::env::temp_dir().join(format!("lightning-send-order-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&store);
        let client = server
            .client_builder()
            .on_builder(|b| {
                b.sqlite_store(&store, None).with_threading_support(
                    matrix_sdk::ThreadingSupport::Enabled { with_subscriptions: false },
                )
            })
            .build()
            .await;
        let room = server.sync_joined_room(&client, room_id!("!order:localhost")).await;
        server.mock_room_state_encryption().plain().mount().await;
        sync(&client, vec![message("$seed", "@alice:localhost", "seed")], "1").await;

        let timeline = TimelineBuilder::new(&room)
            .event_filter(lightning_event_filter)
            .with_focus(TimelineFocus::Live { hide_threaded_events: true })
            .build()
            .await
            .unwrap();
        let (items, stream) = timeline.subscribe().await;
        let mut stream = Box::pin(stream);
        let mut view = View { order: SendOrder::new(&items), sdk: items.clone(), shown: items };

        server.mock_room_send().ok(event_id!("$one")).up_to_n_times(1).mount().await;
        server.mock_room_send().ok(event_id!("$two")).mount().await;
        timeline.send(RoomMessageEventContent::text_plain("one").into()).await.unwrap();
        timeline.send(RoomMessageEventContent::text_plain("two").into()).await.unwrap();
        until(&mut view, &mut stream, &["one", "two"]).await;

        sync(&client, vec![message("$one", OWN, "one")], "2").await;
        until(&mut view, &mut stream, &["two", "one"]).await;
        assert_eq!(own_bodies(&view.shown), ["one", "two"], "display order after the first echo");

        sync(&client, vec![message("$two", OWN, "two")], "3").await;
        until(&mut view, &mut stream, &["one", "two"]).await;
        assert_eq!(own_bodies(&view.shown), ["one", "two"], "display order after both echoes");
        assert_eq!(ids(&view.shown), ids(&view.sdk));
    }
}

#[cfg(test)]
mod place_tests {
    use super::*;
    use serde_json::json;

    fn log() -> Arc<Mutex<Vec<&'static str>>> {
        Arc::new(Mutex::new(Vec::new()))
    }

    fn note(log: &Arc<Mutex<Vec<&'static str>>>, name: &'static str) -> SendJob {
        let log = Arc::clone(log);
        Box::pin(async move { log.lock().unwrap().push(name) })
    }

    #[tokio::test]
    async fn a_place_runs_the_send_that_fills_it() {
        let board = SendBoard::new();
        let seen = log();
        let (id, turn) = board.reserve("room");
        board.begin(id);
        assert!(board.claim("other").is_none(), "another lane took the place");
        assert!(board.claim("room").unwrap().fill(note(&seen, "image")).is_ok());
        board.end(id);
        turn.await;
        assert_eq!(*seen.lock().unwrap(), ["image"]);
        assert!(board.lock().held.is_empty());
    }

    #[tokio::test]
    async fn ending_an_unused_place_releases_it() {
        let board = SendBoard::new();
        let (first, first_turn) = board.reserve("room");
        let (_second, second_turn) = board.reserve("room");
        board.end(first);
        first_turn.await;
        board.end_all();
        second_turn.await;
        assert!(board.lock().held.is_empty());
        assert!(board.lock().places.is_empty());
    }

    #[tokio::test]
    async fn a_dropped_turn_or_claim_leaves_nothing_held() {
        let board = SendBoard::new();
        let (id, turn) = board.reserve("room");
        drop(turn);
        assert!(board.lock().held.is_empty());
        board.end(id);

        let (id, turn) = board.reserve("room");
        board.begin(id);
        drop(board.claim("room"));
        turn.await;
        assert!(board.lock().held.is_empty());
    }

    #[test]
    fn only_a_send_behind_a_held_place_is_shown_waiting() {
        let board = SendBoard::new();
        let all = |_: &str| true;
        let _direct = board.wait("room", || json!({}));
        assert!(board.waiting(all).is_empty());

        let (id, turn) = board.reserve("room");
        board.begin(id);
        let _own = board.wait("room", || json!({}));
        assert!(board.waiting(all).is_empty(), "a send waited for its own place");
        board.lock().next = None;

        let _elsewhere = board.wait("other", || json!({}));
        let waiting = board.wait("room", || json!({ "body": "two" }));
        let rows = board.waiting(all);
        assert_eq!(rows.len(), 1);
        assert_eq!(rows[0].1["body"], "two");
        assert!(board.waiting(|lane| lane == "other").is_empty());
        assert!(waiting.start());
        assert!(board.waiting(all).is_empty());
        drop(turn);
    }

    #[test]
    fn a_cancelled_waiting_send_does_not_start() {
        let board = SendBoard::new();
        let (_id, _turn) = board.reserve("room");
        let waiting = board.wait("room", || json!({}));
        let txn = board.waiting(|_| true)[0].1["transaction_id"].as_str().unwrap().to_owned();
        assert_eq!(board.cancel("an-sdk-transaction"), WaitingCancel::NotWaiting);
        assert_eq!(board.cancel(&txn), WaitingCancel::Cancelled);
        assert!(!board.has_waiting());
        assert!(!waiting.start());
    }

    #[test]
    fn a_send_already_handed_over_is_too_late_to_cancel_and_keeps_its_row() {
        let board = SendBoard::new();
        let (_id, _turn) = board.reserve("room");
        let waiting = board.wait("room", || json!({}));
        let txn = board.waiting(|_| true)[0].1["transaction_id"].as_str().unwrap().to_owned();
        assert!(waiting.start());
        let views = board.subscribe();
        assert_eq!(board.cancel(&txn), WaitingCancel::TooLate);
        assert!(!views.has_changed().unwrap(), "the refused cancel hid the row");
        drop(waiting);
        assert_eq!(board.cancel(&txn), WaitingCancel::TooLate);
    }

    #[test]
    fn waiting_rows_stay_behind_every_sdk_row() {
        let mut tail = WaitingTail::default();
        let row = |id: u64| (id, json!({ "id": id }));
        assert_eq!(tail.sync(vec![row(1)]), (false, vec![json!({ "id": 1 })]));
        assert_eq!(tail.sync(vec![row(1), row(2)]), (false, vec![json!({ "id": 2 })]));
        assert!(!tail.drop_before(&VectorDiff::Set { index: 0, value: 0 }));
        assert!(!tail.drop_before(&VectorDiff::PushFront { value: 0 }));
        assert!(tail.drop_before(&VectorDiff::PushBack { value: 0 }));
        assert!(!tail.drop_before(&VectorDiff::PushBack { value: 0 }));
        assert_eq!(tail.sync(vec![row(2)]), (false, vec![json!({ "id": 2 })]));
        assert_eq!(tail.sync(vec![]), (true, vec![]));
        tail.sync(vec![row(3)]);
        assert!(!tail.drop_before(&VectorDiff::<i32>::Clear));
        assert_eq!(tail.sync(vec![row(3)]), (false, vec![json!({ "id": 3 })]));
    }
}
