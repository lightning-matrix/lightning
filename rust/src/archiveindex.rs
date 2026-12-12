//! Ephemeral encrypted viewer index for an offline age/tar archive.
//!
//! The archive is decrypted as a stream into a fresh SQLCipher database
//! keyed by a caller-supplied random key that is never persisted. Nothing
//! is exposed until the age stream authenticates through EOF, the final
//! manifest digests match, and every entry fits the generated-name subset.

use std::collections::{BTreeMap, HashMap, HashSet};
use std::ffi::{c_char, CString};
use std::io::{self, BufReader, Read};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

use rusqlite::{params, Connection, OptionalExtension};
use serde_json::{json, Value};
use sha2::{Digest, Sha256};

const MAX_ARCHIVE_BYTES: u64 = 10 * 1024 * 1024 * 1024;
const MAX_WORK_FACTOR: u8 = 18;
const MAX_RECORD_BYTES: usize = 512 * 1024;
const MAX_MESSAGES_PER_ROOM: usize = 100_000;
const MAX_FORMAT_BYTES: u64 = 256 * 1024;
const MAX_MANIFEST_BYTES: u64 = 1024 * 1024;
const MAX_SETTINGS_BYTES: u64 = 512 * 1024;
const MAX_MEDIA_BYTES: u64 = 512 * 1024 * 1024;
const MAX_TOTAL_MEDIA_BYTES: u64 = 2 * 1024 * 1024 * 1024;
const MAX_JSONL_BYTES: u64 = 2 * 1024 * 1024 * 1024;
// tar-rs Builder::finish writes 1024 zero trailer bytes and the entries iterator consumes at most one block of them.
const MAX_TAR_TAIL_BYTES: u64 = 1024;
const INDEX_FILE: &str = "archive-index.db";
const BINDING_PREFIX: &str = "lightning-secret-envelope/";
const MAX_BINDING_LINE: usize = 200;
const MAX_TAR_TAIL_BYTES: u64 = 1024 * 1024;

#[derive(Debug)]
pub(crate) enum ArchiveError {
    WrongPassphrase,
    Tampered,
    Truncated,
    Cancelled,
    Invalid,
    Unsupported,
    Io,
}

impl ArchiveError {
    fn code(&self) -> &'static str {
        match self {
            ArchiveError::WrongPassphrase => "wrong-passphrase",
            ArchiveError::Tampered => "tampered",
            ArchiveError::Truncated => "truncated",
            ArchiveError::Cancelled => "cancelled",
            ArchiveError::Invalid => "invalid-archive",
            ArchiveError::Unsupported => "unsupported",
            ArchiveError::Io => "io",
        }
    }
}

impl std::fmt::Display for ArchiveError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{}", self.code())
    }
}

impl std::error::Error for ArchiveError {}

fn check_cancel(cancelled: &AtomicBool) -> Result<(), ArchiveError> {
    if cancelled.load(Ordering::Relaxed) {
        Err(ArchiveError::Cancelled)
    } else {
        Ok(())
    }
}

fn wipe(bytes: &mut [u8]) {
    for byte in bytes.iter_mut() {
        unsafe { std::ptr::write_volatile(byte, 0) };
    }
}

#[derive(Default, Clone)]
struct EntryDigest {
    bytes: u64,
    sha256: String,
}

struct Index {
    conn: Option<Connection>,
    dir: PathBuf,
    archive_id: String,
    generation: String,
    coverage: Value,
}

impl Drop for Index {
    fn drop(&mut self) {
        self.conn = None;
        remove_index_files(&self.dir);
    }
}

fn remove_index_files(dir: &Path) {
    for suffix in ["", "-wal", "-shm", "-journal"] {
        let _ = std::fs::remove_file(dir.join(format!("{INDEX_FILE}{suffix}")));
    }
}

type HandleMap = HashMap<u64, Arc<Mutex<Index>>>;
static HANDLES: Mutex<Option<HandleMap>> = Mutex::new(None);
static CANCELS: Mutex<Option<HashMap<u64, Arc<AtomicBool>>>> = Mutex::new(None);
static NEXT_HANDLE: AtomicU64 = AtomicU64::new(1);

fn register_cancel(op_id: u64) -> Arc<AtomicBool> {
    let mut guard = CANCELS.lock().unwrap();
    let map = guard.get_or_insert_with(HashMap::new);
    if let Some(flag) = map.remove(&op_id) {
        return flag;
    }
    let flag = Arc::new(AtomicBool::new(false));
    map.insert(op_id, Arc::clone(&flag));
    flag
}

fn drop_cancel(op_id: u64) {
    if let Ok(mut guard) = CANCELS.lock() {
        if let Some(map) = guard.as_mut() {
            map.remove(&op_id);
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_open_cancel(op_id: u64) {
    if let Ok(mut guard) = CANCELS.lock() {
        let map = guard.get_or_insert_with(HashMap::new);
        match map.get(&op_id) {
            Some(flag) => flag.store(true, Ordering::Relaxed),
            None => {
                map.insert(op_id, Arc::new(AtomicBool::new(true)));
            }
        }
    }
}

fn apply_key(conn: &Connection, key: &[u8]) -> Result<(), ArchiveError> {
    if !cfg!(feature = "sqlcipher") {
        return Err(ArchiveError::Unsupported);
    }
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut sql = Vec::with_capacity(key.len() * 2 + 32);
    sql.extend_from_slice(b"PRAGMA key = \"x'");
    for &byte in key {
        sql.push(HEX[usize::from(byte >> 4)]);
        sql.push(HEX[usize::from(byte & 0x0f)]);
    }
    sql.extend_from_slice(b"'\";");
    let text = std::str::from_utf8(&sql).map_err(|_| ArchiveError::Unsupported)?;
    let result = conn.execute_batch(text);
    wipe(&mut sql);
    result.map_err(|_| ArchiveError::Unsupported)?;
    let version: Option<String> = conn
        .query_row("PRAGMA cipher_version", [], |r| r.get(0))
        .optional()
        .ok()
        .flatten()
        .filter(|v: &String| !v.trim().is_empty());
    if version.is_none() {
        return Err(ArchiveError::Unsupported);
    }
    Ok(())
}

fn decode_key_hex(value: &str) -> Option<Vec<u8>> {
    if value.len() != 64 {
        return None;
    }
    let bytes = value.as_bytes();
    let mut key = vec![0u8; 32];
    for (index, chunk) in bytes.chunks_exact(2).enumerate() {
        let nibble = |b: u8| -> Option<u8> {
            match b {
                b'0'..=b'9' => Some(b - b'0'),
                b'a'..=b'f' => Some(b - b'a' + 10),
                b'A'..=b'F' => Some(b - b'A' + 10),
                _ => None,
            }
        };
        key[index] = (nibble(chunk[0])? << 4) | nibble(chunk[1])?;
    }
    Some(key)
}

#[derive(Clone, Copy, PartialEq, Eq, Hash)]
enum EntryKind {
    Format,
    Manifest,
    Settings,
    Room(u32),
    Media(u32),
}

fn classify_entry(name: &str) -> Option<EntryKind> {
    match name {
        "format.json" => Some(EntryKind::Format),
        "manifest.json" => Some(EntryKind::Manifest),
        "settings.json" => Some(EntryKind::Settings),
        _ => {
            let rest = name.strip_prefix("rooms/")?;
            let digits = rest.strip_suffix(".jsonl")?;
            let ordinal = parse_ordinal(digits)?;
            return Some(EntryKind::Room(ordinal));
        }
    }
}

fn parse_ordinal(text: &str) -> Option<u32> {
    if text.is_empty()
        || !text.bytes().all(|b| b.is_ascii_digit())
        || (text.len() > 1 && text.starts_with('0'))
    {
        return None;
    }
    text.parse().ok()
}

fn kind_cap(kind: EntryKind) -> u64 {
    match kind {
        EntryKind::Format => MAX_FORMAT_BYTES,
        EntryKind::Manifest => MAX_MANIFEST_BYTES,
        EntryKind::Settings => MAX_SETTINGS_BYTES,
        EntryKind::Room(_) => MAX_JSONL_BYTES,
        EntryKind::Media(_) => MAX_MEDIA_BYTES,
    }
}

fn json_str<'a>(object: &'a Value, keys: &[&str]) -> Option<&'a str> {
    for key in keys {
        if let Some(value) = object.get(*key).and_then(Value::as_str) {
            return Some(value);
        }
    }
    None
}

fn json_i64(object: &Value, keys: &[&str]) -> Option<i64> {
    for key in keys {
        if let Some(value) = object.get(*key) {
            if let Some(number) = value.as_i64() {
                return Some(number);
            }
            if let Some(number) = value.as_u64() {
                return i64::try_from(number).ok();
            }
        }
    }
    None
}

fn json_bool(object: &Value, keys: &[&str]) -> bool {
    keys.iter().any(|key| object.get(*key).and_then(Value::as_bool).unwrap_or(false))
}


fn normalize_entry_name(name: &str) -> String {
    name.strip_prefix("./").unwrap_or(name).trim_end_matches('/').to_owned()
}

fn manifest_entries(manifest: &Value) -> Option<BTreeMap<String, EntryDigest>> {
    let mut out = BTreeMap::new();
    let entries = manifest.get("entries")?.as_array()?;
    for item in entries {
        let object = item.as_object()?;
        if object.len() != 3 {
            return None;
        }
        let name = object.get("name")?.as_str()?;
        let bytes = object.get("bytes")?.as_u64()?;
        let sha256 = object.get("sha256")?.as_str()?;
        if name.is_empty()
            || sha256.len() != 64
            || !sha256
                .bytes()
                .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
        {
            return None;
        }
        let key = normalize_entry_name(name);
        if key.is_empty() {
            return None;
        }
        if out
            .insert(key, EntryDigest { bytes, sha256: sha256.to_owned() })
            .is_some()
        {
            return None;
        }
    }
    Some(out)
}

fn manifest_room_name(manifest: &Value, format: &Value, ordinal: u32, room_id: &str) -> Option<String> {
    for source in [manifest, format] {
        if let Some(rooms) = source.get("rooms").and_then(Value::as_array) {
            for room in rooms {
                let matches_ordinal = json_i64(room, &["ordinal", "index"])
                    .map(|value| value >= 0 && value as u32 == ordinal)
                    .unwrap_or(false);
                let matches_id = json_str(room, &["room_id", "roomId", "id"])
                    .map(|value| value == room_id)
                    .unwrap_or(false);
                if matches_ordinal || matches_id {
                    if let Some(name) = json_str(room, &["name", "display_name", "displayName"]) {
                        return Some(name.to_owned());
                    }
                }
            }
        }
    }
    None
}

fn sniff_mime(bytes: &[u8]) -> &'static str {
    if bytes.starts_with(b"\x89PNG\r\n\x1a\n") {
        "image/png"
    } else if bytes.starts_with(&[0xff, 0xd8, 0xff]) {
        "image/jpeg"
    } else if bytes.starts_with(b"GIF8") {
        "image/gif"
    } else if bytes.len() >= 12 && &bytes[0..4] == b"RIFF" && &bytes[8..12] == b"WEBP" {
        "image/webp"
    } else if bytes.len() >= 12 && &bytes[4..8] == b"ftyp" {
        "video/mp4"
    } else {
        "application/octet-stream"
    }
}

