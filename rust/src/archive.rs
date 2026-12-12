//! Streaming writer for the offline age/tar archive (docs/portable-backup.md).
//!
//! Records are fed one at a time; a room's JSONL stays in memory only up to
//! the in-flight budget and then spills to an ephemeral encrypted spool,
//! media streams in bounded chunks, and `finish` writes the digest-binding
//! manifest last and finishes the age stream. Nothing here is exposed as a
//! successful archive before that finish.

use std::collections::HashSet;
use std::io::{self, Cursor, Read, Seek, SeekFrom, Write};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::mpsc::{Receiver, SyncSender};
use std::sync::Arc;
use std::thread::JoinHandle;

use age::secrecy::SecretString;
use serde_json::{json, Value};
use sha2::{Digest, Sha256};

use crate::secretenvelope::{self, EnvelopeBinding, EnvelopeError, EnvelopePurpose};

pub(crate) const MAX_RECORD_BYTES: usize = 512 * 1024;
pub(crate) const MAX_MESSAGES_PER_ROOM: usize = 100_000;
pub(crate) const MAX_INFLIGHT_BYTES: usize = 16 * 1024 * 1024;
/// Cap of one room entry in the reader (`archiveindex`), so output stays openable.
pub(crate) const MAX_ROOM_PLAIN_BYTES: u64 = 2 * 1024 * 1024 * 1024;
pub(crate) const MAX_MEDIA_CHUNK_BYTES: usize = 2 * 1024 * 1024;
pub(crate) const MAX_MEDIA_FILE_BYTES: u64 = 512 * 1024 * 1024;
pub(crate) const MAX_TOTAL_BYTES: u64 = 10 * 1024 * 1024 * 1024;
pub(crate) const MAX_SETTINGS_BYTES: usize = 512 * 1024;
pub(crate) const MAX_MANIFEST_BYTES: usize = 1024 * 1024;
pub(crate) const MAX_FORMAT_BYTES: usize = 256 * 1024;

#[derive(Debug)]
pub(crate) enum ArchiveWriteError {
    Envelope(EnvelopeError),
    Io(io::Error),
    Invalid(&'static str),
    RecordTooLarge,
    RoomTooLarge,
    DuplicateEntry,
    MediaTooLarge,
    ManifestTooLarge,
    TotalTooLarge,
    Poisoned,
    AlreadyFinished,
}

impl std::fmt::Display for ArchiveWriteError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::Envelope(error) => write!(f, "{error}"),
            Self::Io(error) => write!(f, "archive I/O error: {error}"),
            Self::Invalid(why) => write!(f, "invalid archive write: {why}"),
            Self::RecordTooLarge => write!(f, "record exceeds the size bound"),
            Self::RoomTooLarge => write!(f, "room entry exceeds the size bound"),
            Self::DuplicateEntry => write!(f, "duplicate archive entry"),
            Self::MediaTooLarge => write!(f, "media exceeds the size bound"),
            Self::ManifestTooLarge => write!(f, "manifest exceeds the size bound"),
            Self::TotalTooLarge => write!(f, "archive exceeds the total bound"),
            Self::Poisoned => write!(f, "archive writer already failed"),
            Self::AlreadyFinished => write!(f, "archive writer already finished"),
        }
    }
}

impl std::error::Error for ArchiveWriteError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Self::Envelope(error) => Some(error),
            Self::Io(error) => Some(error),
            _ => None,
        }
    }
}

impl From<io::Error> for ArchiveWriteError {
    fn from(error: io::Error) -> Self {
        Self::Io(error)
    }
}

impl From<EnvelopeError> for ArchiveWriteError {
    fn from(error: EnvelopeError) -> Self {
        Self::Envelope(error)
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct EntryDigest {
    pub(crate) name: String,
    pub(crate) bytes: u64,
    pub(crate) sha256: String,
}

fn sha256_hex(bytes: &[u8]) -> String {
    format!("{:x}", Sha256::digest(bytes))
}

fn header_for(name: &str, size: u64) -> Result<tar::Header, ArchiveWriteError> {
    let mut header = tar::Header::new_gnu();
    header.set_size(size);
    header.set_mode(0o644);
    header.set_mtime(0);
    header.set_entry_type(tar::EntryType::Regular);
    header
        .set_path(name)
        .map_err(|_| ArchiveWriteError::Invalid("entry name not representable"))?;
    header.set_cksum();
    Ok(header)
}

struct RoomBuffer {
    ordinal: u32,
    buf: Vec<u8>,
    spool: Option<RoomSpool>,
    plain_bytes: u64,
    count: usize,
    room_id: Option<String>,
}

struct CountingWriter {
    inner: std::fs::File,
    sink_bytes: Arc<AtomicU64>,
}

impl Write for CountingWriter {
    fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
        let count = self.inner.write(buf)?;
        self.sink_bytes.fetch_add(count as u64, Ordering::Relaxed);
        Ok(count)
    }

    fn flush(&mut self) -> io::Result<()> {
        self.inner.flush()
    }
}

/// Ephemeral encrypted spill for one room entry past the in-flight budget; the
/// temporary file is deleted on drop, including abort and error paths.
struct RoomSpool {
    path: std::path::PathBuf,
    identity: age::x25519::Identity,
    writer: Option<age::stream::StreamWriter<CountingWriter>>,
    sink_bytes: Arc<AtomicU64>,
}

impl RoomSpool {
    fn write_all(&mut self, bytes: &[u8]) -> Result<(), ArchiveWriteError> {
        let writer = self
            .writer
            .as_mut()
            .ok_or(ArchiveWriteError::Poisoned)?;
        writer.write_all(bytes)?;
        Ok(())
    }
}

impl Drop for RoomSpool {
    fn drop(&mut self) {
        self.writer.take();
        let _ = std::fs::remove_file(&self.path);
    }
}

static SPOOL_SEQ: AtomicU64 = AtomicU64::new(1);

fn create_room_spool(ordinal: u32) -> Result<RoomSpool, ArchiveWriteError> {
    for _ in 0..16 {
        let seq = SPOOL_SEQ.fetch_add(1, Ordering::Relaxed);
        let path = std::env::temp_dir().join(format!(
            "lightning-archive-room-{}-{ordinal}-{seq}.age",
            std::process::id()
        ));
        let file = match std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .create_new(true)
            .open(&path)
        {
            Ok(file) => file,
            Err(error) if error.kind() == io::ErrorKind::AlreadyExists => continue,
            Err(error) => return Err(ArchiveWriteError::Io(error)),
        };
        let identity = age::x25519::Identity::generate();
        let recipient = identity.to_public();
        let encryptor = match age::Encryptor::with_recipients(std::iter::once(
            &recipient as &dyn age::Recipient,
        )) {
            Ok(encryptor) => encryptor,
            Err(_) => {
                let _ = std::fs::remove_file(&path);
                return Err(ArchiveWriteError::Invalid(
                    "room spool encryption unavailable",
                ));
            }
        };
        let sink_bytes = Arc::new(AtomicU64::new(0));
        let counting = CountingWriter {
            inner: file,
            sink_bytes: Arc::clone(&sink_bytes),
        };
        return match encryptor.wrap_output(counting) {
            Ok(writer) => Ok(RoomSpool {
                path,
                identity,
                writer: Some(writer),
                sink_bytes,
            }),
            Err(error) => {
                let _ = std::fs::remove_file(&path);
                Err(ArchiveWriteError::Io(error))
            }
        };
    }
    Err(ArchiveWriteError::Io(io::Error::new(
        io::ErrorKind::AlreadyExists,
        "room spool temp file exists",
    )))
}

struct HashingReader<R: Read> {
    inner: R,
    hasher: Sha256,
    total: u64,
}

impl<R: Read> Read for HashingReader<R> {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        let count = self.inner.read(buf)?;
        self.hasher.update(&buf[..count]);
        self.total += count as u64;
        Ok(count)
    }
}

