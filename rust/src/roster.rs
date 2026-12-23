//! Work over a whole roster: withdrawing many invites, and the join-date order.

use std::collections::HashMap;
use std::future::Future;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::Duration;

use matrix_sdk::{
    config::RequestConfig,
    deserialized_responses::RawAnySyncOrStrippedState,
    ruma::{
        api::client::{membership::kick_user, state::get_state_event_for_key},
        events::StateEventType,
        OwnedUserId, UserId,
    },
    HttpError, RoomMemberships,
};
use serde::Deserialize;
use serde_json::json;

use crate::rooms::{classify_room_error, joined_room, power_level_int, require_client};
use crate::{enqueue, enqueue_terminal_routed, opoutcome, RustClient};

pub(crate) const WITHDRAW_CAP: usize = 2000;
const STEP_TIMEOUT: Duration = Duration::from_secs(30);
const MAX_ATTEMPTS: u32 = 8;
const DEFAULT_WAIT_MS: u64 = 2_000;
const MAX_WAIT_MS: u64 = 10 * 60 * 1000;
const MAX_NETWORK_FAILURES: usize = 3;

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum Check {
    Invited,
    NotInvited,
    RateLimited(Option<u64>),
    Failed(&'static str),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum Kick {
    Done,
    RateLimited(Option<u64>),
    Failed(&'static str),
}

pub(crate) trait Invites: Sync {
    /// The person's membership now, as the server has it.
    fn check(&self, user: &UserId) -> impl Future<Output = Check> + Send;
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
    pub stopped: bool,
}

enum One {
    Withdrawn,
    Skipped,
    Failed(&'static str),
    Stopped,
}

async fn withdraw_one<I: Invites>(invites: &I, user: &UserId) -> One {
    for attempt in 1..=MAX_ATTEMPTS {
        if invites.stopped() {
            return One::Stopped;
        }
        // Asked again after every wait: kicking somebody who joined meanwhile removes a member.
        let wait = match invites.check(user).await {
            Check::NotInvited => return One::Skipped,
            Check::Failed(category) => return One::Failed(category),
            Check::RateLimited(ms) => ms,
            Check::Invited => {
                if invites.stopped() {
                    return One::Stopped;
                }
                match invites.kick(user).await {
                    Kick::Done => return One::Withdrawn,
                    Kick::Failed(category) => return One::Failed(category),
                    Kick::RateLimited(ms) => ms,
                }
            }
        };
        let ms = wait.unwrap_or(DEFAULT_WAIT_MS * u64::from(attempt));
        if attempt == MAX_ATTEMPTS || ms > MAX_WAIT_MS {
            break;
        }
        invites.wait(ms).await;
    }
    One::Failed("rate_limited")
}

pub(crate) async fn withdraw_all<I: Invites>(invites: &I, users: &[OwnedUserId]) -> Outcome {
    let mut out = Outcome::default();
    let mut network_failures = 0usize;
    for (index, user) in users.iter().enumerate() {
        match withdraw_one(invites, user).await {
            One::Withdrawn => {
                network_failures = 0;
                out.withdrawn.push(user.clone());
            }
            One::Skipped => {
                network_failures = 0;
                out.skipped.push(user.clone());
            }
            One::Failed(category) => {
                network_failures = if category == "network" { network_failures + 1 } else { 0 };
                out.failed.push((user.clone(), category));
            }
            One::Stopped => {
                out.stopped = true;
                return out;
            }
        }
        invites.progress(index + 1, users.len());
        if network_failures >= MAX_NETWORK_FAILURES {
            out.failed.extend(users[index + 1..].iter().map(|u| (u.clone(), "network")));
            break;
        }
    }
    out
}

struct RoomInvites {
    room: matrix_sdk::Room,
    timelines: Arc<crate::timeline::TimelineRegistry>,
    lifecycle: u64,
    stop: Arc<AtomicBool>,
    events: crate::EventQueueRef,
    op_id: u64,
}

fn rate_limit(err: &HttpError) -> Option<Option<u64>> {
    let status = err.as_client_api_error().map(|e| e.status_code.as_u16());
    let (limited, ms) = crate::bgsession::rate_limit_facts(err.client_api_error_kind(), status);
    limited.then_some(ms)
}

fn invited_only(content: &str) -> Check {
    let membership = serde_json::from_str::<serde_json::Value>(content)
        .ok()
        .and_then(|value| value.get("membership")?.as_str().map(str::to_owned));
    match membership.as_deref() {
        Some("invite") => Check::Invited,
        Some(_) => Check::NotInvited,
        None => Check::Failed("unknown"),
    }
}

impl Invites for RoomInvites {
    async fn check(&self, user: &UserId) -> Check {
        let request = get_state_event_for_key::v3::Request::new(
            self.room.room_id().to_owned(),
            StateEventType::RoomMember,
            user.to_string(),
        );
        let config = RequestConfig::new().disable_retry().timeout(STEP_TIMEOUT);
        match self.room.client().send(request).with_request_config(config).await {
            Ok(response) => invited_only(response.event_or_content.get()),
            Err(err) => {
                if let Some(ms) = rate_limit(&err) {
                    return Check::RateLimited(ms);
                }
                if err.as_client_api_error().is_some_and(|e| e.status_code.as_u16() == 404) {
                    return Check::NotInvited;
                }
                Check::Failed(classify_room_error(&err.to_string()))
            }
        }
    }

    async fn kick(&self, user: &UserId) -> Kick {
        // Not `Room::kick_user`: that retries by itself, without a new check.
        let request =
            kick_user::v3::Request::new(self.room.room_id().to_owned(), user.to_owned());
        let config = RequestConfig::new().disable_retry().timeout(STEP_TIMEOUT);
        match self.room.client().send(request).with_request_config(config).await {
            Ok(_) => Kick::Done,
            Err(err) => match rate_limit(&err) {
                Some(ms) => Kick::RateLimited(ms),
                None => Kick::Failed(classify_room_error(&err.to_string())),
            },
        }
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
        self.stop.load(Ordering::SeqCst) || !self.timelines.lifecycle_current(self.lifecycle)
    }

    fn progress(&self, done: usize, total: usize) {
        if self.timelines.lifecycle_current(self.lifecycle) {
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

type StopKey = (u64, u64);

fn stops() -> &'static Mutex<HashMap<StopKey, Arc<AtomicBool>>> {
    static STOPS: OnceLock<Mutex<HashMap<StopKey, Arc<AtomicBool>>>> = OnceLock::new();
    STOPS.get_or_init(Default::default)
}

struct StopEntry(StopKey);

impl Drop for StopEntry {
    fn drop(&mut self) {
        if let Ok(mut stops) = stops().lock() {
            stops.remove(&self.0);
        }
    }
}

pub(crate) fn withdraw_invites(
    bridge: &RustClient,
    room_id: String,
    users_json: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room = joined_room(&client, &room_id)?;
    let own_id = client.user_id().map(|u| u.to_owned());
    let mut users: Vec<OwnedUserId> = Vec::new();
    for user in serde_json::from_str::<Vec<String>>(&users_json)
        .map_err(|_| "invalid user list".to_owned())?
    {
        let user = UserId::parse(user).map_err(|_| "invalid user id".to_owned())?;
        if !users.contains(&user) {
            users.push(user);
        }
    }
    if users.is_empty() || users.len() > WITHDRAW_CAP {
        return Err("invalid user list".to_owned());
    }
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let stop = Arc::new(AtomicBool::new(false));
    let key = (bridge.bridge_id, op_id);
    stops()
        .lock()
        .map_err(|_| "the operation queue is busy".to_owned())?
        .insert(key, Arc::clone(&stop));
    let entry = StopEntry(key);
    let invites = RoomInvites {
        room: room.clone(),
        timelines: Arc::clone(&timelines),
        lifecycle,
        stop,
        events: Arc::clone(&bridge.events),
        op_id,
    };
    let action = async move {
        let _entry = entry;
        let own = match own_id.as_deref() {
            Some(own) => room.get_member_no_sync(own).await.ok().flatten(),
            None => None,
        };
        let out = if own.is_some_and(|m| !m.can_kick()) {
            Outcome {
                failed: users.iter().map(|u| (u.clone(), "forbidden")).collect(),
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
        if let Some(stop) = stops.get(&(bridge.bridge_id, op_id)) {
            stop.store(true, Ordering::SeqCst);
        }
    }
}

const JOIN_ORDER_CAP: usize = 500;

#[derive(Deserialize)]
struct MemberFacts {
    state_key: String,
    origin_server_ts: u64,
    #[serde(default)]
    unsigned: Option<UnsignedFacts>,
}

#[derive(Deserialize)]
struct UnsignedFacts {
    #[serde(default)]
    replaces_state: Option<serde_json::Value>,
    #[serde(default)]
    prev_content: Option<serde_json::Value>,
}

impl MemberFacts {
    fn previous(&self) -> Option<&str> {
        self.unsigned.as_ref()?.prev_content.as_ref()?.get("membership")?.as_str()
    }

    fn names_a_previous_event(&self) -> bool {
        self.unsigned
            .as_ref()
            .is_some_and(|u| u.replaces_state.is_some() || u.prev_content.is_some())
    }
}

/// When a joined member joined, from the stored event alone: the time, and
/// whether it is the join itself. A name or picture change writes a new event,
/// so otherwise the join was at that time or earlier.
///
/// `server_tells`: some member event of the room names the one it replaced, so
/// an event that names none is the first.
fn join_time(facts: &MemberFacts, server_tells: bool) -> (u64, bool) {
    let exact = match facts.previous() {
        Some(previous) => previous != "join",
        None => server_tells && !facts.names_a_previous_event(),
    };
    (facts.origin_server_ts, exact)
}

fn join_times(events: impl Iterator<Item = String>) -> HashMap<String, (u64, bool)> {
    let facts: Vec<MemberFacts> =
        events.filter_map(|raw| serde_json::from_str(&raw).ok()).collect();
    let server_tells = facts.iter().any(MemberFacts::names_a_previous_event);
    facts
        .iter()
        .map(|f| (f.state_key.clone(), join_time(f, server_tells)))
        .collect()
}

/// Members without a time go last in both directions.
fn sort_by_join<T>(rows: &mut [(Option<u64>, String, T)], newest: bool) {
    rows.sort_by(|a, b| {
        let by_time = match (a.0, b.0) {
            (Some(a), Some(b)) if newest => b.cmp(&a),
            (Some(a), Some(b)) => a.cmp(&b),
            (a, b) => b.is_some().cmp(&a.is_some()),
        };
        by_time.then_with(|| a.1.cmp(&b.1))
    });
}

/// The joined members ordered by when they joined, from the local store.
pub(crate) fn members_by_join(
    bridge: &RustClient,
    room_id: String,
    newest: bool,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room = joined_room(&client, &room_id)?;
    let own_id = client.user_id().map(|u| u.to_owned());
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let action = async move {
        let members = room.members_no_sync(RoomMemberships::JOIN).await;
        let events = room.get_state_events(StateEventType::RoomMember).await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let ok = members.is_ok() && events.is_ok();
        let times = join_times(events.unwrap_or_default().into_iter().filter_map(|ev| match ev {
            RawAnySyncOrStrippedState::Sync(ev) => Some(ev.json().get().to_owned()),
            RawAnySyncOrStrippedState::Stripped(_) => None,
        }));
        let mut rows: Vec<_> = members
            .unwrap_or_default()
            .into_iter()
            .map(|member| {
                let user = member.user_id().to_string();
                (times.get(&user).map(|t| t.0), user, member)
            })
            .collect();
        sort_by_join(&mut rows, newest);
        let total = rows.len();
        let rows: Vec<serde_json::Value> = rows
            .iter()
            .take(JOIN_ORDER_CAP)
            .map(|(at, user, member)| json!({
                "user_id": user,
                "display_name": member.display_name().unwrap_or_default(),
                "avatar_url": member.avatar_url().map(|a| a.to_string()).unwrap_or_default(),
                "membership": "joined",
                "power_level": power_level_int(member.power_level()),
                "ambiguous": member.name_ambiguous(),
                "is_own": Some(member.user_id()) == own_id.as_deref(),
                "joined_at_ms": at,
                "joined_exact": times.get(user).is_some_and(|t| t.1),
            }))
            .collect();
        enqueue_terminal_routed(&terminal, None, None, json!({
            "type": "room_members_by_join",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "room_id": room_id,
            "ok": ok,
            "newest": newest,
            "total": total,
            "members": rows,
        }));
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
        async fn check(&self, user: &UserId) -> Check {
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

    fn run(fake: &Fake, names: &[&str]) -> Outcome {
        tokio::runtime::Runtime::new().unwrap().block_on(withdraw_all(fake, &users(names)))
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
        assert_eq!(invited_only(r#"{"membership":"invite"}"#), Check::Invited);
        for other in ["join", "leave", "ban", "knock", "something"] {
            let content = format!(r#"{{"membership":"{other}"}}"#);
            assert_eq!(invited_only(&content), Check::NotInvited, "{other}");
        }
        for unknown in ["", "{}", r#"{"membership":7}"#] {
            assert_eq!(invited_only(unknown), Check::Failed("unknown"), "{unknown}");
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
        let out = run(&fake, &["alice", "bob"]);
        assert_eq!(out.failed.iter().map(|f| f.1).collect::<Vec<_>>(), ["rate_limited"; 2]);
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
    fn a_lost_connection_fails_the_rest_without_asking_for_each() {
        let mut fake = Fake::default();
        for user in ["a", "b", "c", "d", "e"] {
            fake = fake.checks(user, &[Check::Failed("network")]);
        }
        let out = run(&fake, &["a", "b", "c", "d", "e"]);
        assert_eq!(out.failed.len(), 5);
        assert_eq!(fake.log(), ["check a", "check b", "check c"]);
    }

    #[test]
    fn a_run_over_the_client_checks_waits_and_kicks_only_the_invited() {
        use matrix_sdk::ruma::room_id;
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use wiremock::matchers::{body_partial_json, method, path_regex};
        use wiremock::{Mock, ResponseTemplate};

        let room = room_id!("!invites:example.org");
        let dir = std::env::temp_dir()
            .join(format!("lightning-withdraw-invites-{}", std::process::id()));
        let bridge = RustClient::new(dir).expect("bridge");
        let server = bridge.runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            server.sync_joined_room(&client, room).await;
            for (user, membership) in [("alice", "invite"), ("bob", "join"), ("carol", "invite")] {
                Mock::given(method("GET"))
                    .and(path_regex(format!("/state/m.room.member/.*{user}")))
                    .respond_with(ResponseTemplate::new(200)
                        .set_body_json(json!({ "membership": membership })))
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
            "@alice:example.org", "@bob:example.org", "@carol:example.org", "@alice:example.org",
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

    fn event(user: &str, ts: u64, unsigned: serde_json::Value) -> String {
        json!({ "state_key": user, "origin_server_ts": ts, "unsigned": unsigned,
                "content": { "membership": "join" } }).to_string()
    }

    #[test]
    fn a_later_name_change_is_not_taken_for_the_join() {
        let times = join_times([
            event("@invited:x", 10, json!({ "replaces_state": "$i",
                "prev_content": { "membership": "invite" } })),
            event("@renamed:x", 20, json!({ "replaces_state": "$j",
                "prev_content": { "membership": "join" } })),
            event("@unknown:x", 30, json!({ "replaces_state": "$k" })),
            event("@first:x", 40, json!({})),
        ].into_iter());
        assert_eq!(times["@invited:x"], (10, true));
        assert_eq!(times["@renamed:x"], (20, false));
        assert_eq!(times["@unknown:x"], (30, false));
        assert_eq!(times["@first:x"], (40, true));
    }

    #[test]
    fn a_server_that_names_no_earlier_event_proves_no_join_date() {
        let bare = json!({ "state_key": "@b:x", "origin_server_ts": 2,
                           "content": { "membership": "join" } }).to_string();
        let times = join_times([event("@a:x", 1, json!({ "age": 5 })), bare].into_iter());
        assert_eq!(times["@a:x"], (1, false));
        assert_eq!(times["@b:x"], (2, false));
    }

    #[test]
    fn the_join_order_runs_both_ways_and_keeps_undated_members_last() {
        let rows = || vec![
            (Some(2), "b".to_owned(), ()), (None, "z".to_owned(), ()),
            (Some(3), "c".to_owned(), ()), (Some(2), "a".to_owned(), ()),
        ];
        let names = |rows: Vec<(Option<u64>, String, ())>| {
            rows.into_iter().map(|r| r.1).collect::<Vec<_>>()
        };
        let mut newest = rows();
        sort_by_join(&mut newest, true);
        assert_eq!(names(newest), ["c", "a", "b", "z"]);
        let mut oldest = rows();
        sort_by_join(&mut oldest, false);
        assert_eq!(names(oldest), ["a", "b", "c", "z"]);
    }
}
