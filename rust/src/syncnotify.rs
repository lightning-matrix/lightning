
use std::{
    collections::{HashMap, VecDeque},
    sync::{
        atomic::{AtomicBool, AtomicU64, Ordering},
        Arc, Mutex, OnceLock,
    },
    time::Instant,
};

use matrix_sdk::ruma::{EventId, OwnedEventId, OwnedRoomId, RoomId};

pub(crate) const AGE_ALLOWANCE_MS: u64 = 10_000;

pub(crate) const TIMESTAMP_ALLOWANCE_MS: u64 = 120_000;

/// Milliseconds on a clock that never steps, for the catch-up floor.
pub(crate) fn mono_ms() -> u64 {
    static ORIGIN: OnceLock<Instant> = OnceLock::new();
    ORIGIN.get_or_init(Instant::now).elapsed().as_millis() as u64
}

#[derive(Clone, Copy)]
pub(crate) struct Now {
    pub(crate) wall_ms: u64,
    pub(crate) mono_ms: u64,
}

pub(crate) fn now() -> Now {
    Now { wall_ms: crate::push_verdict::now_ms(), mono_ms: mono_ms() }
}

/// Whether a sync-handler event is history. One per bridge, driven by the sync
/// loop:
///
///  * `begin` when a sync session starts: everything from before it is old.
///  * `connection_lost` on any edge out of Running (offline, error, a
///    recovering room list): the next response is a catch-up, and an event in
///    it is new only if it reached the server within the allowance.
///  * `running_edge` on the edge back into Running: from now on an event is
///    new if it reached the server after this moment. Room-list growth after
///    it (rooms 100+, a newly subscribed warm room's 20-event history) only
///    ever re-delivers events from before it.
///
/// Monotonic floor, so nothing an earlier edge called history becomes news.
/// It is kept on `mono_ms`, so a wall-clock step cannot move it against
/// `unsigned.age`; only the timestamp fallback reads the wall clock, rebased
/// on the current one.
pub(crate) struct CatchupClock {
    floor_ms: AtomicU64,
    catching_up: AtomicBool,
}

impl Default for CatchupClock {
    fn default() -> Self {
        Self { floor_ms: AtomicU64::new(0), catching_up: AtomicBool::new(true) }
    }
}

impl CatchupClock {
    pub(crate) fn begin(&self, mono_ms: u64) {
        self.floor_ms.store(mono_ms, Ordering::SeqCst);
        self.catching_up.store(true, Ordering::SeqCst);
    }

    pub(crate) fn connection_lost(&self) {
        self.catching_up.store(true, Ordering::SeqCst);
    }

    pub(crate) fn running_edge(&self, mono_ms: u64) {
        self.floor_ms.fetch_max(mono_ms, Ordering::SeqCst);
        self.catching_up.store(false, Ordering::SeqCst);
    }

    /// `timestamp_ms`: `origin_server_ts`. `age_ms`: `unsigned.age` as the
    /// server sent it, which needs no clock agreement and so decides when
    /// present.
    pub(crate) fn is_backlog(&self, timestamp_ms: u64, age_ms: Option<u64>, now: Now) -> bool {
        let floor = self.floor_ms.load(Ordering::SeqCst);
        let limit = if self.catching_up.load(Ordering::SeqCst) {
            floor.max(now.mono_ms)
        } else {
            floor
        };
        match age_ms {
            Some(age) => {
                now.mono_ms.saturating_add(AGE_ALLOWANCE_MS) < limit.saturating_add(age)
            }
            None => {
                let limit_wall = now.wall_ms.saturating_sub(now.mono_ms.saturating_sub(limit));
                timestamp_ms.saturating_add(TIMESTAMP_ALLOWANCE_MS) < limit_wall
            }
        }
    }
}

pub(crate) const MAX_PENDING_UTDS: usize = 2_048;

#[derive(Default)]
pub(crate) struct PendingUtds {
    entries: HashMap<(OwnedRoomId, OwnedEventId), bool>,
    order: VecDeque<(OwnedRoomId, OwnedEventId)>,
}

impl PendingUtds {
    /// `(false, _)` when the event was already pending; the first mark wins.
    /// An insertion past the cap returns the entry it evicted.
    pub(crate) fn remember(
        &mut self,
        room_id: &RoomId,
        event_id: &EventId,
        backlog: bool,
    ) -> (bool, Option<(OwnedRoomId, OwnedEventId)>) {
        let key = (room_id.to_owned(), event_id.to_owned());
        if self.entries.contains_key(&key) {
            return (false, None);
        }
        self.entries.insert(key.clone(), backlog);
        self.order.push_back(key);
        let mut evicted = None;
        while self.order.len() > MAX_PENDING_UTDS {
            if let Some(oldest) = self.order.pop_front() {
                self.entries.remove(&oldest);
                evicted = Some(oldest);
            }
        }
        (true, evicted)
    }

