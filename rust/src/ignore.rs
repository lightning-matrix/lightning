
use std::sync::Arc;

use matrix_sdk::{
    config::RequestConfig,
    ruma::{
        api::{
            client::{
                reporting::report_user,
                room::{report_content, report_room},
            },
            error::ErrorKind,
            FeatureFlag, Metadata, SupportedVersions,
        },
        events::ignored_user_list::IgnoredUserListEventContent, EventId, RoomId,
        UserId,
    },
};
use serde_json::json;

use crate::rooms::{classify_room_error, joined_room, require_client};
use crate::{opoutcome, RustClient};

/// Reports run on the room-action pool (joined during sign-out): bounded.
const REPORT_REQUEST_TIMEOUT: std::time::Duration = std::time::Duration::from_secs(15);

pub(crate) fn set_user_ignored(
    bridge: &RustClient,
    user_id: String,
    ignored: bool,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let target = UserId::parse(user_id.trim())
        .map_err(|_| "invalid user id".to_owned())?
        .to_owned();
    if client.user_id() == Some(target.as_ref()) {
        return Err("you cannot ignore yourself".to_owned());
    }
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let action = async move {
        let result = if ignored {
            client.account().ignore_user(&target).await
        } else {
            client.account().unignore_user(&target).await
        };
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, category) = match result {
            Ok(()) => (true, ""),
            Err(err) => (false, classify_room_error(&err.to_string())),
        };
        crate::enqueue_terminal_routed(&terminal, None, None, json!({
            "type": "ignore_user_result",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "user_id": target.to_string(),
            "ignored": ignored,
            "ok": ok,
            "category": category,
        }));
    };
    if !bridge.spawn_correlated_action_emitting(
        opoutcome::Family::Identity, op_id, action) {
        return Err("the operation queue is busy".to_owned());
    }
    Ok(())
}

/// The ignore list as stored, without a request.
pub(crate) async fn stored_ignored_users(client: &matrix_sdk::Client) -> Vec<String> {
    client
        .account()
        .account_data::<IgnoredUserListEventContent>()
        .await
        .ok()
        .flatten()
        .and_then(|raw| raw.deserialize().ok())
        .map(|content| content.ignored_users.keys().map(ToString::to_string).collect())
        .unwrap_or_default()
}

pub(crate) fn list_ignored_users(bridge: &RustClient, op_id: u64) -> Result<(), String> {
    let client = require_client(bridge)?;
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let action = async move {
        let content = client
            .account()
            .account_data::<IgnoredUserListEventContent>()
            .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        match content {
            Ok(raw) => {
                let users: Vec<String> = raw
                    .and_then(|c| c.deserialize().ok())
                    .map(|content| {
                        content
                            .ignored_users
                            .keys()
                            .map(ToString::to_string)
                            .collect()
                    })
                    .unwrap_or_default();
                crate::enqueue_terminal_routed(&terminal, None, None, json!({
                    "type": "ignored_users_list",
                    "op_id": op_id,
                    "lifecycle": lifecycle,
                    "ok": true,
                    "users": users,
                }));
            }
            Err(err) => {
                crate::enqueue_terminal_routed(&terminal, None, None, json!({
                    "type": "ignored_users_list",
                    "op_id": op_id,
                    "lifecycle": lifecycle,
                    "ok": false,
                    "category": classify_room_error(&err.to_string()),
                    "users": [],
                }));
            }
        }
    };
    if !bridge.spawn_correlated_action_emitting(
        opoutcome::Family::Identity, op_id, action) {
        return Err("the operation queue is busy".to_owned());
    }
    Ok(())
}

/// Reports must never be resent automatically: a lost answer may hide an
/// accepted POST. Classification uses the structured HTTP status/errcode.
fn report_request_config() -> RequestConfig {
    RequestConfig::new().disable_retry()
}

fn report_failure_category(
    http: &matrix_sdk::HttpError,
    unsupported_on_missing: bool,
) -> &'static str {
    let http = match http {
        matrix_sdk::HttpError::Cached(inner) => inner.as_ref(),
        other => other,
    };
    if let Some(api) = http.as_client_api_error() {
        let status = api.status_code.as_u16();
        let unrecognized =
            matches!(api.error_kind(), Some(ErrorKind::Unrecognized));
        if status == 404 || status == 405 || unrecognized {
            if unsupported_on_missing {
                return "unsupported";
            }
            if unrecognized {
                return "unrecognized";
            }
            if status == 404 {
                return "not_found";
            }
        }
        if status == 429 {
            return "rate_limited";
        }
        if status >= 500 {
            return "uncertain";
        }
        if (400..500).contains(&status) {
            return "forbidden";
        }
        return "uncertain";
    }
    // A gateway/proxy answer, a lost connection or an unreadable body.
    "uncertain"
}

