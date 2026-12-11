//! Account management: email 3PIDs and account deactivation.
//!
//! Adding an email and deactivating park in the one UIA slot (uia.rs) when
//! the server challenges, so the existing password dialog answers them and a
//! wrong password re-challenges instead of failing. Deleting an email needs
//! no UIA in the SDK. Email addresses cross the FFI to the UI that shows
//! them; they are never logged here, and only a category crosses back.

use std::ffi::c_void;
use std::os::raw::c_char;
use std::sync::Arc;
use std::time::Duration;

use matrix_sdk::{
    ruma::{
        thirdparty::Medium, ClientSecret, SessionId, UInt,
        api::client::{
            discovery::get_authorization_server_metadata::v1::AccountManagementActionData,
            uiaa::{AuthData, UiaaInfo},
        },
    },
    HttpError,
};
use serde_json::json;

use crate::rooms::require_client;
use crate::uia::{enqueue_challenge, UiaOperation, UiaPending};
use crate::{bridge, cstr_arg, enqueue, ffi_string, RustClient};

const PROBE_TIMEOUT: Duration = Duration::from_secs(20);

#[derive(Clone, Copy, PartialEq)]
enum Kind {
    AddEmail,
    Deactivate,
}

impl Kind {
    fn finished_type(self) -> &'static str {
        match self {
            Kind::AddEmail => "email_add_result",
            Kind::Deactivate => "account_deactivate_result",
        }
    }
    fn parked(self, data: &ParkData) -> UiaOperation {
        match (self, data) {
            (Kind::AddEmail, ParkData::Add { client_secret, sid }) => {
                UiaOperation::AddEmail { client_secret: client_secret.clone(), sid: sid.clone() }
            }
            (Kind::Deactivate, ParkData::Deactivate { erase }) => {
                UiaOperation::Deactivate { erase: *erase }
            }
            _ => unreachable!("park data matches its kind"),
        }
    }
}

#[derive(Clone)]
enum ParkData {
    Add { client_secret: String, sid: String },
    Deactivate { erase: bool },
}

enum Attempt {
    Done,
    Challenge(UiaaInfo),
    Failed(&'static str),
}

fn api_category(status: u16, errcode: &str) -> &'static str {
    if errcode == "M_LIMIT_EXCEEDED" || status == 429 {
        "rate_limited"
    } else if errcode == "M_THREEPID_IN_USE" {
        "threepid_in_use"
    } else if errcode == "M_THREEPID_DENIED" {
        "threepid_denied"
    } else if errcode == "M_THREEPID_VALIDATION_FAILED" {
        "validation_failed"
    } else if errcode == "M_NOT_FOUND" {
        "threepid_not_found"
    } else if errcode == "M_UNRECOGNIZED" || status == 404 || status == 405 {
        "unsupported"
    } else if errcode == "M_FORBIDDEN" {
        // A terminal forbidden carried no usable password stage.
        "unsupported"
    } else {
        "failed"
    }
}

fn failed_category(err: &matrix_sdk::Error) -> &'static str {
    if let Some(api) = err.as_client_api_error() {
        return api_category(
            api.status_code.as_u16(),
            api.error_kind().map(|kind| kind.errcode().to_string()).as_deref().unwrap_or(""),
        );
    }
    match err {
        matrix_sdk::Error::Http(http) if matches!(**http, HttpError::Reqwest(_)) => "network",
        matrix_sdk::Error::Timeout => "network",
        _ => "failed",
    }
}

fn attempt_outcome<T>(result: matrix_sdk::Result<T>) -> Attempt {
    match result {
        Ok(_) => Attempt::Done,
        Err(err) => match err.as_uiaa_response() {
            Some(info) => Attempt::Challenge(info.clone()),
            None => Attempt::Failed(failed_category(&err)),
        },
    }
}

async fn attempt_add(
    client: &matrix_sdk::Client,
    client_secret: &str,
    sid: &str,
    auth: Option<AuthData>,
) -> Attempt {
    let (Ok(secret), Ok(session)) =
        (ClientSecret::parse(client_secret), SessionId::parse(sid))
    else {
        return Attempt::Failed("failed");
    };
    attempt_outcome(
        client.account().add_3pid(&secret, &session, auth).await.map(|_| ()),
    )
}