fn map_age_error(error: age::DecryptError) -> ArchiveError {
    match error {
        age::DecryptError::NoMatchingKeys
        | age::DecryptError::KeyDecryptionFailed
        | age::DecryptError::DecryptionFailed => ArchiveError::WrongPassphrase,
        age::DecryptError::Io(error) if error.kind() == io::ErrorKind::UnexpectedEof => {
            ArchiveError::Truncated
        }
        _ => ArchiveError::Tampered,
    }
}

struct HashedReader<R: Read> {
    inner: R,
    hasher: Sha256,
    total: u64,
}

impl<R: Read> Read for HashedReader<R> {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        let count = self.inner.read(buf)?;
        self.hasher.update(&buf[..count]);
        self.total += count as u64;
        Ok(count)
    }
}

fn read_capped_entry<R: Read>(reader: &mut HashedReader<R>, cap: u64) -> Result<Vec<u8>, ArchiveError> {
    let mut out = Vec::new();
    let mut chunk = [0u8; 16 * 1024];
    loop {
        let count = reader.read(&mut chunk).map_err(|_| ArchiveError::Truncated)?;
        if count == 0 {
            break;
        }
        if out.len() as u64 + count as u64 > cap {
            return Err(ArchiveError::Invalid);
        }
        out.extend_from_slice(&chunk[..count]);
    }
    Ok(out)
}

struct RecordReader<R: Read> {
    source: R,
    pending: Vec<u8>,
    eof: bool,
}

impl<R: Read> RecordReader<R> {
    fn next_line(&mut self, cancelled: &AtomicBool) -> Result<Option<Vec<u8>>, ArchiveError> {
        loop {
            if let Some(position) = self.pending.iter().position(|&b| b == b'\n') {
                let mut line: Vec<u8> = self.pending.drain(..=position).collect();
                line.pop();
                if line.len() > MAX_RECORD_BYTES {
                    return Err(ArchiveError::Invalid);
                }
                return Ok(Some(line));
            }
            if self.eof {
                if self.pending.is_empty() {
                    return Ok(None);
                }
                if self.pending.len() > MAX_RECORD_BYTES {
                    return Err(ArchiveError::Invalid);
                }
                return Ok(Some(std::mem::take(&mut self.pending)));
            }
            check_cancel(cancelled)?;
            let mut chunk = [0u8; 16 * 1024];
            let count = self.source.read(&mut chunk).map_err(|_| ArchiveError::Truncated)?;
            if count == 0 {
                self.eof = true;
            } else {
                if self.pending.len() + count > MAX_RECORD_BYTES + 1 {
                    return Err(ArchiveError::Invalid);
                }
                self.pending.extend_from_slice(&chunk[..count]);
            }
        }
    }
}

fn record_body(record: &Value) -> Option<String> {
    if let Some(body) = json_str(record, &["body", "text", "message", "plain", "plaintext"]) {
        return Some(body.to_owned());
    }
    if let Some(content) = record.get("content") {
        if let Some(body) = json_str(content, &["body", "text"]) {
            return Some(body.to_owned());
        }
    }
    None
}

fn record_media(record: &Value) -> Option<i64> {
    if let Some(ordinal) = json_i64(record, &["media_ordinal", "mediaOrdinal", "media"]) {
        return Some(ordinal);
    }
    if let Some(array) = record.get("media").and_then(Value::as_array) {
        return array.first().and_then(|v| v.as_i64().or_else(|| json_i64(v, &["ordinal", "index"])));
    }
    if let Some(array) = record.get("media_refs").and_then(Value::as_array) {
        return array.first().and_then(|v| v.as_i64().or_else(|| json_i64(v, &["ordinal", "index"])));
    }
    None
}

fn read_binding_line<R: Read>(reader: &mut R) -> Result<Vec<u8>, ArchiveError> {
    let mut line = Vec::new();
    loop {
        let mut byte = [0u8; 1];
        match reader.read(&mut byte) {
            Ok(0) => return Err(ArchiveError::Truncated),
            Ok(_) => {
                line.push(byte[0]);
                if byte[0] == b'\n' {
                    return Ok(line);
                }
                if line.len() >= MAX_BINDING_LINE {
                    return Err(ArchiveError::Invalid);
                }
            }
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) if error.kind() == io::ErrorKind::UnexpectedEof => {
                return Err(ArchiveError::Truncated)
            }
            Err(_) => return Err(ArchiveError::Tampered),
        }
    }
}

fn parse_binding_line(line: &[u8]) -> Result<(), ArchiveError> {
    let text = std::str::from_utf8(line).map_err(|_| ArchiveError::Invalid)?;
    let text = text.strip_suffix('\n').ok_or(ArchiveError::Invalid)?;
    let rest = text.strip_prefix(BINDING_PREFIX).ok_or(ArchiveError::Invalid)?;
    let mut parts = rest.split(' ');
    let version: u32 = parts
        .next()
        .ok_or(ArchiveError::Invalid)?
        .parse()
        .map_err(|_| ArchiveError::Invalid)?;
    if version != 1 {
        return Err(ArchiveError::Unsupported);
    }
    if parts.next() != Some("archive") {
        return Err(ArchiveError::Invalid);
    }
    let account = parts.next().ok_or(ArchiveError::Invalid)?;
    if parts.next().is_some()
        || account.is_empty()
        || account.len() > 128
        || !account.bytes().all(|byte| {
            byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_' | b'.' | b':' | b'@')
        })
    {
        return Err(ArchiveError::Invalid);
    }
    Ok(())
}

pub(crate) fn open_index(
    archive_path: &Path,
    passphrase: &str,
    key_hex: &str,
    scratch_dir: &Path,
    cancelled: &AtomicBool,
) -> Result<(u64, Arc<Mutex<Index>>), ArchiveError> {
    check_cancel(cancelled)?;
    let mut key = decode_key_hex(key_hex).ok_or(ArchiveError::Invalid)?;
    let result = open_index_keyed(archive_path, passphrase, &mut key, scratch_dir, cancelled);
    if result.is_err() {
        wipe(&mut key);
        remove_index_files(scratch_dir);
    }
    result
}

