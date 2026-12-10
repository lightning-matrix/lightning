
use std::collections::HashMap;
use std::fs;
use std::io::{self, Write};
use std::path::{Path, PathBuf};
use std::sync::{Mutex, OnceLock};

pub(crate) const CACHE_DIR: &str = "cache";
/// SqliteEventCacheStore's file name (matrix-sdk-sqlite 0.18
/// event_cache_store.rs `DATABASE_NAME`), the same in both places.
pub(crate) const EVENT_CACHE_DB: &str = "matrix-sdk-event-cache.sqlite3";
const SQLITE_SIDECARS: [&str; 3] = ["-wal", "-shm", "-journal"];
const MOVED_DIRS: [&str; 1] = [crate::mediafiles::DIR_NAME];
const LAYOUT_FILE: &str = "lightning-store-layout";
const LAYOUT_SPLIT: &str = "split-cache-v1";
const LAYOUT_DURABLE: &str = "durable-media-v2";
const CACHEDIR_TAG: &str = "CACHEDIR.TAG";
const CACHEDIR_TAG_BODY: &str = "Signature: 8a477f597d28d172789f06886806bc55\n\
# This file is a cache directory tag created by Lightning.\n\
# Everything here is fetched again from the homeserver when needed.\n\
# For information about cache directory tags see https://bford.info/cachedir/\n";

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Layout {
    Absent,
    SplitV1,
    DurableV2,
    Unknown,
    Unreadable,
}

fn recorded_layout(store: &Path) -> Layout {
    match fs::read_to_string(store.join(LAYOUT_FILE)) {
        Ok(text) if text == LAYOUT_DURABLE => Layout::DurableV2,
        Ok(text) if text == LAYOUT_SPLIT => Layout::SplitV1,
        Ok(_) => Layout::Unknown,
        Err(err) if err.kind() == io::ErrorKind::NotFound => Layout::Absent,
        Err(_) => Layout::Unreadable,
    }
}