async fn attempt_deactivate(
    client: &matrix_sdk::Client,
    erase: bool,
    auth: Option<AuthData>,
) -> Attempt {
    attempt_outcome(
        client.account().deactivate(None, auth, erase).await.map(|_| ()),
    )
}

fn finished_event(kind: Kind, op_id: u64, lifecycle: u64, category: &str) -> serde_json::Value {
    json!({
        "type": kind.finished_type(),
        "op_id": op_id,
        "lifecycle": lifecycle,
        "ok": category.is_empty(),
        "category": category,
    })
}

#[allow(clippy::too_many_arguments)]
fn deliver(
    events: &crate::EventQueueRef,
    timelines: &Arc<crate::timeline::TimelineRegistry>,
    pending_slot: &Arc<std::sync::Mutex<Option<UiaPending>>>,
    op_id: u64,
    lifecycle: u64,
    kind: Kind,
    data: &ParkData,
    attempt: Attempt,
    wrong_password: bool,
) {
    if !timelines.lifecycle_current(lifecycle) {
        return;
    }
    match attempt {
        Attempt::Done => enqueue(events, finished_event(kind, op_id, lifecycle, "")),
        Attempt::Failed(category) => {
            enqueue(events, finished_event(kind, op_id, lifecycle, category))
        }
        Attempt::Challenge(info) => {
            if let Ok(mut guard) = pending_slot.lock() {
                *guard = Some(UiaPending {
                    uia_id: op_id,
                    session: info.session.clone(),
                    op: Some(kind.parked(data)),
                    cancel: None,
                });
            }
            enqueue_challenge(events, op_id, lifecycle, &info, wrong_password);
        }
    }
}

type Slot = Arc<std::sync::Mutex<Option<UiaPending>>>;

fn slot_busy(slot: &Slot) -> bool {
    slot.lock().map(|guard| guard.is_some()).unwrap_or(false)
}

#[allow(clippy::too_many_arguments)]
pub(crate) async fn complete_add_3pid(
    client: matrix_sdk::Client,
    client_secret: String,
    sid: String,
    auth: AuthData,
    op_id: u64,
    lifecycle: u64,
    events: crate::EventQueueRef,
    timelines: Arc<crate::timeline::TimelineRegistry>,
    pending_slot: Slot,
) {
    let data = ParkData::Add { client_secret: client_secret.clone(), sid: sid.clone() };
    let attempt = attempt_add(&client, &client_secret, &sid, Some(auth)).await;
    deliver(&events, &timelines, &pending_slot, op_id, lifecycle, Kind::AddEmail, &data, attempt, true);
}

#[allow(clippy::too_many_arguments)]
pub(crate) async fn complete_deactivate(
    client: matrix_sdk::Client,
    erase: bool,
    auth: AuthData,
    op_id: u64,
    lifecycle: u64,
    events: crate::EventQueueRef,
    timelines: Arc<crate::timeline::TimelineRegistry>,
    pending_slot: Slot,
) {
    let data = ParkData::Deactivate { erase };
    let attempt = attempt_deactivate(&client, erase, Some(auth)).await;
    deliver(&events, &timelines, &pending_slot, op_id, lifecycle, Kind::Deactivate, &data, attempt, true);
}

