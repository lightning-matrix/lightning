//! Bounded catch-up over one document root's `m.reference` relations.
//!
//! A live SDK cache subscription is established before the root and its
//! relation pages are fetched, so a change delivered between the two reaches
//! the same reducer and is deduplicated instead of missed or applied twice.
//! The walk records why it stopped; callers learn from [`Report::coverage`]
//! whether the materialised text is current. Incomplete coverage is read-only.

use std::{
    collections::HashSet,
    time::Duration,
};

use futures_util::future::BoxFuture;
use matrix_sdk::{
    deserialized_responses::TimelineEvent,
    event_cache::{
        EventCacheDropHandles, EventsOrigin, RoomEventCache,
        RoomEventCacheSubscriber, RoomEventCacheUpdate, TimelineVectorDiffs,
    },
    room::{IncludeRelations, RelationsOptions},
    ruma::{
        api::{error::ErrorKind, Direction},
        events::relation::RelationType,
        EventId, OwnedEventId, UInt,
    },
    Room,
};
use matrix_sdk_ui::eyeball_im::VectorDiff;
use tokio::sync::broadcast::error::TryRecvError;

use crate::{
    document::worker::ApplyOutcome,
    productevents::ProductEventKind,
    timeline::is_redacted,
};

use super::{Accepted, Delivery, DocumentInput, DocumentSink, RootState, SdkSource};

/// Why the relation walk could not establish complete coverage.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Stop {
    RepeatedToken,
    Unsupported,
    Timeout,
    Cap,
    MissingDependency,
    DecryptionFailure,
    LiveLag,
    StaleGeneration,
    Unavailable,
    Conflicted,
    Redacted,
    Rejected,
}

impl Stop {
    pub(crate) const fn label(self) -> &'static str {
        match self {
            Self::RepeatedToken => "repeated_token",
            Self::Unsupported => "unsupported_relations",
            Self::Timeout => "timeout",
            Self::Cap => "cap",
            Self::MissingDependency => "missing_dependency",
            Self::DecryptionFailure => "decryption_failure",
            Self::LiveLag => "live_lag",
            Self::StaleGeneration => "stale_generation",
            Self::Unavailable => "unavailable",
            Self::Conflicted => "conflicted",
            Self::Redacted => "redacted",
            Self::Rejected => "rejected",
        }
    }
}

/// Explicit history state. Only `Complete` may be presented as current text.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) enum Coverage {
    #[default]
    Pending,
    Complete,
    Incomplete(Stop),
}

impl Coverage {
    pub(crate) const fn is_complete(self) -> bool {
        matches!(self, Self::Complete)
    }

    pub(crate) const fn label(self) -> &'static str {
        match self {
            Self::Pending => "pending",
            Self::Complete => "complete",
            Self::Incomplete(reason) => reason.label(),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct Report {
    pub coverage: Coverage,
    pub pages: usize,
    pub fetched: usize,
    /// Root, changes and versions accepted by the reducer.
    pub applied: usize,
    pub duplicates: usize,
    pub redacted: usize,
    pub rejected: usize,
    pub conflicted: usize,
    pub undecryptable: usize,
    pub pending_dependencies: usize,
    pub live_applied: usize,
}

impl Default for Report {
    fn default() -> Self {
        Self {
            coverage: Coverage::Pending,
            pages: 0,
            fetched: 0,
            applied: 0,
            duplicates: 0,
            redacted: 0,
            rejected: 0,
            conflicted: 0,
            undecryptable: 0,
            pending_dependencies: 0,
            live_applied: 0,
        }
    }
}

#[derive(Clone, Copy, Debug)]
pub(crate) struct Limits {
    pub page_limit: u32,
    pub max_pages: usize,
    pub max_events: usize,
    pub page_timeout: Duration,
    pub live_quiet: Duration,
    pub max_live_rounds: usize,
}

impl Default for Limits {
    fn default() -> Self {
        Self {
            page_limit: 50,
            max_pages: 64,
            max_events: 20_000,
            page_timeout: Duration::from_secs(10),
            live_quiet: Duration::from_millis(100),
            max_live_rounds: 3,
        }
    }
}

pub(crate) struct RelationsPage {
    pub events: Vec<TimelineEvent>,
    pub next_batch: Option<String>,
}

pub(crate) trait RelationSource: Send {
    fn next_page<'a>(
        &'a mut self,
        from: Option<String>,
    ) -> BoxFuture<'a, Result<RelationsPage, Stop>>;
}

struct RoomRelations<'a> {
    room: &'a Room,
    root: OwnedEventId,
    limits: Limits,
}

impl<'r> RelationSource for RoomRelations<'r> {
    fn next_page<'a>(
        &'a mut self,
        from: Option<String>,
    ) -> BoxFuture<'a, Result<RelationsPage, Stop>> {
        Box::pin(async move {
            let options = RelationsOptions {
                from,
                dir: Direction::Backward,
                limit: Some(UInt::from(self.limits.page_limit)),
                include_relations: IncludeRelations::RelationsOfType(RelationType::Reference),
                recurse: false,
            };
            match tokio::time::timeout(
                self.limits.page_timeout,
                self.room.relations(self.root.clone(), options),
            )
            .await
            {
                Err(_) => Err(Stop::Timeout),
                Ok(Err(err)) => Err(relations_error(&err)),
                Ok(Ok(relations)) => Ok(RelationsPage {
                    events: relations.chunk,
                    next_batch: relations.next_batch_token,
                }),
            }
        })
    }
}

struct Live {
    _handles: std::sync::Arc<EventCacheDropHandles>,
    cache: RoomEventCache,
    subscriber: RoomEventCacheSubscriber,
    initial: Vec<TimelineEvent>,
}

enum LiveSeam {
    Subscribed(Live),
    Failed,
    #[cfg(test)]
    Empty,
    #[cfg(test)]
    Lagged,
}

fn error_status(err: &matrix_sdk::Error) -> Option<u16> {
    err.as_client_api_error().map(|api| api.status_code.as_u16())
}

fn relations_error(err: &matrix_sdk::Error) -> Stop {
    if matches!(err, matrix_sdk::Error::Timeout) {
        return Stop::Timeout;
    }
    let message = err.to_string();
    if matches!(err.client_api_error_kind(), Some(ErrorKind::Unrecognized))
        || matches!(error_status(err), Some(404 | 405))
        || message.contains("M_UNRECOGNIZED")
        || message.contains("404")
        || message.contains("405")
    {
        Stop::Unsupported
    } else {
        Stop::Unavailable
    }
}

fn root_error(err: &matrix_sdk::Error) -> Stop {
    if matches!(err, matrix_sdk::Error::Timeout) {
        return Stop::Timeout;
    }
    if matches!(err.client_api_error_kind(), Some(ErrorKind::Unrecognized))
        || matches!(error_status(err), Some(405))
    {
        Stop::Unsupported
    } else {
        Stop::Unavailable
    }
}

async fn subscribe_live(room: &Room) -> Option<Live> {
    let _ = room.client().event_cache().subscribe();
    let (cache, handles) = room.event_cache().await.ok()?;
    let (initial, subscriber) = cache.subscribe().await.ok()?;
    Some(Live {
        _handles: handles,
        cache,
        subscriber,
        initial,
    })
}

/// Load the root and its complete bounded relation history.
pub(crate) async fn catch_up<S: DocumentSink + Send + 'static>(
    input: &DocumentInput<S>,
    room: &Room,
) -> Report {
    catch_up_with_limits(input, room, Limits::default()).await
}

pub(crate) async fn catch_up_with_limits<S: DocumentSink + Send + 'static>(
    input: &DocumentInput<S>,
    room: &Room,
    limits: Limits,
) -> Report {
    let root_id = input.identity.root_id.clone();
    let live = match subscribe_live(room).await {
        Some(live) => LiveSeam::Subscribed(live),
        None => LiveSeam::Failed,
    };
    if room.encryption_state().is_unknown() {
        let _ = room.request_encryption_state().await;
    }
    let loaded = tokio::time::timeout(
        limits.page_timeout,
        room.load_or_fetch_event(&root_id, None),
    )
    .await;
    let root_event = match loaded {
        Err(_) => {
            return settle(input, Coverage::Incomplete(Stop::Timeout), Report::default());
        }
        Ok(Err(err)) => {
            return settle(input, Coverage::Incomplete(root_error(&err)), Report::default());
        }
        Ok(Ok(event)) => event,
    };
    let mut source = RoomRelations {
        room,
        root: root_id,
        limits,
    };
    run(input, room, &root_event, &mut source, live, limits).await
}

