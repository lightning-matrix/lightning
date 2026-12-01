//! Feasibility spike for the reviewed SQLCipher connection-key hook and the
//! schema-agnostic whole-database copy (PJ-EHM-09). Nothing here ships a
//! migration: the tests prove the pinned SDK can key every pool/reopen
//! connection and that a closed plain store set can be copied without a
//! re-login or a schema rewrite.

use std::{
    fs,
    path::{Path, PathBuf},
    sync::atomic::{AtomicU64, Ordering},
};

use matrix_sdk::{
    attachment::AttachmentConfig,
    media::MediaRequestParameters,
    ruma::{DeviceId, RoomId, UserId},
    Client,
};
use matrix_sdk_base::{
    crypto::{
        store::types::{Changes, DeviceChanges},
        CollectStrategy, DeviceData, EncryptionSettings, LocalTrust, OlmMachine,
    },
    media::{
        store::{IgnoreMediaRetentionPolicy, MediaStore},
        UniqueKey as _,
    },
    store::{DependentQueuedRequestKind, QueuedRequestKind},
    StateStore, StateStoreDataKey, StateStoreDataValue,
};
use matrix_sdk_sqlite::{
    copy_plain_database_to_encrypted, MigrationError, SqliteMediaStore, SqliteStateStore,
    SqliteStoreConfig, STATE_STORE_DATABASE_NAME,
};
use rusqlite::Connection;

static NEXT: AtomicU64 = AtomicU64::new(0);

// The keyed cases need the SQLCipher build selected by the default feature.
fn enabled() -> bool {
    cfg!(feature = "sqlcipher")
}

fn scratch(tag: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!(
        "lightning-store-hook-{tag}-{}-{}",
        std::process::id(),
        NEXT.fetch_add(1, Ordering::Relaxed)
    ));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).expect("scratch directory");
    dir
}

struct Scratch(PathBuf);

impl Scratch {
    fn new(tag: &str) -> Self {
        Self(scratch(tag))
    }

    fn join(&self, name: &str) -> PathBuf {
        self.0.join(name)
    }
}