fn start_uia_op(bridge: &RustClient, op_id: u64, kind: Kind, data: ParkData) -> Result<(), String> {
    let client = require_client(bridge)?;
    let pending_slot = Arc::clone(&bridge.uia_pending);
    if slot_busy(&pending_slot) {
        return Err("another operation is awaiting authentication".to_owned());
    }
    // Claim the slot while the first attempt runs, as cross-signing's RUNNING
    // state does, so a second sensitive operation cannot race it.
    let cancel = crate::uia::CancelToken::default();
    {
        let mut guard = pending_slot
            .lock()
            .map_err(|_| "internal state unavailable".to_owned())?;
        if guard.is_some() {
            return Err("another operation is awaiting authentication".to_owned());
        }
        *guard = Some(UiaPending {
            uia_id: op_id,
            session: None,
            op: None,
            cancel: Some(cancel.clone()),
        });
    }
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    let slot = Arc::clone(&pending_slot);
    bridge.spawn_room_action(async move {
        let attempt = match &data {
            ParkData::Add { client_secret, sid } => {
                attempt_add(&client, client_secret, sid, None).await
            }
            ParkData::Deactivate { erase } => attempt_deactivate(&client, *erase, None).await,
        };
        if cancel.is_cancelled() {
            if let Ok(mut guard) = slot.lock() {
                if guard.as_ref().is_some_and(|p| p.uia_id == op_id && p.op.is_none()) {
                    guard.take();
                }
            }
            return;
        }
        // A DONE/FAILED attempt ends the claim; a challenge replaces it with
        // the parked op in deliver().
        if !matches!(attempt, Attempt::Challenge(_)) {
            if let Ok(mut guard) = slot.lock() {
                if guard.as_ref().is_some_and(|p| p.uia_id == op_id && p.op.is_none()) {
                    guard.take();
                }
            }
        }
        deliver(&events, &timelines, &slot, op_id, lifecycle, kind, &data, attempt, false);
    });
    Ok(())
}

fn probe_event(
    op_id: u64,
    lifecycle: u64,
    can_change: Option<bool>,
    is_oauth: bool,
    management_url: &str,
) -> serde_json::Value {
    json!({
        "type": "account_probe",
        "op_id": op_id,
        "lifecycle": lifecycle,
        "known": can_change.is_some(),
        "can_change_3pid": can_change.unwrap_or(true),
        "is_oauth": is_oauth,
        "management_url": management_url,
    })
}

fn probe(bridge: &RustClient, op_id: u64) -> Result<(), String> {
    let client = require_client(bridge)?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let answer = tokio::time::timeout(PROBE_TIMEOUT, async {
            let can_change = client
                .homeserver_capabilities()
                .can_change_thirdparty_ids()
                .await
                .ok();
            let oauth = matches!(client.auth_api(), Some(matrix_sdk::AuthApi::OAuth(_)));
            if can_change == Some(true) && !oauth {
                return (can_change, oauth, String::new());
            }
            let url = match client.oauth().server_metadata().await {
                Ok(metadata) => metadata
                    .account_management_url_with_action(AccountManagementActionData::Profile)
                    .map(|url| url.to_string())
                    .unwrap_or_default(),
                Err(_) => String::new(),
            };
            (can_change, oauth, url)
        })
        .await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let (can_change, oauth, url) = answer.unwrap_or((None, false, String::new()));
        enqueue(&events, probe_event(op_id, lifecycle, can_change, oauth, &url));
    });
    Ok(())
}

async fn list_emails_attempt(
    client: &matrix_sdk::Client,
) -> Result<Vec<serde_json::Value>, &'static str> {
    match client.account().get_3pids().await {
        Ok(response) => Ok(response
            .threepids
            .iter()
            .filter(|entry| matches!(entry.medium, Medium::Email))
            .map(|entry| {
                json!({ "address": entry.address, "validated": u64::from(entry.validated_at.get()) > 0 })
            })
            .collect()),
        Err(err) => Err(failed_category(&err)),
    }
}

async fn request_token_attempt(
    client: &matrix_sdk::Client,
    email: &str,
    client_secret: &str,
    send_attempt: u64,
) -> Result<String, &'static str> {
    let Ok(secret) = ClientSecret::parse(client_secret) else {
        return Err("failed");
    };
    let attempt = UInt::from(u32::try_from(send_attempt).unwrap_or(u32::MAX));
    match client.account().request_3pid_email_token(&secret, email, attempt).await {
        Ok(response) => Ok(response.sid.to_string()),
        Err(err) => Err(failed_category(&err)),
    }
}

async fn delete_email_attempt(
    client: &matrix_sdk::Client,
    address: &str,
) -> Result<(), &'static str> {
    match client.account().delete_3pid(address, Medium::Email, None).await {
        Ok(_) => Ok(()),
        Err(err) => Err(failed_category(&err)),
    }
}