/// Blocking reader fed by `feed_media` from another call on the same
/// writer; the tar append runs on a helper thread so the caller thread only
/// ever holds the bounded channel's worth of chunks.
struct ChunkReader {
    rx: Receiver<Vec<u8>>,
    pending: Vec<u8>,
    pos: usize,
    hasher: Sha256,
    total: u64,
    declared: u64,
}

impl Read for ChunkReader {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        if self.total >= self.declared {
            return Ok(0);
        }
        while self.pos >= self.pending.len() {
            match self.rx.recv() {
                Ok(chunk) => {
                    self.pending = chunk;
                    self.pos = 0;
                }
                Err(_) => return Ok(0),
            }
        }
        let room = (self.declared - self.total) as usize;
        let count = (self.pending.len() - self.pos).min(buf.len()).min(room);
        let slice = &self.pending[self.pos..self.pos + count];
        self.hasher.update(slice);
        buf[..count].copy_from_slice(slice);
        self.pos += count;
        self.total += count as u64;
        Ok(count)
    }
}

struct MediaInProgress<W: Write + Send + 'static> {
    tx: Option<SyncSender<Vec<u8>>>,
    handle: Option<
        JoinHandle<(
            tar::Builder<secretenvelope::EncryptStream<W>>,
            u64,
            String,
            io::Result<()>,
        )>,
    >,
    ordinal: u32,
    declared: u64,
    fed: u64,
}

pub(crate) struct ArchiveWriter<W: Write + Send + 'static> {
    tar: Option<tar::Builder<secretenvelope::EncryptStream<W>>>,
    entries: Vec<EntryDigest>,
    total_plain: u64,
    room: Option<RoomBuffer>,
    seen_rooms: HashSet<u32>,
    seen_media: HashSet<u32>,
    settings_written: bool,
    failed: bool,
    finished: bool,
    media: Option<MediaInProgress<W>>,
}