#[cfg(test)]
pub(crate) fn recorded_durable(store: &Path) -> bool {
    recorded_layout(store) == Layout::DurableV2
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Presence {
    Absent,
    Present,
    Unknown,
}

fn presence(path: &Path) -> Presence {
    match fs::symlink_metadata(path) {
        Ok(_) => Presence::Present,
        Err(err) if err.kind() == io::ErrorKind::NotFound => Presence::Absent,
        Err(_) => Presence::Unknown,
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Candidate {
    Absent,
    Directory,
    Unsupported,
    Unknown,
}

fn candidate(path: &Path) -> Candidate {
    match fs::symlink_metadata(path) {
        Ok(meta) if meta.is_dir() => Candidate::Directory,
        Ok(_) => Candidate::Unsupported,
        Err(err) if err.kind() == io::ErrorKind::NotFound => Candidate::Absent,
        Err(_) => Candidate::Unknown,
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum CacheDir {
    Missing,
    Directory,
    NotDirectory,
    Unknown,
}

fn cache_dir_state(store: &Path) -> CacheDir {
    match fs::symlink_metadata(store.join(CACHE_DIR)) {
        Ok(meta) if meta.is_dir() => CacheDir::Directory,
        Ok(_) => CacheDir::NotDirectory,
        Err(err) if err.kind() == io::ErrorKind::NotFound => CacheDir::Missing,
        Err(_) => CacheDir::Unknown,
    }
}

#[derive(Debug, Clone, Copy, Default)]
struct Faults {
    media_rename: bool,
    old_media_presence_unknown: bool,
    cache_dir_presence_unknown: bool,
}

fn cache_dir_state_with(store: &Path, faults: Faults) -> CacheDir {
    if faults.cache_dir_presence_unknown {
        CacheDir::Unknown
    } else {
        cache_dir_state(store)
    }
}

fn media_candidate(path: &Path, faults: Faults) -> Candidate {
    if faults.old_media_presence_unknown {
        Candidate::Unknown
    } else {
        candidate(path)
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct Placement {
    pub event_cache: PathBuf,
    pub media_store: PathBuf,
    pub kept_files: PathBuf,
    pub media_blocked: bool,
}

impl Placement {
    pub(crate) fn name(&self, store: &Path) -> &'static str {
        if self.media_blocked {
            return "blocked";
        }
        let cache = store.join(CACHE_DIR);
        let all = [&self.event_cache, &self.media_store, &self.kept_files];
        if self.media_store.as_path() == store
            && self.event_cache == cache
            && self.kept_files == cache
        {
            "split"
        } else if all.iter().all(|dir| **dir == cache) {
            "cache-split"
        } else if all.iter().all(|dir| *dir == store) {
            "legacy"
        } else {
            "mixed"
        }
    }
}

fn registry() -> &'static Mutex<HashMap<PathBuf, Placement>> {
    static REGISTRY: OnceLock<Mutex<HashMap<PathBuf, Placement>>> = OnceLock::new();
    REGISTRY.get_or_init(|| Mutex::new(HashMap::new()))
}

fn record(store: &Path, placement: &Placement) {
    if let Ok(mut map) = registry().lock() {
        map.insert(store.to_path_buf(), placement.clone());
    }
}

pub(crate) fn placement_of(store: &Path) -> Placement {
    let opened = registry().lock().ok().and_then(|map| map.get(store).cloned());
    opened.unwrap_or_else(|| resolve(store))
}

pub(crate) fn kept_files_dir(store: &Path) -> Option<PathBuf> {
    if store.as_os_str().is_empty() {
        return None;
    }
    Some(placement_of(store).kept_files.join(crate::mediafiles::DIR_NAME))
}

fn present(path: &Path) -> bool {
    presence(path) == Presence::Present
}

fn sidecar(db: &Path, suffix: &str) -> PathBuf {
    let mut name = db.as_os_str().to_owned();
    name.push(suffix);
    PathBuf::from(name)
}

pub(crate) fn resolve(store: &Path) -> Placement {
    resolve_with(store, Faults::default())
}

fn resolve_with(store: &Path, faults: Faults) -> Placement {
    let cache_state = cache_dir_state_with(store, faults);
    let usable = cache_state == CacheDir::Directory;
    let cache = store.join(CACHE_DIR);
    let pick = |name: &str| match presence(&store.join(name)) {
        Presence::Present => store.to_path_buf(),
        Presence::Absent if usable => cache.clone(),
        Presence::Absent | Presence::Unknown => store.to_path_buf(),
    };
    let root_media = candidate(&store.join(crate::mediastore::DIR_NAME));
    let cache_media = match cache_state {
        CacheDir::Directory => media_candidate(&cache.join(crate::mediastore::DIR_NAME), faults),
        CacheDir::Unknown => Candidate::Unknown,
        CacheDir::Missing | CacheDir::NotDirectory => Candidate::Absent,
    };
    let unknown = cache_state == CacheDir::Unknown
        || root_media == Candidate::Unknown
        || cache_media == Candidate::Unknown;
    let unsupported =
        root_media == Candidate::Unsupported || cache_media == Candidate::Unsupported;
    let marker_blocked = matches!(
        recorded_layout(store),
        Layout::Unknown | Layout::Unreadable
    );
    let both = root_media == Candidate::Directory && cache_media == Candidate::Directory;
    let media_store = if root_media == Candidate::Directory {
        store.to_path_buf()
    } else if cache_media == Candidate::Directory {
        cache.clone()
    } else {
        store.to_path_buf()
    };
    Placement {
        event_cache: pick(EVENT_CACHE_DB),
        media_store,
        kept_files: pick(crate::mediafiles::DIR_NAME),
        media_blocked: unknown || unsupported || marker_blocked || both,
    }
}

fn remove_file_if_present(path: &Path) -> bool {
    match fs::remove_file(path) {
        Ok(()) => true,
        Err(err) => err.kind() == io::ErrorKind::NotFound,
    }
}

fn remove_dir_if_present(path: &Path) -> bool {
    match fs::remove_dir_all(path) {
        Ok(()) => true,
        Err(err) => err.kind() == io::ErrorKind::NotFound,
    }
}

/// Delete a SQLite database: the database first, so a sidecar that outlives
/// a crash is inert, then its sidecars. False when anything is left.
fn remove_database(db: &Path) -> bool {
    if !remove_file_if_present(db) {
        return false;
    }
    let mut all = true;
    for suffix in SQLITE_SIDECARS {
        all &= remove_file_if_present(&sidecar(db, suffix));
    }
    all
}

#[cfg(unix)]
fn restrict(path: &Path, mode: u32) {
    use std::os::unix::fs::PermissionsExt;
    let _ = fs::set_permissions(path, fs::Permissions::from_mode(mode));
}

#[cfg(not(unix))]
fn restrict(_path: &Path, _mode: u32) {}

fn write_atomically(path: &Path, body: &str) -> io::Result<()> {
    if fs::read_to_string(path).is_ok_and(|text| text == body) {
        return Ok(());
    }
    let mut tmp = path.as_os_str().to_owned();
    tmp.push(".tmp");
    let tmp = PathBuf::from(tmp);
    // A crash leftover would keep its old mode: OpenOptions::mode applies only
    // to a file it creates.
    let _ = fs::remove_file(&tmp);
    {
        let mut options = fs::OpenOptions::new();
        options.write(true).create_new(true);
        #[cfg(unix)]
        {
            use std::os::unix::fs::OpenOptionsExt;
            options.mode(0o600);
        }
        let mut file = options.open(&tmp)?;
        file.write_all(body.as_bytes())?;
        file.sync_all()?;
    }
    fs::rename(&tmp, path)
}

fn create_cache_dir(cache: &Path) -> io::Result<()> {
    fs::create_dir_all(cache)?;
    restrict(cache, 0o700);
    let tag = cache.join(CACHEDIR_TAG);
    if !present(&tag) {
        let _ = write_atomically(&tag, CACHEDIR_TAG_BODY);
    }
    Ok(())
}

fn cache_dir_is_empty(cache: &Path) -> bool {
    fs::read_dir(cache).is_ok_and(|entries| {
        entries
            .flatten()
            .all(|entry| entry.file_name() == CACHEDIR_TAG)
    })
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Settled {
    Absent,
    Ready,
    Damaged,
}

fn damaged_or(err: rusqlite::Error) -> io::Result<Settled> {
    match err.sqlite_error_code() {
        Some(rusqlite::ErrorCode::NotADatabase | rusqlite::ErrorCode::DatabaseCorrupt) => {
            Ok(Settled::Damaged)
        }
        _ => Err(io::Error::other("the old event cache could not be read")),
    }
}

fn settle_database(db: &Path) -> io::Result<Settled> {
    match fs::symlink_metadata(db) {
        Err(err) if err.kind() == io::ErrorKind::NotFound => return Ok(Settled::Absent),
        Err(err) => return Err(err),
        Ok(meta) if !meta.is_file() => {
            return Err(io::Error::other("the old event cache is not a file"))
        }
        Ok(_) => {}
    }
    let conn = match rusqlite::Connection::open_with_flags(
        db,
        rusqlite::OpenFlags::SQLITE_OPEN_READ_WRITE | rusqlite::OpenFlags::SQLITE_OPEN_NO_MUTEX,
    ) {
        Ok(conn) => conn,
        Err(err) => return damaged_or(err),
    };
    let checked = conn
        .query_row("SELECT count(*) FROM sqlite_master", [], |row| row.get::<_, i64>(0))
        .and_then(|_| {
            conn.query_row("PRAGMA wal_checkpoint(TRUNCATE)", [], |row| row.get::<_, i64>(0))
        });
    if let Err(err) = checked {
        drop(conn);
        return damaged_or(err);
    }
    if let Err((_, err)) = conn.close() {
        return damaged_or(err);
    }
    if SQLITE_SIDECARS.iter().any(|suffix| present(&sidecar(db, suffix))) {
        return Err(io::Error::other("the old event cache still has a journal"));
    }
    Ok(Settled::Ready)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Step {
    CacheDir,
    EventCache,
    MediaOutOfCache,
    Dir(usize),
    Record,
}

#[cfg(test)]
pub(crate) fn steps() -> Vec<Step> {
    let mut all = vec![Step::CacheDir, Step::EventCache, Step::MediaOutOfCache];
    all.extend((0..MOVED_DIRS.len()).map(Step::Dir));
    all.push(Step::Record);
    all
}

fn migrate_event_cache(store: &Path, cache: &Path) -> io::Result<bool> {
    let db = store.join(EVENT_CACHE_DB);
    let moved = match settle_database(&db)? {
        Settled::Absent => false,
        Settled::Damaged => {
            if !remove_database(&db) {
                return Err(io::Error::other("a damaged event cache could not be removed"));
            }
            // A copy in cache/ is older than the damaged one (an older build
            // wrote the store directory's while the sync position moved on),
            // so opening it would leave a hole the next sync never fills. Go
            // empty instead, which is safe.
            if !remove_database(&cache.join(EVENT_CACHE_DB)) {
                return Err(io::Error::other("a stale event cache could not be removed"));
            }
            false
        }
        Settled::Ready => {
            let target = cache.join(EVENT_CACHE_DB);
            if !remove_database(&target) {
                return Err(io::Error::other("a stale event cache could not be removed"));
            }
            fs::rename(&db, &target)?;
            true
        }
    };
    for suffix in SQLITE_SIDECARS {
        let _ = remove_file_if_present(&sidecar(&db, suffix));
    }
    Ok(moved)
}

fn migrate_media_out_of_cache(
    store: &Path,
    cache: &Path,
    faults: Faults,
) -> io::Result<bool> {
    let from = cache.join(crate::mediastore::DIR_NAME);
    match media_candidate(&from, faults) {
        Candidate::Absent => return Ok(false),
        Candidate::Unknown => {
            return Err(io::Error::other(
                "the old media store location could not be read",
            ))
        }
        Candidate::Unsupported => {
            return Err(io::Error::other(
                "the old media store location is not a directory",
            ))
        }
        Candidate::Directory => {}
    }
    let to = store.join(crate::mediastore::DIR_NAME);
    match candidate(&to) {
        Candidate::Directory => {
            return Err(io::Error::other(
                "both media store locations exist and neither is proven to own the store",
            ))
        }
        Candidate::Unknown => {
            return Err(io::Error::other(
                "the new media store location could not be read",
            ))
        }
        Candidate::Unsupported => {
            return Err(io::Error::other(
                "the new media store location is not a directory",
            ))
        }
        Candidate::Absent => {}
    }
    if faults.media_rename {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            "injected media-store rename failure",
        ));
    }
    fs::rename(&from, &to)?;
    Ok(true)
}

fn migrate_dir(store: &Path, cache: &Path, name: &str) -> io::Result<bool> {
    let from = store.join(name);
    match fs::symlink_metadata(&from) {
        Err(err) if err.kind() == io::ErrorKind::NotFound => return Ok(false),
        Err(err) => return Err(err),
        Ok(meta) if !meta.is_dir() => {
            return Err(io::Error::other("an old cache directory is not a directory"))
        }
        Ok(_) => {}
    }
    let to = cache.join(name);
    if !remove_dir_if_present(&to) {
        return Err(io::Error::other("a stale cache directory could not be removed"));
    }
    fs::rename(&from, &to)?;
    Ok(true)
}

pub(crate) fn migrate(store: &Path) -> io::Result<usize> {
    migrate_injected(store, &mut |_| true, Faults::default())
}

pub(crate) fn migrate_with(
    store: &Path,
    proceed: &mut dyn FnMut(Step) -> bool,
) -> io::Result<usize> {
    migrate_injected(store, proceed, Faults::default())
}

#[cfg(test)]
pub(crate) fn migrate_with_failed_media_rename(
    store: &Path,
    proceed: &mut dyn FnMut(Step) -> bool,
) -> io::Result<usize> {
    migrate_injected(
        store,
        proceed,
        Faults { media_rename: true, ..Default::default() },
    )
}

fn migrate_injected(
    store: &Path,
    proceed: &mut dyn FnMut(Step) -> bool,
    faults: Faults,
) -> io::Result<usize> {
    let stopped = || io::Error::new(io::ErrorKind::Interrupted, "stopped");
    if matches!(
        recorded_layout(store),
        Layout::Unknown | Layout::Unreadable
    ) {
        return Err(io::Error::other(
            "the store layout marker is not one this build can act on",
        ));
    }
    let cache_state = cache_dir_state_with(store, faults);
    if cache_state == CacheDir::Unknown {
        return Err(io::Error::other(
            "the cache directory presence could not be read",
        ));
    }
    if cache_state == CacheDir::NotDirectory {
        return Err(io::Error::other("the cache path is not a directory"));
    }
    let root_media = candidate(&store.join(crate::mediastore::DIR_NAME));
    let cache_media = if cache_state == CacheDir::Directory {
        media_candidate(&store.join(CACHE_DIR).join(crate::mediastore::DIR_NAME), faults)
    } else {
        Candidate::Absent
    };
    if root_media == Candidate::Unknown || cache_media == Candidate::Unknown {
        return Err(io::Error::other(
            "a media store location presence could not be read",
        ));
    }
    if root_media == Candidate::Unsupported || cache_media == Candidate::Unsupported {
        return Err(io::Error::other(
            "a media store location is not a directory",
        ));
    }
    let cache = store.join(CACHE_DIR);

    if !proceed(Step::CacheDir) {
        return Err(stopped());
    }
    create_cache_dir(&cache)?;

    let mut moved = 0;
    let mut first_error = None;
    if !proceed(Step::EventCache) {
        return Err(stopped());
    }
    match migrate_event_cache(store, &cache) {
        Ok(true) => moved += 1,
        Ok(false) => {}
        Err(err) => first_error = Some(err),
    }
    if !proceed(Step::MediaOutOfCache) {
        return Err(stopped());
    }
    match migrate_media_out_of_cache(store, &cache, faults) {
        Ok(true) => moved += 1,
        Ok(false) => {}
        Err(err) => {
            first_error.get_or_insert(err);
        }
    }
    for (index, name) in MOVED_DIRS.iter().enumerate() {
        if !proceed(Step::Dir(index)) {
            return Err(stopped());
        }
        match migrate_dir(store, &cache, name) {
            Ok(true) => moved += 1,
            Ok(false) => {}
            Err(err) => {
                first_error.get_or_insert(err);
            }
        }
    }

    if let Some(err) = first_error {
        if cache_dir_is_empty(&cache) {
            let _ = fs::remove_dir_all(&cache);
        }
        return Err(err);
    }
    if !proceed(Step::Record) {
        return Err(stopped());
    }
    write_atomically(&store.join(LAYOUT_FILE), LAYOUT_DURABLE)?;
    Ok(moved)
}

pub(crate) fn prepare(store: &Path, may_change: bool) -> Placement {
    prepare_with_faults(store, may_change, Faults::default())
}

fn prepare_with_faults(store: &Path, may_change: bool, faults: Faults) -> Placement {
    static SERIAL: Mutex<()> = Mutex::new(());
    let _serial = SERIAL.lock().unwrap_or_else(|poisoned| poisoned.into_inner());

    let may_change = may_change && !crate::storeclose::any_held(store);
    let migrated = if may_change {
        Some(migrate_injected(store, &mut |_| true, faults))
    } else {
        None
    };
    let placement = resolve_with(store, faults);
    match migrated {
        Some(Ok(0)) | None => {}
        Some(Ok(moved)) => eprintln!(
            "lightning: store layout: moved {moved} store(s) into their current layout"
        ),
        Some(Err(err)) => eprintln!(
            "lightning: store layout: a store could not be moved into its place \
             ({:?}); each is used where it is (layout {}) and retried at a later start",
            err.kind(),
            placement.name(store)
        ),
    }
    record(store, &placement);
    placement
}

#[cfg(test)]
mod tests {
    use super::*;

    use std::collections::BTreeMap;

    use matrix_sdk::cross_process_lock::CrossProcessLockConfig;
    use matrix_sdk::media::{MediaFormat, MediaRequestParameters};
    use matrix_sdk::ruma::events::room::MediaSource;
    use matrix_sdk::ruma::OwnedMxcUri;
    use matrix_sdk::{SqliteEventCacheStore, SqliteMediaStore, SqliteStoreConfig};
    use matrix_sdk_base::media::store::{IgnoreMediaRetentionPolicy, MediaStore};
    use sha2::{Digest, Sha256};

    struct Store(PathBuf);

    impl Store {
        fn new(tag: &str) -> Self {
            let path = std::env::temp_dir().join(format!(
                "lightning-cachelayout-{tag}-{}",
                std::process::id()
            ));
            let _ = fs::remove_dir_all(&path);
            fs::create_dir_all(&path).expect("test store dir");
            Store(path)
        }

        fn cache(&self) -> PathBuf {
            self.0.join(CACHE_DIR)
        }

        fn split(&self) -> Placement {
            Placement {
                event_cache: self.cache(),
                media_store: self.0.clone(),
                kept_files: self.cache(),
                media_blocked: false,
            }
        }

        fn cache_split(&self) -> Placement {
            Placement {
                event_cache: self.cache(),
                media_store: self.cache(),
                kept_files: self.cache(),
                media_blocked: false,
            }
        }

        fn legacy(&self) -> Placement {
            Placement {
                event_cache: self.0.clone(),
                media_store: self.0.clone(),
                kept_files: self.0.clone(),
                media_blocked: false,
            }
        }
    }

    impl Drop for Store {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    const EVENT_MARKER: &str = "LIGHTNING-EVENT-CACHE-MARKER-7d2e";
    const MEDIA_FILE: &str = "0123abcd.media";
    const MEDIA_FILE_BYTES: &[u8] = b"kept media file bytes";
    const URI: &str = "mxc://example.org/CacheLayoutMedia";
    const PIN_URI: &str = "mxc://example.org/CacheLayoutPinned";
    const PIN_BYTES: &[u8] = b"pinned media bytes";
    const PIN_WAL_BYTES: &[u8] = b"pinned media bytes only in the wal";

    fn durable_bytes(store: &Path) -> BTreeMap<String, Vec<u8>> {
        let mut all = BTreeMap::new();
        for entry in fs::read_dir(store).unwrap().flatten() {
            let name = entry.file_name().to_string_lossy().into_owned();
            let durable = name.starts_with("matrix-sdk-crypto")
                || name.starts_with("matrix-sdk-state")
                || name.starts_with("lightning-search")
                || name == "lightning-index-all.json";
            if durable && entry.file_type().unwrap().is_file() {
                all.insert(name, fs::read(entry.path()).unwrap());
            }
        }
        all
    }

    fn durable_digest(store: &Path) -> String {
        let mut hasher = Sha256::new();
        for (name, bytes) in durable_bytes(store) {
            hasher.update(name.as_bytes());
            hasher.update([0u8]);
            hasher.update(bytes);
        }
        hasher.finalize().iter().map(|byte| format!("{byte:02x}")).collect()
    }

    fn sqlite_with_row(path: &Path, table: &str, value: &str) {
        let conn = rusqlite::Connection::open(path).unwrap();
        conn.execute_batch(&format!(
            "PRAGMA journal_mode = wal; CREATE TABLE IF NOT EXISTS {table} (v TEXT);"
        ))
        .unwrap();
        conn.execute(&format!("INSERT INTO {table} (v) VALUES (?1)"), [value]).unwrap();
    }

    fn durable_fixture(store: &Path) {
        sqlite_with_row(&store.join("matrix-sdk-crypto.sqlite3"), "olm", "account pickle");
        sqlite_with_row(&store.join("matrix-sdk-state.sqlite3"), "state", "session");
        fs::write(store.join("matrix-sdk-crypto.sqlite3-wal"), b"crypto wal bytes").unwrap();
        fs::write(store.join("matrix-sdk-crypto.sqlite3-shm"), b"crypto shm bytes").unwrap();
        fs::write(store.join("matrix-sdk-state.sqlite3-wal"), b"state wal bytes").unwrap();
        sqlite_with_row(&store.join("lightning-search.sqlite3"), "idx", "message text");
        fs::write(store.join("lightning-index-all.json"), b"{\"progress\":1}").unwrap();
    }

    async fn crashed_event_cache(dir: &Path) {
        let scratch = Store::new(&format!(
            "ec-src-{}",
            dir.file_name().unwrap().to_string_lossy()
        ));
        let sdk = SqliteEventCacheStore::open_with_config(&SqliteStoreConfig::new(&scratch.0))
            .await
            .unwrap();
        sdk.close().await.unwrap();
        drop(sdk);
        let db = scratch.0.join(EVENT_CACHE_DB);
        let conn = rusqlite::Connection::open(&db).unwrap();
        conn.execute_batch("PRAGMA wal_autocheckpoint = 0; CREATE TABLE lightning_marker (v TEXT);")
            .unwrap();
        conn.execute("INSERT INTO lightning_marker (v) VALUES (?1)", [EVENT_MARKER]).unwrap();
        fs::create_dir_all(dir).unwrap();
        fs::copy(&db, dir.join(EVENT_CACHE_DB)).unwrap();
        let wal = sidecar(&db, "-wal");
        assert!(fs::metadata(&wal).unwrap().len() > 0, "the fixture has nothing in its WAL");
        fs::copy(&wal, sidecar(&dir.join(EVENT_CACHE_DB), "-wal")).unwrap();
        drop(conn);
    }

    fn event_marker_in(db: &Path) -> Option<String> {
        let conn =
            rusqlite::Connection::open_with_flags(db, rusqlite::OpenFlags::SQLITE_OPEN_READ_ONLY)
                .ok()?;
        conn.query_row("SELECT v FROM lightning_marker", [], |row| row.get(0)).ok()
    }

    fn request(uri: &str) -> MediaRequestParameters {
        MediaRequestParameters {
            source: MediaSource::Plain(OwnedMxcUri::from(uri)),
            format: MediaFormat::File,
        }
    }

    async fn media_store_dir_with(dir: &Path, unpinned: &[u8], pinned: &[u8]) {
        use std::sync::atomic::{AtomicUsize, Ordering};

        static NEXT_SOURCE: AtomicUsize = AtomicUsize::new(0);
        let scratch = Store::new(&format!(
            "media-src-{}",
            NEXT_SOURCE.fetch_add(1, Ordering::Relaxed)
        ));
        let media = SqliteMediaStore::open_with_config(&SqliteStoreConfig::new(&scratch.0))
            .await
            .unwrap();
        media
            .add_media_content(
                &request(URI),
                unpinned.to_vec(),
                IgnoreMediaRetentionPolicy::No,
            )
            .await
            .unwrap();
        media
            .add_media_content(
                &request(PIN_URI),
                pinned.to_vec(),
                IgnoreMediaRetentionPolicy::Yes,
            )
            .await
            .unwrap();
        fs::create_dir_all(dir).unwrap();
        let target = dir.join(crate::mediastore::MEDIA_DB);
        // Snapshot committed rows into a file no SDK pool connection has opened.
        let conn = rusqlite::Connection::open_with_flags(
            scratch.0.join(crate::mediastore::MEDIA_DB),
            rusqlite::OpenFlags::SQLITE_OPEN_READ_ONLY,
        )
        .unwrap();
        conn.execute("VACUUM INTO ?1", [target.to_str().unwrap()])
            .unwrap();
        drop(conn);
        media.close().await.unwrap();
        fs::write(dir.join("lightning-key-id"), b"0011").unwrap();
    }

    async fn media_store_dir(dir: &Path) {
        media_store_dir_with(dir, b"media bytes", PIN_BYTES).await;
    }

    async fn wal_media_store_dir(dir: &Path) {
        let scratch = Store::new(&format!(
            "media-wal-src-{}",
            dir.file_name().unwrap().to_string_lossy()
        ));
        let source = scratch.0.join(crate::mediastore::DIR_NAME);
        media_store_dir(&source).await;
        let db = source.join(crate::mediastore::MEDIA_DB);
        let conn = rusqlite::Connection::open(&db).unwrap();
        conn.execute_batch("PRAGMA journal_mode = wal; PRAGMA wal_autocheckpoint = 0;")
            .unwrap();
        let changed = conn
            .execute(
                "UPDATE media SET data = ?1, ignore_policy = 1, last_access = ?2 \
                 WHERE ignore_policy = 1",
                rusqlite::params![PIN_WAL_BYTES, 1_700_000_000i64],
            )
            .unwrap();
        assert_eq!(changed, 1, "the fixture did not rewrite the pinned row");
        let wal = sidecar(&db, "-wal");
        let frames = fs::read(&wal).unwrap();
        assert!(
            frames.windows(PIN_WAL_BYTES.len()).any(|window| window == PIN_WAL_BYTES),
            "the pinned row is not in the uncheckpointed WAL"
        );
        fs::create_dir_all(dir).unwrap();
        fs::copy(&db, dir.join(crate::mediastore::MEDIA_DB)).unwrap();
        fs::copy(&wal, sidecar(&dir.join(crate::mediastore::MEDIA_DB), "-wal")).unwrap();
        fs::write(dir.join("lightning-key-id"), b"0011").unwrap();
        drop(conn);
    }

    async fn media_fixture(parent: &Path) {
        media_store_dir(&parent.join(crate::mediastore::DIR_NAME)).await;
        let files = parent.join(crate::mediafiles::DIR_NAME);
        fs::create_dir_all(&files).unwrap();
        fs::write(files.join(MEDIA_FILE), MEDIA_FILE_BYTES).unwrap();
    }

    async fn assert_media_bytes_with(dir: &Path, unpinned: &[u8], pinned: &[u8]) {
        let media =
            SqliteMediaStore::open_with_config(&SqliteStoreConfig::new(dir)).await.unwrap();
        assert_eq!(
            media.get_media_content(&request(URI)).await.unwrap().as_deref(),
            Some(unpinned),
            "an unpinned media item did not survive the move"
        );
        assert_eq!(
            media.get_media_content(&request(PIN_URI)).await.unwrap().as_deref(),
            Some(pinned),
            "a pinned media item did not survive the move"
        );
        media.close().await.unwrap();
    }

    async fn assert_media_bytes(dir: &Path) {
        assert_media_bytes_with(dir, b"media bytes", PIN_BYTES).await;
    }

    async fn legacy_install(store: &Path) {
        durable_fixture(store);
        crashed_event_cache(store).await;
        media_fixture(store).await;
    }

    fn move_to_v1_layout(store: &Path) {
        let cache = store.join(CACHE_DIR);
        fs::create_dir_all(&cache).unwrap();
        assert_eq!(settle_database(&store.join(EVENT_CACHE_DB)).unwrap(), Settled::Ready);
        for suffix in ["", "-wal", "-shm", "-journal"] {
            let from = sidecar(&store.join(EVENT_CACHE_DB), suffix);
            if present(&from) {
                fs::rename(&from, sidecar(&cache.join(EVENT_CACHE_DB), suffix)).unwrap();
            }
        }
        fs::rename(
            store.join(crate::mediafiles::DIR_NAME),
            cache.join(crate::mediafiles::DIR_NAME),
        )
        .unwrap();
        fs::rename(
            store.join(crate::mediastore::DIR_NAME),
            cache.join(crate::mediastore::DIR_NAME),
        )
        .unwrap();
        fs::write(store.join(LAYOUT_FILE), LAYOUT_SPLIT).unwrap();
    }

    async fn v1_install(store: &Path) {
        legacy_install(store).await;
        move_to_v1_layout(store);
    }

    async fn v1_wal_install(store: &Path) {
        durable_fixture(store);
        crashed_event_cache(store).await;
        wal_media_store_dir(&store.join(crate::mediastore::DIR_NAME)).await;
        let files = store.join(crate::mediafiles::DIR_NAME);
        fs::create_dir_all(&files).unwrap();
        fs::write(files.join(MEDIA_FILE), MEDIA_FILE_BYTES).unwrap();
        move_to_v1_layout(store);
    }

    fn assert_split_with_everything(store: &Store) {
        assert_eq!(resolve(&store.0), store.split());
        assert_eq!(resolve(&store.0).name(&store.0), "split");
        for suffix in SQLITE_SIDECARS {
            assert!(!present(&sidecar(&store.0.join(EVENT_CACHE_DB), suffix)));
        }
        assert_eq!(
            event_marker_in(&store.cache().join(EVENT_CACHE_DB)).as_deref(),
            Some(EVENT_MARKER),
            "an event committed only to the WAL was lost in the move"
        );
        assert_eq!(
            fs::read(store.cache().join(crate::mediafiles::DIR_NAME).join(MEDIA_FILE)).unwrap(),
            MEDIA_FILE_BYTES
        );
        assert_eq!(
            fs::read(store.0.join(crate::mediastore::DIR_NAME).join("lightning-key-id")).unwrap(),
            b"0011"
        );
        assert!(
            !store.cache().join(crate::mediastore::DIR_NAME).exists(),
            "the media store is still inside cache/"
        );
        assert!(recorded_durable(&store.0));
        assert!(present(&store.cache().join(CACHEDIR_TAG)));
    }

    #[tokio::test]
    async fn a_fresh_install_opens_its_caches_in_the_cache_directory() {
        let store = Store::new("fresh");
        let (config, _probe) = crate::mediastore::open_account_stores_with(
            &store.0,
            CrossProcessLockConfig::SingleProcess,
            true,
        )
        .await
        .unwrap();
        assert_eq!(placement_of(&store.0), store.split());
        assert!(store.cache().join(EVENT_CACHE_DB).is_file(), "the event cache is not in cache/");
        assert!(!store.0.join(EVENT_CACHE_DB).exists(), "an event cache in the store directory");
        assert!(store.0.join("matrix-sdk-crypto.sqlite3").is_file());
        assert!(store.0.join("matrix-sdk-state.sqlite3").is_file());
        assert!(!store.cache().join("matrix-sdk-crypto.sqlite3").exists());
        assert!(!store.cache().join("matrix-sdk-state.sqlite3").exists());
        assert_eq!(fs::read_to_string(store.cache().join(CACHEDIR_TAG)).unwrap(), CACHEDIR_TAG_BODY);
        assert!(recorded_durable(&store.0));
        assert_eq!(kept_files_dir(&store.0), Some(store.cache().join(crate::mediafiles::DIR_NAME)));
        drop(config);
    }

    #[tokio::test]
    async fn an_existing_install_is_moved_and_its_crypto_store_is_untouched() {
        let store = Store::new("migrate");
        legacy_install(&store.0).await;
        let durable = durable_bytes(&store.0);
        assert_eq!(durable.len(), 7, "the durable fixture is incomplete");
        assert_eq!(resolve(&store.0), store.legacy());

        assert_eq!(prepare(&store.0, true), store.split());
        assert_split_with_everything(&store);
        assert_eq!(durable_bytes(&store.0), durable, "a durable store changed");

        let moved = SqliteEventCacheStore::open_with_config(&SqliteStoreConfig::new(store.cache()))
            .await
            .expect("the moved event cache does not open");
        moved.close().await.unwrap();
        drop(moved);

        assert_eq!(migrate(&store.0).unwrap(), 0);
        assert_split_with_everything(&store);
        assert_eq!(durable_bytes(&store.0), durable);
    }

    #[tokio::test]
    async fn the_client_build_opens_the_moved_event_cache() {
        let store = Store::new("open-moved");
        crashed_event_cache(&store.0).await;
        media_fixture(&store.0).await;
        let (config, _probe) = crate::mediastore::open_account_stores_with(
            &store.0,
            CrossProcessLockConfig::SingleProcess,
            true,
        )
        .await
        .unwrap();
        assert_eq!(placement_of(&store.0), store.split());
        assert!(!store.0.join(EVENT_CACHE_DB).exists());
        assert!(!store.0.join(crate::mediafiles::DIR_NAME).exists());
        assert!(store.0.join(crate::mediastore::DIR_NAME).is_dir());
        assert!(!store.cache().join(crate::mediastore::DIR_NAME).exists());
        drop(config);
        assert_eq!(
            event_marker_in(&store.cache().join(EVENT_CACHE_DB)).as_deref(),
            Some(EVENT_MARKER)
        );
    }

    #[tokio::test]
    async fn a_process_without_the_profile_lock_moves_nothing() {
        let store = Store::new("unguarded");
        legacy_install(&store.0).await;
        let durable = durable_bytes(&store.0);
        let before = fs::read(store.0.join(EVENT_CACHE_DB)).unwrap();
        assert_eq!(prepare(&store.0, false), store.legacy());
        assert!(!store.cache().exists());
        assert_eq!(fs::read(store.0.join(EVENT_CACHE_DB)).unwrap(), before);
        assert!(present(&sidecar(&store.0.join(EVENT_CACHE_DB), "-wal")));
        assert_eq!(durable_bytes(&store.0), durable);
        assert_eq!(kept_files_dir(&store.0), Some(store.0.join(crate::mediafiles::DIR_NAME)));
    }

    #[tokio::test]
    async fn a_crash_at_any_step_is_finished_at_the_next_start() {
        let all = steps();
        assert_eq!(all.len(), 5);
        for (index, stop_at) in all.into_iter().enumerate() {
            let store = Store::new(&format!("crash-{index}"));
            legacy_install(&store.0).await;
            let durable = durable_bytes(&store.0);
            let result = migrate_with(&store.0, &mut |step| step != stop_at);
            assert_eq!(
                result.map_err(|err| err.kind()),
                Err(io::ErrorKind::Interrupted),
                "{stop_at:?}"
            );
            let half = prepare(&store.0, false);
            for (dir, name) in [
                (&half.event_cache, EVENT_CACHE_DB),
                (&half.media_store, crate::mediastore::DIR_NAME),
                (&half.kept_files, crate::mediafiles::DIR_NAME),
            ] {
                assert!(dir.join(name).exists(), "{stop_at:?}: {name} opened where it is not");
            }
            let expected = match stop_at {
                Step::CacheDir | Step::EventCache => "legacy",
                Step::MediaOutOfCache | Step::Dir(_) => "mixed",
                Step::Record => "split",
            };
            assert_eq!(half.name(&store.0), expected, "{stop_at:?}");
            assert_eq!(durable_bytes(&store.0), durable, "{stop_at:?}");

            assert_eq!(prepare(&store.0, true), store.split(), "{stop_at:?}");
            assert_split_with_everything(&store);
            assert_eq!(durable_bytes(&store.0), durable, "{stop_at:?}");
        }
    }

    #[tokio::test]
    async fn after_a_downgrade_the_copy_in_the_store_directory_wins() {
        let store = Store::new("downgrade");
        legacy_install(&store.0).await;
        assert_eq!(prepare(&store.0, true), store.split());
        sqlite_with_row(&store.0.join(EVENT_CACHE_DB), "lightning_marker", "newer");
        fs::create_dir_all(store.0.join(crate::mediafiles::DIR_NAME)).unwrap();
        fs::write(store.0.join(crate::mediafiles::DIR_NAME).join("newer.media"), b"n").unwrap();
        let unguarded = prepare(&store.0, false);
        assert_eq!(unguarded.event_cache, store.0, "the stale copy in cache/ was preferred");
        assert_eq!(unguarded.kept_files, store.0);
        assert_eq!(unguarded.media_store, store.0);

        assert_eq!(prepare(&store.0, true), store.split());
        assert_eq!(event_marker_in(&store.cache().join(EVENT_CACHE_DB)).as_deref(), Some("newer"));
        let files = store.cache().join(crate::mediafiles::DIR_NAME);
        assert!(files.join("newer.media").exists());
        assert!(!files.join(MEDIA_FILE).exists(), "the stale copy was merged, not replaced");
    }

    #[test]
    fn an_event_cache_that_is_not_a_database_is_dropped() {
        let store = Store::new("damaged");
        durable_fixture(&store.0);
        let durable = durable_bytes(&store.0);
        fs::create_dir_all(store.cache()).unwrap();
        sqlite_with_row(&store.cache().join(EVENT_CACHE_DB), "lightning_marker", "stale");
        assert_eq!(event_marker_in(&store.cache().join(EVENT_CACHE_DB)).as_deref(), Some("stale"));
        fs::write(store.0.join(EVENT_CACHE_DB), vec![b'x'; 4096]).unwrap();
        assert_eq!(prepare(&store.0, true), store.split());
        assert!(!store.0.join(EVENT_CACHE_DB).exists());
        assert!(!store.cache().join(EVENT_CACHE_DB).exists(), "the stale copy in cache/ survived");
        for suffix in SQLITE_SIDECARS {
            assert!(!present(&sidecar(&store.cache().join(EVENT_CACHE_DB), suffix)));
        }
        assert_eq!(durable_bytes(&store.0), durable);
    }

    #[test]
    fn an_event_cache_that_cannot_move_stays_in_use_where_it_is() {
        let store = Store::new("held");
        let db = store.0.join(EVENT_CACHE_DB);
        let writer = rusqlite::Connection::open(&db).unwrap();
        writer
            .execute_batch(
                "PRAGMA journal_mode = wal; PRAGMA wal_autocheckpoint = 0; \
                 CREATE TABLE lightning_marker (v TEXT); \
                 INSERT INTO lightning_marker (v) VALUES ('held');",
            )
            .unwrap();
        assert!(migrate(&store.0).is_err());
        assert!(!store.cache().exists(), "an empty cache/ was left behind");
        assert_eq!(prepare(&store.0, true), store.legacy());
        assert!(db.exists());
        drop(writer);
        assert_eq!(prepare(&store.0, true), store.split());
        assert_eq!(event_marker_in(&store.cache().join(EVENT_CACHE_DB)).as_deref(), Some("held"));
    }

    #[tokio::test]
    async fn the_caches_move_independently() {
        let store = Store::new("independent");
        media_fixture(&store.0).await;
        let db = store.0.join(EVENT_CACHE_DB);
        let writer = rusqlite::Connection::open(&db).unwrap();
        writer
            .execute_batch(
                "PRAGMA journal_mode = wal; PRAGMA wal_autocheckpoint = 0; \
                 CREATE TABLE lightning_marker (v TEXT); \
                 INSERT INTO lightning_marker (v) VALUES ('held');",
            )
            .unwrap();
        let placement = prepare(&store.0, true);
        assert_eq!(placement.event_cache, store.0);
        assert_eq!(placement.media_store, store.0);
        assert_eq!(placement.kept_files, store.cache());
        assert!(!recorded_durable(&store.0));
        drop(writer);
    }

    #[test]
    fn a_cache_path_that_is_not_a_directory_is_never_used_or_touched() {
        let store = Store::new("not-a-dir");
        fs::write(store.cache(), b"something else").unwrap();
        assert_eq!(prepare(&store.0, true), store.legacy());
        assert_eq!(fs::read(store.cache()).unwrap(), b"something else");
        assert_eq!(kept_files_dir(&store.0), Some(store.0.join(crate::mediafiles::DIR_NAME)));
    }

    #[tokio::test]
    async fn nothing_moves_under_a_store_this_process_holds() {
        let store = Store::new("held-in-process");
        legacy_install(&store.0).await;
        let held = std::sync::Arc::new(7u32);
        let mut probe = crate::storeclose::StoreProbe::default();
        probe.store("event_cache", &held);
        crate::storeclose::register(&store.0, probe);
        assert_eq!(prepare(&store.0, true), store.legacy());
        assert!(!store.cache().exists(), "moved under an open store");
        drop(held);
        assert_eq!(prepare(&store.0, true), store.split());
    }

    #[tokio::test]
    async fn the_cache_lives_inside_the_store_directory() {
        let store = Store::new("signout");
        legacy_install(&store.0).await;
        assert_eq!(prepare(&store.0, true), store.split());
        assert_eq!(store.cache().parent(), Some(store.0.as_path()));
        fs::remove_dir_all(&store.0).unwrap();
        assert!(!store.cache().exists());
    }

    mod rel_s03 {
        use super::*;

        fn dir_bytes(dir: &Path) -> BTreeMap<String, Vec<u8>> {
            let mut all = BTreeMap::new();
            for entry in fs::read_dir(dir).unwrap() {
                let entry = entry.unwrap();
                if entry.file_type().unwrap().is_file() {
                    let bytes = fs::read(entry.path()).unwrap();
                    all.insert(entry.file_name().to_string_lossy().into_owned(), bytes);
                }
            }
            all
        }

        fn media_locations(store: &Path) -> (PathBuf, PathBuf) {
            (
                store.join(crate::mediastore::DIR_NAME),
                store.join(CACHE_DIR).join(crate::mediastore::DIR_NAME),
            )
        }

        #[tokio::test]
        async fn media_fixture_is_a_closed_snapshot_with_both_media_items() {
            let store = Store::new("rel-s03-closed-media-fixture");
            let (root, _) = media_locations(&store.0);
            media_store_dir(&root).await;
            let db = root.join(crate::mediastore::MEDIA_DB);
            assert!(SQLITE_SIDECARS.iter().all(|suffix| !sidecar(&db, suffix).exists()));
            let before = dir_bytes(&root);
            let conn = rusqlite::Connection::open_with_flags(
                &db,
                rusqlite::OpenFlags::SQLITE_OPEN_READ_ONLY,
            )
            .unwrap();
            let mode: String = conn
                .query_row("PRAGMA journal_mode", [], |row| row.get(0))
                .unwrap();
            assert_eq!(mode, "delete", "fixture must not depend on WAL cleanup");
            drop(conn);
            assert_eq!(dir_bytes(&root), before);
            assert_eq!(fs::read(root.join("lightning-key-id")).unwrap(), b"0011");
            assert_media_bytes(&root).await;
        }

        #[test]
        fn media_store_lives_outside_disposable_cache() {
            let store = Store::new("rel-s03-media-placement");
            let placement = prepare(&store.0, true);
            let cache = store.cache();
            let media = placement.media_store.join(crate::mediastore::DIR_NAME);
            assert_eq!(placement.media_store, store.0);
            assert!(
                !media.starts_with(&cache),
                "the media store is inside the account's cache directory: {}",
                media.display()
            );
            assert!(media.starts_with(&store.0));
            assert_eq!(placement.kept_files, cache);
            let tag = fs::read_to_string(cache.join(CACHEDIR_TAG))
                .expect("the cache directory has no CACHEDIR.TAG");
            assert!(
                tag.starts_with("Signature: 8a477f597d28d172789f06886806bc55"),
                "the cache directory is not tagged disposable: {tag}"
            );
            assert_eq!(recorded_layout(&store.0), Layout::DurableV2);
        }

        #[tokio::test]
        async fn already_migrated_install_moves_media_back_out_of_cache() {
            let store = Store::new("rel-s03-reverse");
            v1_install(&store.0).await;
            let cache = store.cache();
            let (root, cached) = media_locations(&store.0);
            assert!(!root.exists());
            assert!(cached.is_dir());
            assert_eq!(resolve(&store.0), store.cache_split());
            assert_eq!(recorded_layout(&store.0), Layout::SplitV1);
            let durable = durable_bytes(&store.0);

            assert_eq!(prepare(&store.0, true), store.split());
            assert!(!cached.exists(), "the cache copy was left behind");
            assert!(root.is_dir());
            assert_eq!(recorded_layout(&store.0), Layout::DurableV2);
            assert_media_bytes(&root).await;
            assert_eq!(durable_bytes(&store.0), durable, "a durable store changed");
            assert!(cache.join(EVENT_CACHE_DB).is_file());
            assert!(cache.join(crate::mediafiles::DIR_NAME).is_dir());
            assert_eq!(prepare(&store.0, true), store.split());
        }

        #[tokio::test]
        async fn crash_at_each_media_move_step_is_recoverable() {
            let all = steps();
            assert_eq!(all.len(), 5);
            for v1 in [false, true] {
                for (index, stop_at) in all.iter().copied().enumerate() {
                    let store = Store::new(&format!(
                        "rel-s03-crash-{index}-{}",
                        if v1 { "v1" } else { "legacy" }
                    ));
                    if v1 {
                        v1_install(&store.0).await;
                    } else {
                        legacy_install(&store.0).await;
                    }
                    let durable = durable_digest(&store.0);
                    let result = migrate_with(&store.0, &mut |step| step != stop_at);
                    assert_eq!(
                        result.map_err(|err| err.kind()),
                        Err(io::ErrorKind::Interrupted),
                        "{stop_at:?} v1={v1}"
                    );
                    let half = prepare(&store.0, false);
                    assert!(!half.media_blocked, "{stop_at:?} v1={v1}");
                    let (root, cached) = media_locations(&store.0);
                    assert!(
                        root.is_dir() ^ cached.is_dir(),
                        "{stop_at:?} v1={v1}: not exactly one media store"
                    );
                    let chosen = if root.is_dir() { &root } else { &cached };
                    assert_eq!(
                        half.media_store.join(crate::mediastore::DIR_NAME).as_path(),
                        chosen.as_path(),
                        "{stop_at:?} v1={v1}: media opened where it is not"
                    );
                    assert_media_bytes(chosen).await;
                    assert_eq!(durable_digest(&store.0), durable, "{stop_at:?} v1={v1}");

                    assert_eq!(prepare(&store.0, true), store.split(), "{stop_at:?} v1={v1}");
                    assert_split_with_everything(&store);
                    assert!(root.is_dir(), "{stop_at:?} v1={v1}: media not moved out");
                    assert!(!cached.exists(), "{stop_at:?} v1={v1}: cache copy left");
                    assert_media_bytes(&root).await;
                    assert!(recorded_durable(&store.0), "{stop_at:?} v1={v1}");
                    assert_eq!(durable_digest(&store.0), durable, "{stop_at:?} v1={v1}");
                }
            }
        }

        #[tokio::test]
        async fn both_locations_present_without_marker_preserves_both() {
            for (index, marker) in
                [None, Some(LAYOUT_SPLIT), Some(LAYOUT_DURABLE)].into_iter().enumerate()
            {
                let store = Store::new(&format!("rel-s03-both-{index}"));
                let cache = store.cache();
                fs::create_dir_all(&cache).unwrap();
                let (root, cached) = media_locations(&store.0);
                media_store_dir_with(&root, b"root media bytes", b"root pinned bytes").await;
                media_store_dir_with(&cached, b"cache media bytes", b"cache pinned bytes").await;
                assert_eq!(
                    fs::read(root.join("lightning-key-id")).unwrap(),
                    fs::read(cached.join("lightning-key-id")).unwrap(),
                    "the fixture copies do not share a key id"
                );
                let marker_path = store.0.join(LAYOUT_FILE);
                if let Some(marker) = marker {
                    fs::write(&marker_path, marker).unwrap();
                }
                let marker_before = fs::read(&marker_path).ok();
                let root_before = dir_bytes(&root);
                let cache_before = dir_bytes(&cached);

                let placement = prepare(&store.0, true);
                assert!(placement.media_blocked, "the ambiguous layout was not blocked");
                assert_eq!(placement.name(&store.0), "blocked");
                assert_eq!(
                    fs::read(&marker_path).ok(),
                    marker_before,
                    "the layout marker was rewritten"
                );
                assert_eq!(dir_bytes(&root), root_before, "the account-store copy changed");
                assert_eq!(dir_bytes(&cached), cache_before, "the cache copy changed");
                assert_media_bytes_with(&root, b"root media bytes", b"root pinned bytes").await;
                assert_media_bytes_with(&cached, b"cache media bytes", b"cache pinned bytes")
                    .await;

                let again = prepare(&store.0, true);
                assert!(again.media_blocked, "the next start did not report the same block");
                assert!(root.is_dir() && cached.is_dir(), "a copy was deleted");
                assert_eq!(fs::read(&marker_path).ok(), marker_before);
            }
        }

        async fn assert_marker_blocks(store: &Store) {
            let marker = store.0.join(LAYOUT_FILE);
            let marker_before = fs::read(&marker).unwrap();
            let root_before = dir_bytes(&store.0);
            let media_before = dir_bytes(&store.0.join(crate::mediastore::DIR_NAME));
            let kept_before = dir_bytes(&store.0.join(crate::mediafiles::DIR_NAME));
            for may_change in [true, false, true] {
                let placement = prepare(&store.0, may_change);
                assert!(placement.media_blocked, "may_change={may_change}");
                assert_eq!(placement.name(&store.0), "blocked", "may_change={may_change}");
                assert!(
                    !store.cache().exists(),
                    "a blocked layout marker created cache/"
                );
                assert_eq!(fs::read(&marker).unwrap(), marker_before, "the marker was rewritten");
                assert_eq!(dir_bytes(&store.0), root_before, "the store directory changed");
                assert_eq!(
                    dir_bytes(&store.0.join(crate::mediastore::DIR_NAME)),
                    media_before,
                    "the media store changed"
                );
                assert_eq!(
                    dir_bytes(&store.0.join(crate::mediafiles::DIR_NAME)),
                    kept_before,
                    "the kept media changed"
                );
            }
        }

        #[tokio::test]
        async fn a_future_layout_marker_blocks_without_migrating() {
            let store = Store::new("rel-s03-future-marker");
            legacy_install(&store.0).await;
            fs::write(store.0.join(LAYOUT_FILE), b"durable-media-v99").unwrap();
            assert_marker_blocks(&store).await;
        }

        #[tokio::test]
        async fn an_unreadable_layout_marker_blocks_without_migrating() {
            let store = Store::new("rel-s03-unreadable-marker");
            legacy_install(&store.0).await;
            fs::write(store.0.join(LAYOUT_FILE), b"\xff\xfe\x00").unwrap();
            assert_marker_blocks(&store).await;
        }

        #[tokio::test]
        async fn old_media_metadata_error_blocks_and_preserves_the_fixture() {
            let store = Store::new("rel-s03-metadata-old-media");
            v1_install(&store.0).await;
            let cached = store.cache().join(crate::mediastore::DIR_NAME);
            let root = store.0.join(crate::mediastore::DIR_NAME);
            let key_before = fs::read(cached.join("lightning-key-id")).unwrap();
            let before = dir_bytes(&cached);
            assert!(!root.exists());
            let faults = Faults {
                old_media_presence_unknown: true,
                ..Default::default()
            };
            for _ in 0..2 {
                let placement = prepare_with_faults(&store.0, true, faults);
                assert!(placement.media_blocked);
                assert_eq!(placement.name(&store.0), "blocked");
                assert!(!root.exists(), "a competing store was created");
                assert!(!recorded_durable(&store.0));
                assert_eq!(dir_bytes(&cached), before, "the old fixture changed");
                assert_eq!(
                    fs::read(cached.join("lightning-key-id")).unwrap(),
                    key_before
                );
            }

            assert_eq!(prepare(&store.0, true), store.split());
            assert_eq!(fs::read(root.join("lightning-key-id")).unwrap(), key_before);
            assert_media_bytes(&root).await;
            assert!(recorded_durable(&store.0));
        }

        #[tokio::test]
        async fn unknown_cache_directory_presence_blocks_without_creating_cache() {
            let store = Store::new("rel-s03-metadata-cache");
            legacy_install(&store.0).await;
            let root_media = store.0.join(crate::mediastore::DIR_NAME);
            let before = dir_bytes(&root_media);
            let durable = durable_digest(&store.0);
            let faults = Faults {
                cache_dir_presence_unknown: true,
                ..Default::default()
            };
            for _ in 0..2 {
                let placement = prepare_with_faults(&store.0, true, faults);
                assert!(placement.media_blocked);
                assert_eq!(placement.name(&store.0), "blocked");
                assert!(!store.cache().exists(), "cache/ was created");
                assert_eq!(dir_bytes(&root_media), before, "the media store changed");
                assert_eq!(durable_digest(&store.0), durable, "a durable store changed");
            }

            assert_eq!(prepare(&store.0, true), store.split());
        }

        #[tokio::test]
        async fn an_unsupported_root_media_candidate_blocks_and_opens_nothing() {
            let store = Store::new("rel-s03-unsupported-root");
            let (config, probe) = crate::mediastore::open_account_stores_with(
                &store.0,
                CrossProcessLockConfig::SingleProcess,
                true,
            )
            .await
            .unwrap();
            drop((config, probe));
            let cached = store.cache().join(crate::mediastore::DIR_NAME);
            media_store_dir(&cached).await;
            fs::write(store.0.join(LAYOUT_FILE), LAYOUT_SPLIT).unwrap();
            let root = store.0.join(crate::mediastore::DIR_NAME);
            fs::write(&root, b"not a media store").unwrap();
            let root_before = fs::read(&root).unwrap();
            let cache_before = dir_bytes(&cached);
            let key_before = fs::read(cached.join("lightning-key-id")).unwrap();
            let owner = 20;
            crate::mediastore::set_key(
                owner,
                &store.0,
                Some(crate::mediastore::KeyBytes([0x5A; 32])),
                true,
            );

            let (config, probe) = crate::mediastore::open_account_stores_with(
                &store.0,
                CrossProcessLockConfig::SingleProcess,
                true,
            )
            .await
            .unwrap();
            assert_eq!(
                crate::mediastore::active(&store.0),
                crate::mediastore::Active::LayoutBlocked
            );
            drop((config, probe));

            assert!(root.is_file(), "the unsupported root candidate was replaced");
            assert_eq!(fs::read(&root).unwrap(), root_before);
            assert_eq!(dir_bytes(&cached), cache_before, "the cache media store changed");
            assert_eq!(fs::read(cached.join("lightning-key-id")).unwrap(), key_before);

            for _ in 0..2 {
                let placement = prepare(&store.0, true);
                assert!(placement.media_blocked);
                assert_eq!(placement.name(&store.0), "blocked");
                assert!(root.is_file());
                assert_eq!(fs::read(&root).unwrap(), root_before);
                assert_eq!(dir_bytes(&cached), cache_before);
            }
            crate::mediastore::forget(owner, &store.0);
        }

        #[tokio::test]
        async fn uncheckpointed_media_wal_survives_crashes_before_and_after_the_reverse_move() {
            for (index, stop_at) in
                [Step::MediaOutOfCache, Step::Dir(0), Step::Record].into_iter().enumerate()
            {
                let store = Store::new(&format!("rel-s03-wal-crash-{index}"));
                v1_wal_install(&store.0).await;
                let cached_media = store.cache().join(crate::mediastore::DIR_NAME);
                let key_before = fs::read(cached_media.join("lightning-key-id")).unwrap();
                let cached_wal =
                    sidecar(&cached_media.join(crate::mediastore::MEDIA_DB), "-wal");
                assert!(cached_wal.is_file(), "the fixture has no WAL");
                assert!(
                    fs::read(&cached_wal)
                        .unwrap()
                        .windows(PIN_WAL_BYTES.len())
                        .any(|window| window == PIN_WAL_BYTES),
                    "the fixture's pinned row is not uncheckpointed"
                );

                let result = migrate_with(&store.0, &mut |step| step != stop_at);
                assert_eq!(
                    result.map_err(|err| err.kind()),
                    Err(io::ErrorKind::Interrupted),
                    "{stop_at:?}"
                );
                let half = prepare(&store.0, false);
                let (root, cached) = media_locations(&store.0);
                assert!(root.is_dir() ^ cached.is_dir(), "{stop_at:?}");
                let chosen = if root.is_dir() { &root } else { &cached };
                assert_eq!(
                    half.media_store.join(crate::mediastore::DIR_NAME).as_path(),
                    chosen.as_path(),
                    "{stop_at:?}: media opened where it is not"
                );
                assert_eq!(
                    fs::read(chosen.join("lightning-key-id")).unwrap(),
                    key_before,
                    "{stop_at:?}: the key marker was lost"
                );
                let wal = sidecar(&chosen.join(crate::mediastore::MEDIA_DB), "-wal");
                assert!(wal.is_file(), "{stop_at:?}: the WAL did not travel with the store");
                assert!(
                    fs::read(&wal)
                        .unwrap()
                        .windows(PIN_WAL_BYTES.len())
                        .any(|window| window == PIN_WAL_BYTES),
                    "{stop_at:?}: the pinned row was lost from the WAL"
                );
                assert_media_bytes_with(chosen, b"media bytes", PIN_WAL_BYTES).await;

                assert_eq!(prepare(&store.0, true), store.split(), "{stop_at:?}");
                assert_eq!(
                    fs::read(root.join("lightning-key-id")).unwrap(),
                    key_before,
                    "{stop_at:?}: the key marker was lost after the move"
                );
                assert_media_bytes_with(&root, b"media bytes", PIN_WAL_BYTES).await;
            }
        }

        #[tokio::test]
        async fn rename_failure_defers() {
            let store = Store::new("rel-s03-rename");
            v1_install(&store.0).await;
            let cache = store.cache();
            let result = migrate_with_failed_media_rename(&store.0, &mut |_| true);
            let err = result.expect_err("the media rename did not fail");
            assert_eq!(err.kind(), io::ErrorKind::PermissionDenied, "{err:?}");
            let (root, cached) = media_locations(&store.0);
            assert!(cached.is_dir(), "the old media store did not stay authoritative");
            assert!(!root.exists(), "the media store was moved despite the failure");
            assert!(!recorded_durable(&store.0));

            let deferred = prepare(&store.0, false);
            assert_eq!(deferred.media_store, cache);
            assert!(!deferred.media_blocked);
            assert_media_bytes(&cached).await;

            assert_eq!(prepare(&store.0, true), store.split());
            assert!(root.is_dir());
            assert!(!cached.exists());
            assert!(recorded_durable(&store.0));
            assert_media_bytes(&root).await;
        }

        #[tokio::test]
        async fn crypto_and_state_bytes_unchanged_by_media_move() {
            for v1 in [false, true] {
                let store = Store::new(&format!(
                    "rel-s03-durable-{}",
                    if v1 { "v1" } else { "legacy" }
                ));
                if v1 {
                    v1_install(&store.0).await;
                } else {
                    legacy_install(&store.0).await;
                }
                let before = durable_bytes(&store.0);
                let digest = durable_digest(&store.0);
                assert!(before.contains_key("matrix-sdk-crypto.sqlite3"));
                assert!(before.contains_key("matrix-sdk-state.sqlite3"));

                assert_eq!(prepare(&store.0, true), store.split(), "v1={v1}");
                assert_eq!(durable_bytes(&store.0), before, "a durable store changed (v1={v1})");
                assert_eq!(durable_digest(&store.0), digest, "a durable store changed (v1={v1})");
                assert!(store.0.join("matrix-sdk-crypto.sqlite3").is_file());
                assert!(store.0.join("matrix-sdk-state.sqlite3").is_file());
                assert!(!store.cache().join("matrix-sdk-crypto.sqlite3").exists());
                assert!(!store.cache().join("matrix-sdk-state.sqlite3").exists());
            }
        }
    }

    mod rel_s05 {
        use super::*;

        use crate::mediastore::{Active, KeyBytes, OnDisk};

        fn dir_bytes(dir: &Path) -> BTreeMap<String, Vec<u8>> {
            let mut all = BTreeMap::new();
            for entry in fs::read_dir(dir).unwrap().flatten() {
                let name = entry.file_name().to_string_lossy().into_owned();
                // A closed SQLite store removes its sidecars on its own schedule.
                if name.ends_with("-wal") || name.ends_with("-shm") || name.ends_with("-journal") {
                    continue;
                }
                if entry.file_type().unwrap().is_file() {
                    all.insert(name, fs::read(entry.path()).unwrap());
                }
            }
            all
        }

        async fn legacy_pending_store(store: &Path) {
            let legacy = SqliteMediaStore::open_with_config(&SqliteStoreConfig::new(store))
                .await
                .unwrap();
            legacy
                .add_media_content(
                    &request(PIN_URI),
                    PIN_BYTES.to_vec(),
                    IgnoreMediaRetentionPolicy::Yes,
                )
                .await
                .unwrap();
            legacy.close().await.unwrap();
        }

        #[tokio::test]
        async fn a_partially_written_layout_marker_preserves_both_media_stores() {
            let store = Store::new("rel-s05-partial-marker");
            let cache = store.cache();
            fs::create_dir_all(&cache).unwrap();
            let root = store.0.join(crate::mediastore::DIR_NAME);
            let cached = cache.join(crate::mediastore::DIR_NAME);
            media_store_dir(&root).await;
            media_store_dir(&cached).await;
            fs::write(store.0.join(LAYOUT_FILE), "durable-media-v").unwrap();
            let root_before = dir_bytes(&root);
            let cache_before = dir_bytes(&cached);

            let placement = prepare(&store.0, true);
            assert!(placement.media_blocked, "a partial marker chose a winner");
            assert_eq!(placement.name(&store.0), "blocked");
            assert!(!recorded_durable(&store.0));
            assert_eq!(dir_bytes(&root), root_before, "the account-store copy changed");
            assert_eq!(dir_bytes(&cached), cache_before, "the cache copy changed");
            assert_media_bytes(&root).await;
            assert_media_bytes(&cached).await;

            let again = prepare(&store.0, true);
            assert!(again.media_blocked, "the next start did not report the same block");
            assert!(root.is_dir() && cached.is_dir(), "a copy was deleted");

            fs::write(store.0.join(LAYOUT_FILE), LAYOUT_DURABLE).unwrap();
            let still_blocked = prepare(&store.0, true);
            assert!(still_blocked.media_blocked, "a layout version alone cannot prove ownership");
            assert!(root.is_dir() && cached.is_dir(), "a complete marker deleted a copy");
            assert_media_bytes(&root).await;
            assert_media_bytes(&cached).await;

            let preserved = store.0.join("preserved-media");
            fs::rename(&cached, &preserved).unwrap();
            let picked = prepare(&store.0, true);
            assert!(!picked.media_blocked);
            assert_eq!(picked.media_store, store.0);
            assert!(root.is_dir() && preserved.is_dir(), "both copies must survive resolution");
            assert_media_bytes(&preserved).await;
        }

        #[tokio::test]
        async fn a_layout_marker_write_failure_keeps_every_store_and_is_retried() {
            let store = Store::new("rel-s05-marker-write");
            v1_install(&store.0).await;
            let cache = store.cache();
            let root = store.0.join(crate::mediastore::DIR_NAME);
            let cached = cache.join(crate::mediastore::DIR_NAME);
            let marker = store.0.join(LAYOUT_FILE);
            let durable = durable_digest(&store.0);

            let temp = marker.with_extension("tmp");
            fs::create_dir(&temp).unwrap();
            let placement = prepare(&store.0, true);
            assert_eq!(placement, store.split());
            assert!(!recorded_durable(&store.0), "a failed marker write reported a recorded layout");
            assert_eq!(fs::read_to_string(&marker).unwrap(), LAYOUT_SPLIT);
            assert!(temp.is_dir(), "the marker writer encountered the injected fault");
            assert!(root.is_dir() && !cached.exists(), "the media store did not move");
            assert_media_bytes(&root).await;
            assert_eq!(durable_digest(&store.0), durable, "a durable store changed");

            fs::remove_dir(&temp).unwrap();
            assert_eq!(prepare(&store.0, true), store.split());
            assert!(recorded_durable(&store.0));
            assert!(!temp.exists(), "a marker temporary file survived");
            assert_media_bytes(&root).await;
            assert_eq!(durable_digest(&store.0), durable);
        }

        #[tokio::test]
        async fn a_read_only_media_move_preserves_the_pending_payload_and_state() {
            let store = Store::new("rel-s05-read-only-move");
            let cache = store.cache();
            let key = [0x6B; 32];
            crate::mediastore::set_key(903, &store.0, Some(KeyBytes(key)), true);
            let plain = SqliteStoreConfig::new(&store.0);
            let (media, active) =
                crate::mediastore::open_media_in(&store.0, &cache, false, &plain).await.unwrap();
            assert_eq!(active.state_name(), "encrypted_admits");
            let crate::mediastore::OpenedMedia::Sqlite(media) = media else {
                panic!("the keyed fixture was not opened")
            };
            media.add_media_content(
                &request(PIN_URI), PIN_BYTES.to_vec(), IgnoreMediaRetentionPolicy::Yes,
            ).await.unwrap();
            media.close().await.unwrap();
            drop(media);
            fs::write(store.0.join(LAYOUT_FILE), LAYOUT_SPLIT).unwrap();

            let err = migrate_with_failed_media_rename(&store.0, &mut |_| true).unwrap_err();
            assert_eq!(err.kind(), io::ErrorKind::PermissionDenied);
            let deferred = prepare(&store.0, false);
            assert_eq!(deferred.media_store, cache);
            assert!(!deferred.media_blocked);
            assert!(!recorded_durable(&store.0));
            let (media, active) = crate::mediastore::open_media_in(
                &store.0, &deferred.media_store, deferred.media_blocked, &plain,
            ).await.unwrap();
            assert!(active.persists());
            assert_eq!(active.state_name(), "encrypted_admits");
            let crate::mediastore::OpenedMedia::Sqlite(media) = media else {
                panic!("the preserved store was not opened")
            };
            assert_eq!(
                media.get_media_content(&request(PIN_URI)).await.unwrap().as_deref(),
                Some(PIN_BYTES),
            );
            media.close().await.unwrap();
            drop(media);

            let moved = prepare(&store.0, true);
            assert_eq!(moved, store.split());
            assert!(recorded_durable(&store.0));
            let (media, active) = crate::mediastore::open_media_in(
                &store.0, &moved.media_store, moved.media_blocked, &plain,
            ).await.unwrap();
            assert_eq!(active.state_name(), "encrypted_admits");
            let crate::mediastore::OpenedMedia::Sqlite(media) = media else {
                panic!("the migrated store was not opened")
            };
            assert_eq!(
                media.get_media_content(&request(PIN_URI)).await.unwrap().as_deref(),
                Some(PIN_BYTES),
            );
            media.close().await.unwrap();
            crate::mediastore::forget(903, &store.0);
        }

        #[tokio::test]
        async fn an_open_media_store_is_not_moved_out_of_the_cache() {
            let store = Store::new("rel-s05-media-held");
            v1_install(&store.0).await;
            let root = store.0.join(crate::mediastore::DIR_NAME);
            let cached = store.cache().join(crate::mediastore::DIR_NAME);
            let held = std::sync::Arc::new(7u32);
            let mut probe = crate::storeclose::StoreProbe::default();
            probe.store("media", &held);
            crate::storeclose::register(&store.0, probe);

            assert_eq!(prepare(&store.0, true), store.cache_split());
            assert!(cached.is_dir(), "the open media store was moved");
            assert!(!root.exists(), "the media store was moved under an open handle");
            assert_media_bytes(&cached).await;
            drop(held);
            assert_eq!(prepare(&store.0, true), store.split());
            assert!(root.is_dir());
            assert!(!cached.exists());
            assert_media_bytes(&root).await;
        }

        #[tokio::test]
        async fn two_accounts_opening_together_keep_their_own_store_and_key() {
            let a = Store::new("rel-s05-switch-a");
            let b = Store::new("rel-s05-switch-b");
            legacy_pending_store(&a.0).await;
            let key_a = [0xA5; 32];
            let key_b = [0x5A; 32];
            crate::mediastore::set_key(901, &a.0, Some(KeyBytes(key_a)), true);
            crate::mediastore::set_key(902, &b.0, Some(KeyBytes(key_b)), true);

            let (opened_a, opened_b) = tokio::join!(
                crate::mediastore::open_account_stores_with(
                    &a.0,
                    CrossProcessLockConfig::SingleProcess,
                    true,
                ),
                crate::mediastore::open_account_stores_with(
                    &b.0,
                    CrossProcessLockConfig::SingleProcess,
                    true,
                ),
            );
            let (config_a, probe_a) = opened_a.expect("the pending account does not open");
            let (config_b, probe_b) = opened_b.expect("the fresh account does not open");
            assert_eq!(placement_of(&a.0), a.split());
            assert_eq!(placement_of(&b.0), b.split());
            assert_eq!(crate::mediastore::active(&a.0), Active::Legacy);
            assert_eq!(
                crate::mediastore::active(&b.0),
                Active::Encrypted { admits_encrypted: true }
            );
            let dir_b = b.0.join(crate::mediastore::DIR_NAME);
            assert_eq!(crate::mediastore::on_disk(&dir_b, &key_b), OnDisk::Matches);
            assert_eq!(crate::mediastore::on_disk(&dir_b, &key_a), OnDisk::Differs);
            assert!(!a.0.join(crate::mediastore::DIR_NAME).join(crate::mediastore::MEDIA_DB).exists(),
                    "the pending account's session was retargeted to an encrypted store");
            drop((config_a, probe_a));
            drop((config_b, probe_b));

            let plain = SqliteStoreConfig::new(&a.0);
            let (media, active) = crate::mediastore::open_media(&a.0, &plain).await.unwrap();
            assert_eq!(active, Active::Legacy);
            let crate::mediastore::OpenedMedia::Sqlite(media) = media else {
                panic!("the pending account's store was not opened")
            };
            assert_eq!(
                media.get_media_content(&request(PIN_URI)).await.unwrap().as_deref(),
                Some(PIN_BYTES),
                "the other account's open dropped this account's pending payload"
            );
            crate::mediastore::forget(901, &a.0);
            crate::mediastore::forget(902, &b.0);
        }
    }

}