fn report_result_payload(
    event_type: &str,
    op_id: u64,
    lifecycle: u64,
    id_key: &str,
    id: String,
    ok: bool,
    category: String,
) -> serde_json::Value {
    let mut payload = json!({
        "type": event_type,
        "op_id": op_id,
        "lifecycle": lifecycle,
        "ok": ok,
        "category": category,
    });
    if let Some(map) = payload.as_object_mut() {
        map.insert(id_key.to_owned(), json!(id));
    }
    payload
}

pub(crate) fn report_room(
    bridge: &RustClient,
    room_id: String,
    reason: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room_id = RoomId::parse(room_id.trim()).map_err(|_| "invalid room id".to_owned())?;
    let room = client.get_room(&room_id).ok_or_else(|| "unknown room".to_owned())?;
    let reason = reason.trim().to_owned();
    if reason.is_empty() {
        return Err("reason required".to_owned());
    }
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let action = async move {
        let request = report_room::v3::Request::new(room.room_id().to_owned(), reason);
        let result = tokio::time::timeout(
            REPORT_REQUEST_TIMEOUT,
            client.send(request).with_request_config(report_request_config()),
        )
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, category) = match result {
            Ok(Ok(_)) => (true, ""),
            Ok(Err(err)) => (false, report_failure_category(&err, true)),
            Err(_) => (false, "uncertain"),
        };
        crate::enqueue_terminal_routed(&terminal, None, None, report_result_payload(
            "report_room_result", op_id, lifecycle, "room_id",
            room.room_id().to_string(), ok, category.to_owned()));
    };
    if !bridge.spawn_scoped_correlated_action(
        "report_room", opoutcome::Family::Rooms, op_id, lifecycle, action) {
        return Err("the operation queue is busy".to_owned());
    }
    Ok(())
}

pub(crate) fn report_user(
    bridge: &RustClient,
    user_id: String,
    reason: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let target = UserId::parse(user_id.trim())
        .map_err(|_| "invalid user id".to_owned())?
        .to_owned();
    let reason = reason.trim().to_owned();
    if reason.is_empty() {
        return Err("reason required".to_owned());
    }
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let user = target.to_string();
    let action = async move {
        let result = tokio::time::timeout(
            REPORT_REQUEST_TIMEOUT,
            client
                .send(report_user::v3::Request::new(target, reason))
                .with_request_config(report_request_config()),
        )
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, category) = match result {
            Ok(Ok(_)) => (true, ""),
            Ok(Err(err)) => (false, report_failure_category(&err, true)),
            Err(_) => (false, "uncertain"),
        };
        crate::enqueue_terminal_routed(&terminal, None, None, report_result_payload(
            "report_user_result", op_id, lifecycle, "user_id",
            user, ok, category.to_owned()));
    };
    if !bridge.spawn_scoped_correlated_action(
        "report_user", opoutcome::Family::Rooms, op_id, lifecycle, action) {
        return Err("the operation queue is busy".to_owned());
    }
    Ok(())
}

pub(crate) fn report_message(
    bridge: &RustClient,
    room_id: String,
    event_id: String,
    reason: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let room = joined_room(&client, &room_id)?;
    let event_id = EventId::parse(event_id.trim())
        .map_err(|_| "invalid event id".to_owned())?
        .to_owned();
    let reason = {
        let trimmed = reason.trim();
        if trimmed.is_empty() { None } else { Some(trimmed.to_owned()) }
    };
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let action = async move {
        let mut request = report_content::v3::Request::new(
            room.room_id().to_owned(),
            event_id.clone(),
        );
        request.reason = reason;
        let result = tokio::time::timeout(
            REPORT_REQUEST_TIMEOUT,
            client.send(request).with_request_config(report_request_config()),
        )
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (ok, category) = match result {
            Ok(Ok(_)) => (true, ""),
            Ok(Err(err)) => (false, report_failure_category(&err, false)),
            Err(_) => (false, "uncertain"),
        };
        crate::enqueue_terminal_routed(&terminal, None, None, json!({
            "type": "report_message_result",
            "op_id": op_id,
            "lifecycle": lifecycle,
            "room_id": room.room_id().to_string(),
            "event_id": event_id.to_string(),
            "ok": ok,
            "category": category,
        }));
    };
    if !bridge.spawn_scoped_correlated_action(
        "report_message", opoutcome::Family::Rooms, op_id, lifecycle, action) {
        return Err("the operation queue is busy".to_owned());
    }
    Ok(())
}