impl<W: Write + Send + 'static> ArchiveWriter<W> {
    pub(crate) fn begin(
        passphrase: SecretString,
        binding: &EnvelopeBinding,
        format_json: &[u8],
        out: W,
    ) -> Result<Self, ArchiveWriteError> {
        if format_json.len() > MAX_FORMAT_BYTES {
            return Err(ArchiveWriteError::Invalid("format entry too large"));
        }
        let format: Value =
            serde_json::from_slice(format_json).map_err(|_| ArchiveWriteError::Invalid("format is not JSON"))?;
        if !format.is_object() || format.get("version").and_then(Value::as_u64) != Some(1) {
            return Err(ArchiveWriteError::Invalid("unsupported format version"));
        }
        let stream = secretenvelope::encrypt_stream(passphrase, binding, out)?;
        let mut writer = Self {
            tar: Some(tar::Builder::new(stream)),
            entries: Vec::new(),
            total_plain: 0,
            room: None,
            seen_rooms: HashSet::new(),
            seen_media: HashSet::new(),
            settings_written: false,
            failed: false,
            finished: false,
            media: None,
        };
        writer.append_bytes("format.json", format_json)?;
        Ok(writer)
    }

    fn check_open(&self) -> Result<(), ArchiveWriteError> {
        if self.finished {
            return Err(ArchiveWriteError::AlreadyFinished);
        }
        if self.failed {
            return Err(ArchiveWriteError::Poisoned);
        }
        if self.media.is_some() {
            return Err(ArchiveWriteError::Invalid("media entry in progress"));
        }
        Ok(())
    }

    fn append_bytes(&mut self, name: &str, bytes: &[u8]) -> Result<(), ArchiveWriteError> {
        self.total_plain += bytes.len() as u64;
        if self.total_plain > MAX_TOTAL_BYTES {
            self.failed = true;
            return Err(ArchiveWriteError::TotalTooLarge);
        }
        let header = header_for(name, bytes.len() as u64)?;
        let Some(tar) = self.tar.as_mut() else {
            self.failed = true;
            return Err(ArchiveWriteError::Poisoned);
        };
        if let Err(error) = tar.append(&header, Cursor::new(bytes)) {
            self.failed = true;
            return Err(ArchiveWriteError::Io(error));
        }
        self.entries.push(EntryDigest {
            name: name.to_owned(),
            bytes: bytes.len() as u64,
            sha256: sha256_hex(bytes),
        });
        Ok(())
    }

    pub(crate) fn write_record(
        &mut self,
        ordinal: u32,
        line: &[u8],
    ) -> Result<(), ArchiveWriteError> {
        self.check_open()?;
        let line = line.strip_suffix(b"\n").unwrap_or(line);
        let line = line.strip_suffix(b"\r").unwrap_or(line);
        if line.len() > MAX_RECORD_BYTES {
            return Err(ArchiveWriteError::RecordTooLarge);
        }
        if line.contains(&b'\n') {
            return Err(ArchiveWriteError::Invalid("record contains a newline"));
        }
        let record: Value = serde_json::from_slice(line)
            .map_err(|_| ArchiveWriteError::Invalid("record is not JSON"))?;
        if !record.is_object() {
            return Err(ArchiveWriteError::Invalid("record is not an object"));
        }
        let has_body = ["body", "text", "message"]
            .iter()
            .any(|key| record.get(*key).and_then(Value::as_str).is_some());
        if !has_body {
            return Err(ArchiveWriteError::Invalid("record has no body"));
        }
        let record_room = record
            .get("room_id")
            .and_then(Value::as_str)
            .map(str::to_owned);
        let needs_new = match &self.room {
            None => true,
            Some(current) => current.ordinal != ordinal,
        };
        if needs_new {
            self.flush_room()?;
            if !self.seen_rooms.insert(ordinal) {
                return Err(ArchiveWriteError::DuplicateEntry);
            }
            self.room = Some(RoomBuffer {
                ordinal,
                buf: Vec::new(),
                spool: None,
                plain_bytes: 0,
                count: 0,
                room_id: record_room.clone(),
            });
        }
        let Some(current) = self.room.as_mut() else {
            self.failed = true;
            return Err(ArchiveWriteError::Poisoned);
        };
        if let (Some(existing), Some(incoming)) = (&current.room_id, &record_room) {
            if existing != incoming {
                return Err(ArchiveWriteError::Invalid("record room_id mismatch"));
            }
        }
        if current.room_id.is_none() {
            current.room_id = record_room;
        }
        current.count += 1;
        if current.count > MAX_MESSAGES_PER_ROOM {
            return Err(ArchiveWriteError::Invalid("room message bound reached"));
        }
        let record_bytes = line.len() as u64 + 1;
        if current.plain_bytes + record_bytes > MAX_ROOM_PLAIN_BYTES {
            return Err(ArchiveWriteError::RoomTooLarge);
        }
        current.plain_bytes += record_bytes;
        self.total_plain += record_bytes;
        if self.total_plain > MAX_TOTAL_BYTES {
            self.failed = true;
            return Err(ArchiveWriteError::TotalTooLarge);
        }
        if current.spool.is_none()
            && current.buf.len() as u64 + record_bytes > MAX_INFLIGHT_BYTES as u64
        {
            let mut spool = match create_room_spool(current.ordinal) {
                Ok(spool) => spool,
                Err(error) => {
                    self.failed = true;
                    return Err(error);
                }
            };
            let buffered = std::mem::take(&mut current.buf);
            if let Err(error) = spool.write_all(&buffered) {
                self.failed = true;
                return Err(error);
            }
            current.spool = Some(spool);
        }
        if let Some(spool) = current.spool.as_mut() {
            if let Err(error) = spool.write_all(line) {
                self.failed = true;
                return Err(error);
            }
            if let Err(error) = spool.write_all(b"\n") {
                self.failed = true;
                return Err(error);
            }
        } else {
            current.buf.extend_from_slice(line);
            current.buf.push(b'\n');
        }
        Ok(())
    }

    fn flush_room(&mut self) -> Result<(), ArchiveWriteError> {
        let Some(room) = self.room.take() else {
            return Ok(());
        };
        let name = format!("rooms/{}.jsonl", room.ordinal);
        if let Some(spool) = room.spool {
            return self.flush_spooled_room(&name, room.plain_bytes, spool);
        }
        let header = header_for(&name, room.buf.len() as u64)?;
        let Some(tar) = self.tar.as_mut() else {
            self.failed = true;
            return Err(ArchiveWriteError::Poisoned);
        };
        if let Err(error) = tar.append(&header, Cursor::new(&room.buf)) {
            self.failed = true;
            return Err(ArchiveWriteError::Io(error));
        }
        self.entries.push(EntryDigest {
            name,
            bytes: room.buf.len() as u64,
            sha256: sha256_hex(&room.buf),
        });
        Ok(())
    }

    fn flush_spooled_room(
        &mut self,
        name: &str,
        plain_bytes: u64,
        mut spool: RoomSpool,
    ) -> Result<(), ArchiveWriteError> {
        let Some(writer) = spool.writer.take() else {
            self.failed = true;
            return Err(ArchiveWriteError::Poisoned);
        };
        let counting = match writer.finish() {
            Ok(counting) => counting,
            Err(error) => {
                self.failed = true;
                return Err(ArchiveWriteError::Io(error));
            }
        };
        let mut file = counting.inner;
        if let Err(error) = file.seek(SeekFrom::Start(0)) {
            self.failed = true;
            return Err(ArchiveWriteError::Io(error));
        }
        let decryptor = match age::Decryptor::new(&mut file) {
            Ok(decryptor) => decryptor,
            Err(age::DecryptError::Io(error)) => {
                self.failed = true;
                return Err(ArchiveWriteError::Io(error));
            }
            Err(_) => {
                self.failed = true;
                return Err(ArchiveWriteError::Invalid("room spool does not decrypt"));
            }
        };
        let mut plain = match decryptor.decrypt(std::iter::once(&spool.identity as &dyn age::Identity))
        {
            Ok(plain) => plain,
            Err(_) => {
                self.failed = true;
                return Err(ArchiveWriteError::Invalid("room spool does not decrypt"));
            }
        };
        let header = header_for(name, plain_bytes)?;
        let mut hashed = HashingReader {
            inner: &mut plain,
            hasher: Sha256::new(),
            total: 0,
        };
        let result = match self.tar.as_mut() {
            Some(tar) => tar.append(&header, &mut hashed),
            None => {
                self.failed = true;
                return Err(ArchiveWriteError::Poisoned);
            }
        };
        let sha256 = format!("{:x}", hashed.hasher.finalize());
        let total = hashed.total;
        if let Err(error) = result {
            self.failed = true;
            return Err(ArchiveWriteError::Io(error));
        }
        if total != plain_bytes {
            self.failed = true;
            return Err(ArchiveWriteError::Invalid("room spool size mismatch"));
        }
        self.entries.push(EntryDigest {
            name: name.to_owned(),
            bytes: plain_bytes,
            sha256,
        });
        Ok(())
    }

    pub(crate) fn begin_media(
        &mut self,
        ordinal: u32,
        declared_size: u64,
    ) -> Result<(), ArchiveWriteError> {
        self.check_open()?;
        if declared_size > MAX_MEDIA_FILE_BYTES {
            return Err(ArchiveWriteError::MediaTooLarge);
        }
        if !self.seen_media.insert(ordinal) {
            return Err(ArchiveWriteError::DuplicateEntry);
        }
        // The room entry is flushed by the next room's first record (or by
        // finish); media entries may precede their room entry in the tar.
        self.total_plain += declared_size;
        if self.total_plain > MAX_TOTAL_BYTES {
            self.failed = true;
            return Err(ArchiveWriteError::TotalTooLarge);
        }
        let name = format!("media/{ordinal}.bin");
        let header = header_for(&name, declared_size)?;
        let Some(mut tar) = self.tar.take() else {
            self.failed = true;
            return Err(ArchiveWriteError::Poisoned);
        };
        let (tx, rx) = std::sync::mpsc::sync_channel::<Vec<u8>>(2);
        let handle = std::thread::spawn(move || {
            let mut reader = ChunkReader {
                rx,
                pending: Vec::new(),
                pos: 0,
                hasher: Sha256::new(),
                total: 0,
                declared: declared_size,
            };
            let result = tar.append(&header, &mut reader);
            let total = reader.total;
            let sha256 = format!("{:x}", reader.hasher.finalize());
            (tar, total, sha256, result)
        });
        self.media = Some(MediaInProgress {
            tx: Some(tx),
            handle: Some(handle),
            ordinal,
            declared: declared_size,
            fed: 0,
        });
        Ok(())
    }

    pub(crate) fn feed_media(&mut self, bytes: &[u8]) -> Result<(), ArchiveWriteError> {
        if bytes.len() > MAX_MEDIA_CHUNK_BYTES {
            return Err(ArchiveWriteError::Invalid("media chunk too large"));
        }
        if self.failed {
            return Err(ArchiveWriteError::Poisoned);
        }
        let over_long = {
            let media = self
                .media
                .as_ref()
                .ok_or(ArchiveWriteError::Invalid("no media entry in progress"))?;
            if media.tx.is_none() {
                return Err(ArchiveWriteError::Poisoned);
            }
            media.fed + bytes.len() as u64 > media.declared
        };
        if over_long {
            self.failed = true;
            if let Some(media) = self.media.as_mut() {
                media.tx.take();
            }
            return Err(ArchiveWriteError::Invalid("media longer than declared"));
        }
        let Some(media) = self.media.as_mut() else {
            return Err(ArchiveWriteError::Invalid("no media entry in progress"));
        };
        media.fed += bytes.len() as u64;
        let Some(tx) = media.tx.as_ref() else {
            self.failed = true;
            return Err(ArchiveWriteError::Poisoned);
        };
        tx.send(bytes.to_vec()).map_err(|_| {
            ArchiveWriteError::Io(io::Error::new(
                io::ErrorKind::BrokenPipe,
                "media writer stopped",
            ))
        })?;
        Ok(())
    }

    pub(crate) fn finish_media(&mut self) -> Result<(), ArchiveWriteError> {
        let mut media = self
            .media
            .take()
            .ok_or(ArchiveWriteError::Invalid("no media entry in progress"))?;
        media.tx.take();
        let Some(handle) = media.handle.take() else {
            self.failed = true;
            return Err(ArchiveWriteError::Poisoned);
        };
        let (tar, total, sha256, result) = match handle.join() {
            Ok(joined) => joined,
            Err(_) => {
                self.failed = true;
                return Err(ArchiveWriteError::Invalid("media writer thread panicked"));
            }
        };
        self.tar = Some(tar);
        if let Err(error) = result {
            self.failed = true;
            return Err(ArchiveWriteError::Io(error));
        }
        if total != media.declared || media.fed != media.declared {
            self.failed = true;
            return Err(ArchiveWriteError::Invalid("media size mismatch"));
        }
        self.entries.push(EntryDigest {
            name: format!("media/{}.bin", media.ordinal),
            bytes: total,
            sha256,
        });
        Ok(())
    }

    pub(crate) fn add_media<R: Read>(
        &mut self,
        ordinal: u32,
        declared_size: u64,
        reader: &mut R,
    ) -> Result<(), ArchiveWriteError> {
        self.begin_media(ordinal, declared_size)?;
        let mut chunk = vec![0u8; MAX_MEDIA_CHUNK_BYTES];
        let mut remaining = declared_size;
        while remaining > 0 {
            let want = remaining.min(chunk.len() as u64) as usize;
            let count = reader
                .read(&mut chunk[..want])
                .map_err(ArchiveWriteError::Io)?;
            if count == 0 {
                break;
            }
            remaining -= count as u64;
            self.feed_media(&chunk[..count])?;
        }
        self.finish_media()
    }

    /// Drops the writer without finishing the age stream; joins a media
    /// helper thread first so no writer outlives the abort.
    pub(crate) fn abort(mut self) {
        if let Some(mut media) = self.media.take() {
            media.tx.take();
            if let Some(handle) = media.handle.take() {
                let _ = handle.join();
            }
        }
    }

    pub(crate) fn set_settings(&mut self, bytes: &[u8]) -> Result<(), ArchiveWriteError> {
        self.check_open()?;
        if self.settings_written {
            return Err(ArchiveWriteError::DuplicateEntry);
        }
        if bytes.len() > MAX_SETTINGS_BYTES {
            return Err(ArchiveWriteError::Invalid("settings entry too large"));
        }
        self.flush_room()?;
        self.settings_written = true;
        self.append_bytes("settings.json", bytes)
    }

    /// Writes the final manifest, finishes the tar stream and the age
    /// encryptor, and returns the output with every entry digest.
    pub(crate) fn finish(
        mut self,
        manifest_extra: Value,
    ) -> Result<(W, Vec<EntryDigest>), ArchiveWriteError> {
        self.check_open()?;
        self.flush_room()?;
        let Some(mut manifest) = manifest_extra.as_object().cloned() else {
            return Err(ArchiveWriteError::Invalid("manifest must be an object"));
        };
        if manifest.contains_key("entries") {
            return Err(ArchiveWriteError::Invalid("manifest entries are writer-owned"));
        }
        if let Some(version) = manifest.get("version") {
            if version.as_u64() != Some(1) {
                return Err(ArchiveWriteError::Invalid("manifest version is writer-owned"));
            }
        }
        manifest.insert(
            "version".to_owned(),
            json!(1),
        );
        let entries: Vec<Value> = self
            .entries
            .iter()
            .map(|entry| {
                json!({
                    "name": entry.name,
                    "bytes": entry.bytes,
                    "sha256": entry.sha256,
                })
            })
            .collect();
        manifest.insert("entries".to_owned(), Value::Array(entries));
        let manifest_bytes = serde_json::to_vec(&Value::Object(manifest))
            .map_err(|_| ArchiveWriteError::Invalid("manifest is not serializable"))?;
        if manifest_bytes.len() > MAX_MANIFEST_BYTES {
            return Err(ArchiveWriteError::ManifestTooLarge);
        }
        // append_bytes would reuse the entries vec mid-finish; write directly
        // and keep the returned digests to pre-manifest entries.
        let finished_entries = std::mem::take(&mut self.entries);
        self.append_bytes("manifest.json", &manifest_bytes)?;
        self.finished = true;
        let Some(mut tar) = self.tar.take() else {
            return Err(ArchiveWriteError::Poisoned);
        };
        tar.finish()
            .map_err(|error| ArchiveWriteError::Io(error))?;
        let stream = tar
            .into_inner()
            .map_err(|error| ArchiveWriteError::Io(error))?;
        let out = stream.finish()?;
        Ok((out, finished_entries))
    }
}

