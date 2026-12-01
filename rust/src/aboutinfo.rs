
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

pub(crate) fn clear_event_cache(bridge: &RustClient, op_id: u64) -> Result<(), String> {
    let client = require_client(bridge)?;
    let events = Arc::clone(&bridge.events);
    let store_path = bridge.store_path.clone();
    bridge.spawn_room_action(async move {
        let before = {
            let path = store_path.clone();
            tokio::task::spawn_blocking(move || event_cache_disk_bytes(&path))
                .await
                .unwrap_or(0)
        };
        let ok = client.event_cache().clear_all_rooms().await.is_ok();
        enqueue(&events, json!({ "type": "event_cache_cleared", "op_id": op_id, "ok": ok }));
        // Only a cleared cache is compacted: after a failed clear the file
        // holds live data and a rewrite buys nothing.
        if ok {
            let result = compact_event_cache(&client, &store_path, before).await;
            report_compaction(&events, op_id, "event_cache", result);
        }
    });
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