fn open_index_keyed(
    archive_path: &Path,
    passphrase: &str,
    key: &mut Vec<u8>,
    scratch_dir: &Path,
    cancelled: &AtomicBool,
) -> Result<(u64, Arc<Mutex<Index>>), ArchiveError> {
    std::fs::create_dir_all(scratch_dir).map_err(|_| ArchiveError::Io)?;
    remove_index_files(scratch_dir);
    let metadata = std::fs::metadata(archive_path).map_err(|_| ArchiveError::Io)?;
    if !metadata.is_file() || metadata.len() == 0 || metadata.len() > MAX_ARCHIVE_BYTES {
        return Err(ArchiveError::Invalid);
    }
    let conn = Connection::open(scratch_dir.join(INDEX_FILE)).map_err(|_| ArchiveError::Io)?;
    apply_key(&conn, key)?;
    wipe(key);
    key.clear();
    conn.execute_batch(
        "CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
         CREATE TABLE rooms (ordinal INTEGER PRIMARY KEY, room_id TEXT NOT NULL,
           name TEXT NOT NULL, message_count INTEGER NOT NULL, coverage TEXT NOT NULL);
         CREATE TABLE messages (room_ordinal INTEGER NOT NULL, seq INTEGER NOT NULL,
           event_id TEXT NOT NULL, sender TEXT NOT NULL, display_name TEXT NOT NULL,
           ts INTEGER NOT NULL, body TEXT NOT NULL, media_ordinal INTEGER,
           redacted INTEGER NOT NULL, undecryptable INTEGER NOT NULL,
           PRIMARY KEY (room_ordinal, seq));
         CREATE INDEX messages_event ON messages (event_id);
         CREATE TABLE media (ordinal INTEGER PRIMARY KEY, mime TEXT NOT NULL,
           bytes BLOB NOT NULL);",
    )
    .map_err(|_| ArchiveError::Io)?;

    let file = std::fs::File::open(archive_path).map_err(|_| ArchiveError::Io)?;
    let decryptor = age::Decryptor::new(file).map_err(map_age_error)?;
    if !decryptor.is_scrypt() {
        return Err(ArchiveError::Unsupported);
    }
    let mut identity = age::scrypt::Identity::new(age::secrecy::SecretString::from(passphrase.to_owned()));
    identity.set_max_work_factor(MAX_WORK_FACTOR);
    let stream = decryptor
        .decrypt(std::iter::once(&identity as &dyn age::Identity))
        .map_err(map_age_error)?;
    let mut plain = BufReader::new(stream);
    let binding_line = read_binding_line(&mut plain)?;
    parse_binding_line(&binding_line)?;

    let mut format: Option<Value> = None;
    let mut manifest: Option<Value> = None;
    let mut digests: BTreeMap<String, EntryDigest> = BTreeMap::new();
    let mut seen: HashSet<String> = HashSet::new();
    let mut seen_kinds: HashSet<EntryKind> = HashSet::new();
    let mut total_media: u64 = 0;
    let archive = tar::Archive::new(plain);
    let mut archive = archive;
    {
        let mut entries = archive.entries().map_err(|_| ArchiveError::Invalid)?;
        let mut first = true;
        while let Some(entry) = entries.next() {
            check_cancel(cancelled)?;
            let mut entry = entry.map_err(|_| ArchiveError::Invalid)?;
            let name = {
                let path = entry.path().map_err(|_| ArchiveError::Invalid)?;
                let raw = path.to_str().ok_or(ArchiveError::Invalid)?;
                normalize_entry_name(raw)
            };
            if entry.header().entry_type() == tar::EntryType::Directory
                && (name.is_empty() || name == "rooms" || name == "media") {
                continue;
            }
            if entry.header().entry_type() != tar::EntryType::Regular {
                return Err(ArchiveError::Invalid);
            }
            if name.contains('\\') || name.starts_with('/') || name.contains("..") {
                return Err(ArchiveError::Invalid);
            }
            let kind = classify_entry(&name)
                .or_else(|| {
                    // media/<ordinal>.bin handled like rooms below
                    let rest = name.strip_prefix("media/")?;
                    let digits = rest.strip_suffix(".bin")?;
                    parse_ordinal(digits).map(EntryKind::Media)
                })
                .ok_or(ArchiveError::Invalid)?;
            if seen.contains(&name) || seen_kinds.contains(&kind) {
                return Err(ArchiveError::Invalid);
            }
            if manifest.is_some() {
                return Err(ArchiveError::Invalid);
            }
            if first && kind != EntryKind::Format {
                return Err(ArchiveError::Invalid);
            }
            first = false;
            let declared = entry.header().size().map_err(|_| ArchiveError::Invalid)?;
            if declared > kind_cap(kind) {
                return Err(ArchiveError::Invalid);
            }
            seen.insert(name.clone());
            seen_kinds.insert(kind);
            let mut hashed = HashedReader { inner: &mut entry, hasher: Sha256::new(), total: 0 };
            match kind {
                EntryKind::Format | EntryKind::Manifest | EntryKind::Settings => {
                    let bytes = read_capped_entry(&mut hashed, kind_cap(kind))?;
                    let value: Value = serde_json::from_slice(&bytes).map_err(|_| ArchiveError::Invalid)?;
                    if !value.is_object() {
                        return Err(ArchiveError::Invalid);
                    }
                    match kind {
                        EntryKind::Format => format = Some(value),
                        EntryKind::Manifest => manifest = Some(value),
                        _ => {}
                    }
                }
                EntryKind::Room(ordinal) => {
                    let format_ref = format.clone().unwrap_or(Value::Null);
                    index_room_generic(&conn, ordinal, &mut hashed, cancelled, &format_ref)?;
                }
                EntryKind::Media(ordinal) => {
                    total_media += declared;
                    if total_media > MAX_TOTAL_MEDIA_BYTES {
                        return Err(ArchiveError::Invalid);
                    }
                    let bytes = read_capped_entry(&mut hashed, MAX_MEDIA_BYTES)?;
                    let mime = sniff_mime(&bytes);
                    conn.execute(
                        "INSERT INTO media (ordinal, mime, bytes) VALUES (?1, ?2, ?3)",
                        params![ordinal, mime, bytes],
                    )
                    .map_err(|_| ArchiveError::Io)?;
                }
            }
            if hashed.total != declared {
                return Err(ArchiveError::Invalid);
            }
            let sha = format!("{:x}", hashed.hasher.finalize());
            digests.insert(name, EntryDigest { bytes: hashed.total, sha256: sha });
        }
    }
    // Drain the tar tail so the age final chunk authenticates through EOF.
    let mut rest = archive.into_inner();
    let mut tail_total: u64 = 0;
    let mut tail_buf = [0u8; 8 * 1024];
    loop {
        check_cancel(cancelled)?;
        let count = rest.read(&mut tail_buf).map_err(|_| ArchiveError::Truncated)?;
        if count == 0 {
            break;
        }
        if tail_buf[..count].iter().any(|&b| b != 0) {
            return Err(ArchiveError::Invalid);
        }
        tail_total += count as u64;
        if tail_total > MAX_TAR_TAIL_BYTES {
            return Err(ArchiveError::Invalid);
        }
    }
    check_cancel(cancelled)?;

    let format = format.ok_or(ArchiveError::Invalid)?;
    let manifest = manifest.ok_or(ArchiveError::Invalid)?;
    if format.get("version").and_then(Value::as_u64) != Some(1)
        || manifest.get("version").and_then(Value::as_u64) != Some(1)
    {
        return Err(ArchiveError::Unsupported);
    }
    let expected = manifest_entries(&manifest).ok_or(ArchiveError::Invalid)?;
    for (name, want) in &expected {
        if name == "manifest.json" {
            continue;
        }
        let got = digests.get(name).ok_or(ArchiveError::Invalid)?;
        if want.sha256 != got.sha256 || want.bytes != got.bytes {
            return Err(ArchiveError::Tampered);
        }
    }
    for name in digests.keys() {
        if name != "manifest.json" && !expected.contains_key(name) {
            return Err(ArchiveError::Invalid);
        }
    }

    // Room display names/coverage come from the verified manifest/format.
    if let Some(rooms) = manifest.get("rooms").and_then(Value::as_array) {
        for room in rooms {
            let ordinal = json_i64(room, &["ordinal", "index"]);
            let room_id = json_str(room, &["room_id", "roomId", "id"]).unwrap_or("");
            let name = json_str(room, &["name", "display_name", "displayName"]);
            let coverage = room.get("coverage").cloned().unwrap_or_else(|| room.clone());
            let _ = conn.execute(
                "UPDATE rooms SET name = COALESCE(NULLIF(?1, ''), name), coverage = ?2 \
                 WHERE (?3 IS NULL OR ordinal = ?3) AND (?4 = '' OR room_id = ?4)",
                params![name.unwrap_or(""), serde_json::to_string(&coverage).unwrap_or_default(),
                        ordinal, room_id],
            );
        }
    }
    let archive_id = json_str(&format, &["archive_id", "archiveId", "id"]).unwrap_or("archive").to_owned();
    let coverage = manifest.get("coverage").cloned()
        .unwrap_or_else(|| manifest.get("rooms").cloned().unwrap_or(Value::Null));
    conn.execute(
        "INSERT INTO meta (key, value) VALUES ('archive_id', ?1)",
        params![archive_id],
    )
    .map_err(|_| ArchiveError::Io)?;
    conn.execute(
        "INSERT INTO meta (key, value) VALUES ('format', ?1)",
        params![serde_json::to_string(&format).unwrap_or_default()],
    )
    .map_err(|_| ArchiveError::Io)?;

    let handle_id = NEXT_HANDLE.fetch_add(1, Ordering::Relaxed);
    let generation = format!("{archive_id}#{handle_id}");
    Ok((handle_id, Arc::new(Mutex::new(Index {
        conn: Some(conn),
        dir: scratch_dir.to_owned(),
        archive_id,
        generation,
        coverage,
    }))))
}

