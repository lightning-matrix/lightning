
use std::ffi::c_void;
use std::os::raw::c_char;
use std::path::Path;
use std::sync::Arc;
use std::time::Duration;

use serde_json::{json, Value};

use crate::rooms::require_client;
use crate::{bridge, cstr_arg, enqueue, ffi_string, RustClient};

const REQUEST_TIMEOUT: Duration = Duration::from_secs(20);
const SMALL_BODY_CAP: usize = 65_536;
const SYNC_BODY_CAP: usize = 4 * 1024 * 1024;
const ENTRY_CAP: usize = 64 * 1024;
const ENTRY_COUNT_CAP: usize = 500;

const SECRET_PREFIXES: &[&str] = &[
    "m.secret_storage.",
    "m.cross_signing.",
    "m.megolm_backup.",
    "m.dehydrated_device",
    "org.matrix.msc3814",
];

/// True when an account-data type's content must never leave this module.
/// Anything with "secret" in its name is treated the same way, so a type this
/// list has not heard of fails closed. Pure and unit-tested.
pub(crate) fn is_secret_type(event_type: &str) -> bool {
    let lower = event_type.to_ascii_lowercase();
    SECRET_PREFIXES.iter().any(|p| lower.starts_with(p)) || lower.contains("secret")
}

pub(crate) fn entries_from_events(events: &[Value]) -> (Vec<Value>, bool) {
    let mut out: Vec<Value> = Vec::new();
    let mut truncated = false;
    for event in events {
        let Some(ty) = event.get("type").and_then(Value::as_str) else {
            continue;
        };
        if out.len() >= ENTRY_COUNT_CAP {
            truncated = true;
            break;
        }
        if is_secret_type(ty) {
            out.push(json!({ "type": ty, "redacted": true, "json": "", "cut": false }));
            continue;
        }
        let content = event.get("content").cloned().unwrap_or(Value::Null);
        let mut pretty = serde_json::to_string_pretty(&content).unwrap_or_default();
        let cut = pretty.len() > ENTRY_CAP;
        if cut {
            let mut end = ENTRY_CAP;
            while !pretty.is_char_boundary(end) {
                end -= 1;
            }
            pretty.truncate(end);
        }
        out.push(json!({ "type": ty, "redacted": false, "json": pretty, "cut": cut }));
    }
    out.sort_by(|a, b| {
        a["type"].as_str().unwrap_or("").cmp(b["type"].as_str().unwrap_or(""))
    });
    (out, truncated)
}

pub(crate) fn events_from_sync(body: &Value, room_id: &str) -> Vec<Value> {
    let events = if room_id.is_empty() {
        body.pointer("/account_data/events")
    } else {
        ["join", "invite", "leave"].iter().find_map(|state| {
            body.get("rooms")
                .and_then(|r| r.get(*state))
                .and_then(|r| r.get(room_id))
                .and_then(|r| r.pointer("/account_data/events"))
        })
    };
    events.and_then(Value::as_array).cloned().unwrap_or_default()
}

pub(crate) fn sync_filter(room_id: &str) -> Value {
    // Global: a room filter naming a room id that cannot exist (Synapse treats
    // an empty `rooms` list as "no filter" on some versions, which would mean
    // every room) plus `not_rooms: ["*"]`, so the server has no room to
    // gather. The response is still capped.
    let rooms: Vec<&str> = if room_id.is_empty() { vec![] } else { vec![room_id] };
    let not_rooms: Vec<&str> = if room_id.is_empty() { vec!["*"] } else { vec![] };
    json!({
        "presence": { "types": [] },
        "account_data": { "limit": if room_id.is_empty() { 1000 } else { 0 } },
        "room": {
            "rooms": rooms,
            "not_rooms": not_rooms,
            "ephemeral": { "types": [] },
            "state": { "types": [] },
            "timeline": { "types": [], "limit": 0 },
            "account_data": { "limit": 1000 },
        },
    })
}

pub(crate) fn parse_versions(body: &Value) -> (Vec<String>, Vec<(String, bool)>) {
    let versions = body
        .get("versions")
        .and_then(Value::as_array)
        .map(|a| a.iter().filter_map(|v| v.as_str().map(str::to_owned)).collect())
        .unwrap_or_default();
    let mut features: Vec<(String, bool)> = body
        .get("unstable_features")
        .and_then(Value::as_object)
        .map(|o| {
            o.iter()
                .map(|(k, v)| (k.clone(), v.as_bool().unwrap_or(false)))
                .collect()
        })
        .unwrap_or_default();
    features.sort();
    (versions, features)
}

pub(crate) fn parse_software(body: &Value) -> (String, String) {
    let server = body.get("server");
    let text = |key: &str| {
        server
            .and_then(|s| s.get(key))
            .and_then(Value::as_str)
            .unwrap_or("")
            .chars()
            .filter(|c| !c.is_control())
            .take(120)
            .collect::<String>()
    };
    (text("name"), text("version"))
}

fn endpoint(base: &url::Url, segments: &[&str]) -> Result<url::Url, String> {
    let mut url = base.clone();
    url.set_query(None);
    url.set_fragment(None);
    url.path_segments_mut()
        .map_err(|_| "homeserver url cannot carry a path".to_owned())?
        .pop_if_empty()
        .extend(segments);
    Ok(url)
}

async fn get(
    client: &matrix_sdk::Client,
    url: url::Url,
    token: Option<String>,
    cap: usize,
) -> Result<(u16, Option<Value>), &'static str> {
    let mut request = client.http_client().get(url).timeout(REQUEST_TIMEOUT);
    if let Some(token) = token {
        request = request.header(reqwest::header::AUTHORIZATION, format!("Bearer {token}"));
    }
    let mut response = request
        .send()
        .await
        .map_err(|e| if e.is_connect() { "network" } else { "unknown" })?;
    let status = response.status().as_u16();
    let mut bytes: Vec<u8> = Vec::new();
    loop {
        match response.chunk().await {
            Ok(Some(chunk)) => {
                if bytes.len() + chunk.len() > cap {
                    return Ok((status, None));
                }
                bytes.extend_from_slice(&chunk);
            }
            Ok(None) => break,
            Err(_) => return Ok((status, None)),
        }
    }
    Ok((status, serde_json::from_slice(&bytes).ok()))
}

pub(crate) fn homeserver_info(bridge: &RustClient, op_id: u64) -> Result<(), String> {
    let client = require_client(bridge)?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let base = client.homeserver();
        let address = base.as_str().trim_end_matches('/').to_owned();
        let client_versions = match endpoint(&base, &["_matrix", "client", "versions"]) {
            Ok(url) => get(&client, url, None, SMALL_BODY_CAP).await,
            Err(_) => Err("network"),
        };
        let mut event = json!({
            "type": "homeserver_info", "op_id": op_id, "lifecycle": lifecycle,
            "address": address, "ok": false, "category": "",
            "versions": [], "features": [], "software_name": "", "software_version": "",
        });
        match client_versions {
            Ok((200, Some(body))) => {
                let (versions, features) = parse_versions(&body);
                event["ok"] = json!(true);
                event["versions"] = json!(versions);
                event["features"] = json!(features
                    .into_iter()
                    .map(|(name, on)| json!({ "name": name, "enabled": on }))
                    .collect::<Vec<_>>());
                // Best effort: most deployments answer it on the federation
                // port only, and a miss is not a failure.
                if let Ok(url) = endpoint(&base, &["_matrix", "federation", "v1", "version"]) {
                    if let Ok((200, Some(body))) = get(&client, url, None, SMALL_BODY_CAP).await {
                        let (name, version) = parse_software(&body);
                        event["software_name"] = json!(name);
                        event["software_version"] = json!(version);
                    }
                }
            }
            Ok(_) => event["category"] = json!("unavailable"),
            Err(category) => event["category"] = json!(category),
        }
        if timelines.lifecycle_current(lifecycle) {
            enqueue(&events, event);
        }
    });
    Ok(())
}

pub(crate) fn account_data_listing(
    bridge: &RustClient,
    room_id: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    if !room_id.is_empty() {
        matrix_sdk::ruma::RoomId::parse(&room_id).map_err(|_| "invalid room id".to_owned())?;
    }
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let mut event = json!({
            "type": "account_data_listing", "op_id": op_id, "lifecycle": lifecycle,
            "room_id": room_id, "ok": false, "truncated": false, "entries": [], "category": "",
        });
        let answer = async {
            let token = client.access_token().ok_or("network")?;
            let mut url =
                endpoint(&client.homeserver(), &["_matrix", "client", "v3", "sync"]).map_err(|_| "network")?;
            url.query_pairs_mut()
                .append_pair("filter", &sync_filter(&room_id).to_string())
                .append_pair("timeout", "0");
            get(&client, url, Some(token), SYNC_BODY_CAP).await
        }
        .await;
        match answer {
            Ok((200, Some(body))) => {
                let (entries, truncated) = entries_from_events(&events_from_sync(&body, &room_id));
                event["ok"] = json!(true);
                event["truncated"] = json!(truncated);
                event["entries"] = json!(entries);
            }
            Ok((200, None)) => event["category"] = json!("too_large"),
            Ok((401, _)) | Ok((403, _)) => event["category"] = json!("forbidden"),
            Ok(_) => event["category"] = json!("unavailable"),
            Err(category) => event["category"] = json!(category),
        }
        if timelines.lifecycle_current(lifecycle) {
            enqueue(&events, event);
        }
    });
    Ok(())
}

const COMPACT_BUDGET: Duration = Duration::from_secs(90);

pub(crate) fn tree_bytes(path: &Path) -> u64 {
    let Ok(meta) = std::fs::symlink_metadata(path) else {
        return 0;
    };
    if meta.is_file() {
        return meta.len();
    }
    if !meta.is_dir() {
        return 0;
    }
    let Ok(entries) = std::fs::read_dir(path) else {
        return 0;
    };
    entries.flatten().map(|entry| tree_bytes(&entry.path())).sum()
}