async fn run<S: DocumentSink + Send + 'static>(
    input: &DocumentInput<S>,
    room: &Room,
    root_event: &TimelineEvent,
    source: &mut dyn RelationSource,
    mut live: LiveSeam,
    limits: Limits,
) -> Report {
    let mut report = Report::default();
    if !input
        .with_scope(|scope| {
            scope.reducer.history = Coverage::Pending;
        })
        .is_some()
    {
        report.coverage = Coverage::Incomplete(Stop::StaleGeneration);
        return report;
    }

    let live_failed = matches!(live, LiveSeam::Failed);
    #[cfg(test)]
    let live_lagged = matches!(live, LiveSeam::Lagged);
    #[cfg(not(test))]
    let live_lagged = false;
    let mut stop = None;
    let mut versions = Vec::new();

    if root_event.kind.is_utd() {
        report.undecryptable += 1;
        stop = Some(Stop::DecryptionFailure);
    } else {
        let delivery = input.admit(
            room,
            SdkSource::Fetched(&input.identity.root_id),
            root_event,
        );
        let event_type = root_event
            .raw()
            .get_field::<String>("type")
            .ok()
            .flatten()
            .unwrap_or_default();
        let root_id = input.identity.root_id.as_str();
        record_delivery(
            &mut report,
            delivery,
            root_id,
            root_id,
            &event_type,
            true,
            &mut stop,
        );
    }

    if stop.is_none() {
        let cached = match &live {
            LiveSeam::Subscribed(inner) => inner.initial.clone(),
            _ => Vec::new(),
        };
        let mut relevant = 0usize;
        for event in &cached {
            if !cached_relevant(event) {
                continue;
            }
            relevant += 1;
            if relevant > limits.max_events {
                stop = Some(Stop::Cap);
                break;
            }
            if is_version(event) {
                versions.push((Origin::Live, event.clone()));
            } else {
                observe(input, room, &mut report, &mut stop, Origin::Live, event);
            }
            if stop.is_some() {
                break;
            }
        }
    }

    let mut token = None;
    let mut seen_tokens = HashSet::new();
    let mut complete = false;
    while stop.is_none() {
        if report.pages >= limits.max_pages {
            stop = Some(Stop::Cap);
            break;
        }
        if !current(input) {
            stop = Some(Stop::StaleGeneration);
            break;
        }
        let page = match tokio::time::timeout(
            limits.page_timeout,
            source.next_page(token.clone()),
        )
        .await
        {
            Err(_) => {
                stop = Some(Stop::Timeout);
                break;
            }
            Ok(Err(reason)) => {
                stop = Some(reason);
                break;
            }
            Ok(Ok(page)) => page,
        };
        if !current(input) {
            stop = Some(Stop::StaleGeneration);
            break;
        }
        report.pages += 1;
        report.fetched += page.events.len();
        if report.fetched > limits.max_events {
            stop = Some(Stop::Cap);
            break;
        }
        for event in page.events {
            if !current(input) {
                stop = Some(Stop::StaleGeneration);
                break;
            }
            if is_version(&event) {
                versions.push((Origin::Fetched, event));
            } else {
                observe(input, room, &mut report, &mut stop, Origin::Fetched, &event);
            }
            if stop.is_some() {
                break;
            }
        }
        if stop.is_some() {
            break;
        }
        match page.next_batch {
            None => {
                complete = true;
                break;
            }
            Some(next) => {
                if token.as_deref() == Some(next.as_str())
                    || !seen_tokens.insert(next.clone())
                {
                    stop = Some(Stop::RepeatedToken);
                    break;
                }
                token = Some(next);
            }
        }
    }

    if stop.is_none() {
        for (origin, event) in &versions {
            if !current(input) {
                stop = Some(Stop::StaleGeneration);
                break;
            }
            observe(input, room, &mut report, &mut stop, *origin, event);
            if stop.is_some() {
                break;
            }
        }
    }
    if stop.is_none() && !complete {
        stop = Some(Stop::Cap);
    }

    if stop.is_none() {
        if let LiveSeam::Subscribed(inner) = &mut live {
            drain_live(input, room, inner, &mut report, &mut stop, limits).await;
        }
    }
    if stop.is_none() && live_failed {
        stop = Some(Stop::Unavailable);
    }
    if stop.is_none() && live_lagged {
        stop = Some(Stop::LiveLag);
    }

    let coverage = match stop {
        Some(reason) => Coverage::Incomplete(reason),
        None => Coverage::Complete,
    };
    settle_report(input, coverage, &mut report)
}

fn settle<S: DocumentSink>(
    input: &DocumentInput<S>,
    coverage: Coverage,
    mut report: Report,
) -> Report {
    report.coverage = coverage;
    settle_report(input, coverage, &mut report)
}

fn settle_report<S: DocumentSink>(
    input: &DocumentInput<S>,
    coverage: Coverage,
    report: &mut Report,
) -> Report {
    let settled = input.with_scope(|scope| {
        let reducer = &mut scope.reducer;
        if coverage.is_complete() {
            if let Coverage::Incomplete(reason) = reducer.history {
                reducer.mark_incomplete();
                reducer.history = Coverage::Incomplete(reason);
                return reducer.history;
            }
            let root_state = reducer.root_state(&reducer.root_id);
            if root_state != Some(RootState::Open) {
                let reason = match root_state {
                    Some(RootState::Redacted) => Stop::Redacted,
                    Some(RootState::Conflicted) => Stop::Conflicted,
                    _ => Stop::Unavailable,
                };
                reducer.mark_incomplete();
                reducer.history = Coverage::Incomplete(reason);
                return reducer.history;
            }
            match reducer.sink.pending_changes() {
                Ok(0) => {
                    reducer.history = Coverage::Complete;
                    Coverage::Complete
                }
                Ok(pending) => {
                    report.pending_dependencies = pending;
                    reducer.mark_incomplete();
                    reducer.history = Coverage::Incomplete(Stop::MissingDependency);
                    reducer.history
                }
                Err(_) => {
                    reducer.mark_incomplete();
                    reducer.history = Coverage::Incomplete(Stop::Unavailable);
                    reducer.history
                }
            }
        } else {
            reducer.mark_incomplete();
            reducer.history = coverage;
            coverage
        }
    });
    report.coverage = settled.unwrap_or(Coverage::Incomplete(Stop::StaleGeneration));
    report.clone()
}

fn current<S: DocumentSink>(input: &DocumentInput<S>) -> bool {
    input
        .with_scope(|scope| !scope.reducer.is_retired())
        .unwrap_or(false)
}

fn cached_relevant(event: &TimelineEvent) -> bool {
    let Some(event_type) = event
        .raw()
        .get_field::<String>("type")
        .ok()
        .flatten()
    else {
        return false;
    };
    if event.kind.is_utd() {
        return matches!(
            ProductEventKind::from_event_type(&event_type),
            Ok(ProductEventKind::Document
                | ProductEventKind::DocumentChange
                | ProductEventKind::DocumentVersion)
        );
    }
    super::is_document_delivery(&event_type, is_redacted(event.raw()))
}

fn record_delivery(
    report: &mut Report,
    delivery: Delivery,
    root_id: &str,
    event_id: &str,
    event_type: &str,
    rejection_stops: bool,
    stop: &mut Option<Stop>,
) {
    record(report, delivery);
    if stop.is_some() {
        return;
    }
    *stop = match delivery {
        Delivery::Conflicted
        | Delivery::Accepted(Accepted::Change(ApplyOutcome::Conflicted)) => {
            Some(Stop::Conflicted)
        }
        Delivery::Accepted(Accepted::Redacted)
            if event_id == root_id
                || event_type == ProductEventKind::DocumentChange.event_type() =>
        {
            Some(Stop::Redacted)
        }
        Delivery::Rejected(_) | Delivery::Unavailable(_) if rejection_stops => {
            Some(Stop::Rejected)
        }
        _ => None,
    };
}

fn rejection_relevant(
    origin: Origin,
    event: &TimelineEvent,
    event_type: &str,
    event_id: &str,
    root_id: &str,
) -> bool {
    match origin {
        Origin::Fetched => true,
        Origin::Live => {
            if event_type == ProductEventKind::Document.event_type() {
                event_id == root_id
            } else {
                let Some(content) = event
                    .raw()
                    .get_field::<serde_json::Value>("content")
                    .ok()
                    .flatten()
                else {
                    return true;
                };
                let Some(related) = content
                    .get("m.relates_to")
                    .and_then(|related| related.get("event_id"))
                    .and_then(serde_json::Value::as_str)
                else {
                    return true;
                };
                related == root_id
            }
        }
    }
}