fn index_room_generic<R: Read>(
    conn: &Connection,
    ordinal: u32,
    reader: &mut HashedReader<R>,
    cancelled: &AtomicBool,
    format: &Value,
) -> Result<(), ArchiveError> {
    let _ = format;
    let tx = conn.unchecked_transaction().map_err(|_| ArchiveError::Io)?;
    let mut lines = RecordReader { source: reader, pending: Vec::new(), eof: false };
    let mut room_id: Option<String> = None;
    let mut seq: i64 = 0;
    while let Some(line) = lines.next_line(cancelled)? {
        if line.iter().all(|b| b.is_ascii_whitespace()) {
            continue;
        }
        let record: Value = serde_json::from_slice(&line).map_err(|_| ArchiveError::Invalid)?;
        if !record.is_object() {
            return Err(ArchiveError::Invalid);
        }
        if let Some(id) = json_str(&record, &["room_id", "roomId"]) {
            match &room_id {
                None => room_id = Some(id.to_owned()),
                Some(existing) if existing != id => return Err(ArchiveError::Invalid),
                _ => {}
            }
        }
        let redacted = json_bool(&record, &["redacted", "is_redacted"]);
        let undecryptable = json_bool(&record, &["undecryptable", "is_undecryptable", "unable_to_decrypt"]);
        let body = match record_body(&record) {
            Some(body) => body,
            None => continue,
        };
        if seq as usize >= MAX_MESSAGES_PER_ROOM {
            return Err(ArchiveError::Invalid);
        }
        tx.execute(
            "INSERT INTO messages (room_ordinal, seq, event_id, sender, display_name, ts, body, \
             media_ordinal, redacted, undecryptable) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)",
            params![
                ordinal,
                seq,
                json_str(&record, &["event_id", "eventId", "id"]).unwrap_or(""),
                json_str(&record, &["sender", "sender_id", "senderId", "user_id"]).unwrap_or(""),
                json_str(&record, &["display_name", "displayName", "sender_name"]).unwrap_or(""),
                json_i64(&record, &["timestamp", "ts", "timestamp_ms", "created_at"]).unwrap_or(0),
                body,
                record_media(&record),
                redacted as i64,
                undecryptable as i64,
            ],
        )
        .map_err(|_| ArchiveError::Io)?;
        seq += 1;
    }
    drop(lines);
    let room_id = room_id.unwrap_or_default();
    tx.execute(
        "INSERT INTO rooms (ordinal, room_id, name, message_count, coverage) VALUES (?1, ?2, ?3, ?4, '')",
        params![ordinal, room_id, room_id, seq],
    )
    .map_err(|_| ArchiveError::Io)?;
    tx.commit().map_err(|_| ArchiveError::Io)?;
    Ok(())
}

fn cstring_json(value: Value) -> *mut c_char {
    let text = serde_json::to_string(&value).unwrap_or_else(|_| "{}".to_owned());
    CString::new(text).map(|value| value.into_raw()).unwrap_or_else(|_| CString::new("{}").unwrap().into_raw())
}

fn error_json(error: &ArchiveError) -> *mut c_char {
    cstring_json(json!({"ok": false, "error": error.code()}))
}

fn with_index<F>(handle: u64, body: F) -> *mut c_char
where
    F: FnOnce(&Index) -> Result<Value, ArchiveError>,
{
    let arc = {
        let guard = HANDLES.lock().unwrap();
        guard.as_ref().and_then(|map| map.get(&handle)).cloned()
    };
    let Some(arc) = arc else {
        return error_json(&ArchiveError::Invalid);
    };
    let guard = arc.lock().unwrap();
    match body(&guard) {
        Ok(value) => cstring_json(value),
        Err(error) => error_json(&error),
    }
}