// FFI writer handles for the C++ export controller. Every call is scoped to
// the handle; a failed finish removes the writer so no half-open archive can
// be finished twice.
static WRITERS: std::sync::Mutex<Option<std::collections::HashMap<u64, ArchiveWriter<std::fs::File>>>> =
    std::sync::Mutex::new(None);
static NEXT_WRITER: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1);

fn sync_or_io<S: FnOnce() -> io::Result<()>>(sync: S) -> Result<(), ArchiveWriteError> {
    sync().map_err(ArchiveWriteError::Io)
}

fn writer_json(ok: bool, handle: u64, error: &str) -> *mut std::os::raw::c_char {
    let text = serde_json::json!({"ok": ok, "handle": handle, "error": error}).to_string();
    std::ffi::CString::new(text)
        .map(|value| value.into_raw())
        .unwrap_or_else(|_| std::ffi::CString::new("{}").unwrap().into_raw())
}

fn finish_and_sync<W: Write + Send + 'static>(
    writer: ArchiveWriter<W>,
    extra: Value,
    sync: impl FnOnce(&W) -> io::Result<()>,
) -> Result<W, ArchiveWriteError> {
    let (out, _entries) = writer.finish(extra)?;
    sync_or_io(|| sync(&out))?;
    Ok(out)
}

#[cfg(unix)]
extern "C" {
    fn geteuid() -> u32;
}

#[cfg(unix)]
fn current_uid() -> u32 {
    // SAFETY: geteuid has no preconditions and only reads the caller's uid.
    unsafe { geteuid() }
}

// The staging file is created privately by the caller; refuse anything that
// is not that empty regular owner-only file before writing a byte to it.
fn open_staging_file(path: &str) -> io::Result<std::fs::File> {
    let listed = std::fs::symlink_metadata(path)?;
    if !listed.file_type().is_file() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "staging path is not a regular file",
        ));
    }
    let mut options = std::fs::OpenOptions::new();
    options.write(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.mode(0o600);
        #[cfg(any(target_os = "linux", target_os = "android"))]
        options.custom_flags(0o400000); // O_NOFOLLOW
    }
    #[cfg(any(
        target_os = "macos",
        target_os = "ios",
        target_os = "tvos",
        target_os = "watchos",
        target_os = "visionos",
        target_os = "freebsd",
        target_os = "openbsd",
        target_os = "netbsd",
        target_os = "dragonfly"
    ))]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.custom_flags(0x0100); // O_NOFOLLOW
    }
    let file = options.open(path)?;
    let meta = file.metadata()?;
    if !meta.file_type().is_file() || meta.len() != 0 {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "staging file is not empty",
        ));
    }
    #[cfg(unix)]
    {
        use std::os::unix::fs::{MetadataExt, PermissionsExt};
        if meta.uid() != current_uid() || meta.permissions().mode() & 0o777 != 0o600 {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                "staging file is not owner-only",
            ));
        }
    }
    Ok(file)
}