    fn contains(&self, room_id: &RoomId, event_id: &EventId) -> bool {
        self.entries
            .contains_key(&(room_id.to_owned(), event_id.to_owned()))
    }

    /// Change the stored flag without reordering; true when the entry exists.
    fn set_flag(&mut self, room_id: &RoomId, event_id: &EventId, value: bool) -> bool {
        match self
            .entries
            .get_mut(&(room_id.to_owned(), event_id.to_owned()))
        {
            Some(slot) => {
                *slot = value;
                true
            }
            None => false,
        }
    }

    pub(crate) fn take(&mut self, room_id: &RoomId, event_id: &EventId) -> Option<bool> {
        let key = (room_id.to_owned(), event_id.to_owned());
        let backlog = self.entries.remove(&key)?;
        self.order.retain(|entry| entry != &key);
        Some(backlog)
    }

    fn contains(&self, room_id: &RoomId, event_id: &EventId) -> bool {
        let key = (room_id.to_owned(), event_id.to_owned());
        self.entries.contains_key(&key)
    }

    #[cfg(test)]
    pub(crate) fn len(&self) -> usize {
        self.entries.len()
    }
}

/// The fetched-row states of one gap event, all under one lock so the placeholder
/// append and the observer's replacement ownership cannot interleave.
#[derive(Default)]
struct GapUtds {
    // Rows already delivered in this session, so a replay cannot add another.
    delivered: PendingUtds,
    // Events the SDK decrypted before the gap fetch registered them.
    early_resolved: PendingUtds,
    // Claimed by the fetch, placeholder not appended yet; the value is true
    // once the observer reported the key.
    awaiting_publish: PendingUtds,
    // Placeholder appended; the observer owes the single replacement.
    replacement_owner: PendingUtds,
}

pub(crate) enum GapResolution {
    /// The observer reported the key while the placeholder was still queued.
    Deferred,
    /// The placeholder is in the queue; the observer owns the replacement.
    Owner,
    /// Not a gap-fetched row; use the live-sync UTD path.
    NotGap,
}

#[derive(Default)]
pub(crate) struct SyncNotify {
    pub(crate) catchup: CatchupClock,
    pending_utds: Mutex<PendingUtds>,
    gap: Mutex<GapUtds>,
    // One async owner per room, so a manual and an automatic gap fetch coalesce.
    gap_room_locks: Mutex<HashMap<OwnedRoomId, Arc<tokio::sync::Mutex<()>>>>,
    #[cfg(test)]
    gap_publication: Mutex<Option<tokio::sync::oneshot::Receiver<()>>>,
}

impl SyncNotify {
    /// `(false, _)` when the event was already pending; the first mark wins.
    /// An insertion past the cap returns the entry it evicted.
    pub(crate) fn remember_utd(
        &self,
        room_id: &RoomId,
        event_id: &EventId,
        backlog: bool,
    ) -> (bool, Option<(OwnedRoomId, OwnedEventId)>) {
        self.pending_utds
            .lock()
            .map(|mut pending| pending.remember(room_id, event_id, backlog))
            .unwrap_or((false, None))
    }

    pub(crate) fn take_utd(&self, room_id: &RoomId, event_id: &EventId) -> Option<bool> {
        self.pending_utds.lock().ok()?.take(room_id, event_id)
    }

    pub(crate) fn note_resolved_before_registration(&self, room_id: &RoomId, event_id: &EventId) {
        if let Ok(mut gap) = self.gap.lock() {
            let _ = gap.early_resolved.remember(room_id, event_id, true);
        }
    }

    /// Claim a gap row before reading the cache. False when it was delivered or
    /// is already being published, so a replay cannot add a row.
    pub(crate) fn begin_gap_utd(&self, room_id: &RoomId, event_id: &EventId) -> bool {
        let Ok(mut gap) = self.gap.lock() else {
            return false;
        };
        if gap.delivered.contains(room_id, event_id)
            || gap.awaiting_publish.contains(room_id, event_id)
            || gap.replacement_owner.contains(room_id, event_id)
        {
            return false;
        }
        let early = gap.early_resolved.take(room_id, event_id).is_some();
        let _ = gap.awaiting_publish.remember(room_id, event_id, early);
        true
    }