impl Drop for Scratch {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn fixed_key(byte: u8) -> [u8; 32] {
    [byte; 32]
}

fn key_literal(key: &[u8; 32]) -> String {
    let hex: String = key.iter().map(|byte| format!("{byte:02x}")).collect();
    format!("\"x'{hex}'\"")
}

fn plain_header(path: &Path) -> bool {
    fs::read(path).is_ok_and(|bytes| bytes.starts_with(b"SQLite format 3\0"))
}

fn contains(haystack: &[u8], needle: &[u8]) -> bool {
    haystack
        .windows(needle.len())
        .any(|window| window == needle)
}

fn state_value() -> StateStoreDataValue {
    StateStoreDataValue::OneTimeKeyAlreadyUploaded
}

#[tokio::test]
async fn every_pool_connection_and_reopen_is_keyed() {
    if !enabled() {
        return;
    }
    let scratch = Scratch::new("pool");
    let key = fixed_key(0x11);
    let config = SqliteStoreConfig::new(&scratch.0)
        .connection_key(Some(&key))
        .pool_max_size(8);

    let store = SqliteStateStore::open_with_config(&config).await.unwrap();
    store
        .set_kv_data(StateStoreDataKey::OneTimeKeyAlreadyUploaded, state_value())
        .await
        .unwrap();

    let mut reads = Vec::new();
    for _ in 0..16 {
        let store = store.clone();
        reads.push(tokio::spawn(async move {
            store
                .get_kv_data(StateStoreDataKey::OneTimeKeyAlreadyUploaded)
                .await
        }));
    }
    for read in reads {
        let value = read.await.unwrap().unwrap();
        assert!(matches!(
            value,
            Some(StateStoreDataValue::OneTimeKeyAlreadyUploaded)
        ));
    }

    StateStore::close(&store).await.unwrap();
    StateStore::reopen(&store).await.unwrap();
    let value = store
        .get_kv_data(StateStoreDataKey::OneTimeKeyAlreadyUploaded)
        .await
        .unwrap();
    assert!(matches!(
        value,
        Some(StateStoreDataValue::OneTimeKeyAlreadyUploaded)
    ));
    drop(store);

    let path = scratch.join(STATE_STORE_DATABASE_NAME);
    assert!(
        !plain_header(&path),
        "a keyed store kept a plaintext SQLite header"
    );
}

#[tokio::test]
async fn wrong_or_missing_key_is_refused_without_rewriting_or_creating() {
    if !enabled() {
        return;
    }
    let scratch = Scratch::new("refuse");
    let key = fixed_key(0x22);
    let config = SqliteStoreConfig::new(&scratch.0).connection_key(Some(&key));
    let store = SqliteStateStore::open_with_config(&config).await.unwrap();
    store
        .set_kv_data(StateStoreDataKey::OneTimeKeyAlreadyUploaded, state_value())
        .await
        .unwrap();
    StateStore::close(&store).await.unwrap();
    drop(store);

    let path = scratch.join(STATE_STORE_DATABASE_NAME);
    let before = fs::read(&path).unwrap();

    let wrong = SqliteStoreConfig::new(&scratch.0).connection_key(Some(&fixed_key(0x23)));
    assert!(SqliteStateStore::open_with_config(&wrong).await.is_err());
    assert_eq!(
        fs::read(&path).unwrap(),
        before,
        "a wrong key changed the keyed database"
    );

    let missing = SqliteStoreConfig::new(&scratch.0);
    assert!(SqliteStateStore::open_with_config(&missing).await.is_err());
    assert_eq!(
        fs::read(&path).unwrap(),
        before,
        "a missing key changed the keyed database"
    );

    // One unkeyed pooled connection must fail deterministically, not fall back
    // to plaintext.
    let pool = SqliteStoreConfig::new(&scratch.0)
        .build_pool_of_connections(STATE_STORE_DATABASE_NAME)
        .unwrap();
    let conn = pool.get().await.unwrap();
    let read = conn
        .interact(|conn| {
            conn.query_row("SELECT count(*) FROM sqlite_master", [], |row| {
                row.get::<_, i64>(0)
            })
        })
        .await;
    assert!(
        matches!(read, Ok(Err(_))),
        "an unkeyed connection read a keyed database: {read:?}"
    );
}

#[tokio::test]
async fn a_keyed_open_cannot_convert_a_plain_store_in_place() {
    if !enabled() {
        return;
    }
    let scratch = Scratch::new("plain-reject");
    let plain = SqliteStateStore::open_with_config(&SqliteStoreConfig::new(&scratch.0))
        .await
        .unwrap();
    plain
        .set_kv_data(StateStoreDataKey::OneTimeKeyAlreadyUploaded, state_value())
        .await
        .unwrap();
    StateStore::close(&plain).await.unwrap();
    drop(plain);

    let path = scratch.join(STATE_STORE_DATABASE_NAME);
    let before = fs::read(&path).unwrap();
    assert!(before.starts_with(b"SQLite format 3\0"));
    let keyed = SqliteStoreConfig::new(&scratch.0).connection_key(Some(&fixed_key(0x33)));
    assert!(SqliteStateStore::open_with_config(&keyed).await.is_err());
    assert_eq!(
        fs::read(&path).unwrap(),
        before,
        "a failed keyed open changed plaintext bytes"
    );
}

#[test]
fn copy_preserves_metadata_and_refuses_a_plaintext_or_open_source() {
    if !enabled() {
        return;
    }
    let scratch = Scratch::new("metadata");
    let source = scratch.join("source.sqlite3");
    let destination = scratch.join("destination.sqlite3");
    let key = fixed_key(0x44);
    let marker = b"migration-marker-5f3a";

    {
        let conn = Connection::open(&source).unwrap();
        conn.execute_batch(
            "PRAGMA auto_vacuum = FULL;
             PRAGMA page_size = 4096;
             CREATE TABLE probe(v BLOB);
             INSERT INTO probe VALUES('migration-marker-5f3a');
             PRAGMA user_version = 7;
             PRAGMA application_id = 424242;",
        )
        .unwrap();
    }
    let source_before = fs::read(&source).unwrap();

    copy_plain_database_to_encrypted(
        &source,
        &destination,
        &matrix_sdk_sqlite::ConnectionKey::new(&key),
    )
    .unwrap();

    assert!(
        !plain_header(&destination),
        "the copy kept a plaintext SQLite header"
    );
    assert!(
        !contains(&fs::read(&destination).unwrap(), marker),
        "plaintext row survived the copy"
    );
    assert_eq!(
        fs::read(&source).unwrap(),
        source_before,
        "the copy changed the source"
    );

    {
        let conn = Connection::open(&destination).unwrap();
        conn.execute_batch(&format!("PRAGMA key = {};", key_literal(&key)))
            .unwrap();
        let value: String = conn
            .query_row("SELECT v FROM probe", [], |row| row.get(0))
            .unwrap();
        assert_eq!(value.as_bytes(), &marker[..]);
        let user_version: i64 = conn
            .query_row("PRAGMA user_version", [], |row| row.get(0))
            .unwrap();
        assert_eq!(user_version, 7);
        let application_id: i64 = conn
            .query_row("PRAGMA application_id", [], |row| row.get(0))
            .unwrap();
        assert_eq!(application_id, 424242);
        let auto_vacuum: i64 = conn
            .query_row("PRAGMA auto_vacuum", [], |row| row.get(0))
            .unwrap();
        assert_eq!(auto_vacuum, 1);
        let integrity: String = conn
            .query_row("PRAGMA integrity_check", [], |row| row.get(0))
            .unwrap();
        assert_eq!(integrity, "ok");
    }

    assert!(matches!(
        copy_plain_database_to_encrypted(
            &source,
            &destination,
            &matrix_sdk_sqlite::ConnectionKey::new(&key)
        ),
        Err(MigrationError::DestinationExists(_))
    ));

    let open_source = scratch.join("open.sqlite3");
    let conn = Connection::open(&open_source).unwrap();
    conn.execute_batch(
        "PRAGMA journal_mode = WAL;
         PRAGMA wal_autocheckpoint = 0;
         CREATE TABLE pending(v BLOB);
         INSERT INTO pending VALUES(zeroblob(200000));",
    )
    .unwrap();
    let wal = PathBuf::from(format!("{}-wal", open_source.display()));
    assert!(fs::metadata(&wal).is_ok_and(|metadata| metadata.len() > 0));
    let refused = copy_plain_database_to_encrypted(
        &open_source,
        &scratch.join("open-copy.sqlite3"),
        &matrix_sdk_sqlite::ConnectionKey::new(&key),
    );
    assert!(matches!(refused, Err(MigrationError::OpenWal(_))));
    drop(conn);
}

#[cfg(unix)]
#[test]
fn copy_refuses_a_dangling_destination_symlink() {
    if !enabled() {
        return;
    }
    let scratch = Scratch::new("destination-symlink");
    let source = scratch.join("source.sqlite3");
    let destination = scratch.join("destination.sqlite3");
    let target = scratch.join("unrelated.sqlite3");
    {
        let conn = Connection::open(&source).unwrap();
        conn.execute_batch("CREATE TABLE probe(v); INSERT INTO probe VALUES(42);")
            .unwrap();
    }
    std::os::unix::fs::symlink(&target, &destination).unwrap();

    let result = copy_plain_database_to_encrypted(
        &source,
        &destination,
        &matrix_sdk_sqlite::ConnectionKey::new(&fixed_key(0x45)),
    );

    assert!(matches!(result, Err(MigrationError::DestinationExists(_))));
    assert_eq!(fs::read_link(&destination).unwrap(), target);
    assert!(!target.exists());
}

#[test]
fn copy_failure_cleans_only_its_reserved_destination() {
    if !enabled() {
        return;
    }
    let scratch = Scratch::new("destination-ownership");
    let source = scratch.join("source.sqlite3");
    let destination = scratch.join("destination.sqlite3");
    let invalid_source = b"this is not a SQLite database";
    let existing_destination = b"preserve the existing destination";
    fs::write(&source, invalid_source).unwrap();
    fs::write(&destination, existing_destination).unwrap();
    let key = matrix_sdk_sqlite::ConnectionKey::new(&fixed_key(0x46));

    assert!(matches!(
        copy_plain_database_to_encrypted(&source, &destination, &key),
        Err(MigrationError::DestinationExists(_))
    ));
    assert_eq!(
        fs::read(&destination).unwrap().as_slice(),
        existing_destination
    );
    fs::remove_file(&destination).unwrap();

    assert!(copy_plain_database_to_encrypted(&source, &destination, &key).is_err());
    assert!(!destination.exists());
    assert_eq!(fs::read(&source).unwrap().as_slice(), invalid_source);
}

#[derive(Clone, Debug, PartialEq)]
struct PreservedState {
    device_keys: Vec<(String, String)>,
    custom_value: Option<Vec<u8>>,
    olm_sessions: Vec<String>,
    cross_signing: (Option<String>, Option<String>, Option<String>),
    tracked_users: Vec<String>,
    tracked_device: Option<String>,
    megolm_sessions: Vec<String>,
    queued_requests: Vec<String>,
    dependent_links: Vec<(String, String, String)>,
    attachment_cache_key: Option<String>,
    attachment_bytes: Vec<u8>,
}

/// Read every category through the pinned SDK's public APIs. Nothing here
/// touches a crypto table or serializes a pickle.
async fn capture_preserved_state(
    client: &Client,
    room_id: &RoomId,
    peer_curve: &str,
    tracked: &UserId,
    custom_key: &str,
) -> PreservedState {
    let (
        mut device_keys,
        custom_value,
        mut olm_sessions,
        cross_signing,
        mut tracked_users,
        tracked_device,
        mut megolm_sessions,
    ) = {
        let guard = client.olm_machine_for_testing().await;
        let machine = guard.as_ref().expect("olm machine");
        let device_keys: Vec<(String, String)> = machine
            .store()
            .get_own_device()
            .await
            .unwrap()
            .keys()
            .iter()
            .map(|(id, key)| (id.to_string(), key.to_base64()))
            .collect();
        let custom_value = machine.store().get_custom_value(custom_key).await.unwrap();
        let olm_sessions: Vec<String> = machine
            .store()
            .get_sessions(peer_curve)
            .await
            .unwrap()
            .unwrap_or_default()
            .iter()
            .map(|session| session.session_id.to_string())
            .collect();
        let export = machine
            .export_cross_signing_keys()
            .await
            .unwrap()
            .unwrap_or_default();
        let cross_signing = (
            export.master_key.clone(),
            export.self_signing_key.clone(),
            export.user_signing_key.clone(),
        );
        let tracked_users: Vec<String> = machine
            .store()
            .load_tracked_users()
            .await
            .unwrap()
            .iter()
            .map(|user| user.user_id.to_string())
            .collect();
        let tracked_device = machine
            .store()
            .get_user_devices(tracked)
            .await
            .unwrap()
            .values()
            .find_map(|device| device.curve25519_key())
            .map(|key| key.to_base64());
        let megolm_sessions: Vec<String> = machine
            .store()
            .export_room_keys(|_| true)
            .await
            .unwrap()
            .iter()
            .map(|key| key.session_id.clone())
            .collect();
        (
            device_keys,
            custom_value,
            olm_sessions,
            cross_signing,
            tracked_users,
            tracked_device,
            megolm_sessions,
        )
    };
    device_keys.sort();
    olm_sessions.sort();
    tracked_users.sort();
    megolm_sessions.sort();

    let requests = client
        .state_store()
        .load_send_queue_requests(room_id)
        .await
        .unwrap();
    let mut queued_requests: Vec<String> = requests
        .iter()
        .map(|request| request.transaction_id.to_string())
        .collect();
    queued_requests.sort();
    let mut media_request = None;
    let mut attachment_cache_key = None;
    for request in &requests {
        if let QueuedRequestKind::MediaUpload { cache_key, .. } = &request.kind {
            attachment_cache_key = Some(format!(
                "{}_{}",
                cache_key.source.unique_key(),
                cache_key.format.unique_key()
            ));
            media_request = Some(cache_key.clone());
        }
    }
    let mut dependent_links: Vec<(String, String, String)> = client
        .state_store()
        .load_dependent_queued_requests(room_id)
        .await
        .unwrap()
        .iter()
        .filter_map(|dependent| match &dependent.kind {
            DependentQueuedRequestKind::FinishUpload { file_upload, .. } => Some((
                dependent.own_transaction_id.to_string(),
                dependent.parent_transaction_id.to_string(),
                file_upload.to_string(),
            )),
            _ => None,
        })
        .collect();
    dependent_links.sort();

    let attachment_bytes = match &media_request {
        Some(request) => client
            .media_store()
            .lock()
            .await
            .unwrap()
            .get_media_content(request)
            .await
            .unwrap()
            .unwrap_or_default(),
        None => Vec::new(),
    };

    PreservedState {
        device_keys,
        custom_value,
        olm_sessions,
        cross_signing,
        tracked_users,
        tracked_device,
        megolm_sessions,
        queued_requests,
        dependent_links,
        attachment_cache_key,
        attachment_bytes,
    }
}

fn check_preserved(source: &PreservedState, restored: &PreservedState) -> Result<(), &'static str> {
    if restored.device_keys != source.device_keys || restored.device_keys.is_empty() {
        return Err("account device identity");
    }
    if restored.custom_value != source.custom_value
        || restored
            .custom_value
            .as_deref()
            .is_none_or(<[u8]>::is_empty)
    {
        return Err("custom crypto value");
    }
    if restored.olm_sessions != source.olm_sessions || restored.olm_sessions.is_empty() {
        return Err("Olm session");
    }
    if restored.cross_signing != source.cross_signing
        || restored.cross_signing.0.is_none()
        || restored.cross_signing.1.is_none()
        || restored.cross_signing.2.is_none()
    {
        return Err("cross-signing secret");
    }
    if restored.tracked_users != source.tracked_users
        || restored.tracked_users.is_empty()
        || restored.tracked_device != source.tracked_device
        || restored.tracked_device.is_none()
    {
        return Err("tracked user identity");
    }
    if restored.megolm_sessions != source.megolm_sessions || restored.megolm_sessions.is_empty() {
        return Err("Megolm session");
    }
    if restored.queued_requests != source.queued_requests || restored.queued_requests.is_empty() {
        return Err("pending send queue request");
    }
    if restored.dependent_links != source.dependent_links || restored.dependent_links.is_empty() {
        return Err("dependent send queue link");
    }
    if restored.attachment_cache_key != source.attachment_cache_key
        || restored.attachment_cache_key.is_none()
    {
        return Err("attachment cache key");
    }
    if restored.attachment_bytes != source.attachment_bytes || restored.attachment_bytes.is_empty()
    {
        return Err("attachment bytes");
    }
    Ok(())
}