fn row_json(row: &rusqlite::Row<'_>) -> rusqlite::Result<Value> {
    Ok(json!({
        "room_ordinal": row.get::<_, i64>(0)?,
        "seq": row.get::<_, i64>(1)?,
        "event_id": row.get::<_, String>(2)?,
        "sender": row.get::<_, String>(3)?,
        "display_name": row.get::<_, String>(4)?,
        "timestamp": row.get::<_, i64>(5)?,
        "body": row.get::<_, String>(6)?,
        "media_ordinal": row.get::<_, Option<i64>>(7)?,
        "redacted": row.get::<_, i64>(8)? != 0,
        "undecryptable": row.get::<_, i64>(9)? != 0,
    }))
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_open(
    path: *const c_char,
    passphrase: *const c_char,
    key_hex: *const c_char,
    scratch_dir: *const c_char,
    op_id: u64,
) -> *mut c_char {
    let read = |ptr: *const c_char| -> Option<String> {
        if ptr.is_null() {
            return None;
        }
        Some(unsafe { std::ffi::CStr::from_ptr(ptr) }.to_string_lossy().into_owned())
    };
    let (Some(path), Some(passphrase), Some(key_hex), Some(scratch)) =
        (read(path), read(passphrase), read(key_hex), read(scratch_dir))
    else {
        return error_json(&ArchiveError::Invalid);
    };
    let cancelled = register_cancel(op_id);
    let result = open_index(Path::new(&path), &passphrase, &key_hex, Path::new(&scratch), &cancelled);
    drop_cancel(op_id);
    let mut passphrase_bytes = passphrase.into_bytes();
    wipe(&mut passphrase_bytes);
    let mut key_bytes = key_hex.into_bytes();
    wipe(&mut key_bytes);
    match result {
        Ok((handle_id, index)) => {
            let (archive_id, generation, coverage) = {
                let guard = index.lock().unwrap();
                (guard.archive_id.clone(), guard.generation.clone(), guard.coverage.clone())
            };
            {
                let mut guard = HANDLES.lock().unwrap();
                guard.get_or_insert_with(HashMap::new).insert(handle_id, index);
            }
            cstring_json(json!({
                "ok": true, "handle": handle_id, "archive_id": archive_id,
                "generation": generation, "coverage": coverage,
            }))
        }
        Err(error) => error_json(&error),
    }
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_rooms(handle: u64) -> *mut c_char {
    with_index(handle, |index| {
        let conn = index.conn.as_ref().ok_or(ArchiveError::Invalid)?;
        let mut statement = conn
            .prepare("SELECT ordinal, room_id, name, message_count, coverage FROM rooms ORDER BY ordinal")
            .map_err(|_| ArchiveError::Io)?;
        let rows = statement
            .query_map([], |row| {
                Ok(json!({
                    "ordinal": row.get::<_, i64>(0)?,
                    "room_id": row.get::<_, String>(1)?,
                    "name": row.get::<_, String>(2)?,
                    "message_count": row.get::<_, i64>(3)?,
                    "coverage": serde_json::from_str::<Value>(&row.get::<_, String>(4)?).unwrap_or(Value::Null),
                }))
            })
            .map_err(|_| ArchiveError::Io)?;
        let mut rooms = Vec::new();
        for row in rows {
            rooms.push(row.map_err(|_| ArchiveError::Io)?);
        }
        Ok(json!({"ok": true, "generation": index.generation, "rooms": rooms}))
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_page(
    handle: u64,
    room_ordinal: i64,
    offset: i64,
    limit: i64,
) -> *mut c_char {
    let limit = limit.clamp(1, 200);
    with_index(handle, |index| {
        let conn = index.conn.as_ref().ok_or(ArchiveError::Invalid)?;
        let total: i64 = conn
            .query_row("SELECT count(*) FROM messages WHERE room_ordinal = ?1", params![room_ordinal], |r| r.get(0))
            .map_err(|_| ArchiveError::Io)?;
        let mut statement = conn
            .prepare(
                "SELECT room_ordinal, seq, event_id, sender, display_name, ts, body, \
                 media_ordinal, redacted, undecryptable FROM messages \
                 WHERE room_ordinal = ?1 ORDER BY seq LIMIT ?2 OFFSET ?3",
            )
            .map_err(|_| ArchiveError::Io)?;
        let rows = statement
            .query_map(params![room_ordinal, limit, offset.max(0)], row_json)
            .map_err(|_| ArchiveError::Io)?;
        let mut messages = Vec::new();
        for row in rows {
            messages.push(row.map_err(|_| ArchiveError::Io)?);
        }
        Ok(json!({"ok": true, "generation": index.generation, "total": total, "messages": messages}))
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_search(
    handle: u64,
    query: *const c_char,
    offset: i64,
    limit: i64,
) -> *mut c_char {
    let Some(query) = (unsafe { if query.is_null() { None } else { Some(std::ffi::CStr::from_ptr(query).to_string_lossy().into_owned()) } }) else {
        return error_json(&ArchiveError::Invalid);
    };
    if query.trim().is_empty() {
        return cstring_json(json!({"ok": true, "generation": "", "total": 0, "messages": []}));
    }
    let escaped = query.replace('\\', "\\\\").replace('%', "\\%").replace('_', "\\_");
    let pattern = format!("%{escaped}%");
    let limit = limit.clamp(1, 200);
    with_index(handle, |index| {
        let conn = index.conn.as_ref().ok_or(ArchiveError::Invalid)?;
        let total: i64 = conn
            .query_row(
                "SELECT count(*) FROM messages WHERE body LIKE ?1 ESCAPE '\\'",
                params![pattern],
                |r| r.get(0),
            )
            .map_err(|_| ArchiveError::Io)?;
        let mut statement = conn
            .prepare(
                "SELECT room_ordinal, seq, event_id, sender, display_name, ts, body, \
                 media_ordinal, redacted, undecryptable FROM messages \
                 WHERE body LIKE ?1 ESCAPE '\\' ORDER BY ts, room_ordinal, seq LIMIT ?2 OFFSET ?3",
            )
            .map_err(|_| ArchiveError::Io)?;
        let rows = statement
            .query_map(params![pattern, limit, offset.max(0)], row_json)
            .map_err(|_| ArchiveError::Io)?;
        let mut messages = Vec::new();
        for row in rows {
            messages.push(row.map_err(|_| ArchiveError::Io)?);
        }
        Ok(json!({"ok": true, "generation": index.generation, "total": total, "messages": messages}))
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_media(
    handle: u64,
    ordinal: i64,
    out_len: *mut usize,
) -> *mut u8 {
    if !out_len.is_null() {
        unsafe { *out_len = 0 };
    }
    let arc = {
        let guard = HANDLES.lock().unwrap();
        guard.as_ref().and_then(|map| map.get(&handle)).cloned()
    };
    let Some(arc) = arc else { return std::ptr::null_mut() };
    let guard = arc.lock().unwrap();
    let Some(conn) = guard.conn.as_ref() else { return std::ptr::null_mut() };
    let bytes: Option<Vec<u8>> = conn
        .query_row("SELECT bytes FROM media WHERE ordinal = ?1", params![ordinal], |r| r.get(0))
        .optional()
        .ok()
        .flatten();
    let Some(bytes) = bytes else { return std::ptr::null_mut() };
    if !out_len.is_null() {
        unsafe { *out_len = bytes.len() };
    }
    let mut boxed = bytes.into_boxed_slice();
    let ptr = boxed.as_mut_ptr();
    std::mem::forget(boxed);
    ptr
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_media_free(ptr: *mut u8, len: usize) {
    if ptr.is_null() || len == 0 {
        return;
    }
    unsafe { drop(Box::from_raw(std::ptr::slice_from_raw_parts_mut(ptr, len))) };
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_has_media(handle: u64, ordinal: i64) -> c_char {
    let arc = {
        let guard = HANDLES.lock().unwrap();
        guard.as_ref().and_then(|map| map.get(&handle)).cloned()
    };
    let Some(arc) = arc else { return 0 };
    let guard = arc.lock().unwrap();
    let Some(conn) = guard.conn.as_ref() else { return 0 };
    let count: i64 = conn
        .query_row("SELECT count(*) FROM media WHERE ordinal = ?1", params![ordinal], |r| r.get(0))
        .unwrap_or(0);
    (count > 0) as c_char
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_media_size(handle: u64, ordinal: i64) -> i64 {
    let arc = {
        let guard = HANDLES.lock().unwrap();
        guard.as_ref().and_then(|map| map.get(&handle)).cloned()
    };
    let Some(arc) = arc else { return -1 };
    let guard = arc.lock().unwrap();
    let Some(conn) = guard.conn.as_ref() else { return -1 };
    conn.query_row(
        "SELECT length(bytes) FROM media WHERE ordinal = ?1",
        params![ordinal],
        |r| r.get::<_, i64>(0),
    )
    .optional()
    .ok()
    .flatten()
    .unwrap_or(-1)
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_close(handle: u64) -> *mut c_char {
    let removed = {
        let mut guard = HANDLES.lock().unwrap();
        guard.as_mut().and_then(|map| map.remove(&handle)).is_some()
    };
    // Dropping the last Arc closes the connection and removes the files.
    cstring_json(json!({"ok": removed}))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;
    use std::sync::atomic::AtomicUsize;

    static COUNTER: AtomicUsize = AtomicUsize::new(0);
    const KEY_HEX: &str = "1111111111111111111111111111111111111111111111111111111111111111";
    const PASS: &str = "archive-test-passphrase";

    fn scratch_dir(tag: &str) -> PathBuf {
        let n = COUNTER.fetch_add(1, Ordering::Relaxed);
        let dir = std::env::temp_dir().join(format!("lightning-archiveindex-{tag}-{}-{n}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn sha256_hex(bytes: &[u8]) -> String {
        format!("{:x}", Sha256::digest(bytes))
    }

    fn tar_bytes(entries: &[(String, Vec<u8>)]) -> Vec<u8> {
        let mut builder = tar::Builder::new(Vec::new());
        let mut patches: Vec<(String, String)> = Vec::new();
        for (name, bytes) in entries {
            // The tar builder refuses `..` paths; build with a placeholder and patch the header below.
            let stored = name.replace("..", "aa");
            if stored != *name {
                patches.push((stored.clone(), name.clone()));
            }
            let mut header = tar::Header::new_gnu();
            header.set_size(bytes.len() as u64);
            header.set_mode(0o644);
            header.set_mtime(0);
            header.set_entry_type(tar::EntryType::Regular);
            if header.set_path(name).is_err() {
                let old = header.as_old_mut();
                assert!(
                    name.len() <= old.name.len(),
                    "tar entry name exceeds the 100-byte header field: {name}"
                );
                old.name[..name.len()].copy_from_slice(name.as_bytes());
            }
            header.set_cksum();
            builder.append(&header, Cursor::new(bytes)).unwrap();
        }
        builder.finish().unwrap();
        let mut out = builder.into_inner().unwrap();
        for (stored, hostile) in patches {
            assert_eq!(stored.len(), hostile.len());
            for chunk in out.chunks_mut(512) {
                if chunk.len() == 512 && &chunk[..stored.len()] == stored.as_bytes() {
                    chunk[..hostile.len()].copy_from_slice(hostile.as_bytes());
                    for byte in &mut chunk[148..156] {
                        *byte = b' ';
                    }
                    let sum: u32 = chunk.iter().map(|&b| u32::from(b)).sum();
                    chunk[148..156].copy_from_slice(format!("{sum:06o}\0 ").as_bytes());
                    break;
                }
            }
        }
        out
    }

    fn encrypt_archive(tar: &[u8], passphrase: &str) -> Vec<u8> {
        encrypt_archive_purpose(tar, passphrase, crate::secretenvelope::EnvelopePurpose::Archive)
    }

    fn encrypt_archive_purpose(
        tar: &[u8],
        passphrase: &str,
        purpose: crate::secretenvelope::EnvelopePurpose,
    ) -> Vec<u8> {
        let binding = crate::secretenvelope::EnvelopeBinding::new(purpose, "test-account").unwrap();
        let mut out = Vec::new();
        crate::secretenvelope::encrypt(
            age::secrecy::SecretString::from(passphrase.to_owned()), &binding,
            Cursor::new(tar), &mut out).unwrap();
        out
    }

    fn encrypt_plain(plain: &[u8], passphrase: &str) -> Vec<u8> {
        use std::io::Write as _;
        let mut recipient = age::scrypt::Recipient::new(age::secrecy::SecretString::from(
            passphrase.to_owned(),
        ));
        recipient.set_work_factor(17);
        let encryptor = age::Encryptor::with_recipients(std::iter::once(
            &recipient as &dyn age::Recipient,
        ))
        .unwrap();
        let mut writer = encryptor.wrap_output(Vec::new()).unwrap();
        writer.write_all(plain).unwrap();
        writer.finish().unwrap()
    }

    fn assert_no_plaintext_in_scratch(dir: &Path) {
        if !dir.exists() {
            return;
        }
        for entry in std::fs::read_dir(dir).unwrap() {
            let path = entry.unwrap().path();
            if !path.is_file() {
                continue;
            }
            let bytes = std::fs::read(&path).unwrap();
            assert!(
                !bytes.starts_with(b"SQLite format 3"),
                "plaintext SQLite header in {}",
                path.display()
            );
            assert!(
                !bytes.windows(b"ARCHIVE-SENTINEL-9173".len()).any(|window| window == b"ARCHIVE-SENTINEL-9173"),
                "sentinel plaintext in {}",
                path.display()
            );
        }
    }

    fn manifest_for(entries: &[(String, Vec<u8>)]) -> Vec<u8> {
        let items: Vec<Value> = entries.iter().map(|(name, bytes)| {
            json!({"name": name, "bytes": bytes.len(), "sha256": sha256_hex(bytes)})
        }).collect();
        serde_json::to_vec(&json!({
            "version": 1,
            "entries": items,
            "rooms": [
                {"ordinal": 0, "room_id": "!a:x", "name": "Alpha", "coverage": {"complete": true}},
                {"ordinal": 1, "room_id": "!b:x", "name": "Beta", "coverage": {"complete": false, "gap": "server-expired"}},
            ],
            "coverage": {"complete": false},
        })).unwrap()
    }

    fn room_lines() -> Vec<u8> {
        let lines = [
            json!({"room_id":"!a:x","event_id":"$1","sender":"@ann:x","display_name":"Ann","timestamp":10,"body":"ARCHIVE-SENTINEL-9173 hello","media_ordinal":0}).to_string(),
            json!({"room_id":"!a:x","event_id":"$2","sender":"@bob:x","display_name":"Bob","timestamp":20,"body":"second message"}).to_string(),
            json!({"room_id":"!a:x","event_id":"$3","sender":"@ann:x","display_name":"Ann","timestamp":30,"body":"<b>hostile</b> &amp; markup","redacted":true}).to_string(),
        ];
        lines.join("\n").into_bytes()
    }

    fn standard_entries() -> Vec<(String, Vec<u8>)> {
        let mut entries: Vec<(String, Vec<u8>)> = vec![
            ("format.json".into(), serde_json::to_vec(&json!({"version":1,"archive_id":"test-archive-1","scope":"all_rooms"})).unwrap()),
            ("rooms/0.jsonl".into(), room_lines()),
            ("rooms/1.jsonl".into(), json!({"room_id":"!b:x","event_id":"$9","sender":"@cat:x","display_name":"Cat","timestamp":40,"body":"beta only"}).to_string().into_bytes()),
            ("media/0.bin".into(), b"\x89PNG\r\n\x1a\npayload-bytes".to_vec()),
            ("settings.json".into(), b"{\"theme\":\"dark\"}".to_vec()),
        ];
        let manifest = manifest_for(&entries);
        entries.push(("manifest.json".into(), manifest));
        entries
    }

    fn write_archive(dir: &Path, name: &str, bytes: &[u8]) -> PathBuf {
        let path = dir.join(name);
        std::fs::write(&path, bytes).unwrap();
        path
    }

    fn open_bytes(bytes: &[u8], tag: &str) -> (PathBuf, PathBuf, Result<(u64, Arc<Mutex<Index>>), ArchiveError>) {
        let holder = scratch_dir(tag);
        let archive = write_archive(&holder, "archive.age", bytes);
        let scratch = holder.join("scratch");
        let result = open_index(&archive, PASS, KEY_HEX, &scratch, &AtomicBool::new(false));
        (holder, scratch, result)
    }

    fn standard_ciphertext() -> Vec<u8> {
        encrypt_archive(&tar_bytes(&standard_entries()), PASS)
    }

    fn assert_scratch_has_no_sentinel(dir: &Path) {
        fn walk(dir: &Path, out: &mut Vec<PathBuf>) {
            let Ok(entries) = std::fs::read_dir(dir) else { return };
            for entry in entries.flatten() {
                let path = entry.path();
                if path.is_dir() {
                    walk(&path, out);
                } else {
                    out.push(path);
                }
            }
        }
        for suffix in ["", "-wal", "-shm", "-journal"] {
            assert!(!dir.join(format!("{INDEX_FILE}{suffix}")).exists(), "index file left behind");
        }
        let mut files = Vec::new();
        walk(dir, &mut files);
        for file in files {
            let bytes = std::fs::read(&file).unwrap_or_default();
            for sentinel in [
                b"ARCHIVE-SENTINEL-9173".as_slice(),
                b"ARCHIVE-SENTINEL-9173 hello".as_slice(),
                b"SENTINEL-9173".as_slice(),
            ] {
                assert!(
                    !bytes.windows(sentinel.len()).any(|window| window == sentinel),
                    "sentinel leaked into {}",
                    file.display()
                );
            }
        }
    }

    #[test]
    fn valid_archive_indexes_without_plaintext_scratch() {
        if !cfg!(feature = "sqlcipher") { return; }
        let (_holder, scratch, result) = open_bytes(&standard_ciphertext(), "valid");
        let (_handle, index) = result.unwrap();
        let guard = index.lock().unwrap();
        assert_eq!(guard.archive_id, "test-archive-1");
        let conn = guard.conn.as_ref().unwrap();
        let rooms: i64 = conn.query_row("SELECT count(*) FROM rooms", [], |r| r.get(0)).unwrap();
        assert_eq!(rooms, 2);
        let name: String = conn.query_row("SELECT name FROM rooms WHERE ordinal = 0", [], |r| r.get(0)).unwrap();
        assert_eq!(name, "Alpha");
        let body: String = conn.query_row("SELECT body FROM messages WHERE event_id = '$1'", [], |r| r.get(0)).unwrap();
        assert_eq!(body, "ARCHIVE-SENTINEL-9173 hello");
        let mime: String = conn.query_row("SELECT mime FROM media WHERE ordinal = 0", [], |r| r.get(0)).unwrap();
        assert_eq!(mime, "image/png");
        drop(guard);
        let db = std::fs::read(scratch.join(INDEX_FILE)).unwrap();
        assert!(!db.starts_with(b"SQLite format 3"));
        assert!(!db.windows(21).any(|w| w == b"ARCHIVE-SENTINEL-9173"));
    }

    #[test]
    fn ffi_open_page_search_media_and_close() {
        if !cfg!(feature = "sqlcipher") { return; }
        let holder = scratch_dir("ffi");
        let archive = write_archive(&holder, "a.age", &standard_ciphertext());
        let scratch = holder.join("scratch");
        let c = |s: &str| CString::new(s).unwrap();
        let archive_c = c(archive.to_str().unwrap());
        let pass_c = c(PASS);
        let key_c = c(KEY_HEX);
        let scratch_c = c(scratch.to_str().unwrap());
        let raw = unsafe { mx_rust_archive_open(
            archive_c.as_ptr(), pass_c.as_ptr(), key_c.as_ptr(), scratch_c.as_ptr(), 77) };
        let text = unsafe { std::ffi::CStr::from_ptr(raw) }.to_string_lossy().into_owned();
        unsafe { crate::mx_rust_free_cstring(raw) };
        let opened: Value = serde_json::from_str(&text).unwrap();
        assert_eq!(opened["ok"], true, "{opened}");
        let handle = opened["handle"].as_u64().unwrap();
        assert!(opened["generation"].as_str().unwrap().contains("test-archive-1"));
        let raw = unsafe { mx_rust_archive_page(handle, 0, 0, 2) };
        let text = unsafe { std::ffi::CStr::from_ptr(raw) }.to_string_lossy().into_owned();
        unsafe { crate::mx_rust_free_cstring(raw) };
        let page: Value = serde_json::from_str(&text).unwrap();
        assert_eq!(page["total"], 3);
        assert_eq!(page["messages"].as_array().unwrap().len(), 2);
        let query_c = c("SENTINEL");
        let raw = unsafe { mx_rust_archive_search(handle, query_c.as_ptr(), 0, 10) };
        let text = unsafe { std::ffi::CStr::from_ptr(raw) }.to_string_lossy().into_owned();
        unsafe { crate::mx_rust_free_cstring(raw) };
        let found: Value = serde_json::from_str(&text).unwrap();
        assert_eq!(found["total"], 1);
        let mut len = 0usize;
        let media = unsafe { mx_rust_archive_media(handle, 0, &mut len) };
        assert!(!media.is_null() && len > 8);
        unsafe { mx_rust_archive_media_free(media, len) };
        assert_eq!(unsafe { mx_rust_archive_media_size(handle, 0) }, len as i64);
        assert_eq!(unsafe { mx_rust_archive_media_size(handle, 99) }, -1);
        assert!(unsafe { mx_rust_archive_media(handle, 99, &mut len) }.is_null());
        let raw = unsafe { mx_rust_archive_close(handle) };
        let text = unsafe { std::ffi::CStr::from_ptr(raw) }.to_string_lossy().into_owned();
        unsafe { crate::mx_rust_free_cstring(raw) };
        assert_eq!(serde_json::from_str::<Value>(&text).unwrap()["ok"], true);
        assert!(!scratch.join(INDEX_FILE).exists());
        let raw = unsafe { mx_rust_archive_page(handle, 0, 0, 2) };
        let text = unsafe { std::ffi::CStr::from_ptr(raw) }.to_string_lossy().into_owned();
        unsafe { crate::mx_rust_free_cstring(raw) };
        assert_eq!(serde_json::from_str::<Value>(&text).unwrap()["ok"], false);
    }

    #[test]
    fn wrong_passphrase_truncated_and_tampered_fail_closed() {
        if !cfg!(feature = "sqlcipher") { return; }
        let good = standard_ciphertext();
        let holder = scratch_dir("reject");
        let archive = write_archive(&holder, "a.age", &good);
        let err = open_index(&archive, "wrong-passphrase", KEY_HEX, &holder.join("s1"), &AtomicBool::new(false));
        assert!(matches!(err, Err(ArchiveError::WrongPassphrase)));
        assert!(!holder.join("s1").join(INDEX_FILE).exists());

        let truncated = &good[..good.len() / 2];
        let (_h, scratch, err) = open_bytes(truncated, "truncated");
        assert!(err.is_err());
        assert!(!scratch.join(INDEX_FILE).exists(), "failed open leaves no index behind");

        let mut tampered = good.clone();
        let last = tampered.len() - 1;
        tampered[last] ^= 0xff;
        let (_h, _s, err) = open_bytes(&tampered, "tampered");
        assert!(err.is_err(), "tampered final chunk must not open");
    }

    #[test]
    fn hostile_entries_and_manifest_mismatch_rejected() {
        if !cfg!(feature = "sqlcipher") { return; }
        let mut entries = standard_entries();
        entries.insert(1, ("rooms/../evil.jsonl".into(), b"{}\n".to_vec()));
        let (_h, _s, err) = open_bytes(&encrypt_archive(&tar_bytes(&entries), PASS), "hostile");
        assert!(matches!(err, Err(ArchiveError::Invalid)));

        let mut entries = standard_entries();
        // Corrupt a body after the manifest digest was computed.
        let mut changed = room_lines();
        changed.push(b'\n');
        entries[1].1 = changed;
        let (_h, _s, err) = open_bytes(&encrypt_archive(&tar_bytes(&entries), PASS), "digest");
        assert!(matches!(err, Err(ArchiveError::Tampered) | Err(ArchiveError::Invalid)));

        let mut entries = standard_entries();
        entries.retain(|(name, _)| name != "manifest.json");
        let (_h, _s, err) = open_bytes(&encrypt_archive(&tar_bytes(&entries), PASS), "nomanifest");
        assert!(err.is_err());
    }

    #[test]
    fn oversized_record_and_preset_cancel_rejected() {
        if !cfg!(feature = "sqlcipher") { return; }
        let mut entries = standard_entries();
        let big = vec![b'a'; MAX_RECORD_BYTES + 1];
        entries[1].1 = big;
        let (_h, _s, err) = open_bytes(&encrypt_archive(&tar_bytes(&entries), PASS), "bigrecord");
        assert!(matches!(err, Err(ArchiveError::Invalid)));

        let holder = scratch_dir("cancel");
        let archive = write_archive(&holder, "a.age", &standard_ciphertext());
        let scratch = holder.join("scratch");
        let err = open_index(&archive, PASS, KEY_HEX, &scratch, &AtomicBool::new(true));
        assert!(matches!(err, Err(ArchiveError::Cancelled)));
        assert!(!scratch.join(INDEX_FILE).exists());
    }

    #[test]
    fn two_handles_are_independent() {
        if !cfg!(feature = "sqlcipher") { return; }
        let bytes = standard_ciphertext();
        let (_h1, _s1, one) = open_bytes(&bytes, "two-a");
        let (_h2, _s2, two) = open_bytes(&bytes, "two-b");
        let (id1, idx1) = one.unwrap();
        let (id2, idx2) = two.unwrap();
        assert_ne!(id1, id2);
        assert_ne!(idx1.lock().unwrap().generation, idx2.lock().unwrap().generation);
        drop(idx1);
        let guard = idx2.lock().unwrap();
        let count: i64 = guard.conn.as_ref().unwrap()
            .query_row("SELECT count(*) FROM messages", [], |r| r.get(0)).unwrap();
        assert_eq!(count, 4);
    }

    #[test]
    fn oversized_zero_tail_is_rejected_without_scratch_index() {
        if !cfg!(feature = "sqlcipher") { return; }
        let mut tar = tar_bytes(&standard_entries());
        tar.extend(std::iter::repeat(0u8).take(1024 * 1024));
        let (_h, scratch, err) = open_bytes(&encrypt_archive(&tar, PASS), "bigtail");
        assert!(matches!(err, Err(ArchiveError::Invalid)));
        assert_scratch_has_no_sentinel(&scratch);

        let mut tar = tar_bytes(&standard_entries());
        tar.push(1);
        let (_h, scratch, err) = open_bytes(&encrypt_archive(&tar, PASS), "nonzerotail");
        assert!(matches!(err, Err(ArchiveError::Invalid)));
        assert_scratch_has_no_sentinel(&scratch);
    }

    #[test]
    fn duplicate_format_entry_is_rejected() {
        if !cfg!(feature = "sqlcipher") { return; }
        let first = serde_json::to_vec(&json!({"version":1,"archive_id":"test-archive-1","scope":"all_rooms"})).unwrap();
        let second = serde_json::to_vec(&json!({"version":1,"archive_id":"test-archive-2","scope":"all_rooms"})).unwrap();
        let mut entries: Vec<(String, Vec<u8>)> = vec![
            ("format.json".into(), first),
            ("format.json".into(), second),
        ];
        entries.extend(
            standard_entries()
                .into_iter()
                .filter(|(name, _)| name != "format.json" && name != "manifest.json"),
        );
        let manifest = manifest_for(&entries);
        entries.push(("manifest.json".into(), manifest));
        let (_h, scratch, err) = open_bytes(&encrypt_archive(&tar_bytes(&entries), PASS), "dupformat");
        assert!(matches!(err, Err(ArchiveError::Invalid)));
        assert_scratch_has_no_sentinel(&scratch);
    }

    #[test]
    fn binding_is_required_and_must_be_archive() {
        if !cfg!(feature = "sqlcipher") { return; }
        let tar = tar_bytes(&standard_entries());

        let (_h, scratch, err) = open_bytes(&encrypt_plain(&tar, PASS), "nobinding");
        assert!(matches!(err, Err(ArchiveError::Invalid)));
        assert!(!scratch.join(INDEX_FILE).exists());

        let vault = encrypt_archive_purpose(&tar, PASS, crate::secretenvelope::EnvelopePurpose::Vault);
        let (_h, scratch, err) = open_bytes(&vault, "vaultbinding");
        assert!(matches!(err, Err(ArchiveError::Invalid)));
        assert!(!scratch.join(INDEX_FILE).exists());
    }

    #[test]
    fn oversized_binding_line_rejected() {
        if !cfg!(feature = "sqlcipher") { return; }
        let mut plain = b"lightning-secret-envelope/1 archive ".to_vec();
        plain.resize(plain.len() + 300, b'a');
        plain.push(b'\n');
        plain.extend_from_slice(&tar_bytes(&standard_entries()));
        let (_h, scratch, err) = open_bytes(&encrypt_plain(&plain, PASS), "bigbinding");
        assert!(matches!(err, Err(ArchiveError::Invalid)));
        assert!(!scratch.join(INDEX_FILE).exists());
    }

    #[test]
    fn format_and_manifest_versions_are_required() {
        if !cfg!(feature = "sqlcipher") { return; }
        let mut entries = standard_entries();
        entries[0].1 = serde_json::to_vec(&json!({"version":999,"archive_id":"test-archive-1","scope":"all_rooms"})).unwrap();
        let manifest = manifest_for(&entries[..5]);
        entries[5].1 = manifest;
        let (_h, _s, err) = open_bytes(&encrypt_archive(&tar_bytes(&entries), PASS), "format999");
        assert!(matches!(err, Err(ArchiveError::Unsupported)));

        let mut entries = standard_entries();
        let mut manifest: Value = serde_json::from_slice(&entries[5].1).unwrap();
        manifest["version"] = json!(999);
        entries[5].1 = serde_json::to_vec(&manifest).unwrap();
        let (_h, _s, err) = open_bytes(&encrypt_archive(&tar_bytes(&entries), PASS), "manifest999");
        assert!(matches!(err, Err(ArchiveError::Unsupported)));
    }

    #[test]
    fn manifest_entry_without_sha256_rejected() {
        if !cfg!(feature = "sqlcipher") { return; }
        let mut entries = standard_entries();
        let mut manifest: Value = serde_json::from_slice(&entries[5].1).unwrap();
        for item in manifest["entries"].as_array_mut().unwrap() {
            item.as_object_mut().unwrap().remove("sha256");
        }
        entries[5].1 = serde_json::to_vec(&manifest).unwrap();
        let (_h, _s, err) = open_bytes(&encrypt_archive(&tar_bytes(&entries), PASS), "nosha");
        assert!(matches!(err, Err(ArchiveError::Invalid)));
    }

    #[test]
    fn same_length_body_mutation_is_tampered() {
        if !cfg!(feature = "sqlcipher") { return; }
        let mut entries = standard_entries();
        let mut mutated = entries[1].1.clone();
        let at = mutated.windows(8).position(|w| w == b"SENTINEL").unwrap();
        mutated[at + 7] = b'4';
        assert_eq!(mutated.len(), entries[1].1.len());
        entries[1].1 = mutated;
        let (_h, scratch, err) = open_bytes(&encrypt_archive(&tar_bytes(&entries), PASS), "samelen");
        assert!(matches!(err, Err(ArchiveError::Tampered)));
        assert!(!scratch.join(INDEX_FILE).exists());
    }

    #[test]
    fn oversized_zero_tail_after_manifest_rejected() {
        if !cfg!(feature = "sqlcipher") { return; }
        let mut tar = tar_bytes(&standard_entries());
        tar.resize(tar.len() + 2 * 1024 * 1024, 0);
        let (_h, scratch, err) = open_bytes(&encrypt_archive(&tar, PASS), "bigtail");
        assert!(matches!(err, Err(ArchiveError::Invalid)));
        assert!(!scratch.join(INDEX_FILE).exists());
    }

    #[test]
    fn leading_zero_room_ordinals_rejected() {
        if !cfg!(feature = "sqlcipher") { return; }
        let mut entries = standard_entries();
        entries[1].0 = "rooms/007.jsonl".into();
        let manifest = manifest_for(&entries[..5]);
        entries[5].1 = manifest;
        let (_h, _s, err) = open_bytes(&encrypt_archive(&tar_bytes(&entries), PASS), "zero7");
        assert!(matches!(err, Err(ArchiveError::Invalid)));

        let mut entries = standard_entries();
        entries[1].0 = "rooms/7.jsonl".into();
        entries.insert(2, ("rooms/007.jsonl".into(), room_lines()));
        let manifest = manifest_for(&entries[..entries.len() - 1]);
        let last = entries.len() - 1;
        entries[last].1 = manifest;
        let (_h, _s, err) = open_bytes(&encrypt_archive(&tar_bytes(&entries), PASS), "zero7pair");
        assert!(matches!(err, Err(ArchiveError::Invalid)));
    }

    #[test]
    fn excessive_work_factor_and_byte_flips_fail_closed() {
        if !cfg!(feature = "sqlcipher") { return; }
        let good = standard_ciphertext();

        let mut excessive = good.clone();
        let marker = b" 17\n";
        let position = excessive
            .windows(marker.len())
            .position(|window| window == marker)
            .expect("written work factor in header");
        excessive[position + 1..position + 3].copy_from_slice(b"19");
        let (_h, scratch, err) = open_bytes(&excessive, "work19");
        assert!(err.is_err());
        assert!(!scratch.join(INDEX_FILE).exists());

        for (tag, offset) in [("earlyflip", good.len() / 20), ("midflip", good.len() / 2)] {
            let mut flipped = good.clone();
            flipped[offset] ^= 0xff;
            let (_h, scratch, err) = open_bytes(&flipped, tag);
            assert!(err.is_err(), "{tag} flip at {offset} opened");
            assert!(!scratch.join(INDEX_FILE).exists(), "{tag} left an index");
        }
    }

    #[test]
    fn cancel_during_index_build_removes_scratch() {
        if !cfg!(feature = "sqlcipher") { return; }
        let mut lines = Vec::new();
        for i in 0..60_000 {
            lines.push(
                json!({"room_id":"!a:x","event_id":format!("${i}"),"sender":"@ann:x","display_name":"Ann","timestamp":i,"body":format!("message {i} with some filler text to index")})
                    .to_string(),
            );
        }
        let mut entries: Vec<(String, Vec<u8>)> = vec![
            ("format.json".into(), serde_json::to_vec(&json!({"version":1,"archive_id":"big-archive","scope":"all_rooms"})).unwrap()),
            ("rooms/0.jsonl".into(), lines.join("\n").into_bytes()),
        ];
        let manifest = manifest_for(&entries);
        entries.push(("manifest.json".into(), manifest));

        let holder = scratch_dir("midcancel");
        let archive = write_archive(&holder, "a.age", &encrypt_archive(&tar_bytes(&entries), PASS));
        let scratch = holder.join("scratch");
        let cancelled = Arc::new(AtomicBool::new(false));
        let worker_cancelled = Arc::clone(&cancelled);
        let worker_archive = archive.clone();
        let worker_scratch = scratch.clone();
        let worker = std::thread::spawn(move || {
            open_index(&worker_archive, PASS, KEY_HEX, &worker_scratch, &worker_cancelled)
        });
        while !scratch.join(INDEX_FILE).exists() {
            assert!(!worker.is_finished(), "open finished before the scratch DB appeared");
            std::thread::sleep(std::time::Duration::from_millis(1));
        }
        cancelled.store(true, Ordering::Relaxed);
        let result = worker.join().unwrap();
        assert!(matches!(result, Err(ArchiveError::Cancelled)));
        let leftovers: Vec<_> = std::fs::read_dir(&scratch)
            .map(|entries| entries.filter_map(|entry| entry.ok()).map(|entry| entry.path()).collect())
            .unwrap_or_default();
        assert!(leftovers.is_empty(), "scratch leftovers after cancel: {leftovers:?}");
    }

    #[test]
    fn scratch_scan_finds_no_plaintext_after_success_or_failure() {
        if !cfg!(feature = "sqlcipher") { return; }
        let (_h, scratch, result) = open_bytes(&standard_ciphertext(), "scanok");
        let (_handle, index) = result.unwrap();
        assert_no_plaintext_in_scratch(&scratch);
        drop(index);

        let mut tampered = standard_ciphertext();
        let last = tampered.len() - 1;
        tampered[last] ^= 0xff;
        let (_h, scratch, err) = open_bytes(&tampered, "scanfail");
        assert!(err.is_err());
        assert_no_plaintext_in_scratch(&scratch);
        assert!(!scratch.join(INDEX_FILE).exists());
    }

    #[test]
    fn ffi_cancel_before_open_is_honoured() {
        if !cfg!(feature = "sqlcipher") { return; }
        let holder = scratch_dir("precancel");
        let archive = write_archive(&holder, "a.age", &standard_ciphertext());
        let scratch = holder.join("scratch");
        let op_id = 910_017u64;
        unsafe { mx_rust_archive_open_cancel(op_id) };
        let c = |s: &str| CString::new(s).unwrap();
        let archive_c = c(archive.to_str().unwrap());
        let pass_c = c(PASS);
        let key_c = c(KEY_HEX);
        let scratch_c = c(scratch.to_str().unwrap());
        let raw = unsafe {
            mx_rust_archive_open(archive_c.as_ptr(), pass_c.as_ptr(), key_c.as_ptr(), scratch_c.as_ptr(), op_id)
        };
        let text = unsafe { std::ffi::CStr::from_ptr(raw) }.to_string_lossy().into_owned();
        unsafe { crate::mx_rust_free_cstring(raw) };
        let opened: Value = serde_json::from_str(&text).unwrap();
        assert_eq!(opened["ok"], false, "{opened}");
        assert_eq!(opened["error"], "cancelled", "{opened}");
        assert!(!scratch.join(INDEX_FILE).exists());
        if scratch.exists() {
            assert_eq!(std::fs::read_dir(&scratch).unwrap().count(), 0);
        }
    }
}