    /// Call after the placeholder is queued. `Some(true)` means the observer
    /// reported the key while the row was waiting, so the fetch replaces it.
    pub(crate) fn publish_gap_utd(
        &self,
        room_id: &RoomId,
        event_id: &EventId,
    ) -> Option<bool> {
        let mut gap = self.gap.lock().ok()?;
        let early = gap.awaiting_publish.take(room_id, event_id)?;
        if !early {
            let _ = gap.replacement_owner.remember(room_id, event_id, true);
        }
        Some(early)
    }

    pub(crate) fn resolve_gap_utd(
        &self,
        room_id: &RoomId,
        event_id: &EventId,
    ) -> GapResolution {
        let Ok(mut gap) = self.gap.lock() else {
            return GapResolution::NotGap;
        };
        if gap.awaiting_publish.set_flag(room_id, event_id, true) {
            return GapResolution::Deferred;
        }
        if gap.replacement_owner.take(room_id, event_id).is_some() {
            // Claim it now: a fetch replaying during the observer's cache read
            // must not publish a second row.
            let _ = gap.delivered.remember(room_id, event_id, true);
            return GapResolution::Owner;
        }
        GapResolution::NotGap
    }

    /// Claim a fetched row the SDK already decrypted. False when a row for this
    /// event was already published, so a replay cannot add a decrypted copy.
    pub(crate) fn claim_decrypted_gap_utd(
        &self,
        room_id: &RoomId,
        event_id: &EventId,
    ) -> bool {
        let Ok(mut gap) = self.gap.lock() else {
            return false;
        };
        if gap.delivered.contains(room_id, event_id)
            || gap.awaiting_publish.contains(room_id, event_id)
            || gap.replacement_owner.contains(room_id, event_id)
        {
            return false;
        }
        let _ = gap.delivered.remember(room_id, event_id, true);
        true
    }

    /// The fetch delivered the row (or its replacement); no further row is owed.
    pub(crate) fn settle_gap_utd(&self, room_id: &RoomId, event_id: &EventId) {
        if let Ok(mut gap) = self.gap.lock() {
            gap.awaiting_publish.take(room_id, event_id);
            gap.replacement_owner.take(room_id, event_id);
            let _ = gap.delivered.remember(room_id, event_id, true);
        }
    }

    /// A stale or superseded fetch must leave no claim for the next lifecycle.
    pub(crate) fn abandon_gap_utd(&self, room_id: &RoomId, event_id: &EventId) {
        if let Ok(mut gap) = self.gap.lock() {
            gap.awaiting_publish.take(room_id, event_id);
            gap.replacement_owner.take(room_id, event_id);
            gap.early_resolved.take(room_id, event_id);
        }
    }

    pub(crate) fn gap_room_lock(&self, room_id: &RoomId) -> Arc<tokio::sync::Mutex<()>> {
        let mut locks = self
            .gap_room_locks
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        locks.retain(|_, lock| Arc::strong_count(lock) > 1);
        Arc::clone(
            locks
                .entry(room_id.to_owned())
                .or_insert_with(|| Arc::new(tokio::sync::Mutex::new(()))),
        )
    }

    #[cfg(test)]
    pub(crate) fn hold_gap_publication(
        &self,
        receiver: tokio::sync::oneshot::Receiver<()>,
    ) {
        if let Ok(mut slot) = self.gap_publication.lock() {
            *slot = Some(receiver);
        }
    }

    #[cfg(test)]
    pub(crate) async fn wait_gap_publication(&self) {
        let receiver = self
            .gap_publication
            .lock()
            .ok()
            .and_then(|mut slot| slot.take());
        if let Some(receiver) = receiver {
            let _ = receiver.await;
        }
    }

    #[cfg(test)]
    pub(crate) fn gap_awaiting_publication(
        &self,
        room_id: &RoomId,
        event_id: &EventId,
    ) -> bool {
        self.gap
            .lock()
            .map(|gap| gap.awaiting_publish.contains(room_id, event_id))
            .unwrap_or(false)
    }

    /// Publish the placeholder only while the producer still holds the UTD.
    /// Taking or evicting the entry uses the same lock, so a terminal that
    /// overtook the sync handler's await cannot be followed by a late
    /// placeholder that recreates gate/Qt pending state. Returns false when
    /// the entry was already taken or evicted, so nothing was published.
    pub(crate) fn publish_utd<F: FnOnce()>(
        &self,
        room_id: &RoomId,
        event_id: &EventId,
        publish: F,
    ) -> bool {
        let Ok(pending) = self.pending_utds.lock() else {
            return false;
        };
        if !pending.contains(room_id, event_id) {
            return false;
        }
        publish();
        true
    }