#[test]
fn omitting_each_preserved_category_is_detected() {
    let baseline = PreservedState {
        device_keys: vec![("ed25519:DEVICE".to_owned(), "device-key".to_owned())],
        custom_value: Some(vec![1, 2, 3]),
        olm_sessions: vec!["olm-session".to_owned()],
        cross_signing: (
            Some("master-seed".to_owned()),
            Some("self-signing-seed".to_owned()),
            Some("user-signing-seed".to_owned()),
        ),
        tracked_users: vec!["@peer:localhost".to_owned()],
        tracked_device: Some("peer-curve-key".to_owned()),
        megolm_sessions: vec!["megolm-session".to_owned()],
        queued_requests: vec!["upload-txn".to_owned()],
        dependent_links: vec![(
            "event-txn".to_owned(),
            "upload-txn".to_owned(),
            "upload-txn".to_owned(),
        )],
        attachment_cache_key: Some("file_key".to_owned()),
        attachment_bytes: vec![7, 8, 9],
    };
    assert!(check_preserved(&baseline, &baseline).is_ok());

    let mut restored = baseline.clone();
    restored.device_keys.clear();
    assert_eq!(
        check_preserved(&baseline, &restored),
        Err("account device identity")
    );

    let mut restored = baseline.clone();
    restored.custom_value = None;
    assert_eq!(
        check_preserved(&baseline, &restored),
        Err("custom crypto value")
    );

    let mut restored = baseline.clone();
    restored.olm_sessions.clear();
    assert_eq!(check_preserved(&baseline, &restored), Err("Olm session"));

    let mut restored = baseline.clone();
    restored.cross_signing.1 = None;
    assert_eq!(
        check_preserved(&baseline, &restored),
        Err("cross-signing secret")
    );

    let mut restored = baseline.clone();
    restored.tracked_device = None;
    assert_eq!(
        check_preserved(&baseline, &restored),
        Err("tracked user identity")
    );

    let mut restored = baseline.clone();
    restored.megolm_sessions.clear();
    assert_eq!(check_preserved(&baseline, &restored), Err("Megolm session"));

    let mut restored = baseline.clone();
    restored.queued_requests.clear();
    assert_eq!(
        check_preserved(&baseline, &restored),
        Err("pending send queue request")
    );

    let mut restored = baseline.clone();
    restored.dependent_links.clear();
    assert_eq!(
        check_preserved(&baseline, &restored),
        Err("dependent send queue link")
    );

    let mut restored = baseline.clone();
    restored.attachment_cache_key = None;
    assert_eq!(
        check_preserved(&baseline, &restored),
        Err("attachment cache key")
    );

    let mut restored = baseline.clone();
    restored.attachment_bytes.clear();
    assert_eq!(
        check_preserved(&baseline, &restored),
        Err("attachment bytes")
    );
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_plain_sdk_fixture_survives_the_whole_database_copy() {
    use matrix_sdk::{
        authentication::matrix::MatrixSession,
        ruma::{
            device_id, events::AnyMessageLikeEventContent, room_id, serde::Raw, user_id,
            DeviceKeyAlgorithm, DeviceKeyId,
        },
        store::RoomLoadSettings,
        test_utils::mocks::MatrixMockServer,
        SessionMeta, SessionTokens,
    };
    use matrix_sdk_base::crypto::types::{
        DeviceKey, DeviceKeys, EventEncryptionAlgorithm, Signatures,
    };
    use serde_json::json;

    if !enabled() {
        return;
    }

    let source = Scratch::new("fixture-source");
    let destination = Scratch::new("fixture-destination");
    let file_key = fixed_key(0x55);
    let room_id = room_id!("!hook:localhost");
    let peer_user = user_id!("@peer:localhost");
    let peer_device = device_id!("PEERDEVICE");
    let custom_key = "lightning.pj-ehm-09.custom";
    let payload = b"hook-spike-attachment-bytes-7c1e".to_vec();

    let server = MatrixMockServer::new().await;
    let source_config = SqliteStoreConfig::new(&source.0);
    let client = server
        .client_builder()
        .on_builder(|builder| {
            builder.sqlite_store_with_config_and_cache_path(source_config, None::<PathBuf>)
        })
        .build()
        .await;
    client
        .encryption()
        .wait_for_e2ee_initialization_tasks()
        .await;
    let room = server.sync_joined_room(&client, room_id).await;

    let user = client.user_id().unwrap().to_owned();
    let device = client.device_id().unwrap().to_owned();

    let peer = OlmMachine::new(peer_user, peer_device).await;
    let identity = peer.identity_keys();
    let mut peer_keys = std::collections::BTreeMap::new();
    peer_keys.insert(
        DeviceKeyId::from_parts(DeviceKeyAlgorithm::Curve25519, peer_device).to_owned(),
        DeviceKey::Curve25519(identity.curve25519),
    );
    peer_keys.insert(
        DeviceKeyId::from_parts(DeviceKeyAlgorithm::Ed25519, peer_device).to_owned(),
        DeviceKey::Ed25519(identity.ed25519),
    );
    let peer_keys = DeviceKeys::new(
        peer_user.to_owned(),
        peer_device.to_owned(),
        vec![EventEncryptionAlgorithm::OlmV1Curve25519AesSha2],
        peer_keys,
        Signatures::new(),
    );
    let peer_data = DeviceData::new(peer_keys, LocalTrust::Unset);
    let peer_curve = peer_data.curve25519_key().unwrap().to_base64();

    {
        let machine = client.olm_machine_for_testing().await;
        let machine = machine.as_ref().expect("olm machine");
        machine
            .store()
            .save_changes(Changes {
                devices: DeviceChanges {
                    new: vec![peer_data.clone()],
                    ..Default::default()
                },
                ..Default::default()
            })
            .await
            .unwrap();
        machine
            .store()
            .save_tracked_users(&[(peer_user, true)])
            .await
            .unwrap();
        machine
            .store()
            .set_custom_value(custom_key, b"custom-crypto-value-3a5c".to_vec())
            .await
            .unwrap();
        machine
            .share_room_key(room_id, std::iter::empty(), EncryptionSettings::default())
            .await
            .unwrap();
        let content: Raw<AnyMessageLikeEventContent> =
            Raw::from_json_string(json!({ "msgtype": "m.text", "body": "hook spike" }).to_string())
                .unwrap();
        machine
            .encrypt_room_event_raw(room_id, "m.room.message", &content)
            .await
            .unwrap();
        let (requests, withheld) = machine
            .encrypt_content_for_devices(
                vec![peer_data.clone()],
                "m.test",
                &json!({ "body": "hook spike" }),
                CollectStrategy::AllDevices,
            )
            .await
            .unwrap();
        assert!(
            withheld.is_empty(),
            "the peer device was withheld: {withheld:?}"
        );
        assert!(
            !requests.is_empty(),
            "no Olm to-device request was produced"
        );
        let sessions = machine
            .store()
            .get_sessions(&peer_curve)
            .await
            .unwrap()
            .unwrap_or_default();
        assert_eq!(sessions.len(), 1, "the Olm session was not persisted");
        machine.bootstrap_cross_signing(false).await.unwrap();
        assert!(machine.cross_signing_status().await.is_complete());
    }

    {
        let queue = room.send_queue();
        queue.set_enabled(false);
        queue
            .send_attachment(
                "hook-spike.bin",
                mime::APPLICATION_OCTET_STREAM,
                payload.clone(),
                AttachmentConfig::new(),
            )
            .await
            .unwrap();
    }

    let source_state =
        capture_preserved_state(&client, room_id, &peer_curve, peer_user, custom_key).await;
    assert!(check_preserved(&source_state, &source_state).is_ok());

    client.state_store().close().await.unwrap();
    client.event_cache_store().close().await.unwrap();
    client.media_store().close().await.unwrap();
    {
        let machine = client.olm_machine_for_testing().await;
        if let Some(machine) = machine.as_ref() {
            machine.store().close().await.unwrap();
        }
    }
    drop(room);
    drop(client);

    for name in [
        STATE_STORE_DATABASE_NAME,
        "matrix-sdk-crypto.sqlite3",
        "matrix-sdk-event-cache.sqlite3",
        "matrix-sdk-media.sqlite3",
    ] {
        copy_plain_database_to_encrypted(
            &source.join(name),
            &destination.join(name),
            &matrix_sdk_sqlite::ConnectionKey::new(&file_key),
        )
        .unwrap_or_else(|error| panic!("copy {name}: {error}"));
    }

    // Verification is offline: build the destination client and restore the
    // same session from the copied stores without calling sync.
    let destination_config = SqliteStoreConfig::new(&destination.0).connection_key(Some(&file_key));
    let restored = Client::builder()
        .homeserver_url("http://127.0.0.1:9")
        .sqlite_store_with_config_and_cache_path(destination_config, None::<PathBuf>)
        .build()
        .await
        .unwrap();
    restored
        .matrix_auth()
        .restore_session(
            MatrixSession {
                meta: SessionMeta {
                    user_id: user.clone(),
                    device_id: device.clone(),
                },
                tokens: SessionTokens {
                    access_token: "hook-spike-token".to_owned(),
                    refresh_token: None,
                },
            },
            RoomLoadSettings::default(),
        )
        .await
        .unwrap();

    assert_eq!(restored.user_id(), Some(&*user));
    assert_eq!(restored.device_id(), Some(&*device));
    let restored_state =
        capture_preserved_state(&restored, room_id, &peer_curve, peer_user, custom_key).await;
    check_preserved(&source_state, &restored_state).unwrap();

    // The restored machine must still use the copied Olm session and the copied
    // cross-signing secrets, not silently create replacements.
    {
        let machine = restored.olm_machine_for_testing().await;
        let machine = machine.as_ref().expect("restored olm machine");
        assert!(machine.cross_signing_status().await.is_complete());
        let (requests, withheld) = machine
            .encrypt_content_for_devices(
                vec![peer_data.clone()],
                "m.test",
                &json!({ "body": "after copy" }),
                CollectStrategy::AllDevices,
            )
            .await
            .unwrap();
        assert!(
            withheld.is_empty(),
            "the restored peer device was withheld: {withheld:?}"
        );
        assert!(
            !requests.is_empty(),
            "the restored Olm session could not encrypt"
        );
        let sessions = machine
            .store()
            .get_sessions(&peer_curve)
            .await
            .unwrap()
            .unwrap_or_default();
        assert_eq!(
            sessions.len(),
            1,
            "the restored machine created a replacement Olm session"
        );
        assert_eq!(
            sessions[0].session_id.to_string(),
            source_state.olm_sessions[0],
            "the restored machine did not reuse the copied Olm session"
        );
    }

    let restored_room = restored
        .get_room(room_id)
        .expect("room state was not copied");
    let queue = restored_room.send_queue();
    queue.set_enabled(false);
    let pending = queue.subscribe().await.unwrap().0;
    let event_txn = source_state
        .dependent_links
        .first()
        .map(|link| link.0.clone());
    assert!(
        pending
            .iter()
            .any(|echo| Some(echo.transaction_id.to_string()) == event_txn),
        "the pending attachment event transaction id was not copied"
    );
}

#[tokio::test]
async fn the_sdk_value_cipher_stays_independent_of_the_connection_key() {
    use matrix_sdk::{
        media::{MediaFormat, MediaRequestParameters},
        ruma::{events::room::MediaSource, OwnedMxcUri},
    };

    if !enabled() {
        return;
    }
    let source = Scratch::new("media-source");
    let destination = Scratch::new("media-destination");
    let value_key = fixed_key(0x66);
    let file_key = fixed_key(0x77);
    let request = MediaRequestParameters {
        source: MediaSource::Plain(OwnedMxcUri::from("mxc://example.org/value")),
        format: MediaFormat::File,
    };
    let payload = b"value-cipher-payload".to_vec();

    let store = SqliteMediaStore::open_with_config(
        &SqliteStoreConfig::new(&source.0).key(Some(&value_key)),
    )
    .await
    .unwrap();
    store
        .add_media_content(&request, payload.clone(), IgnoreMediaRetentionPolicy::Yes)
        .await
        .unwrap();
    MediaStore::close(&store).await.unwrap();
    drop(store);

    let name = "matrix-sdk-media.sqlite3";
    copy_plain_database_to_encrypted(
        &source.join(name),
        &destination.join(name),
        &matrix_sdk_sqlite::ConnectionKey::new(&file_key),
    )
    .unwrap();

    let wrong_value = SqliteStoreConfig::new(&destination.0)
        .key(Some(&fixed_key(0x68)))
        .connection_key(Some(&file_key));
    assert!(SqliteMediaStore::open_with_config(&wrong_value)
        .await
        .is_err());

    let store = SqliteMediaStore::open_with_config(
        &SqliteStoreConfig::new(&destination.0)
            .key(Some(&value_key))
            .connection_key(Some(&file_key)),
    )
    .await
    .unwrap();
    let bytes = store.get_media_content(&request).await.unwrap().unwrap();
    assert_eq!(bytes, payload);
}