fn with_writer<R>(
    handle: u64,
    body: impl FnOnce(&mut ArchiveWriter<std::fs::File>) -> Result<R, ArchiveWriteError>,
) -> Result<R, ArchiveWriteError> {
    let mut guard = WRITERS.lock().unwrap();
    let writers = guard.as_mut().ok_or(ArchiveWriteError::Invalid("no archive writers"))?;
    let writer = writers
        .get_mut(&handle)
        .ok_or(ArchiveWriteError::Invalid("unknown archive writer handle"))?;
    body(writer)
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_writer_begin(
    path: *const std::os::raw::c_char,
    passphrase: *const std::os::raw::c_char,
    account_record_id: *const std::os::raw::c_char,
    format_json: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    let read = |ptr: *const std::os::raw::c_char| -> Option<String> {
        if ptr.is_null() {
            return None;
        }
        Some(unsafe { std::ffi::CStr::from_ptr(ptr) }.to_string_lossy().into_owned())
    };
    let (Some(path), Some(passphrase), Some(account), Some(format)) =
        (read(path), read(passphrase), read(account_record_id), read(format_json))
    else {
        return writer_json(false, 0, "invalid-archive");
    };
    let binding = match EnvelopeBinding::new(EnvelopePurpose::Archive, &account) {
        Ok(binding) => binding,
        Err(_) => return writer_json(false, 0, "invalid-archive"),
    };
    let file = match open_staging_file(&path) {
        Ok(file) => file,
        Err(_) => return writer_json(false, 0, "io"),
    };
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        match file.metadata() {
            Ok(meta) if meta.is_file() && meta.permissions().mode() & 0o777 == 0o600 => {}
            _ => return writer_json(false, 0, "io"),
        }
    }
    let writer = ArchiveWriter::begin(
        SecretString::from(passphrase),
        &binding,
        format.as_bytes(),
        file,
    );
    match writer {
        Ok(writer) => {
            let handle = NEXT_WRITER.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            WRITERS
                .lock()
                .unwrap()
                .get_or_insert_with(std::collections::HashMap::new)
                .insert(handle, writer);
            writer_json(true, handle, "")
        }
        Err(_) => writer_json(false, 0, "invalid-archive"),
    }
}