/// Which reporting endpoints the server advertises. Never sends a report.
pub(crate) fn probe_report_support(bridge: &RustClient) -> Result<(), String> {
    let client = require_client(bridge)?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let (room, user) = match tokio::time::timeout(
            REPORT_REQUEST_TIMEOUT,
            client.supported_versions(),
        )
        .await
        {
            Ok(Ok(versions)) => report_support_from(&versions),
            _ => (false, false),
        };
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        crate::enqueue(&events, json!({
            "type": "report_support",
            "lifecycle": lifecycle,
            "room": room,
            "user": user,
        }));
    });
    Ok(())
}

fn report_support_from(sv: &SupportedVersions) -> (bool, bool) {
    let room = report_room::v3::Request::PATH_BUILDER.is_supported(sv)
        || sv.features.contains(&FeatureFlag::from("org.matrix.msc4151"));
    let user = report_user::v3::Request::PATH_BUILDER.is_supported(sv)
        || sv.features.contains(&FeatureFlag::from("org.matrix.msc4260"));
    (room, user)
}

#[cfg(test)]
mod tests {
    use std::io::{Read, Write};
    use std::net::{TcpListener, TcpStream};
    use std::sync::atomic::{AtomicUsize, Ordering};
    use std::sync::{Arc, Mutex};
    use std::thread;

    use matrix_sdk::{
        authentication::matrix::MatrixSession,
        ruma::{event_id, room_id, user_id, OwnedDeviceId, OwnedUserId},
        Client, SessionMeta, SessionTokens,
    };

    use super::{
        report_failure_category, report_request_config, report_result_payload,
        report_support_from,
    };

    use matrix_sdk::ruma::api::client::{
        reporting::report_user,
        room::{report_content, report_room},
    };
    use matrix_sdk::ruma::api::SupportedVersions;
    use std::collections::BTreeMap;

    fn versions(list: &[&str], features: &[&str]) -> SupportedVersions {
        let versions = list.iter().map(|v| (*v).to_owned()).collect::<Vec<_>>();
        let mut enabled = BTreeMap::new();
        for feature in features {
            enabled.insert((*feature).to_owned(), true);
        }
        SupportedVersions::from_parts(&versions, &enabled)
    }

    #[test]
    fn report_support_reads_stable_versions() {
        assert_eq!(report_support_from(&versions(&["v1.13"], &[])), (true, false));
        assert_eq!(report_support_from(&versions(&["v1.14"], &[])), (true, true));
        assert_eq!(report_support_from(&versions(&["v1.11"], &[])), (false, false));
    }

    #[test]
    fn report_support_reads_unstable_features() {
        assert_eq!(
            report_support_from(&versions(&["v1.11"], &["org.matrix.msc4260"])),
            (false, true));
        assert_eq!(
            report_support_from(&versions(&["v1.11"], &["org.matrix.msc4151"])),
            (true, false));
    }

    #[derive(Clone, Copy)]
    enum Reply {
        TransientThenOk,
        Forbidden,
        Unsupported,
        LostOnce,
    }

    fn read_request_line(stream: &mut TcpStream) -> String {
        let mut buf = Vec::new();
        let mut chunk = [0u8; 4096];
        let head_end = loop {
            let n = stream.read(&mut chunk).unwrap_or(0);
            if n == 0 {
                return String::new();
            }
            buf.extend_from_slice(&chunk[..n]);
            if let Some(pos) = buf.windows(4).position(|w| w == b"\r\n\r\n") {
                break pos + 4;
            }
        };
        let head = String::from_utf8_lossy(&buf[..head_end]).to_string();
        let length = head
            .lines()
            .find_map(|line| {
                line.to_ascii_lowercase()
                    .strip_prefix("content-length:")
                    .map(|v| v.trim().parse::<usize>().unwrap_or(0))
            })
            .unwrap_or(0);
        while buf.len() < head_end + length {
            let n = stream.read(&mut chunk).unwrap_or(0);
            if n == 0 {
                break;
            }
            buf.extend_from_slice(&chunk[..n]);
        }
        head.lines().next().unwrap_or("").to_owned()
    }