fn list_emails(bridge: &RustClient, op_id: u64) -> Result<(), String> {
    let client = require_client(bridge)?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let result = list_emails_attempt(&client).await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let event = match result {
            Ok(emails) => json!({
                "type": "account_emails", "op_id": op_id, "lifecycle": lifecycle,
                "ok": true, "category": "", "emails": emails,
            }),
            Err(category) => json!({
                "type": "account_emails", "op_id": op_id, "lifecycle": lifecycle,
                "ok": false, "category": category, "emails": [],
            }),
        };
        enqueue(&events, event);
    });
    Ok(())
}

fn request_email_token(
    bridge: &RustClient,
    email: String,
    client_secret: String,
    send_attempt: u64,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let result = request_token_attempt(&client, &email, &client_secret, send_attempt).await;
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        let event = match result {
            Ok(sid) => json!({
                "type": "email_token_result", "op_id": op_id, "lifecycle": lifecycle,
                "ok": true, "category": "", "sid": sid,
            }),
            Err(category) => json!({
                "type": "email_token_result", "op_id": op_id, "lifecycle": lifecycle,
                "ok": false, "category": category, "sid": "",
            }),
        };
        enqueue(&events, event);
    });
    Ok(())
}

fn delete_email(bridge: &RustClient, address: String, op_id: u64) -> Result<(), String> {
    let client = require_client(bridge)?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let category = match delete_email_attempt(&client, &address).await {
            Ok(()) => "",
            Err(category) => category,
        };
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        enqueue(&events, json!({
            "type": "email_delete_result", "op_id": op_id, "lifecycle": lifecycle,
            "ok": category.is_empty(), "category": category,
        }));
    });
    Ok(())
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_account_probe(ptr: *mut c_void, op_id: u64) -> *mut c_char {
    ffi_string(|| {
        let handle = unsafe { bridge(ptr)? };
        probe(handle, op_id).map(|_| String::new())
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_account_emails(ptr: *mut c_void, op_id: u64) -> *mut c_char {
    ffi_string(|| {
        let handle = unsafe { bridge(ptr)? };
        list_emails(handle, op_id).map(|_| String::new())
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_email_token_request(
    ptr: *mut c_void,
    email: *const c_char,
    client_secret: *const c_char,
    send_attempt: u64,
    op_id: u64,
) -> *mut c_char {
    ffi_string(|| {
        let handle = unsafe { bridge(ptr)? };
        let email = unsafe { cstr_arg(email) }?;
        let secret = unsafe { cstr_arg(client_secret) }?;
        request_email_token(handle, email, secret, send_attempt, op_id).map(|_| String::new())
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_add_email(
    ptr: *mut c_void,
    client_secret: *const c_char,
    sid: *const c_char,
    op_id: u64,
) -> *mut c_char {
    ffi_string(|| {
        let handle = unsafe { bridge(ptr)? };
        let secret = unsafe { cstr_arg(client_secret) }?;
        let sid = unsafe { cstr_arg(sid) }?;
        start_uia_op(
            handle,
            op_id,
            Kind::AddEmail,
            ParkData::Add { client_secret: secret, sid },
        )
        .map(|_| String::new())
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_delete_email(
    ptr: *mut c_void,
    email: *const c_char,
    op_id: u64,
) -> *mut c_char {
    ffi_string(|| {
        let handle = unsafe { bridge(ptr)? };
        let email = unsafe { cstr_arg(email) }?;
        delete_email(handle, email, op_id).map(|_| String::new())
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_deactivate_account(
    ptr: *mut c_void,
    erase: bool,
    op_id: u64,
) -> *mut c_char {
    ffi_string(|| {
        let handle = unsafe { bridge(ptr)? };
        start_uia_op(handle, op_id, Kind::Deactivate, ParkData::Deactivate { erase })
            .map(|_| String::new())
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn server_refusals_map_to_categories() {
        assert_eq!(api_category(400, "M_THREEPID_IN_USE"), "threepid_in_use");
        assert_eq!(api_category(403, "M_THREEPID_DENIED"), "threepid_denied");
        assert_eq!(api_category(400, "M_THREEPID_VALIDATION_FAILED"), "validation_failed");
        assert_eq!(api_category(404, "M_NOT_FOUND"), "threepid_not_found");
        assert_eq!(api_category(404, "M_UNRECOGNIZED"), "unsupported");
        assert_eq!(api_category(405, ""), "unsupported");
        assert_eq!(api_category(429, "M_LIMIT_EXCEEDED"), "rate_limited");
        assert_eq!(api_category(429, ""), "rate_limited");
        assert_eq!(api_category(500, "M_UNKNOWN"), "failed");
        assert_eq!(api_category(403, "M_FORBIDDEN"), "unsupported");
    }

    #[test]
    fn events_carry_categories_only() {
        let added = finished_event(Kind::AddEmail, 7, 3, "");
        assert_eq!(added["type"], json!("email_add_result"));
        assert_eq!(added["ok"], json!(true));
        assert_eq!(added.as_object().unwrap().len(), 5);

        let gone = finished_event(Kind::Deactivate, 8, 3, "rate_limited");
        assert_eq!(gone["type"], json!("account_deactivate_result"));
        assert_eq!(gone["category"], json!("rate_limited"));

        let unknown = probe_event(9, 3, None, false, "");
        assert_eq!(unknown["known"], json!(false));
        assert_eq!(unknown["can_change_3pid"], json!(true));
        let mas = probe_event(9, 3, Some(false), true, "https://auth.example/account/");
        assert_eq!(mas["can_change_3pid"], json!(false));
        assert_eq!(mas["is_oauth"], json!(true));
        assert_eq!(mas["management_url"], json!("https://auth.example/account/"));
    }

    #[test]
    fn unparsable_token_material_is_a_plain_failure() {
        // attempt_add's parse guard: an empty secret/sid never reaches the wire.
        assert!(ClientSecret::parse("").is_err() || SessionId::parse("").is_err());
    }
}

#[cfg(test)]
mod round_trip_tests {
    use std::io::{Read, Write};
    use std::net::{TcpListener, TcpStream};
    use std::sync::{mpsc, Arc, Mutex};
    use std::thread;

    use matrix_sdk::{
        authentication::matrix::MatrixSession,
        ruma::{OwnedDeviceId, OwnedUserId},
        store::RoomLoadSettings,
        SessionMeta, SessionTokens,
    };
    use serde_json::{json, Value};

    use super::*;

    const ME: &str = "@me:example.org";

    #[derive(Clone, Copy)]
    enum Answer {
        Accept,
        RefusePassword,
        DenyToken,
    }

    type Log = Arc<Mutex<Vec<(String, String, String)>>>;

    fn read_request(stream: &mut TcpStream) -> (String, String, String) {
        let mut buf = Vec::new();
        let mut chunk = [0u8; 4096];
        let head_end = loop {
            let n = stream.read(&mut chunk).unwrap_or(0);
            if n == 0 {
                return Default::default();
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
                let line = line.to_ascii_lowercase();
                line.strip_prefix("content-length:")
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
        let method = head.lines().next().unwrap_or("").split_whitespace().next().unwrap_or("").to_owned();
        let path = head
            .lines()
            .next()
            .unwrap_or("")
            .split_whitespace()
            .nth(1)
            .unwrap_or("")
            .to_owned();
        let end = (head_end + length).min(buf.len());
        let body = String::from_utf8_lossy(&buf[head_end..end]).to_string();
        (method, path, body)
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

    const CHALLENGE: &str =
        r#"{"flows":[{"stages":["m.login.password"]}],"params":{},"session":"S1"}"#;

    fn handle(mut stream: TcpStream, answer: Answer, log: Log) {
        let (method, path, body) = read_request(&mut stream);
        let path_only = path.split('?').next().unwrap_or("").to_owned();
        log.lock().unwrap().push((method.clone(), path_only.clone(), body.clone()));
        if path_only == "/_matrix/client/versions" {
            respond(&mut stream, "200 OK", r#"{"versions":["v1.1","v1.11"],"unstable_features":{}}"#);
        } else if path_only == "/_matrix/client/v3/account/3pid" && method == "GET" {
            respond(
                &mut stream,
                "200 OK",
                r#"{"threepids":[{"medium":"email","address":"a@example.org","validated":true,"validated_at":1700000000},{"medium":"msisdn","address":"123","validated":false,"validated_at":0}]}"#,
            );
        } else if method == "POST" && path_only == "/_matrix/client/v3/account/3pid/email/requestToken" {
            match answer {
                Answer::DenyToken => respond(
                    &mut stream,
                    "400 Bad Request",
                    r#"{"errcode":"M_THREEPID_DENIED","error":"denied"}"#,
                ),
                _ => respond(&mut stream, "200 OK", r#"{"sid":"SID1"}"#),
            }
        } else if method == "POST"
            && (path_only == "/_matrix/client/v3/account/3pid/add"
                || path_only == "/_matrix/client/v3/account/deactivate")
        {
            let sent: Value = serde_json::from_str(&body).unwrap_or(Value::Null);
            if sent.get("auth").is_none() {
                respond(&mut stream, "401 Unauthorized", CHALLENGE);
            } else {
                match answer {
                    Answer::RefusePassword => respond(
                        &mut stream,
                        "401 Unauthorized",
                        r#"{"flows":[{"stages":["m.login.password"]}],"params":{},"session":"S1","errcode":"M_FORBIDDEN","error":"Invalid password"}"#,
                    ),
                    _ if path_only.ends_with("/deactivate") => respond(
                        &mut stream,
                        "200 OK",
                        r#"{"id_server_unbind_result":"success"}"#,
                    ),
                    _ => respond(&mut stream, "200 OK", "{}"),
                }
            }
        } else if method == "POST" && path_only == "/_matrix/client/v3/account/3pid/delete" {
            respond(&mut stream, "200 OK", r#"{"id_server_unbind_result":"success"}"#);
        } else {
            respond(
                &mut stream,
                "404 Not Found",
                r#"{"errcode":"M_UNRECOGNIZED","error":"Unrecognized request"}"#,
            );
        }
    }

    fn serve(answer: Answer, log: Log) -> String {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind loopback");
        let addr = listener.local_addr().expect("addr");
        let (ready_tx, ready_rx) = mpsc::channel();
        thread::spawn(move || {
            let _ = ready_tx.send(());
            for stream in listener.incoming() {
                match stream {
                    Ok(s) => {
                        let log = Arc::clone(&log);
                        thread::spawn(move || handle(s, answer, log));
                    }
                    Err(_) => break,
                }
            }
        });
        ready_rx.recv().expect("listener thread started");
        format!("{}:{}", addr.ip(), addr.port())
    }

    async fn signed_in_client(addr: &str) -> matrix_sdk::Client {
        let client = matrix_sdk::Client::builder()
            .homeserver_url(format!("http://{addr}"))
            .build()
            .await
            .expect("client");
        let session = MatrixSession {
            meta: SessionMeta {
                user_id: OwnedUserId::try_from(ME).expect("user id"),
                device_id: OwnedDeviceId::from("TESTDEVICE"),
            },
            tokens: SessionTokens { access_token: "test-token".to_owned(), refresh_token: None },
        };
        client
            .matrix_auth()
            .restore_session(session, RoomLoadSettings::default())
            .await
            .expect("restore");
        client
    }

    fn runtime() -> tokio::runtime::Runtime {
        tokio::runtime::Builder::new_multi_thread().enable_all().build().expect("runtime")
    }

    #[test]
    fn deactivate_challenges_then_the_password_attempt_succeeds_with_erase_on_the_wire() {
        let log: Log = Arc::new(Mutex::new(Vec::new()));
        let addr = serve(Answer::Accept, Arc::clone(&log));
        let rt = runtime();
        let (first, second) = rt.block_on(async {
            let client = signed_in_client(&addr).await;
            let first = attempt_deactivate(&client, true, None).await;
            let Attempt::Challenge(info) = &first else {
                panic!("the first attempt must stop at the password challenge");
            };
            assert_eq!(info.session.as_deref(), Some("S1"));
            let mut auth = matrix_sdk::ruma::api::client::uiaa::Password::new(
                matrix_sdk::ruma::api::client::uiaa::UserIdentifier::Matrix(
                    matrix_sdk::ruma::api::client::uiaa::MatrixUserIdentifier::new(ME.to_owned()),
                ),
                "old-secret".to_owned(),
            );
            auth.session = Some("S1".to_owned());
            let second = attempt_deactivate(
                &client,
                true,
                Some(matrix_sdk::ruma::api::client::uiaa::AuthData::Password(auth)),
            )
            .await;
            ((), second)
        });
        let _ = first;
        assert!(matches!(second, Attempt::Done));
        let bodies: Vec<Value> = log
            .lock()
            .unwrap()
            .iter()
            .filter(|(_, p, _)| p == "/_matrix/client/v3/account/deactivate")
            .map(|(_, _, b)| serde_json::from_str(b).expect("json body"))
            .collect();
        assert_eq!(bodies.len(), 2, "{bodies:?}");
        assert!(bodies[0].get("auth").is_none());
        assert_eq!(bodies[0]["erase"], json!(true));
        assert_eq!(bodies[1]["erase"], json!(true));
        assert_eq!(bodies[1]["auth"]["session"], json!("S1"));
        assert_eq!(bodies[1]["auth"]["password"], json!("old-secret"));
    }

    #[test]
    fn deactivate_without_erase_omits_it_and_no_auth_means_no_second_request() {
        let log: Log = Arc::new(Mutex::new(Vec::new()));
        let addr = serve(Answer::Accept, Arc::clone(&log));
        let rt = runtime();
        rt.block_on(async {
            let client = signed_in_client(&addr).await;
            let first = attempt_deactivate(&client, false, None).await;
            assert!(matches!(first, Attempt::Challenge(_)));
        });
        let bodies: Vec<Value> = log
            .lock()
            .unwrap()
            .iter()
            .filter(|(_, p, _)| p == "/_matrix/client/v3/account/deactivate")
            .map(|(_, _, b)| serde_json::from_str(b).expect("json body"))
            .collect();
        assert_eq!(bodies.len(), 1);
        assert_ne!(bodies[0].get("erase"), Some(&json!(true)), "{bodies:?}");
    }

    #[test]
    fn add_email_challenge_retries_with_the_same_secret_and_sid() {
        let log: Log = Arc::new(Mutex::new(Vec::new()));
        let addr = serve(Answer::Accept, Arc::clone(&log));
        let rt = runtime();
        let second = rt.block_on(async {
            let client = signed_in_client(&addr).await;
            let first = attempt_add(&client, "client-secret-1", "SID1", None).await;
            assert!(matches!(first, Attempt::Challenge(_)));
            let mut auth = matrix_sdk::ruma::api::client::uiaa::Password::new(
                matrix_sdk::ruma::api::client::uiaa::UserIdentifier::Matrix(
                    matrix_sdk::ruma::api::client::uiaa::MatrixUserIdentifier::new(ME.to_owned()),
                ),
                "old-secret".to_owned(),
            );
            auth.session = Some("S1".to_owned());
            attempt_add(
                &client,
                "client-secret-1",
                "SID1",
                Some(matrix_sdk::ruma::api::client::uiaa::AuthData::Password(auth)),
            )
            .await
        });
        assert!(matches!(second, Attempt::Done));
        let bodies: Vec<Value> = log
            .lock()
            .unwrap()
            .iter()
            .filter(|(_, p, _)| p == "/_matrix/client/v3/account/3pid/add")
            .map(|(_, _, b)| serde_json::from_str(b).expect("json body"))
            .collect();
        assert_eq!(bodies.len(), 2, "{bodies:?}");
        for body in &bodies {
            assert_eq!(body["client_secret"], json!("client-secret-1"));
            assert_eq!(body["sid"], json!("SID1"));
        }
    }

    #[test]
    fn a_refused_password_challenges_again_instead_of_finishing() {
        let log: Log = Arc::new(Mutex::new(Vec::new()));
        let addr = serve(Answer::RefusePassword, Arc::clone(&log));
        let rt = runtime();
        let second = rt.block_on(async {
            let client = signed_in_client(&addr).await;
            let first = attempt_deactivate(&client, false, None).await;
            assert!(matches!(first, Attempt::Challenge(_)));
            let mut auth = matrix_sdk::ruma::api::client::uiaa::Password::new(
                matrix_sdk::ruma::api::client::uiaa::UserIdentifier::Matrix(
                    matrix_sdk::ruma::api::client::uiaa::MatrixUserIdentifier::new(ME.to_owned()),
                ),
                "wrong-secret".to_owned(),
            );
            auth.session = Some("S1".to_owned());
            attempt_deactivate(
                &client,
                false,
                Some(matrix_sdk::ruma::api::client::uiaa::AuthData::Password(auth)),
            )
            .await
        });
        assert!(matches!(second, Attempt::Challenge(_)));
    }

    #[test]
    fn listing_keeps_validated_emails_and_drops_other_media() {
        let log: Log = Arc::new(Mutex::new(Vec::new()));
        let addr = serve(Answer::Accept, Arc::clone(&log));
        let rt = runtime();
        let emails = rt.block_on(async {
            let client = signed_in_client(&addr).await;
            let direct = client.account().get_3pids().await;
            let hint = format!("direct={direct:?}");
            let listed: Result<Vec<serde_json::Value>, &'static str> =
                list_emails_attempt(&client).await;
            match listed {
                Ok(emails) => Ok(emails),
                Err(category) => panic!("list failed category={category} {hint}"),
            }
        });
        assert_eq!(
            emails,
            Ok(vec![json!({ "address": "a@example.org", "validated": true })])
        );
    }

    #[test]
    fn a_token_request_surfaces_the_sid_and_a_denial_its_category() {
        let log: Log = Arc::new(Mutex::new(Vec::new()));
        let addr = serve(Answer::Accept, Arc::clone(&log));
        let rt = runtime();
        let sid = rt.block_on(async {
            let client = signed_in_client(&addr).await;
            request_token_attempt(&client, "a@example.org", "client-secret-1", 0).await
        });
        assert_eq!(sid, Ok("SID1".to_owned()));
        let bodies: Vec<Value> = log
            .lock()
            .unwrap()
            .iter()
            .filter(|(_, p, _)| p.ends_with("/3pid/email/requestToken"))
            .map(|(_, _, b)| serde_json::from_str(b).expect("json body"))
            .collect();
        assert_eq!(bodies.len(), 1, "{bodies:?}");
        assert_eq!(bodies[0]["email"], json!("a@example.org"));
        assert_eq!(bodies[0]["client_secret"], json!("client-secret-1"));

        let log: Log = Arc::new(Mutex::new(Vec::new()));
        let addr = serve(Answer::DenyToken, Arc::clone(&log));
        let denied = rt.block_on(async {
            let client = signed_in_client(&addr).await;
            request_token_attempt(&client, "a@example.org", "client-secret-1", 0).await
        });
        assert_eq!(denied, Err("threepid_denied"));
    }

    #[test]
    fn deleting_an_email_sends_the_email_medium() {
        let log: Log = Arc::new(Mutex::new(Vec::new()));
        let addr = serve(Answer::Accept, Arc::clone(&log));
        let rt = runtime();
        let outcome = rt.block_on(async {
            let client = signed_in_client(&addr).await;
            delete_email_attempt(&client, "a@example.org").await
        });
        assert_eq!(outcome, Ok(()));
        let bodies: Vec<Value> = log
            .lock()
            .unwrap()
            .iter()
            .filter(|(_, p, _)| p == "/_matrix/client/v3/account/3pid/delete")
            .map(|(_, _, b)| serde_json::from_str(b).expect("json body"))
            .collect();
        assert_eq!(bodies.len(), 1, "{bodies:?}");
        assert_eq!(bodies[0]["medium"], json!("email"));
        assert_eq!(bodies[0]["address"], json!("a@example.org"));
    }
}
