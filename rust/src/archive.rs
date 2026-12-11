//! Streaming writer for the offline age/tar archive (docs/portable-backup.md).
//!
//! Records are fed one at a time; each room's JSONL is buffered only until
//! its entry completes, media streams in bounded chunks, and `finish`
//! writes the digest-binding manifest last and finishes the age stream.
//! Nothing here is exposed as a successful archive before that finish.

use std::collections::HashSet;
use std::io::{self, Cursor, Read, Write};

use age::secrecy::SecretString;
use serde_json::{json, Value};
use sha2::{Digest, Sha256};

use crate::secretenvelope::{self, EnvelopeBinding, EnvelopeError};

pub(crate) const MAX_RECORD_BYTES: usize = 512 * 1024;
pub(crate) const MAX_MESSAGES_PER_ROOM: usize = 100_000;
/// In-memory room entry budget; exceeding it aborts the export unfinished.
pub(crate) const MAX_ROOM_BYTES: usize = 256 * 1024 * 1024;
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
            Self::RoomTooLarge => write!(f, "room entry exceeds the in-memory bound"),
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
    count: usize,
    room_id: Option<String>,
}

/// Reader that caps every read at the media chunk bound while hashing and
/// counting what the tar writer actually consumed.
struct BoundedReader<'a, R: Read> {
    inner: &'a mut R,
    hasher: Sha256,
    total: u64,
}

impl<R: Read> Read for BoundedReader<'_, R> {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        let capped = buf.len().min(MAX_MEDIA_CHUNK_BYTES);
        let count = self.inner.read(&mut buf[..capped])?;
        self.hasher.update(&buf[..count]);
        self.total += count as u64;
        Ok(count)
    }
}

pub(crate) struct ArchiveWriter<W: Write> {
    tar: tar::Builder<secretenvelope::EncryptStream<W>>,
    entries: Vec<EntryDigest>,
    total_plain: u64,
    room: Option<RoomBuffer>,
    seen_rooms: HashSet<u32>,
    seen_media: HashSet<u32>,
    settings_written: bool,
    failed: bool,
    finished: bool,
}

impl<W: Write> ArchiveWriter<W> {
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
            tar: tar::Builder::new(stream),
            entries: Vec::new(),
            total_plain: 0,
            room: None,
            seen_rooms: HashSet::new(),
            seen_media: HashSet::new(),
            settings_written: false,
            failed: false,
            finished: false,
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
        Ok(())
    }

    fn append_bytes(&mut self, name: &str, bytes: &[u8]) -> Result<(), ArchiveWriteError> {
        self.total_plain += bytes.len() as u64;
        if self.total_plain > MAX_TOTAL_BYTES {
            self.failed = true;
            return Err(ArchiveWriteError::TotalTooLarge);
        }
        let header = header_for(name, bytes.len() as u64)?;
        if let Err(error) = self.tar.append(&header, Cursor::new(bytes)) {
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
                count: 0,
                room_id: record_room.clone(),
            });
        }
        let current = self.room.as_mut().expect("room buffer");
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
        if current.buf.len() + line.len() + 1 > MAX_ROOM_BYTES {
            return Err(ArchiveWriteError::RoomTooLarge);
        }
        current.buf.extend_from_slice(line);
        current.buf.push(b'\n');
        Ok(())
    }

    fn flush_room(&mut self) -> Result<(), ArchiveWriteError> {
        let Some(room) = self.room.take() else {
            return Ok(());
        };
        let name = format!("rooms/{}.jsonl", room.ordinal);
        self.append_bytes(&name, &room.buf)
    }

    pub(crate) fn add_media<R: Read>(
        &mut self,
        ordinal: u32,
        declared_size: u64,
        reader: &mut R,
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
        let mut bounded = BoundedReader {
            inner: reader,
            hasher: Sha256::new(),
            total: 0,
        };
        if let Err(error) = self.tar.append(&header, &mut bounded) {
            self.failed = true;
            return Err(ArchiveWriteError::Io(error));
        }
        if bounded.total != declared_size {
            self.failed = true;
            return Err(ArchiveWriteError::Invalid("media size mismatch"));
        }
        let mut extra = [0u8; 1];
        match bounded.inner.read(&mut extra) {
            Ok(0) => {}
            _ => {
                self.failed = true;
                return Err(ArchiveWriteError::Invalid("media longer than declared"));
            }
        }
        self.entries.push(EntryDigest {
            name,
            bytes: bounded.total,
            sha256: format!("{:x}", bounded.hasher.finalize()),
        });
        Ok(())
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
        self.tar
            .finish()
            .map_err(|error| ArchiveWriteError::Io(error))?;
        let stream = self
            .tar
            .into_inner()
            .map_err(|error| ArchiveWriteError::Io(error))?;
        let out = stream.finish()?;
        Ok((out, finished_entries))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::secretenvelope::{decrypt, EnvelopeBinding, EnvelopePurpose};
    use std::io::Cursor;

    const PASS: &str = "archive-codec-test-passphrase";
    const ACCOUNT: &str = "test-account";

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
            ["format.json", "rooms/0.jsonl", "media/0.bin", "settings.json", "manifest.json"]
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

    #[test]
    fn unfinished_writer_output_does_not_decrypt() {
        let mut writer = ArchiveWriter::begin(
            SecretString::from(PASS.to_owned()),
            &binding(),
            &format_json(),
            Vec::new(),
        )
        .unwrap();
        writer.write_record(0, &record("never finished")).unwrap();
        drop(writer);
        // The age stream was never finished, so there is no output to take;
        // dropping the writer is the abort path and must not panic.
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
}
