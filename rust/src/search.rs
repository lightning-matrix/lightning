
use std::sync::Arc;

use matrix_sdk::{
    config::RequestConfig,
    ruma::{
        api::client::search::search_events::{
            self,
            v3::{Categories, Criteria, EventContext, OrderBy, SearchKeys},
        },
        uint, RoomId,
    },
};
use serde::Deserialize;
use serde_json::json;

use crate::rooms::{classify_room_error, require_client};
use crate::opoutcome;
use crate::{enqueue_terminal_routed, RustClient};

const SEARCH_PAGE_CAP: u64 = 30;

const SEARCH_REQUEST_TIMEOUT: std::time::Duration = std::time::Duration::from_secs(20);

#[derive(Default, Deserialize)]
#[serde(rename_all = "camelCase")]
struct SearchFilters {
    #[serde(default)]
    from_user_ids: Vec<String>,
}

pub(crate) fn search_messages(
    bridge: &RustClient,
    term: String,
    room_id: String,
    next_batch: String,
    filters_json: String,
    limit: u64,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let term = term.trim().to_owned();
    if term.is_empty() {
        return Err("empty search term".to_owned());
    }
    let room_filter = if room_id.trim().is_empty() {
        None
    } else {
        Some(
            RoomId::parse(room_id.trim())
                .map_err(|_| "invalid room id".to_owned())?
                .to_owned(),
        )
    };
    let filters: SearchFilters = serde_json::from_str(&filters_json)
        .map_err(|_| "invalid search filters".to_owned())?;
    // Sender ids are filtered server-side; cap the list and reject malformed
    // ids rather than silently broadening the query.
    if filters.from_user_ids.len() > 50 {
        return Err("too many search senders".to_owned());
    }
    let sender_filter = filters
        .from_user_ids
        .iter()
        .map(|value| {
            value
                .parse::<matrix_sdk::ruma::OwnedUserId>()
                .map_err(|_| "invalid search sender".to_owned())
        })
        .collect::<Result<Vec<_>, _>>()?;
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    if !bridge.spawn_correlated_action(
        "search_messages", opoutcome::Family::Search, op_id, async move {
        let mut criteria = Criteria::new(term);
        criteria.keys = Some(vec![SearchKeys::ContentBody]);
        criteria.order_by = Some(OrderBy::Recent);
        let mut context = EventContext::new();
        context.before_limit = uint!(0);
        context.after_limit = uint!(0);
        context.include_profile = true;
        criteria.event_context = context;
        criteria.filter.limit =
            Some(limit.clamp(1, SEARCH_PAGE_CAP).try_into().unwrap_or(uint!(20)));
        if let Some(room) = room_filter {
            criteria.filter.rooms = Some(vec![room]);
        }
        if !sender_filter.is_empty() {
            criteria.filter.senders = Some(sender_filter);
        }
        let mut categories = Categories::new();
        categories.room_events = Some(criteria);
        let mut request = search_events::v3::Request::new(categories);
        if !next_batch.trim().is_empty() {
            request.next_batch = Some(next_batch.trim().to_owned());
        }

        let result = client
            .send(request)
            .with_request_config(
                RequestConfig::new()
                    .disable_retry()
                    .timeout(SEARCH_REQUEST_TIMEOUT),
            )
            .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        match result {
            Ok(response) => {
                let room_events = response.search_categories.room_events;
                let mut results = Vec::new();
                for hit in &room_events.results {
                    let Some(raw) = hit.result.as_ref() else { continue };
                    let Ok(value) =
                        serde_json::from_str::<serde_json::Value>(raw.json().get())
                    else {
                        continue;
                    };
                    let event_id = value
                        .get("event_id")
                        .and_then(|v| v.as_str())
                        .unwrap_or_default();
                    let room = value
                        .get("room_id")
                        .and_then(|v| v.as_str())
                        .unwrap_or_default();
                    let sender = value
                        .get("sender")
                        .and_then(|v| v.as_str())
                        .unwrap_or_default();
                    let body = crate::timeline::strip_reply_fallback(
                        value
                            .pointer("/content/body")
                            .and_then(|v| v.as_str())
                            .unwrap_or_default(),
                    );
                    let msgtype = value
                        .pointer("/content/msgtype")
                        .and_then(|v| v.as_str())
                        .unwrap_or_default();
                    let relates = value.pointer("/content/m.relates_to");
                    let rel_type = relates
                        .and_then(|r| r.get("rel_type"))
                        .and_then(|v| v.as_str())
                        .unwrap_or_default();
                    let reply_to_event_id = relates
                        .and_then(|r| r.get("m.in_reply_to"))
                        .and_then(|r| r.get("event_id"))
                        .and_then(|v| v.as_str())
                        .unwrap_or_default();
                    let edit_id = if rel_type == "m.replace" { event_id } else { "" };
                    let edit_target_event_id = if rel_type == "m.replace" {
                        relates
                            .and_then(|r| r.get("event_id"))
                            .and_then(|v| v.as_str())
                            .unwrap_or_default()
                    } else {
                        ""
                    };
                    let event_type = value
                        .get("type")
                        .and_then(|v| v.as_str())
                        .unwrap_or_default();
                    let mention_user_ids = value
                        .pointer("/content/m.mentions/user_ids")
                        .and_then(|v| v.as_array())
                        .map(|values| {
                            values
                                .iter()
                                .filter_map(|v| v.as_str())
                                .map(str::to_owned)
                                .collect::<Vec<_>>()
                        })
                        .unwrap_or_default();
                    let formatted_body = value
                        .pointer("/content/formatted_body")
                        .and_then(|v| v.as_str())
                        .unwrap_or_default();
                    let has_link = body
                        .split_whitespace()
                        .any(|word| {
                            word.starts_with("https://")
                                || word.starts_with("http://")
                        })
                        || formatted_body.contains("href=\"https://")
                        || formatted_body.contains("href=\"http://");
                    if event_id.is_empty() || room.is_empty() || body.is_empty() {
                        continue;
                    }
                    let ts = value
                        .get("origin_server_ts")
                        .and_then(|v| v.as_u64())
                        .unwrap_or(0);
                    let (display_name, avatar_url) = sender
                        .parse::<matrix_sdk::ruma::OwnedUserId>()
                        .ok()
                        .and_then(|uid| hit.context.profile_info.get(&uid))
                        .map(|profile| {
                            (
                                profile.displayname.clone().unwrap_or_default(),
                                profile
                                    .avatar_url
                                    .as_ref()
                                    .map(ToString::to_string)
                                    .unwrap_or_default(),
                            )
                        })
                        .unwrap_or_default();
                    results.push(json!({
                        "room_id": room,
                        "event_id": event_id,
                        "sender": sender,
                        "sender_display_name": display_name,
                        "sender_avatar_url": avatar_url,
                        "timestamp_ms": ts,
                        "msgtype": msgtype,
                        "is_sticker": event_type == "m.sticker",
                        "mention_user_ids": mention_user_ids,
                        "has_link": has_link,
                        "body": body,
                        "reply_to_event_id": reply_to_event_id,
                        "edit_id": edit_id,
                        "edit_target_event_id": edit_target_event_id,
                    }));
                }
                enqueue_terminal_routed(&terminal, None, None, json!({
                    "type": "message_search_result",
                    "op_id": op_id,
                    "lifecycle": lifecycle,
                    "ok": true,
                    "results": results,
                    "next_batch": room_events.next_batch.clone().unwrap_or_default(),
                    "count": room_events.count.map(u64::from).unwrap_or(0),
                }));
            }
            Err(err) => {
                enqueue_terminal_routed(&terminal, None, None, json!({
                    "type": "message_search_result",
                    "op_id": op_id,
                    "lifecycle": lifecycle,
                    "ok": false,
                    "category": classify_room_error(&err.to_string()),
                    "results": [],
                }));
            }
        }
    }) {
        return Err("the operation queue is busy".to_owned());
    }
    Ok(())
}