    pub(crate) fn reset(&self) {
        if let Ok(mut pending) = self.pending_utds.lock() {
            *pending = PendingUtds::default();
        }
        if let Ok(mut gap) = self.gap.lock() {
            *gap = GapUtds::default();
        }
        #[cfg(test)]
        if let Ok(mut publication) = self.gap_publication.lock() {
            *publication = None;
        }
        self.catchup.begin(0);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use matrix_sdk::ruma::{event_id, room_id};

    const MIN: u64 = 60_000;
    const HOUR: u64 = 60 * MIN;

    fn at(ms: u64) -> Now {
        Now { wall_ms: ms, mono_ms: ms }
    }

    #[test]
    fn an_old_event_after_the_first_running_edge_is_backlog() {
        let clock = CatchupClock::default();
        let start = 1_000 * HOUR;
        clock.begin(start);
        clock.running_edge(start + 5_000);
        let month = 30 * 24 * HOUR;
        assert!(clock.is_backlog(start - month, Some(month), at(start + 20_000)));
        assert!(clock.is_backlog(start - month, None, at(start + 20_000)));
    }

    #[test]
    fn a_live_event_after_the_edge_is_not_backlog() {
        let clock = CatchupClock::default();
        let start = 1_000 * HOUR;
        clock.begin(start);
        clock.running_edge(start + 5_000);
        let now = start + 10 * MIN;
        assert!(!clock.is_backlog(now - 300, Some(300), at(now)));
        assert!(!clock.is_backlog(now - 300, None, at(now)));
    }

    #[test]
    fn a_catch_up_response_after_a_lost_connection_is_backlog_except_the_newest_seconds() {
        let clock = CatchupClock::default();
        let start = 1_000 * HOUR;
        clock.begin(start);
        clock.running_edge(start + 5_000);
        clock.connection_lost();
        let wake = start + 8 * HOUR;
        assert!(clock.is_backlog(wake - 5 * HOUR, Some(5 * HOUR), at(wake)));
        assert!(!clock.is_backlog(wake - 2_000, Some(2_000), at(wake)));
        clock.running_edge(wake + 1_000);
        assert!(clock.is_backlog(wake - HOUR, Some(HOUR + 30_000), at(wake + 30_000)));
        assert!(!clock.is_backlog(wake + 20_000, Some(1_000), at(wake + 21_000)));
    }

    #[test]
    fn the_age_decides_over_a_skewed_timestamp() {
        let clock = CatchupClock::default();
        let start = 1_000 * HOUR;
        clock.begin(start);
        clock.running_edge(start);
        let now = start + HOUR;
        assert!(!clock.is_backlog(now - HOUR, Some(500), at(now)));
    }

    #[test]
    fn a_timestamp_within_the_skew_allowance_of_the_edge_is_live() {
        let clock = CatchupClock::default();
        let start = 1_000 * HOUR;
        clock.begin(start);
        clock.running_edge(start);
        assert!(!clock.is_backlog(start - MIN, None, at(start + 1_000)));
    }

    #[test]
    fn the_floor_never_moves_back() {
        let clock = CatchupClock::default();
        clock.begin(10 * HOUR);
        clock.running_edge(10 * HOUR);
        clock.running_edge(9 * HOUR);
        assert!(clock.is_backlog(9 * HOUR + MIN, Some(HOUR - MIN), at(10 * HOUR + 1)));
    }

    fn stepped(wall_ms: u64, mono_ms: u64) -> Now {
        Now { wall_ms, mono_ms }
    }

    #[test]
    fn a_backward_wall_clock_step_does_not_make_a_live_event_backlog() {
        let clock = CatchupClock::default();
        let wall = 1_000 * HOUR;
        let mono = 7 * MIN;
        clock.begin(mono);
        clock.running_edge(mono + 5_000);
        let now = stepped(wall + MIN - 5 * MIN, mono + MIN);
        assert!(!clock.is_backlog(now.wall_ms - 100, Some(100), now));
        assert!(!clock.is_backlog(now.wall_ms - 100, None, now));
        assert!(clock.is_backlog(wall - HOUR, Some(HOUR), now));
        assert!(clock.is_backlog(wall - 5 * MIN - HOUR, None, now));
    }

    #[test]
    fn a_forward_wall_clock_step_does_not_replay_history() {
        let clock = CatchupClock::default();
        let wall = 1_000 * HOUR;
        let mono = 7 * MIN;
        clock.begin(mono);
        clock.running_edge(mono + 5_000);
        let now = stepped(wall + MIN + HOUR, mono + MIN);
        assert!(clock.is_backlog(wall - 10 * MIN, Some(11 * MIN), now));
        assert!(clock.is_backlog(wall - 10 * MIN, None, now));
        assert!(!clock.is_backlog(now.wall_ms - 2_000, Some(2_000), now));
    }

    #[test]
    fn what_reached_the_server_during_a_suspend_is_backlog_after_it() {
        let clock = CatchupClock::default();
        let wall = 1_000 * HOUR;
        let mono = 7 * MIN;
        clock.begin(mono);
        clock.running_edge(mono + 5_000);
        clock.connection_lost();
        let wake = stepped(wall + 8 * HOUR, mono + MIN);
        assert!(clock.is_backlog(wake.wall_ms - 5 * HOUR, Some(5 * HOUR), wake));
        assert!(clock.is_backlog(wake.wall_ms - 5 * HOUR, None, wake));
        assert!(!clock.is_backlog(wake.wall_ms - 2_000, Some(2_000), wake));
        clock.running_edge(wake.mono_ms + 1_000);
        let later = stepped(wake.wall_ms + 30_000, wake.mono_ms + 30_000);
        assert!(clock.is_backlog(wake.wall_ms - HOUR, Some(HOUR + 30_000), later));
        assert!(!clock.is_backlog(later.wall_ms - 500, Some(500), later));
    }

    #[test]
    fn a_young_process_still_calls_an_old_event_backlog() {
        let clock = CatchupClock::default();
        clock.begin(0);
        clock.running_edge(2_000);
        let now = stepped(1_000 * HOUR, 3_000);
        assert!(clock.is_backlog(now.wall_ms - HOUR, Some(HOUR), now));
        assert!(clock.is_backlog(now.wall_ms - HOUR, Some(u64::MAX), now));
        assert!(!clock.is_backlog(now.wall_ms - 100, Some(100), now));
    }

    #[test]
    fn a_pending_utd_is_taken_once_with_its_backlog_mark() {
        let notify = SyncNotify::default();
        let room = room_id!("!r:example.org");
        let _ = notify.remember_utd(room, event_id!("$a:example.org"), false);
        let _ = notify.remember_utd(room, event_id!("$b:example.org"), true);
        assert_eq!(notify.take_utd(room, event_id!("$a:example.org")), Some(false));
        assert_eq!(notify.take_utd(room, event_id!("$a:example.org")), None, "once");
        assert_eq!(notify.take_utd(room, event_id!("$b:example.org")), Some(true));
        assert_eq!(notify.take_utd(room, event_id!("$c:example.org")), None);
        let _ = notify.remember_utd(room, event_id!("$d:example.org"), false);
        assert_eq!(
            notify.take_utd(room_id!("!other:example.org"), event_id!("$d:example.org")),
            None
        );
    }

    #[test]
    fn a_duplicate_utd_registration_keeps_the_first_backlog_mark() {
        let notify = SyncNotify::default();
        let room = room_id!("!r:example.org");
        let id = event_id!("$dup:example.org");
        assert!(notify.remember_utd(room, id, true).0);
        assert!(!notify.remember_utd(room, id, false).0);
        assert_eq!(notify.take_utd(room, id), Some(true));
    }

    #[test]
    fn a_gap_row_defers_the_observer_until_its_placeholder_is_published() {
        let notify = SyncNotify::default();
        let room = room_id!("!r:example.org");
        let id = event_id!("$gap:example.org");
        assert!(notify.begin_gap_utd(room, id));
        assert!(!notify.begin_gap_utd(room, id), "a replay is already claimed");
        assert!(matches!(
            notify.resolve_gap_utd(room, id),
            GapResolution::Deferred
        ));
        assert_eq!(notify.publish_gap_utd(room, id), Some(true));
        notify.settle_gap_utd(room, id);
        assert!(!notify.begin_gap_utd(room, id), "a delivered row is final");
    }

    #[test]
    fn a_published_gap_row_gives_the_observer_the_single_replacement() {
        let notify = SyncNotify::default();
        let room = room_id!("!r:example.org");
        let id = event_id!("$pub:example.org");
        assert!(notify.begin_gap_utd(room, id));
        assert_eq!(notify.publish_gap_utd(room, id), Some(false));
        assert!(matches!(
            notify.resolve_gap_utd(room, id),
            GapResolution::Owner
        ));
        assert!(matches!(
            notify.resolve_gap_utd(room, id),
            GapResolution::NotGap
        ));
        notify.settle_gap_utd(room, id);
        assert!(!notify.begin_gap_utd(room, id));
    }

    #[test]
    fn a_decrypted_fetched_row_is_claimed_once() {
        let notify = SyncNotify::default();
        let room = room_id!("!r:example.org");
        let id = event_id!("$dec:example.org");
        assert!(notify.claim_decrypted_gap_utd(room, id));
        assert!(
            !notify.claim_decrypted_gap_utd(room, id),
            "a decrypted replay is not a second row"
        );
        let pending = event_id!("$pending:example.org");
        assert!(notify.begin_gap_utd(room, pending));
        assert!(
            !notify.claim_decrypted_gap_utd(room, pending),
            "a row awaiting publication is not replaced by a decrypted copy"
        );
        notify.abandon_gap_utd(room, pending);
    }

    #[test]
    fn a_stale_gap_claim_is_abandoned_for_the_next_lifecycle() {
        let notify = SyncNotify::default();
        let room = room_id!("!r:example.org");
        let id = event_id!("$stale:example.org");
        assert!(notify.begin_gap_utd(room, id));
        notify.abandon_gap_utd(room, id);
        assert!(notify.begin_gap_utd(room, id));
        assert_eq!(notify.publish_gap_utd(room, id), Some(false));
    }

    #[test]
    fn a_placeholder_is_published_only_while_its_utd_is_pending() {
        let notify = SyncNotify::default();
        let room = room_id!("!r:example.org");
        let id = event_id!("$a:example.org");
        assert!(notify.remember_utd(room, id, false).0);
        let mut calls = 0;
        assert!(notify.publish_utd(room, id, || calls += 1));
        assert_eq!(calls, 1, "a pending entry publishes");
        assert_eq!(notify.take_utd(room, id), Some(false));
        assert!(!notify.publish_utd(room, id, || calls += 1));
        assert_eq!(calls, 1, "a taken entry publishes nothing");
    }

    #[test]
    fn an_eviction_is_not_a_duplicate_registration() {
        let mut pending = PendingUtds::default();
        let room = room_id!("!r:example.org");
        let first = EventId::parse("$first:example.org").unwrap();
        assert_eq!(pending.remember(room, &first, true), (true, None));
        assert_eq!(pending.remember(room, &first, false), (false, None));
        for i in 0..MAX_PENDING_UTDS {
            let id = EventId::parse(format!("$fill{i}:example.org")).unwrap();
            let _ = pending.remember(room, &id, false);
        }
        let newest = EventId::parse("$newest:example.org").unwrap();
        let (inserted, evicted) = pending.remember(room, &newest, false);
        assert!(inserted);
        assert_eq!(
            evicted,
            Some((room.to_owned(), EventId::parse("$first:example.org").unwrap())),
            "the oldest entry is the one evicted"
        );
        assert_eq!(pending.take(room, &first), None);
        assert_eq!(pending.take(room, &newest), Some(false));
    }

    #[test]
    fn pending_utds_are_bounded_oldest_first_and_reset_clears_them() {
        let mut pending = PendingUtds::default();
        let room = room_id!("!r:example.org");
        let mut evicted = Vec::new();
        for i in 0..(MAX_PENDING_UTDS + 10) {
            let id = EventId::parse(format!("$e{i}:example.org")).unwrap();
            if let (_, Some((_, old))) = pending.remember(room, &id, false) {
                evicted.push(old.to_string());
            }
        }
        assert_eq!(evicted.len(), 10, "one expiry per insert past the cap");
        assert_eq!(evicted[0], "$e0:example.org");
        assert_eq!(evicted[9], "$e9:example.org");
        assert_eq!(pending.len(), MAX_PENDING_UTDS);
        assert_eq!(pending.take(room, event_id!("$e0:example.org")), None);
        let newest = EventId::parse(format!("$e{}:example.org", MAX_PENDING_UTDS + 9)).unwrap();
        assert_eq!(pending.take(room, &newest), Some(false));

        let notify = SyncNotify::default();
        let _ = notify.remember_utd(room, event_id!("$x:example.org"), false);
        notify.reset();
        assert_eq!(notify.take_utd(room, event_id!("$x:example.org")), None);
    }
}
