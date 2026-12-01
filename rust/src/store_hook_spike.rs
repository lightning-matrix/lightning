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

use matrix_sdk_base::{
    crypto::{store::CryptoStore as _, EncryptionSettings},
    media::store::{IgnoreMediaRetentionPolicy, MediaStore},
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
    assert_eq!(fs::read(&destination).unwrap().as_slice(), existing_destination);
    fs::remove_file(&destination).unwrap();

    assert!(copy_plain_database_to_encrypted(&source, &destination, &key).is_err());
    assert!(!destination.exists());
    assert_eq!(fs::read(&source).unwrap().as_slice(), invalid_source);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_plain_sdk_fixture_survives_the_whole_database_copy() {
    use matrix_sdk::{
        authentication::matrix::MatrixSession,
        media::{MediaFormat, MediaRequestParameters},
        ruma::{
            events::{
                room::{message::RoomMessageEventContent, MediaSource},
                AnyMessageLikeEventContent,
            },
            room_id,
            serde::Raw,
            user_id, OwnedMxcUri,
        },
        send_queue::RoomSendQueueUpdate,
        store::RoomLoadSettings,
        test_utils::mocks::MatrixMockServer,
        Client, SessionMeta, SessionTokens,
    };
    use serde_json::json;
    use tokio::time::{timeout, Duration};

    if !enabled() {
        return;
    }

    let source = Scratch::new("fixture-source");
    let destination = Scratch::new("fixture-destination");
    let file_key = fixed_key(0x55);
    let room_id = room_id!("!hook:localhost");
    let tracked = user_id!("@tracked:localhost");
    let payload = b"hook-spike-attachment-bytes-7c1e".to_vec();
    let request = MediaRequestParameters {
        source: MediaSource::Plain(OwnedMxcUri::from("mxc://example.org/hook-spike")),
        format: MediaFormat::File,
    };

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
    let own_keys;
    let exported;
    let transaction_id;
    {
        let machine = client.olm_machine_for_testing().await;
        let machine = machine.as_ref().expect("olm machine");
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
        machine
            .store()
            .save_tracked_users(&[(tracked, true)])
            .await
            .unwrap();
        own_keys = machine
            .store()
            .get_own_device()
            .await
            .unwrap()
            .keys()
            .clone();
        exported = machine.store().export_room_keys(|_| true).await.unwrap();
        assert!(!exported.is_empty(), "the fixture has no Megolm session");
    }

    {
        let queue = room.send_queue();
        queue.set_enabled(false);
        let (initial, mut updates) = queue.subscribe().await.unwrap();
        assert!(initial.is_empty());
        queue
            .send(RoomMessageEventContent::text_plain("pending hook spike").into())
            .await
            .unwrap();
        transaction_id = timeout(Duration::from_secs(10), async {
            loop {
                match updates.recv().await {
                    Ok(RoomSendQueueUpdate::NewLocalEvent(echo)) => break echo.transaction_id,
                    Ok(_) | Err(tokio::sync::broadcast::error::RecvError::Lagged(_)) => continue,
                    Err(_) => panic!("no local echo"),
                }
            }
        })
        .await
        .unwrap();
    }

    client
        .media_store()
        .lock()
        .await
        .unwrap()
        .add_media_content(&request, payload.clone(), IgnoreMediaRetentionPolicy::Yes)
        .await
        .unwrap();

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
    let machine = restored.olm_machine_for_testing().await;
    let machine = machine.as_ref().expect("restored olm machine");
    let restored_keys = machine
        .store()
        .get_own_device()
        .await
        .unwrap()
        .keys()
        .clone();
    assert_eq!(restored_keys, own_keys, "device identity changed");
    let tracked_users = machine.store().load_tracked_users().await.unwrap();
    assert!(tracked_users
        .iter()
        .any(|user| user.user_id.as_str() == tracked.as_str()));
    let restored_export = machine.store().export_room_keys(|_| true).await.unwrap();
    let mut before: Vec<_> = exported.iter().map(|key| key.session_id.clone()).collect();
    let mut after: Vec<_> = restored_export
        .iter()
        .map(|key| key.session_id.clone())
        .collect();
    before.sort();
    after.sort();
    assert_eq!(before, after, "Megolm state changed");

    let restored_room = restored
        .get_room(room_id)
        .expect("room state was not copied");
    let queue = restored_room.send_queue();
    queue.set_enabled(false);
    let pending = queue.subscribe().await.unwrap().0;
    assert!(
        pending
            .iter()
            .any(|echo| echo.transaction_id == transaction_id),
        "the pending transaction id was not copied"
    );

    let restored_payload = restored
        .media_store()
        .lock()
        .await
        .unwrap()
        .get_media_content(&request)
        .await
        .unwrap()
        .expect("attachment bytes were not copied");
    assert_eq!(restored_payload, payload);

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