/// A control request is not the job it acts on: the job keeps its own id
/// across pause/resume, and each control settles its own id exactly once.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ControlAction {
    Start,
    Pause,
    Cancel,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ControlResult {
    Started,
    Resumed,
    AlreadyRunning,
    NothingToDo,
    Paused,
    Cancelled,
    Completed,
    Idle,
    Indeterminate,
}

impl ControlAction {
    pub(crate) fn label(self) -> &'static str {
        match self {
            ControlAction::Start => "start",
            ControlAction::Pause => "pause",
            ControlAction::Cancel => "cancel",
        }
    }
}

impl ControlResult {
    pub(crate) fn label(self) -> &'static str {
        match self {
            ControlResult::Started => "started",
            ControlResult::Resumed => "resumed",
            ControlResult::AlreadyRunning => "already_running",
            ControlResult::NothingToDo => "nothing_to_do",
            ControlResult::Paused => "paused",
            ControlResult::Cancelled => "cancelled",
            ControlResult::Completed => "completed",
            ControlResult::Idle => "idle",
            ControlResult::Indeterminate => "indeterminate",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum StartPlan {
    /// No job owns this bridge: a new job takes this request's numeric id.
    Fresh,
    /// A paused job continues; the request is only a control.
    Resume(u64),
    /// A running job keeps its identity; this resume is a no-op control.
    AlreadyRunning(u64),
    /// A user start while the job runs is refused before any side effect.
    Refused(&'static str),
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum JobPhase {
    Running,
    Paused,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum JobEnding {
    Finished,
    Paused,
    Cancelled,
    Stopped,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ExitDisposition {
    Succeeded,
    Cancelled,
    Detached,
}

pub(crate) struct JobExit {
    pub(crate) guard: crate::opoutcome::CompletionGuard,
    pub(crate) disposition: ExitDisposition,
    pub(crate) cancel_suspended: bool,
}

pub(crate) struct SettledControl {
    pub(crate) op_id: u64,
    pub(crate) lifecycle: u64,
    pub(crate) action: ControlAction,
    pub(crate) result: ControlResult,
    pub(crate) job_op_id: u64,
    pub(crate) guard: crate::opoutcome::CompletionGuard,
}

struct Job {
    op_id: u64,
    lifecycle: u64,
    phase: JobPhase,
    guard: crate::opoutcome::CompletionGuard,
}

struct PendingControl {
    op_id: u64,
    lifecycle: u64,
    action: ControlAction,
    guard: crate::opoutcome::CompletionGuard,
}

#[derive(Default)]
pub(crate) struct Settlements {
    pub(crate) exits: Vec<JobExit>,
    pub(crate) controls: Vec<SettledControl>,
    pub(crate) detached: Vec<crate::opoutcome::CompletionGuard>,
}

impl Settlements {
    fn control(&mut self, control: PendingControl, result: ControlResult, job_op_id: u64) {
        self.controls.push(SettledControl {
            op_id: control.op_id,
            lifecycle: control.lifecycle,
            action: control.action,
            result,
            job_op_id,
            guard: control.guard,
        });
    }
}

/// One index-all job per bridge and the control requests around it.
#[derive(Default)]
pub(crate) struct IndexJobs {
    job: Option<Job>,
    controls: Vec<PendingControl>,
    walks: std::collections::HashSet<u64>,
    walk_cancels: std::collections::HashSet<u64>,
}

pub(crate) struct IndexWalk {
    jobs: Arc<std::sync::Mutex<IndexJobs>>,
    op_id: Option<u64>,
}

impl IndexWalk {
    pub(crate) fn new(jobs: Arc<std::sync::Mutex<IndexJobs>>, op_id: u64) -> Self {
        let registered = jobs.lock().map(|mut jobs| jobs.start_walk(op_id)).unwrap_or(false);
        Self { jobs, op_id: registered.then_some(op_id) }
    }

    pub(crate) fn finish(&mut self) -> bool {
        let Some(op_id) = self.op_id.take() else { return false };
        self.jobs.lock().map(|mut jobs| jobs.finish_walk(op_id)).unwrap_or(false)
    }
}

impl Drop for IndexWalk {
    fn drop(&mut self) {
        let _ = self.finish();
    }
}

impl IndexJobs {
    pub(crate) fn new() -> Self {
        Self::default()
    }

    pub(crate) fn current_job(&self) -> Option<u64> {
        self.job.as_ref().map(|job| job.op_id)
    }

    pub(crate) fn belongs_to_lifecycle(&self, lifecycle: u64) -> bool {
        self.job.as_ref().is_none_or(|job| job.lifecycle == lifecycle)
    }

    pub(crate) fn plan_start(&self, resume: bool) -> StartPlan {
        match &self.job {
            Some(job) if job.phase == JobPhase::Running => {
                if resume {
                    StartPlan::AlreadyRunning(job.op_id)
                } else {
                    StartPlan::Refused("the local index is already being built")
                }
            }
            Some(job) => StartPlan::Resume(job.op_id),
            None => StartPlan::Fresh,
        }
    }

    pub(crate) fn start_job(
        &mut self,
        op_id: u64,
        lifecycle: u64,
        guard: crate::opoutcome::CompletionGuard,
    ) {
        self.job = Some(Job {
            op_id,
            lifecycle,
            phase: JobPhase::Running,
            guard,
        });
    }

    pub(crate) fn resume_job(&mut self, op_id: u64, lifecycle: u64) -> bool {
        let Some(job) = self.job.as_mut() else {
            return false;
        };
        if job.op_id != op_id || job.lifecycle != lifecycle {
            return false;
        }
        job.phase = JobPhase::Running;
        true
    }

    pub(crate) fn accepts_progress(&self, op_id: u64, lifecycle: u64) -> bool {
        self.job
            .as_ref()
            .is_some_and(|job| job.op_id == op_id && job.lifecycle == lifecycle)
    }

    pub(crate) fn start_walk(&mut self, op_id: u64) -> bool {
        self.walks.insert(op_id)
    }

    /// Cancelling an old walk id is a no-op: only the current one can be
    /// stopped, so a late control cannot touch a newer walk.
    pub(crate) fn request_walk_cancel(&mut self, op_id: u64) -> bool {
        if !self.walks.contains(&op_id) {
            return false;
        }
        self.walk_cancels.insert(op_id);
        true
    }

    pub(crate) fn finish_walk(&mut self, op_id: u64) -> bool {
        self.walks.remove(&op_id);
        self.walk_cancels.remove(&op_id)
    }

    pub(crate) fn queue_pause(
        &mut self,
        op_id: u64,
        lifecycle: u64,
        guard: crate::opoutcome::CompletionGuard,
        immediate: ControlResult,
    ) -> Option<SettledControl> {
        let running_job = self
            .job
            .as_ref()
            .is_some_and(|job| job.phase == JobPhase::Running);
        if running_job {
            self.controls.push(PendingControl {
                op_id,
                lifecycle,
                action: ControlAction::Pause,
                guard,
            });
            return None;
        }
        let (result, job_op_id) = match self.job.as_ref() {
            Some(job) if job.phase == JobPhase::Paused => {
                (ControlResult::Paused, job.op_id)
            }
            Some(job) => (immediate, job.op_id),
            None => (immediate, 0),
        };
        Some(SettledControl {
            op_id,
            lifecycle,
            action: ControlAction::Pause,
            result,
            job_op_id,
            guard,
        })
    }

    pub(crate) fn queue_cancel(
        &mut self,
        op_id: u64,
        lifecycle: u64,
        guard: crate::opoutcome::CompletionGuard,
        immediate: ControlResult,
    ) -> (Option<JobExit>, Option<SettledControl>) {
        let running_job = self
            .job
            .as_ref()
            .is_some_and(|job| job.phase == JobPhase::Running);
        if running_job {
            self.controls.push(PendingControl {
                op_id,
                lifecycle,
                action: ControlAction::Cancel,
                guard,
            });
            return (None, None);
        }
        if let Some(job) = self.job.take() {
            return (
                Some(JobExit {
                    guard: job.guard,
                    disposition: ExitDisposition::Cancelled,
                    cancel_suspended: true,
                }),
                Some(SettledControl {
                    op_id,
                    lifecycle,
                    action: ControlAction::Cancel,
                    result: ControlResult::Cancelled,
                    job_op_id: job.op_id,
                    guard,
                }),
            );
        }
        (
            None,
            Some(SettledControl {
                op_id,
                lifecycle,
                action: ControlAction::Cancel,
                result: immediate,
                job_op_id: 0,
                guard,
            }),
        )
    }

    pub(crate) fn job_ended(
        &mut self,
        op_id: u64,
        lifecycle: u64,
        ending: JobEnding,
    ) -> Option<Settlements> {
        let mine = self
            .job
            .as_ref()
            .is_some_and(|job| job.op_id == op_id && job.lifecycle == lifecycle);
        if !mine {
            return None;
        }
        let job = self.job.take().expect("job was present");
        let result = match ending {
            JobEnding::Finished => ControlResult::Completed,
            JobEnding::Cancelled => ControlResult::Cancelled,
            JobEnding::Paused => ControlResult::Paused,
            JobEnding::Stopped => ControlResult::Cancelled,
        };
        let (mine, rest): (Vec<_>, Vec<_>) = std::mem::take(&mut self.controls)
            .into_iter()
            .partition(|control| control.lifecycle == lifecycle);
        self.controls = rest;
        let cancel_suspended = ending == JobEnding::Paused
            && mine.iter().any(|control| control.action == ControlAction::Cancel);
        let mut settlements = Settlements::default();
        if ending == JobEnding::Paused && !cancel_suspended {
            let mut job = job;
            job.phase = JobPhase::Paused;
            self.job = Some(job);
        } else {
            settlements.exits.push(JobExit {
                guard: job.guard,
                disposition: match ending {
                    JobEnding::Finished => ExitDisposition::Succeeded,
                    JobEnding::Cancelled | JobEnding::Paused => ExitDisposition::Cancelled,
                    JobEnding::Stopped => ExitDisposition::Detached,
                },
                cancel_suspended,
            });
        }
        if ending == JobEnding::Stopped {
            settlements
                .detached
                .extend(mine.into_iter().map(|control| control.guard));
        } else {
            for control in mine {
                let result = if cancel_suspended && control.action == ControlAction::Cancel {
                    ControlResult::Cancelled
                } else {
                    result
                };
                settlements.control(control, result, op_id);
            }
        }
        Some(settlements)
    }

    /// A worker panic leaves each queued control's effect indeterminate.
    pub(crate) fn abandon(
        &mut self,
        op_id: u64,
        lifecycle: u64,
    ) -> (Option<crate::opoutcome::CompletionGuard>, Vec<SettledControl>) {
        let mine = self
            .job
            .as_ref()
            .is_some_and(|job| job.op_id == op_id && job.lifecycle == lifecycle);
        if !mine {
            return (None, Vec::new());
        }
        let job = self.job.take();
        let (mine, rest): (Vec<_>, Vec<_>) = std::mem::take(&mut self.controls)
            .into_iter()
            .partition(|control| control.lifecycle == lifecycle);
        self.controls = rest;
        let mut settlements = Settlements::default();
        for control in mine {
            settlements.control(control, ControlResult::Indeterminate, op_id);
        }
        (job.map(|job| job.guard), settlements.controls)
    }

    /// Clear index supersedes the job: no control may later claim its result.
    pub(crate) fn invalidate(&mut self) -> Settlements {
        let mut settlements = Settlements::default();
        if let Some(job) = self.job.take() {
            settlements.exits.push(JobExit {
                guard: job.guard,
                disposition: ExitDisposition::Detached,
                cancel_suspended: false,
            });
        }
        let pending = std::mem::take(&mut self.controls);
        for control in pending {
            settlements.control(control, ControlResult::Indeterminate, 0);
        }
        settlements
    }

    /// The session is ending: settle nothing outward, claim nothing.
    pub(crate) fn retire(&mut self) -> Vec<crate::opoutcome::CompletionGuard> {
        let mut guards = Vec::new();
        if let Some(job) = self.job.take() {
            guards.push(job.guard);
        }
        for control in std::mem::take(&mut self.controls) {
            guards.push(control.guard);
        }
        guards
    }
}

#[cfg(test)]
mod index_job_tests {
    use super::*;
    use crate::opoutcome::{Admission, CompletionGuard, Family, Ledger, OperationKey};

    fn guard(ledger: &Ledger, op_id: u64) -> CompletionGuard {
        match ledger.admit(OperationKey::new(1, 1, op_id), Family::Search) {
            Admission::Accepted(guard) => guard,
            Admission::Refused(refusal) => panic!("refused: {refusal:?}"),
        }
    }

    fn start(jobs: &mut IndexJobs, ledger: &Ledger, op_id: u64) {
        assert_eq!(jobs.plan_start(false), StartPlan::Fresh);
        let job = ledger.admit(OperationKey::index_job(1, 1, op_id), Family::Search)
            .accepted().expect("job admission");
        jobs.start_job(op_id, 1, job);
    }

    #[test]
    fn a_running_job_keeps_its_identity_and_refuses_a_new_user_start() {
        let ledger = Ledger::new(16);
        let mut jobs = IndexJobs::new();
        start(&mut jobs, &ledger, 10);
        assert_eq!(jobs.current_job(), Some(10));
        assert_eq!(
            jobs.plan_start(false),
            StartPlan::Refused("the local index is already being built")
        );
        assert_eq!(jobs.plan_start(true), StartPlan::AlreadyRunning(10));
        assert_eq!(jobs.current_job(), Some(10));
        assert!(jobs.accepts_progress(10, 1));
        assert!(!jobs.accepts_progress(11, 1));
        assert_eq!(ledger.reserved(), 1, "a refusal makes no reservation");
    }

    #[test]
    fn pause_and_resume_keep_the_job_id_and_settle_each_control_once() {
        let ledger = Ledger::new(16);
        let mut jobs = IndexJobs::new();
        start(&mut jobs, &ledger, 20);
        assert!(jobs
            .queue_pause(21, 1, guard(&ledger, 21), ControlResult::Idle)
            .is_none());
        assert_eq!(ledger.reserved(), 2);

        let settlements = jobs.job_ended(20, 1, JobEnding::Paused).expect("job");
        assert_eq!(settlements.controls.len(), 1);
        let paused = settlements.controls.into_iter().next().expect("pause");
        assert_eq!(paused.op_id, 21);
        assert_eq!(paused.result, ControlResult::Paused);
        assert_eq!(paused.job_op_id, 20);
        assert_eq!(jobs.current_job(), Some(20), "a pause keeps the identity");
        assert!(jobs.accepts_progress(20, 1));
        assert_eq!(jobs.plan_start(false), StartPlan::Resume(20));

        assert!(jobs.resume_job(20, 1));
        assert_eq!(jobs.plan_start(true), StartPlan::AlreadyRunning(20));
        let settlements = jobs.job_ended(20, 1, JobEnding::Finished).expect("job");
        assert_eq!(settlements.controls.len(), 0);
        assert_eq!(jobs.current_job(), None);
    }

    #[test]
    fn a_pause_control_does_not_settle_while_the_job_still_runs() {
        let ledger = Ledger::new(16);
        let mut jobs = IndexJobs::new();
        start(&mut jobs, &ledger, 30);
        let settled = jobs.queue_pause(31, 1, guard(&ledger, 31), ControlResult::Idle);
        assert!(settled.is_none(), "a queued control has no outcome yet");
        assert_eq!(jobs.current_job(), Some(30));
        assert_eq!(ledger.reserved(), 2);
    }

    #[test]
    fn cancel_completion_race_reports_the_actual_result() {
        let ledger = Ledger::new(16);
        let mut jobs = IndexJobs::new();
        start(&mut jobs, &ledger, 40);
        let (exit, control) =
            jobs.queue_cancel(41, 1, guard(&ledger, 41), ControlResult::Idle);
        assert!(exit.is_none() && control.is_none(), "queued while running");

        let settlements = jobs.job_ended(40, 1, JobEnding::Finished).expect("job");
        assert_eq!(settlements.exits.len(), 1);
        assert_eq!(
            settlements.exits[0].disposition,
            ExitDisposition::Succeeded
        );
        assert_eq!(settlements.controls.len(), 1);
        assert_eq!(settlements.controls[0].result, ControlResult::Completed);
        assert_eq!(settlements.controls[0].job_op_id, 40);

        start(&mut jobs, &ledger, 42);
        let (exit, control) =
            jobs.queue_cancel(43, 1, guard(&ledger, 43), ControlResult::Idle);
        assert!(exit.is_none() && control.is_none());
        let settlements = jobs.job_ended(42, 1, JobEnding::Cancelled).expect("job");
        assert_eq!(
            settlements.exits[0].disposition,
            ExitDisposition::Cancelled
        );
        assert_eq!(settlements.controls[0].result, ControlResult::Cancelled);
    }

    #[test]
    fn a_cancel_on_a_paused_job_is_confirmed_before_it_settles() {
        let ledger = Ledger::new(16);
        let mut jobs = IndexJobs::new();
        start(&mut jobs, &ledger, 50);
        let paused = jobs.job_ended(50, 1, JobEnding::Paused).expect("job");
        assert_eq!(jobs.current_job(), Some(50));

        let (exit, control) =
            jobs.queue_cancel(51, 1, guard(&ledger, 51), ControlResult::Idle);
        let exit = exit.expect("the paused job is released");
        assert_eq!(exit.disposition, ExitDisposition::Cancelled);
        assert!(exit.cancel_suspended);
        let control = control.expect("control settles");
        assert_eq!(control.result, ControlResult::Cancelled);
        assert_eq!(control.job_op_id, 50);
        assert_eq!(jobs.current_job(), None);
        assert!(!jobs.accepts_progress(50, 1), "an old job cannot continue");
        assert!(paused.controls.is_empty());
    }

    #[test]
    fn a_cancel_pending_at_the_pause_ending_retires_the_suspended_job() {
        let ledger = Ledger::new(16);
        let mut jobs = IndexJobs::new();
        start(&mut jobs, &ledger, 55);
        assert!(jobs.queue_pause(56, 1, guard(&ledger, 56), ControlResult::Idle).is_none());
        for id in [57, 58] {
            let (exit, control) = jobs.queue_cancel(id, 1, guard(&ledger, id), ControlResult::Idle);
            assert!(exit.is_none() && control.is_none());
        }
        let settlements = jobs.job_ended(55, 1, JobEnding::Paused).expect("owner ending");
        assert_eq!(settlements.exits.len(), 1);
        let exit = settlements.exits.into_iter().next().expect("job exit");
        assert_eq!(exit.disposition, ExitDisposition::Cancelled);
        assert!(exit.cancel_suspended);
        assert_eq!(settlements.controls.iter().map(|control| (control.op_id, control.result, control.job_op_id))
            .collect::<Vec<_>>(), vec![(56, ControlResult::Paused, 55),
                (57, ControlResult::Cancelled, 55), (58, ControlResult::Cancelled, 55)]);
        assert!(jobs.current_job().is_none());
        assert_eq!(jobs.plan_start(false), StartPlan::Fresh);
        assert!(jobs.job_ended(55, 1, JobEnding::Paused).is_none());
        assert_eq!(exit.guard.finish_typed_as(crate::opoutcome::Terminal::Cancelled),
            crate::opoutcome::Settlement::Won);
        for control in settlements.controls {
            control.guard.finish_typed();
        }
        assert_eq!(ledger.reserved(), 0);
    }

    #[test]
    fn old_job_progress_cannot_complete_a_new_start_request() {
        let ledger = Ledger::new(16);
        let mut jobs = IndexJobs::new();
        start(&mut jobs, &ledger, 60);
        let old = jobs.job_ended(60, 1, JobEnding::Finished).expect("job");
        assert_eq!(old.exits.len(), 1);
        assert_eq!(jobs.current_job(), None);

        start(&mut jobs, &ledger, 61);
        assert!(!jobs.accepts_progress(60, 1), "old progress is stale");
        assert!(jobs.accepts_progress(61, 1));
        assert_eq!(jobs.plan_start(false), StartPlan::Refused(
            "the local index is already being built"
        ));
        let settlements = jobs.job_ended(60, 1, JobEnding::Cancelled);
        assert!(settlements.is_none(), "old job cannot settle the new identity");
        assert_eq!(jobs.current_job(), Some(61));
    }

    #[test]
    fn a_superseded_worker_panic_cannot_detach_the_new_jobs_controls() {
        let ledger = Ledger::new(16);
        let mut jobs = IndexJobs::new();
        start(&mut jobs, &ledger, 90);
        for exit in jobs.invalidate().exits {
            exit.guard.detach();
        }
        start(&mut jobs, &ledger, 91);
        assert!(jobs.queue_pause(92, 1, guard(&ledger, 92), ControlResult::Idle).is_none());
        assert!(jobs.queue_cancel(93, 1, guard(&ledger, 93), ControlResult::Idle).1.is_none());
        let (old_job, old_controls) = jobs.abandon(90, 1);
        assert!(old_job.is_none());
        assert!(old_controls.is_empty(), "the old worker stole new controls");
        assert_eq!(jobs.current_job(), Some(91));
        let settled = jobs.job_ended(91, 1, JobEnding::Finished).expect("new job");
        assert_eq!(settled.controls.len(), 2);
        assert_eq!(settled.controls[0].op_id, 92);
        assert_eq!(settled.controls[1].op_id, 93);
        assert!(settled.controls.iter().all(|control| {
            control.result == ControlResult::Completed && control.job_op_id == 91
        }));
    }

    #[test]
    fn invalidating_the_job_settles_queued_controls_without_claiming_a_stop() {
        let ledger = Ledger::new(16);
        let mut jobs = IndexJobs::new();
        start(&mut jobs, &ledger, 70);
        assert!(jobs
            .queue_cancel(71, 1, guard(&ledger, 71), ControlResult::Idle)
            .1
            .is_none());
        let settlements = jobs.invalidate();
        assert_eq!(settlements.exits.len(), 1);
        assert_eq!(settlements.exits[0].disposition, ExitDisposition::Detached);
        assert_eq!(settlements.controls.len(), 1);
        assert_eq!(
            settlements.controls[0].result,
            ControlResult::Indeterminate,
            "clearing the index is not a confirmed worker stop"
        );
        assert_eq!(jobs.current_job(), None);
    }

    #[test]
    fn dropped_and_panicked_walks_release_their_registration() {
        let jobs = Arc::new(std::sync::Mutex::new(IndexJobs::new()));
        let walk = IndexWalk::new(Arc::clone(&jobs), 110);
        let future = async move {
            let _walk = walk;
            std::future::pending::<()>().await;
        };
        drop(future);
        assert!(!jobs.lock().expect("jobs").request_walk_cancel(110));
        let panicked = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            let _walk = IndexWalk::new(Arc::clone(&jobs), 111);
            assert!(jobs.lock().expect("jobs").request_walk_cancel(111));
            panic!("walk panic");
        }));
        assert!(panicked.is_err());
        assert!(!jobs.lock().expect("jobs").request_walk_cancel(111));
        let mut walk = IndexWalk::new(Arc::clone(&jobs), 112);
        drop(IndexWalk::new(Arc::clone(&jobs), 112));
        assert!(jobs.lock().expect("jobs").request_walk_cancel(112));
        assert!(walk.finish());
        assert!(!walk.finish());
    }

    #[test]
    fn a_cancelled_walk_is_confirmed_only_for_the_active_id() {
        let mut jobs = IndexJobs::new();
        jobs.start_walk(100);
        assert!(!jobs.request_walk_cancel(99), "an old walk id cannot cancel");
        assert!(jobs.request_walk_cancel(100));
        assert!(jobs.finish_walk(100), "the worker confirmed the stop");
        assert!(!jobs.finish_walk(100), "a second confirmation is stale");
        assert!(!jobs.request_walk_cancel(100), "a finished walk stays stopped");

        jobs.start_walk(101);
        assert!(jobs.request_walk_cancel(101));
        assert!(jobs.finish_walk(101));
        assert!(!jobs.finish_walk(100), "an old walk cannot report a stop");
    }

    #[test]
    fn retiring_the_bridge_releases_every_guard_without_an_outcome() {
        let ledger = Ledger::new(16);
        let mut jobs = IndexJobs::new();
        start(&mut jobs, &ledger, 80);
        assert!(jobs
            .queue_pause(81, 1, guard(&ledger, 81), ControlResult::Idle)
            .is_none());
        let guards = jobs.retire();
        assert_eq!(guards.len(), 2);
        for guard in guards {
            assert!(guard.detach());
        }
        assert_eq!(ledger.reserved(), 0);
        assert_eq!(jobs.current_job(), None);
    }
}
