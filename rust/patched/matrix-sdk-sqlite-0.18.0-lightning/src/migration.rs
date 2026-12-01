// Copyright 2026 The Lightning Matrix client contributors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

//! Whole-database plaintext-to-SQLCipher copy.
//!
//! This adapter copies SQLite's own schema and rows through
//! `sqlcipher_export`; it never interprets a store's tables. Metadata that
//! `sqlcipher_export` does not carry (page size, auto-vacuum, `user_version`
//! and `application_id`) is set explicitly and verified afterwards.
//! The source must be closed and checkpointed: a non-empty `-wal` is refused.

use std::{
    fs::{self, File},
    io::Read as _,
    path::{Path, PathBuf},
};

use rusqlite::Connection;

use crate::{
    ConnectionKey,
    connection::{apply_connection_key, key_literal},
};

const SQLITE_HEADER: &[u8; 16] = b"SQLite format 3\0";

/// Why a whole-database copy could not be produced or verified.
#[derive(Debug, thiserror::Error)]
pub enum MigrationError {
    /// The linked SQLite is not SQLCipher, so no keyed copy is possible.
    #[error("SQLCipher is not the linked SQLite provider")]
    SqlcipherUnavailable,
    /// The source database file is missing.
    #[error("source database does not exist: {0}")]
    SourceMissing(PathBuf),
    /// The destination already exists and is never overwritten.
    #[error("destination already exists: {0}")]
    DestinationExists(PathBuf),
    /// The source has an uncheckpointed WAL.
    #[error("source has an uncheckpointed WAL: {0}")]
    OpenWal(PathBuf),
    /// The source could not be read as plaintext SQLite.
    #[error("source is not a readable plaintext database: {0}")]
    SourceNotPlain(String),
    /// The exported database still has a plaintext SQLite header.
    #[error("destination is not encrypted")]
    DestinationPlaintext,
    /// The exported database failed SQLite's integrity check.
    #[error("destination integrity check failed: {0}")]
    Integrity(String),
    /// A database pragma was not preserved by the copy.
    #[error("destination metadata differs: {0}")]
    MetadataMismatch(String),
    /// The destination path is not valid UTF-8.
    #[error("destination path is not valid UTF-8")]
    InvalidPath,
    /// A filesystem or SQLite operation failed.
    #[error(transparent)]
    Sqlite(#[from] rusqlite::Error),
    /// A filesystem operation failed.
    #[error(transparent)]
    Io(#[from] std::io::Error),
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Metadata {
    page_size: i64,
    auto_vacuum: i64,
    user_version: i64,
    application_id: i64,
}

/// Copy a closed plaintext database to a new SQLCipher-encrypted database.
///
/// The destination must not exist. The key is applied to the destination
/// before any schema is written, and the finished file is reopened with the
/// key to verify its integrity and metadata.
pub fn copy_plain_database_to_encrypted(
    source: &Path,
    destination: &Path,
    key: &ConnectionKey,
) -> Result<(), MigrationError> {
    if !source.is_file() {
        return Err(MigrationError::SourceMissing(source.to_path_buf()));
    }
    let wal = PathBuf::from(format!("{}-wal", source.display()));
    if fs::metadata(&wal).is_ok_and(|metadata| metadata.len() > 0) {
        return Err(MigrationError::OpenWal(wal));
    }

    let probe = Connection::open_in_memory()?;
    apply_connection_key(&probe, key).map_err(|_| MigrationError::SqlcipherUnavailable)?;

    let mut options = File::options();
    options.write(true).create_new(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt as _;
        options.mode(0o600);
    }
    let destination_file = options.open(destination).map_err(|error| {
        if error.kind() == std::io::ErrorKind::AlreadyExists {
            MigrationError::DestinationExists(destination.to_path_buf())
        } else {
            MigrationError::Io(error)
        }
    })?;
    drop(destination_file);

    let result =
        export(source, destination, key).and_then(|metadata| verify(destination, key, metadata));
    if result.is_err() {
        let _ = fs::remove_file(destination);
    }
    result
}

fn export(
    source: &Path,
    destination: &Path,
    key: &ConnectionKey,
) -> Result<Metadata, MigrationError> {
    let conn = Connection::open(source)?;
    let metadata =
        read_metadata(&conn).map_err(|error| MigrationError::SourceNotPlain(error.to_string()))?;
    conn.query_row("SELECT count(*) FROM sqlite_master", [], |row| {
        row.get::<_, i64>(0)
    })?;

    let destination = destination.to_str().ok_or(MigrationError::InvalidPath)?;
    conn.execute("ATTACH DATABASE ?1 AS encrypted", [destination])?;
    conn.execute_batch(&format!(
        "PRAGMA encrypted.key = {}; PRAGMA encrypted.page_size = {}; PRAGMA encrypted.auto_vacuum = {};",
        key_literal(key),
        metadata.page_size,
        metadata.auto_vacuum,
    ))?;
    conn.query_row("SELECT count(*) FROM encrypted.sqlite_master", [], |row| {
        row.get::<_, i64>(0)
    })?;
    conn.query_row("SELECT sqlcipher_export('encrypted')", [], |_| Ok(()))?;
    conn.execute_batch(&format!(
        "PRAGMA encrypted.user_version = {}; PRAGMA encrypted.application_id = {};",
        metadata.user_version, metadata.application_id,
    ))?;
    conn.execute_batch("DETACH DATABASE encrypted;")?;
    Ok(metadata)
}

fn verify(
    destination: &Path,
    key: &ConnectionKey,
    expected: Metadata,
) -> Result<(), MigrationError> {
    let mut header = [0u8; 16];
    File::open(destination)?.read_exact(&mut header)?;
    if &header == SQLITE_HEADER {
        return Err(MigrationError::DestinationPlaintext);
    }

    let conn = Connection::open(destination)?;
    apply_connection_key(&conn, key)?;
    let integrity: String = conn.query_row("PRAGMA integrity_check", [], |row| row.get(0))?;
    if integrity != "ok" {
        return Err(MigrationError::Integrity(integrity));
    }

    let copied = read_metadata(&conn)?;
    if copied != expected {
        return Err(MigrationError::MetadataMismatch(format!(
            "{copied:?} != {expected:?}"
        )));
    }
    Ok(())
}

fn read_metadata(conn: &Connection) -> rusqlite::Result<Metadata> {
    Ok(Metadata {
        page_size: pragma_i64(conn, "PRAGMA page_size")?,
        auto_vacuum: pragma_i64(conn, "PRAGMA auto_vacuum")?,
        user_version: pragma_i64(conn, "PRAGMA user_version")?,
        application_id: pragma_i64(conn, "PRAGMA application_id")?,
    })
}

// SQLCipher reports its page size as a text column named `cipher_page_size`.
fn pragma_i64(conn: &Connection, sql: &str) -> rusqlite::Result<i64> {
    conn.query_row(sql, [], |row| match row.get_ref(0)? {
        rusqlite::types::ValueRef::Integer(value) => Ok(value),
        rusqlite::types::ValueRef::Text(value) => {
            std::str::from_utf8(value)
                .ok()
                .and_then(|value| value.parse().ok())
                .ok_or(rusqlite::Error::InvalidQuery)
        }
        _ => Err(rusqlite::Error::InvalidQuery),
    })
}