#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_writer_record(
    handle: u64,
    ordinal: u32,
    line: *const std::os::raw::c_char,
) -> std::os::raw::c_int {
    if line.is_null() {
        return 0;
    }
    let line = unsafe { std::ffi::CStr::from_ptr(line) }.to_string_lossy();
    match with_writer(handle, |writer| writer.write_record(ordinal, line.as_bytes())) {
        Ok(()) => 1,
        Err(_) => 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_writer_media_begin(
    handle: u64,
    ordinal: u32,
    declared_size: u64,
) -> std::os::raw::c_int {
    match with_writer(handle, |writer| writer.begin_media(ordinal, declared_size)) {
        Ok(()) => 1,
        Err(_) => 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_writer_media_chunk(
    handle: u64,
    data: *const u8,
    len: usize,
) -> std::os::raw::c_int {
    if data.is_null() && len > 0 {
        return 0;
    }
    let bytes = if len == 0 {
        &[][..]
    } else {
        unsafe { std::slice::from_raw_parts(data, len) }
    };
    match with_writer(handle, |writer| writer.feed_media(bytes)) {
        Ok(()) => 1,
        Err(_) => 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_writer_media_finish(handle: u64) -> std::os::raw::c_int {
    match with_writer(handle, |writer| writer.finish_media()) {
        Ok(()) => 1,
        Err(_) => 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_writer_settings(
    handle: u64,
    data: *const u8,
    len: usize,
) -> std::os::raw::c_int {
    if data.is_null() && len > 0 {
        return 0;
    }
    let bytes = if len == 0 {
        &[][..]
    } else {
        unsafe { std::slice::from_raw_parts(data, len) }
    };
    match with_writer(handle, |writer| writer.set_settings(bytes)) {
        Ok(()) => 1,
        Err(_) => 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_writer_finish(
    handle: u64,
    manifest_extra_json: *const std::os::raw::c_char,
) -> *mut std::os::raw::c_char {
    if manifest_extra_json.is_null() {
        return writer_json(false, handle, "invalid-archive");
    }
    let text = unsafe { std::ffi::CStr::from_ptr(manifest_extra_json) }.to_string_lossy();
    let extra: Value = match serde_json::from_str(&text) {
        Ok(value) => value,
        Err(_) => return writer_json(false, handle, "invalid-archive"),
    };
    let writer = {
        let mut guard = WRITERS.lock().unwrap();
        guard.as_mut().and_then(|writers| writers.remove(&handle))
    };
    let Some(writer) = writer else {
        return writer_json(false, handle, "invalid-archive");
    };
    match finish_and_sync(writer, extra, |file: &std::fs::File| file.sync_all()) {
        Ok(_file) => writer_json(true, handle, ""),
        Err(ArchiveWriteError::Io(_)) => writer_json(false, handle, "io"),
        Err(_) => writer_json(false, handle, "invalid-archive"),
    }
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_archive_writer_abort(handle: u64) {
    let writer = {
        let mut guard = WRITERS.lock().unwrap();
        guard.as_mut().and_then(|writers| writers.remove(&handle))
    };
    if let Some(writer) = writer {
        writer.abort();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::secretenvelope::{decrypt, EnvelopeBinding, EnvelopePurpose};
    use std::io::Cursor;

    const PASS: &str = "archive-codec-test-passphrase";
    const ACCOUNT: &str = "test-account";

    static OPEN_COUNTER: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);

    #[derive(Clone)]
    struct SharedBuf(std::sync::Arc<std::sync::Mutex<Vec<u8>>>);

    impl std::io::Write for SharedBuf {
        fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
            self.0.lock().unwrap().extend_from_slice(buf);
            Ok(buf.len())
        }
        fn flush(&mut self) -> std::io::Result<()> {
            Ok(())
        }
    }

    fn binding() -> EnvelopeBinding {
        EnvelopeBinding::new(EnvelopePurpose::Archive, ACCOUNT).unwrap()
    }

    fn format_json() -> Vec<u8> {
        serde_json::to_vec(&json!({
            "version": 1,
            "archive_id": "codec-test-1",
            "scope": "selected_rooms",
        }))
        .unwrap()
    }

    fn record(body: &str) -> Vec<u8> {
        serde_json::to_vec(&json!({
            "room_id": "!a:x",
            "event_id": "$1",
            "sender": "@ann:x",
            "display_name": "Ann",
            "timestamp": 10,
            "body": body,
        }))
        .unwrap()
    }

    fn build() -> Vec<u8> {
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        writer.write_record(0, &record("hello archive")).unwrap();
        writer.write_record(0, &record("second")).unwrap();
        writer
            .add_media(0, 8, &mut Cursor::new(b"\x89PNG\r\n\x1a\n"))
            .unwrap();
        writer.set_settings(b"{\"theme\":\"dark\"}").unwrap();
        let (out, _entries) = writer
            .finish(json!({
                "rooms": [{"ordinal": 0, "room_id": "!a:x", "name": "Alpha",
                           "coverage": {"complete": true}}],
                "coverage": {"complete": true},
            }))
            .unwrap();
        out
    }

    fn decrypt_all(ciphertext: &[u8]) -> Result<Vec<u8>, EnvelopeError> {
        let mut plain = Vec::new();
        decrypt(
            SecretString::from(PASS.to_owned()),
            &binding(),
            Cursor::new(ciphertext),
            &mut plain,
        )?;
        Ok(plain)
    }

    fn tar_entries(plain: &[u8]) -> Vec<(String, Vec<u8>)> {
        let mut archive = tar::Archive::new(Cursor::new(plain));
        let mut out = Vec::new();
        for entry in archive.entries().unwrap() {
            let mut entry = entry.unwrap();
            let name = entry.path().unwrap().to_string_lossy().into_owned();
            let mut bytes = Vec::new();
            entry.read_to_end(&mut bytes).unwrap();
            out.push((name, bytes));
        }
        out
    }

    #[test]
    fn round_trip_binds_manifest_digests_and_entry_order() {
        let ciphertext = build();
        let plain = decrypt_all(&ciphertext).unwrap();
        let entries = tar_entries(&plain);
        let names: Vec<&str> = entries.iter().map(|(name, _)| name.as_str()).collect();
        assert_eq!(
            names,
            ["format.json", "media/0.bin", "rooms/0.jsonl", "settings.json", "manifest.json"]
        );
        let manifest: Value = serde_json::from_slice(&entries[4].1).unwrap();
        let listed = manifest["entries"].as_array().unwrap();
        assert_eq!(listed.len(), 4);
        for item in listed {
            let name = item["name"].as_str().unwrap();
            let bytes = &entries.iter().find(|(n, _)| n == name).unwrap().1;
            assert_eq!(item["sha256"].as_str().unwrap(), sha256_hex(bytes), "{name}");
            assert_eq!(item["bytes"].as_u64().unwrap(), bytes.len() as u64, "{name}");
        }
        assert_eq!(manifest["rooms"][0]["name"], "Alpha");
    }

    #[test]
    fn independent_raw_age_decryptor_reads_the_writer_payload() {
        use std::io::BufRead as _;
        let ciphertext = build();
        let decryptor = age::Decryptor::new(Cursor::new(&ciphertext)).unwrap();
        assert!(decryptor.is_scrypt());
        let mut identity = age::scrypt::Identity::new(SecretString::from(PASS.to_owned()));
        identity.set_max_work_factor(crate::secretenvelope::MAX_WORK_FACTOR);
        let plain = decryptor
            .decrypt(std::iter::once(&identity as &dyn age::Identity))
            .unwrap();
        let mut buffered = std::io::BufReader::new(plain);
        let mut binding_line = Vec::new();
        buffered.read_until(b'\n', &mut binding_line).unwrap();
        assert_eq!(
            binding_line,
            b"lightning-secret-envelope/1 archive test-account\n"
        );
        let mut tar_plain = Vec::new();
        buffered.read_to_end(&mut tar_plain).unwrap();
        let entries = tar_entries(&tar_plain);
        let names: Vec<&str> = entries.iter().map(|(name, _)| name.as_str()).collect();
        assert_eq!(
            names,
            ["format.json", "media/0.bin", "rooms/0.jsonl", "settings.json", "manifest.json"]
        );
        let manifest_bytes = &entries
            .iter()
            .find(|(name, _)| name == "manifest.json")
            .unwrap()
            .1;
        let manifest: Value = serde_json::from_slice(manifest_bytes).unwrap();
        for item in manifest["entries"].as_array().unwrap() {
            let name = item["name"].as_str().unwrap();
            let bytes = &entries.iter().find(|(n, _)| n == name).unwrap().1;
            assert_eq!(item["sha256"].as_str().unwrap(), sha256_hex(bytes), "{name}");
            assert_eq!(item["bytes"].as_u64().unwrap(), bytes.len() as u64, "{name}");
        }
    }

    #[test]
    fn wrong_passphrase_and_truncation_yield_no_plaintext() {
        let ciphertext = build();
        let wrong = decrypt(
            SecretString::from("wrong-passphrase".to_owned()),
            &binding(),
            Cursor::new(&ciphertext),
            &mut Vec::new(),
        );
        assert!(wrong.is_err());
        let truncated = &ciphertext[..ciphertext.len() - 1];
        assert!(decrypt_all(truncated).is_err());
    }

    struct SharedSink(std::sync::Arc<std::sync::Mutex<Vec<u8>>>);

    impl std::io::Write for SharedSink {
        fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
            self.0.lock().unwrap().extend_from_slice(buf);
            Ok(buf.len())
        }

        fn flush(&mut self) -> std::io::Result<()> {
            Ok(())
        }
    }

    fn unfinished_writer() -> (
        ArchiveWriter<SharedSink>,
        std::sync::Arc<std::sync::Mutex<Vec<u8>>>,
    ) {
        let captured = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            SharedSink(std::sync::Arc::clone(&captured)),
        )
        .unwrap();
        let body = "x".repeat(70_000);
        for _ in 0..4 {
            writer.write_record(0, &record(&body)).unwrap();
        }
        writer.write_record(1, &record("next room")).unwrap();
        (writer, captured)
    }

    #[test]
    fn unfinished_writer_output_does_not_decrypt() {
        let (writer, captured) = unfinished_writer();
        drop(writer);
        let bytes = captured.lock().unwrap().clone();
        assert!(!bytes.is_empty());
        assert!(decrypt_all(&bytes).is_err());

        let (writer, captured) = unfinished_writer();
        writer.abort();
        let bytes = captured.lock().unwrap().clone();
        assert!(!bytes.is_empty());
        assert!(decrypt_all(&bytes).is_err());
    }

    #[test]
    fn duplicate_room_and_media_ordinals_are_rejected() {
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        writer.write_record(0, &record("one")).unwrap();
        writer.write_record(1, &record("two")).unwrap();
        assert!(matches!(
            writer.write_record(0, &record("again")),
            Err(ArchiveWriteError::DuplicateEntry)
        ));
        writer
            .add_media(0, 3, &mut Cursor::new(b"abc"))
            .unwrap();
        assert!(matches!(
            writer.add_media(0, 3, &mut Cursor::new(b"abc")),
            Err(ArchiveWriteError::DuplicateEntry)
        ));
    }

    #[test]
    fn oversized_and_hostile_records_are_rejected() {
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        let big = vec![b'a'; MAX_RECORD_BYTES + 1];
        assert!(matches!(
            writer.write_record(0, &big),
            Err(ArchiveWriteError::RecordTooLarge)
        ));
        assert!(writer.write_record(0, b"not json").is_err());
        let no_body = serde_json::to_vec(&json!({"room_id": "!a:x"})).unwrap();
        assert!(writer.write_record(0, &no_body).is_err());
        let other_room = serde_json::to_vec(&json!({"room_id": "!b:x", "body": "x"})).unwrap();
        writer.write_record(0, &record("first")).unwrap();
        assert!(writer.write_record(0, &other_room).is_err());
    }

    #[test]
    fn unsupported_format_version_is_rejected_at_begin() {
        let bad = serde_json::to_vec(&json!({"version": 2})).unwrap();
        let result = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &bad,
            Vec::new(),
        );
        assert!(matches!(result, Err(ArchiveWriteError::Invalid(_))));
    }

    #[test]
    fn media_size_mismatch_poisons_the_writer() {
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        assert!(writer.add_media(0, 10, &mut Cursor::new(b"abc")).is_err());
        assert!(matches!(
            writer.write_record(0, &record("after")),
            Err(ArchiveWriteError::Poisoned)
        ));
    }

    #[test]
    fn feed_after_overlong_chunk_returns_error_not_panic() {
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        writer.begin_media(0, 10).unwrap();
        assert!(writer.feed_media(&[0u8; 11]).is_err());
        assert!(matches!(
            writer.feed_media(b"12345"),
            Err(ArchiveWriteError::Poisoned)
        ));
    }

    #[test]
    fn manifest_entries_are_writer_owned() {
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        writer.write_record(0, &record("one")).unwrap();
        assert!(matches!(
            writer.finish(json!({"entries": []})),
            Err(ArchiveWriteError::Invalid(_))
        ));
    }

    #[test]
    fn manifest_version_is_writer_owned() {
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        writer.write_record(0, &record("one")).unwrap();
        assert!(matches!(
            writer.finish(json!({"version": 2})),
            Err(ArchiveWriteError::Invalid(_))
        ));
    }

    #[test]
    fn truncation_at_sampled_prefixes_never_decrypts() {
        let ciphertext = build();
        let lengths: Vec<usize> = (0..ciphertext.len())
            .step_by(211)
            .chain([ciphertext.len() - 1, ciphertext.len() - 16])
            .collect();
        for len in lengths {
            assert!(
                decrypt_all(&ciphertext[..len]).is_err(),
                "prefix of {len} bytes must not open"
            );
        }
    }

    #[test]
    fn tampered_ciphertext_bytes_never_decrypt() {
        let mut ciphertext = build();
        for offset in [0usize, 40, 200, 400] {
            if offset >= ciphertext.len() {
                continue;
            }
            let original = ciphertext[offset];
            ciphertext[offset] ^= 0xff;
            assert!(
                decrypt_all(&ciphertext).is_err(),
                "tamper at {offset} must not open"
            );
            ciphertext[offset] = original;
        }
        assert!(decrypt_all(&ciphertext).is_ok());
    }

    #[test]
    fn oversized_media_chunk_is_rejected_and_writer_stays_consistent() {
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        let declared = (MAX_MEDIA_CHUNK_BYTES + 16) as u64;
        writer.begin_media(0, declared).unwrap();
        let big = vec![b'a'; MAX_MEDIA_CHUNK_BYTES + 1];
        assert!(matches!(
            writer.feed_media(&big),
            Err(ArchiveWriteError::Invalid(_))
        ));
        let exact = vec![b'b'; MAX_MEDIA_CHUNK_BYTES];
        writer.feed_media(&exact).unwrap();
        let rest = vec![b'c'; 16];
        writer.feed_media(&rest).unwrap();
        writer.finish_media().unwrap();
        let (out, entries) = writer.finish(json!({})).unwrap();
        let mut expected = vec![b'b'; MAX_MEDIA_CHUNK_BYTES];
        expected.extend_from_slice(&[b'c'; 16]);
        let entry = entries.iter().find(|entry| entry.name == "media/0.bin").unwrap();
        assert_eq!(entry.bytes, expected.len() as u64);
        assert_eq!(entry.sha256, sha256_hex(&expected));
        let plain = decrypt_all(&out).unwrap();
        let found = tar_entries(&plain);
        assert_eq!(
            found.iter().find(|(name, _)| name == "media/0.bin").unwrap().1,
            expected
        );
    }

    #[test]
    fn abort_with_media_in_progress_joins_cleanly() {
        let sink = SharedBuf(std::sync::Arc::new(std::sync::Mutex::new(Vec::new())));
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            sink.clone(),
        )
        .unwrap();
        writer.begin_media(0, 100).unwrap();
        writer.feed_media(b"partial").unwrap();
        let (done_tx, done_rx) = std::sync::mpsc::channel();
        std::thread::spawn(move || {
            writer.abort();
            let _ = done_tx.send(());
        });
        done_rx
            .recv_timeout(std::time::Duration::from_secs(10))
            .expect("abort with media in progress must settle");
        let partial = sink.0.lock().unwrap().clone();
        assert!(
            decrypt_all(&partial).is_err(),
            "aborted partial output must not decrypt as complete"
        );
    }

    #[test]
    fn record_at_exact_size_bound_is_accepted() {
        let overhead = record("").len();
        let body = "a".repeat(MAX_RECORD_BYTES - overhead);
        let line = record(&body);
        assert_eq!(line.len(), MAX_RECORD_BYTES);
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        writer.write_record(0, &line).unwrap();
        let (out, _entries) = writer.finish(json!({})).unwrap();
        let plain = decrypt_all(&out).unwrap();
        let entries = tar_entries(&plain);
        assert_eq!(entries[1].1.len(), MAX_RECORD_BYTES + 1);
    }

    #[test]
    fn room_spills_past_in_flight_budget_and_still_verifies() {
        let overhead = record("").len();
        let body = "a".repeat(MAX_RECORD_BYTES - overhead);
        let line = record(&body);
        assert_eq!(line.len(), MAX_RECORD_BYTES);
        let records = MAX_INFLIGHT_BYTES / MAX_RECORD_BYTES + 8;
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        for _ in 0..records {
            writer.write_record(0, &line).unwrap();
        }
        let room = writer.room.as_ref().unwrap();
        assert!(room.buf.is_empty());
        let spool = room.spool.as_ref().unwrap();
        assert!(spool.sink_bytes.load(Ordering::Relaxed) > MAX_INFLIGHT_BYTES as u64);
        let mut expected = Vec::new();
        for _ in 0..records {
            expected.extend_from_slice(&line);
            expected.push(b'\n');
        }
        let (out, entries) = writer.finish(json!({})).unwrap();
        let entry = entries
            .iter()
            .find(|entry| entry.name == "rooms/0.jsonl")
            .unwrap();
        assert_eq!(entry.bytes, expected.len() as u64);
        assert_eq!(entry.sha256, sha256_hex(&expected));
        let plain = decrypt_all(&out).unwrap();
        let tar = tar_entries(&plain);
        let room_entry = tar
            .iter()
            .find(|(name, _)| name == "rooms/0.jsonl")
            .unwrap();
        assert_eq!(room_entry.1, expected);
        let manifest_bytes = &tar
            .iter()
            .find(|(name, _)| name == "manifest.json")
            .unwrap()
            .1;
        let manifest: Value = serde_json::from_slice(manifest_bytes).unwrap();
        let listed = manifest["entries"]
            .as_array()
            .unwrap()
            .iter()
            .find(|item| item["name"] == "rooms/0.jsonl")
            .unwrap();
        assert_eq!(listed["sha256"].as_str().unwrap(), entry.sha256);
        assert_eq!(listed["bytes"].as_u64().unwrap(), entry.bytes);
    }

    #[test]
    fn reader_rejects_archive_whose_body_changed_after_manifest() {
        if !cfg!(feature = "sqlcipher") {
            return;
        }
        let ciphertext = build();
        let mut plain = decrypt_all(&ciphertext).unwrap();
        let at = plain
            .windows(b"hello archive".len())
            .position(|window| window == b"hello archive")
            .expect("record body inside the tar payload");
        plain[at] = b'H';
        let mut reencrypted = Vec::new();
        secretenvelope::encrypt(
            SecretString::from(PASS.to_owned()),
            &binding(),
            Cursor::new(&plain),
            &mut reencrypted,
        )
        .unwrap();
        let dir = std::env::temp_dir().join(format!(
            "lightning-archive22-{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let archive_path = dir.join("tampered.age");
        std::fs::write(&archive_path, &reencrypted).unwrap();
        let key_hex = "2222222222222222222222222222222222222222222222222222222222222222";
        let path_c = std::ffi::CString::new(archive_path.to_str().unwrap()).unwrap();
        let pass_c = std::ffi::CString::new(PASS).unwrap();
        let key_c = std::ffi::CString::new(key_hex).unwrap();
        let scratch_c = std::ffi::CString::new(dir.join("scratch").to_str().unwrap()).unwrap();
        let raw = unsafe {
            crate::archiveindex::mx_rust_archive_open(
                path_c.as_ptr(),
                pass_c.as_ptr(),
                key_c.as_ptr(),
                scratch_c.as_ptr(),
                991,
            )
        };
        let text = unsafe { std::ffi::CStr::from_ptr(raw) }.to_string_lossy().into_owned();
        unsafe { crate::mx_rust_free_cstring(raw) };
        let opened: Value = serde_json::from_str(&text).unwrap();
        assert_eq!(opened["ok"], false, "digest mismatch must not open a viewer: {opened}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn large_media_streams_and_digests_match() {
        let payload: Vec<u8> = (0..5 * 1024 * 1024).map(|i| (i % 251) as u8).collect();
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        writer
            .add_media(3, payload.len() as u64, &mut Cursor::new(&payload))
            .unwrap();
        let (out, entries) = writer.finish(json!({})).unwrap();
        let entry = entries.iter().find(|entry| entry.name == "media/3.bin").unwrap();
        assert_eq!(entry.sha256, sha256_hex(&payload));
        let plain = decrypt_all(&out).unwrap();
        let found = tar_entries(&plain);
        assert_eq!(found[1].1, payload);
    }

    fn assert_archive_open_fails(bytes: &[u8], tag: &str) {
        let n = OPEN_COUNTER.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        let dir = std::env::temp_dir().join(format!(
            "lightning-archive22-{tag}-{}-{n}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let archive_path = dir.join("a.age");
        std::fs::write(&archive_path, bytes).unwrap();
        let scratch = dir.join("scratch");
        let key_hex = "2222222222222222222222222222222222222222222222222222222222222222";
        let path_c = std::ffi::CString::new(archive_path.to_str().unwrap()).unwrap();
        let pass_c = std::ffi::CString::new(PASS).unwrap();
        let key_c = std::ffi::CString::new(key_hex).unwrap();
        let scratch_c = std::ffi::CString::new(scratch.to_str().unwrap()).unwrap();
        let raw = unsafe {
            crate::archiveindex::mx_rust_archive_open(
                path_c.as_ptr(),
                pass_c.as_ptr(),
                key_c.as_ptr(),
                scratch_c.as_ptr(),
                991 + n as u64,
            )
        };
        let text = unsafe { std::ffi::CStr::from_ptr(raw) }.to_string_lossy().into_owned();
        unsafe { crate::mx_rust_free_cstring(raw) };
        let opened: Value = serde_json::from_str(&text).unwrap();
        assert_eq!(opened["ok"], false, "{tag}: open must fail: {opened}");
        assert!(
            !scratch.join("archive-index.db").exists(),
            "{tag}: failed open left an index behind"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn multi_chunk_truncation_and_tamper_never_open() {
        const STREAM_CHUNK: usize = 65_552;
        let payload: Vec<u8> = (0..200_000u32).map(|i| (i % 251) as u8).collect();
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        writer
            .add_media(0, payload.len() as u64, &mut Cursor::new(&payload))
            .unwrap();
        let (ciphertext, _entries) = writer.finish(json!({})).unwrap();
        let mac = ciphertext
            .windows(5)
            .position(|window| window == b"\n--- ")
            .expect("age header MAC line");
        let header_len = mac
            + 1
            + ciphertext[mac + 1..]
                .iter()
                .position(|&byte| byte == b'\n')
                .expect("age header MAC newline")
            + 1;
        let body = ciphertext.len() - header_len;
        assert!(body > 2 * STREAM_CHUNK, "need at least 3 STREAM chunks, body {body}");
        let mut truncations: Vec<usize> = (1..)
            .map(|k| header_len + k * STREAM_CHUNK)
            .take_while(|&offset| offset < ciphertext.len())
            .collect();
        truncations.push(ciphertext.len() - 1);
        truncations.push(ciphertext.len() - 16);
        for len in &truncations {
            assert!(decrypt_all(&ciphertext[..*len]).is_err(), "truncation at {len}");
            assert_archive_open_fails(&ciphertext[..*len], "trunc");
        }

        for offset in [
            header_len + STREAM_CHUNK + 100,
            header_len + 2 * STREAM_CHUNK + 100,
            ciphertext.len() - 1,
        ] {
            let mut tampered = ciphertext.clone();
            tampered[offset] ^= 0xff;
            assert!(decrypt_all(&tampered).is_err(), "tamper at {offset}");
            assert_archive_open_fails(&tampered, "tamper");
        }
        assert!(decrypt_all(&ciphertext).is_ok());
    }

    #[test]
    fn finish_sync_failure_is_not_a_finished_archive() {
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        writer.write_record(0, &record("hello archive")).unwrap();
        let result = finish_and_sync(writer, json!({}), |_| {
            Err(io::Error::new(io::ErrorKind::InvalidInput, "sync failed"))
        });
        assert!(result.is_err(), "a failed sync must not report a finished archive");
    }

    #[test]
    fn sync_failure_maps_to_io_error() {
        let failed = sync_or_io(|| Err(io::Error::new(io::ErrorKind::Other, "disk full")));
        assert!(matches!(failed, Err(ArchiveWriteError::Io(_))));
        assert!(sync_or_io(|| Ok(())).is_ok());
    }

    #[cfg(unix)]
    #[test]
    fn writer_begin_refuses_symlink_staging_path() {
        let n = OPEN_COUNTER.fetch_add(1, Ordering::Relaxed);
        let dir = std::env::temp_dir().join(format!(
            "lightning-archive-symlink-{}-{n}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let sentinel = dir.join("sentinel.bin");
        std::fs::write(&sentinel, b"prior-bytes").unwrap();
        let staging = dir.join("staging.age");
        std::os::unix::fs::symlink(&sentinel, &staging).unwrap();
        let path_c = std::ffi::CString::new(staging.to_str().unwrap()).unwrap();
        let pass_c = std::ffi::CString::new(PASS).unwrap();
        let account_c = std::ffi::CString::new(ACCOUNT).unwrap();
        let format_c = std::ffi::CString::new(String::from_utf8(format_json()).unwrap())
            .unwrap();
        let raw = unsafe {
            mx_rust_archive_writer_begin(
                path_c.as_ptr(),
                pass_c.as_ptr(),
                account_c.as_ptr(),
                format_c.as_ptr(),
            )
        };
        let text = unsafe { std::ffi::CStr::from_ptr(raw) }.to_string_lossy().into_owned();
        unsafe { crate::mx_rust_free_cstring(raw) };
        let begun: Value = serde_json::from_str(&text).unwrap();
        assert_eq!(begun["ok"], false, "symlink staging must be refused: {begun}");
        assert_eq!(begun["handle"], 0);
        assert_eq!(std::fs::read(&sentinel).unwrap(), b"prior-bytes");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn writer_begin_accepts_private_staging_file() {
        use std::os::unix::fs::OpenOptionsExt;
        let n = OPEN_COUNTER.fetch_add(1, Ordering::Relaxed);
        let dir = std::env::temp_dir().join(format!(
            "lightning-archive-private-{}-{n}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let staging = dir.join("staging.age");
        std::fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&staging)
            .unwrap();
        let path_c = std::ffi::CString::new(staging.to_str().unwrap()).unwrap();
        let pass_c = std::ffi::CString::new(PASS).unwrap();
        let account_c = std::ffi::CString::new(ACCOUNT).unwrap();
        let format_c = std::ffi::CString::new(String::from_utf8(format_json()).unwrap())
            .unwrap();
        let raw = unsafe {
            mx_rust_archive_writer_begin(
                path_c.as_ptr(),
                pass_c.as_ptr(),
                account_c.as_ptr(),
                format_c.as_ptr(),
            )
        };
        let text = unsafe { std::ffi::CStr::from_ptr(raw) }.to_string_lossy().into_owned();
        unsafe { crate::mx_rust_free_cstring(raw) };
        let begun: Value = serde_json::from_str(&text).unwrap();
        assert_eq!(begun["ok"], true, "private staging must be accepted: {begun}");
        let handle = begun["handle"].as_u64().unwrap();
        unsafe { mx_rust_archive_writer_abort(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }
}