    fn respond(stream: &mut TcpStream, status: &str, payload: &str) {
        let response = format!(
            "HTTP/1.1 {status}\r\nContent-Type: application/json\r\n\
             Connection: close\r\nContent-Length: {}\r\n\r\n{}",
            payload.len(),
            payload
        );
        let _ = stream.write_all(response.as_bytes());
        let _ = stream.flush();
    }

    fn serve(script: Reply) -> (String, Arc<AtomicUsize>, Arc<Mutex<Vec<String>>>) {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind loopback");
        let addr = listener.local_addr().expect("addr");
        let reports = Arc::new(AtomicUsize::new(0));
        let lines = Arc::new(Mutex::new(Vec::new()));
        let seen = Arc::clone(&reports);
        let seen_lines = Arc::clone(&lines);
        thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(mut stream) = stream else { break };
                let seen = Arc::clone(&seen);
                let seen_lines = Arc::clone(&seen_lines);
                thread::spawn(move || {
                    let line = read_request_line(&mut stream);
                    let path = line.split_whitespace().nth(1).unwrap_or("").to_owned();
                    if path.contains("/versions") {
                        respond(
                            &mut stream,
                            "200 OK",
                            r#"{"versions":["v1.1","v1.11"]}"#,
                        );
                        return;
                    }
                    if !path.contains("/report") {
                        respond(&mut stream, "200 OK", "{}");
                        return;
                    }
                    seen_lines.lock().unwrap().push(line);
                    let n = seen.fetch_add(1, Ordering::SeqCst) + 1;
                    match script {
                        Reply::TransientThenOk if n == 1 => respond(
                            &mut stream,
                            "502 Bad Gateway",
                            r#"{"errcode":"M_UNKNOWN","error":"gateway"}"#,
                        ),
                        Reply::TransientThenOk => respond(&mut stream, "200 OK", "{}"),
                        Reply::Forbidden => respond(
                            &mut stream,
                            "403 Forbidden",
                            r#"{"errcode":"M_FORBIDDEN","error":"no"}"#,
                        ),
                        Reply::Unsupported if path.contains("/rooms/") => respond(
                            &mut stream,
                            "404 Not Found",
                            r#"{"errcode":"M_NOT_FOUND","error":"not found"}"#,
                        ),
                        Reply::Unsupported => respond(
                            &mut stream,
                            "400 Bad Request",
                            r#"{"errcode":"M_UNRECOGNIZED","error":"unrecognized"}"#,
                        ),
                        Reply::LostOnce => drop(stream),
                    }
                });
            }
        });
        (format!("http://{}", addr), reports, lines)
    }

    async fn test_client(homeserver: &str) -> Client {
        let client = Client::builder()
            .homeserver_url(homeserver)
            .build()
            .await
            .expect("client");
        let session = MatrixSession {
            meta: SessionMeta {
                user_id: OwnedUserId::try_from("@me:example.org").expect("user id"),
                device_id: OwnedDeviceId::from("TESTDEVICE"),
            },
            tokens: SessionTokens {
                access_token: "access-0".to_owned(),
                refresh_token: None,
            },
        };
        client
            .matrix_auth()
            .restore_session(session, matrix_sdk::store::RoomLoadSettings::default())
            .await
            .expect("restore");
        client
    }

    #[tokio::test]
    async fn a_transient_report_is_sent_once_and_reads_uncertain() {
        let (homeserver, reports, _) = serve(Reply::TransientThenOk);
        let client = test_client(&homeserver).await;
        let request = report_room::v3::Request::new(
            room_id!("!r:example.org").to_owned(),
            "why".to_owned(),
        );
        let error = client
            .send(request)
            .with_request_config(report_request_config())
            .await
            .expect_err("a 502 must not be retried into success");
        assert_eq!(reports.load(Ordering::SeqCst), 1);
        assert_eq!(report_failure_category(&error, true), "uncertain");
    }

    #[tokio::test]
    async fn a_lost_report_response_is_uncertain_and_not_retried() {
        let (homeserver, reports, _) = serve(Reply::LostOnce);
        let client = test_client(&homeserver).await;
        let request = report_content::v3::Request::new(
            room_id!("!r:example.org").to_owned(),
            event_id!("$e:example.org").to_owned(),
        );
        let error = client
            .send(request)
            .with_request_config(report_request_config())
            .await
            .expect_err("a dropped response must fail");
        assert_eq!(reports.load(Ordering::SeqCst), 1);
        assert_eq!(report_failure_category(&error, true), "uncertain");
    }

    #[tokio::test]
    async fn a_confirmed_refusal_stays_a_proven_failure() {
        let (homeserver, reports, _) = serve(Reply::Forbidden);
        let client = test_client(&homeserver).await;
        let request = report_room::v3::Request::new(
            room_id!("!r:example.org").to_owned(),
            "why".to_owned(),
        );
        let error = client
            .send(request)
            .with_request_config(report_request_config())
            .await
            .expect_err("403 is a refusal");
        assert_eq!(reports.load(Ordering::SeqCst), 1);
        assert_eq!(report_failure_category(&error, true), "forbidden");
    }

    #[tokio::test]
    async fn room_and_user_unsupported_endpoints_map_to_unsupported() {
        let (homeserver, reports, lines) = serve(Reply::Unsupported);
        let client = test_client(&homeserver).await;
        let room = client
            .send(report_room::v3::Request::new(
                room_id!("!r:example.org").to_owned(),
                "why".to_owned(),
            ))
            .with_request_config(report_request_config())
            .await
            .expect_err("room endpoint is absent");
        let user = client
            .send(report_user::v3::Request::new(
                user_id!("@u:example.org").to_owned(),
                "why".to_owned(),
            ))
            .with_request_config(report_request_config())
            .await
            .expect_err("user endpoint is absent");
        assert_eq!(reports.load(Ordering::SeqCst), 2);
        assert_eq!(report_failure_category(&room, true), "unsupported");
        assert_eq!(report_failure_category(&user, true), "unsupported");
        let seen = lines.lock().unwrap();
        assert!(seen.iter().any(|line| line.contains("/rooms/")
            && line.contains("/report")));
        assert!(seen.iter().any(|line| line.contains("/users/")
            && line.contains("/report")));
    }

    #[tokio::test]
    async fn a_missing_message_report_stays_not_found() {
        let (homeserver, reports, _) = serve(Reply::Unsupported);
        let client = test_client(&homeserver).await;
        let request = report_content::v3::Request::new(
            room_id!("!r:example.org").to_owned(),
            event_id!("$e:example.org").to_owned(),
        );
        let error = client
            .send(request)
            .with_request_config(report_request_config())
            .await
            .expect_err("a missing event must fail");
        assert_eq!(reports.load(Ordering::SeqCst), 1);
        assert_eq!(report_failure_category(&error, false), "not_found");
    }

    #[test]
    fn report_results_name_the_op_and_target_but_never_the_reason() {
        let room = report_result_payload(
            "report_room_result", 7, 3, "room_id", "!r:hs".to_owned(), true,
            String::new());
        assert_eq!(room["type"], "report_room_result");
        assert_eq!(room["op_id"].as_u64(), Some(7));
        assert_eq!(room["lifecycle"].as_u64(), Some(3));
        assert_eq!(room["room_id"].as_str(), Some("!r:hs"));
        assert_eq!(room["ok"].as_bool(), Some(true));
        assert!(room.get("reason").is_none());

        let user = report_result_payload(
            "report_user_result", 8, 4, "user_id", "@u:hs".to_owned(), false,
            "unsupported".to_owned());
        assert_eq!(user["user_id"].as_str(), Some("@u:hs"));
        assert_eq!(user["ok"].as_bool(), Some(false));
        assert_eq!(user["category"].as_str(), Some("unsupported"));
        assert!(user.get("reason").is_none());

        let uncertain = report_result_payload(
            "report_message_result", 9, 5, "event_id", "$e:hs".to_owned(), false,
            "uncertain".to_owned());
        assert_eq!(uncertain["ok"].as_bool(), Some(false));
        assert_eq!(uncertain["category"].as_str(), Some("uncertain"));
        assert!(uncertain.get("reason").is_none());
    }
}