pub(crate) fn sqlite_family_bytes(db: &Path) -> u64 {
    let mut total = tree_bytes(db);
    for suffix in ["-wal", "-shm", "-journal"] {
        let mut name = db.as_os_str().to_owned();
        name.push(suffix);
        total += tree_bytes(Path::new(&name));
    }
    total
}

pub(crate) fn event_cache_disk_bytes(store_path: &Path) -> u64 {
    if store_path.as_os_str().is_empty() {
        return 0;
    }
    let placement = crate::cachelayout::placement_of(store_path);
    sqlite_family_bytes(&placement.event_cache.join(crate::cachelayout::EVENT_CACHE_DB))
}

pub(crate) fn media_store_disk_bytes(store_path: &Path) -> u64 {
    if store_path.as_os_str().is_empty() {
        return 0;
    }
    if matches!(crate::mediastore::active(store_path), crate::mediastore::Active::Legacy) {
        return sqlite_family_bytes(&store_path.join(crate::mediastore::MEDIA_DB));
    }
    let placement = crate::cachelayout::placement_of(store_path);
    tree_bytes(&placement.media_store.join(crate::mediastore::DIR_NAME))
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Outcome {
    Compacted,
    Unchanged,
    NotApplicable,
    Failed,
    TimedOut,
}

impl Outcome {
    pub(crate) fn as_str(self) -> &'static str {
        match self {
            Outcome::Compacted => "compacted",
            Outcome::Unchanged => "unchanged",
            Outcome::NotApplicable => "not_applicable",
            Outcome::Failed => "failed",
            Outcome::TimedOut => "timed_out",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Compaction {
    pub outcome: Outcome,
    pub before: u64,
    pub after: u64,
}

pub(crate) async fn compact<E, F, M>(
    applicable: bool,
    budget: Duration,
    before: u64,
    vacuum: F,
    measure_after: M,
) -> Compaction
where
    F: std::future::Future<Output = Result<(), E>>,
    M: FnOnce() -> u64 + Send + 'static,
{
    if !applicable {
        return Compaction { outcome: Outcome::NotApplicable, before: 0, after: 0 };
    }
    match tokio::time::timeout(budget, vacuum).await {
        Err(_) => Compaction { outcome: Outcome::TimedOut, before, after: 0 },
        Ok(result) => {
            let after = tokio::task::spawn_blocking(measure_after).await.unwrap_or(before);
            let outcome = if result.is_err() {
                Outcome::Failed
            } else if after < before {
                Outcome::Compacted
            } else {
                Outcome::Unchanged
            };
            Compaction { outcome, before, after }
        }
    }
}

pub(crate) async fn compact_event_cache(
    client: &matrix_sdk::Client,
    store_path: &Path,
    before: u64,
) -> Compaction {
    let path = store_path.to_path_buf();
    let vacuum = async {
        let state = client.event_cache_store().lock().await.map_err(|_| ())?;
        match state.as_clean() {
            Some(clean) => clean.optimize().await.map_err(|_| ()),
            None => Err(()),
        }
    };
    compact(
        !store_path.as_os_str().is_empty(),
        COMPACT_BUDGET,
        before,
        vacuum,
        move || event_cache_disk_bytes(&path),
    )
    .await
}

pub(crate) async fn compact_media_store(
    client: &matrix_sdk::Client,
    store_path: &Path,
    before: u64,
) -> Compaction {
    let path = store_path.to_path_buf();
    let on_disk = !store_path.as_os_str().is_empty()
        && crate::mediastore::active(store_path).persists();
    let vacuum = async {
        let guard = client.media_store().lock().await.map_err(|_| ())?;
        guard.optimize().await.map_err(|_| ())
    };
    compact(on_disk, COMPACT_BUDGET, before, vacuum, move || media_store_disk_bytes(&path)).await
}

pub(crate) fn report_compaction(
    events: &crate::EventQueueRef,
    op_id: u64,
    store: &str,
    result: Compaction,
) {
    enqueue(
        events,
        json!({
            "type": "cache_compacted", "op_id": op_id, "store": store,
            "outcome": result.outcome.as_str(),
            "bytes_before": result.before, "bytes_after": result.after,
        }),
    );
}

pub(crate) fn report_current_compaction(
    events: &crate::EventQueueRef,
    timelines: &crate::timeline::TimelineRegistry,
    lifecycle: u64,
    op_id: u64,
    store: &str,
    result: Compaction,
) {
    if timelines.lifecycle_current(lifecycle) {
        report_compaction(events, op_id, store, result);
    }
}

pub(crate) fn clear_event_cache(bridge: &RustClient, op_id: u64) -> Result<(), String> {
    let client = require_client(bridge)?;
    let events = Arc::clone(&bridge.events);
    let terminal = Arc::clone(&bridge.command_events);
    let timelines = Arc::clone(&bridge.timelines);
    let store_path = bridge.store_path.clone();
    let lifecycle = timelines.lifecycle();
    let action = async move {
        let before = {
            let path = store_path.clone();
            tokio::task::spawn_blocking(move || event_cache_disk_bytes(&path))
                .await
                .unwrap_or(0)
        };
        let ok = client.event_cache().clear_all_rooms().await.is_ok();
        if !timelines.lifecycle_current(lifecycle) {
            return;
        }
        crate::enqueue_terminal_routed(&terminal, None, None, json!({
            "type": "event_cache_cleared", "op_id": op_id,
            "lifecycle": lifecycle, "ok": ok,
        }));
        // Only a cleared cache is compacted: after a failed clear the file
        // holds live data and a rewrite buys nothing.
        if ok {
            let result = compact_event_cache(&client, &store_path, before).await;
            report_current_compaction(&events, &timelines, lifecycle, op_id, "event_cache", result);
        }
    };
    if !bridge.spawn_scoped_correlated_action(
        "event_cache_clear", crate::opoutcome::Family::Rooms, op_id, lifecycle, action) {
        return Err("the operation queue is busy".to_owned());
    }
    Ok(())
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_homeserver_info(ptr: *mut c_void, op_id: u64) -> *mut c_char {
    ffi_string(|| {
        let handle = unsafe { bridge(ptr)? };
        homeserver_info(handle, op_id).map(|_| String::new())
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_account_data_listing(
    ptr: *mut c_void,
    room_id: *const c_char,
    op_id: u64,
) -> *mut c_char {
    ffi_string(|| {
        let handle = unsafe { bridge(ptr)? };
        let room_id = unsafe { cstr_arg(room_id) }?;
        account_data_listing(handle, room_id, op_id).map(|_| String::new())
    })
}

const CLIENT_COUNT_CAP: usize = 64;
const CLIENT_NAME_CAP: usize = 80;
const USER_CLIENTS_QUERY_TIMEOUT: Duration = Duration::from_secs(10);

pub(crate) fn clean_client_name(name: &str) -> String {
    name.chars().filter(|c| !c.is_control()).take(CLIENT_NAME_CAP).collect::<String>().trim().to_owned()
}

pub(crate) fn user_clients(
    bridge: &RustClient,
    user_id: String,
    op_id: u64,
) -> Result<(), String> {
    let client = require_client(bridge)?;
    let uid = matrix_sdk::ruma::UserId::parse(&user_id).map_err(|_| "invalid user id".to_owned())?;
    let events = Arc::clone(&bridge.events);
    let timelines = Arc::clone(&bridge.timelines);
    let lifecycle = timelines.lifecycle();
    bridge.spawn_room_action(async move {
        let own_user = client.user_id().map(|u| u.to_owned());
        let own_device = client.device_id().map(|d| d.to_owned());
        let is_own_user = own_user.as_ref() == Some(&uid);

        // One key query for the requested profile only; the SDK keeps the
        // room's other members out of this path.
        let queried = tokio::time::timeout(
            USER_CLIENTS_QUERY_TIMEOUT,
            client.encryption().request_user_identity(&uid),
        )
        .await
        .map(|result| result.is_ok())
        .unwrap_or(false);

        let identity = client.encryption().get_user_identity(&uid).await.ok().flatten();
        let mut identity_facts = json!({ "known": identity.is_some() });
        if let Some(identity) = &identity {
            // Kept separate: local/SAS trust, owner cross-signing and a past
            // verification are different SDK predicates, not one badge.
            identity_facts["verified"] = json!(identity.is_verified());
            identity_facts["previously_verified"] =
                json!(identity.was_previously_verified());
            identity_facts["verification_violation"] =
                json!(identity.has_verification_violation());
        }

        let mut event = json!({
            "type": "user_clients", "op_id": op_id, "lifecycle": lifecycle,
            "user_id": user_id,
            "account_user_id": own_user.map(|u| u.to_string()).unwrap_or_default(),
            "is_own_user": is_own_user,
            "identity_query": if queried { "ready" } else { "failed" },
            "identity": identity_facts,
            "ok": false, "devices": [],
        });
        if let Ok(devices) = client.encryption().get_user_devices(&uid).await {
            let mut rows: Vec<Value> = devices
                .devices()
                .map(|d| {
                    json!({
                        "device_id": d.device_id().as_str(),
                        "name": d.display_name().map(clean_client_name).unwrap_or_default(),
                        "known": true,
                        "is_current": is_own_user
                            && own_device.as_ref().map(|id| id.as_str())
                                == Some(d.device_id().as_str()),
                        "verified": d.is_verified(),
                        "locally_trusted": d.is_locally_trusted(),
                        "cross_signed": d.is_cross_signed_by_owner(),
                        "verified_with_cross_signing":
                            d.is_verified_with_cross_signing(),
                    })
                })
                .collect();
            rows.sort_by(|a, b| a["device_id"].as_str().cmp(&b["device_id"].as_str()));
            rows.truncate(CLIENT_COUNT_CAP);
            event["ok"] = json!(true);
            event["devices"] = json!(rows);
        }
        if timelines.lifecycle_current(lifecycle) {
            enqueue(&events, event);
        }
    });
    Ok(())
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_user_clients(
    ptr: *mut c_void,
    user_id: *const c_char,
    op_id: u64,
) -> *mut c_char {
    ffi_string(|| {
        let handle = unsafe { bridge(ptr)? };
        let user_id = unsafe { cstr_arg(user_id) }?;
        user_clients(handle, user_id, op_id).map(|_| String::new())
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_event_cache_clear(ptr: *mut c_void, op_id: u64) -> *mut c_char {
    ffi_string(|| {
        let handle = unsafe { bridge(ptr)? };
        clear_event_cache(handle, op_id).map(|_| String::new())
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use matrix_sdk::ruma::api::client::keys::get_keys;
    use matrix_sdk::ruma::serde::Raw;
    use matrix_sdk::ruma::{device_id, TransactionId};
    use matrix_sdk::test_utils::mocks::MatrixMockServer;
    use matrix_sdk::Client;
    use matrix_sdk_base::crypto::{LocalTrust, OlmMachine};
    use std::collections::BTreeMap;

    async fn client_as_built(server: &MatrixMockServer) -> Client {
        let client = server
            .client_builder()
            .on_builder(|builder| {
                builder.with_encryption_settings(crate::encryption_settings())
            })
            .build()
            .await;
        client.encryption().wait_for_e2ee_initialization_tasks().await;
        client
    }

    fn test_bridge() -> crate::RustClient {
        crate::RustClient::new(std::path::PathBuf::new()).expect("bridge")
    }

    fn bridge_and_server() -> (crate::RustClient, MatrixMockServer) {
        let bridge = test_bridge();
        let server = bridge.runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            server.mock_query_keys().ok().mount().await;
            let client = client_as_built(&server).await;
            *bridge.client.lock().expect("client slot") = Some(client);
            server
        });
        (bridge, server)
    }

    fn client_of(bridge: &crate::RustClient) -> Client {
        bridge
            .client
            .lock()
            .expect("client slot")
            .clone()
            .expect("client")
    }

    fn request_clients(bridge: &crate::RustClient, user: &str) -> Value {
        bridge.runtime.block_on(async {
            user_clients(bridge, user.to_owned(), 7).expect("request accepted");
            let deadline =
                tokio::time::Instant::now() + std::time::Duration::from_secs(10);
            loop {
                let event = {
                    let mut queue = bridge.events.lock().expect("events");
                    let index = queue.iter().position(|line| {
                        serde_json::from_str::<Value>(line)
                            .map(|value| value["type"] == "user_clients")
                            .unwrap_or(false)
                    });
                    index.map(|index| {
                        let line = queue.remove(index).expect("queued event");
                        serde_json::from_str::<Value>(&line).expect("event json")
                    })
                };
                if let Some(event) = event {
                    return event;
                }
                assert!(
                    tokio::time::Instant::now() < deadline,
                    "no user_clients event arrived"
                );
                tokio::time::sleep(std::time::Duration::from_millis(10)).await;
            }
        })
    }

    async fn add_own_device(client: &Client, trusted: bool) {
        let user = client.user_id().expect("logged in").to_owned();
        let other_id = device_id!("OTHERDEVICE");
        let other = OlmMachine::new(&user, other_id).await;
        let keys = other
            .get_device(&user, other_id, None)
            .await
            .expect("store")
            .expect("own device")
            .as_device_keys()
            .clone();
        let mut response = get_keys::v3::Response::new();
        response.device_keys.insert(
            user.clone(),
            BTreeMap::from([(
                other_id.to_owned(),
                Raw::from_json(serde_json::value::to_raw_value(&keys).unwrap()),
            )]),
        );
        let machine = client.olm_machine_for_testing().await;
        machine
            .as_ref()
            .expect("olm machine")
            .mark_request_as_sent(&TransactionId::new(), &response)
            .await
            .expect("keys query answer accepted");
        if trusted {
            let machine = client.olm_machine_for_testing().await;
            let device = machine
                .as_ref()
                .expect("olm machine")
                .get_device(&user, other_id, None)
                .await
                .expect("store")
                .expect("second device");
            device
                .set_local_trust(LocalTrust::Verified)
                .await
                .expect("trust stored");
        }
    }

    async fn add_own_device_signed_by_an_unverified_identity(client: &Client) {
        let user = client.user_id().expect("logged in").to_owned();
        let other_id = device_id!("SIGNEDDEVICE");
        let other = OlmMachine::new(&user, other_id).await;
        let bootstrap = other.bootstrap_cross_signing(false).await.expect("bootstrap");
        let keys = bootstrap.upload_signing_keys_req;
        let device = other
            .get_device(&user, other_id, None)
            .await
            .expect("store")
            .expect("own device");
        let signed = device.verify().await.expect("signed by our self-signing key");
        let signed_keys = serde_json::to_value(&signed.signed_keys).unwrap();
        let ssk_signatures =
            signed_keys[user.as_str()][other_id.as_str()]["signatures"][user.as_str()].clone();
        let mut device_json = serde_json::to_value(device.as_device_keys()).unwrap();
        for (key_id, signature) in ssk_signatures.as_object().expect("an SSK signature") {
            device_json["signatures"][user.as_str()][key_id] = signature.clone();
        }
        let device_json = device_json.to_string();
        let cross = |key: Option<matrix_sdk_base::crypto::types::CrossSigningKey>| {
            Raw::from_json_string(serde_json::to_string(&key.expect("key")).unwrap()).unwrap()
        };
        let mut response = get_keys::v3::Response::new();
        response.device_keys.insert(
            user.clone(),
            BTreeMap::from([(
                other_id.to_owned(),
                Raw::from_json_string(device_json).unwrap(),
            )]),
        );
        response.master_keys.insert(user.clone(), cross(keys.master_key));
        response.self_signing_keys.insert(user.clone(), cross(keys.self_signing_key));
        response.user_signing_keys.insert(user.clone(), cross(keys.user_signing_key));
        let machine = client.olm_machine_for_testing().await;
        machine
            .as_ref()
            .expect("olm machine")
            .mark_request_as_sent(&TransactionId::new(), &response)
            .await
            .expect("keys query answer accepted");
    }

    async fn add_local_and_owner_signed_devices(client: &Client) {
        let user = client.user_id().expect("logged in").to_owned();
        let local_id = device_id!("OTHERDEVICE");
        let local = OlmMachine::new(&user, local_id).await;
        let local_keys = local
            .get_device(&user, local_id, None)
            .await
            .expect("store")
            .expect("local device")
            .as_device_keys()
            .clone();

        let signed_id = device_id!("SIGNEDDEVICE");
        let signed_machine = OlmMachine::new(&user, signed_id).await;
        let bootstrap = signed_machine
            .bootstrap_cross_signing(false)
            .await
            .expect("bootstrap");
        let keys = bootstrap.upload_signing_keys_req;
        let device = signed_machine
            .get_device(&user, signed_id, None)
            .await
            .expect("store")
            .expect("signed device");
        let signed = device.verify().await.expect("signed by our self-signing key");
        let signed_keys = serde_json::to_value(&signed.signed_keys).unwrap();
        let ssk_signatures =
            signed_keys[user.as_str()][signed_id.as_str()]["signatures"]
                [user.as_str()]
                .clone();
        let mut signed_json = serde_json::to_value(device.as_device_keys()).unwrap();
        for (key_id, signature) in ssk_signatures.as_object().expect("an SSK signature") {
            signed_json["signatures"][user.as_str()][key_id] = signature.clone();
        }
        let cross = |key: Option<matrix_sdk_base::crypto::types::CrossSigningKey>| {
            Raw::from_json_string(serde_json::to_string(&key.expect("key")).unwrap()).unwrap()
        };
        let mut response = get_keys::v3::Response::new();
        response.device_keys.insert(
            user.clone(),
            BTreeMap::from([
                (
                    local_id.to_owned(),
                    Raw::from_json(
                        serde_json::value::to_raw_value(&local_keys).unwrap(),
                    ),
                ),
                (
                    signed_id.to_owned(),
                    Raw::from_json_string(signed_json.to_string()).unwrap(),
                ),
            ]),
        );
        response.master_keys.insert(user.clone(), cross(keys.master_key));
        response.self_signing_keys.insert(user.clone(), cross(keys.self_signing_key));
        response.user_signing_keys.insert(user.clone(), cross(keys.user_signing_key));
        let machine = client.olm_machine_for_testing().await;
        let machine = machine.as_ref().expect("olm machine");
        machine
            .mark_request_as_sent(&TransactionId::new(), &response)
            .await
            .expect("keys query answer accepted");
        let local = machine
            .get_device(&user, local_id, None)
            .await
            .expect("store")
            .expect("local device");
        local
            .set_local_trust(LocalTrust::Verified)
            .await
            .expect("trust stored");
    }

    async fn mark_own_identity_verified(client: &Client) {
        let user = client.user_id().expect("logged in").to_owned();
        let machine = client.olm_machine_for_testing().await;
        let identity = machine
            .as_ref()
            .expect("olm machine")
            .get_identity(&user, None)
            .await
            .expect("store")
            .expect("own identity");
        let own = identity.own().expect("own identity");
        // Saves the verified latch before signing, which this fixture's account
        // has no private cross-signing key for.
        let _ = own.verify().await;
        let reread = client
            .encryption()
            .get_user_identity(&user)
            .await
            .expect("store")
            .expect("own identity");
        assert!(reread.is_verified(), "fixture: own identity verified");
    }

    fn device<'a>(event: &'a Value, id: &str) -> &'a Value {
        event["devices"]
            .as_array()
            .expect("devices")
            .iter()
            .find(|row| row["device_id"] == id)
            .unwrap_or_else(|| panic!("device {id} missing from {event}"))
    }

    #[test]
    fn the_current_device_reports_local_trust_not_cross_signing() {
        let (bridge, server) = bridge_and_server();
        let own = client_of(&bridge)
            .user_id()
            .expect("logged in")
            .to_owned()
            .to_string();
        let event = request_clients(&bridge, &own);
        drop(server);
        drop(bridge);

        assert_eq!(event["ok"], true, "{event}");
        assert_eq!(event["identity_query"], "ready");
        assert_eq!(event["is_own_user"], true);
        assert_eq!(event["account_user_id"], own.as_str());
        assert_eq!(event["identity"]["known"], false);
        assert!(
            event["identity"].get("verified").is_none(),
            "absent identity must not read as unverified: {event}"
        );

        let current = event["devices"]
            .as_array()
            .expect("devices")
            .iter()
            .find(|row| row["is_current"] == true)
            .expect("the current device is listed");
        assert_eq!(current["known"], true);
        assert_eq!(current["verified"], true, "this device is locally trusted");
        assert_eq!(current["locally_trusted"], true);
        assert_eq!(current["cross_signed"], false, "no cross-signing here");
        assert_eq!(current["verified_with_cross_signing"], false);
    }

    #[test]
    fn local_trust_is_separate_from_cross_signing_and_overall_verification() {
        let (bridge, server) = bridge_and_server();
        let client = client_of(&bridge);
        bridge
            .runtime
            .block_on(add_local_and_owner_signed_devices(&client));
        let own = client.user_id().expect("logged in").to_owned().to_string();
        let event = request_clients(&bridge, &own);
        drop(server);
        drop(bridge);

        let local = device(&event, "OTHERDEVICE");
        let signed = device(&event, "SIGNEDDEVICE");
        assert_eq!(local["is_current"], false);
        assert_eq!(signed["is_current"], false);
        // Same SDK cross-signing verdict; the local-trust fact is independent.
        assert_eq!(local["verified_with_cross_signing"], false);
        assert_eq!(signed["verified_with_cross_signing"], false);
        assert_eq!(local["locally_trusted"], true);
        assert_eq!(signed["locally_trusted"], false);
        // Overall verification follows local trust; owner signing stays apart.
        assert_eq!(local["verified"], true);
        assert_eq!(signed["verified"], false);
        assert_eq!(local["cross_signed"], false);
        assert_eq!(signed["cross_signed"], true);
    }

    #[test]
    fn another_sas_only_device_is_verified_but_not_cross_signed() {
        let (bridge, server) = bridge_and_server();
        let client = client_of(&bridge);
        bridge.runtime.block_on(add_own_device(&client, true));
        let own = client.user_id().expect("logged in").to_owned().to_string();
        let event = request_clients(&bridge, &own);
        drop(server);
        drop(bridge);

        let device = device(&event, "OTHERDEVICE");
        assert_eq!(device["is_current"], false);
        assert_eq!(device["verified"], true, "SAS local trust");
        assert_eq!(device["cross_signed"], false);
        assert_eq!(device["verified_with_cross_signing"], false);
    }

    #[test]
    fn a_cross_signed_device_under_an_unverified_owner_is_not_verified() {
        let (bridge, server) = bridge_and_server();
        let client = client_of(&bridge);
        bridge
            .runtime
            .block_on(add_own_device_signed_by_an_unverified_identity(&client));
        let own = client.user_id().expect("logged in").to_owned().to_string();
        let event = request_clients(&bridge, &own);
        drop(server);
        drop(bridge);

        assert_eq!(event["identity"]["known"], true);
        assert_eq!(event["identity"]["verified"], false);
        let device = device(&event, "SIGNEDDEVICE");
        assert_eq!(device["cross_signed"], true, "signed by our self-signing key");
        assert_eq!(device["verified"], false, "the owner identity is not trusted");
        assert_eq!(device["verified_with_cross_signing"], false);
    }

    #[test]
    fn a_verified_identity_is_reported_as_verified() {
        let (bridge, server) = bridge_and_server();
        let client = client_of(&bridge);
        bridge
            .runtime
            .block_on(add_own_device_signed_by_an_unverified_identity(&client));
        bridge.runtime.block_on(mark_own_identity_verified(&client));
        let own = client.user_id().expect("logged in").to_owned().to_string();
        let event = request_clients(&bridge, &own);
        drop(server);
        drop(bridge);

        assert_eq!(event["identity"]["known"], true);
        assert_eq!(event["identity"]["verified"], true);
        let device = device(&event, "SIGNEDDEVICE");
        assert_eq!(device["verified"], true);
        assert_eq!(device["verified_with_cross_signing"], true);
        assert_eq!(device["cross_signed"], true);
    }

    #[test]
    fn an_absent_identity_is_unknown_not_unverified() {
        let (bridge, server) = bridge_and_server();
        let event = request_clients(&bridge, "@ghost:example.org");
        drop(server);
        drop(bridge);

        assert_eq!(event["ok"], true, "{event}");
        assert_eq!(event["identity_query"], "ready");
        assert_eq!(event["is_own_user"], false);
        assert_eq!(event["identity"]["known"], false);
        assert!(
            event["identity"].get("verified").is_none(),
            "absent identity must stay unknown: {event}"
        );
        assert_eq!(event["devices"].as_array().expect("devices").len(), 0);
    }

    #[test]
    fn a_session_name_loses_control_characters_and_is_bounded() {
        assert_eq!(clean_client_name("Element\u{7}\n Web"), "Element Web");
        assert_eq!(clean_client_name(&"x".repeat(500)).chars().count(), CLIENT_NAME_CAP);
        assert_eq!(clean_client_name("  "), "");
    }

    #[test]
    fn secret_types_are_recognised_by_prefix_and_by_name() {
        for t in [
            "m.secret_storage.default_key",
            "m.secret_storage.key.abc",
            "m.cross_signing.master",
            "m.cross_signing.user_signing",
            "m.megolm_backup.v1",
            "M.Cross_Signing.Self_Signing",
            "org.example.my_secret_thing",
        ] {
            assert!(is_secret_type(t), "{t}");
        }
        for t in ["m.direct", "m.push_rules", "m.fully_read", "im.vector.setting.breadcrumbs"] {
            assert!(!is_secret_type(t), "{t}");
        }
    }

    #[test]
    fn a_secret_entry_carries_its_type_name_and_nothing_else() {
        let events = vec![
            json!({"type": "m.cross_signing.master", "content": {"encrypted": {"K": {"ciphertext": "SECRETBYTES"}}}}),
            json!({"type": "m.direct", "content": {"@a:b": ["!r:b"]}}),
        ];
        let (entries, truncated) = entries_from_events(&events);
        assert!(!truncated);
        let all = serde_json::to_string(&entries).unwrap();
        assert!(!all.contains("SECRETBYTES") && !all.contains("ciphertext"));
        let secret = entries.iter().find(|e| e["type"] == "m.cross_signing.master").unwrap();
        assert_eq!(secret["redacted"], true);
        assert_eq!(secret["json"], "");
        let direct = entries.iter().find(|e| e["type"] == "m.direct").unwrap();
        assert_eq!(direct["redacted"], false);
        assert!(direct["json"].as_str().unwrap().contains("\"@a:b\""));
    }

    #[test]
    fn entries_are_sorted_capped_and_long_json_is_cut() {
        let big = "x".repeat(ENTRY_CAP * 2);
        let (entries, _) = entries_from_events(&[
            json!({"type": "b.big", "content": {"v": big}}),
            json!({"type": "a.small", "content": {}}),
        ]);
        assert_eq!(entries[0]["type"], "a.small");
        assert_eq!(entries[1]["cut"], true);
        assert!(entries[1]["json"].as_str().unwrap().len() <= ENTRY_CAP);
        let many: Vec<Value> = (0..ENTRY_COUNT_CAP + 5)
            .map(|i| json!({"type": format!("t.{i:04}"), "content": {}}))
            .collect();
        let (entries, truncated) = entries_from_events(&many);
        assert!(truncated);
        assert_eq!(entries.len(), ENTRY_COUNT_CAP);
    }

    #[test]
    fn sync_events_come_from_global_or_the_named_room() {
        let body = json!({
            "account_data": {"events": [{"type": "m.direct", "content": {}}]},
            "rooms": {"join": {"!r:b": {"account_data": {"events": [{"type": "m.tag", "content": {}}]}}}},
        });
        assert_eq!(events_from_sync(&body, "")[0]["type"], "m.direct");
        assert_eq!(events_from_sync(&body, "!r:b")[0]["type"], "m.tag");
        assert!(events_from_sync(&body, "!other:b").is_empty());
    }

    #[test]
    fn versions_and_software_parse_and_tolerate_garbage() {
        let (v, f) = parse_versions(&json!({
            "versions": ["v1.1", "v1.11"],
            "unstable_features": {"org.b": true, "org.a": false, "org.c": "x"},
        }));
        assert_eq!(v, ["v1.1", "v1.11"]);
        assert_eq!(
            f,
            [("org.a".into(), false), ("org.b".into(), true), ("org.c".into(), false)]
        );
        assert_eq!(parse_versions(&json!("nonsense")), (vec![], vec![]));
        let (n, ver) = parse_software(&json!({"server": {"name": "Synapse", "version": "1.2\u{7}3"}}));
        assert_eq!((n.as_str(), ver.as_str()), ("Synapse", "1.23"));
        assert_eq!(parse_software(&json!({})), (String::new(), String::new()));
    }

    #[test]
    fn the_sync_filter_asks_for_account_data_only() {
        let f = sync_filter("");
        assert_eq!(f["room"]["rooms"], json!([]));
        assert_eq!(f["room"]["not_rooms"], json!(["*"]));
        assert_eq!(sync_filter("!r:b")["room"]["not_rooms"], json!([]));
        assert_eq!(f["room"]["timeline"]["limit"], 0);
        assert_eq!(sync_filter("!r:b")["room"]["rooms"], json!(["!r:b"]));
    }

    #[test]
    fn disk_sizes_count_a_database_with_its_sidecars_and_ignore_the_rest() {
        let dir = std::env::temp_dir().join(format!("lightning-sizes-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(dir.join("sub")).unwrap();
        std::fs::write(dir.join("a.sqlite3"), vec![0u8; 1000]).unwrap();
        std::fs::write(dir.join("a.sqlite3-wal"), vec![0u8; 200]).unwrap();
        std::fs::write(dir.join("a.sqlite3-shm"), vec![0u8; 30]).unwrap();
        std::fs::write(dir.join("b.sqlite3"), vec![0u8; 7]).unwrap();
        std::fs::write(dir.join("sub").join("c"), vec![0u8; 5]).unwrap();
        assert_eq!(sqlite_family_bytes(&dir.join("a.sqlite3")), 1230);
        assert_eq!(tree_bytes(&dir), 1242);
        assert_eq!(tree_bytes(&dir.join("missing")), 0);
        assert_eq!(sqlite_family_bytes(&dir.join("missing.sqlite3")), 0);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn vacuuming_the_sdk_store_shrinks_its_file_after_a_clear() {
        use matrix_sdk::media::{MediaFormat, MediaRequestParameters};
        use matrix_sdk::ruma::events::room::MediaSource;
        use matrix_sdk::ruma::OwnedMxcUri;
        use matrix_sdk::{SqliteMediaStore, SqliteStoreConfig};
        use matrix_sdk_base::media::store::{IgnoreMediaRetentionPolicy, MediaStore};

        let dir = std::env::temp_dir().join(format!("lightning-vacuum-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let store = SqliteMediaStore::open_with_config(&SqliteStoreConfig::new(&dir))
            .await
            .unwrap();
        let request = MediaRequestParameters {
            source: MediaSource::Plain(OwnedMxcUri::from("mxc://example.org/Big")),
            format: MediaFormat::File,
        };
        let payload: Vec<u8> = (0..6 * 1024 * 1024).map(|i| (i % 251) as u8).collect();
        store
            .add_media_content(&request, payload, IgnoreMediaRetentionPolicy::Yes)
            .await
            .unwrap();
        let full = tree_bytes(&dir);
        store.remove_media_content(&request).await.unwrap();
        let cleared = tree_bytes(&dir);
        let measured = dir.clone();
        let result = compact(
            true,
            Duration::from_secs(60),
            cleared,
            store.vacuum(),
            move || tree_bytes(&measured),
        )
        .await;
        assert!(full > 5 * 1024 * 1024, "the payload was not stored: {full}");
        assert_eq!(result.outcome, Outcome::Compacted, "{result:?}");
        assert!(
            result.after < full / 2,
            "vacuum did not return the space: full {full}, cleared {cleared}, after {}",
            result.after
        );
        drop(store);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[tokio::test]
    async fn compaction_outcomes_follow_the_measured_size_and_absence_is_not_failure() {
        use std::sync::atomic::{AtomicBool, Ordering};
        let budget = Duration::from_secs(5);

        let shrank = compact(true, budget, 1000, async { Ok::<(), ()>(()) }, || 100).await;
        assert_eq!(shrank, Compaction { outcome: Outcome::Compacted, before: 1000, after: 100 });

        let same = compact(true, budget, 1000, async { Ok::<(), ()>(()) }, || 1000).await;
        assert_eq!(same.outcome, Outcome::Unchanged);

        let failed = compact(true, budget, 1000, async { Err::<(), ()>(()) }, || 1000).await;
        assert_eq!(failed.outcome, Outcome::Failed);

        let polled = Arc::new(AtomicBool::new(false));
        let flag = Arc::clone(&polled);
        let none = compact(
            false,
            budget,
            0,
            async move {
                flag.store(true, Ordering::SeqCst);
                Ok::<(), ()>(())
            },
            || 7,
        )
        .await;
        assert_eq!(none, Compaction { outcome: Outcome::NotApplicable, before: 0, after: 0 });
        assert!(!polled.load(Ordering::SeqCst));
        assert_ne!(none.outcome.as_str(), "failed");

        let slow = compact(
            true,
            Duration::from_millis(20),
            1000,
            std::future::pending::<Result<(), ()>>(),
            || 1,
        )
        .await;
        assert_eq!(slow, Compaction { outcome: Outcome::TimedOut, before: 1000, after: 0 });
    }

    #[test]
    fn the_compaction_budget_is_inside_the_uis_wait() {
        assert!(COMPACT_BUDGET < Duration::from_secs(100));
    }

    #[test]
    fn endpoint_never_adds_or_escapes_a_segment() {
        let base = url::Url::parse("https://h.example/prefix/").unwrap();
        assert_eq!(
            endpoint(&base, &["_matrix", "client", "versions"]).unwrap().as_str(),
            "https://h.example/prefix/_matrix/client/versions"
        );
    }
}

#[cfg(test)]
mod profile_directory_outcome_tests {
    use std::ffi::{c_void, CStr, CString};
    use std::path::PathBuf;
    use std::time::{Duration, Instant};

    use matrix_sdk::ruma::{room_id, RoomId, UserId};
    use matrix_sdk::test_utils::mocks::{MatrixMockServer, RoomMessagesResponseTemplate};
    use serde_json::Value;

    use crate::opoutcome;

    unsafe fn take(ptr: *mut std::ffi::c_char) -> String {
        if ptr.is_null() {
            return String::new();
        }
        let text = unsafe { CStr::from_ptr(ptr) }.to_string_lossy().into_owned();
        unsafe { crate::mx_rust_free_cstring(ptr) };
        text
    }

    fn bridge(prefix: &str) -> (*mut c_void, PathBuf) {
        let dir = std::env::temp_dir().join(format!(
            "lightning-{prefix}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("store dir");
        let store = CString::new(dir.to_string_lossy().as_ref()).expect("store path");
        let handle = unsafe { crate::mx_rust_create(store.as_ptr()) };
        assert!(!handle.is_null(), "bridge handle");
        (handle, dir)
    }

    unsafe fn finish(handle: *mut c_void, dir: PathBuf) {
        let _ = unsafe { take(crate::mx_rust_shutdown_tasks(handle)) };
        unsafe { crate::mx_rust_destroy(handle) };
        let _ = std::fs::remove_dir_all(dir);
    }

    fn state(handle: *mut c_void) -> &'static crate::RustClient {
        unsafe { &*(handle as *const crate::RustClient) }
    }

    fn delivery_reserved(bridge: &crate::RustClient) -> usize {
        if let crate::LaneLookup::Lane(lane) =
            crate::terminal_delivery(&bridge.command_events)
        {
            lane.lock().map(|lane| lane.reserved()).unwrap_or(0)
        } else {
            0
        }
    }

    fn delivery_undelivered(bridge: &crate::RustClient) -> usize {
        if let crate::LaneLookup::Lane(lane) =
            crate::terminal_delivery(&bridge.command_events)
        {
            lane.lock().map(|lane| lane.undelivered()).unwrap_or(0)
        } else {
            0
        }
    }

    unsafe fn drain(handle: *mut c_void, command: bool) -> Vec<Value> {
        let mut out = Vec::new();
        loop {
            let raw = if command {
                unsafe { take(crate::mx_rust_poll_command_event(handle)) }
            } else {
                unsafe { take(crate::mx_rust_poll_event(handle)) }
            };
            if raw.is_empty() {
                return out;
            }
            out.push(serde_json::from_str(&raw).expect("queued JSON"));
        }
    }

    fn only_terminal_for(op_id: u64, events: Vec<(bool, Value)>) -> (bool, Value) {
        let mut matching = events
            .into_iter()
            .filter(|(_, value)| value["op_id"].as_u64() == Some(op_id));
        let result = matching.next().expect("missing operation terminal");
        assert!(matching.next().is_none(), "duplicate operation terminal");
        result
    }

    fn owners_finished(bridge: &crate::RustClient) -> bool {
        bridge.room_action_tasks.lock().expect("action owners")
            .iter().all(|task| task.is_finished())
    }

    #[test]
    fn duplicate_terminals_in_one_poll_are_rejected() {
        for duplicate_lane in [false, true] {
            let events = vec![
                (true, serde_json::json!({"type": "user_search_result", "op_id": 1})),
                (duplicate_lane, serde_json::json!({"type": "op_outcome", "op_id": 1})),
            ];
            assert!(std::panic::catch_unwind(|| only_terminal_for(1, events)).is_err());
        }
    }

    unsafe fn wait_any(
        handle: *mut c_void,
        what: &str,
        mut pred: impl FnMut(&Value) -> bool,
    ) -> (bool, Value) {
        let deadline = Instant::now() + Duration::from_secs(20);
        let mut observed = Vec::new();
        loop {
            observed.extend(unsafe { drain(handle, true) }.into_iter().map(|v| (true, v)));
            observed.extend(unsafe { drain(handle, false) }.into_iter().map(|v| (false, v)));
            if owners_finished(state(handle)) {
                observed.extend(unsafe { drain(handle, true) }.into_iter().map(|v| (true, v)));
                observed.extend(unsafe { drain(handle, false) }.into_iter().map(|v| (false, v)));
                let op_id = observed.iter()
                    .find(|(_, value)| pred(value))
                    .and_then(|(_, value)| value["op_id"].as_u64())
                    .unwrap_or_else(|| panic!("missing terminal for {what}"));
                return only_terminal_for(op_id, observed);
            }
            assert!(Instant::now() < deadline, "timed out waiting for {what}");
            std::thread::sleep(Duration::from_millis(20));
        }
    }

    fn wait_settled(bridge: &crate::RustClient, op_id: u64, lifecycle: u64) {
        let key = opoutcome::OperationKey::new(bridge.bridge_id, lifecycle, op_id);
        let deadline = Instant::now() + Duration::from_secs(10);
        loop {
            if bridge.completions.state(&key).is_none()
                && bridge.completions.reserved() == 0
                && delivery_reserved(bridge) == 0
                && delivery_undelivered(bridge) == 0
            {
                return;
            }
            assert!(Instant::now() < deadline, "operation {op_id} did not settle");
            std::thread::sleep(Duration::from_millis(10));
        }
    }

    fn attach_session(bridge: &crate::RustClient) -> matrix_sdk::Client {
        let client = bridge.runtime.block_on(async {
            let client = matrix_sdk::Client::builder()
                .homeserver_url("http://127.0.0.1:1")
                .build()
                .await
                .expect("test client");
            let session = matrix_sdk::authentication::matrix::MatrixSession {
                meta: matrix_sdk::SessionMeta {
                    user_id: "@alice:example.org".parse().expect("user id"),
                    device_id: "TESTDEVICE".to_owned().into(),
                },
                tokens: matrix_sdk::SessionTokens {
                    access_token: "test-access-token".to_owned(),
                    refresh_token: None,
                },
            };
            client
                .matrix_auth()
                .restore_session(session, matrix_sdk::store::RoomLoadSettings::default())
                .await
                .expect("restore test session");
            client
        });
        *bridge.client.lock().expect("client slot") = Some(client.clone());
        client
    }

    fn attach_mock(bridge: &crate::RustClient) -> MatrixMockServer {
        let (server, client) = bridge.runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            (server, client)
        });
        *bridge.client.lock().expect("client slot") = Some(client);
        server
    }

    fn attach_mock_joined(
        bridge: &crate::RustClient,
        room: &RoomId,
    ) -> MatrixMockServer {
        let (server, client) = bridge.runtime.block_on(async {
            let server = MatrixMockServer::new().await;
            let client = server.client_builder().build().await;
            let _ = server.sync_joined_room(&client, room).await;
            (server, client)
        });
        *bridge.client.lock().expect("client slot") = Some(client);
        server
    }

    #[test]
    fn the_named_reads_refuse_without_a_session_and_queue_nothing() {
        let (handle, dir) = bridge("ffi-profile-no-session");
        let room = CString::new("!room:example.org").unwrap();
        let user = CString::new("@bob:example.org").unwrap();
        let query = CString::new("test").unwrap();
        let from = CString::new("").unwrap();
        unsafe {
            assert!(take(crate::mx_rust_search_users(
                handle, query.as_ptr(), 50, 9101))
                .contains("no active Matrix session"));
            assert!(take(crate::mx_rust_get_user_profile(
                handle, user.as_ptr(), 9102))
                .contains("no active Matrix session"));
            assert!(take(crate::mx_rust_mutual_rooms(
                handle, user.as_ptr(), 9103))
                .contains("no active Matrix session"));
            assert!(take(crate::mx_rust_member_join_date(
                handle, room.as_ptr(), user.as_ptr(), 9104))
                .contains("no active Matrix session"));
            assert!(take(crate::mx_rust_room_user_recent_events(
                handle, room.as_ptr(), user.as_ptr(), from.as_ptr(), 5, 9105))
                .contains("no active Matrix session"));
            assert!(drain(handle, true).is_empty(), "a refusal queued a terminal");
            assert!(drain(handle, false).is_empty(), "a refusal queued an event");
            let bridge = state(handle);
            assert_eq!(bridge.completions.reserved(), 0);
            assert_eq!(delivery_reserved(bridge), 0);
            finish(handle, dir);
        }
    }

    #[test]
    fn invalid_arguments_refuse_before_admission() {
        let (handle, dir) = bridge("ffi-profile-invalid");
        let bridge = state(handle);
        let _client = attach_session(bridge);
        let not_user = CString::new("not-a-user").unwrap();
        let not_room = CString::new("not-a-room").unwrap();
        let room = CString::new("!missing:example.org").unwrap();
        let user = CString::new("@bob:example.org").unwrap();
        let from = CString::new("").unwrap();
        unsafe {
            assert_eq!(
                take(crate::mx_rust_get_user_profile(
                    handle, not_user.as_ptr(), 9201)),
                "error: invalid Matrix user id",
            );
            assert_eq!(
                take(crate::mx_rust_mutual_rooms(
                    handle, not_user.as_ptr(), 9202)),
                "error: invalid user id",
            );
            assert_eq!(
                take(crate::mx_rust_member_join_date(
                    handle, not_room.as_ptr(), user.as_ptr(), 9203)),
                "error: invalid room id",
            );
            assert_eq!(
                take(crate::mx_rust_room_user_recent_events(
                    handle, not_room.as_ptr(), user.as_ptr(), from.as_ptr(), 5, 9204)),
                "error: unknown or not-joined room",
            );
            assert_eq!(
                take(crate::mx_rust_member_join_date(
                    handle, room.as_ptr(), user.as_ptr(), 9205)),
                "error: unknown room",
            );
            assert!(drain(handle, true).is_empty(), "a refusal queued a terminal");
            assert!(drain(handle, false).is_empty(), "a refusal queued an event");
            assert_eq!(bridge.completions.reserved(), 0);
            assert_eq!(delivery_reserved(bridge), 0);
            finish(handle, dir);
        }
    }

    #[test]
    fn user_search_success_is_one_correlated_terminal() {
        let (handle, dir) = bridge("ffi-user-search-ok");
        let bridge = state(handle);
        let lifecycle = bridge.timelines.lifecycle();
        let server = attach_mock(bridge);
        bridge.runtime.block_on(async {
            server.mock_user_directory().ok().mount().await;
        });
        let query = CString::new("test").unwrap();
        unsafe {
            let err = take(crate::mx_rust_search_users(
                handle, query.as_ptr(), 50, 9301));
            assert!(err.is_empty(), "search refused: {err}");
            let (command, found) = wait_any(handle, "user search", |value| {
                value["type"] == "user_search_result" && value["op_id"] == 9301
            });
            assert!(command, "the typed result did not use the reserved terminal lane");
            assert_eq!(found["lifecycle"].as_u64(), Some(lifecycle));
            assert_eq!(found["ok"], true);
            assert_eq!(found["limited"], false);
            assert_eq!(found["results"].as_array().map(Vec::len), Some(1));
            assert_eq!(found["results"][0]["user_id"], "@test:example.me");
            wait_settled(bridge, 9301, lifecycle);
            drop(server);
            finish(handle, dir);
        }
    }

    #[test]
    fn user_search_backend_failure_is_one_correlated_terminal() {
        let (handle, dir) = bridge("ffi-user-search-failed");
        let bridge = state(handle);
        let lifecycle = bridge.timelines.lifecycle();
        let server = attach_mock(bridge);
        bridge.runtime.block_on(async {
            server.mock_user_directory().error500().mount().await;
        });
        let query = CString::new("test").unwrap();
        unsafe {
            let err = take(crate::mx_rust_search_users(
                handle, query.as_ptr(), 50, 9302));
            assert!(err.is_empty(), "search refused: {err}");
            let (command, found) = wait_any(handle, "user search failure", |value| {
                value["type"] == "user_search_result" && value["op_id"] == 9302
            });
            assert!(command, "the typed failure did not use the reserved terminal lane");
            assert_eq!(found["lifecycle"].as_u64(), Some(lifecycle));
            assert_eq!(found["ok"], false);
            assert!(!found["category"].as_str().unwrap_or_default().is_empty());
            wait_settled(bridge, 9302, lifecycle);
            drop(server);
            finish(handle, dir);
        }
    }

    #[test]
    fn user_profile_success_is_one_correlated_terminal() {
        let (handle, dir) = bridge("ffi-user-profile-ok");
        let bridge = state(handle);
        let lifecycle = bridge.timelines.lifecycle();
        let server = attach_mock(bridge);
        let target = UserId::parse("@bob:localhost").unwrap();
        bridge.runtime.block_on(async {
            server
                .mock_get_profile(&target)
                .ok_with_fields(vec![])
                .mount()
                .await;
        });
        let user = CString::new("@bob:localhost").unwrap();
        unsafe {
            let err = take(crate::mx_rust_get_user_profile(
                handle, user.as_ptr(), 9401));
            assert!(err.is_empty(), "profile lookup refused: {err}");
            let (command, found) = wait_any(handle, "user profile", |value| {
                value["type"] == "user_profile_result" && value["op_id"] == 9401
            });
            assert!(command, "the typed result did not use the reserved terminal lane");
            assert_eq!(found["lifecycle"].as_u64(), Some(lifecycle));
            assert_eq!(found["ok"], true);
            assert_eq!(found["user_id"], "@bob:localhost");
            wait_settled(bridge, 9401, lifecycle);
            drop(server);
            finish(handle, dir);
        }
    }

    #[test]
    fn user_profile_backend_failure_is_one_correlated_terminal() {
        let (handle, dir) = bridge("ffi-user-profile-failed");
        let bridge = state(handle);
        let lifecycle = bridge.timelines.lifecycle();
        let server = attach_mock(bridge);
        let target = UserId::parse("@bob:localhost").unwrap();
        bridge.runtime.block_on(async {
            server.mock_get_profile(&target).error500().mount().await;
        });
        let user = CString::new("@bob:localhost").unwrap();
        unsafe {
            let err = take(crate::mx_rust_get_user_profile(
                handle, user.as_ptr(), 9402));
            assert!(err.is_empty(), "profile lookup refused: {err}");
            let (command, found) = wait_any(handle, "user profile failure", |value| {
                value["type"] == "user_profile_result" && value["op_id"] == 9402
            });
            assert!(command, "the typed failure did not use the reserved terminal lane");
            assert_eq!(found["lifecycle"].as_u64(), Some(lifecycle));
            assert_eq!(found["ok"], false);
            assert!(!found["category"].as_str().unwrap_or_default().is_empty());
            wait_settled(bridge, 9402, lifecycle);
            drop(server);
            finish(handle, dir);
        }
    }

    #[test]
    fn mutual_rooms_empty_result_is_one_correlated_terminal() {
        let (handle, dir) = bridge("ffi-mutual-rooms");
        let bridge = state(handle);
        let lifecycle = bridge.timelines.lifecycle();
        let _client = attach_session(bridge);
        let user = CString::new("@bob:example.org").unwrap();
        unsafe {
            let err = take(crate::mx_rust_mutual_rooms(
                handle, user.as_ptr(), 9501));
            assert!(err.is_empty(), "mutual rooms refused: {err}");
            let (command, found) = wait_any(handle, "mutual rooms", |value| {
                value["type"] == "mutual_rooms_result" && value["op_id"] == 9501
            });
            assert!(command, "the typed result did not use the reserved terminal lane");
            assert_eq!(found["lifecycle"].as_u64(), Some(lifecycle));
            assert_eq!(found["user_id"], "@bob:example.org");
            assert_eq!(found["rooms"].as_array().map(Vec::len), Some(0));
            assert_eq!(found["complete"], true);
            wait_settled(bridge, 9501, lifecycle);
            finish(handle, dir);
        }
    }

    #[test]
    fn member_join_date_is_one_correlated_terminal() {
        let (handle, dir) = bridge("ffi-member-join-date");
        let bridge = state(handle);
        let lifecycle = bridge.timelines.lifecycle();
        let room = room_id!("!join:localhost");
        let server = attach_mock_joined(bridge, room);
        let room_arg = CString::new("!join:localhost").unwrap();
        let user = CString::new("@bob:localhost").unwrap();
        unsafe {
            let err = take(crate::mx_rust_member_join_date(
                handle, room_arg.as_ptr(), user.as_ptr(), 9601));
            assert!(err.is_empty(), "join date refused: {err}");
            let (command, found) = wait_any(handle, "member join date", |value| {
                value["type"] == "member_join_date_result" && value["op_id"] == 9601
            });
            assert!(command, "the typed result did not use the reserved terminal lane");
            assert_eq!(found["lifecycle"].as_u64(), Some(lifecycle));
            assert_eq!(found["room_id"], "!join:localhost");
            assert_eq!(found["user_id"], "@bob:localhost");
            assert!(found["joined_at_ms"].is_null());
            wait_settled(bridge, 9601, lifecycle);
            drop(server);
            finish(handle, dir);
        }
    }

    #[test]
    fn user_recent_events_empty_page_is_one_correlated_terminal() {
        let (handle, dir) = bridge("ffi-recent-empty");
        let bridge = state(handle);
        let lifecycle = bridge.timelines.lifecycle();
        let server = attach_mock_joined(bridge, room_id!("!recent:localhost"));
        bridge.runtime.block_on(async {
            server
                .mock_room_messages()
                .ok(RoomMessagesResponseTemplate::default())
                .mount()
                .await;
        });
        let room = CString::new("!recent:localhost").unwrap();
        let user = CString::new("@bob:localhost").unwrap();
        let from = CString::new("").unwrap();
        unsafe {
            let err = take(crate::mx_rust_room_user_recent_events(
                handle, room.as_ptr(), user.as_ptr(), from.as_ptr(), 5, 9701));
            assert!(err.is_empty(), "recent events refused: {err}");
            let (command, found) = wait_any(handle, "recent events", |value| {
                value["type"] == "user_recent_events" && value["op_id"] == 9701
            });
            assert!(command, "the typed result did not use the reserved terminal lane");
            assert_eq!(found["lifecycle"].as_u64(), Some(lifecycle));
            assert_eq!(found["ok"], true);
            assert_eq!(found["messages"].as_array().map(Vec::len), Some(0));
            assert_eq!(found["state"].as_array().map(Vec::len), Some(0));
            wait_settled(bridge, 9701, lifecycle);
            drop(server);
            finish(handle, dir);
        }
    }

    #[test]
    fn user_recent_events_backend_failure_is_one_correlated_terminal() {
        let (handle, dir) = bridge("ffi-recent-failed");
        let bridge = state(handle);
        let lifecycle = bridge.timelines.lifecycle();
        let server = attach_mock_joined(bridge, room_id!("!recent-failed:localhost"));
        let room = CString::new("!recent-failed:localhost").unwrap();
        let user = CString::new("@bob:localhost").unwrap();
        let from = CString::new("").unwrap();
        unsafe {
            let err = take(crate::mx_rust_room_user_recent_events(
                handle, room.as_ptr(), user.as_ptr(), from.as_ptr(), 5, 9702));
            assert!(err.is_empty(), "recent events refused: {err}");
            let (command, found) = wait_any(handle, "recent events failure", |value| {
                value["type"] == "user_recent_events" && value["op_id"] == 9702
            });
            assert!(command, "the typed failure did not use the reserved terminal lane");
            assert_eq!(found["lifecycle"].as_u64(), Some(lifecycle));
            assert_eq!(found["ok"], false);
            wait_settled(bridge, 9702, lifecycle);
            drop(server);
            finish(handle, dir);
        }
    }

    #[test]
    fn a_late_result_after_lifecycle_change_is_not_delivered() {
        let (handle, dir) = bridge("ffi-recent-late");
        let bridge = state(handle);
        let server = attach_mock_joined(bridge, room_id!("!recent-late:localhost"));
        bridge.runtime.block_on(async {
            server
                .mock_room_messages()
                .ok(RoomMessagesResponseTemplate::default()
                    .with_delay(Duration::from_millis(300)))
                .mount()
                .await;
        });
        let room = CString::new("!recent-late:localhost").unwrap();
        let user = CString::new("@bob:localhost").unwrap();
        let from = CString::new("").unwrap();
        unsafe {
            let err = take(crate::mx_rust_room_user_recent_events(
                handle, room.as_ptr(), user.as_ptr(), from.as_ptr(), 5, 9801));
            assert!(err.is_empty(), "recent events refused: {err}");
            bridge.timelines.advance_lifecycle();
            let deadline = Instant::now() + Duration::from_secs(5);
            loop {
                if bridge.completions.reserved() == 0
                    && delivery_reserved(bridge) == 0
                    && delivery_undelivered(bridge) == 0
                    && owners_finished(bridge)
                {
                    break;
                }
                assert!(Instant::now() < deadline, "stale operation did not settle");
                std::thread::sleep(Duration::from_millis(20));
            }
            assert!(drain(handle, true).is_empty(), "a stale result queued a terminal");
            assert!(drain(handle, false).is_empty(), "a stale result queued an event");
            drop(server);
            finish(handle, dir);
        }
    }

    unsafe fn wait_room_terminal(
        handle: *mut c_void,
        what: &str,
        mut pred: impl FnMut(&Value) -> bool,
    ) -> (bool, Value) {
        let deadline = Instant::now() + Duration::from_secs(20);
        let mut observed = Vec::new();
        loop {
            for command in [true, false] {
                observed.extend(unsafe { drain(handle, command) }
                    .into_iter().map(|value| (command, value)));
            }
            if let Some((command, found)) = observed.iter()
                .find(|(_, value)| pred(value)).cloned()
            {
                let bridge = state(handle);
                let tasks = std::mem::take(
                    &mut *bridge.room_action_tasks.lock().expect("tasks"));
                bridge.runtime.block_on(async {
                    for task in tasks {
                        tokio::time::timeout(Duration::from_secs(20), task)
                            .await.expect("action timeout").expect("action task");
                    }
                });
                for command in [true, false] {
                    observed.extend(unsafe { drain(handle, command) }
                        .into_iter().map(|value| (command, value)));
                }
                let op_id = found["op_id"].as_u64().expect("operation id");
                let terminals = observed.iter().filter(|(_, value)| {
                    value["op_id"].as_u64() == Some(op_id)
                        && match value["type"].as_str() {
                            Some("room_members") => value["partial"] != true,
                            Some("room_member_check" | "room_own_permissions" | "op_outcome") => true,
                            _ => false,
                        }
                }).count();
                assert_eq!(terminals, 1, "duplicate terminal for {what}: {observed:?}");
                return (command, found);
            }
            assert!(Instant::now() < deadline, "timed out waiting for {what}");
            std::thread::sleep(Duration::from_millis(20));
        }
    }

    #[test]
    fn the_room_reads_refuse_without_a_session_and_queue_nothing() {
        let (handle, dir) = bridge("ffi-room-read-no-session");
        let room = CString::new("!room:example.org").unwrap();
        let users = CString::new("[\"@bob:example.org\"]").unwrap();
        unsafe {
            assert!(take(crate::mx_rust_room_members(
                handle, room.as_ptr(), 9901))
                .contains("no active Matrix session"));
            assert!(take(crate::mx_rust_room_member_check(
                handle, room.as_ptr(), users.as_ptr(), 9902))
                .contains("no active Matrix session"));
            assert!(take(crate::mx_rust_room_own_permissions(
                handle, room.as_ptr(), 9903))
                .contains("no active Matrix session"));
            assert!(drain(handle, true).is_empty(), "a refusal queued a terminal");
            assert!(drain(handle, false).is_empty(), "a refusal queued an event");
            let bridge = state(handle);
            assert_eq!(bridge.completions.reserved(), 0);
            assert_eq!(delivery_reserved(bridge), 0);
            finish(handle, dir);
        }
    }

    #[test]
    fn unknown_rooms_refuse_before_admission() {
        let (handle, dir) = bridge("ffi-room-read-unknown");
        let bridge = state(handle);
        let _client = attach_session(bridge);
        let room = CString::new("!missing:example.org").unwrap();
        let users = CString::new("[\"@bob:example.org\"]").unwrap();
        unsafe {
            assert_eq!(
                take(crate::mx_rust_room_members(handle, room.as_ptr(), 9911)),
                "error: unknown or not-joined room",
            );
            assert_eq!(
                take(crate::mx_rust_room_member_check(
                    handle, room.as_ptr(), users.as_ptr(), 9912)),
                "error: unknown or not-joined room",
            );
            assert_eq!(
                take(crate::mx_rust_room_own_permissions(
                    handle, room.as_ptr(), 9913)),
                "error: unknown room",
            );
            assert!(drain(handle, true).is_empty(), "a refusal queued a terminal");
            assert!(drain(handle, false).is_empty(), "a refusal queued an event");
            assert_eq!(bridge.completions.reserved(), 0);
            assert_eq!(delivery_reserved(bridge), 0);
            finish(handle, dir);
        }
    }

    #[test]
    fn room_members_success_is_one_correlated_terminal() {
        let (handle, dir) = bridge("ffi-room-members-ok");
        let bridge = state(handle);
        let lifecycle = bridge.timelines.lifecycle();
        let room = room_id!("!members:localhost");
        let server = attach_mock_joined(bridge, room);
        bridge.runtime.block_on(async {
            server.mock_get_members().ok(vec![]).mount().await;
        });
        let room_arg = CString::new("!members:localhost").unwrap();
        unsafe {
            let err = take(crate::mx_rust_room_members(
                handle, room_arg.as_ptr(), 9921));
            assert!(err.is_empty(), "members refused: {err}");
            let (command, found) = wait_room_terminal(handle, "room members", |value| {
                value["type"] == "room_members"
                    && value["op_id"] == 9921
                    && value["partial"] != true
            });
            assert!(command, "the typed result did not use the reserved terminal lane");
            assert_eq!(found["lifecycle"].as_u64(), Some(lifecycle));
            assert_eq!(found["ok"], true);
            assert_eq!(found["room_id"], "!members:localhost");
            wait_settled(bridge, 9921, lifecycle);
            drop(server);
            finish(handle, dir);
        }
    }

    #[test]
    fn room_members_backend_failure_is_one_correlated_terminal() {
        let (handle, dir) = bridge("ffi-room-members-failed");
        let bridge = state(handle);
        let lifecycle = bridge.timelines.lifecycle();
        let room = room_id!("!members-failed:localhost");
        let server = attach_mock_joined(bridge, room);
        bridge.runtime.block_on(async {
            server.mock_get_members().error_unrecognized().mount().await;
        });
        let room_arg = CString::new("!members-failed:localhost").unwrap();
        unsafe {
            let err = take(crate::mx_rust_room_members(
                handle, room_arg.as_ptr(), 9931));
            assert!(err.is_empty(), "members refused: {err}");
            let (command, found) = wait_room_terminal(handle, "room members failure", |value| {
                value["type"] == "room_members"
                    && value["op_id"] == 9931
                    && value["partial"] != true
            });
            assert!(command, "the typed failure did not use the reserved terminal lane");
            assert_eq!(found["lifecycle"].as_u64(), Some(lifecycle));
            assert_eq!(found["ok"], false);
            assert!(!found["category"].as_str().unwrap_or_default().is_empty());
            wait_settled(bridge, 9931, lifecycle);
            drop(server);
            finish(handle, dir);
        }
    }

    #[test]
    fn room_member_check_success_is_one_correlated_terminal() {
        let (handle, dir) = bridge("ffi-member-check-ok");
        let bridge = state(handle);
        let lifecycle = bridge.timelines.lifecycle();
        let server = attach_mock_joined(bridge, room_id!("!check:localhost"));
        let room_arg = CString::new("!check:localhost").unwrap();
        let users = CString::new("[\"@ada:example.org\"]").unwrap();
        unsafe {
            let err = take(crate::mx_rust_room_member_check(
                handle, room_arg.as_ptr(), users.as_ptr(), 9941));
            assert!(err.is_empty(), "member check refused: {err}");
            let (command, found) = wait_room_terminal(handle, "member check", |value| {
                value["type"] == "room_member_check" && value["op_id"] == 9941
            });
            assert!(command, "the typed result did not use the reserved terminal lane");
            assert_eq!(found["lifecycle"].as_u64(), Some(lifecycle));
            assert_eq!(found["room_id"], "!check:localhost");
            wait_settled(bridge, 9941, lifecycle);
            drop(server);
            finish(handle, dir);
        }
    }

    #[test]
    fn own_permissions_success_is_one_correlated_terminal() {
        let (handle, dir) = bridge("ffi-own-permissions-ok");
        let bridge = state(handle);
        let lifecycle = bridge.timelines.lifecycle();
        let server = attach_mock_joined(bridge, room_id!("!permissions:localhost"));
        let room_arg = CString::new("!permissions:localhost").unwrap();
        unsafe {
            let err = take(crate::mx_rust_room_own_permissions(
                handle, room_arg.as_ptr(), 9951));
            assert!(err.is_empty(), "permissions refused: {err}");
            let (command, found) = wait_room_terminal(handle, "own permissions", |value| {
                value["type"] == "room_own_permissions" && value["op_id"] == 9951
            });
            assert!(command, "the typed result did not use the reserved terminal lane");
            assert_eq!(found["lifecycle"].as_u64(), Some(lifecycle));
            assert_eq!(found["room_id"], "!permissions:localhost");
            wait_settled(bridge, 9951, lifecycle);
            drop(server);
            finish(handle, dir);
        }
    }

    #[test]
    fn a_room_read_result_after_a_lifecycle_change_is_not_delivered() {
        use std::io::{Read, Write};
        use std::net::TcpListener;

        use matrix_sdk::authentication::matrix::MatrixSession;
        use matrix_sdk::ruma::api::client::sync::sync_events::v5;
        use matrix_sdk::ruma::events::AnySyncStateEvent;
        use matrix_sdk::ruma::serde::Raw;
        use matrix_sdk::store::RoomLoadSettings;
        use matrix_sdk_base::RequestedRequiredStates;
        use serde_json::json;

        fn raw_state(value: Value) -> Raw<AnySyncStateEvent> {
            Raw::from_json_string(value.to_string()).expect("raw state")
        }

        let room = room_id!("!late-read:example.org");
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind loopback");
        let addr = listener.local_addr().expect("addr");
        std::thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(mut stream) = stream else { break };
                std::thread::spawn(move || {
                    let mut buf = Vec::new();
                    let mut chunk = [0u8; 4096];
                    while !buf.windows(4).any(|w| w == b"\r\n\r\n") {
                        match stream.read(&mut chunk) {
                            Ok(0) | Err(_) => return,
                            Ok(n) => buf.extend_from_slice(&chunk[..n]),
                        }
                    }
                    let head = String::from_utf8_lossy(&buf).to_string();
                    let path = head.split_whitespace().nth(1).unwrap_or("").to_owned();
                    let (status, body) = if path.starts_with("/_matrix/client/versions") {
                        ("200 OK", r#"{"versions":["v1.1","v1.11"]}"#)
                    } else if path.contains("/state/m.room.member/") {
                        std::thread::sleep(Duration::from_millis(500));
                        ("200 OK", r#"{"membership":"join"}"#)
                    } else {
                        ("200 OK", "{}")
                    };
                    let response = format!(
                        "HTTP/1.1 {status}\r\nContent-Type: application/json\r\n\
                         Connection: close\r\nContent-Length: {}\r\n\r\n{body}",
                        body.len()
                    );
                    let _ = stream.write_all(response.as_bytes());
                });
            }
        });
        let homeserver = format!("http://{addr}");
        let rt = tokio::runtime::Runtime::new().expect("runtime");
        let client = rt.block_on(async {
            let client = matrix_sdk::Client::builder()
                .homeserver_url(&homeserver)
                .build()
                .await
                .expect("client");
            client
                .matrix_auth()
                .restore_session(
                    MatrixSession {
                        meta: matrix_sdk::SessionMeta {
                            user_id: "@me:example.org".parse().expect("user id"),
                            device_id: "TESTDEVICE".into(),
                        },
                        tokens: matrix_sdk::SessionTokens {
                            access_token: "t".to_owned(),
                            refresh_token: None,
                        },
                    },
                    RoomLoadSettings::default(),
                )
                .await
                .expect("restore");
            let create = json!({
                "type": "m.room.create", "state_key": "", "sender": "@me:example.org",
                "event_id": "$create", "origin_server_ts": 1_700_000_000_000u64,
                "content": { "room_version": "11", "creator": "@me:example.org" },
            });
            let member = json!({
                "type": "m.room.member", "state_key": "@me:example.org",
                "sender": "@me:example.org", "event_id": "$m0",
                "origin_server_ts": 1_700_000_000_000u64,
                "content": { "membership": "join", "displayname": "Me" },
            });
            let mut response = v5::Response::new("pos-1".to_owned());
            let mut entry = v5::response::Room::default();
            entry.required_state = vec![raw_state(create), raw_state(member)];
            response.rooms.insert(room.to_owned(), entry);
            client
                .process_sliding_sync_test_helper(
                    &response, &RequestedRequiredStates::default())
                .await
                .expect("sync processed");
            client
        });
        let (handle, dir) = bridge("ffi-room-read-late");
        let bridge = state(handle);
        *bridge.client.lock().expect("client slot") = Some(client);
        let room_arg = CString::new("!late-read:example.org").unwrap();
        let users = CString::new("[\"@ada:example.org\"]").unwrap();
        unsafe {
            let err = take(crate::mx_rust_room_member_check(
                handle, room_arg.as_ptr(), users.as_ptr(), 9961));
            assert!(err.is_empty(), "member check refused: {err}");
            bridge.timelines.advance_lifecycle();
            let deadline = Instant::now() + Duration::from_secs(10);
            loop {
                if bridge.completions.reserved() == 0
                    && delivery_reserved(bridge) == 0
                    && delivery_undelivered(bridge) == 0
                {
                    break;
                }
                assert!(Instant::now() < deadline, "stale operation did not settle");
                std::thread::sleep(Duration::from_millis(20));
            }
            let stale = drain(handle, true)
                .into_iter()
                .chain(drain(handle, false))
                .any(|value| value["type"] == "room_member_check");
            assert!(!stale, "a stale result queued a terminal");
            finish(handle, dir);
        }
        drop(rt);
    }
}
