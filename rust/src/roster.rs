//! Work over a whole roster: withdrawing many invites, and the full member list.

use std::collections::{HashMap, HashSet};
use std::future::Future;
#[cfg(test)]
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::Duration;

use matrix_sdk::{
    config::RequestConfig,
    deserialized_responses::{RawSyncOrStrippedState, SyncOrStrippedState},
    ruma::{
        api::{
            client::{membership::kick_user, state::get_state_event_for_key},
            error::ErrorKind,
        },
        events::{room::member::RoomMemberEventContent, StateEventType, SyncStateEvent},
        EventId, OwnedEventId, OwnedUserId, UserId,
    },
    HttpError, RoomMemberships, RoomState,
};
use serde::Deserialize;
use serde_json::json;

use crate::rooms::{classify_room_error, joined_room, power_level_int, require_client};
use crate::{
    enqueue, enqueue_terminal_routed, enqueue_terminal_routed_checked, opoutcome, RustClient,
};

pub(crate) const WITHDRAW_CAP: usize = 2000;
const STEP_TIMEOUT: Duration = Duration::from_secs(30);
const MAX_ATTEMPTS: u32 = 8;
const DEFAULT_WAIT_MS: u64 = 2_000;
const MAX_WAIT_MS: u64 = 10 * 60 * 1000;
const MAX_NETWORK_FAILURES: usize = 3;

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum Check {
    Invited,
    AuthRejected,
    NotInvited,
    RateLimited(Option<u64>),
    Failed(&'static str),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum Kick {
    Done,
    TokenExpired,
    AuthRejected,
    Uncertain,
    RateLimited(Option<u64>),
    Failed(&'static str),
}

#[derive(Deserialize)]
pub(crate) struct Invite {
    user_id: OwnedUserId,
    event_id: OwnedEventId,
    /// The person asked to join instead of being invited.
    #[serde(skip)]
    knock: bool,
}

pub(crate) trait Invites: Sync {
    /// The person's membership now, as the server has it.
    fn check(&self, invite: &Invite) -> impl Future<Output = Check> + Send;
    fn kick(&self, user: &UserId) -> impl Future<Output = Kick> + Send;
    /// Waits, or returns early once `stopped()`.
    fn wait(&self, ms: u64) -> impl Future<Output = ()> + Send;
    fn stopped(&self) -> bool;
    fn progress(&self, done: usize, total: usize);
}

#[derive(Debug, Default, PartialEq, Eq)]
pub(crate) struct Outcome {
    pub withdrawn: Vec<OwnedUserId>,
    /// Joined, declined or were withdrawn by somebody else meanwhile.
    pub skipped: Vec<OwnedUserId>,
    pub failed: Vec<(OwnedUserId, &'static str)>,
    pub uncertain: Vec<OwnedUserId>,
    pub untried: Vec<OwnedUserId>,
    pub stopped: bool,
}

enum One {
    Withdrawn,
    AuthRejected,
    Skipped,
    Failed(&'static str),
    Uncertain,
    RateLimitTooLong,
    Stopped,
}

async fn withdraw_one<I: Invites>(invites: &I, invite: &Invite) -> One {
    let mut renewed = false;
    let mut attempt = 0;
    while attempt < MAX_ATTEMPTS {
        if invites.stopped() {
            return One::Stopped;
        }
        // Asked again after every wait: kicking somebody who joined meanwhile removes a member.
        let wait = match invites.check(invite).await {
            _ if invites.stopped() => return One::Stopped,
            Check::AuthRejected => return One::AuthRejected,
            Check::NotInvited => return One::Skipped,
            Check::Failed(category) => return One::Failed(category),
            Check::RateLimited(ms) => ms,
            Check::Invited => {
                if invites.stopped() {
                    return One::Stopped;
                }
                match invites.kick(&invite.user_id).await {
                    Kick::Done => return One::Withdrawn,
                    Kick::TokenExpired if !renewed => {
                        renewed = true;
                        continue;
                    }
                    Kick::TokenExpired | Kick::AuthRejected => return One::AuthRejected,
                    Kick::Uncertain => return One::Uncertain,
                    Kick::Failed(category) => return One::Failed(category),
                    Kick::RateLimited(ms) => ms,
                }
            }
        };
        attempt += 1;
        let ms = wait.unwrap_or(DEFAULT_WAIT_MS * u64::from(attempt));
        if ms > MAX_WAIT_MS {
            return One::RateLimitTooLong;
        }
        invites.wait(ms).await;
        if invites.stopped() {
            return One::Stopped;
        }
    }
    One::Failed("rate_limited")
}

pub(crate) async fn withdraw_all<I: Invites>(invites: &I, users: &[Invite]) -> Outcome {
    let mut out = Outcome::default();
    let mut network_failures = 0usize;
    for (index, invite) in users.iter().enumerate() {
        let user = &invite.user_id;
        match withdraw_one(invites, invite).await {
            One::Withdrawn => {
                network_failures = 0;
                out.withdrawn.push(user.clone());
            }
            One::Skipped => {
                network_failures = 0;
                out.skipped.push(user.clone());
            }
            One::AuthRejected => {
                out.stopped = true;
                break;
            }
            One::Uncertain => {
                network_failures += 1;
                out.uncertain.push(user.clone());
            }
            One::Failed(category) => {
                network_failures = if category == "network" { network_failures + 1 } else { 0 };
                out.failed.push((user.clone(), category));
            }
            One::RateLimitTooLong => {
                out.failed.push((user.clone(), "rate_limited"));
                break;
            }
            One::Stopped => {
                out.stopped = true;
                break;
            }
        }
        invites.progress(index + 1, users.len());
        if network_failures >= MAX_NETWORK_FAILURES {
            break;
        }
    }
    let tried = out.withdrawn.len() + out.skipped.len() + out.failed.len() + out.uncertain.len();
    out.untried.extend(users[tried..].iter().map(|i| i.user_id.clone()));
    out
}

struct RoomInvites {
    room: matrix_sdk::Room,
    timelines: Arc<crate::timeline::TimelineRegistry>,
    lifecycle: u64,
    stop: tokio::sync::watch::Receiver<bool>,
    reason: Option<String>,
    accept: bool,
    events: crate::EventQueueRef,
    op_id: u64,
}

fn rate_limit(err: &HttpError) -> Option<Option<u64>> {
    let status = err.as_client_api_error().map(|e| e.status_code.as_u16());
    let (limited, ms) = crate::bgsession::rate_limit_facts(err.client_api_error_kind(), status);
    limited.then_some(ms)
}

/// Whether the server's member event is the invite. Synapse before mid-2025
/// leaves `event_id` out, so the stored event vouches for it by its other fields.
fn is_the_invite(
    event: &serde_json::Value, invite: &Invite, stored: Option<&serde_json::Value>,
) -> Option<bool> {
    if let Some(id) = event.get("event_id") {
        return Some(EventId::parse(id.as_str()?).ok()? == invite.event_id);
    }
    let stored = stored.filter(|stored| stored["event_id"] == invite.event_id.as_str())?;
    let facts = |event: &serde_json::Value| {
        Some((event["origin_server_ts"].as_u64()?, event["sender"].as_str()?.to_owned()))
    };
    Some(facts(event)? == facts(stored)?)
}

fn invited_only(
    raw: &str, room: &str, invite: &Invite, stored: Option<&serde_json::Value>,
) -> Check {
    let Ok(event) = serde_json::from_str::<serde_json::Value>(raw) else {
        return Check::Failed("unknown");
    };
    if event["type"] != "m.room.member" || event["state_key"] != invite.user_id.as_str()
        || event.get("room_id").is_some_and(|id| id != room)
    {
        return Check::Failed("unknown");
    }
    let Some(same) = is_the_invite(&event, invite, stored) else {
        return Check::Failed("unknown");
    };
    match event["content"]["membership"].as_str() {
        Some(now @ ("invite" | "knock"))
            if (now == "knock") == invite.knock && same => Check::Invited,
        Some("invite" | "join" | "leave" | "ban" | "knock") => Check::NotInvited,
        _ => Check::Failed("unknown"),
    }
}

impl Invites for RoomInvites {
    async fn check(&self, invite: &Invite) -> Check {
        let mut stop = self.stop.clone();
        tokio::select! {
            biased;
            _ = stop.wait_for(|v| *v) => Check::Failed("cancelled"),
            check = check_invite(&self.room, invite) => check,
        }
    }

    async fn kick(&self, user: &UserId) -> Kick {
        write_membership(&self.room, user, self.reason.as_deref(), self.accept).await
    }

    async fn wait(&self, ms: u64) {
        let until = tokio::time::Instant::now() + Duration::from_millis(ms);
        while !self.stopped() {
            let left = until.saturating_duration_since(tokio::time::Instant::now());
            if left.is_zero() {
                return;
            }
            tokio::time::sleep(left.min(Duration::from_millis(200))).await;
        }
    }

    fn stopped(&self) -> bool {
        *self.stop.borrow()
            || !self.timelines.lifecycle_current(self.lifecycle)
            || self.room.state() != RoomState::Joined
    }

    fn progress(&self, done: usize, total: usize) {
        if self.reason.is_none() && self.timelines.lifecycle_current(self.lifecycle) {
            enqueue(&self.events, json!({
                "type": "invite_withdraw_progress",
                "op_id": self.op_id,
                "lifecycle": self.lifecycle,
                "room_id": self.room.room_id().to_string(),
                "done": done,
                "total": total,
            }));
        }
    }
}

async fn stored_member(room: &matrix_sdk::Room, user: &UserId) -> Option<serde_json::Value> {
    let state = room.get_state_event_static_for_key::<RoomMemberEventContent, _>(user).await;
    let RawSyncOrStrippedState::Sync(raw) = state.ok()?? else { return None };
    serde_json::from_str(raw.json().get()).ok()
}

async fn check_invite(room: &matrix_sdk::Room, invite: &Invite) -> Check {
    let mut request = get_state_event_for_key::v3::Request::new(
        room.room_id().to_owned(),
        StateEventType::RoomMember,
        invite.user_id.to_string(),
    );
    request.format = get_state_event_for_key::v3::StateEventFormat::Event;
    let config = RequestConfig::new().disable_retry().timeout(STEP_TIMEOUT);
    match room.client().send(request).with_request_config(config).await {
        Ok(response) => {
            let stored = stored_member(room, &invite.user_id).await;
            invited_only(response.event_or_content.get(), room.room_id().as_str(), invite,
                         stored.as_ref())
        }
        Err(err) => {
            if matches!(err, HttpError::RefreshToken(_))
                || err.as_client_api_error().is_some_and(|e| e.status_code.as_u16() == 401)
                || matches!(err.client_api_error_kind(), Some(ErrorKind::UnknownToken(_)))
            {
                return Check::AuthRejected;
            }
            if let Some(ms) = rate_limit(&err) {
                return Check::RateLimited(ms);
            }
            if matches!(err.client_api_error_kind(), Some(ErrorKind::NotFound)) {
                return Check::NotInvited;
            }
            Check::Failed(classify_room_error(&err.to_string()))
        }
    }
}

async fn write_membership(
    room: &matrix_sdk::Room, user: &UserId, reason: Option<&str>, accept: bool,
) -> Kick {
    if accept {
        // The SDK's own invite: it also shares the room's older message keys.
        let sent = tokio::time::timeout(
            crate::rooms::INVITE_REQUEST_TIMEOUT, room.invite_user_by_id(user),
        ).await;
        return match sent {
            Ok(Ok(())) => Kick::Done,
            Ok(Err(matrix_sdk::Error::Http(err))) => membership_failure(&err),
            Ok(Err(err)) => Kick::Failed(classify_room_error(&err.to_string())),
            Err(_) => Kick::Uncertain,
        };
    }
    // Every POST needs its own fresh membership check, even after a token refresh.
    let mut request = kick_user::v3::Request::new(room.room_id().to_owned(), user.to_owned());
    request.reason = reason.filter(|r| !r.is_empty()).map(str::to_owned);
    let config = RequestConfig::new()
        .disable_retry()
        .without_token_refresh_retry()
        .timeout(STEP_TIMEOUT);
    match room.client().send(request).with_request_config(config).await {
        Ok(_) => Kick::Done,
        Err(err) => membership_failure(&err),
    }
}

fn membership_failure(err: &HttpError) -> Kick {
    if matches!(err.client_api_error_kind(), Some(ErrorKind::UnknownToken(_))) {
        return Kick::TokenExpired;
    }
    let status = err.as_client_api_error().map(|e| e.status_code);
    if matches!(err, HttpError::RefreshToken(_)) || status.is_some_and(|s| s.as_u16() == 401) {
        return Kick::AuthRejected;
    }
    match rate_limit(err) {
        Some(ms) => Kick::RateLimited(ms),
        None if status.is_some_and(|s| s.is_client_error()) =>
            Kick::Failed(classify_room_error(&err.to_string())),
        None => Kick::Uncertain,
    }
}

type StopKey = (u64, u64);

struct Run {
    room: String,
    users: HashSet<OwnedUserId>,
    stop: tokio::sync::watch::Sender<bool>,
}

fn stops() -> &'static Mutex<HashMap<StopKey, Run>> {
    static STOPS: OnceLock<Mutex<HashMap<StopKey, Run>>> = OnceLock::new();
    STOPS.get_or_init(Default::default)
}

pub(crate) fn stop_all(bridge_id: u64) {
    if let Ok(runs) = stops().lock() {
        for ((id, _), run) in runs.iter() {
            if *id == bridge_id {
                run.stop.send_replace(true);
            }
        }
    }
}

struct StopEntry(StopKey);

impl Drop for StopEntry {
    fn drop(&mut self) {
        if let Ok(mut stops) = stops().lock() {
            stops.remove(&self.0);
        }
    }
}

/// Acts on an invite or join request only while that exact event is current.
pub(crate) fn answer_membership_event(
    bridge: &RustClient, room_id: String, user: String, event: String, reason: String,
    knock: bool, accept: bool, op_id: u64,
) -> Result<(), String> {
    let invite = Invite {
        user_id: UserId::parse(user).map_err(|_| "invalid user id".to_owned())?,
        event_id: EventId::parse(event).map_err(|_| "invalid invite event".to_owned())?,
        knock,
    };
    start(bridge, room_id, vec![invite], Some(reason), accept, op_id)
}

pub(crate) fn withdraw_invites(
    bridge: &RustClient, room_id: String, users_json: String, op_id: u64,
) -> Result<(), String> {
    let users = serde_json::from_str::<Vec<Invite>>(&users_json)
        .map_err(|_| "invalid invite list".to_owned())?;
    start(bridge, room_id, users, None, false, op_id)
}

fn start(
    bridge: &RustClient, room_id: String, mut users: Vec<Invite>, reason: Option<String>,
    accept: bool, op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room = joined_room(&client, &room_id)?;
    let own_id = client.user_id().map(|u| u.to_owned());
    let mut seen = HashSet::new();
    users.retain(|invite| seen.insert(invite.user_id.clone()));
    if users.is_empty() || users.len() > WITHDRAW_CAP {
        return Err("invalid invite list".to_owned());
    }
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let (sender, stop) = tokio::sync::watch::channel(false);
    let key = (bridge.bridge_id, op_id);
    {
        let mut runs = stops().lock().map_err(|_| "the operation queue is busy".to_owned())?;
        // A timed-out POST still owns its targets until its worker exits.
        if runs.contains_key(&key) || runs.iter().any(|((id, _), run)| {
            *id == bridge.bridge_id && run.room == room_id && !run.users.is_disjoint(&seen)
        }) {
            return Err("the operation is already running".to_owned());
        }
        runs.insert(key, Run { room: room_id.clone(), users: seen, stop: sender });
    }
    let entry = StopEntry(key);
    let invites = RoomInvites {
        room: room.clone(),
        timelines: Arc::clone(&timelines),
        lifecycle,
        stop,
        reason,
        accept,
        events: Arc::clone(&bridge.events),
        op_id,
    };
    let action = async move {
        let _entry = entry;
        if invites.reason.is_some() {
            let category = match withdraw_one(&invites, &users[0]).await {
                One::Withdrawn => "",
                One::Skipped => "not_invited",
                One::AuthRejected => "auth",
                One::Uncertain => "uncertain",
                One::Failed(category) => category,
                One::RateLimitTooLong => "rate_limited",
                One::Stopped => "cancelled",
            };
            if timelines.lifecycle_current(lifecycle) {
                enqueue_terminal_routed(&terminal, None, None, json!({
                    "type": "room_moderation_result", "op_id": op_id, "lifecycle": lifecycle,
                    "room_id": room_id, "user_id": users[0].user_id,
                    "op": if accept { "invite" } else { "kick" },
                    "ok": category.is_empty(), "category": category,
                }));
            }
            return;
        }
        let own = match own_id.as_deref() {
            Some(own) => room.get_member_no_sync(own).await.ok().flatten(),
            None => None,
        };
        let out = if !own.is_some_and(|m| m.can_kick()) {
            Outcome {
                untried: users.iter().map(|i| i.user_id.clone()).collect(),
                ..Outcome::default()
            }
        } else {
            withdraw_all(&invites, &users).await
        };
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        enqueue_terminal_routed(&terminal, None, None, json!({
            "type": "invite_withdraw_result",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "room_id": room_id,
            "withdrawn": out.withdrawn,
            "skipped": out.skipped,
            "uncertain": out.uncertain,
            "untried": out.untried,
            "failed": out.failed.iter()
                .map(|(user, category)| json!({ "user_id": user, "category": category }))
                .collect::<Vec<_>>(),
            "stopped": out.stopped,
        }));
    };
    if !bridge.spawn_correlated_action_emitting(opoutcome::Family::Rooms, op_id, action) {
        return Err("the operation queue is busy".to_owned());
    }
    Ok(())
}

/// Lets the request in flight finish and starts no other.
pub(crate) fn withdraw_invites_stop(bridge: &RustClient, op_id: u64) {
    if let Ok(stops) = stops().lock() {
        if let Some(run) = stops.get(&(bridge.bridge_id, op_id)) {
            run.stop.send_replace(true);
        }
    }
}

const CLOCK_SKEW_MS: u64 = 10 * 60 * 1000;

/// `None` for a time that cannot be: servers pass on what the sender claimed.
pub(crate) fn past_time(at: u64) -> Option<u64> {
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map_or(0, |d| u64::try_from(d.as_millis()).unwrap_or(u64::MAX));
    (at > 0 && at <= now.saturating_add(CLOCK_SKEW_MS)).then_some(at)
}

/// Whether a "join" event replacing `previous` is the join itself. A name or
/// picture change writes a new one, so otherwise the join was then or earlier.
pub(crate) fn is_the_join(previous: Option<&str>) -> bool {
    matches!(previous, Some("invite" | "leave" | "ban" | "knock"))
}

pub(crate) fn join_time(member: &matrix_sdk::room::RoomMember) -> (Option<u64>, bool) {
    let event = member.event();
    let at = event.timestamp().map(u64::from).and_then(past_time);
    let previous = match &**event {
        SyncOrStrippedState::Sync(SyncStateEvent::Original(event)) => {
            event.prev_content().map(|content| content.membership.as_str())
        }
        _ => None,
    };
    (at, at.is_some() && is_the_join(previous))
}

/// One JSON array per line, read by position in C++ (`matrix/MemberRoster.h`).
fn roster_line(member: &matrix_sdk::room::RoomMember) -> String {
    use matrix_sdk::ruma::events::room::member::MembershipState;
    let membership = member.membership();
    let (joined_at, exact) =
        if *membership == MembershipState::Join { join_time(member) } else { (None, false) };
    let invite_event = member
        .event()
        .event_id()
        .filter(|_| *membership == MembershipState::Invite)
        .map(|id| id.to_string())
        .unwrap_or_default();
    json!([
        member.user_id().as_str(),
        crate::rooms::roster_name(member.display_name().unwrap_or_default()),
        member.avatar_url().map(|a| a.to_string()).unwrap_or_default(),
        crate::rooms::roster_membership(membership),
        power_level_int(member.power_level()),
        joined_at,
        exact,
        member.name_ambiguous(),
        invite_event,
    ])
    .to_string()
}

/// Every joined, invited and banned member, from the local store. The rows are
/// parked for `mx_rust_media_take`: as an event, 50,000 of them would be
/// parsed on the GUI thread.
pub(crate) fn room_roster(bridge: &RustClient, room_id: String, op_id: u64) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room = joined_room(&client, &room_id)?;
    let terminal = Arc::clone(&bridge.command_events);
    let parked = Arc::clone(&bridge.media_results);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let action = async move {
        let members = room.members_no_sync(RoomMemberships::ACTIVE | RoomMemberships::BAN).await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let ok = members.is_ok();
        let members = members.unwrap_or_default();
        let count = members.len();
        if ok {
            let mut rows = String::with_capacity(count * 160);
            for member in &members {
                rows.push_str(&roster_line(member));
                rows.push('\n');
            }
            if let Ok(mut parked) = parked.lock() {
                parked.insert(op_id, rows.into_bytes());
            }
        }
        let delivered = enqueue_terminal_routed_checked(&terminal, Some(&parked), None, json!({
            "type": "room_roster",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "room_id": room_id,
            "ok": ok,
            "complete": room.are_members_synced(),
            "count": count,
        }));
        if !delivered {
            if let Ok(mut parked) = parked.lock() {
                parked.remove(&op_id);
            }
        }
    };
    if !bridge.spawn_correlated_action_emitting(opoutcome::Family::Rooms, op_id, action) {
        return Err("the operation queue is busy".to_owned());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::VecDeque;

    #[derive(Default)]
    struct Fake {
        checks: Mutex<HashMap<String, VecDeque<Check>>>,
        kicks: Mutex<HashMap<String, VecDeque<Kick>>>,
        log: Mutex<Vec<String>>,
        stop_after: Option<usize>,
        stop_while_waiting: bool,
        stop: AtomicBool,
    }

    impl Fake {
        fn checks(self, user: &str, answers: &[Check]) -> Self {
            self.checks.lock().unwrap().insert(user.to_owned(), answers.iter().cloned().collect());
            self
        }
        fn kicks(self, user: &str, answers: &[Kick]) -> Self {
            self.kicks.lock().unwrap().insert(user.to_owned(), answers.iter().cloned().collect());
            self
        }
        fn log(&self) -> Vec<String> {
            self.log.lock().unwrap().clone()
        }
        fn note(&self, line: String) {
            self.log.lock().unwrap().push(line);
        }
    }

    impl Invites for Fake {
        async fn check(&self, invite: &Invite) -> Check {
            let user = &invite.user_id;
            self.note(format!("check {}", user.localpart()));
            let mut checks = self.checks.lock().unwrap();
            checks.get_mut(user.localpart()).and_then(VecDeque::pop_front).unwrap_or(Check::Invited)
        }
        async fn kick(&self, user: &UserId) -> Kick {
            self.note(format!("kick {}", user.localpart()));
            let mut kicks = self.kicks.lock().unwrap();
            kicks.get_mut(user.localpart()).and_then(VecDeque::pop_front).unwrap_or(Kick::Done)
        }
        async fn wait(&self, ms: u64) {
            self.note(format!("wait {ms}"));
            if self.stop_while_waiting {
                self.stop.store(true, Ordering::SeqCst);
            }
        }
        fn stopped(&self) -> bool {
            self.stop.load(Ordering::SeqCst)
        }
        fn progress(&self, done: usize, _total: usize) {
            if self.stop_after == Some(done) {
                self.stop.store(true, Ordering::SeqCst);
            }
        }
    }

    fn users(names: &[&str]) -> Vec<OwnedUserId> {
        names.iter().map(|n| UserId::parse(format!("@{n}:example.org")).unwrap()).collect()
    }

    fn targets(names: &[&str]) -> Vec<Invite> {
        users(names).into_iter().map(|user_id| Invite {
            event_id: EventId::parse(format!("${}", user_id.localpart())).unwrap(),
            user_id,
            knock: false,
        }).collect()
    }

    fn full_event(name: &str, membership: &str) -> serde_json::Value {
        json!({ "type": "m.room.member", "state_key": format!("@{name}:example.org"),
                "event_id": format!("${name}"), "content": { "membership": membership } })
    }

    fn run(fake: &Fake, names: &[&str]) -> Outcome {
        tokio::runtime::Runtime::new().unwrap().block_on(withdraw_all(fake, &targets(names)))
    }

    #[test]
    fn somebody_who_joined_meanwhile_is_never_kicked() {
        let fake = Fake::default().checks("bob", &[Check::NotInvited]);
        let out = run(&fake, &["alice", "bob", "carol"]);
        assert_eq!(out.withdrawn, users(&["alice", "carol"]));
        assert_eq!(out.skipped, users(&["bob"]));
        assert!(out.failed.is_empty() && !out.stopped);
        assert!(!fake.log().contains(&"kick bob".to_owned()), "{:?}", fake.log());
    }

    #[test]
    fn only_the_invite_membership_may_be_withdrawn() {
        let target = &targets(&["alice"])[0];
        let check = |v: serde_json::Value| invited_only(&v.to_string(), "!r:x", target, None);
        assert_eq!(check(full_event("alice", "invite")), Check::Invited);
        for other in ["join", "leave", "ban", "knock"] {
            assert_eq!(check(full_event("alice", other)), Check::NotInvited);
        }
        let mut event = full_event("alice", "invite");
        event["event_id"] = json!("$second");
        assert_eq!(check(event), Check::NotInvited);
        for (key, value) in [("type", json!("m.room.name")), ("room_id", json!("!other:x")),
                             ("state_key", json!("@bob:x")), ("event_id", json!(null)),
                             ("content", json!({})), ("content", json!({"membership":7})),
                             ("content", json!({"membership":"something"}))] {
            let mut event = full_event("alice", "invite");
            event[key] = value;
            assert_eq!(check(event), Check::Failed("unknown"));
        }
        assert_eq!(invited_only("", "!r:x", target, None), Check::Failed("unknown"));
        assert_eq!(check(json!({"membership":"invite"})), Check::Failed("unknown"));
    }

    #[test]
    fn a_server_that_leaves_the_event_id_out_is_checked_against_the_stored_invite() {
        let target = &targets(&["alice"])[0];
        let mut stored = full_event("alice", "invite");
        stored["origin_server_ts"] = json!(1000);
        stored["sender"] = json!("@mod:example.org");
        let mut answer = stored.clone();
        answer.as_object_mut().unwrap().remove("event_id");
        let check = |v: &serde_json::Value, s: Option<&serde_json::Value>|
            invited_only(&v.to_string(), "!r:x", target, s);
        assert_eq!(check(&answer, Some(&stored)), Check::Invited);
        assert_eq!(check(&answer, None), Check::Failed("unknown"));
        let mut later = answer.clone();
        later["origin_server_ts"] = json!(2000);
        assert_eq!(check(&later, Some(&stored)), Check::NotInvited);
        let mut joined = answer.clone();
        joined["content"]["membership"] = json!("join");
        assert_eq!(check(&joined, Some(&stored)), Check::NotInvited);
        let mut other = stored.clone();
        other["event_id"] = json!("$second");
        assert_eq!(check(&answer, Some(&other)), Check::Failed("unknown"));
        let mut undated = answer.clone();
        undated.as_object_mut().unwrap().remove("origin_server_ts");
        assert_eq!(check(&undated, Some(&stored)), Check::Failed("unknown"));
    }

    #[test]
    fn both_answers_need_the_same_open_request() {
        let mut target = targets(&["alice"]).remove(0);
        target.knock = true;
        let check = |v: serde_json::Value| invited_only(&v.to_string(), "!r:x", &target, None);
        assert_eq!(check(full_event("alice", "knock")), Check::Invited);
        for other in ["invite", "join", "leave", "ban"] {
            assert_eq!(check(full_event("alice", other)), Check::NotInvited);
        }
        let mut again = full_event("alice", "knock");
        again["event_id"] = json!("$second");
        assert_eq!(check(again), Check::NotInvited);
    }

    #[tokio::test]
    async fn an_accept_posts_only_for_the_exact_knock() {
        use matrix_sdk::{ruma::room_id, test_utils::mocks::MatrixMockServer};
        use wiremock::{matchers::{body_partial_json, method, path_regex}, Mock, ResponseTemplate};

        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!requests:example.org")).await;
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let timelines = Arc::new(crate::timeline::TimelineRegistry::new(Arc::clone(&events)));
        let lifecycle = timelines.lifecycle();
        let (_sender, stop) = tokio::sync::watch::channel(false);
        let invites = RoomInvites {
            room, timelines, lifecycle, events, stop, reason: Some(String::new()),
            accept: true, op_id: 1,
        };
        Mock::given(method("GET")).and(path_regex("/state/m.room.member/.*alice"))
            .respond_with(ResponseTemplate::new(200).set_body_json(full_event("alice", "knock")))
            .expect(2).mount(server.server()).await;
        Mock::given(method("POST")).and(path_regex("/invite$"))
            .and(body_partial_json(json!({ "user_id": "@alice:example.org" })))
            .respond_with(ResponseTemplate::new(200).set_body_json(json!({})))
            .expect(1).mount(server.server()).await;
        let mut knock = targets(&["alice"]).remove(0);
        knock.knock = true;
        let exact = std::mem::replace(&mut knock.event_id, EventId::parse("$wrong").unwrap());
        assert!(matches!(withdraw_one(&invites, &knock).await, One::Skipped));
        knock.event_id = exact;
        assert!(matches!(withdraw_one(&invites, &knock).await, One::Withdrawn));
        server.server().verify().await;
    }

    #[test]
    fn lost_answer_is_uncertain_and_retry_rechecks() {
        let fake = Fake::default().kicks("alice", &[Kick::Uncertain])
            .checks("alice", &[Check::Invited, Check::NotInvited]);
        let out = run(&fake, &["alice"]);
        assert_eq!(out.uncertain, users(&["alice"]));
        assert!(out.failed.is_empty());
        assert_eq!(run(&fake, &["alice"]).skipped, users(&["alice"]));
        assert_eq!(fake.log(), ["check alice", "kick alice", "check alice"]);
    }

    #[test]
    fn expired_kick_restarts_with_a_check_and_rejection_ends_the_run() {
        let fake = Fake::default().kicks("alice", &[Kick::TokenExpired]);
        assert_eq!(run(&fake, &["alice"]).withdrawn, users(&["alice"]));
        assert_eq!(fake.log(), ["check alice", "kick alice", "check alice", "kick alice"]);
        let fake = Fake::default().kicks("alice", &[Kick::TokenExpired])
            .checks("alice", &[Check::Invited, Check::NotInvited]);
        assert_eq!(run(&fake, &["alice"]).skipped, users(&["alice"]));
        assert_eq!(fake.log(), ["check alice", "kick alice", "check alice"]);
        for fake in [
            Fake::default().checks("alice", &[Check::AuthRejected]),
            Fake::default().kicks("alice", &[Kick::AuthRejected]),
            Fake::default().kicks("alice", &[Kick::TokenExpired])
                .checks("alice", &[Check::Invited, Check::AuthRejected]),
        ] {
            let out = run(&fake, &["alice", "bob"]);
            assert!(out.stopped && out.failed.is_empty());
            assert_eq!(out.untried, users(&["alice", "bob"]));
            assert!(!fake.log().iter().any(|e| e.contains("bob")));
        }
    }

    #[test]
    fn an_unknown_membership_fails_without_a_kick() {
        let fake = Fake::default().checks("alice", &[Check::Failed("network")]);
        let out = run(&fake, &["alice", "bob"]);
        assert_eq!(out.failed, vec![(users(&["alice"])[0].clone(), "network")]);
        assert_eq!(fake.log(), ["check alice", "check bob", "kick bob"]);
    }

    #[test]
    fn a_failure_in_the_middle_does_not_end_the_run() {
        let fake = Fake::default().kicks("bob", &[Kick::Failed("forbidden")]);
        let out = run(&fake, &["alice", "bob", "carol"]);
        assert_eq!(out.withdrawn, users(&["alice", "carol"]));
        assert_eq!(out.failed, vec![(users(&["bob"])[0].clone(), "forbidden")]);
    }

    #[test]
    fn a_rate_limit_waits_the_servers_time_and_checks_again() {
        let fake = Fake::default()
            .kicks("alice", &[Kick::RateLimited(Some(4321)), Kick::RateLimited(None)])
            .checks("bob", &[Check::RateLimited(Some(77)), Check::NotInvited]);
        let out = run(&fake, &["alice", "bob"]);
        assert_eq!(out.withdrawn, users(&["alice"]));
        assert_eq!(out.skipped, users(&["bob"]));
        assert_eq!(fake.log(), [
            "check alice", "kick alice", "wait 4321",
            "check alice", "kick alice", "wait 4000",
            "check alice", "kick alice",
            "check bob", "wait 77", "check bob",
        ]);
    }

    #[test]
    fn somebody_who_joins_during_a_rate_limit_wait_is_kept() {
        let fake = Fake::default()
            .checks("alice", &[Check::Invited, Check::NotInvited])
            .kicks("alice", &[Kick::RateLimited(Some(10))]);
        let out = run(&fake, &["alice"]);
        assert_eq!(out.skipped, users(&["alice"]));
        assert_eq!(fake.log(), ["check alice", "kick alice", "wait 10", "check alice"]);
    }

    #[test]
    fn an_endless_rate_limit_is_given_up() {
        let fake = Fake::default()
            .kicks("alice", &vec![Kick::RateLimited(Some(1)); 50])
            .kicks("bob", &[Kick::RateLimited(Some(MAX_WAIT_MS + 1))]);
        let out = run(&fake, &["alice", "bob", "carol"]);
        assert_eq!(out.failed.iter().map(|f| f.1).collect::<Vec<_>>(), ["rate_limited"; 2]);
        assert_eq!(out.untried, users(&["carol"]));
        assert!(!fake.log().iter().any(|entry| entry == "check carol"));
        let kicks = fake.log().iter().filter(|l| *l == "kick alice").count();
        assert_eq!(kicks, MAX_ATTEMPTS as usize);
    }

    #[test]
    fn a_stop_starts_nothing_new() {
        let fake = Fake { stop_after: Some(1), ..Fake::default() };
        let out = run(&fake, &["alice", "bob"]);
        assert!(out.stopped);
        assert_eq!(out.withdrawn, users(&["alice"]));
        assert!(out.failed.is_empty() && out.skipped.is_empty());
        assert_eq!(fake.log(), ["check alice", "kick alice"]);

        let fake = Fake { stop_while_waiting: true, ..Fake::default() }
            .kicks("alice", &[Kick::RateLimited(Some(10))]);
        let out = run(&fake, &["alice", "bob"]);
        assert!(out.stopped && out.withdrawn.is_empty());
        assert_eq!(fake.log(), ["check alice", "kick alice", "wait 10"]);
    }

    #[test]
    fn a_lost_connection_leaves_the_rest_untried() {
        let mut fake = Fake::default();
        for user in ["a", "b", "c", "d", "e"] {
            fake = fake.checks(user, &[Check::Failed("network")]);
        }
        let out = run(&fake, &["a", "b", "c", "d", "e"]);
        assert_eq!(out.failed.len(), 3);
        assert_eq!(out.untried, users(&["d", "e"]));
        assert_eq!(fake.log(), ["check a", "check b", "check c"]);
    }

    #[tokio::test]
    async fn a_retired_lifecycle_does_not_kick_after_the_check() {
        use matrix_sdk::{ruma::room_id, test_utils::mocks::MatrixMockServer};
        use wiremock::{matchers::{method, path_regex}, Mock, ResponseTemplate};

        let server = MatrixMockServer::new().await;
        let client = server.client_builder().build().await;
        let room = server.sync_joined_room(&client, room_id!("!retired:example.org")).await;
        let events = Arc::new(Mutex::new(VecDeque::new()));
        let timelines = Arc::new(crate::timeline::TimelineRegistry::new(Arc::clone(&events)));
        let lifecycle = timelines.lifecycle();
        let retire = Arc::clone(&timelines);
        Mock::given(method("GET")).and(path_regex("/state/m.room.member/.*alice"))
            .respond_with(move |_: &wiremock::Request| {
                retire.advance_lifecycle();
                ResponseTemplate::new(200).set_body_json(full_event("alice", "invite"))
            })
            .expect(1).mount(server.server()).await;
        Mock::given(method("GET")).and(path_regex("/state/m.room.member/.*bob"))
            .respond_with(ResponseTemplate::new(200))
            .expect(0).mount(server.server()).await;
        Mock::given(method("POST")).and(path_regex("/kick$"))
            .respond_with(ResponseTemplate::new(200))
            .expect(0).mount(server.server()).await;

        let (_sender, stop) = tokio::sync::watch::channel(false);
        let invites = RoomInvites {
            room, timelines, lifecycle, events, stop, reason: None, accept: false, op_id: 1,
        };
        assert_eq!(
            withdraw_all(&invites, &targets(&["alice", "bob"])).await,
            Outcome { stopped: true, untried: users(&["alice", "bob"]), ..Outcome::default() },
        );
        assert!(invites.events.lock().unwrap().is_empty());
        server.server().verify().await;
    }

    #[test]
    fn a_run_over_the_client_checks_waits_and_kicks_only_the_invited() {
        use matrix_sdk::ruma::{api::client::sync::sync_events::msc4186 as v5, room_id, serde::Raw};
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use matrix_sdk_base::RequestedRequiredStates;
        use wiremock::matchers::{body_partial_json, method, path_regex};
        use wiremock::{Mock, ResponseTemplate};

        let room = room_id!("!invites:example.org");
        let dir = std::env::temp_dir()
            .join(format!("lightning-withdraw-invites-{}", std::process::id()));
        let bridge = RustClient::new(dir).expect("bridge");
        let server = bridge.runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            let own = client.user_id().unwrap().as_str();
            let mut sync_room = v5::response::Room::default();
            sync_room.required_state = [
                json!({
                    "type": "m.room.create", "state_key": "", "sender": own,
                    "event_id": "$create", "origin_server_ts": 1,
                    "content": { "room_version": "11" },
                }),
                json!({
                    "type": "m.room.member", "state_key": own, "sender": own,
                    "event_id": "$own", "origin_server_ts": 2,
                    "content": { "membership": "join" },
                }),
                json!({
                    "type": "m.room.power_levels", "state_key": "", "sender": own,
                    "event_id": "$levels", "origin_server_ts": 3,
                    "content": { "users": { (own): 100 }, "kick": 50 },
                }),
            ].into_iter().map(|event| Raw::from_json_string(event.to_string()).unwrap()).collect();
            let mut sync = v5::Response::new("invite-run".to_owned());
            sync.rooms.insert(room.to_owned(), sync_room);
            client.process_sliding_sync_test_helper(&sync, &RequestedRequiredStates::default())
                .await.expect("sync processed");
            for (user, membership) in [("alice", "invite"), ("bob", "join"), ("carol", "invite")] {
                Mock::given(method("GET"))
                    .and(path_regex(format!("/state/m.room.member/.*{user}")))
                    .respond_with(ResponseTemplate::new(200)
                        .set_body_json(full_event(user, membership)))
                    .mount(server.server())
                    .await;
            }
            let kick = |user: &str| {
                Mock::given(method("POST")).and(path_regex("/kick$")).and(body_partial_json(
                    json!({ "user_id": format!("@{user}:example.org") })))
            };
            kick("alice")
                .respond_with(ResponseTemplate::new(429).set_body_json(json!({
                    "errcode": "M_LIMIT_EXCEEDED", "error": "slow down", "retry_after_ms": 20,
                })))
                .up_to_n_times(1)
                .expect(1)
                .mount(server.server())
                .await;
            kick("alice").respond_with(ResponseTemplate::new(200).set_body_json(json!({})))
                .expect(1).mount(server.server()).await;
            kick("bob").respond_with(ResponseTemplate::new(200).set_body_json(json!({})))
                .expect(0).mount(server.server()).await;
            kick("carol")
                .respond_with(ResponseTemplate::new(403).set_body_json(json!({
                    "errcode": "M_FORBIDDEN", "error": "no",
                })))
                .expect(1)
                .mount(server.server())
                .await;
            *bridge.client.lock().unwrap() = Some(client);
            server
        });

        withdraw_invites(&bridge, room.to_string(), json!([
            { "user_id": "@alice:example.org", "event_id": "$alice" },
            { "user_id": "@bob:example.org", "event_id": "$bob" },
            { "user_id": "@carol:example.org", "event_id": "$carol" },
            { "user_id": "@alice:example.org", "event_id": "$alice" },
        ]).to_string(), 71).expect("started");
        let started = std::time::Instant::now();
        let result = loop {
            let found = bridge.command_events.lock().unwrap().iter().find_map(|raw| {
                let value: serde_json::Value = serde_json::from_str(raw).ok()?;
                (value["op_id"] == json!(71)).then_some(value)
            });
            if let Some(value) = found {
                break value;
            }
            assert!(started.elapsed() < Duration::from_secs(20), "no answer");
            std::thread::sleep(Duration::from_millis(20));
        };
        assert_eq!(result["type"], "invite_withdraw_result");
        assert_eq!(result["withdrawn"], json!(["@alice:example.org"]), "{result}");
        assert_eq!(result["skipped"], json!(["@bob:example.org"]), "{result}");
        assert_eq!(result["failed"], json!([
            { "user_id": "@carol:example.org", "category": "forbidden" }]), "{result}");
        bridge.runtime.block_on(server.server().verify());
    }

    #[test]
    fn a_later_name_change_is_not_taken_for_the_join() {
        for previous in ["invite", "leave", "ban", "knock"] {
            assert!(is_the_join(Some(previous)), "{previous}");
        }
        for previous in [Some("join"), Some("something"), None] {
            assert!(!is_the_join(previous), "{previous:?}");
        }
    }

    #[test]
    fn a_time_that_cannot_be_is_no_time() {
        let now = u64::try_from(std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH).unwrap().as_millis()).unwrap();
        assert_eq!(past_time(1_700_000_000_000), Some(1_700_000_000_000));
        assert_eq!(past_time(now + 1_000), Some(now + 1_000));
        for at in [0, now + 24 * 60 * 60 * 1000, 9_000_000_000_000_000, u64::MAX] {
            assert_eq!(past_time(at), None, "{at}");
        }
    }

    #[test]
    fn the_full_roster_parks_every_member_and_says_what_it_knows() {
        use matrix_sdk::ruma::{api::client::sync::sync_events::msc4186 as v5, room_id, serde::Raw};
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use matrix_sdk_base::RequestedRequiredStates;

        let room = room_id!("!dates:example.org");
        let dir = std::env::temp_dir()
            .join(format!("lightning-join-order-{}", std::process::id()));
        let bridge = RustClient::new(dir).expect("bridge");
        let _server = bridge.runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            let member = |name: &str, membership: &str, ts: u64, unsigned: serde_json::Value| json!({
                "type": "m.room.member", "state_key": format!("@{name}:example.org"),
                "sender": format!("@{name}:example.org"), "event_id": format!("${name}"),
                "origin_server_ts": ts, "unsigned": unsigned,
                "content": { "membership": membership, "displayname": name },
            });
            let before = |membership: &str| json!({ "prev_content": { "membership": membership } });
            let mut entry = v5::response::Room::default();
            entry.required_state = [
                json!({
                    "type": "m.room.create", "state_key": "", "sender": "@exact:example.org",
                    "event_id": "$create", "origin_server_ts": 1,
                    "content": { "room_version": "11" },
                }),
                member("exact", "join", 1_000, before("invite")),
                member("renamed", "join", 3_000, before("join")),
                member("bare", "join", 2_000, json!({})),
                member("future", "join", 9_000_000_000_000_000, before("invite")),
                member("gone", "leave", 4_000, before("join")),
                member("asked", "invite", 5_000, json!({})),
            ].into_iter().map(|event| Raw::from_json_string(event.to_string()).unwrap()).collect();
            let mut sync = v5::Response::new("dates".to_owned());
            sync.rooms.insert(room.to_owned(), entry);
            client.process_sliding_sync_test_helper(&sync, &RequestedRequiredStates::default())
                .await.expect("sync processed");
            *bridge.client.lock().unwrap() = Some(client);
            server
        });

        room_roster(&bridge, room.to_string(), 81).expect("started");
        let started = std::time::Instant::now();
        let result = loop {
            let found = bridge.command_events.lock().unwrap().iter().find_map(|raw| {
                let value: serde_json::Value = serde_json::from_str(raw).ok()?;
                (value["op_id"] == json!(81)).then_some(value)
            });
            if let Some(value) = found {
                break value;
            }
            assert!(started.elapsed() < Duration::from_secs(20), "no answer");
            std::thread::sleep(Duration::from_millis(20));
        };
        assert!(result.get("members").is_none(), "the rows must not travel in the event");
        let parked = bridge.media_results.lock().unwrap().remove(&81).expect("parked rows");
        let mut rows: Vec<serde_json::Value> = String::from_utf8(parked).unwrap().lines()
            .map(|line| serde_json::from_str(line).unwrap())
            .collect();
        rows.sort_by_key(|row| row[0].as_str().unwrap().to_owned());
        let facts: Vec<_> = rows.iter()
            .map(|r| (r[0].as_str().unwrap(), r[3].as_str().unwrap(), r[5].as_u64(),
                      r[6].as_bool().unwrap(), r[8].as_str().unwrap()))
            .collect();
        assert_eq!(facts, [
            ("@asked:example.org", "invited", None, false, "$asked"),
            ("@bare:example.org", "joined", Some(2_000), false, ""),
            ("@exact:example.org", "joined", Some(1_000), true, ""),
            ("@future:example.org", "joined", None, false, ""),
            ("@renamed:example.org", "joined", Some(3_000), false, ""),
        ], "{result}");
        assert_eq!(result["count"], json!(5));
        assert_eq!(result["complete"], json!(false), "the roster was never fetched");
    }
}