fn is_version(event: &TimelineEvent) -> bool {
    if event.kind.is_utd() || is_redacted(event.raw()) {
        return false;
    }
    event
        .raw()
        .get_field::<String>("type")
        .ok()
        .flatten()
        .as_deref()
        == Some(ProductEventKind::DocumentVersion.event_type())
}

#[derive(Clone, Copy)]
enum Origin {
    Live,
    Fetched,
}

fn observe<S: DocumentSink>(
    input: &DocumentInput<S>,
    room: &Room,
    report: &mut Report,
    stop: &mut Option<Stop>,
    origin: Origin,
    event: &TimelineEvent,
) {
    if event.kind.is_utd() {
        report.undecryptable += 1;
        *stop = Some(Stop::DecryptionFailure);
        return;
    }
    let Some(event_id) = event.event_id() else {
        report.rejected += 1;
        if matches!(origin, Origin::Fetched) {
            *stop = Some(Stop::Rejected);
        }
        return;
    };
    let Ok(event_type) = event.raw().get_field::<String>("type") else {
        report.rejected += 1;
        if matches!(origin, Origin::Fetched) {
            *stop = Some(Stop::Rejected);
        }
        return;
    };
    let Some(event_type) = event_type else {
        report.rejected += 1;
        if matches!(origin, Origin::Fetched) {
            *stop = Some(Stop::Rejected);
        }
        return;
    };
    let redacted = is_redacted(event.raw());
    if matches!(origin, Origin::Fetched)
        && event_type == "m.room.encrypted"
        && !redacted
        && event.encryption_info().is_none()
    {
        report.undecryptable += 1;
        *stop = Some(Stop::DecryptionFailure);
        return;
    }
    if !super::is_document_delivery(&event_type, redacted) {
        return;
    }
    let rejection_stops = rejection_relevant(
        origin,
        event,
        &event_type,
        event_id.as_str(),
        input.identity.root_id.as_str(),
    );
    let source = match origin {
        Origin::Live => SdkSource::Live,
        Origin::Fetched => SdkSource::Fetched(&event_id),
    };
    let delivery = input.admit(room, source, event);
    if matches!(delivery, Delivery::StaleGeneration) {
        *stop = Some(Stop::StaleGeneration);
        record(report, delivery);
        return;
    }
    record_delivery(
        report,
        delivery,
        input.identity.root_id.as_str(),
        event_id.as_str(),
        &event_type,
        rejection_stops,
        stop,
    );
}

fn record(report: &mut Report, delivery: Delivery) {
    match delivery {
        Delivery::Accepted(Accepted::Root) => report.applied += 1,
        Delivery::Accepted(Accepted::Change(
            ApplyOutcome::Applied | ApplyOutcome::Unresolved,
        )) => report.applied += 1,
        Delivery::Accepted(Accepted::Change(ApplyOutcome::Duplicate)) => {
            report.duplicates += 1
        }
        Delivery::Accepted(Accepted::Change(ApplyOutcome::Conflicted)) => {
            report.conflicted += 1
        }
        Delivery::Accepted(Accepted::Version) => report.applied += 1,
        Delivery::Accepted(Accepted::Redacted) => report.redacted += 1,
        Delivery::Duplicate => report.duplicates += 1,
        Delivery::Conflicted => report.conflicted += 1,
        Delivery::Rejected(_) | Delivery::Unavailable(_) => report.rejected += 1,
        Delivery::StaleGeneration => {}
    }
}

async fn drain_live<S: DocumentSink + Send + 'static>(
    input: &DocumentInput<S>,
    room: &Room,
    live: &mut Live,
    report: &mut Report,
    stop: &mut Option<Stop>,
    limits: Limits,
) {
    for round in 0..limits.max_live_rounds {
        let mut processed = 0usize;
        loop {
            match live.subscriber.try_recv() {
                Ok(RoomEventCacheUpdate::UpdateTimelineEvents(update)) => {
                    processed += 1;
                    process_update(input, room, &live.cache, update, report, stop).await;
                    if stop.is_some() {
                        return;
                    }
                }
                Ok(_) => {}
                Err(TryRecvError::Empty) => break,
                Err(TryRecvError::Lagged(_)) | Err(TryRecvError::Closed) => {
                    *stop = Some(Stop::LiveLag);
                    return;
                }
            }
        }
        if round + 1 == limits.max_live_rounds {
            break;
        }
        if !limits.live_quiet.is_zero() {
            tokio::time::sleep(limits.live_quiet).await;
        }
        if !current(input) {
            *stop = Some(Stop::StaleGeneration);
            return;
        }
        if processed == 0 && round > 0 {
            break;
        }
    }
}

async fn process_update<S: DocumentSink + Send + 'static>(
    input: &DocumentInput<S>,
    room: &Room,
    cache: &RoomEventCache,
    update: TimelineVectorDiffs,
    report: &mut Report,
    stop: &mut Option<Stop>,
) {
    let mut redactions = HashSet::new();
    for diff in update.diffs {
        let values: Vec<TimelineEvent> = match diff {
            VectorDiff::Append { values } | VectorDiff::Reset { values } => {
                values.into_iter().collect()
            }
            VectorDiff::PushFront { value }
            | VectorDiff::PushBack { value }
            | VectorDiff::Insert { value, .. }
            | VectorDiff::Set { value, .. } => vec![value],
            _ => continue,
        };
        for event in values {
            let raw = event.raw();
            let event_type = raw
                .get_field::<String>("type")
                .ok()
                .flatten()
                .unwrap_or_default();
            if event.kind.is_utd()
                || (event_type == "m.room.encrypted"
                    && !is_redacted(raw)
                    && event.encryption_info().is_none())
            {
                report.undecryptable += 1;
                *stop = Some(Stop::DecryptionFailure);
                return;
            }
            if event_type == "m.room.redaction" {
                if let Some(id) = raw
                    .get_field::<String>("redacts")
                    .ok()
                    .flatten()
                    .and_then(|id| EventId::parse(id).ok())
                {
                    redactions.insert(id);
                }
                if let Some(id) = raw
                    .get_field::<serde_json::Value>("content")
                    .ok()
                    .flatten()
                    .and_then(|content| {
                        content
                            .get("redacts")
                            .and_then(|id| id.as_str())
                            .and_then(|id| EventId::parse(id).ok())
                    })
                {
                    redactions.insert(id);
                }
            }
            if super::is_document_delivery(&event_type, is_redacted(raw)) {
                let before = report.applied;
                observe(input, room, report, stop, Origin::Live, &event);
                if report.applied > before {
                    report.live_applied += 1;
                }
                if stop.is_some() {
                    break;
                }
            }
        }
        if stop.is_some() {
            break;
        }
    }
    for id in redactions {
        input.admit_cached_event(room, cache, id, true).await;
        if !current(input) {
            *stop = Some(Stop::StaleGeneration);
            return;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use super::super::{derive_actor, DocumentEvents};
    use crate::document::engine::{DocumentEngine, IngestOutcome};
    use automerge::ActorId;
    use base64::Engine as _;
    use matrix_sdk::{
        deserialized_responses::{UnableToDecryptInfo, UnableToDecryptReason},
        ruma::{
            events::{AnySyncTimelineEvent, AnyTimelineEvent},
            serde::Raw,
            EventId, OwnedRoomId, RoomId, UserId,
        },
        test_utils::mocks::{MatrixMockServer, RoomRelationsResponseTemplate},
    };
    use serde_json::{json, Value};
    use std::{
        collections::VecDeque,
        sync::{
            atomic::{AtomicUsize, Ordering},
            Arc,
        },
    };

    const ROOM: &str = "!docs:localhost";
    const ROOT_ID: &str = "$root:localhost";
    const DOC_UUID: &str = "0123456789abcdef0123456789abcdef";
    const ROOT_NONCE: &str = "11111111111111111111111111111111";
    const BOB_NONCE: &str = "22222222222222222222222222222222";
    const ALICE: &str = "@alice:localhost";
    const BOB: &str = "@bob:localhost";
    const DOCUMENT: &str = "org.lightning.document";
    const CHANGE: &str = "org.lightning.document.change";
    const VERSION: &str = "org.lightning.document.version";
    const UNKNOWN_HEAD: &str =
        "0000000000000000000000000000000000000000000000000000000000000000";

    fn actor(hex: &str) -> ActorId {
        hex.parse().expect("hex actor")
    }

    fn encode(bytes: &[u8]) -> String {
        base64::engine::general_purpose::STANDARD.encode(bytes)
    }

    fn init_bytes(actor: &ActorId) -> Vec<u8> {
        use automerge::{transaction::Transactable, AutoCommit, ObjType, ROOT};
        let mut doc = AutoCommit::new().with_actor(actor.clone());
        doc.put_object(ROOT, "text", ObjType::Text).unwrap();
        let hash = doc.commit().expect("init change");
        doc.get_change_by_hash(&hash)
            .expect("init bytes")
            .raw_bytes()
            .to_vec()
    }

    fn root_payload() -> (Value, ActorId, Vec<u8>) {
        let init_actor = derive_actor(ROOM, DOC_UUID, ALICE, ROOT_NONCE).unwrap();
        let init = init_bytes(&init_actor);
        let content = json!({
            "v": 1,
            "format": "automerge-text-v1",
            "doc_uuid": DOC_UUID,
            "title": "Meeting notes",
            "actor_nonce": ROOT_NONCE,
            "init": encode(&init),
        });
        (content, init_actor, init)
    }

    fn change_content(nonce: &str, root_id: &str, change: &[u8]) -> Value {
        json!({
            "v": 1,
            "doc_uuid": DOC_UUID,
            "actor_nonce": nonce,
            "changes": [encode(change)],
            "m.relates_to": { "rel_type": "m.reference", "event_id": root_id },
        })
    }

    fn chained_changes(init: &[u8], creator: &ActorId, parts: &[&str]) -> Vec<Vec<u8>> {
        let author = derive_actor(ROOM, DOC_UUID, BOB, BOB_NONCE).unwrap();
        let mut engine = DocumentEngine::open(init, creator, author).unwrap();
        let mut position = 0usize;
        let mut out = Vec::new();
        for part in parts {
            let change = engine.splice_utf16(position, 0, part).unwrap().unwrap();
            position += part.encode_utf16().count();
            out.push(change.bytes);
        }
        out
    }

    fn sdk_event(id: &str, ty: &str, sender: &str, content: &Value) -> TimelineEvent {
        let raw = serde_json::value::to_raw_value(&json!({
            "event_id": id, "type": ty, "sender": sender, "room_id": ROOM,
            "origin_server_ts": 1, "content": content,
        }))
        .unwrap();
        TimelineEvent::from_plaintext(Raw::from_json(raw))
    }

    fn page_event(id: &str, ty: &str, sender: &str, content: &Value) -> Raw<AnyTimelineEvent> {
        Raw::from_json(
            serde_json::value::to_raw_value(&json!({
                "event_id": id, "type": ty, "sender": sender, "room_id": ROOM,
                "origin_server_ts": 1, "content": content,
            }))
            .unwrap(),
        )
    }

    fn utd_event(id: &str) -> TimelineEvent {
        let raw = serde_json::value::to_raw_value(&json!({
            "event_id": id, "type": "m.room.encrypted", "sender": BOB, "room_id": ROOM,
            "origin_server_ts": 1,
            "content": { "algorithm": "m.megolm.v1.aes-sha2", "ciphertext": "AA" },
        }))
        .unwrap();
        TimelineEvent::from_utd(
            Raw::<AnySyncTimelineEvent>::from_json(raw),
            UnableToDecryptInfo {
                session_id: None,
                reason: UnableToDecryptReason::Unknown,
            },
        )
    }

    fn empty_live() -> LiveSeam {
        LiveSeam::Empty
    }

    fn conflicting_pair(
        init: &[u8],
        creator: &ActorId,
    ) -> (Vec<u8>, Vec<u8>) {
        let author = derive_actor(ROOM, DOC_UUID, BOB, BOB_NONCE).unwrap();
        let mut left = DocumentEngine::open(init, creator, author.clone()).unwrap();
        let left_change = left.splice_utf16(0, 0, "left").unwrap().unwrap();
        let mut right = DocumentEngine::open(init, creator, author).unwrap();
        let right_change = right.splice_utf16(0, 0, "right").unwrap().unwrap();
        assert_ne!(left_change.hash, right_change.hash);
        (left_change.bytes, right_change.bytes)
    }

    fn sdk_redacted_event(id: &str, ty: &str, sender: &str) -> TimelineEvent {
        let raw = serde_json::value::to_raw_value(&json!({
            "event_id": id, "type": ty, "sender": sender, "room_id": ROOM,
            "origin_server_ts": 2, "content": {},
            "unsigned": {
                "redacted_because": {
                    "type": "m.room.redaction", "sender": sender, "content": {},
                },
            },
        }))
        .unwrap();
        TimelineEvent::from_plaintext(Raw::from_json(raw))
    }

    fn fast() -> Limits {
        Limits {
            page_limit: 50,
            max_pages: 8,
            max_events: 100,
            page_timeout: Duration::from_secs(5),
            live_quiet: Duration::ZERO,
            max_live_rounds: 1,
        }
    }

    async fn plain_room() -> (MatrixMockServer, OwnedRoomId, Room) {
        let server = MatrixMockServer::new().await;
        server.mock_room_state_encryption().plain().mount().await;
        let client = server.client_builder().build().await;
        let room_id = RoomId::parse(ROOM).unwrap();
        let room = server.sync_joined_room(&client, &room_id).await;
        assert!(!room.latest_encryption_state().await.unwrap().is_encrypted());
        (server, room_id, room)
    }

    #[derive(Default)]
    struct RealSink {
        engine: Option<DocumentEngine>,
        opens: usize,
        applies: usize,
        invalidations: usize,
    }

    impl RealSink {
        fn text(&self) -> Option<String> {
            self.engine.as_ref().and_then(|engine| engine.current_text().ok())
        }
    }

    impl DocumentSink for RealSink {
        type Error = ();

        fn open_root(
            &mut self,
            _doc_uuid: &str,
            init: &[u8],
            init_actor: &ActorId,
        ) -> Result<(), ()> {
            self.opens += 1;
            self.engine =
                Some(DocumentEngine::open(init, init_actor, actor("ff")).map_err(|_| ())?);
            Ok(())
        }

        fn apply_changes(
            &mut self,
            changes: &[Vec<u8>],
            authenticated_actor: &ActorId,
        ) -> Result<(ApplyOutcome, Option<super::super::ConflictTombstone>), ()> {
            self.applies += 1;
            let engine = self.engine.as_mut().ok_or(())?;
            let outcome = match engine
                .ingest_batch(changes.iter().map(Vec::as_slice), authenticated_actor)
            {
                IngestOutcome::Applied { .. } => ApplyOutcome::Applied,
                IngestOutcome::Duplicate => ApplyOutcome::Duplicate,
                IngestOutcome::Unresolved { .. } => ApplyOutcome::Unresolved,
                IngestOutcome::Conflicted => ApplyOutcome::Conflicted,
                IngestOutcome::Rejected(_) => return Err(()),
            };
            Ok((outcome, engine.conflict().cloned()))
        }

        fn save_version(
            &mut self,
            _event_id: &str,
            _label: &str,
            _sender: &str,
            _origin_server_ts_ms: Option<i64>,
            heads: &[automerge::ChangeHash],
        ) -> Result<(), ()> {
            let engine = self.engine.as_mut().ok_or(())?;
            let known: HashSet<automerge::ChangeHash> = engine
                .changes()
                .into_iter()
                .filter_map(|bytes| automerge::Change::from_bytes(bytes).ok())
                .map(|change| change.hash())
                .collect();
            if heads.iter().all(|head| known.contains(head)) {
                Ok(())
            } else {
                Err(())
            }
        }

        fn splice(
            &mut self,
            index: usize,
            delete: usize,
            insert: &str,
        ) -> Result<Option<Vec<u8>>, ()> {
            let engine = self.engine.as_mut().ok_or(())?;
            engine
                .splice_utf16(index, delete, insert)
                .map(|change| change.map(|change| change.bytes))
                .map_err(|_| ())
        }

        fn invalidate(&mut self) {
            self.invalidations += 1;
        }

        fn pending_changes(&mut self) -> Result<usize, ()> {
            Ok(self
                .engine
                .as_ref()
                .map(DocumentEngine::pending_changes)
                .unwrap_or(0))
        }
    }

    #[derive(Default)]
    struct FakeSink {
        opens: usize,
        applies: usize,
        invalidations: usize,
        pending: usize,
        unresolved: bool,
    }

    impl DocumentSink for FakeSink {
        type Error = ();

        fn open_root(
            &mut self,
            _doc_uuid: &str,
            _init: &[u8],
            _init_actor: &ActorId,
        ) -> Result<(), ()> {
            self.opens += 1;
            Ok(())
        }

        fn apply_changes(
            &mut self,
            _changes: &[Vec<u8>],
            _authenticated_actor: &ActorId,
        ) -> Result<(ApplyOutcome, Option<super::super::ConflictTombstone>), ()> {
            self.applies += 1;
            let outcome = if self.unresolved {
                ApplyOutcome::Unresolved
            } else {
                ApplyOutcome::Applied
            };
            Ok((outcome, None))
        }

        fn save_version(
            &mut self,
            _event_id: &str,
            _label: &str,
            _sender: &str,
            _origin_server_ts_ms: Option<i64>,
            _heads: &[automerge::ChangeHash],
        ) -> Result<(), ()> {
            Ok(())
        }

        fn splice(
            &mut self,
            _index: usize,
            _delete: usize,
            _insert: &str,
        ) -> Result<Option<Vec<u8>>, ()> {
            Ok(None)
        }

        fn invalidate(&mut self) {
            self.invalidations += 1;
        }

        fn pending_changes(&mut self) -> Result<usize, ()> {
            Ok(self.pending)
        }
    }

    #[derive(Clone, Default)]
    struct Counts {
        opens: Arc<AtomicUsize>,
        applies: Arc<AtomicUsize>,
        invalidations: Arc<AtomicUsize>,
    }

    #[derive(Clone)]
    struct CountSink(Counts);

    impl DocumentSink for CountSink {
        type Error = ();

        fn open_root(
            &mut self,
            _doc_uuid: &str,
            _init: &[u8],
            _init_actor: &ActorId,
        ) -> Result<(), ()> {
            self.0.opens.fetch_add(1, Ordering::SeqCst);
            Ok(())
        }

        fn apply_changes(
            &mut self,
            _changes: &[Vec<u8>],
            _authenticated_actor: &ActorId,
        ) -> Result<(ApplyOutcome, Option<super::super::ConflictTombstone>), ()> {
            self.0.applies.fetch_add(1, Ordering::SeqCst);
            Ok((ApplyOutcome::Applied, None))
        }

        fn save_version(
            &mut self,
            _event_id: &str,
            _label: &str,
            _sender: &str,
            _origin_server_ts_ms: Option<i64>,
            _heads: &[automerge::ChangeHash],
        ) -> Result<(), ()> {
            Ok(())
        }

        fn splice(
            &mut self,
            _index: usize,
            _delete: usize,
            _insert: &str,
        ) -> Result<Option<Vec<u8>>, ()> {
            Ok(None)
        }

        fn invalidate(&mut self) {
            self.0.invalidations.fetch_add(1, Ordering::SeqCst);
        }
    }

    struct FakeSource {
        pages: VecDeque<RelationsPage>,
        calls: usize,
    }

    impl FakeSource {
        fn new(pages: Vec<RelationsPage>) -> Self {
            Self {
                pages: pages.into(),
                calls: 0,
            }
        }
    }

    impl RelationSource for FakeSource {
        fn next_page<'a>(
            &'a mut self,
            _from: Option<String>,
        ) -> BoxFuture<'a, Result<RelationsPage, Stop>> {
            self.calls += 1;
            let page = self.pages.pop_front().unwrap_or(RelationsPage {
                events: Vec::new(),
                next_batch: None,
            });
            Box::pin(async move { Ok(page) })
        }
    }

    struct CancelSource {
        page: Option<RelationsPage>,
        on_first: Option<Box<dyn FnMut() + Send>>,
        calls: usize,
    }

    impl RelationSource for CancelSource {
        fn next_page<'a>(
            &'a mut self,
            _from: Option<String>,
        ) -> BoxFuture<'a, Result<RelationsPage, Stop>> {
            self.calls += 1;
            if let Some(mut on_first) = self.on_first.take() {
                on_first();
            }
            let page = self.page.take().unwrap_or(RelationsPage {
                events: Vec::new(),
                next_batch: None,
            });
            Box::pin(async move { Ok(page) })
        }
    }

    struct DelaySource;

    impl RelationSource for DelaySource {
        fn next_page<'a>(
            &'a mut self,
            _from: Option<String>,
        ) -> BoxFuture<'a, Result<RelationsPage, Stop>> {
            Box::pin(async move {
                tokio::time::sleep(Duration::from_millis(50)).await;
                Ok(RelationsPage {
                    events: Vec::new(),
                    next_batch: None,
                })
            })
        }
    }

    struct SaveOnFetchSource {
        client: matrix_sdk::Client,
        room_id: OwnedRoomId,
        event: TimelineEvent,
        pages: VecDeque<RelationsPage>,
        saved: bool,
    }

    impl RelationSource for SaveOnFetchSource {
        fn next_page<'a>(
            &'a mut self,
            _from: Option<String>,
        ) -> BoxFuture<'a, Result<RelationsPage, Stop>> {
            let inject = if self.saved {
                None
            } else {
                self.saved = true;
                Some((
                    self.client.clone(),
                    self.room_id.clone(),
                    self.event.clone(),
                ))
            };
            let page = self.pages.pop_front().unwrap_or(RelationsPage {
                events: Vec::new(),
                next_batch: None,
            });
            Box::pin(async move {
                if let Some((client, room_id, event)) = inject {
                    use matrix_sdk::ruma::api::client::sync::sync_events::v5;
                    use matrix_sdk_base::RequestedRequiredStates;
                    let mut response = v5::Response::new("history-live".to_owned());
                    let mut entry = v5::response::Room::default();
                    entry.timeline =
                        vec![Raw::from_json(event.raw().json().to_owned())];
                    response.rooms.insert(room_id, entry);
                    client
                        .process_sliding_sync_test_helper(
                            &response,
                            &RequestedRequiredStates::default(),
                        )
                        .await
                        .unwrap();
                }
                Ok(page)
            })
        }
    }

    fn page(events: Vec<TimelineEvent>, next_batch: Option<&str>) -> RelationsPage {
        RelationsPage {
            events,
            next_batch: next_batch.map(ToOwned::to_owned),
        }
    }

    #[tokio::test]
    async fn document_history_complete_pages_match_on_fresh_and_warm_clients() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a", "b", "c"]);
        let event_a = || sdk_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0]));
        let pages = || {
            vec![
                page(
                    vec![
                        event_a(),
                        sdk_event("$b:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[1])),
                        event_a(),
                    ],
                    Some("p2"),
                ),
                page(
                    vec![sdk_event("$c:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[2]))],
                    None,
                ),
            ]
        };

        let scopes = DocumentEvents::default();
        let input = scopes.activate(&room, EventId::parse(ROOT_ID).unwrap(), 1, RealSink::default());
        let mut source = FakeSource::new(pages());
        let report = run(&input, &room, &root_event, &mut source, empty_live(), fast()).await;
        assert_eq!(report.coverage, Coverage::Complete);
        assert_eq!(report.pages, 2);
        assert_eq!(report.fetched, 4);
        assert_eq!(report.applied, 4);
        assert_eq!(report.duplicates, 1);
        assert_eq!(report.rejected, 0);
        assert_eq!(source.calls, 2);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.sink.text()).flatten(),
            Some("abc".to_owned())
        );

        let warm = DocumentEvents::default();
        let warm_input = warm.activate(&room, EventId::parse(ROOT_ID).unwrap(), 2, RealSink::default());
        assert_eq!(
            warm_input.admit(&room, SdkSource::Live, &root_event),
            Delivery::Accepted(Accepted::Root)
        );
        assert_eq!(
            warm_input.admit(
                &room,
                SdkSource::Live,
                &sdk_event("$c:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[2])),
            ),
            Delivery::Accepted(Accepted::Change(ApplyOutcome::Unresolved))
        );
        let mut warm_source = FakeSource::new(pages());
        let warm_report = run(&warm_input, &room, &root_event, &mut warm_source, empty_live(), fast()).await;
        assert_eq!(warm_report.coverage, Coverage::Complete);
        assert_eq!(warm_report.applied, 2);
        assert_eq!(warm_report.duplicates, 3);
        assert_eq!(
            warm_input.with_scope(|scope| scope.reducer.sink.text()).flatten(),
            Some("abc".to_owned())
        );
        assert_eq!(
            warm_input.with_scope(|scope| scope.reducer.sink.applies),
            Some(3)
        );
    }

    #[tokio::test]
    async fn document_history_repeated_token_is_read_only_incomplete() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a", "b"]);
        let scopes = DocumentEvents::default();
        let input = scopes.activate(&room, EventId::parse(ROOT_ID).unwrap(), 3, FakeSink::default());
        let mut source = FakeSource::new(vec![
            page(
                vec![sdk_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0]))],
                Some("same"),
            ),
            page(
                vec![sdk_event("$b:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[1]))],
                Some("same"),
            ),
        ]);
        let report = run(&input, &room, &root_event, &mut source, empty_live(), fast()).await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::RepeatedToken));
        assert_eq!(report.coverage.label(), "repeated_token");
        assert_eq!(report.pages, 2);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.root_state(ROOT_ID)),
            Some(Some(super::super::RootState::HistoryIncomplete))
        );
        assert_eq!(input.with_scope(|scope| scope.reducer.sink.invalidations), Some(1));
        assert!(!input.with_scope(|scope| scope.reducer.editable(ROOT_ID)).unwrap_or(true));
    }

    #[tokio::test]
    async fn document_history_missing_dependency_is_read_only_incomplete() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a", "b"]);
        let scopes = DocumentEvents::default();
        let input = scopes.activate(&room, EventId::parse(ROOT_ID).unwrap(), 4, RealSink::default());
        let mut source = FakeSource::new(vec![page(
            vec![sdk_event("$b:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[1]))],
            None,
        )]);
        let report = run(&input, &room, &root_event, &mut source, empty_live(), fast()).await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::MissingDependency));
        assert_eq!(report.pending_dependencies, 1);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.root_state(ROOT_ID)),
            Some(Some(super::super::RootState::HistoryIncomplete))
        );
        assert!(!input.with_scope(|scope| scope.reducer.editable(ROOT_ID)).unwrap_or(true));
    }

    #[tokio::test]
    async fn document_history_undecryptable_page_is_read_only_incomplete() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, _creator, _init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let scopes = DocumentEvents::default();
        let input = scopes.activate(&room, EventId::parse(ROOT_ID).unwrap(), 5, FakeSink::default());
        let mut source = FakeSource::new(vec![page(vec![utd_event("$utd:localhost")], None)]);
        let report = run(&input, &room, &root_event, &mut source, empty_live(), fast()).await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::DecryptionFailure));
        assert_eq!(report.undecryptable, 1);
        assert_eq!(report.applied, 1);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.root_state(ROOT_ID)),
            Some(Some(super::super::RootState::HistoryIncomplete))
        );
    }

    #[tokio::test]
    async fn document_history_page_after_scope_replacement_never_reaches_the_helper() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a"]);
        let scopes = DocumentEvents::default();
        let old_counts = Counts::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            6,
            CountSink(old_counts.clone()),
        );
        let replacement_counts = Counts::default();
        let replacement_in_closure = replacement_counts.clone();
        let cancel_scopes = scopes.clone();
        let cancel_room = room.clone();
        let mut source = CancelSource {
            page: Some(page(
                vec![sdk_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0]))],
                None,
            )),
            on_first: Some(Box::new(move || {
                let _ = cancel_scopes.activate(
                    &cancel_room,
                    EventId::parse("$other-root:localhost").unwrap(),
                    7,
                    CountSink(replacement_in_closure.clone()),
                );
            })),
            calls: 0,
        };
        let report = run(&input, &room, &root_event, &mut source, empty_live(), fast()).await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::StaleGeneration));
        assert_eq!(source.calls, 1);
        assert_eq!(old_counts.opens.load(Ordering::SeqCst), 1);
        assert_eq!(old_counts.applies.load(Ordering::SeqCst), 0);
        assert_eq!(old_counts.invalidations.load(Ordering::SeqCst), 0);
        assert_eq!(replacement_counts.opens.load(Ordering::SeqCst), 0);
        assert_eq!(replacement_counts.applies.load(Ordering::SeqCst), 0);
        assert_eq!(replacement_counts.invalidations.load(Ordering::SeqCst), 0);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.history),
            None
        );

        let other_root_id = EventId::parse("$other-root:localhost").unwrap();
        let other_root_event = sdk_event(
            other_root_id.as_str(),
            DOCUMENT,
            ALICE,
            &root_content,
        );
        let other_input = scopes.activate(
            &room,
            other_root_id,
            8,
            CountSink(replacement_counts.clone()),
        );
        let mut other_source = FakeSource::new(vec![page(vec![], None)]);
        let other_report =
            run(&other_input, &room, &other_root_event, &mut other_source, empty_live(), fast()).await;
        assert_eq!(other_report.coverage, Coverage::Complete);
        assert_eq!(replacement_counts.opens.load(Ordering::SeqCst), 1);
        assert_eq!(replacement_counts.applies.load(Ordering::SeqCst), 0);
    }

    #[tokio::test]
    async fn document_history_redacted_change_is_incomplete() {
        for already_applied in [true, false] {
            let (_server, _room_id, room) = plain_room().await;
            let (root_content, creator, init) = root_payload();
            let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
            let changes = chained_changes(&init, &creator, &["a"]);
            let scopes = DocumentEvents::default();
            let input = scopes.activate(
                &room,
                EventId::parse(ROOT_ID).unwrap(),
                20,
                RealSink::default(),
            );
            if already_applied {
                assert_eq!(input.admit(&room, SdkSource::Live, &root_event), Delivery::Accepted(Accepted::Root));
                assert_eq!(
                    input.admit(
                        &room,
                        SdkSource::Live,
                        &sdk_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0])),
                    ),
                    Delivery::Accepted(Accepted::Change(ApplyOutcome::Applied))
                );
            }
            let mut source = FakeSource::new(vec![page(
                vec![sdk_redacted_event("$a:localhost", CHANGE, BOB)],
                None,
            )]);
            let report = run(&input, &room, &root_event, &mut source, empty_live(), fast()).await;
            assert_eq!(report.coverage, Coverage::Incomplete(Stop::Redacted));
            assert_eq!(report.redacted, 1);
            assert_eq!(
                input.with_scope(|scope| scope.reducer.root_state(ROOT_ID)),
                Some(Some(RootState::HistoryIncomplete))
            );
            assert_eq!(
                input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
                Some(false)
            );
            assert_eq!(
                input
                    .with_scope(|scope| {
                        if scope.reducer.editable(ROOT_ID) {
                            scope.reducer.sink.text()
                        } else {
                            None
                        }
                    })
                    .flatten(),
                None
            );
            assert!(input.with_scope(|scope| scope.reducer.sink.invalidations) > Some(0));
        }
    }

    #[tokio::test]
    async fn document_history_engine_rejected_change_is_incomplete() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a"]);
        let garbage = b"this is not an automerge change".to_vec();
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            33,
            RealSink::default(),
        );
        let mut source = FakeSource::new(vec![page(
            vec![
                sdk_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0])),
                sdk_event("$bad:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &garbage)),
            ],
            None,
        )]);
        let report = run(&input, &room, &root_event, &mut source, empty_live(), fast()).await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::Rejected));
        assert_eq!(report.rejected, 1);
        assert_eq!(report.applied, 2);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.root_state(ROOT_ID)),
            Some(Some(RootState::HistoryIncomplete))
        );
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(false)
        );
        assert_eq!(
            input
                .with_scope(|scope| {
                    if scope.reducer.editable(ROOT_ID) {
                        scope.reducer.sink.text()
                    } else {
                        None
                    }
                })
                .flatten(),
            None
        );
        assert_eq!(input.with_scope(|scope| scope.reducer.sink.applies), Some(2));
    }

    #[tokio::test]
    async fn document_history_rejected_version_is_incomplete() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a"]);
        let version = json!({
            "v": 1,
            "label": "Missing",
            "heads": [UNKNOWN_HEAD],
            "m.relates_to": { "rel_type": "m.reference", "event_id": ROOT_ID },
        });
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            34,
            RealSink::default(),
        );
        let mut source = FakeSource::new(vec![page(
            vec![
                sdk_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0])),
                sdk_event("$version:localhost", VERSION, BOB, &version),
            ],
            None,
        )]);
        let report = run(&input, &room, &root_event, &mut source, empty_live(), fast()).await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::Rejected));
        assert_eq!(report.rejected, 1);
        assert_eq!(report.applied, 2);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.root_state(ROOT_ID)),
            Some(Some(RootState::HistoryIncomplete))
        );
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(false)
        );
        assert_eq!(
            input
                .with_scope(|scope| {
                    if scope.reducer.editable(ROOT_ID) {
                        scope.reducer.sink.text()
                    } else {
                        None
                    }
                })
                .flatten(),
            None
        );
    }

    #[tokio::test]
    async fn document_history_conflicted_page_is_incomplete() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let (left, right) = conflicting_pair(&init, &creator);
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            21,
            RealSink::default(),
        );
        let mut source = FakeSource::new(vec![page(
            vec![
                sdk_event("$left:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &left)),
                sdk_event("$right:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &right)),
            ],
            None,
        )]);
        let report = run(&input, &room, &root_event, &mut source, empty_live(), fast()).await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::Conflicted));
        assert_eq!(report.conflicted, 1);
        assert_eq!(report.applied, 2);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.root_state(ROOT_ID)),
            Some(Some(RootState::Conflicted))
        );
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(false)
        );
        assert_eq!(
            input
                .with_scope(|scope| {
                    if scope.reducer.editable(ROOT_ID) {
                        scope.reducer.sink.text()
                    } else {
                        None
                    }
                })
                .flatten(),
            None
        );
    }

    #[tokio::test]
    async fn document_history_cached_irrelevant_events_do_not_block_completion() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a", "b", "c"]);
        let mut live = subscribe_live(&room).await.expect("cache subscription");
        let mut initial = vec![utd_event("$unrelated:localhost")];
        for index in 0..12 {
            initial.push(sdk_event(
                &format!("$noise-{index}:localhost"),
                "m.room.message",
                BOB,
                &json!({ "msgtype": "m.text", "body": "noise" }),
            ));
        }
        initial.push(sdk_event(
            "$a:localhost",
            CHANGE,
            BOB,
            &change_content(BOB_NONCE, ROOT_ID, &changes[0]),
        ));
        live.initial = initial;
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            22,
            RealSink::default(),
        );
        let mut source = FakeSource::new(vec![page(
            vec![
                sdk_event("$b:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[1])),
                sdk_event("$c:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[2])),
            ],
            None,
        )]);
        let report = run(
            &input,
            &room,
            &root_event,
            &mut source,
            LiveSeam::Subscribed(live),
            Limits { max_events: 3, ..fast() },
        )
        .await;
        assert_eq!(report.coverage, Coverage::Complete);
        assert_eq!(report.undecryptable, 0);
        assert_eq!(report.applied, 4);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.sink.text()).flatten(),
            Some("abc".to_owned())
        );
        assert_eq!(input.with_scope(|scope| scope.reducer.sink.applies), Some(3));
    }

    #[tokio::test]
    async fn document_history_cached_foreign_version_does_not_block_completion() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a", "b", "c"]);
        let mut live = subscribe_live(&room).await.expect("cache subscription");
        let foreign_version = json!({
            "v": 1,
            "label": "Other document",
            "heads": [UNKNOWN_HEAD],
            "m.relates_to": {
                "rel_type": "m.reference",
                "event_id": "$other-root:localhost",
            },
        });
        live.initial = vec![sdk_event(
            "$foreign-version:localhost",
            VERSION,
            BOB,
            &foreign_version,
        )];
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            36,
            RealSink::default(),
        );
        let mut source = FakeSource::new(vec![page(
            vec![
                sdk_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0])),
                sdk_event("$b:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[1])),
                sdk_event("$c:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[2])),
            ],
            None,
        )]);
        let report = run(
            &input,
            &room,
            &root_event,
            &mut source,
            LiveSeam::Subscribed(live),
            fast(),
        )
        .await;
        assert_eq!(report.coverage, Coverage::Complete);
        assert_eq!(report.rejected, 1);
        assert_eq!(report.applied, 4);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.sink.text()).flatten(),
            Some("abc".to_owned())
        );
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(true)
        );
    }

    #[tokio::test]
    async fn document_history_failed_subscription_is_unavailable() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a"]);
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            23,
            RealSink::default(),
        );
        let mut source = FakeSource::new(vec![page(
            vec![sdk_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0]))],
            None,
        )]);
        let report = run(&input, &room, &root_event, &mut source, LiveSeam::Failed, fast()).await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::Unavailable));
        assert_eq!(
            input.with_scope(|scope| scope.reducer.root_state(ROOT_ID)),
            Some(Some(RootState::HistoryIncomplete))
        );
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(false)
        );
    }

    #[tokio::test]
    async fn document_history_live_utd_during_drain_is_incomplete() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, _creator, _init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let live = subscribe_live(&room).await.expect("cache subscription");
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            24,
            RealSink::default(),
        );
        assert_eq!(
            input.admit(&room, SdkSource::Live, &root_event),
            Delivery::Accepted(Accepted::Root)
        );
        let mut report = Report::default();
        let mut stop = None;
        process_update(
            &input,
            &room,
            &live.cache,
            TimelineVectorDiffs {
                diffs: vec![VectorDiff::Append {
                    values: vec![utd_event("$utd-live:localhost")].into(),
                }],
                origin: EventsOrigin::Cache,
            },
            &mut report,
            &mut stop,
        )
        .await;
        assert_eq!(stop, Some(Stop::DecryptionFailure));
        assert_eq!(report.undecryptable, 1);
        let settled = settle_report(
            &input,
            Coverage::Incomplete(Stop::DecryptionFailure),
            &mut report,
        );
        assert_eq!(settled.coverage, Coverage::Incomplete(Stop::DecryptionFailure));
        assert_eq!(
            input.with_scope(|scope| scope.reducer.root_state(ROOT_ID)),
            Some(Some(RootState::HistoryIncomplete))
        );
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(false)
        );
    }

    #[tokio::test]
    async fn document_history_live_tail_is_applied_once_after_drain() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a", "b", "c", "d"]);
        let live = subscribe_live(&room).await.expect("cache subscription");
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            25,
            RealSink::default(),
        );
        let mut source = SaveOnFetchSource {
            client: room.client().clone(),
            room_id: room.room_id().to_owned(),
            event: sdk_event(
                "$d:localhost",
                CHANGE,
                BOB,
                &change_content(BOB_NONCE, ROOT_ID, &changes[3]),
            ),
            pages: vec![page(
                vec![
                    sdk_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0])),
                    sdk_event("$b:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[1])),
                    sdk_event("$c:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[2])),
                ],
                None,
            )]
            .into(),
            saved: false,
        };
        let report = run(
            &input,
            &room,
            &root_event,
            &mut source,
            LiveSeam::Subscribed(live),
            fast(),
        )
        .await;
        assert_eq!(report.coverage, Coverage::Complete);
        assert_eq!(report.live_applied, 1);
        assert_eq!(report.applied, 5);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.sink.text()).flatten(),
            Some("abcd".to_owned())
        );
        assert_eq!(input.with_scope(|scope| scope.reducer.sink.applies), Some(4));
    }

    #[tokio::test]
    async fn document_history_run_live_utd_during_drain_is_incomplete() {
        use matrix_sdk::ruma::device_id;
        use matrix_sdk_base::crypto::{olm::EncryptionSettings, OlmMachine};

        let (_server, room_id, room) = plain_room().await;
        room.client()
            .encryption()
            .wait_for_e2ee_initialization_tasks()
            .await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a", "b"]);
        let sender =
            OlmMachine::new(&UserId::parse(BOB).unwrap(), device_id!("BOBDEV")).await;
        sender
            .share_room_key(&room_id, std::iter::empty(), EncryptionSettings::default())
            .await
            .unwrap();
        let change_raw = Raw::from_json_string(
            change_content(BOB_NONCE, ROOT_ID, &changes[1]).to_string(),
        )
        .unwrap();
        let encrypted = sender
            .encrypt_room_event_raw(&room_id, CHANGE, &change_raw)
            .await
            .unwrap();
        let encrypted_event = TimelineEvent::from_plaintext(
            Raw::from_json(
                serde_json::value::to_raw_value(&json!({
                    "event_id": "$utd-live:localhost",
                    "type": "m.room.encrypted",
                    "sender": BOB,
                    "room_id": ROOM,
                    "origin_server_ts": 1,
                    "content": serde_json::from_str::<Value>(encrypted.content.json().get()).unwrap(),
                }))
                .unwrap(),
            ),
        );
        let live = subscribe_live(&room).await.expect("cache subscription");
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            35,
            RealSink::default(),
        );
        let mut source = SaveOnFetchSource {
            client: room.client().clone(),
            room_id: room.room_id().to_owned(),
            event: encrypted_event,
            pages: vec![page(
                vec![sdk_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0]))],
                None,
            )]
            .into(),
            saved: false,
        };
        let report = run(
            &input,
            &room,
            &root_event,
            &mut source,
            LiveSeam::Subscribed(live),
            fast(),
        )
        .await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::DecryptionFailure));
        assert_eq!(report.undecryptable, 1);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.root_state(ROOT_ID)),
            Some(Some(RootState::HistoryIncomplete))
        );
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(false)
        );
    }

    #[tokio::test]
    async fn document_history_timeout_is_incomplete() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, _creator, _init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            26,
            FakeSink::default(),
        );
        let mut source = DelaySource;
        let report = run(
            &input,
            &room,
            &root_event,
            &mut source,
            empty_live(),
            Limits { page_timeout: Duration::from_millis(5), ..fast() },
        )
        .await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::Timeout));
        assert_eq!(report.pages, 0);
    }

    #[tokio::test]
    async fn document_history_page_cap_is_incomplete() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, _creator, _init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            27,
            FakeSink::default(),
        );
        let mut source = FakeSource::new(vec![
            page(vec![], Some("t1")),
            page(vec![], Some("t2")),
            page(vec![], Some("t3")),
        ]);
        let report = run(
            &input,
            &room,
            &root_event,
            &mut source,
            empty_live(),
            Limits { max_pages: 2, ..fast() },
        )
        .await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::Cap));
        assert_eq!(report.pages, 2);
        assert_eq!(source.calls, 2);
    }

    #[tokio::test]
    async fn document_history_event_cap_is_incomplete() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a", "b", "c"]);
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            28,
            FakeSink::default(),
        );
        let mut source = FakeSource::new(vec![page(
            vec![
                sdk_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0])),
                sdk_event("$b:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[1])),
                sdk_event("$c:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[2])),
            ],
            None,
        )]);
        let report = run(
            &input,
            &room,
            &root_event,
            &mut source,
            empty_live(),
            Limits { max_events: 2, ..fast() },
        )
        .await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::Cap));
        assert_eq!(report.fetched, 3);
        assert_eq!(input.with_scope(|scope| scope.reducer.sink.applies), Some(0));
    }

    #[tokio::test]
    async fn document_history_live_lag_is_incomplete() {
        let (_server, _room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a"]);
        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            29,
            RealSink::default(),
        );
        let mut source = FakeSource::new(vec![page(
            vec![sdk_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0]))],
            None,
        )]);
        let report = run(&input, &room, &root_event, &mut source, LiveSeam::Lagged, fast()).await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::LiveLag));
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(false)
        );
    }

    #[tokio::test]
    async fn document_history_watch_room_catch_up_applies_once_after_settle() {
        let (server, room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a", "b", "c"]);
        server
            .mock_room_event()
            .room(room_id.clone())
            .match_event_id()
            .ok(root_event)
            .mount()
            .await;
        let root_id = EventId::parse(ROOT_ID).unwrap();
        server
            .mock_room_relations()
            .match_target_event(root_id.clone())
            .match_subrequest(IncludeRelations::RelationsOfType(RelationType::Reference))
            .match_limit(50)
            .ok(
                RoomRelationsResponseTemplate::default()
                    .events(vec![
                        page_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0])),
                        page_event("$b:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[1])),
                        page_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0])),
                    ])
                    .next_batch("p2"),
            )
            .mock_once()
            .mount()
            .await;
        server
            .mock_room_relations()
            .match_target_event(root_id)
            .match_from("p2")
            .match_subrequest(IncludeRelations::RelationsOfType(RelationType::Reference))
            .match_limit(50)
            .ok(RoomRelationsResponseTemplate::default().events(vec![page_event(
                "$c:localhost",
                CHANGE,
                BOB,
                &change_content(BOB_NONCE, ROOT_ID, &changes[2]),
            )]))
            .mock_once()
            .mount()
            .await;

        let scopes = DocumentEvents::default();
        let input = scopes.activate(
            &room,
            EventId::parse(ROOT_ID).unwrap(),
            30,
            RealSink::default(),
        );
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(false)
        );
        let watch = tokio::spawn(input.clone().watch_room(room.clone()));
        tokio::time::timeout(Duration::from_secs(5), async {
            while input.with_scope(|scope| scope.reducer.sink.opens) != Some(1) {
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .expect("the watcher must fetch the root");
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(false)
        );

        let report = catch_up_with_limits(&input, &room, fast()).await;
        assert_eq!(report.coverage, Coverage::Complete);
        assert_eq!(report.pages, 2);
        assert_eq!(report.fetched, 4);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.sink.text()).flatten(),
            Some("abc".to_owned())
        );
        assert_eq!(input.with_scope(|scope| scope.reducer.sink.applies), Some(3));
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(true)
        );
        watch.abort();
    }

    #[tokio::test]
    async fn document_history_relations_pages_apply_each_change_once() {
        let (server, room_id, room) = plain_room().await;
        let (root_content, creator, init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        let changes = chained_changes(&init, &creator, &["a", "b", "c"]);
        server
            .mock_room_event()
            .room(room_id.clone())
            .match_event_id()
            .ok(root_event)
            .mount()
            .await;
        let root_id = EventId::parse(ROOT_ID).unwrap();
        server
            .mock_room_relations()
            .match_target_event(root_id.clone())
            .match_subrequest(IncludeRelations::RelationsOfType(RelationType::Reference))
            .match_limit(50)
            .ok(
                RoomRelationsResponseTemplate::default()
                    .events(vec![
                        page_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0])),
                        page_event("$b:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[1])),
                        page_event("$a:localhost", CHANGE, BOB, &change_content(BOB_NONCE, ROOT_ID, &changes[0])),
                    ])
                    .next_batch("p2"),
            )
            .mock_once()
            .mount()
            .await;
        server
            .mock_room_relations()
            .match_target_event(root_id)
            .match_from("p2")
            .match_subrequest(IncludeRelations::RelationsOfType(RelationType::Reference))
            .match_limit(50)
            .ok(RoomRelationsResponseTemplate::default().events(vec![page_event(
                "$c:localhost",
                CHANGE,
                BOB,
                &change_content(BOB_NONCE, ROOT_ID, &changes[2]),
            )]))
            .mock_once()
            .mount()
            .await;

        let scopes = DocumentEvents::default();
        let input = scopes.activate(&room, EventId::parse(ROOT_ID).unwrap(), 8, RealSink::default());
        let report = catch_up_with_limits(&input, &room, fast()).await;
        assert_eq!(report.coverage, Coverage::Complete);
        assert_eq!(report.pages, 2);
        assert_eq!(report.fetched, 4);
        assert_eq!(report.applied, 4);
        assert_eq!(report.conflicted, 0);
        assert_eq!(
            input.with_scope(|scope| scope.reducer.sink.text()).flatten(),
            Some("abc".to_owned())
        );
        assert_eq!(
            input.with_scope(|scope| scope.reducer.sink.applies),
            Some(3)
        );
    }

    #[tokio::test]
    async fn document_history_unsupported_relations_is_read_only() {
        let (server, room_id, room) = plain_room().await;
        let (root_content, _creator, _init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        server
            .mock_room_event()
            .room(room_id)
            .match_event_id()
            .ok(root_event)
            .mock_once()
            .mount()
            .await;
        room.client().event_cache().subscribe().unwrap();
        let root_id = EventId::parse(ROOT_ID).unwrap();
        room.load_or_fetch_event(&root_id, None).await.unwrap();
        server
            .mock_room_relations()
            .error_unrecognized()
            .mock_once()
            .mount()
            .await;
        let scopes = DocumentEvents::default();
        let input = scopes.activate(&room, EventId::parse(ROOT_ID).unwrap(), 9, FakeSink::default());
        let report = catch_up_with_limits(&input, &room, fast()).await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::Unsupported));
        assert_eq!(
            input.with_scope(|scope| scope.reducer.root_state(ROOT_ID)),
            Some(Some(super::super::RootState::HistoryIncomplete))
        );
        assert_eq!(input.with_scope(|scope| scope.reducer.sink.invalidations), Some(1));
        assert!(!input.with_scope(|scope| scope.reducer.editable(ROOT_ID)).unwrap_or(true));
    }

    #[tokio::test]
    async fn document_history_relations_server_error_is_unavailable() {
        let (server, room_id, room) = plain_room().await;
        let (root_content, _creator, _init) = root_payload();
        let root_event = sdk_event(ROOT_ID, DOCUMENT, ALICE, &root_content);
        server
            .mock_room_event()
            .room(room_id)
            .match_event_id()
            .ok(root_event)
            .mock_once()
            .mount()
            .await;
        room.client().event_cache().subscribe().unwrap();
        let root_id = EventId::parse(ROOT_ID).unwrap();
        room.load_or_fetch_event(&root_id, None).await.unwrap();
        server.mock_room_relations().error500().mount().await;
        let scopes = DocumentEvents::default();
        let input = scopes.activate(&room, EventId::parse(ROOT_ID).unwrap(), 31, FakeSink::default());
        let report = catch_up_with_limits(&input, &room, fast()).await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::Unavailable));
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(false)
        );
    }

    #[tokio::test]
    async fn document_history_root_server_error_is_unavailable() {
        let (server, _room_id, room) = plain_room().await;
        server.mock_room_event().error500().mount().await;
        let scopes = DocumentEvents::default();
        let input = scopes.activate(&room, EventId::parse(ROOT_ID).unwrap(), 32, FakeSink::default());
        let report = catch_up_with_limits(&input, &room, fast()).await;
        assert_eq!(report.coverage, Coverage::Incomplete(Stop::Unavailable));
        assert_eq!(
            input.with_scope(|scope| scope.reducer.editable(ROOT_ID)),
            Some(false)
        );
    }
}
